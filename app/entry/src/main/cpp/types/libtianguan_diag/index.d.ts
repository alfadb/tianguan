export const runDiagnostics: () => Promise<string>;
export const runNetworkTest: (filesDir: string) => Promise<string>;
// ArkTS-side diagnostic logging: ArkTS `hilog.*` output is invisible on non-debug
// device builds, so route it through native OH_LOG_Print instead. Writes `message`
// at W level under `tag`; tag <= 256 bytes, message <= 1024 bytes (NUL cuts short,
// empty input is ignored). Never throws; returns nothing.
export const logLine: (tag: string, message: string) => void;
// Sunshine/Moonlight only: gamepad passthrough. `buttons` is the Moonlight button
// bitmap as an unsigned 32-bit value (A=0x1000, B=0x2000, X=0x4000, Y=0x8000,
// UP/DOWN/LEFT/RIGHT=0x1/0x2/0x4/0x8, LB=0x100, RB=0x200, PLAY=0x10, BACK=0x20,
// LS=0x40, RS=0x80, SPECIAL=0x400); triggers 0..255; sticks -32768..32767
// (clamped natively). False for an unknown / non-Sunshine / not-connected session
// (nothing is queued). The first state of a stream sends a controller arrival
// event; an identical repeated state is not sent again. Call it directly from the
// NAPI thread; common-c queues and coalesces internally.
export const sendGamepadState: (sessionId: string, buttons: number,
  leftTrigger: number, rightTrigger: number, leftStickX: number,
  leftStickY: number, rightStickX: number, rightStickY: number) => boolean;
// Sunshine/Moonlight only: remove the gamepad (empty multi-controller event with
// mask 0) before the window loses focus / the session closes.
export const releaseGamepad: (sessionId: string) => boolean;
// Sunshine/Moonlight only: lift every button / recenter the sticks while keeping
// the virtual gamepad announced (neutral multi-controller event, mask 0x0001).
// No-op before the pad has arrived (never sends an arrival).
export const releaseGamepadButtons: (sessionId: string) => boolean;

// Multi-session API (docs/napi-contract.md).
// createSession() accepts protocol="vnc" (default) | "rdp" | "sunshine".
// Sunshine/Moonlight options (only honoured for protocol="sunshine"):
//   sunshineStateDir  required app-sandbox absolute path (client identity and
//                     the pinned server certificate live there); when missing
//                     the session starts and fails with state=failed,
//                     errorCode="protocol" and an error naming the directory.
//   sunshineApp       /applist title to launch (case-insensitive substring
//                     match; first app when nothing matches). Default "Desktop".
//   sunshineWidth / sunshineHeight / sunshineFps / sunshineBitrate
//                     Default 1280 / 720 / 60 / 5000 (kbps).
//   sunshineFormats   optional "h264,hevc"; empty = H.264 plus HEVC when the
//                     device has a hardware HEVC decoder.
//   sunshineEncryption optional; "none" disables Moonlight stream encryption
//                     (ENCFLG_NONE), anything else keeps ENCFLG_ALL.
//   sunshineHostCursorHidden optional (default false): the last recorded host
//                     cursor state for "local cursor" mode (the host state is
//                     process-global, cannot be queried and resets to shown when
//                     Sunshine restarts; ArkTS persists it per connection).
export const createSession: (optionsJson: string) => string;
// closeSession() is non-blocking: it detaches the session and returns CLOSED
// while a background reaper joins the thread. pendingCloses() reports how many
// such reapers have not finished yet (0 when everything is torn down).
export const closeSession: (sessionId: string) => string;
export const pendingCloses: () => number;
export const listSessions: () => string;
// sessionStatus() returns the status JSON. For protocol="sunshine" while
// state="pairing-required", its `pairing` object also carries the full
// `clientCertSha256` of this client certificate (the host-rejection error text
// shows its first 16 characters) and a `reason`
// (not-paired | host-revoked | certificate-changed | pair-failed).
export function sessionStatus(): string;
export function sessionStatus(sessionId: string): string;
export const reconnectSession: (sessionId: string) => string;
// Drops the session's expected/observed server fingerprint and reconnects
// through the same trigger as reconnectSession(). The next attempt runs with no
// pin, so it stops at trust-required and reports the fingerprint the server
// presents now; the user must confirm again and the UI then saves it and calls
// reconnectSession(). Returns "OK" or "INVALID_SESSION". Never trusts anything.
export const forgetTrustedFingerprint: (sessionId: string) => string;
// Sunshine/Moonlight only: "local cursor" mode. The host draws its cursor inside
// the video, so the client hides it (Ctrl+Alt+Shift+N shortcut) and shows the
// local system cursor; the state is process-global on the host and recorded
// client-side (sessionStatus().remoteCursorHidden). Synchronous boolean: true when
// the session is already in that state or the request was accepted (the chord is
// sent by the backend's input thread within ~2 ms); false for an unknown /
// non-Sunshine / not-connected session — in the not-connected case the desired
// state is still recorded and sent once the connection is established.
// force (optional, default false) is for the UI switch: skip the recorded-state
// comparison and always send one toggle (the record may be inverted). Without
// force the chord is only sent when the record differs (automatic alignment).
export const setRemoteCursorHidden: (sessionId: string, hidden: boolean, force?: boolean) => boolean;
// Sunshine/RDP only: session-level audio mute switch. Synchronous boolean: false
// only for an unknown / VNC session; a Sunshine/RDP session records the value and
// returns true even while not connected (every later attempt uses it).
export const setAudioMuted: (sessionId: string, muted: boolean) => boolean;
// Session recording (docs/napi-contract.md): starts the native recorder for
// this session. outPath is the output MP4 path, width/height are the remote
// frame dimensions, remoteAudio/microphone select the audio sources.
// echoCancel selects the echo-cancel mode: 0 none, 1 system (device), 2
// software (in-app speexdsp; used on PC/2in1); any other value is rejected.
// stems (boolean, default false) selects separate audio tracks: false writes
// one mixed track, true writes mixed / remote / microphone tracks (when a
// source is available). The resulting track count is reported as
// status.recording.audioTracks.
// Synchronous string; the caller parses the JSON: {"ok":true} on success or
// {"ok":false,"error":"..."} on failure (missing or mistyped arguments also
// return a JSON error). The status is exposed as sessionStatus().recording.
export const startRecording: (sessionId: string, outPath: string, width: number,
  height: number, remoteAudio: boolean, microphone: boolean,
  echoCancel: number, stems: boolean) => string;
// Asks the native recorder to stop and finalize the session's recording; same
// {"ok":true} / {"ok":false,"error":"..."} JSON string result.
export const stopRecording: (sessionId: string) => string;
// Sunshine/Moonlight only: record that the application moved to the background
// and pause a running stream. Mobile devices get a background network constraint
// and are frozen by the OS a few seconds later, which kills the stream socket.
// The latest intent is remembered per session even while connecting/reconnecting
// (such a session will not start a stream in the background and pauses right
// after connecting). The backend stops the media WITHOUT sending /cancel (the app
// on the host keeps running) and keeps the session connected
// (sessionStatus().streamPaused becomes true until the resume request is
// claimed). Synchronous boolean: true when a pause request was newly queued;
// false for an unknown / non-Sunshine session or when only the intent was
// recorded (already paused, not connected, ...).
export const pauseSunshineStream: (sessionId: string) => boolean;
// Sunshine/Moonlight only: record that the application returned to the
// foreground and resume a paused stream through the same /resume path as a
// window resize (falling back to cancel + launch only in the foreground). The
// background intent is always cleared. windowVisible (default true) gates the
// resume: false keeps the session paused because a stream started without a
// surface falls back to Buffer mode. Synchronous boolean: true when a resume
// request was newly queued; false for an unknown / non-Sunshine session, one
// that is not paused / already resuming, or windowVisible=false.
export const resumeSunshineStream: (sessionId: string, windowVisible?: boolean) => boolean;
// Sunshine/Moonlight only: answer the host-busy confirmation shown while
// sessionStatus().state == "confirm-required" (the status also carries a
// `confirm` object: kind="cancel-and-start", runningApp/runningAppName,
// targetApp/targetAppName, timeoutMs). allow=true ends the app currently
// running on the host and starts the requested one; allow=false cancels and the
// session ends with state="disconnected" + errorCode="cancelled" (error
// 「已取消：主机正在运行 <名>」). No answer within timeoutMs (30 s) is treated
// exactly like allow=false. Synchronous boolean: true when the answer was
// accepted; false for an unknown / non-Sunshine session or when the phase is no
// longer waiting. Leaving the phase clears the `confirm` object.
export const resolveSunshineConfirm: (sessionId: string, allow: boolean) => boolean;
// RDP only: set the remote CapsLock/NumLock toggle state to the given absolute
// values through the Client Synchronize Event (Sync PDU). The key events
// themselves are not forwarded on RDP. VNC is a no-op. Returns "OK" or
// "INVALID_SESSION"; the session thread performs the send.
export const syncRemoteLockState: (sessionId: string, capsLock: boolean,
  numLock: boolean) => string;
export const takeFrame: (sessionId: string, buffer: ArrayBuffer, afterVersion: number,
  forceFull: boolean) => string;
export function sendPointer(x: number, y: number, mask: number): string;
export function sendPointer(sessionId: string, x: number, y: number, mask: number): string;
// RDP only (MS-RDPEI touch screen): one finger of the touch channel. phase
// 0 = down, 1 = move, 2 = up, 3 = cancel; id 0..254 is the RDPEI externalId
// (a label FreeRDP keeps next to its own contact slot; the wire contactId is the
// slot index FreeRDP assigns); x/y desktop pixels. Returns "QUEUED" /
// "COALESCED", "NOT_CONNECTED", "NOT_READY" (the touch channel is not
// established), "UNSUPPORTED" (non-RDP), "INVALID_SESSION" or "FAIL touch: ...".
export function sendTouch(sessionId: string, phase: number, id: number, x: number,
  y: number): string;
export function sendKey(keysym: number, pressed: number): string;
export function sendKey(sessionId: string, keysym: number, pressed: number): string;
// 把手机输入法已上屏的整段文本当作按键输入发往远端（VNC=Unicode keysym 逐码点、
// RDP=Unicode 键盘事件逐 UTF-16 码元、Sunshine=UTF-8 文本事件）。返回 "QUEUED"、
// "INVALID_SESSION"、"NOT_CONNECTED" 或 "FAIL text: ..."；文本上限 64 KiB。
export function sendText(sessionId: string, text: string): string;
export const releaseSessionInput: (sessionId: string) => string;
export const setClipboard: (sessionId: string, text: string) => string;
export const takeClipboard: (sessionId: string) => string;
export function requestFullFrame(): string;
export function requestFullFrame(sessionId: string): string;
// VNC and RDP: ask the server to resize the remote desktop (VNC
// ExtendedDesktopSize / RDP DISPLAY_CONTROL). Synchronous boolean: true when
// the request was accepted and queued for the session thread, false for an
// unknown/disconnected/other-protocol session or an out-of-range size
// (VNC [1, 4096]; RDP [200, 4096]). The server's verdict is
// sessionStatus().resizeSupport.
export const requestDesktopSize: (sessionId: string, width: number,
  height: number) => boolean;
export function copyCursor(buffer: ArrayBuffer): string;
export function copyCursor(sessionId: string, buffer: ArrayBuffer): string;

// Legacy single-session API: still exported for pages that have not moved to
// the explicit-session calls yet.
export const startSession: (filesDir: string) => string;
export const stopSession: () => string;
export const copyRegion: (buffer: ArrayBuffer) => string;
export const takeRegion: (buffer: ArrayBuffer) => string;

// Remote-page presenter: the native EGL/GLES render thread bound to one
// session's XComponent(SURFACE). While attached, the renderer is the frame
// consumer — ArkTS must not call takeFrame for the same session. The third
// argument (optional) starts the renderer parked (surface created while the
// window is hidden).
export const attachRenderSurface: (sessionId: string, surfaceId: string,
  startSuspended?: boolean) => string;
// Unbinds the XComponent surface from this session's native render thread.
// surfaceId is the surface the caller currently holds (the one its XComponent
// reported): pass the same decimal string attachRenderSurface received — the id
// is uint64, so a JS number may lose precision above 2^53; a number is still
// accepted for compatibility. While the thread owns a live zero-copy source it
// only goes headless and keeps the EGL context for the next attach. The call is
// ignored when the renderer is bound to a different surface, or a rebind/retry
// for another surface is in flight — a late callback from an already replaced
// window must not black out the window attached in the meantime (returns
// 'OK:IGNORED'). A surface that is only a pending/in-flight/retry target is
// cancelled without touching the current binding. 0 (or an unparsable string)
// skips that identity check (legacy behaviour). reason is optional and only
// labels the native log lines; 'OK:NOT_ATTACHED' when the session has no
// renderer.
export const detachRenderSurface: (sessionId: string, surfaceId: string | number,
  reason?: string) => string;
// JSON stats: state/fps/uploads/skips/surface+texture size/EGL error plus the
// presented geometry (contentLeft/contentTop/contentScale/contentScaleY/
// contentW/contentH/zoom/panX/panY/maxZoom); ArkTS maps input from those
// native values. 'ERROR:NO_RENDERER' when nothing is attached.
export const renderStats: (sessionId: string) => string;
// View transform on top of the contain fit: zoom is clamped to
// [1, maxZoom], panX/panY are surface-pixel offsets from the centred position
// (clamped by the renderer while drawing). Returns 'OK' or an error string.
export const setViewTransform: (sessionId: string, zoom: number, panX: number,
  panY: number) => string;
// true parks the render thread (window hidden), false resumes it.
export const suspendRenderSurface: (sessionId: string, suspended: boolean) => string;
