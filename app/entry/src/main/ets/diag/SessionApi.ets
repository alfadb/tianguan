/**
 * The ONE wrapper every page and service uses to talk to libtianguan_diag.
 *
 * The native side is being reworked in parallel against docs/napi-contract.md
 * (multi-session + clipboard), so every call here is wrapped in try/catch: a
 * runtime that does not yet export the new symbols produces a safe sentinel and
 * one hilog line instead of a UI crash. Status strings are parsed as JSON into
 * the interfaces below — the UI never parses the legacy "key=value" text.
 */
import diag from 'libtianguan_diag.so';
import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN: number = 0x0000;
const TAG: string = 'TianguanDiag';

/** optionsJson for createSession (docs/napi-contract.md §会话生命周期). */
export interface SessionOptions {
  host: string;
  port: number;
  password?: string;
  expectedFingerprint?: string;
  name?: string;
  // Backend selector: "rdp" for the FreeRDP client, "sunshine" for the
  // Moonlight/Sunshine client. Omitted means the default "vnc" (RFB), so VNC
  // callers do not need to set it.
  protocol?: string;
  // RDP only: user name (the RDP backend requires one) and optional domain.
  username?: string;
  domain?: string;
  // Offered RFB security types, comma separated. Omit for the default
  // encrypted family (RA2_256,RA2); use "None" for a server that requires no
  // authentication (it advertises type 1 only). VNC only.
  security?: string;
  // ---------------------------------------------------------------------
  // Sunshine/Moonlight only (protocol="sunshine"). Key names are copied from
  // app/native/diagnostics.cxx parseSessionOptions() and must stay identical.
  // ---------------------------------------------------------------------
  // Required app-sandbox absolute path: client certificate/private key,
  // uniqueid and the pinned server certificate live there. Missing => the
  // session starts and fails with errorCode="protocol".
  sunshineStateDir?: string;
  // /applist title to launch (case-insensitive substring match, first app when
  // nothing matches). Native default "Desktop".
  sunshineApp?: string;
  // /launch mode WxHxFPS and stream bitrate (kbps). Native defaults
  // 1280 / 720 / 60 / 5000.
  sunshineWidth?: number;
  sunshineHeight?: number;
  sunshineFps?: number;
  sunshineBitrate?: number;
  // "h264,hevc"; omit to let native pick H.264 plus HEVC when the device has a
  // hardware HEVC decoder.
  sunshineFormats?: string;
  // "none" disables Moonlight stream encryption (ENCFLG_NONE); omit for the
  // native default (encrypted).
  sunshineEncryption?: string;
  // Sunshine/Moonlight local cursor: the host cursor state recorded by the last
  // session (default false = host cursor shown). Passed so the backend can
  // restore the host-wide state without a needless toggle.
  sunshineHostCursorHidden?: boolean;
  // Sunshine only: true (default) waits for vertical sync; false sets the EGL
  // swap interval to 0 for the Sunshine zero-copy presentation only (lower
  // latency, may tear). VNC/RDP and the buffer fallback are never affected.
  sunshineVsync?: boolean;
}

/** Sunshine pairing info attached to state="pairing-required". */
export interface PairingInfo {
  /** Host whose Sunshine web page accepts the generated pairing code. */
  host: string;
  /** Sunshine appversion reported by /serverinfo. */
  appVersion: string;
  /**
   * Client-generated 4-digit pairing code the user enters on the host's web
   * page. It is a string so leading zeros survive; it may be absent on the
   * first pairing-required poll while the code is still being generated.
   */
  pin?: string;
  /**
   * Full SHA-256 fingerprint of this client's certificate. Present only while
   * state="pairing-required"; the host-rejection error text shows its first 16
   * characters, this full value is for the host-side cleanup flow.
   */
  clientCertSha256?: string;
  /**
   * Why the backend entered pairing. 'not-paired' = first pairing;
   * 'host-revoked' = the host removed this device; 'certificate-changed' = the
   * host certificate no longer matches the pinned one (automatic recovery);
   * 'pair-failed' = the previous attempt failed and a new code was generated.
   */
  reason?: 'not-paired' | 'host-revoked' | 'certificate-changed' | 'pair-failed';
}

/**
 * Sunshine host-busy confirmation attached to state="confirm-required". The
 * host is already running another app, so the backend waits for the user to
 * decide whether it may end that app and start the requested one. The backend
 * treats no answer within timeoutMs as a refusal.
 */
export interface ConfirmInfo {
  /** Only "cancel-and-start" today: end the running app, then start targetApp. */
  kind: 'cancel-and-start';
  /** App id/executable currently running on the host. */
  runningApp: string;
  /** Display name of runningApp (the line the card shows). */
  runningAppName: string;
  /** App id/executable the session wants to start. */
  targetApp: string;
  /** Display name of targetApp (shown inside the quoted title). */
  targetAppName: string;
  /** Answer budget in milliseconds (currently 30000); expiry = refusal. */
  timeoutMs: number;
}

/** Sunshine: the size the backend restarts the stream at (status.resize). */
export interface ResizeInfo {
  width: number;
  height: number;
}

/** cursor object inside the status JSON. */
export interface CursorInfo {
  w: number;
  h: number;
  hotX: number;
  hotY: number;
  blank: boolean;
  version: number;
}

/** clipboard object inside the status JSON. */
export interface ClipboardInfo {
  version: number;
}

/**
 * One timing series inside SessionStatus.perf (docs/napi-contract.md §状态 JSON
 * 的 perf). Timings are microseconds averaged over the last completed
 * one-second window; n is the sample count. Present in every session.
 */
export interface SessionPerfSeries {
  n?: number;
  mean?: number;
  p50?: number;
  max?: number;
}

/**
 * SessionStatus.perf (docs/napi-contract.md §状态 JSON 的 perf). The base keys
 * (windowMs..takeFrame) are always present; the Sunshine pipeline / RTT /
 * media-counter keys below are only present while a Sunshine session is
 * connected (missing otherwise). The media counters (videoBytes..) are
 * cumulative since stream start: ArkTS computes rates by differencing two
 * consecutive samples. All fields optional because the JSON omits keys that
 * are not applicable to the current session / protocol.
 */
export interface SessionPerfInfo {
  // Base one-second window (always present).
  windowMs?: number;
  frames?: number;
  delivered?: number;
  decode?: SessionPerfSeries;
  convert?: SessionPerfSeries;
  pixWait?: SessionPerfSeries;
  commit?: SessionPerfSeries;
  takeFrame?: SessionPerfSeries;
  // Sunshine pipeline snapshot (5 s window, milliseconds) + render thread.
  inFps?: number;
  decFps?: number;
  outFps?: number;
  lagMsAvg?: number;
  lagMsP95?: number;
  convertMsAvg?: number;
  commitMsAvg?: number;
  netToSubmitMsAvg?: number;
  submitToOutputMsAvg?: number;
  captureToSwapMsAvg?: number;
  captureToSwapMsP95?: number;
  receiveToSwapMsAvg?: number;
  latencySource?: number;
  // Surface 零拷贝：显示端比解码端旧多少 / 显示帧从送进解码到上屏的耗时 /
  // buffer 时间戳被当作系统单调时钟时显示缓冲的年龄（毫秒）。无样本时 avg/p95
  // 为 0，样本数说明哪一组有效。
  displayBehindMsAvg?: number;
  displayBehindMsP95?: number;
  displayBehindMsSamples?: number;
  submitToShowMsAvg?: number;
  submitToShowMsP95?: number;
  submitToShowMsSamples?: number;
  bufferAgeMsAvg?: number;
  bufferAgeMsP95?: number;
  bufferAgeMsSamples?: number;
  tsUninterpreted?: number;
  tsDiscarded?: number;
  // 本 5 秒窗口内为追到最新帧而消费、但没有上屏的旧帧数（仅 Surface 零拷贝）。
  // 一次醒来排空平台队列时，除最后一帧外都计入；Buffer 模式恒为 0。
  displayDrainedFrames?: number;
  // 主机/客户端时钟偏移估计值本身（毫秒，滑动最小值）与本窗口
  // (receiveTimeUs - presentationTimeUs) 的新增样本均值（毫秒）。窗口没有
  // 样本时省略。绝对值依赖主机以流开始为零点的时间戳，只有同一流内随时间
  // 的变化有意义。
  hostClockOffsetMs?: number;
  rxMinusPtsMsAvg?: number;
  perfWindowMs?: number;
  // Sunshine network RTT estimate (milliseconds, sampled every 5 s).
  rttMsAvg?: number;
  rttMsMin?: number;
  // Sunshine cumulative media counters since stream start (bytes / frames /
  // packets; rates are computed by ArkTS differencing two samples).
  videoBytes?: number;
  videoFrames?: number;
  audioBytes?: number;
  audioPackets?: number;
  audioLostPackets?: number;
}

/** sessionStatus(sessionId) JSON (docs/napi-contract.md §状态 JSON). */
export interface SessionStatus {
  id: string;
  state: string;
  error: string;
  errorCode: string;
  width: number;
  height: number;
  generation: number;
  cursor?: CursorInfo;
  clipboard?: ClipboardInfo;
  retryInMs?: number;
  fingerprint?: string;
  pixelBytes?: number;
  clipboardTruncated?: boolean;
  /**
   * Timing / throughput stats. Present in every session (base one-second
   * window); the Sunshine pipeline, RTT and cumulative media-counter keys are
   * added only while a Sunshine session is connected. See SessionPerfInfo.
   */
  perf?: SessionPerfInfo;
  /**
   * Verdict on the most recent requestDesktopSize() call. 'unknown' (nothing
   * asked yet / after reconnect / RDP server has not applied it), 'ok' (the
   * server confirmed at least one client resize request), 'rejected' (VNC: the
   * server refused one; RDP has no reject answer).
   */
  resizeSupport?: string;
  /**
   * Sunshine only: present while the backend is restarting the stream at a new
   * size (state="reconnecting"): the width/height it is switching to. Used by
   * the remote page to show 「正在按窗口调整分辨率…」 instead of the generic
   * reconnect text, and to remember the current stream size.
   */
  resize?: ResizeInfo;
  /**
   * Sunshine only: present while the session waits for the user to enter the
   * client-generated pairing code on the host's web page
   * (state="pairing-required"). pairing.pin may be absent for the first poll.
   */
  pairing?: PairingInfo;
  /**
   * Sunshine only: present only while state="confirm-required": the host is
   * running another app and waits for the user's answer. Absent means the phase
   * is over (or the prompt was never raised).
   */
  confirm?: ConfirmInfo;
  /**
   * Sunshine only: present only while state="connected". True when the decoded
   * picture has been continuously black (or no frame arrived yet) for at least
   * 3 s; it drops back to false as soon as a non-black frame is decoded. The
   * usual cause is that the Windows host has no active console session (an RDP
   * session moved it to a disconnected virtual desktop), so the remote desktop
   * renders black. VNC/RDP never set it.
   */
  pictureBlack?: boolean;
  /**
   * Sunshine only: authoritative HOST cursor state (true = the host cursor is
   * hidden, because this client hides it for the local-cursor feature). Host
   * wide, so it survives the session; the page records it on the connection
   * entry whenever it changes.
   */
  remoteCursorHidden?: boolean;
  /**
   * Audio output state (true = muted / disabled). Sunshine and RDP sessions
   * always carry it; VNC has no audio, so it is absent there. The host side is
   * authoritative: the page adopts the value from every status poll.
   */
  audioMuted?: boolean;
  /**
   * Sunshine only, optional and only while state="connected": a pause was
   * accepted and the session is waiting for the resume request to be claimed by
   * the session thread (not "the media is already torn down"). The backend
   * stopped the stream on purpose because the application moved to the
   * background (no /cancel was sent; the app on the host keeps running). The
   * page resumes it with resumeSunshineStream() when the application returns to
   * the foreground. Absent/false means not paused.
   */
  streamPaused?: boolean;
  /** Sunshine only: the /applist title that was actually launched. */
  app?: string;
}

/** takeFrame metadata JSON (docs/napi-contract.md §画面). */
export interface FrameMeta {
  x: number;
  y: number;
  w: number;
  h: number;
  version: number;
  generation: number;
  full: boolean;
}

/** One entry of the listSessions JSON array. */
export interface ListedSession {
  id: string;
  state: string;
  width: number;
  height: number;
  generation: number;
  profileName: string;
  /** Address the session is currently connecting to; '' when unresolved. */
  host: string;
  /** Port the session is currently connecting to; 0 when unresolved. */
  port: number;
}

export const SESSION_STATE_CONNECTING: string = 'connecting';
export const SESSION_STATE_CONNECTED: string = 'connected';
export const SESSION_STATE_DISCONNECTED: string = 'disconnected';
export const SESSION_STATE_FAILED: string = 'failed';
export const SESSION_STATE_TRUST_REQUIRED: string = 'trust-required';
export const SESSION_STATE_RECONNECTING: string = 'reconnecting';
/** Sunshine only: waiting for the user to enter the client-generated pairing code. */
export const SESSION_STATE_PAIRING_REQUIRED: string = 'pairing-required';
/** Sunshine only: the host runs another app; waiting for the user's answer. */
export const SESSION_STATE_CONFIRM_REQUIRED: string = 'confirm-required';

/**
 * errorCode of a failed session whose RDP account was taken over by another
 * connection: the same Windows account only allows one active session, and the
 * native side does not reconnect from this state on its own.
 */
export const SESSION_ERROR_SESSION_TAKEN_OVER: string = 'session-taken-over';

/**
 * Sunshine only: the previous pairing attempt failed (wrong code or the web
 * page did not confirm within 5 minutes). The state stays "pairing-required"
 * and the native side generates a new code, so the UI only has to refresh the
 * displayed pairing.pin; no reconnect and no submit call is needed.
 */
export const SESSION_ERROR_PAIR_FAILED: string = 'pair-failed';

/**
 * Sunshine only, state="disconnected": the host-busy confirmation was answered
 * "cancel" or expired (30 s). The session ends by user decision, not failure.
 */
export const SESSION_ERROR_CANCELLED: string = 'cancelled';

export function buildOptionsJson(options: SessionOptions): string {
  return JSON.stringify(options);
}

export function parseSessionStatus(text: string): SessionStatus | undefined {
  try {
    const parsed = JSON.parse(text) as SessionStatus;
    if (typeof parsed.id !== 'string' || typeof parsed.state !== 'string') {
      return undefined;
    }
    return parsed;
  } catch (error) {
    return undefined;
  }
}

export function parseFrameMeta(text: string): FrameMeta | undefined {
  try {
    const parsed = JSON.parse(text) as FrameMeta;
    if (typeof parsed.w !== 'number' || typeof parsed.h !== 'number') {
      return undefined;
    }
    return parsed;
  } catch (error) {
    return undefined;
  }
}

/**
 * One listSessions entry, or undefined when the native side left a required
 * field out: callers must never read e.g. profileName.length off a partial
 * object (F30), and a malformed entry must not poison the whole list.
 */
function listedSessionFrom(value: ListedSession): ListedSession | undefined {
  if (typeof value.id !== 'string' || value.id.length === 0) {
    return undefined;
  }
  if (typeof value.state !== 'string' || value.state.length === 0) {
    return undefined;
  }
  if (typeof value.width !== 'number' || typeof value.height !== 'number') {
    return undefined;
  }
  if (typeof value.generation !== 'number') {
    return undefined;
  }
  if (typeof value.profileName !== 'string') {
    return undefined;
  }
  // host/port are additive: an older native library that predates them must
  // still yield a usable row (empty endpoint, never a parse failure).
  const host: string = typeof value.host === 'string' ? value.host : '';
  const port: number = typeof value.port === 'number' ? value.port : 0;
  return {
    id: value.id,
    state: value.state,
    width: value.width,
    height: value.height,
    generation: value.generation,
    profileName: value.profileName,
    host: host,
    port: port
  };
}

/**
 * Parses the listSessions JSON array. Returns undefined when the text is not a
 * JSON array at all (the caller cannot tell "empty list" from "native failed"
 * otherwise); individual malformed entries are skipped with one warn each.
 */
export function parseListedSessions(text: string): ListedSession[] | undefined {
  let parsed: ListedSession[] | null = null;
  try {
    parsed = JSON.parse(text) as ListedSession[] | null;
  } catch (error) {
    warn('listSessions.parse', error);
    return undefined;
  }
  if (parsed === null || !Array.isArray(parsed)) {
    hilog.warn(DOMAIN, TAG, 'session-api listSessions 解析失败：不是 JSON 数组');
    return undefined;
  }
  const result: ListedSession[] = [];
  for (let i = 0; i < parsed.length; i++) {
    const raw: ListedSession | null = parsed[i] as ListedSession | null;
    const item: ListedSession | undefined = raw === null ? undefined : listedSessionFrom(raw);
    if (item === undefined) {
      hilog.warn(DOMAIN, TAG, 'session-api listSessions 跳过无效条目 index=%{public}d', i);
      continue;
    }
    result.push(item);
  }
  if (result.length === 0 && parsed.length > 0) {
    // A non-empty array in which EVERY entry was unusable is a bad read, not
    // an empty session table; report failure so nobody wipes the table (F31).
    hilog.warn(DOMAIN, TAG, 'session-api listSessions 全部条目无效，按读取失败处理');
    return undefined;
  }
  return result;
}

function warn(action: string, error: Object): void {
  hilog.warn(DOMAIN, TAG, 'session-api %{public}s 失败：%{public}s', action, String(error));
}

/**
 * One-shot probe for the multi-session surface. With the legacy .so the new
 * symbol is missing and this throws; the answer is cached so the probe itself
 * costs one call per process.
 */
let multiSessionProbeDone: boolean = false;
let multiSessionAvailable: boolean = false;

export function diagMultiSessionAvailable(): boolean {
  if (multiSessionProbeDone) {
    return multiSessionAvailable;
  }
  try {
    const text = diag.listSessions();
    multiSessionAvailable = typeof text === 'string';
  } catch (error) {
    multiSessionAvailable = false;
    hilog.warn(DOMAIN, TAG, '多会话接口不可用（原生层尚未升级）：%{public}s', String(error));
  }
  multiSessionProbeDone = true;
  return multiSessionAvailable;
}

/** Creates a session; returns '' when the call failed. */
export function createSession(options: SessionOptions): string {
  try {
    const id = diag.createSession(buildOptionsJson(options));
    return typeof id === 'string' ? id : '';
  } catch (error) {
    warn('createSession', error);
    return '';
  }
}

/** Idempotent close per contract. */
export function closeSession(sessionId: string): void {
  try {
    diag.closeSession(sessionId);
  } catch (error) {
    // Closing a session that already vanished is expected; stay quiet.
  }
}

/**
 * Native session table. undefined means "the read failed" and MUST NOT be
 * treated as an empty table: callers would wipe every known session (F31).
 */
export function listSessions(): ListedSession[] | undefined {
  try {
    const text = diag.listSessions();
    if (typeof text !== 'string') {
      hilog.warn(DOMAIN, TAG, 'session-api listSessions 返回非字符串');
      return undefined;
    }
    return parseListedSessions(text);
  } catch (error) {
    warn('listSessions', error);
    return undefined;
  }
}

export function sessionStatus(sessionId: string): SessionStatus | undefined {
  try {
    return parseSessionStatus(diag.sessionStatus(sessionId));
  } catch (error) {
    warn('sessionStatus', error);
    return undefined;
  }
}

/**
 * Asks the session to reconnect immediately (the native generation counter
 * increments). Returns true when the native call accepted the request ("OK");
 * false for an unknown session ("INVALID_SESSION") or when the call throws.
 * Callers that only want to fire the request may ignore the result; callers
 * that report success to the user must check it.
 */
export function reconnectSession(sessionId: string): boolean {
  try {
    return diag.reconnectSession(sessionId) === 'OK';
  } catch (error) {
    warn('reconnectSession', error);
    return false;
  }
}

/**
 * Clears this session's expected/observed server fingerprint and reconnects
 * through the same trigger as reconnectSession(). The next attempt therefore
 * has no pin: it stops at trust-required with the fingerprint the server
 * presents now, and the user must confirm again. This never writes the ArkTS
 * trust store and never trusts a fingerprint by itself. Returns 'OK' or an
 * error string ('INVALID_SESSION' for an unknown session); '' if the native
 * call throws.
 */
export function forgetTrustedFingerprint(sessionId: string): string {
  try {
    return diag.forgetTrustedFingerprint(sessionId);
  } catch (error) {
    warn('forgetTrustedFingerprint', error);
    return '';
  }
}

/**
 * Sunshine only: asks the backend to hide (true) or show (false) the HOST
 * cursor for this session. Synchronous boolean: true when the session was
 * already in that state or the request was accepted; false for an unknown /
 * non-Sunshine / not-connected session (a not-connected session still records
 * the desired state and sends it once connected). The host state is host-wide
 * and outlives the session.
 *
 * force=true sends the chord once even when the locally recorded state already
 * matches `hidden`. The runtime 远端光标 switch uses it (an inverted record must
 * not swallow the user's tap); the connect-time auto-align passes false, so it
 * keeps the "already in that state → no-op" behaviour.
 */
export function setRemoteCursorHidden(sessionId: string, hidden: boolean,
  force: boolean = false): boolean {
  try {
    return force ? diag.setRemoteCursorHidden(sessionId, hidden, true) === true :
      diag.setRemoteCursorHidden(sessionId, hidden) === true;
  } catch (error) {
    warn('setRemoteCursorHidden', error);
    return false;
  }
}

/**
 * Audio output switch (Sunshine / RDP; VNC has no audio). Synchronous boolean:
 * false only for an unknown / VNC session; a Sunshine/RDP session records the
 * value and returns true even while not connected. It survives reconnects.
 */
export function setAudioMuted(sessionId: string, muted: boolean): boolean {
  try {
    return diag.setAudioMuted(sessionId, muted) === true;
  } catch (error) {
    warn('setAudioMuted', error);
    return false;
  }
}

/**
 * Starts the native session recorder (docs/napi-contract.md). outPath is the
 * output MP4 path, width/height are the remote frame dimensions,
 * remoteAudio/microphone select the audio sources, echoCancel is 0 none /
 * 1 system / 2 software, stems keeps separate mixed / remote / microphone
 * audio tracks (default false = one mixed track). Returns the native JSON
 * string unparsed — the page
 * parses {"ok":true} / {"ok":false,"error":"..."}. '' when the native call
 * throws (missing symbol).
 */
export function startRecording(sessionId: string, outPath: string, width: number,
  height: number, remoteAudio: boolean, microphone: boolean,
  echoCancel: number = 0, stems: boolean = false): string {
  try {
    return diag.startRecording(sessionId, outPath, width, height, remoteAudio,
      microphone, echoCancel, stems);
  } catch (error) {
    warn('startRecording', error);
    return '';
  }
}

/**
 * Asks the native recorder to stop and finalize this session's recording.
 * Returns the native JSON string unparsed ({"ok":true} /
 * {"ok":false,"error":"..."}); '' when the native call throws.
 */
export function stopRecording(sessionId: string): string {
  try {
    return diag.stopRecording(sessionId);
  } catch (error) {
    warn('stopRecording', error);
    return '';
  }
}

/**
 * Sunshine only: record that the application moved to the background and pause
 * the stream when one is running. Mobile devices are put under a background
 * network constraint and frozen by the OS a few seconds later, which kills the
 * stream socket. The latest intent is kept per session even when the session is
 * connecting/reconnecting: such a session will not start a new stream in the
 * background and pauses immediately after a connection. Pausing stops the media
 * WITHOUT sending /cancel (the app on the host keeps running) and keeps the
 * session connected; sessionStatus().streamPaused becomes true until the resume
 * request is claimed. Synchronous boolean: true when a pause request was newly
 * queued; false for an unknown / non-Sunshine session or when only the intent
 * was recorded (already paused, connecting, ...).
 */
export function pauseSunshineStream(sessionId: string): boolean {
  try {
    return diag.pauseSunshineStream(sessionId) === true;
  } catch (error) {
    warn('pauseSunshineStream', error);
    return false;
  }
}

/**
 * Sunshine only: record that the application returned to the foreground and
 * resume a paused stream through the same /resume path as a window resize
 * (falling back to cancel + launch only while the application is in the
 * foreground). The background intent is cleared even when no resume is queued
 * (a connecting session must not stay stuck at the background gate). When
 * windowVisible is false (the session has no page/window) the session stays
 * paused: a stream started without a surface would fall back to Buffer mode; the
 * page resumes it (default windowVisible=true) once its surface exists.
 * Synchronous boolean: true when a resume request was newly queued; false for an
 * unknown / non-Sunshine session, one that is not paused / already resuming, or
 * a call with windowVisible=false.
 */
export function resumeSunshineStream(sessionId: string,
  windowVisible: boolean = true): boolean {
  try {
    return diag.resumeSunshineStream(sessionId, windowVisible) === true;
  } catch (error) {
    warn('resumeSunshineStream', error);
    return false;
  }
}

/**
 * Sunshine only: answers the host-busy confirmation (state="confirm-required",
 * status.confirm). allow=true ends the app currently running on the host and
 * starts the requested one; allow=false cancels, and the session then ends with
 * state="disconnected" + errorCode="cancelled". The backend treats no answer
 * within confirm.timeoutMs (30 s) exactly like allow=false. Synchronous
 * boolean: true when the answer was accepted; false for an unknown /
 * non-Sunshine session or when the phase is no longer waiting (the request may
 * have already expired or been answered).
 */
export function resolveSunshineConfirm(sessionId: string, allow: boolean): boolean {
  try {
    return diag.resolveSunshineConfirm(sessionId, allow) === true;
  } catch (error) {
    // logLine keeps the failure visible in non-debug builds (hilog is not).
    logLine(TAG, 'session-api resolveSunshineConfirm 失败 session=' + sessionId +
      ' allow=' + String(allow) + ' error=' + String(error));
    return false;
  }
}

/** Raw takeFrame result: 'NONE', 'ERROR:…', or frame metadata JSON. */
export function takeFrameRaw(sessionId: string, buffer: ArrayBuffer, afterVersion: number,
  forceFull: boolean): string {
  try {
    return diag.takeFrame(sessionId, buffer, afterVersion, forceFull);
  } catch (error) {
    warn('takeFrame', error);
    return 'NONE';
  }
}

/**
 * Asks for one non-incremental (whole-screen) framebuffer update. The local
 * forceFull flag alone cannot wake an idle desktop, so a freshly mounted or
 * resized Canvas needs this real request.
 */
export function requestFullFrame(sessionId: string): string {
  try {
    return diag.requestFullFrame(sessionId);
  } catch (error) {
    warn('requestFullFrame', error);
    return '';
  }
}

/**
 * Asks the server to resize the remote desktop to width x height: VNC uses
 * ExtendedDesktopSize, RDP uses the DISPLAY_CONTROL (MS-RDPEDISP) monitor
 * layout. Returns true as soon as the native side accepted and queued the
 * request for the session thread; the server's actual verdict and the resulting
 * geometry arrive asynchronously in sessionStatus() (resizeSupport / width /
 * height). False means the session is unknown, not connected, not VNC/RDP, or
 * the size is out of range (VNC [1, 4096]; RDP [200, 4096]).
 */
export function requestDesktopSize(sessionId: string, width: number,
  height: number): boolean {
  try {
    return diag.requestDesktopSize(sessionId, width, height);
  } catch (error) {
    warn('requestDesktopSize', error);
    return false;
  }
}

export function sendPointer(sessionId: string, x: number, y: number, mask: number): string {
  try {
    return diag.sendPointer(sessionId, x, y, mask);
  } catch (error) {
    warn('sendPointer', error);
    return 'INVALID_SESSION';
  }
}

/**
 * RDP touch-screen mode only: one finger of the MS-RDPEI touch channel
 * (phase 0 = down, 1 = move, 2 = up, 3 = cancel; id 0..254 is the RDPEI
 * externalId — only a label for FreeRDP, the wire contactId is the slot index
 * it assigns; x/y are desktop pixels). Returns 'QUEUED' / 'COALESCED' /
 * 'NOT_CONNECTED' / 'NOT_READY' (the touch channel is not established) /
 * 'UNSUPPORTED' (not an RDP session) / 'INVALID_SESSION' / 'FAIL touch: ...'.
 */
export function sendTouch(sessionId: string, phase: number, id: number, x: number,
  y: number): string {
  try {
    return diag.sendTouch(sessionId, phase, id, x, y);
  } catch (error) {
    warn('sendTouch', error);
    return 'INVALID_SESSION';
  }
}

export function sendKey(sessionId: string, keysym: number, pressed: number): string {
  try {
    return diag.sendKey(sessionId, keysym, pressed);
  } catch (error) {
    warn('sendKey', error);
    return 'INVALID_SESSION';
  }
}

/**
 * Sends a committed string (one system-input-method insertion) to the remote as
 * typing: VNC = one Unicode keysym per code point, RDP = Unicode key events,
 * Sunshine = one UTF-8 text event. Returns 'QUEUED', 'INVALID_SESSION',
 * 'NOT_CONNECTED' or 'FAIL text: ...'. The native side never logs the text.
 */
export function sendText(sessionId: string, text: string): string {
  try {
    return diag.sendText(sessionId, text);
  } catch (error) {
    warn('sendText', error);
    return 'INVALID_SESSION';
  }
}

/**
 * RDP only: sets the remote CapsLock/NumLock state to the given absolute
 * values through the protocol's Client Synchronize Event (Sync PDU). Call it
 * whenever the local lock state changes; the CapsLock/NumLock key events
 * themselves are not forwarded on RDP. VNC is a no-op. Returns 'OK' or
 * 'INVALID_SESSION'; '' if the native call throws.
 */
export function syncRemoteLockState(sessionId: string, capsLock: boolean,
  numLock: boolean): string {
  try {
    return diag.syncRemoteLockState(sessionId, capsLock, numLock);
  } catch (error) {
    warn('syncRemoteLockState', error);
    return '';
  }
}

export function releaseSessionInput(sessionId: string): void {
  try {
    diag.releaseSessionInput(sessionId);
  } catch (error) {
    warn('releaseSessionInput', error);
  }
}

/** Sends local text as ClientCutText; returns the native reply or ''. */
export function setClipboard(sessionId: string, text: string): string {
  try {
    return diag.setClipboard(sessionId, text);
  } catch (error) {
    warn('setClipboard', error);
    return '';
  }
}

/**
 * Takes (and clears) the pending ServerCutText; null when the read failed.
 *
 * An empty string means "nothing new on the native side" and may be consumed
 * as such, while null MUST NOT advance the clipboard version: the caller has to
 * keep the version and retry, or a one-time server cut is lost for good.
 */
export function takeClipboardOrNull(sessionId: string): string | null {
  try {
    const text = diag.takeClipboard(sessionId);
    return typeof text === 'string' ? text : null;
  } catch (error) {
    warn('takeClipboard', error);
    return null;
  }
}

/** Legacy form: '' for both "nothing new" and "read failed"; prefer the above. */
export function takeClipboard(sessionId: string): string {
  const text = takeClipboardOrNull(sessionId);
  return text === null ? '' : text;
}

/**
 * Cursor pixel fetch for this session; the pixels land in buffer as RGBA_8888.
 *
 * Fetch once per cursor.version from sessionStatus: call refreshCursorShape only
 * when the version changes, since the bytes are identical otherwise. Native
 * replies "OK <bytes>"; a session without a cursor image returns "OK 0".
 */
export function copyCursor(sessionId: string, buffer: ArrayBuffer): string {
  try {
    return diag.copyCursor(sessionId, buffer);
  } catch (error) {
    warn('copyCursor', error);
    return '';
  }
}

/** Native GL renderer stats parsed from renderStats(); undefined when absent. */
export interface RenderStatsInfo {
  state: string;
  surfaceId: string;
  error: string;
  frames: number;
  swapFailures: number;
  uploads: number;
  fullUploads: number;
  skips: number;
  fps: number;
  width: number;
  height: number;
  texWidth: number;
  texHeight: number;
  frameVersion: number;
  elapsedMs: number;
  lastEglError: number;
  suspended: boolean;
  // Presented geometry (surface pixels, top-left origin). These are computed
  // by the native renderer and must be used as-is for input mapping:
  // remoteX = (surfaceX - contentLeft) / contentScale,
  // remoteY = (surfaceY - contentTop) / contentScaleY.
  contentLeft: number;
  contentTop: number;
  contentScale: number;
  contentScaleY: number;
  contentW: number;
  contentH: number;
  zoom: number;
  panX: number;
  panY: number;
  maxZoom: number;
}

/**
 * Binds this session's XComponent surface to the native EGL render thread.
 * The renderer then IS the frame consumer: callers must not takeFrame for
 * this session while it is attached. startSuspended begins the thread parked
 * (for a surface created while the window is hidden).
 */
export function attachRenderSurface(sessionId: string, surfaceId: string,
  startSuspended: boolean = false): string {
  try {
    return diag.attachRenderSurface(sessionId, surfaceId, startSuspended);
  } catch (error) {
    warn('attachRenderSurface', error);
    return 'ERROR:' + String(error);
  }
}

/**
 * Unbinds this session's XComponent surface from the native render thread.
 * surfaceId is the XComponent surface the caller currently holds: pass the same
 * decimal string attachRenderSurface received (the id is uint64, so a number may
 * lose precision above 2^53; a number is still accepted). While the renderer
 * owns a live zero-copy source it only goes headless and keeps its EGL context
 * for the next attach. Native ignores the call when the renderer is bound to a
 * different surface (a late callback from an already destroyed window) or a
 * rebind/retry for another surface is in flight, so a stale notification cannot
 * black out the window attached in the meantime. A surface that is only a
 * pending/in-flight/retry target is cancelled without touching the current
 * binding. 0 (or an unparsable string) = no identity check, the behaviour before
 * this parameter existed. reason is only used for logging.
 */
export function detachRenderSurface(sessionId: string, surfaceId: string | number,
  reason: string = 'detach'): string {
  try {
    return diag.detachRenderSurface(sessionId, surfaceId, reason);
  } catch (error) {
    warn('detachRenderSurface', error);
    return 'ERROR:' + String(error);
  }
}

export function renderStats(sessionId: string): RenderStatsInfo | undefined {
  let raw = '';
  try {
    raw = diag.renderStats(sessionId);
  } catch (error) {
    warn('renderStats', error);
    return undefined;
  }
  try {
    return JSON.parse(raw) as RenderStatsInfo;
  } catch (error) {
    return undefined;
  }
}

/**
 * Sets the native renderer's view transform on top of its contain fit. zoom is
 * clamped natively to [1, maxZoom] (the renderStats field); panX/panY are
 * surface-pixel offsets from the centred position and are clamped against the
 * live surface size while drawing, so they never expose a blank strip.
 * Returns 'OK' or an error string.
 */
export function setViewTransform(sessionId: string, zoom: number, panX: number,
  panY: number): string {
  try {
    return diag.setViewTransform(sessionId, zoom, panX, panY);
  } catch (error) {
    warn('setViewTransform', error);
    return 'ERROR:' + String(error);
  }
}

/** Parks (true) or resumes (false) the render thread of a hidden/shown window. */
export function suspendRenderSurface(sessionId: string, suspended: boolean): void {
  try {
    diag.suspendRenderSurface(sessionId, suspended);
  } catch (error) {
    warn('suspendRenderSurface', error);
  }
}

/**
 * Diagnostic log line through the native W-level OH_LOG_Print bridge. ArkTS
 * hilog is invisible for a non-debug build on the test PC while the native log
 * is not, so the gamepad probe emits every line through this one. tag and
 * message are passed through unchanged (the native side prepends them as-is).
 * A runtime without the symbol is a silent no-op: logging must never crash the
 * page.
 */
export function logLine(tag: string, message: string): void {
  try {
    diag.logLine(tag, message);
  } catch (error) {
    warn('logLine', error);
  }
}

/**
 * Sunshine only: the full controller state. `buttons` is Moonlight's 16-bit
 * mask, triggers are 0..255, sticks are +-32767. Returns true when the backend
 * accepted the state (a session that is not connected returns false and the
 * caller simply tries again on the next tick).
 */
export function sendGamepadState(sessionId: string, buttons: number, lt: number,
  rt: number, lx: number, ly: number, rx: number, ry: number): boolean {
  try {
    return diag.sendGamepadState(sessionId, buttons, lt, rt, lx, ly, rx, ry) === true;
  } catch (error) {
    warn('sendGamepadState', error);
    return false;
  }
}

/**
 * Sunshine only: releases every controller button on the host (empty state,
 * mask 0). Used on focus loss / hide / disconnect / teardown so the host never
 * keeps a button stuck; the next gamepad event re-establishes the state.
 */
export function releaseGamepad(sessionId: string): boolean {
  try {
    return diag.releaseGamepad(sessionId) === true;
  } catch (error) {
    warn('releaseGamepad', error);
    return false;
  }
}

/**
 * Sunshine only: lifts every controller button and recenters the sticks while
 * keeping the virtual pad announced (neutral state, mask 0x0001). Does nothing
 * when the pad has not arrived (never sends an arrival). Used on focus loss /
 * hide / key cancel.
 */
export function releaseGamepadButtons(sessionId: string): boolean {
  try {
    return diag.releaseGamepadButtons(sessionId) === true;
  } catch (error) {
    warn('releaseGamepadButtons', error);
    return false;
  }
}
