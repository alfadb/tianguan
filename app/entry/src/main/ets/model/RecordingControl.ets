/**
 * Recording controls (pure logic, no SDK imports, unit-tested on the host).
 *
 * The session page's 录屏 feature splits its pure decisions out here so the host
 * unit test can exercise them without a device. The page itself requests the
 * microphone permission and drives the screen recorder.
 */

/** Which sources a recording session can capture for one protocol. */
export interface RecordingSources {
  /** Host audio (VNC carries no audio; RDP and Sunshine do). */
  remoteAudio: boolean;
  /** Local microphone; always offered, gated by runtime permission. */
  microphone: boolean;
}

/** Source availability for a session protocol; unknown protocols act like VNC. */
export function recordingSourceAvailability(protocol: string): RecordingSources {
  const remoteAudio = protocol === 'rdp' || protocol === 'sunshine';
  return { remoteAudio: remoteAudio, microphone: true };
}

/**
 * Whether 分轨录音 is in effect: both remote host audio and local microphone
 * must be selected (the source switches already enforce protocol availability).
 */
export function recordingStemsAvailable(protocol: string, wantRemote: boolean,
  wantMic: boolean): boolean {
  const sources = recordingSourceAvailability(protocol);
  return wantRemote && wantMic && sources.remoteAudio && sources.microphone;
}

/** Label of the 录屏 entry: 录屏 while idle, 停止录制 while recording. */
export function recordingMenuLabel(active: boolean): string {
  return active ? '停止录制' : '录屏';
}

function pad2(value: number): string {
  return value < 10 ? '0' + value : '' + value;
}

/** Elapsed time as "mm:ss", or "h:mm:ss" once an hour is reached. */
export function formatRecordingElapsed(ms: number): string {
  const totalSeconds = ms > 0 ? Math.floor(ms / 1000) : 0;
  const seconds = totalSeconds % 60;
  const minutes = Math.floor(totalSeconds / 60) % 60;
  const hours = Math.floor(totalSeconds / 3600);
  if (hours > 0) {
    return '' + hours + ':' + pad2(minutes) + ':' + pad2(seconds);
  }
  return pad2(minutes) + ':' + pad2(seconds);
}

/** Local-time file name: "TG-YYYYMMDD-HHmmss.mp4". */
export function recordingFileName(date: Date): string {
  return 'TG-' + date.getFullYear() + pad2(date.getMonth() + 1) + pad2(date.getDate()) +
    '-' + pad2(date.getHours()) + pad2(date.getMinutes()) + pad2(date.getSeconds()) + '.mp4';
}

/** Clamp requested toggles to what the protocol and permission allow. */
export function normalizeRecordingToggles(wantRemote: boolean, wantMic: boolean,
  protocol: string, micPermissionGranted: boolean): RecordingSources {
  const sources = recordingSourceAvailability(protocol);
  return {
    remoteAudio: wantRemote && sources.remoteAudio,
    microphone: wantMic && micPermissionGranted && sources.microphone
  };
}

/**
 * 录音回声消除模式: '2in1' 用应用内软件回声消除 (2)，
 * 'phone' / 'tablet' 用系统回声消除 (1)，其它形态不处理 (0)。
 */
export function recordingEchoCancelMode(deviceType: string): number {
  if (deviceType === '2in1') {
    return 2;
  }
  if (deviceType === 'phone' || deviceType === 'tablet') {
    return 1;
  }
  return 0;
}
