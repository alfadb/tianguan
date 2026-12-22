/**
 * Remote desktop page — one instance per session, hosted in its own independent
 * UIAbility window (RemoteAbility, launchType "multiton"; the system-assigned
 * window name is tianguanN).
 *
 * The session this page drives is NEVER guessed. The page reads its own window
 * name from its UIContext and resolves it through the AppStorage binding
 * RemoteAbility wrote before loadContent(): remote.session.<windowName> =
 * sessionId. Router params are still accepted for compatibility (legacy launch
 * paths), but a value conflicting with that binding fails closed. When neither
 * yields an id the page fails closed: the error is shown and every input path
 * stays unmounted. There is no "last window", FIFO or "first registry session"
 * fallback.
 *
 * The page is the remote picture plus a small floating bubble that can be
 * dragged anywhere inside the picture (normalised page coordinates, no
 * persistence). Tapping the bubble fans out a radial menu (手机 = 键盘 / 设置 ▸,
 * 平板 = 键盘 / 全屏 / 设置 ▸, PC = 全屏 / 设置 ▸), whose 设置 entry swaps in the
 * settings sub-fan; dragging it moves it and snaps it half out of the nearest
 * edge. The bubble and the menu buttons are siblings of the picture, so nothing
 * else covers it and their pointer events never reach the remote input. The
 * connection name belongs to the window title (set by RemoteAbility). On a
 * desktop the window's title-bar X is the disconnect path; a phone has no title
 * bar, so there the system back action ends this session and closes this window
 * instead of merely backgrounding it, through the same programmatic path the
 * connection list uses. Losing the view without either (backgrounding, another
 * window on top) still must NOT disconnect.
 *
 * Text input has exactly two entry points and never both at once. A physical
 * keyboard goes through onKeyPreIme -> handleKeyPreIme -> forwardKey (one
 * keysym per key). A phone / tablet, which has no physical keyboard, uses the
 * 键盘 menu entry: the page attaches the system input method as an IME CLIENT
 * (no editable component, no permission — see showSoftKeyboard()) and forwards
 * every string the IME commits through sendText(). While that IME session is up
 * the page holds no text at all: a committed string is never rendered, echoed
 * or logged, because it may be a password.
 *
 * Presentation (USE_GL_RENDER = true): an XComponent(SURFACE) whose surface is
 * attached, per session, to the native EGL/GLES renderer (app/native/render.cxx
 * — attachRenderSurface/detachRenderSurface). The render thread IS the frame
 * consumer: it pulls the BGRA mirror through takeFrameStruct, uploads changed
 * rectangles into one fixed texture and presents with eglSwapBuffers at the
 * surface's vsync. That path replaced the Canvas + per-frame drawImage
 * pipeline, which made RenderService cache a texture plus a Vulkan buffer per
 * picture version until the 4096 MB application GPU quota killed the process
 * (see .work/glspike/REPORT.md). ArkTS therefore never calls takeFrame in this
 * mode; it only handles status, the trust panel, the clipboard edge, input and
 * the local cursor overlay. Setting USE_GL_RENDER = false restores the Canvas
 * path unchanged (both paths must never be mounted at the same time).
 *
 * View transform (GL mode): a two-finger pinch zooms about the pinch centre
 * (zoom 1 = the contain fit, never smaller) and a two-finger drag pans; both go
 * through the native setViewTransform (coalesced to one call per frame-ish) and
 * are clamped again by the renderer. Input mapping does not recompute the
 * contain rectangle: it converts vp to surface pixels and uses the geometry the
 * renderer reports in renderStats (contentLeft/contentTop/contentScale*), so
 * clicks and the local cursor stay exact at any zoom/pan. A session
 * (re)connect, a surface attach or a resolution change resets the transform to
 * the contain fit, and a window resize re-clamps the pan to the new surface.
 * Two-finger touches are never forwarded as remote pointer input: a
 * single-finger touch only presses the remote button after a short delay, so
 * the second finger of a pinch can no longer turn that press into a click.
 * Three or more fingers are ignored completely (no view transform, no remote
 * pointer event): those sequences belong to the system.
 *
 * Everything talks to the native layer through diag/SessionApi.ets with THIS
 * session's id; the status is parsed as JSON per docs/napi-contract.md (never
 * the legacy "key=value" text). The 250 ms poll (30 ms on the Canvas path)
 * drives the status text, the trust-required panel, the Sunshine
 * pairing-required (pairing code) panel and the clipboard edge
 * (clipboard.version -> clipboard/TianguanClipboard); frames no longer depend
 * on it in the GL mode. The local cursor follows pointer events directly; the
 * poll only re-places it after a shape or size change. Two 2 s debug-level
 * hilog summaries report the render statistics ("TianguanPerf") and the poll
 * stage timings ("TianguanPoll": sessionStatus / applyStatus /
 * pollRenderStats). The poll slows to 1 s
 * (status only) while the page is hidden, and the native renderer is parked
 * for that time.
 */
import { abilityAccessCtrl, bundleManager, common, Permissions,
  PermissionRequestResult } from '@kit.AbilityKit';
import type { Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { image } from '@kit.ImageKit';
import { deviceInfo, systemDateTime } from '@kit.BasicServicesKit';
import { inputMethod } from '@kit.IMEKit';
import { KeyCode } from '@ohos.multimodalInput.keyCode';
import pointer from '@ohos.multimodalInput.pointer';
import { display, window } from '@kit.ArkUI';
import { fileIo as fs, fileUri } from '@kit.CoreFileKit';
import { photoAccessHelper } from '@kit.MediaLibraryKit';
import {
  copyCursor, forgetTrustedFingerprint, parseFrameMeta, reconnectSession,
  releaseSessionInput,
  requestFullFrame, requestDesktopSize, sendKey, sendPointer, sendText,
  sendTouch,
  sessionStatus,
  startRecording, stopRecording,
  pauseSunshineStream, resumeSunshineStream, resolveSunshineConfirm,
  takeFrameRaw,
  attachRenderSurface, detachRenderSurface, renderStats, setViewTransform, suspendRenderSurface,
  syncRemoteLockState, setRemoteCursorHidden, setAudioMuted, logLine, releaseGamepad,
  releaseGamepadButtons, sendGamepadState,
  SESSION_STATE_CONNECTED, SESSION_STATE_DISCONNECTED, SESSION_STATE_FAILED,
  SESSION_STATE_TRUST_REQUIRED,
  SESSION_STATE_PAIRING_REQUIRED, SESSION_STATE_CONFIRM_REQUIRED,
  SESSION_ERROR_SESSION_TAKEN_OVER, SESSION_ERROR_PAIR_FAILED,
  SESSION_ERROR_CANCELLED
} from '../diag/SessionApi';
import type { CursorInfo, FrameMeta, SessionPerfInfo, SessionStatus } from '../diag/SessionApi';
import {
  findSession, markWindowOpen, markWindowVisible, closeSessionById,
  addSessionsListener, removeSessionsListener, vncEndpointSessionCount,
  APP_FOREGROUND_KEY
} from '../model/SessionRegistry';
import type { SessionsChangeListener } from '../model/SessionRegistry';
import {
  findConnection, pinKeyFor, readTrustedFingerprint, trustFingerprint, upsertConnection,
  ORIENTATION_LANDSCAPE, ORIENTATION_PORTRAIT
} from '../model/ConnectionStore';
import type { ConnectionEntry } from '../model/ConnectionStore';
import { onRemoteClipboardVersion, clipboardRegisterSession,
  clipboardUnregisterSession, clipboardSetSessionVisible,
  clipboardRequestReadPermission, readLocalClipboardTextOnce,
  utf8Length } from '../clipboard/TianguanClipboard';
import { closeRemoteWindow, rememberSessionOrientation, remoteReopenKeyForSession,
  sessionKeyForWindow } from '../windows/RemoteWindows';
import { selectSunshineMode } from '../model/SunshineResolutions';
import { containGeometry, pointInPicture, remotePointInPicture, hidesSystemPointer } from '../model/PictureGeometry';
import type { PictureGeometry } from '../model/PictureGeometry';
import { bubbleMenuAnglesFor, bubbleMenuSpanFor,
  fanButtonX, fanButtonY, mainBubbleMenuEntries, menuSymbolName,
  settingsSubmenuEntries } from '../model/BubbleMenu';
import type { BubbleMenuEntry } from '../model/BubbleMenu';
import { recordingSourceAvailability, recordingMenuLabel, formatRecordingElapsed,
  recordingFileName, normalizeRecordingToggles, recordingEchoCancelMode,
  recordingStemsAvailable } from '../model/RecordingControl';
import { isGamepadIdentifyKey, isGamepadKeyCode, isGamepadProbeKey,
  shouldUnmarkGamepadDevice } from '../model/GamepadKeys';
import { applyGamepadAxis, applyGamepadKey, emptyGamepadRaw, gamepadOutOf,
  keepsGamepadOnRelease, sameGamepadOut } from '../model/Gamepad';
import type { GamepadOut, GamepadRaw } from '../model/Gamepad';
import { planTextTyping, TEXT_DUP_GAP_MS } from '../model/TextTyping';

const DOMAIN: number = 0x0000;
const TAG: string = 'TianguanDiag';
/** Runtime permission for the local microphone recording source. */
const RECORDING_MICROPHONE_PERMISSION: Permissions = 'ohos.permission.MICROPHONE';
// Raw gamepad-event probe. This round it is always on for Sunshine sessions; a
// later round can turn it into a user setting without touching the handlers.
const GAMEPAD_PROBE_ENABLED: boolean = true;
const GAMEPAD_PROBE_TAG: string = 'TianguanGamepad';
/** 1 s rate-limit window of one (prefix, code, type) probe line group. */
interface ProbeWindow {
  startMs: number;
  lines: number;
  suppressed: number;
}
/** status.recording object of a session (see app/native/recorder.h). */
interface RecordingStatusInfo {
  state?: string;
  elapsedMs?: number;
  path?: string;
  width?: number;
  height?: number;
  error?: string;
}
/** SessionStatus extended with the additive recording field. */
interface SessionStatusWithRecording extends SessionStatus {
  recording?: RecordingStatusInfo;
}
/** startRecording / stopRecording reply JSON: {"ok":true} or {"ok":false,"error":"..."}. */
interface RecordingCommandReply {
  ok?: boolean;
  error?: string;
}
// Presentation switch: true = XComponent(SURFACE) + native EGL renderer (the
// default), false = the previous Canvas + per-frame drawImage path (kept for
// comparison and rollback; it leaks one RenderService texture per frame on
// this HarmonyOS build). Only one path is ever mounted.
const USE_GL_RENDER: boolean = true;
// Status poll while visible. The GL path needs no frame polling (the native
// renderer pulls frames itself), so it only watches status/cursor/clipboard;
// the Canvas path keeps its historical 30 ms frame cadence.
const POLL_INTERVAL_MS: number = USE_GL_RENDER ? 250 : 30;
// UI input-lag probe (diagnostics only): mouse delivery latency, summarised in
// one WARN line per 5 s window (see Remote.probeInputLag). Nothing is logged
// per event and no pointer handling depends on it.
const UI_LAG_WINDOW_MS: number = 5000;
// p95 uses at most this many samples per window (the first ones); avg, min,
// max and the sample count use every event. Bounded so the array never grows.
const UI_LAG_P95_SAMPLES: number = 200;
// Minimum baseline age (ms) for the info panel's byte-rate differencing window:
// rates refresh on the first status poll at least this far past the baseline.
const PERF_RATE_WINDOW_MS: number = 1000;
// Two-finger view gestures (GL mode only). setViewTransform is a synchronous
// NAPI call, so gesture updates are coalesced to at most one call per interval
// instead of one per onActionUpdate.
const VIEW_SEND_INTERVAL_MS: number = 33;
// After a transform reset a poll can still return stats produced BEFORE the
// reset; for this long the local zoom/pan must not be re-adopted from them.
const VIEW_SYNC_GUARD_MS: number = 600;
// Used until the renderer reports its own maxZoom.
const MAX_VIEW_ZOOM_FALLBACK: number = 4;
// Touch path only: a single finger does not press the remote button on
// TouchType.Down. The press is deferred until the touch's intent is known:
//   - Move past TAP_SLOP_VP   -> left-button drag (press, then the moves)
//   - Up while still pending  -> quick tap (press + release together)
//   - hold still for LONG_PRESS_MS -> right click, the phone's only way to
//     open a remote context menu and paste without a physical keyboard
// A second finger cancels the pending press for the whole gesture (pressing on
// Down and releasing when the pinch started was one complete click on the
// remote: the reported "pinch clicks the remote desktop" bug).
const LONG_PRESS_MS: number = 550;
// Finger travel (vp) that turns a pending tap into a left-button drag. Below
// it the touch is still a tap or a long press; the long-press timer re-checks
// it when it fires, so a drag can never turn into a right click.
const TAP_SLOP_VP: number = 3;
// Three or more fingers belong to the system (screenshot, split screen, ...):
// from a third finger until every finger is up this page neither transforms
// the view nor sends any remote pointer event.
const MIN_BLOCKED_FINGERS: number = 3;
// RDP 触控屏模式: the Down of a one-finger touch is held for this long before
// it is injected. The second finger of a pinch lands inside the window, so the
// pinch cancels the held Down before anything reached the remote: releasing an
// already injected Down (TouchEnd) is what the remote reads as one complete
// click. Inside the window a Move only updates the held point and an Up is a
// quick tap (Down immediately followed by Up).
const TOUCH_INJECT_TAP_WINDOW_MS: number = 70;
// PC turns one physical mouse action into a real MouseEvent AND a synthetic
// TouchEvent on the same component; handling both forwarded the click twice.
// Only that one touch is the mouse's duplicate, so it is dropped when it
// arrives within this window of the last real MouseEvent and starts no further
// than MOUSE_TOUCH_DEDUPE_VP (vp) from the mouse point. A real finger on a
// touchscreen is neither that close nor that close in time to a mouse action,
// and two or more fingers never have a mouse counterpart at all. RDP 触控屏
// 模式 does not use this time/distance rule: its branch runs before it and
// rejects a mouse-derived touch by the event's source (isPointerDerivedTouch),
// so a real finger is never mistaken for the mouse's copy.
const MOUSE_TOUCH_DEDUPE_MS: number = 150;
const MOUSE_TOUCH_DEDUPE_VP: number = 10;

// --- Keyboard keyCode -> X11 keysym ----------------------------------------
// Keyboard / editing / browser / app-launch keys that this page forwards while
// a session is connected. System navigation and device-control keys (volume,
// brightness, media playback, camera, ...) are deliberately absent and are
// passed through to the platform instead (SYSTEM_NAV_KEYS / DEVICE_CONTROL_KEYS
// below). Anything else that is absent (pure modifiers such as Fn, TV/vendor
// keys, newer evdev-only keysyms) is passed through to the platform and
// logged, not swallowed. See app/README.md for the per-key coverage and the
// "not forwarded on RDP" list.
const KEYCODE_KEYSYM: Map<number, number> = new Map<number, number>([
  [KeyCode.KEYCODE_SEARCH, 0x1008ff1b], // XF86XK_Search
  // Main block: digits, letters, punctuation (US layout; the shifted symbol is
  // produced locally by shiftedKeysym()).
  [KeyCode.KEYCODE_0, 0x30], // XK_0
  [KeyCode.KEYCODE_1, 0x31], // XK_1
  [KeyCode.KEYCODE_2, 0x32], // XK_2
  [KeyCode.KEYCODE_3, 0x33], // XK_3
  [KeyCode.KEYCODE_4, 0x34], // XK_4
  [KeyCode.KEYCODE_5, 0x35], // XK_5
  [KeyCode.KEYCODE_6, 0x36], // XK_6
  [KeyCode.KEYCODE_7, 0x37], // XK_7
  [KeyCode.KEYCODE_8, 0x38], // XK_8
  [KeyCode.KEYCODE_9, 0x39], // XK_9
  [KeyCode.KEYCODE_STAR, 0x2a], // XK_asterisk
  [KeyCode.KEYCODE_POUND, 0x23], // XK_numbersign
  [KeyCode.KEYCODE_DPAD_UP, 0xff52], // XK_Up
  [KeyCode.KEYCODE_DPAD_DOWN, 0xff54], // XK_Down
  [KeyCode.KEYCODE_DPAD_LEFT, 0xff51], // XK_Left
  [KeyCode.KEYCODE_DPAD_RIGHT, 0xff53], // XK_Right
  [KeyCode.KEYCODE_DPAD_CENTER, 0xff0d], // XK_Return
  [KeyCode.KEYCODE_A, 0x61], // XK_a
  [KeyCode.KEYCODE_B, 0x62], // XK_b
  [KeyCode.KEYCODE_C, 0x63], // XK_c
  [KeyCode.KEYCODE_D, 0x64], // XK_d
  [KeyCode.KEYCODE_E, 0x65], // XK_e
  [KeyCode.KEYCODE_F, 0x66], // XK_f
  [KeyCode.KEYCODE_G, 0x67], // XK_g
  [KeyCode.KEYCODE_H, 0x68], // XK_h
  [KeyCode.KEYCODE_I, 0x69], // XK_i
  [KeyCode.KEYCODE_J, 0x6a], // XK_j
  [KeyCode.KEYCODE_K, 0x6b], // XK_k
  [KeyCode.KEYCODE_L, 0x6c], // XK_l
  [KeyCode.KEYCODE_M, 0x6d], // XK_m
  [KeyCode.KEYCODE_N, 0x6e], // XK_n
  [KeyCode.KEYCODE_O, 0x6f], // XK_o
  [KeyCode.KEYCODE_P, 0x70], // XK_p
  [KeyCode.KEYCODE_Q, 0x71], // XK_q
  [KeyCode.KEYCODE_R, 0x72], // XK_r
  [KeyCode.KEYCODE_S, 0x73], // XK_s
  [KeyCode.KEYCODE_T, 0x74], // XK_t
  [KeyCode.KEYCODE_U, 0x75], // XK_u
  [KeyCode.KEYCODE_V, 0x76], // XK_v
  [KeyCode.KEYCODE_W, 0x77], // XK_w
  [KeyCode.KEYCODE_X, 0x78], // XK_x
  [KeyCode.KEYCODE_Y, 0x79], // XK_y
  [KeyCode.KEYCODE_Z, 0x7a], // XK_z
  [KeyCode.KEYCODE_COMMA, 0x2c], // XK_comma
  [KeyCode.KEYCODE_PERIOD, 0x2e], // XK_period
  [KeyCode.KEYCODE_ALT_LEFT, 0xffe9], // XK_Alt_L
  [KeyCode.KEYCODE_ALT_RIGHT, 0xffea], // XK_Alt_R
  [KeyCode.KEYCODE_SHIFT_LEFT, 0xffe1], // XK_Shift_L
  [KeyCode.KEYCODE_SHIFT_RIGHT, 0xffe2], // XK_Shift_R
  [KeyCode.KEYCODE_TAB, 0xff09], // XK_Tab
  [KeyCode.KEYCODE_SPACE, 0x20], // XK_space
  [KeyCode.KEYCODE_EXPLORER, 0x1008ff2e], // XF86XK_WWW (the SDK's web/explorer launch key)
  [KeyCode.KEYCODE_ENVELOPE, 0x1008ff19], // XF86XK_Mail
  [KeyCode.KEYCODE_ENTER, 0xff0d], // XK_Return
  [KeyCode.KEYCODE_DEL, 0xff08], // XK_BackSpace
  [KeyCode.KEYCODE_GRAVE, 0x60], // XK_grave
  [KeyCode.KEYCODE_MINUS, 0x2d], // XK_minus
  [KeyCode.KEYCODE_EQUALS, 0x3d], // XK_equal
  [KeyCode.KEYCODE_LEFT_BRACKET, 0x5b], // XK_bracketleft
  [KeyCode.KEYCODE_RIGHT_BRACKET, 0x5d], // XK_bracketright
  [KeyCode.KEYCODE_BACKSLASH, 0x5c], // XK_backslash
  [KeyCode.KEYCODE_SEMICOLON, 0x3b], // XK_semicolon
  [KeyCode.KEYCODE_APOSTROPHE, 0x27], // XK_apostrophe
  [KeyCode.KEYCODE_SLASH, 0x2f], // XK_slash
  [KeyCode.KEYCODE_AT, 0x40], // XK_at
  [KeyCode.KEYCODE_PLUS, 0x2b], // XK_plus
  [KeyCode.KEYCODE_MENU, 0xff67], // XK_Menu
  [KeyCode.KEYCODE_PAGE_UP, 0xff55], // XK_Prior
  [KeyCode.KEYCODE_PAGE_DOWN, 0xff56], // XK_Next
  [KeyCode.KEYCODE_ESCAPE, 0xff1b], // XK_Escape
  [KeyCode.KEYCODE_FORWARD_DEL, 0xffff], // XK_Delete
  [KeyCode.KEYCODE_CTRL_LEFT, 0xffe3], // XK_Control_L
  [KeyCode.KEYCODE_CTRL_RIGHT, 0xffe4], // XK_Control_R
  [KeyCode.KEYCODE_CAPS_LOCK, 0xffe5], // XK_Caps_Lock
  [KeyCode.KEYCODE_SCROLL_LOCK, 0xff14], // XK_Scroll_Lock
  [KeyCode.KEYCODE_META_LEFT, 0xffeb], // XK_Super_L
  [KeyCode.KEYCODE_META_RIGHT, 0xffec], // XK_Super_R
  [KeyCode.KEYCODE_SYSRQ, 0xff61], // XK_Print
  [KeyCode.KEYCODE_BREAK, 0xff6b], // XK_Break
  [KeyCode.KEYCODE_MOVE_HOME, 0xff50], // XK_Home
  [KeyCode.KEYCODE_MOVE_END, 0xff57], // XK_End
  [KeyCode.KEYCODE_INSERT, 0xff63], // XK_Insert
  [KeyCode.KEYCODE_FORWARD, 0x1008ff27], // XF86XK_Forward
  // Function keys.
  [KeyCode.KEYCODE_F1, 0xffbe], // XK_F1
  [KeyCode.KEYCODE_F2, 0xffbf], // XK_F2
  [KeyCode.KEYCODE_F3, 0xffc0], // XK_F3
  [KeyCode.KEYCODE_F4, 0xffc1], // XK_F4
  [KeyCode.KEYCODE_F5, 0xffc2], // XK_F5
  [KeyCode.KEYCODE_F6, 0xffc3], // XK_F6
  [KeyCode.KEYCODE_F7, 0xffc4], // XK_F7
  [KeyCode.KEYCODE_F8, 0xffc5], // XK_F8
  [KeyCode.KEYCODE_F9, 0xffc6], // XK_F9
  [KeyCode.KEYCODE_F10, 0xffc7], // XK_F10
  [KeyCode.KEYCODE_F11, 0xffc8], // XK_F11
  [KeyCode.KEYCODE_F12, 0xffc9], // XK_F12
  [KeyCode.KEYCODE_NUM_LOCK, 0xff7f], // XK_Num_Lock
  // Numeric keypad (every NUMPAD_* key the platform reports; X11 has no
  // separate KP_Comma, so NUMPAD_COMMA uses XK_KP_Separator).
  [KeyCode.KEYCODE_NUMPAD_0, 0xffb0], // XK_KP_0
  [KeyCode.KEYCODE_NUMPAD_1, 0xffb1], // XK_KP_1
  [KeyCode.KEYCODE_NUMPAD_2, 0xffb2], // XK_KP_2
  [KeyCode.KEYCODE_NUMPAD_3, 0xffb3], // XK_KP_3
  [KeyCode.KEYCODE_NUMPAD_4, 0xffb4], // XK_KP_4
  [KeyCode.KEYCODE_NUMPAD_5, 0xffb5], // XK_KP_5
  [KeyCode.KEYCODE_NUMPAD_6, 0xffb6], // XK_KP_6
  [KeyCode.KEYCODE_NUMPAD_7, 0xffb7], // XK_KP_7
  [KeyCode.KEYCODE_NUMPAD_8, 0xffb8], // XK_KP_8
  [KeyCode.KEYCODE_NUMPAD_9, 0xffb9], // XK_KP_9
  [KeyCode.KEYCODE_NUMPAD_DIVIDE, 0xffaf], // XK_KP_Divide
  [KeyCode.KEYCODE_NUMPAD_MULTIPLY, 0xffaa], // XK_KP_Multiply
  [KeyCode.KEYCODE_NUMPAD_SUBTRACT, 0xffad], // XK_KP_Subtract
  [KeyCode.KEYCODE_NUMPAD_ADD, 0xffab], // XK_KP_Add
  [KeyCode.KEYCODE_NUMPAD_DOT, 0xffae], // XK_KP_Decimal
  [KeyCode.KEYCODE_NUMPAD_COMMA, 0xffac], // XK_KP_Separator
  [KeyCode.KEYCODE_NUMPAD_ENTER, 0xff8d], // XK_KP_Enter
  [KeyCode.KEYCODE_NUMPAD_EQUALS, 0xffbd], // XK_KP_Equal
  [KeyCode.KEYCODE_NUMPAD_LEFT_PAREN, 0x28], // XK_parenleft
  [KeyCode.KEYCODE_NUMPAD_RIGHT_PAREN, 0x29], // XK_parenright
  // 2600-block: language/IME keys, edit/navigation, browser/app-launch, F13..F24.
  [KeyCode.KEYCODE_ZENKAKU_HANKAKU, 0xff2a], // XK_Zenkaku_Hankaku
  [KeyCode.KEYCODE_RO, 0xff24], // XK_Romaji
  [KeyCode.KEYCODE_KATAKANA, 0xff26], // XK_Katakana
  [KeyCode.KEYCODE_HIRAGANA, 0xff25], // XK_Hiragana
  [KeyCode.KEYCODE_HENKAN, 0xff23], // XK_Henkan
  [KeyCode.KEYCODE_KATAKANA_HIRAGANA, 0xff27], // XK_Hiragana_Katakana
  [KeyCode.KEYCODE_MUHENKAN, 0xff22], // XK_Muhenkan
  [KeyCode.KEYCODE_LINEFEED, 0xff0a], // XK_Linefeed
  [KeyCode.KEYCODE_NUMPAD_PLUSMINUS, 0xb1], // XK_plusminus
  [KeyCode.KEYCODE_HANGUEL, 0xff31], // XK_Hangul
  [KeyCode.KEYCODE_HANJA, 0xff34], // XK_Hangul_Hanja
  [KeyCode.KEYCODE_YEN, 0xa5], // XK_yen
  [KeyCode.KEYCODE_STOP, 0x1008ff28], // XF86XK_Stop
  [KeyCode.KEYCODE_AGAIN, 0xff66], // XK_Redo
  [KeyCode.KEYCODE_UNDO, 0xff65], // XK_Undo
  [KeyCode.KEYCODE_COPY, 0x1008ff57], // XF86XK_Copy
  [KeyCode.KEYCODE_OPEN, 0x1008ff6b], // XF86XK_Open
  [KeyCode.KEYCODE_PASTE, 0x1008ff6d], // XF86XK_Paste
  [KeyCode.KEYCODE_FIND, 0xff68], // XK_Find
  [KeyCode.KEYCODE_CUT, 0x1008ff58], // XF86XK_Cut
  [KeyCode.KEYCODE_HELP, 0xff6a], // XK_Help
  [KeyCode.KEYCODE_CALC, 0x1008ff1d], // XF86XK_Calculator
  [KeyCode.KEYCODE_BOOKMARKS, 0x1008ff30], // XF86XK_Favorites
  [KeyCode.KEYCODE_REFRESH, 0x1008ff29], // XF86XK_Refresh
  [KeyCode.KEYCODE_SCROLLUP, 0x1008ff78], // XF86XK_ScrollUp
  [KeyCode.KEYCODE_SCROLLDOWN, 0x1008ff79], // XF86XK_ScrollDown
  [KeyCode.KEYCODE_NEW, 0x1008ff68], // XF86XK_New
  [KeyCode.KEYCODE_REDO, 0xff66], // XK_Redo
  [KeyCode.KEYCODE_CLOSE, 0x1008ff56], // XF86XK_Close
  [KeyCode.KEYCODE_PRINT, 0xff61], // XK_Print
  [KeyCode.KEYCODE_FINANCE, 0x1008ff3c], // XF86XK_Finance
  [KeyCode.KEYCODE_CANCEL, 0xff69], // XK_Cancel
  [KeyCode.KEYCODE_SEND, 0x1008ff7b], // XF86XK_Send
  [KeyCode.KEYCODE_REPLY, 0x1008ff72], // XF86XK_Reply
  [KeyCode.KEYCODE_FORWARDMAIL, 0x1008ff90], // XF86XK_MailForward
  [KeyCode.KEYCODE_SAVE, 0x1008ff77], // XF86XK_Save
  [KeyCode.KEYCODE_DOCUMENTS, 0x1008ff5b], // XF86XK_Documents
  [KeyCode.KEYCODE_FULL_SCREEN, 0x1008ffb8], // XF86XK_FullScreen
  [KeyCode.KEYCODE_CD, 0x1008ff53], // XF86XK_CD
  [KeyCode.KEYCODE_VIDEO, 0x1008ff87], // XF86XK_Video
  [KeyCode.KEYCODE_MEMO, 0x1008ff1e], // XF86XK_Memo
  [KeyCode.KEYCODE_CALENDAR, 0x1008ff20], // XF86XK_Calendar
  [KeyCode.KEYCODE_GAMES, 0x1008ff5e], // XF86XK_Game
  [KeyCode.KEYCODE_ZOOMIN, 0x1008ff8b], // XF86XK_ZoomIn
  [KeyCode.KEYCODE_ZOOMOUT, 0x1008ff8c], // XF86XK_ZoomOut
  [KeyCode.KEYCODE_WORDPROCESSOR, 0x1008ff89], // XF86XK_Word
  [KeyCode.KEYCODE_SPREADSHEET, 0x1008ff5c], // XF86XK_Excel
  [KeyCode.KEYCODE_NEWS, 0x1008ff69], // XF86XK_News
  [KeyCode.KEYCODE_MESSENGER, 0x1008ff8e], // XF86XK_Messenger
  [KeyCode.KEYCODE_SPELLCHECK, 0x1008ff7c], // XF86XK_Spell
  [KeyCode.KEYCODE_IMAGES, 0x1008ff91], // XF86XK_Pictures
  [KeyCode.KEYCODE_XFER, 0x1008ff8a], // XF86XK_Xfer
  [KeyCode.KEYCODE_MSDOS, 0x1008ff5a], // XF86XK_DOS
  [KeyCode.KEYCODE_COMPUTER, 0x1008ff33], // XF86XK_MyComputer
  [KeyCode.KEYCODE_F13, 0xffca], // XK_F13
  [KeyCode.KEYCODE_F14, 0xffcb], // XK_F14
  [KeyCode.KEYCODE_F15, 0xffcc], // XK_F15
  [KeyCode.KEYCODE_F16, 0xffcd], // XK_F16
  [KeyCode.KEYCODE_F17, 0xffce], // XK_F17
  [KeyCode.KEYCODE_F18, 0xffcf], // XK_F18
  [KeyCode.KEYCODE_F19, 0xffd0], // XK_F19
  [KeyCode.KEYCODE_F20, 0xffd1], // XK_F20
  [KeyCode.KEYCODE_F21, 0xffd2], // XK_F21
  [KeyCode.KEYCODE_F22, 0xffd3], // XK_F22
  [KeyCode.KEYCODE_F23, 0xffd4], // XK_F23
  [KeyCode.KEYCODE_F24, 0xffd5], // XK_F24
]);

// With NumLock OFF the numeric keypad carries its navigation meaning. VNC
// forwards final keysyms and never applies its own NumLock, so the mapping must
// happen locally. Arithmetic keys, Enter and Equal are not translated.
const NUMPAD_NAV_KEYSYM: Map<number, number> = new Map<number, number>([
  [KeyCode.KEYCODE_NUMPAD_0, 0xff63], // XK_Insert
  [KeyCode.KEYCODE_NUMPAD_1, 0xff57], // XK_End
  [KeyCode.KEYCODE_NUMPAD_2, 0xff54], // XK_Down
  [KeyCode.KEYCODE_NUMPAD_3, 0xff56], // XK_Page_Down
  [KeyCode.KEYCODE_NUMPAD_4, 0xff51], // XK_Left
  [KeyCode.KEYCODE_NUMPAD_5, 0xff58], // XK_Begin
  [KeyCode.KEYCODE_NUMPAD_6, 0xff53], // XK_Right
  [KeyCode.KEYCODE_NUMPAD_7, 0xff50], // XK_Home
  [KeyCode.KEYCODE_NUMPAD_8, 0xff52], // XK_Up
  [KeyCode.KEYCODE_NUMPAD_9, 0xff55], // XK_Page_Up
  [KeyCode.KEYCODE_NUMPAD_DOT, 0xffff] // XK_Delete
]);

// Remaining keys without a keysym / sendKey failures are logged at most once
// per key per interval; key repeats must not flood the log.
const KEY_LOG_INTERVAL_MS: number = 2000;
// Keysyms of the keys the system input method asks for by name instead of as
// text: deleteLeft / deleteRight arrive as a COUNT and sendFunctionKey as a
// type, and both have to become ordinary key events on the wire (the physical
// keyboard's own keysym table is not involved: there is no local key event).
const IME_KEYSYM_BACKSPACE: number = 0xff08; // XK_BackSpace
const IME_KEYSYM_RETURN: number = 0xff0d; // XK_Return
const IME_KEYSYM_DELETE: number = 0xffff; // XK_Delete
// System navigation / power keys belong to the platform, not to the remote
// keyboard. handleKeyPreIme returns false for them before anything else, and
// they are deliberately absent from KEYCODE_KEYSYM: back must keep driving
// onBackPress (ending this session), home / power menu / recents keep their
// system behaviour. KEYCODE_VIRTUAL_MULTITASK is the platform's multi-task key
// (same category, outside the 0..41 block).
const SYSTEM_NAV_KEYS: Set<number> = new Set<number>([
  KeyCode.KEYCODE_BACK,
  KeyCode.KEYCODE_HOME,
  KeyCode.KEYCODE_POWER,
  KeyCode.KEYCODE_VIRTUAL_MULTITASK
]);
// Device-control keys stay local for the same reason: the remote's audio plays
// on this device (so its volume key must change the local volume), HarmonyOS
// does not let an app reliably suppress these system defaults, and VNC has no
// audio at all. They are not mapped, not forwarded and not swallowed:
// handleKeyPreIme returns false so the system performs its normal action.
// Browser / app-launch / editing keys are NOT in this set and stay forwarded;
// see the KEYCODE_KEYSYM table above.
const DEVICE_CONTROL_KEYS: Set<number> = new Set<number>([
  KeyCode.KEYCODE_VOLUME_UP,
  KeyCode.KEYCODE_VOLUME_DOWN,
  KeyCode.KEYCODE_VOLUME_MUTE,
  KeyCode.KEYCODE_MUTE,
  KeyCode.KEYCODE_BRIGHTNESS_UP,
  KeyCode.KEYCODE_BRIGHTNESS_DOWN,
  KeyCode.KEYCODE_BRIGHTNESS_CYCLE,
  KeyCode.KEYCODE_BRIGHTNESS_ZERO,
  KeyCode.KEYCODE_BRIGHTNESS_MIN,
  KeyCode.KEYCODE_BRIGHTNESS_MAX,
  KeyCode.KEYCODE_BRIGHTNESS_TOGGLE,
  KeyCode.KEYCODE_MEDIA_PLAY_PAUSE,
  KeyCode.KEYCODE_MEDIA_PLAY,
  KeyCode.KEYCODE_MEDIA_PAUSE,
  KeyCode.KEYCODE_MEDIA_STOP,
  KeyCode.KEYCODE_MEDIA_NEXT,
  KeyCode.KEYCODE_MEDIA_PREVIOUS,
  KeyCode.KEYCODE_MEDIA_REWIND,
  KeyCode.KEYCODE_MEDIA_FAST_FORWARD,
  KeyCode.KEYCODE_MEDIA_CLOSE,
  KeyCode.KEYCODE_MEDIA_EJECT,
  KeyCode.KEYCODE_MEDIA_RECORD,
  KeyCode.KEYCODE_MEDIA_REPEAT,
  KeyCode.KEYCODE_PLAYPAUSE,
  KeyCode.KEYCODE_PLAY,
  KeyCode.KEYCODE_PREVIOUS,
  KeyCode.KEYCODE_STOPCD,
  KeyCode.KEYCODE_SHUFFLE,
  KeyCode.KEYCODE_AUDIO,
  KeyCode.KEYCODE_BASSBOOST,
  KeyCode.KEYCODE_EJECTCLOSECD,
  KeyCode.KEYCODE_SLEEP,
  KeyCode.KEYCODE_WAKEUP,
  KeyCode.KEYCODE_SUSPEND,
  KeyCode.KEYCODE_SCREENSAVER,
  KeyCode.KEYCODE_KBDILLUM_TOGGLE,
  KeyCode.KEYCODE_KBDILLUM_UP,
  KeyCode.KEYCODE_KBDILLUM_DOWN,
  KeyCode.KEYCODE_CAMERA
]);

// --- Floating bubble and radial menu ---------------------------------------
// A small dark translucent bubble floating over the picture, the only local
// window-action entry point on mouse and touch alike. It is a sibling of
// remote_area inside the outer Stack, never a child, so its pointer events
// cannot reach the remote pointer / key paths. Tapping it fans the buttons out
// along an arc; dragging it moves it inside the picture. All sizes are vp.
//
// There is deliberately no full-width top-edge hot zone and no intro auto-show:
// a hover-summoned bar appears too easily and covers the remote content along
// the picture's top edge (a remote browser's tab strip, for example). The old
// horizontal operation bar and its "固定" state are gone: a menu that is one
// tap away at all times needs no pinning.
const BUBBLE_DIAMETER_VP: number = 44;
const BUBBLE_RADIUS_VP: number = BUBBLE_DIAMETER_VP / 2;
// A new session starts with the bubble fully visible in the bottom-right
// corner, 24 vp clear of the right and bottom edges (its centre is one radius
// plus that gap away from each edge). It is NOT snapped at startup.
const BUBBLE_DEFAULT_MARGIN_VP: number = 24;
// Movement past this vp is a drag, not a tap. Tap and pan are mutually
// exclusive gestures, so a tap can never drag and a drag can never tap.
const BUBBLE_DRAG_SLOP_VP: number = 8;
// Release this close to an edge and the bubble snaps to it.
const BUBBLE_EDGE_SNAP_VP: number = 24;
// A snapped bubble keeps its centre this far INSIDE the picture instead of
// exactly on the edge: at 6 vp the outer pixels still sat on the system
// window-resize border and a drag started there was taken by the system; 10 vp
// leaves a comfortable grab area while the visible shape is still a large
// part-circle hugging the edge.
const BUBBLE_EDGE_INSET_VP: number = 10;
const BUBBLE_REST_OPACITY: number = 0.5;
const BUBBLE_ACTIVE_OPACITY: number = 0.9;
const BUBBLE_EDGE_OPACITY: number = 0.3;
// While the soft keyboard is up the picture is translated up by the distance
// that keeps the last tapped point this far above the keyboard's top edge.
// 64 vp covers the IME candidate bar (140 px above the key area on the phone)
// and the input box itself.
const KEYBOARD_SHIFT_MARGIN_VP: number = 64;
// A tap older than this is no reason to move the picture when the keyboard
// opens.
const KEYBOARD_SHIFT_TAP_WINDOW_MS: number = 60000;
// Per-session bubble position in AppStorage: "fx,fy,edge" (edge '' = free).
// Read on the first layout, written after a drag/snap and on relayout, and
// removed when the session ends (kept across a phone minimize -> reopen).
const BUBBLE_STORE_PREFIX: string = 'remote.bubble.';
// Radial menu geometry: circular buttons on an arc around the bubble. VNC/RDP
// keep the historical 76 vp radius / 44 vp buttons (visual unchanged). A Sunshine
// session uses slightly larger buttons (50 vs 44 vp, +14 %) and a longer arc
// radius: the default bubble sits near the bottom-right corner, where the
// picture edge limits the fan to ~90 deg; the longer radius keeps the four main
// buttons well apart inside that window. Both fans share the radius.
const BUBBLE_MENU_RADIUS_VP: number = 76;
const BUBBLE_MENU_BUTTON_VP: number = 44;
const BUBBLE_MENU_RADIUS_LARGE_VP: number = 112;
const BUBBLE_MENU_BUTTON_LARGE_VP: number = 50;
// When the preferred radius has no layout whose buttons are all inside the
// picture without touching each other (a bubble snapped into a corner), the
// search grows the fan radius in these steps before it accepts an inside-only
// layout. The larger arc keeps the same buttons apart on a shorter free arc.
const BUBBLE_MENU_RADIUS_STEP_VP: number = 8;
const BUBBLE_MENU_RADIUS_MAX_VP: number = 160;
// Fixed icon drawing area inside every button (vp). The icon is centred in this
// box and the box is centred in the circular button.
const BUBBLE_MENU_ICON_VP: number = 16;
const BUBBLE_MENU_ICON_LARGE_VP: number = 18;
// Clearance kept between a button circle and the picture edge.
const BUBBLE_MENU_EDGE_GAP_VP: number = 2;
// Extra daylight required between two button circles. A layout that only just
// touches in vp loses sub-pixel distance once the centres are rounded to screen
// pixels; when the preferred radius cannot keep this clearance, the radius
// search grows the fan instead of falling back to the overlap-allowed pass.
const BUBBLE_MENU_BUTTON_GAP_VP: number = 1;
// The narrowest fan the search may fall back to (a picture only a few vp wide).
const BUBBLE_MENU_MIN_SPAN_DEG: number = 30;
const BUBBLE_MENU_ANIM_MS: number = 200;
// PC: retract the menu ~1 s after the pointer leaves the bubble and its
// buttons. Touch has no hover, so the menu stays until it is dismissed.
const BUBBLE_MENU_HIDE_DELAY_MS: number = 1000;
// Touch long-press on a menu button suppresses the action (a tap runs it); it
// shows no text label any more (2026-11-29 user request: icons only).
const BUBBLE_MENU_LONG_PRESS_MS: number = 500;
// After a long press, an erroneous tap callback from the same release is
// ignored; this window is comfortably longer than the hold itself.
const BUBBLE_MENU_LONG_PRESS_GUARD_MS: number = 1500;
// A menu-dismiss press swallows its whole press/move/release sequence. If the
// matching release is lost (window relayout, a system dialog, ...), clear the
// swallow state after this long without another event of that sequence so the
// next click reaches the remote again.
const BUBBLE_MENU_DISMISS_TIMEOUT_MS: number = 2000;

// --- Remote-resolution follow ----------------------------------------------
// The remote desktop is asked to match the picture area. On a 2-in-1 it is
// capped at 1920x1200 physical pixels (the verified PC rule); on a phone or
// tablet only the long side is capped at 1920 px, so a portrait screen gets a
// portrait remote desktop and the screen aspect ratio is preserved. Requests
// are debounced so a drag does not emit one per frame, and a session stops
// following after a refusal (permanent) or a timeout / refused submit (for the
// current connection generation only).
const FOLLOW_MAX_WIDTH_PX: number = 1920;
const FOLLOW_MAX_HEIGHT_PX: number = 1200;
const FOLLOW_MIN_WIDTH_PX: number = 640;
const FOLLOW_MIN_HEIGHT_PX: number = 400;
// Phone / tablet rule: long side <= 1920 px, short side >= 480 px.
const FOLLOW_MAX_LONG_SIDE_PX: number = 1920;
const FOLLOW_MOBILE_MIN_SHORT_SIDE_PX: number = 480;
const FOLLOW_SETTLE_MS: number = 500;
// How long a request may take to change the remote size before it counts as "no
// response". 5 s, not 3: a real RDP server was measured applying a new dynamic
// resolution 2.94 s after the request (and one sample landed exactly at 3.000 s),
// so 3 s disabled the follow on a healthy server.
const FOLLOW_TIMEOUT_MS: number = 5000;
const FOLLOW_TOLERANCE_PX: number = 2;
// Reason string for the ONLY disable that outlives a reconnect: the server
// answered ExtendedDesktopSize / DISPLAY_CONTROL with an outright rejection, a
// capability verdict a new connection cannot change. Timeouts and refused
// submits are connection-scoped and are cleared by
// resetResizeFollowForReconnect().
const RESIZE_DISABLE_REASON_REJECTED: string = 'resizeSupport=rejected';
// A timeout / refused submit is NOT a capability verdict: it only burns the one
// target it was sent for (that target is never retried), and a different window
// size may well succeed. Only after this many DISTINCT failed targets does the
// follow stop for the current connection generation, and a reconnect clears the
// count. p3 real-device runs: a slow RDP apply used 5 s once, and under the old
// "one failure disables the whole generation" rule the window then ignored every
// later drag and stayed letterboxed until a reconnect.
const RESIZE_MAX_FAILED_TARGETS: number = 3;

// --- Sunshine mode selection -----------------------------------------------
// The backend stops, cancels and restarts the whole stream for a size change,
// so it is much more expensive than an RFB/RDP resize: a longer debounce and a
// hard 2 s minimum between requests (a drag produces many interim sizes).
const SUNSHINE_RESIZE_SETTLE_MS: number = 700;
const SUNSHINE_RESIZE_MIN_INTERVAL_MS: number = 2000;
// After a connect transition that ends a pause, "connected" can arrive while
// the window is still being sized; requests are held off for this long.
const SUNSHINE_SKIP_GRACE_MS: number = 3000;

// --- Fullscreen -------------------------------------------------------------
// recover() resolves before the window manager has re-laid out the restored
// window, so the rect is read again after the restore settles. The fullscreen
// flag itself still flips as soon as recover() returns.
const FULLSCREEN_RECT_LOG_DELAY_MS: number = 300;

interface RemoteRouterParams {
  sessionId?: string;
}

/**
 * Presented rectangle of the remote framebuffer, in surface physical pixels
 * with a top-left origin. Mirrors tianguan::ViewGeometry in
 * app/native/view_geometry.h (the renderer's single source of truth).
 */
interface ViewGeometry {
  zoom: number;
  left: number;
  top: number;
  contentW: number;
  contentH: number;
  scaleX: number;  // surface pixels per remote pixel
  scaleY: number;
  panX: number;    // effective pan after clamping (surface pixels)
  panY: number;
}

/**
 * XComponentController subclass: surface lifetime events arrive as method
 * overrides (since API 12), not as component attributes. The page installs
 * plain callbacks so the controller stays decoupled from the struct.
 */
class RemoteSurfaceController extends XComponentController {
  onSurfaceReady: (surfaceId: string) => void = () => {};
  onSurfaceGone: (surfaceId: string) => void = () => {};

  onSurfaceCreated(surfaceId: string): void {
    this.onSurfaceReady(surfaceId);
  }

  onSurfaceDestroyed(surfaceId: string): void {
    this.onSurfaceGone(surfaceId);
  }
}

@Entry
@Component
struct Remote {
  @State private statusText: string = '连接中…';
  // True once bootstrap() knows which session this page shows: from then on the
  // Canvas is always part of the tree. It must never wait for a first frame,
  // because the first frame can only arrive through this Canvas.
  @State private sessionResolved: boolean = false;
  // Resolution failed: no session can be attributed to this page. Input stays
  // unmounted and the only action is going back to the list.
  @State private resolutionFailed: boolean = false;
  // "There is already drawable content": only used for secondary UI (the
  // waiting hint and the local cursor layer), never to gate the Canvas.
  @State private canvasShown: boolean = false;
  @State private cursorPm: image.PixelMap | undefined = undefined;
  @State private cursorLeft: number = -1;
  @State private cursorTop: number = -1;
  @State private cursorDrawW: number = 0;
  @State private cursorDrawH: number = 0;
  // Latest cursor shape/hotspot from the server. The position is recomputed from
  // these on every pointer event; it is not persisted in @State because only
  // the rendered rectangle needs to trigger a UI update.
  private cursorShapeW: number = 0;
  private cursorShapeH: number = 0;
  private cursorHotX: number = 0;
  private cursorHotY: number = 0;
  private cursorUsable: boolean = false;
  @State private fingerprint: string = '';
  @State private needsTrust: boolean = false;
  // Fingerprint mismatch (failed, errorCode=fingerprint-mismatch): the trusted
  // pin differs from what the server presents. This is a separate interactive
  // panel from the non-interactive failure text; resetting only makes the
  // server show its fingerprint again, it never trusts anything by itself.
  @State private needsTrustReset: boolean = false;
  @State private mismatchCurrent: string = '';
  @State private mismatchTrusted: string = '';
  @State private mismatchError: string = '';
  /** True when the mismatch belongs to a Sunshine session: Sunshine recovers
   * automatically (new local pin + client certificate + pairing code), so the
   * panel only shows a preparing note and offers no button. */
  @State private mismatchSunshine: boolean = false;
  // Sunshine pairing (state=pairing-required): the client generates a 4-digit
  // pairing code and the user enters it on the host's Sunshine web page. The
  // phase stays pairing-required while waiting, so the panel keeps showing the
  // latest code from pairing.pin until the state changes.
  @State private needsPairing: boolean = false;
  /** Title/description context: pairing.host from the status JSON ('' if none). */
  @State private pairingHost: string = '';
  /** Why the backend entered pairing (pairing.reason; '' when absent/unknown). */
  @State private pairingReason: string = '';
  /** Client-generated code from pairing.pin; '' until the first poll carries it. */
  @State private pairingPin: string = '';
  /** True when status.errorCode is pair-failed: the old code was rejected or
   * expired and the backend has generated a new one. */
  @State private pairingFailed: boolean = false;
  /** Native error text of the pair-failed status; the host-lock guidance is
   * shown verbatim instead of the generic "new code" line. */
  @State private pairingError: string = '';
  // Sunshine host-busy confirmation (state=confirm-required): the host runs
  // another app and the backend waits up to confirm.timeoutMs (30 s) for the
  // user's answer. The card is a central interactive overlay so it works both
  // before the first frame and over a last rendered frame (PC and phone).
  @State private needsConfirm: boolean = false;
  /** status.confirm.runningAppName (falls back to runningApp when absent). */
  @State private confirmRunningAppName: string = '';
  /** status.confirm.targetAppName (falls back to targetApp when absent). */
  @State private confirmTargetAppName: string = '';
  /** An answer was accepted: both buttons stay disabled until the phase moves. */
  @State private confirmBusy: boolean = false;
  // Terminal failure (state=failed, except fingerprint-mismatch which keeps its
  // own panel): a session that already has a picture keeps that last frame and
  // never reaches the "waiting for first frame" node again, so the reason and
  // the two actions must be an interactive overlay that does not depend on
  // canvasShown.
  @State private failureVisible: boolean = false;
  @State private failureDetail: string = '';
  /**
   * Sunshine only: the native backend reconnects by itself after a dropped
   * stream (1s/2s/4s backoff), and the window keeps the last frame meanwhile.
   * A small centred note explains the frozen picture. VNC/RDP keep their
   * existing behaviour and never set this (they also never enter this state on
   * their own except after an explicit reconnect).
   */
  @State private reconnectingHintVisible: boolean = false;
  /** Sunshine only: the reconnect is a requested resolution change (status.resize). */
  @State private reconnectingResizeHint: boolean = false;
  /**
   * Sunshine only: native reports the step the backend is on while the phase
   * stays connecting (status.error, e.g. 正在主机上启动应用… while the host
   * launches the app). The first-frame waiting layer shows it in place of the
   * generic 等待首帧…; every other state (and VNC/RDP) keeps it empty.
   */
  @State private connectingHint: string = '';
  /**
   * Sunshine only: the backend paused the stream because the application moved
   * to the background (status.streamPaused). On a non-2in1 device the OS
   * constrains and freezes a background process a few seconds later and the
   * stream socket dies, so the page pauses it explicitly and resumes on
   * foreground. Page visibility is NOT used for this (going back to the
   * connection list also hides the page while the app stays in the foreground).
   */
  @State private streamPaused: boolean = false;
  /**
   * Sunshine only: native status.pictureBlack is true while the decoded picture
   * has been continuously black (or no frame arrived) for >= 3 s, which usually
   * means the Windows host has no logged-in console session (an RDP session
   * moved it away). The bar is an overlay, so it never changes the picture
   * layout and cannot trigger the remote resize follow. Dismissing it hides it
   * for the rest of this session window ("知道了"); a later pictureBlack=false
   * hides it automatically. VNC/RDP never set the field, so nothing shows.
   */
  @State private pictureBlackHintVisible: boolean = false;
  private pictureBlackHintDismissed: boolean = false;
  private settings: RenderingContextSettings = new RenderingContextSettings(true);
  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(this.settings);
  private canvasReady: boolean = false;
  private sessionId: string = '';
  private framePixels: image.PixelMap | undefined = undefined;
  private frameReady: boolean = false;
  private regionBuffer: ArrayBuffer = new ArrayBuffer(0);
  @State private frameWidth: number = 0;
  @State private frameHeight: number = 0;
  // @State so the info panel's 本地 W×H value Text (which reads them through
  // infoPanelLocalText()) refreshes on resize. The resize / bubble / canvas
  // code reaches them through callbacks; the only other build-time reader is
  // the bubble menu's button Y (bubbleUsableBottom() reads viewHeight).
  @State private viewWidth: number = 0;
  @State private viewHeight: number = 0;
  // Last size reported by onAreaChange. A pure window move also fires the
  // callback; only a changed width/height loses the Canvas and needs a full
  // frame.
  private lastAreaWidth: number = -1;
  private lastAreaHeight: number = -1;
  private lastVersion: number = -1;
  private forceFull: boolean = true;
  private lastGeneration: number = -1;
  private lastCursorVersion: number = -1;
  private lastClipboardVersion: number = -1;
  private badStatusCount: number = 0;
  private timer: number = -1;
  private idleTimer: number = -1;
  // Buttons currently held, in RFB mask form (0 = none).
  private pressedMask: number = 0;
  private lastTapMs: number = 0;
  private lastTapX: number = -1;
  private lastTapY: number = -1;
  private shiftDown: boolean = false;
  private pressedKeysym: Map<number, number> = new Map<number, number>();
  // CapsLock / NumLock state. The local mirror is authoritative: it flips once
  // per physical press (never on auto-repeat) and drives the character/nav
  // translation. KeyEvent.isCapsLockOn / isNumLockOn are NOT read per event —
  // on this platform they can be defined yet never follow the key — they are
  // used once to initialise the mirror after page start / focus loss / hide.
  // The lock keys themselves are still forwarded.
  private capsLockLocal: boolean = false;
  private numLockLocal: boolean = false;
  private capsLockDown: boolean = false;
  private numLockDown: boolean = false;
  // True until the mirror has been initialised once from a KeyEvent flag; set
  // again on window inactive / page hidden so the next key re-reads reality.
  private lockStateNeedsSync: boolean = true;
  // Rate-limit state for the two key diagnostics (unmapped keyCode, rejected
  // sendKey). Same key is logged at most once per KEY_LOG_INTERVAL_MS.
  private lastUnmappedKeyCode: number = -1;
  private lastUnmappedLogMs: number = 0;
  private lastSendFailureKeysym: number = -1;
  private lastSendFailureLogMs: number = 0;
  // --- System soft keyboard (IME client) -----------------------------------
  // One flag for "attached AND visible": this page detaches the input method as
  // soon as it hides, so the menu highlight, the back-key guard and the focus
  // rules all follow one state. It is @State because the 键盘 button's checked
  // ring and remote_area's focusOnTouch depend on it.
  @State private softKeyboardOpen: boolean = false;
  // The client controller this page attached (undefined = not attached). Held so
  // closeSoftKeyboard() can detach exactly the instance it subscribed on.
  private imeController: inputMethod.InputMethodController | undefined = undefined;
  // Height of the system soft keyboard in px as the window reports it, 0 while
  // it is hidden (see the 'keyboardHeightChange' listener in
  // attachWindowEvents()). The bubble must be placed above the keyboard instead
  // of behind it, so the placement reads this.
  @State private keyboardHeightPx: number = 0;
  private keyboardHeightCallback: ((height: number) => void) | undefined = undefined;
  // How far the picture is translated up (px) while the soft keyboard is up,
  // so the last single-finger tap stays above the keyboard. 0 = no shift; on a
  // PC (keyboardHeightPx stays 0) this is always 0.
  @State private keyboardShiftPx: number = 0;
  // remote_area's top-left corner in the window, px. onAreaChange records it;
  // the keyboard's top arrives as a screen coordinate and this turns it into
  // the Stack-local y the bubble clamp and the shift formula work in.
  private remoteAreaOriginYPx: number = -1;
  // Last single-finger tap actually sent to the remote (the Up补发点击):
  // its remote_area-local y in px and when it happened. Two-finger gestures,
  // long presses and bubble / menu touches never write it.
  private lastRemoteTapAtMs: number = 0;
  private lastRemoteTapLocalYPx: number = -1;
  // Rate limit for a rejected syncRemoteLockState (RDP absolute lock sync).
  private lastLockSyncFailureLogMs: number = 0;
  // Last remote pixel the pointer was actually at; the release uses it when the
  // physical pointer is outside the picture (letterbox) by then.
  private lastRemoteX: number = -1;
  private lastRemoteY: number = -1;
  private disposed: boolean = false;
  private tornDown: boolean = false;
  // A back press already asked this window to disconnect/close. A second back
  // press while that is still in flight must not be swallowed again.
  private backCloseRequested: boolean = false;
  private pageVisible: boolean = true;
  private lastState: string = '';
  // Single in-flight render: the Canvas 30 ms poll must never start
  // overlapping draws.
  private applying: boolean = false;
  // Bumped whenever the local mirror is invalidated; a render that started
  // under an older epoch must not commit its version or draw.
  private renderEpoch: number = 0;
  // PixelMaps dropped while a render was inside writePixels(); released when
  // that render returns so a pixel map is never released under an active write.
  private staleFramePixels: image.PixelMap[] = [];
  private ownWindowName: string = '';
  private ownWindow: window.Window | undefined = undefined;
  private windowEventCallback: ((event: window.WindowEventType) => void) | undefined = undefined;
  private windowStatusCallback: ((status: window.WindowStatusType) => void) | undefined = undefined;
  // Session-registry listener: another window on the same VNC endpoint opening
  // or closing changes whether this page may request a remote size (see
  // syncResizePeerState()). Kept as a field so teardown can remove exactly it.
  private sessionsChangedCallback: SessionsChangeListener | undefined = undefined;
  // --- Fullscreen (per session window) --------------------------------------
  // Whether THIS window is in full screen. It is page state, not a process-wide
  // singleton: every session has its own window and its own Remote page, so
  // toggling one session can never change another session's presentation.
  @State private fullscreen: boolean = false;
  // Window rectangle captured immediately before entering full screen. The
  // system restores the window from its own snapshot in recover(); this copy is
  // only logged so the real-device run can compare the restored rectangle with
  // the pre-fullscreen one.
  private fullscreenRestoreRect: window.Rect | undefined = undefined;
  // Serialises enter/exit: maximize()/recover() are async and a double toggle
  // must not interleave two window-state transitions.
  private fullscreenBusy: boolean = false;
  // --- 横竖屏 availability (phone only) --------------------------------------
  // A split-screen / floating window silently ignores setPreferredOrientation(),
  // so the settings sub-fan hides 横竖屏 there and shows it again once the window
  // is full screen / maximized. The value follows the window's own status
  // report ('windowStatusChange' plus one getWindowStatus() read when the
  // listeners attach), never a guess from the page size.
  @State private rotationBlockedByWindow: boolean = false;
  // --- Floating bubble and radial menu --------------------------------------
  // Bubble centre saved as normalised picture coordinates (0..1). After the
  // user has dragged / snapped the bubble a picture resize (window drag,
  // fullscreen, rotation) converts them again for the new size, so the bubble
  // keeps its relative position and stays inside the picture. Before that first
  // drag the default bottom-right position is re-applied on every resize instead
  // (the PC window is auto-adjusted shortly after opening). The pair is written
  // to AppStorage under this session's key only after a drag / snap, so a
  // phone/tablet window reopen (new page, same live session) restores it; a
  // session end deletes that key.
  @State private bubbleFx: number = 0.5;
  @State private bubbleFy: number = 0;
  // True once the user has dragged the bubble (or a saved position was
  // restored). Only then are the normalised coordinates saved / re-converted.
  private bubbleUserPositioned: boolean = false;
  // vp size the normalised coordinates were last converted for. Rendering reads
  // the centre through these, so a state change re-lays it out.
  @State private bubbleAreaW: number = 0;
  @State private bubbleAreaH: number = 0;
  // Displayed bubble centre (vp) in Stack-local coordinates. layoutBubble()
  // derives it from bubbleFx/Fy and the usable bottom (the keyboard top while
  // the keyboard is up); the normalised pair itself is never overwritten by
  // that keyboard clamp, so closing the keyboard restores the user's position.
  @State private bubbleViewX: number = 0;
  @State private bubbleViewY: number = 0;
  @State private bubblePlaced: boolean = false;
  // '' while free; otherwise the snapped edge. A snapped centre sits
  // BUBBLE_EDGE_INSET_VP inside that edge, so the visible part is a large
  // part-circle and its grab area is clear of the window-resize border.
  @State private bubbleEdge: string = '';
  @State private bubbleHovered: boolean = false;
  @State private bubblePressed: boolean = false;
  @State private bubbleMenuVisible: boolean = false;
  /** '' = main fan; 'settings' = the 设置 sub-fan. Only one fan is shown at a time. */
  @State private bubbleMenuSubmenu: string = '';
  // 信息面板: shown / hidden by the settings sub-fan's 信息面板 switch. The
  // preference is saved on the connection and restored in bootstrap().
  @State private infoPanelVisible: boolean = false;
  // fps from the last pollRenderStats() snapshot, for the info panel's frame
  // rate row. Plain renderFps is diagnostic-only and not a @State. -1 = no
  // stats yet; the renderer self-reports and may legitimately decay to 0 on a
  // static picture, so 0 is a real value, not "unknown".
  @State private infoPanelFps: number = -1;
  // 码率 / 网速 (bytes per second; the display multiplies by 8) and RTT (ms)
  // for the info panel, sampled from status.perf in applyStatus(). Byte rates
  // need a completed ≥ PERF_RATE_WINDOW_MS differencing baseline; rateValid
  // marks that one exists ('—' until then). videoSeen / rttSeen mirror the
  // presence of perf.videoBytes / perf.rttMsAvg in the LATEST status: the
  // rows render only while they are true, so VNC / RDP keeps the three
  // original rows.
  @State private infoPanelVideoBps: number = 0;
  @State private infoPanelTotalBps: number = 0;
  @State private infoPanelRateValid: boolean = false;
  @State private infoPanelRttMs: number = 0;
  @State private infoPanelVideoSeen: boolean = false;
  @State private infoPanelRttSeen: boolean = false;
  // 「画面延迟」: 抓屏到上屏（captureToSwapMsAvg）+ 显示端落后量
  // （displayBehindMsAvg，Buffer 回退没有，按 0 计）四舍五入后的整数毫秒。
  // displaySeen mirrors perf.captureToSwapMsAvg of the LATEST status: the row
  // renders only while it is a number, so VNC / RDP keeps its original rows.
  @State private infoPanelDisplayMs: number = 0;
  @State private infoPanelDisplaySeen: boolean = false;
  // Differencing baseline for the rates above (plain fields: writes here are
  // invisible to the UI). perfBaseVideoBytes < 0 = no baseline yet; a byte
  // regression (a reconnect zeroes the Sunshine counters) only re-arms it.
  private perfBaseVideoBytes: number = -1;
  private perfBaseAudioBytes: number = 0;
  private perfBaseAtMs: number = 0;
  // --- 录屏 (session recording) ----------------------------------------------
  // Active native recording: drives the top-left indicator, the menu label and
  // the highlighted 停止录制 menu item. recordingElapsedMs is the latest native
  // recording.elapsedMs from the status poll.
  @State private recordingActive: boolean = false;
  @State private recordingElapsedMs: number = 0;
  // Stop accepted and the native side is draining/finalizing, plus the album
  // save step; the top-left chip stays as 「正在保存…」 until the flow ends.
  @State private recordingFinalizing: boolean = false;
  // Re-entry guard and visible state of saveRecordingToAlbum().
  @State private recordingSaving: boolean = false;
  // 录制设置 overlay visibility and its audio-source switches plus the
  // 分轨录音 switch (all reset to off every time the overlay opens).
  @State private recordingSetupVisible: boolean = false;
  @State private recordingWantRemoteAudio: boolean = false;
  @State private recordingWantMicrophone: boolean = false;
  @State private recordingWantStems: boolean = false;
  // Sandbox output path of the current/last recording, last native state seen
  // in status.recording.state, last path already handed to the album flow,
  // stop requested (a stale "recording" poll must not flip back to active),
  // and start in flight while the permission dialog is open.
  private recordingPath: string = '';
  private recordingNativeState: string = '';
  private recordingLastSavedPath: string = '';
  private recordingStopRequested: boolean = false;
  private recordingStarting: boolean = false;
  // Absolute angles (deg) of the menu buttons around the bubble centre, one per
  // button; empty while the menu is closed.
  @State private bubbleMenuAngles: number[] = [];
  // Radius the angle search picked for the fan currently shown; 0 = the
  // preferred (size-class) radius. Not @State: computeBubbleMenuAngles() stores
  // it BEFORE the bubbleMenuAngles write that triggers the render reading it.
  private bubbleMenuFanRadiusVp: number = 0;
  // While the pointer is over the bubble / menu buttons the locally drawn
  // remote cursor is unmounted: the system pointer is visible there and a stale
  // remote cursor image would be left floating over the picture.
  @State private cursorOverlayHidden: boolean = false;
  /**
   * True while the pointer is over remote_area (set by its onHover). The system
   * pointer is hidden only when this is ALSO true of the presented picture
   * rectangle: over the black bars the normal pointer stays visible.
   */
  private pointerOverPicture: boolean = false;
  /** Last system-pointer visibility applied (avoids a NAPI call per poll). */
  private hostPointerVisible: boolean = true;
  // Sunshine local cursor (Moonlight style): the saved connection preference
  // (default ON, read in bootstrap) and the host-wide cursor state the backend
  // reports. The system pointer is the cursor while localCursor is on.
  @State private sunshineLocalCursor: boolean = false;
  @State private remoteCursorHidden: boolean = false;
  // Audio output switch (Sunshine / RDP), ON by default. The host side owns the
  // state and remembers it per session across reconnects; the preference is
  // saved on the connection (restored in bootstrap) and applyStatus() adopts the
  // authoritative value from every status poll.
  @State private audioMuted: boolean = false;
  private bubbleMenuHideTimer: number = -1;
  // Which bubble / menu element currently owns the pointer. Crossing the gap
  // between them delivers leave then enter, and that must not arm the timer.
  private bubbleHoverOwner: string = '';
  // Bubble centre (vp) at the start of a drag; the pan offset is added to it.
  private bubbleDragOriginX: number = 0;
  private bubbleDragOriginY: number = 0;
  // Esc Down closes the menu; its Up is swallowed as well so the remote never
  // sees half a key press.
  private bubbleMenuEscPending: boolean = false;
  // Ctrl+Alt+Shift+V (PC Sunshine) triggers 粘贴到远端. The V Down is swallowed
  // and so is its auto-repeat / Up, exactly like the menu Esc above.
  private pasteShortcutVPending: boolean = false;
  // Modifiers released synthetically by the paste shortcut are usually still
  // held physically; HarmonyOS auto-repeats their Down (~45 ms) and each one
  // would re-press the modifier on the host, turning pasted Enters / real keys
  // into chords. Remember the released keyCodes and swallow their Downs until
  // the physical Up arrives; cleared by releaseAllInputs().
  private pasteReleasedKeyCodes: Set<number> = new Set<number>();
  // A picture press that dismisses the menu must not leak to the remote. The
  // whole press/move/release is swallowed per input path; the flags clear on
  // that path's release (or on teardown / input release).
  private bubbleMenuDismissSwallowTouch: boolean = false;
  private bubbleMenuDismissSwallowMouse: boolean = false;
  // Safety fuse: if the release that should clear the swallow state is lost,
  // this timer clears it after BUBBLE_MENU_DISMISS_TIMEOUT_MS without events.
  private bubbleMenuDismissTimer: number = -1;
  // Long press on a menu button: remembers which button and when, so a tap
  // callback from the same release (if one is ever delivered) is ignored.
  private bubbleMenuLongPressIndex: number = -1;
  private bubbleMenuLongPressMs: number = 0;
  private disconnectRequested: boolean = false;
  // 2-in-1 (PC) is the physical-keyboard / title-bar form: its main ring has no
  // 键盘 entry (a physical keyboard types into onKeyPreIme) and no 最小化 /
  // 主列表 / 关闭 entry at all — the window's title bar owns minimise, its
  // title-bar X owns disconnect, the system task cards switch windows, and 全屏
  // is the ring's own toggle.
  // 设备形态（与 pcUi / phoneUi 同一来源），用于选择录音的回声消除模式。
  private readonly deviceType: string = deviceInfo.deviceType;
  private readonly pcUi: boolean = deviceInfo.deviceType === '2in1';
  // Touch-first layout: a phone has no title bar at all, so its menu is shorter
  // (no 全屏 button; tablet keeps it). Phone and tablet are also the only forms
  // that show the 键盘 entry — they have no physical keyboard, so it is their
  // only way to type — and a phone disconnects with the system back key
  // (onBackPress) instead of a 关闭 button.
  private readonly phoneUi: boolean = deviceInfo.deviceType === 'phone';
  // --- Remote-resolution follow ---------------------------------------------
  // PC, phone and tablet. resizeDisabled stops automatic requests for this
  // page/window. Whether that outlives a reconnect depends on WHY it stopped
  // (see disableResizeFollow): a server rejection does, a timeout or a refused
  // submit does not — a reconnect brings a desktop that may well accept it.
  private readonly followRemoteSize: boolean =
    deviceInfo.deviceType === '2in1' ||
    deviceInfo.deviceType === 'phone' ||
    deviceInfo.deviceType === 'tablet';
  // PC keeps its verified 1920x1200 rule; phone / tablet use the long-side rule.
  private readonly resizePcForm: boolean = deviceInfo.deviceType === '2in1';
  private readonly resizeForm: string = deviceInfo.deviceType === '2in1' ? 'pc' : 'mobile';
  private resizeDisabled: boolean = false;
  // Why it stopped ('' while enabled). RESIZE_DISABLE_REASON_REJECTED is
  // permanent; any other reason is only valid for the connection generation that
  // produced it.
  private resizeDisabledReason: string = '';
  // Distinct targets whose request timed out / was refused during THIS
  // connection generation (one entry per target, so retrying the same target
  // never counts twice). Reaching RESIZE_MAX_FAILED_TARGETS disables the follow
  // for the generation; resetResizeFollowForReconnect() empties it.
  private resizeFailedTargets: Set<string> = new Set<string>();
  private resizeFollowTimer: number = -1;
  private resizeTimeoutTimer: number = -1;
  private resizePending: boolean = false;
  private resizePendingSinceMs: number = 0;
  // Remote size reported by sessionStatus() at request time / right now.
  // @State so the info panel's 远程 W×H value Text (which reads them through
  // infoPanelRemoteText()) refreshes when the remote resolution changes; the
  // rest of this pipeline only reads them from callbacks, not from build().
  @State private remoteDesktopW: number = 0;
  @State private remoteDesktopH: number = 0;
  private resizeBaselineW: number = 0;
  private resizeBaselineH: number = 0;
  // Picture area in physical px at the latest computed target, and the same
  // values from the previous request. Logged together so a rotation shows up
  // as "prevArea -> area" on a single request line.
  private resizeAreaW: number = 0;
  private resizeAreaH: number = 0;
  private resizeLastAreaW: number = 0;
  private resizeLastAreaH: number = 0;
  // Last target actually sent. A given target is sent at most once; this is
  // what prevents "still a few pixels off" request loops.
  private resizeRequestedW: number = 0;
  private resizeRequestedH: number = 0;
  // Latest target seen while a request was in flight, so a window that changed
  // during settlement can be evaluated once afterwards.
  private resizeWantedW: number = 0;
  private resizeWantedH: number = 0;
  // True while >= 2 live sessions share this session's VNC desktop. The desktop
  // size is global and RFB has no multi-client arbitration, so none of those
  // sessions may request a new size; each window scales its picture locally
  // instead. Recomputed from the session registry (never guessed) whenever it
  // changes and right before a request.
  private resizePeerPaused: boolean = false;
  // A reconnect (generation bump) puts a NEW remote desktop behind the same
  // window: resizeRequested* from the old connection is forgotten and the
  // follow is re-evaluated once after the new generation's first presented
  // frame (the page-lifetime "first frame" hook never fires a second time).
  // -1 = not armed; otherwise the render frame count seen at the generation
  // change.
  private resizeResyncFrameBase: number = -1;
  // --- Sunshine automatic mode selection (see model/SunshineResolutions.ets) --
  // Sunshine ignores the VNC/RDP target rules above: the stream is restarted at
  // one of the host's virtual-display modes, chosen by the picture area. Its own
  // debounce (700 ms) / minimum interval (2 s) / first-report guard apply.
  private sunshineProtocol: boolean = false;
  /**
   * Connection preference (default true): follow the window size by restarting
   * the stream at the best host mode. false disables the whole Sunshine follow
   * (window changes AND the post-reconnect re-evaluation), so the stream keeps
   * the configured tier / custom size.
   */
  private sunshineFollowWindow: boolean = true;
  private sunshineFollowTimer: number = -1;
  /** Last size sent to requestDesktopSize() / reported as the stream size. */
  private sunshineStreamW: number = 0;
  private sunshineStreamH: number = 0;
  private sunshineLastRequestMs: number = 0;
  private sunshineLastTargetW: number = 0;
  private sunshineLastTargetH: number = 0;
  /**
   * Until this time (Date.now() ms) after a connect transition that ends a
   * pause, size evaluations do not send: the resume is so fast that "connected"
   * arrives while the window is still being sized, so the area seen at that
   * moment is transitional. Such an evaluation is re-scheduled for after this
   * time instead of being dropped (see maybeRequestSunshineSize). The first
   * connection never arms it: the page is already laid out before the session
   * connects, so its one evaluation must send. 0 = no grace period.
   */
  private sunshineSkipGraceUntil: number = 0;
  /** True once this window has completed its very first connection. */
  private sunshineFirstConnectionDone: boolean = false;
  private lastTouchX: number = -1;
  private lastTouchY: number = -1;
  private viewPointerX: number = -1;
  private viewPointerY: number = -1;
  // True once a real MouseEvent arrived (diagnostics only: the touch path is no
  // longer disabled by it, single-finger touches are de-duplicated against the
  // mouse instead, see isMouseDuplicateTouch()).
  private hasMouse: boolean = false;
  // Last real MouseEvent, used to recognise the synthetic TouchEvent PC derives
  // from the same mouse action. Time in ms (0 = no mouse event yet) and the
  // event point in vp, the same coordinate space onTouch reports.
  private lastMouseEventMs: number = 0;
  private lastMouseX: number = -1;
  private lastMouseY: number = -1;
  // --- UI input-lag probe (diagnostics only) ------------------------------
  // Mouse delivery latency: event.timestamp (ns since system start) against
  // systemDateTime.getUptime(ACTIVE, true) (ns, same monotonic boot clock).
  // One WARN line per 5 s window; no string is built per event.
  private uiLagWindowStartMs: number = 0;
  private uiLagCount: number = 0;
  private uiLagSumMs: number = 0;
  private uiLagMinMs: number = 0;
  private uiLagMaxMs: number = 0;
  private uiLagSamples: number[] = [];
  // --- Rendering timings -------------------------------------------------
  // Rolling accumulators (microseconds / counts). A summary is logged every
  // 2 s; nothing is allocated per frame and no timing call changes behaviour.
  private perfWindowStart: number = 0;
  private perfPollLast: number = 0;
  private perfPollSum: number = 0;
  private perfPollCount: number = 0;
  private perfPollMax: number = 0;
  private perfTakeSum: number = 0;
  private perfTakeCount: number = 0;
  private perfTakeMax: number = 0;
  private perfWriteSum: number = 0;
  private perfWriteCount: number = 0;
  private perfWriteMax: number = 0;
  private perfDrawSum: number = 0;
  private perfDrawCount: number = 0;
  private perfDrawMax: number = 0;
  // Whole pollOnce() call and its three stages: sessionStatus (sync NAPI +
  // JSON parse), applyStatus (ArkUI @State writes) and pollRenderStats (sync
  // NAPI read). Logged as the debug-level "TianguanPoll" line every 2 s; the
  // poll cadence itself is unchanged (250 ms on the GL path, 30 ms on Canvas).
  private perfOnceSum: number = 0;
  private perfOnceCount: number = 0;
  private perfOnceMax: number = 0;
  private perfStatusSum: number = 0;
  private perfStatusCount: number = 0;
  private perfStatusMax: number = 0;
  private perfApplySum: number = 0;
  private perfApplyCount: number = 0;
  private perfApplyMax: number = 0;
  private perfRenderSum: number = 0;
  private perfRenderCount: number = 0;
  private perfRenderMax: number = 0;
  private perfApplyingSkips: number = 0;
  private perfAppliedFrames: number = 0;
  private perfFullFrames: number = 0;
  // Last values logged by the 2 s summary: whether the server-drawn cursor is
  // blank (0x0 shape means the server painted the pointer into the picture),
  // the latest cursor shape size, and the last applied update rectangle. These
  // are log-only mirrors; they never feed back into rendering or input.
  private lastCursorBlank: boolean = true;
  private lastCursorW: number = 0;
  private lastCursorH: number = 0;
  private lastMetaX: number = -1;
  private lastMetaY: number = -1;
  private lastMetaW: number = 0;
  private lastMetaH: number = 0;
  private lastMetaFull: boolean = false;
  // --- Native GL presenter (USE_GL_RENDER) --------------------------------
  private glController: RemoteSurfaceController = new RemoteSurfaceController();
  // Surface currently attached to the native renderer ('' = none). Attaching
  // twice to the same surface would restart the render thread needlessly.
  private glAttachedSurfaceId: string = '';
  // Last surface id this page saw, kept so a failed renderer can be re-tried
  // even when no new surface event arrives (the surface still exists).
  private glLastSurfaceId: string = '';
  // Bounded re-attach attempts after a renderer failure; reset as soon as
  // the renderer is running again.
  private glReattachCount: number = 0;
  // Latest renderer snapshot, for the 2 s summary line and first-frame gating.
  private renderState: string = '';
  private renderFps: number = 0;
  private renderFrames: number = 0;
  private renderUploads: number = 0;
  private renderSkips: number = 0;
  private renderSwapFailures: number = 0;
  private renderTexW: number = 0;
  private renderTexH: number = 0;
  private lastRenderError: string = '';
  // --- Two-finger view transform (USE_GL_RENDER) ---------------------------
  // zoom is a multiple of the contain fit (1 = the old letterboxed layout,
  // never below 1); panX/panY are surface-pixel offsets from the centred
  // position. Native is the authority (it clamps both while drawing); these
  // fields hold what this page asked for, and are re-synced from renderStats
  // once the renderer has drawn it.
  private viewZoom: number = 1;
  private viewPanX: number = 0;
  private viewPanY: number = 0;
  private viewMaxZoom: number = MAX_VIEW_ZOOM_FALLBACK;
  // Presented geometry from the last renderStats(): exactly what is on screen.
  // Input mapping (and the local cursor overlay) read these values; the contain
  // layout is never recomputed locally while a snapshot is available.
  private statsGeometryValid: boolean = false;
  private statsSurfaceW: number = 0;
  private statsSurfaceH: number = 0;
  private statsContentLeft: number = 0;
  private statsContentTop: number = 0;
  private statsContentScale: number = 0;
  private statsContentScaleY: number = 0;
  private statsContentW: number = 0;
  private statsContentH: number = 0;
  // Last resort vp->surface-pixel factor when no stats snapshot exists yet.
  private densityPixels: number = 0;
  private viewSyncGuardUntil: number = 0;
  private viewSendTimer: number = -1;
  private viewSendAt: number = 0;
  private geometryRefreshTimer: number = -1;
  private lastViewTransformError: string = '';
  // Live two-finger gesture. The pinch and the two-finger pan recognizers run
  // in parallel; the last event of either re-applies the same combined state.
  private gestureActive: boolean = false;
  private gestureStartZoom: number = 1;
  private gestureStartPanX: number = 0;
  private gestureStartPanY: number = 0;
  private gestureAnchorValid: boolean = false;
  private gestureAnchorRemoteX: number = 0;
  private gestureAnchorRemoteY: number = 0;
  private gestureCenterSurfX: number = 0;
  private gestureCenterSurfY: number = 0;
  private gestureScale: number = 1;
  private gesturePanRawX: number = 0;
  private gesturePanRawY: number = 0;
  private gesturePanBaseX: number = 0;
  private gesturePanBaseY: number = 0;
  // True while two fingers are down: single-finger remote pointer input is
  // frozen (and any held button released) until a fresh one-finger touch.
  private multiTouchActive: boolean = false;
  // --- Touch press / long press / three-finger block -----------------------
  // Identifier of every finger currently down, maintained from changedTouches
  // (Down adds, Up removes, Cancel clears) and healed from touches on
  // Down/Move. event.touches can be empty on Up/Cancel, so the finger count
  // that gates the deferred press and the three-finger block comes from here.
  private touchFingerIds: Set<number> = new Set<number>();
  // Deferred single-finger press: armed on Down and resolved by the first Move
  // past TAP_SLOP_VP (press now, drag), by Up (tap: press + release) or by the
  // long-press timer (right click). A second finger cancels it.
  private pressPending: boolean = false;
  // True once the deferred left press went out; the matching release is sent
  // on Up.
  private pressSent: boolean = false;
  private longPressTimer: number = -1;
  // True once the timer fired and the right click went out: no pointer event
  // is sent any more until the finger lifts, so a long press never adds a
  // stray left click on release.
  private longPressFired: boolean = false;
  // Down point in vp; TAP_SLOP_VP is measured from here.
  private touchDownX: number = -1;
  private touchDownY: number = -1;
  // True from the third finger until every finger is up: pinch/two-finger pan
  // callbacks return immediately (the transform is frozen where it was) and no
  // remote pointer event is sent.
  private multiTouchBlocked: boolean = false;

  // --- RDP 触控屏模式 -------------------------------------------------------
  // Per-connection switch on every RDP session (persisted as
  // ConnectionEntry.rdpTouchMode; default ON on a phone / tablet, OFF on the
  // 2in1). When on, one finger is forwarded to the remote RDPEI touch channel
  // (the local tap/long-press path is bypassed), while two or more fingers stay
  // the local view gesture (pinch / two-finger pan) exactly like in mouse mode.
  // A page that finds the native channel unavailable (sendTouch answers
  // NOT_READY / UNSUPPORTED) falls back to the mouse-style touch path for the
  // rest of this window.
  @State private rdpTouchMode: boolean = false;
  /** The saved connection of this session is RDP (set in bootstrap). */
  private rdpProtocol: boolean = false;
  // TouchObject.id of every finger whose Down was injected on the remote and
  // whose Up/Cancel has not been forwarded yet.
  private touchInjectedIds: Set<number> = new Set<number>();
  // The one-finger Down waiting for TOUCH_INJECT_TAP_WINDOW_MS before it is
  // injected. -1 = none pending; while pending the finger is NOT in
  // touchInjectedIds, because nothing has reached the remote yet.
  // touchPendingX/Y is its latest point; the timer injects it once the window
  // expires.
  private touchPendingId: number = -1;
  private touchPendingX: number = 0;
  private touchPendingY: number = 0;
  private touchPendingTimer: number = -1;
  // Fingers of the local two-finger view gesture while the touch mode is on.
  // From the second finger's Down on, no finger of that gesture is injected: a
  // finger that was already injected is cancelled on the remote at once
  // (TouchCancel at its last remote point) and every finger stays excluded
  // until all of them are up. Injection resumes with the next fresh one-finger
  // Down.
  private touchLocalGestureIds: Set<number> = new Set<number>();
  // Last remote point sent for every injected finger, used to cancel it when
  // the mode switches or a local gesture takes over.
  private touchInjectLastPos: Map<number, number[]> = new Map<number, number[]>();
  // One-shot guard for the "channel unavailable, switched to mouse" notice.
  private touchUnavailableNotified: boolean = false;

  // --- Raw gamepad probe (Sunshine sessions, always on this round) ----------
  // Device ids already identified as gamepads: every later key from them is
  // logged and consumed even if its key code is outside the controller ranges.
  private gamepadDeviceIds: number[] = [];
  // Last value per AxisModel, for the per-axis "unchanged value" dedupe.
  private axisLastValues: Map<number, number> = new Map<number, number>();
  // Current 1-second window for the 60-lines/s cap plus the suppressed count.
  private axisWindowStartMs: number = 0;
  private axisWindowLines: number = 0;
  private axisWindowSuppressed: number = 0;
  // (prefix, code, type) -> 1 s window for the "log each until the same line
  // repeats more than 10 times per second, then count and summarize" rule.
  private probeWindows: Map<string, ProbeWindow> = new Map<string, ProbeWindow>();
  // One-time "probe armed" self-check line when a Sunshine session connects.
  private probeArmedLogged: boolean = false;
  // --- Gamepad passthrough (Sunshine only) ----------------------------------
  // Raw controller state as the events arrive; a 16 ms ticker sends the derived
  // snapshot only when it differs from the last one sent.
  private gamepadRaw: GamepadRaw = emptyGamepadRaw();
  private gamepadLastSent: GamepadOut | undefined = undefined;
  private gamepadSendTimer: number = -1;

  aboutToAppear(): void {
    // No setKeyboardAvoidMode() here: this page renders no editable component,
    // so no ArkUI keyboard avoidance applies to it. On the phone (PLA-AL10,
    // 1316x2832 px) removing the explicit OFFSET call changed nothing
    // measurable — identical keyboard height (1099 px) and top edge (1733 px),
    // identical remote_area bounds, and the platform default is OFFSET anyway.
    // The page therefore handles the keyboard itself: the window
    // 'keyboardHeightChange' listener keeps keyboardHeightPx current so the
    // bubble can be placed above the keyboard.
    this.glController.onSurfaceReady = (surfaceId: string): void => {
      this.attachRendererSurface(surfaceId);
    };
    this.glController.onSurfaceGone = (surfaceId: string): void => {
      if (this.glAttachedSurfaceId === surfaceId) {
        this.detachRendererSurface('surface-destroyed', surfaceId);
      }
    };
    this.bootstrap();
  }

  onPageShow(): void {
    this.setPageVisible(true);
    // Really on screen now: EntryAbility's foreground handler only resumes
    // sessions whose window is visible, so lift that gate first.
    if (this.sessionId.length > 0) {
      markWindowVisible(this.sessionId, true);
    }
    // 兜底：平台偶尔漏发 onApplicationForeground，streamPaused 会一直停着。
    // 页面重新可见时，若串流仍被应用级后台事件暂停、会话仍是 connected 且
    // 应用已回到前台，就补一次续播。应用级前后台事件本身只由 EntryAbility
    // 处理（见 EntryAbility 的 applicationStateChange 监听）；onPageHide 不做
    // 对称的暂停：从会话窗口回到连接列表时页面也会隐藏，但应用仍在前台。
    this.resumePausedStreamAfterShow();
    // Re-shown window: put keyboard focus back on the session container so the
    // key probe and onKeyPreIme keep receiving events.
    this.requestViewFocus();
  }

  onPageHide(): void {
    this.setPageVisible(false);
    // The page may stay alive under the main list (render thread suspended):
    // keep the session paused until it is really shown again.
    if (this.sessionId.length > 0) {
      markWindowVisible(this.sessionId, false);
    }
  }

  /**
   * Process-level foreground state, written by EntryAbility's
   * ApplicationContext listener into AppStorage. Remote does NOT register its
   * own application listener any more: a session may outlive this page
   * ("bubble → list → reopen"), and a page-scoped listener would miss the Home
   * press for that session.
   */
  private isAppInForeground(): boolean {
    return AppStorage.get<boolean>(APP_FOREGROUND_KEY) !== false;
  }

  /** Page-visible fallback for a missed onApplicationForeground. */
  private resumePausedStreamAfterShow(): void {
    if (this.pcUi || !this.sunshineProtocol || this.disposed ||
        this.sessionId.length === 0 || !this.streamPaused || !this.pageVisible ||
        this.lastState !== SESSION_STATE_CONNECTED || !this.isAppInForeground()) {
      return;
    }
    if (resumeSunshineStream(this.sessionId)) {
      this.streamPaused = false;
      // Cleared here, so the next poll does not see "pause -> running" and the
      // connect boundary never arms the grace period: arm it now. The stream
      // comes back within ~100 ms, while the window is still being sized.
      this.armSunshineResizeGrace();
      hilog.info(DOMAIN, TAG, 'remote 页面重新可见，补一次续播 session=%{public}s',
        this.sessionId);
    }
  }

  private async bootstrap(): Promise<void> {
    const resolvedId = await this.resolveSessionId();
    // The page can be destroyed while the id is being resolved (e.g. the
    // half-built window of a failed open). A dead page must not register
    // clipboard hooks or start timers.
    if (this.disposed) {
      return;
    }
    this.sessionId = resolvedId;
    if (this.sessionId.length === 0) {
      this.resolutionFailed = true;
      this.statusText = '无法确定本页所属的会话（窗口身份未登记）';
      hilog.error(DOMAIN, TAG, 'remote 页面无法确定会话归属，已禁用输入');
      return;
    }
    hilog.info(DOMAIN, TAG, 'remote 页面启动 session=%{public}s window=%{public}s',
      this.sessionId, this.ownWindowName);
    // Sunshine restarts the whole stream for a size change: its follow uses the
    // host mode table and starts from the connection's configured stream size.
    this.sunshineProtocol = this.sessionProtocol() === 'sunshine';
    this.resyncSunshineResizeFollow();
    // Sunshine local cursor: the saved connection preference decides whether the
    // host cursor is hidden for this page (OFF unless explicitly enabled); the
    // recorded host state seeds the value until the first status poll reports the
    // authoritative one.
    const cursorEntry = this.connectionEntry();
    this.sunshineLocalCursor = this.sunshineProtocol && cursorEntry !== undefined &&
      cursorEntry.sunshineLocalCursor === true;
    this.remoteCursorHidden = cursorEntry !== undefined &&
      cursorEntry.sunshineHostCursorHidden === true;
    // The two cursor switches must never both be off: a legacy record or an
    // external host change may have left both off; keep the local pointer on.
    // Only the 2in1 has the 本地光标 entry (the switch hides the SYSTEM pointer,
    // and a phone/tablet has none), so a touch form keeps the recorded value as
    // an inert preference instead of forcing it on.
    if (this.pcUi && this.sunshineProtocol && this.remoteCursorHidden &&
        !this.sunshineLocalCursor) {
      this.sunshineLocalCursor = true;
      this.persistSunshineCursorState(true, true);
    }
    // Follow-window preference (default true). When off, no window change ever
    // restarts the stream: the configured tier / custom size is kept.
    this.sunshineFollowWindow = cursorEntry === undefined ? true :
      cursorEntry.sunshineFollowWindow !== false;
    // RDP 触控屏模式: per connection, on every RDP session and every device
    // form. Default ON on a phone / tablet (a finger is the only pointer the
    // page has) and OFF on the 2in1 (its touch screen also has a mouse next to
    // it); an explicit value in the record wins on either form. The channel
    // itself is a dynamic channel that may not be up yet; the first
    // sendTouch() tells, and forwardInjectTouch() falls back for this window.
    this.rdpProtocol = this.sessionProtocol() === 'rdp';
    const savedTouchMode: boolean | undefined = cursorEntry === undefined ?
      undefined : cursorEntry.rdpTouchMode;
    this.rdpTouchMode = this.rdpProtocol &&
      (this.pcUi ? savedTouchMode === true : savedTouchMode !== false);
    if (!this.sunshineFollowWindow && this.sunshineFollowTimer >= 0) {
      clearTimeout(this.sunshineFollowTimer);
      this.sunshineFollowTimer = -1;
    }
    // Per-connection preferences of the settings sub-fan: the info panel is
    // protocol-independent, audio exists only on Sunshine / RDP (VNC stays
    // unmuted, just like the switch it does not show).
    this.infoPanelVisible = cursorEntry !== undefined &&
      cursorEntry.infoPanelVisible === true;
    this.audioMuted = this.sessionHasAudio() && cursorEntry !== undefined &&
      cursorEntry.audioMuted === true;
    markWindowOpen(this.sessionId, true);
    clipboardRegisterSession(this.sessionId);
    // onPageShow may have run (or not) before the session id was known; keep the
    // clipboard visibility in sync with the page's real visibility either way.
    clipboardSetSessionVisible(this.sessionId, this.pageVisible);
    // Same for the resume gate: onPageShow may have run before the id was
    // known, so sync windowVisible with the page's real visibility.
    markWindowVisible(this.sessionId, this.pageVisible);
    // READ_PASTEBOARD is user_grant: ask once per process with this page's host
    // context. Until it is granted the clipboard module does not read at all.
    this.requestClipboardReadPermission();
    this.attachWindowEvents();
    // Mount the Canvas now; onReady() can fire (and frames can start flowing)
    // even before the first connection status arrives.
    this.sessionResolved = true;
    this.startPolling();
    // This page may already be the second window on its VNC endpoint (opened
    // while this one was still booting): start in the paused state instead of
    // waiting for the next registry change, before the first frame can ask.
    this.startSessionsListener();
    this.syncResizePeerState(false);
  }

  /**
   * Runtime READ_PASTEBOARD request (one dialog per process; the clipboard
   * module ignores repeated calls). Without a host context the request is
   * skipped and the clipboard module stays gated — it never reads without the
   * permission.
   */
  private requestClipboardReadPermission(): void {
    try {
      const context = this.getUIContext().getHostContext();
      if (context === undefined) {
        hilog.warn(DOMAIN, TAG, 'remote 页面拿不到 host context，跳过剪贴板读取授权申请');
        return;
      }
      clipboardRequestReadPermission(context);
    } catch (error) {
      hilog.warn(DOMAIN, TAG,
        'remote 页面申请剪贴板读取权限失败：%{public}s', String(error));
    }
  }

  aboutToDisappear(): void {
    // Losing the view is NOT itself a user close: the session keeps running
    // until RemoteAbility.onDestroy decides otherwise (window X = disconnect).
    // This page never closes it here.
    this.disposed = true;
    this.teardown();
  }

  private teardown(): void {
    if (this.tornDown) {
      return;
    }
    this.tornDown = true;
    this.stopFrameTimer();
    this.stopIdleTimer();
    this.cancelBubbleMenuHide();
    this.clearBubbleMenuDismissSwallow('teardown');
    if (this.resizeFollowTimer >= 0) {
      clearTimeout(this.resizeFollowTimer);
      this.resizeFollowTimer = -1;
    }
    if (this.resizeTimeoutTimer >= 0) {
      clearTimeout(this.resizeTimeoutTimer);
      this.resizeTimeoutTimer = -1;
    }
    // Drop pending view-transform work before the surface goes away: the
    // timers would otherwise fire against a detached renderer.
    this.cancelViewSendTimer();
    this.cancelGeometryRefresh();
    this.cancelLongPress('teardown');
    this.resetTouchPressState();
    // The window (and its session) is going away: drop the held tap window and
    // forget the injected fingers without sending anything.
    this.cancelPendingInjectDown('teardown');
    this.touchInjectedIds.clear();
    this.touchInjectLastPos.clear();
    this.touchLocalGestureIds.clear();
    // The IME client must be detached before this window goes away; the call is
    // idempotent and safe when no keyboard is up.
    this.closeSoftKeyboard();
    this.touchFingerIds.clear();
    this.multiTouchBlocked = false;
    this.multiTouchActive = false;
    this.gestureActive = false;
    this.statsGeometryValid = false;
    this.detachWindowEvents();
    this.stopSessionsListener();
    this.detachRendererSurface('teardown', this.glAttachedSurfaceId);
    this.dropFramePixels();
    this.releaseCursorPixelMap();
    if (this.sessionId.length === 0) {
      return;
    }
    // The bubble position is kept when this page goes away only to be rebuilt
    // for the SAME live session (phone/tablet minimize -> 打开 sets the reopen
    // key before terminateSelf()). Every real session end deletes it, so a new
    // session never starts at an old position. The reopen key is still true
    // here: RemoteAbility.onDestroy removes it only after the window stage (and
    // therefore this page) is destroyed.
    if (AppStorage.get<boolean>(remoteReopenKeyForSession(this.sessionId)) !== true) {
      this.deleteBubblePosition();
    }
    this.releaseAllInputs('teardown');
    clipboardUnregisterSession(this.sessionId);
    markWindowOpen(this.sessionId, false);
    markWindowVisible(this.sessionId, false);
    this.setHostCursorVisible(true);
  }

  // -------------------------------------------------------------------------
  // Session id resolution. Exactly two evidence sources, in order:
  //   1) this page's own window name -> the AppStorage binding written by
  //      RemoteAbility before loadContent();
  //   2) router params — kept for compatibility with legacy launch paths.
  // A value that conflicts with the window binding is an identity conflict, not
  // something to pick from. Anything else is a guess and deliberately absent.
  // -------------------------------------------------------------------------

  private async resolveSessionId(): Promise<string> {
    // Which window is this page actually in? getWindowName() answers for THIS
    // page's UIContext (@ohos.arkui.UIContext.d.ts, API 12), unlike
    // getLastWindow(), which returns the topmost window and is therefore not
    // evidence about the window hosting this page.
    let windowName = '';
    try {
      const name = this.getUIContext().getWindowName();
      if (name !== undefined && name.length > 0) {
        windowName = name;
      }
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote 读取本窗口名失败：%{public}s', String(error));
    }
    this.ownWindowName = windowName;
    // 1) The ability published this window's session BEFORE loadContent().
    let windowSession = '';
    if (windowName.length > 0) {
      const mapped = AppStorage.get<string>(sessionKeyForWindow(windowName));
      if (mapped !== undefined && mapped.length > 0) {
        windowSession = mapped;
      }
    }
    // 2) Router params (legacy paths). They must AGREE with the window binding
    // when both exist; otherwise the page cannot know which identity is real.
    let routedSession = '';
    try {
      const params = this.getUIContext().getRouter().getParams() as RemoteRouterParams | undefined;
      if (params !== undefined && params !== null &&
          typeof params.sessionId === 'string' && params.sessionId.length > 0) {
        routedSession = params.sessionId;
      }
    } catch (error) {
      // No router context — the window binding above still applies.
    }
    if (windowSession.length > 0 && routedSession.length > 0 && windowSession !== routedSession) {
      hilog.error(DOMAIN, TAG, 'remote 窗口身份冲突 window=%{public}s bound=%{public}s routed=%{public}s',
        windowName, windowSession, routedSession);
      return '';
    }
    if (windowSession.length > 0) {
      return windowSession;
    }
    // Neither source answers: fail closed. No FIFO/registry fallback.
    return routedSession;
  }

  private setHostCursorVisible(visible: boolean): void {
    // Remember what was applied even when the call fails: refreshCursorVisibility()
    // only re-issues the call when the desired state changes.
    this.hostPointerVisible = visible;
    try {
      pointer.setPointerVisible(visible).catch((error: Error): void => {
        hilog.error(DOMAIN, TAG, '光标可见性设置失败：%{public}s', String(error));
      });
    } catch (error) {
      hilog.error(DOMAIN, TAG, '光标可见性异常：%{public}s', String(error));
    }
  }

  // -------------------------------------------------------------------------
  // Page visibility and window focus.
  // -------------------------------------------------------------------------

  private attachWindowEvents(): void {
    const name = this.ownWindowName;
    if (name.length === 0) {
      // No named window on a host that does not expose one: the page lifecycle
      // below still covers hide/show and teardown.
      return;
    }
    try {
      // findWindow() is synchronous and throws when the name is unknown; the
      // name came from this page's own UIContext, so this is THIS window.
      const own = window.findWindow(name);
      const callback = (event: window.WindowEventType): void => {
        this.onWindowEvent(event);
      };
      own.on('windowEvent', callback);
      this.ownWindow = own;
      this.windowEventCallback = callback;
      // The window itself is the authority on whether it is really in
      // full screen: the system can also enter/leave it without this page
      // (Esc, system gestures). 'windowStatusChange' reports every transition;
      // unsupported devices keep the local flag as the only source.
      const statusCallback = (status: window.WindowStatusType): void => {
        this.onWindowStatusChange(status);
      };
      try {
        own.on('windowStatusChange', statusCallback);
        this.windowStatusCallback = statusCallback;
      } catch (statusError) {
        hilog.warn(DOMAIN, TAG, '监听窗口状态失败（全屏状态仍由本地标志兜底）：%{public}s',
          String(statusError));
      }
      // Seed the rotate-entry gate from the window as it is right now: a page
      // can be created while its window is already split / floating (reopened
      // from the task cards), and no status event follows for the initial form.
      // An unreadable status keeps the default (entry shown).
      const initialStatus = this.currentWindowStatus(own);
      if (initialStatus !== undefined) {
        const initialBlocked = this.rotationBlockedByStatus(initialStatus);
        if (initialBlocked !== undefined) {
          this.rotationBlockedByWindow = initialBlocked;
        }
        hilog.info(DOMAIN, TAG,
          'remote window status initial=%{public}d(%{public}s) rotationBlocked=%{public}s',
          initialStatus, this.windowStatusName(initialStatus),
          this.rotationBlockedByWindow ? 'true' : 'false');
      }
      // The window is the authority on the soft keyboard's height. Because this
      // page renders no editable component, no ArkUI keyboard avoidance runs on
      // it: the page neither moves nor resizes while the keyboard is up
      // (verified on the phone), so the page places its own overlay above the
      // keyboard from this value. 0 = keyboard hidden.
      try {
        const heightCallback = (height: number): void => {
          this.applyKeyboardHeight(height);
        };
        own.on('keyboardHeightChange', heightCallback);
        this.keyboardHeightCallback = heightCallback;
      } catch (heightError) {
        hilog.warn(DOMAIN, TAG, '监听键盘高度失败：%{public}s', String(heightError));
      }
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '监听窗口事件失败（改用页面生命周期）：%{public}s', String(error));
    }
  }

  private detachWindowEvents(): void {
    const own = this.ownWindow;
    const callback = this.windowEventCallback;
    const statusCallback = this.windowStatusCallback;
    const heightCallback = this.keyboardHeightCallback;
    this.ownWindow = undefined;
    this.windowEventCallback = undefined;
    this.windowStatusCallback = undefined;
    this.keyboardHeightCallback = undefined;
    if (own === undefined) {
      return;
    }
    try {
      if (callback !== undefined) {
        own.off('windowEvent', callback);
      }
    } catch (error) {
      // The window may already be destroyed; the listener dies with it.
    }
    try {
      if (statusCallback !== undefined) {
        own.off('windowStatusChange', statusCallback);
      }
    } catch (error) {
      // The window may already be destroyed; the listener dies with it.
    }
    try {
      if (heightCallback !== undefined) {
        own.off('keyboardHeightChange', heightCallback);
      }
    } catch (error) {
      // The window may already be destroyed; the listener dies with it.
    }
  }

  // -------------------------------------------------------------------------
  // Soft keyboard geometry.
  //
  // The system keyboard height and the display height are px; the page's own
  // layout (remote_area, bubble, fan) is vp. The keyboard's top is a SCREEN
  // coordinate, so it is converted into Stack-local px with remote_area's
  // window origin before it is used for either the bubble clamp or the shift.
  // On a PC keyboardHeightPx stays 0 and every method here is a no-op.
  // -------------------------------------------------------------------------

  /** Height of the current screen in px, in the current orientation. */
  private screenHeightPx(): number {
    try {
      const info = display.getDefaultDisplaySync();
      const width = info.width;
      const height = info.height;
      if (width <= 0 || height <= 0) {
        return 0;
      }
      // rotation 1 / 3 is landscape: the screen's vertical extent is the
      // display's short edge, whichever orientation the API reports the pair
      // in. Portrait uses the long edge.
      const landscape = info.rotation === 1 || info.rotation === 3;
      return landscape ? Math.min(width, height) : Math.max(width, height);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '读取屏幕尺寸失败：%{public}s', String(error));
      return 0;
    }
  }

  /**
   * The soft keyboard's top edge in remote_area-local px, or -1 while the
   * geometry is unknown (keyboard hidden / area not laid out / display error):
   * screen top = screen height - keyboard height, minus the page origin.
   */
  private keyboardTopLocalPx(): number {
    if (this.keyboardHeightPx <= 0 || this.remoteAreaOriginYPx < 0) {
      return -1;
    }
    const screenHeight = this.screenHeightPx();
    if (screenHeight <= 0) {
      return -1;
    }
    return screenHeight - this.keyboardHeightPx - this.remoteAreaOriginYPx;
  }

  /**
   * Re-derives keyboardShiftPx: while the keyboard is up, the last tap point
   * (plus KEYBOARD_SHIFT_MARGIN_VP) is brought to the keyboard's top edge by
   * translating the picture up; no recent tap means no shift. The shift never
   * exceeds the picture height.
   */
  private computeKeyboardShift(): void {
    const keyboardTop = this.keyboardTopLocalPx();
    if (this.keyboardHeightPx <= 0 || keyboardTop < 0) {
      this.keyboardShiftPx = 0;
      return;
    }
    const now = Date.now();
    const recentTap = this.lastRemoteTapLocalYPx >= 0 && this.lastRemoteTapAtMs > 0 &&
      now - this.lastRemoteTapAtMs <= KEYBOARD_SHIFT_TAP_WINDOW_MS;
    if (!recentTap) {
      this.keyboardShiftPx = 0;
      return;
    }
    const ui = this.getUIContext();
    const margin = ui.vp2px(KEYBOARD_SHIFT_MARGIN_VP);
    const areaHeight = ui.vp2px(this.viewHeight);
    const wanted = this.lastRemoteTapLocalYPx + margin - keyboardTop;
    this.keyboardShiftPx = Math.round(Math.min(Math.max(wanted, 0),
      Math.max(areaHeight, 0)));
  }

  /**
   * Applies a keyboardHeightChange: recompute the shift, then re-place the
   * bubble and re-fan an open menu inside the shorter usable area. Height 0
   * clears the shift, so the picture and the bubble go back to where they were.
   */
  private applyKeyboardHeight(heightPx: number): void {
    const previous = this.keyboardHeightPx;
    this.keyboardHeightPx = heightPx > 0 ? heightPx : 0;
    if (this.keyboardHeightPx === 0) {
      this.keyboardShiftPx = 0;
    } else {
      this.computeKeyboardShift();
    }
    if (previous === this.keyboardHeightPx) {
      return;
    }
    this.layoutBubble();
    if (this.bubbleMenuVisible) {
      const angles = this.computeBubbleMenuAngles();
      if (angles.length > 0) {
        this.bubbleMenuAngles = angles;
      }
    }
  }

  /** Full picture height in vp, before the keyboard clamp. */
  private bubbleFullHeight(): number {
    // viewHeight is the CURRENT layout size (updated in onAreaChange before
    // layoutBubble() runs); bubbleAreaH can still be the previous size there.
    return this.viewHeight > 0 ? this.viewHeight : this.bubbleAreaH;
  }

  /**
   * Bottom of the area the bubble and the fan may use, in Stack-local vp: the
   * full picture while the keyboard is hidden; while it is up, the keyboard's
   * top edge plus the current shift (the picture itself is translated up by
   * that much, so the Stack-local keyboard top moves down with it).
   */
  private bubbleUsableBottom(): number {
    const full = this.bubbleFullHeight();
    if (this.keyboardHeightPx <= 0) {
      return full;
    }
    const keyboardTop = this.keyboardTopLocalPx();
    if (keyboardTop < 0) {
      return full;
    }
    const ui = this.getUIContext();
    const usable = ui.px2vp(keyboardTop) + ui.px2vp(this.keyboardShiftPx);
    return Math.min(full, usable);
  }

  /** The shift in vp for the picture Stack's .translate binding. */
  private keyboardShiftVp(): number {
    if (this.keyboardShiftPx <= 0) {
      return 0;
    }
    try {
      return this.getUIContext().px2vp(this.keyboardShiftPx);
    } catch (error) {
      const density = this.deviceDensity();
      return density > 0 ? this.keyboardShiftPx / density : 0;
    }
  }

  private onWindowEvent(event: window.WindowEventType): void {
    if (event === window.WindowEventType.WINDOW_INACTIVE) {
      // Another window now owns the keyboard/mouse: anything held here would
      // otherwise stay pressed on the server. Also drop any menu-dismiss
      // swallow state: its release may never arrive in this window.
      this.clearBubbleMenuDismissSwallow('window-inactive');
      this.releaseAllInputs('window-inactive');
      this.endGesture();
      // The user may toggle CapsLock/NumLock in that other window: re-read the
      // real lock state from the next key event.
      this.lockStateNeedsSync = true;
    } else if (event === window.WindowEventType.WINDOW_HIDDEN) {
      this.clearBubbleMenuDismissSwallow('window-hidden');
      this.setPageVisible(false);
    } else if (event === window.WindowEventType.WINDOW_SHOWN) {
      // A re-shown window must never start with a stale "drop the next press"
      // state from before it was hidden.
      this.clearBubbleMenuDismissSwallow('window-shown');
      this.setPageVisible(true);
    }
  }

  // -------------------------------------------------------------------------
  // Fullscreen, one state per session window.
  //
  // A remote session is a main window with a system title bar. On a 2-in-1/PC
  // the documented way to make that window occupy the whole screen with no
  // title bar, no dock and no status bar is maximize() with
  // MaximizePresentation.ENTER_IMMERSIVE_DISABLE_TITLE_AND_DOCK_HOVER: the
  // window enters WindowStatusType.FULL_SCREEN and the title bar/dock stay
  // hidden even when the cursor reaches the hot zone. recover() is the
  // documented reverse: it returns the main window from full screen/maximized
  // to FLOATING with the size and position it had before entering, which is
  // exactly what the bubble menu's 全屏 / 退出全屏 button needs.
  //
  // Both calls are made on THIS page's own window (ownWindow / the window name
  // from getUIContext().getWindowName()); there is no cross-window registry.
  // The page only exists after RemoteAbility's loadContent(), so the window is
  // already created and shown when a user can invoke the toggle.
  // -------------------------------------------------------------------------

  /** This page's own window; findWindow() is exact, unlike getLastWindow(). */
  private fullscreenWindow(): window.Window | undefined {
    if (this.ownWindow !== undefined) {
      return this.ownWindow;
    }
    if (this.ownWindowName.length === 0) {
      hilog.warn(DOMAIN, TAG, 'remote fullscreen 无法确定本窗口名，跳过全屏切换');
      return undefined;
    }
    try {
      return window.findWindow(this.ownWindowName);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote fullscreen 查找本窗口失败：%{public}s', String(error));
      return undefined;
    }
  }

  /** Window status as reported by the window manager, or undefined if unreadable. */
  private currentWindowStatus(own: window.Window): window.WindowStatusType | undefined {
    try {
      return own.getWindowStatus();
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote fullscreen 读取窗口状态失败：%{public}s', String(error));
      return undefined;
    }
  }

  /**
   * Whether setPreferredOrientation() cannot work in this window form: only a
   * split-screen or floating window ignores it. The blocking states are named
   * explicitly instead of testing for FULL_SCREEN, because a phone's full-screen
   * session may report either FULL_SCREEN or UNDEFINED and both must keep the
   * 横竖屏 entry. MINIMIZE / UNDEFINED say nothing about the form, so they return
   * undefined and the last known value survives.
   */
  private rotationBlockedByStatus(status: window.WindowStatusType): boolean | undefined {
    if (status === window.WindowStatusType.SPLIT_SCREEN ||
        status === window.WindowStatusType.FLOATING) {
      return true;
    }
    if (status === window.WindowStatusType.FULL_SCREEN ||
        status === window.WindowStatusType.MAXIMIZE) {
      return false;
    }
    return undefined;
  }

  /** Enum name of a window status, for the rotate-gate log line. */
  private windowStatusName(status: window.WindowStatusType): string {
    switch (status) {
      case window.WindowStatusType.FULL_SCREEN:
        return 'FULL_SCREEN';
      case window.WindowStatusType.MAXIMIZE:
        return 'MAXIMIZE';
      case window.WindowStatusType.MINIMIZE:
        return 'MINIMIZE';
      case window.WindowStatusType.FLOATING:
        return 'FLOATING';
      case window.WindowStatusType.SPLIT_SCREEN:
        return 'SPLIT_SCREEN';
      default:
        return 'UNDEFINED';
    }
  }

  /**
   * Keeps the page's full-screen flag in line with the window. The operation
   * bar sets the flag immediately for feedback, but the system can also enter
   * or leave full screen on its own (Esc / system gesture); this event makes
   * the window the final authority. MINIMIZE says nothing about full screen (a
   * minimized full-screen window is restored as it was), and UNDEFINED is not a
   * real state, so neither changes the flag.
   *
   * The same event also gates the settings sub-fan's 横竖屏 entry: a split-screen
   * / floating window ignores setPreferredOrientation(), so the entry is hidden
   * there and comes back when the window is full screen / maximized again.
   */
  private onWindowStatusChange(status: window.WindowStatusType): void {
    // One I-level line per transition, with the raw value AND its name, so a
    // real-device run can record what a phone reports in each window form.
    const rotationBlocked = this.rotationBlockedByStatus(status);
    if (rotationBlocked !== undefined) {
      this.rotationBlockedByWindow = rotationBlocked;
    }
    hilog.info(DOMAIN, TAG,
      'remote window status change=%{public}d(%{public}s) rotationBlocked=%{public}s',
      status, this.windowStatusName(status),
      this.rotationBlockedByWindow ? 'true' : 'false');
    if (status === window.WindowStatusType.FULL_SCREEN) {
      // A full-screen switch relayouts the picture, so the menu's fan no longer
      // matches and the system may never deliver the hover-leave that would
      // close it: close it here (see also closeBubbleMenuAfterFullscreen).
      this.closeBubbleMenu('window-status');
      if (!this.fullscreen) {
        this.fullscreen = true;
        hilog.info(DOMAIN, TAG,
          'remote fullscreen synced session=%{public}s entered', this.sessionId);
      }
      // The window change can move focus; re-assert it on the session container
      // so the gamepad probe keeps receiving key / axis events.
      this.requestViewFocus();
      return;
    }
    if (status === window.WindowStatusType.MINIMIZE ||
        status === window.WindowStatusType.UNDEFINED) {
      return;
    }
    this.closeBubbleMenu('window-status');
    if (this.fullscreen) {
      this.fullscreen = false;
      hilog.info(DOMAIN, TAG,
        'remote fullscreen synced session=%{public}s exited status=%{public}d',
        this.sessionId, status);
    }
    this.requestViewFocus();
  }

  /** Enters full screen; safe to call when already full screen. */
  private async enterFullscreen(): Promise<void> {
    if (this.fullscreen || this.fullscreenBusy || this.disposed) {
      return;
    }
    const own = this.fullscreenWindow();
    if (own === undefined) {
      return;
    }
    if (this.currentWindowStatus(own) === window.WindowStatusType.FULL_SCREEN) {
      // Already full screen (for example the system entered it and this page
      // has not caught up yet): only sync the flag, do not maximize again.
      this.fullscreen = true;
      hilog.info(DOMAIN, TAG, 'remote fullscreen already entered session=%{public}s', this.sessionId);
      return;
    }
    this.fullscreenBusy = true;
    try {
      const rect = own.getWindowProperties().windowRect;
      this.fullscreenRestoreRect = rect;
      hilog.info(DOMAIN, TAG,
        'remote fullscreen enter session=%{public}s restore=[%{public}d,%{public}d,%{public}d,%{public}d]',
        this.sessionId, rect.left, rect.top, rect.width, rect.height);
      await own.maximize(window.MaximizePresentation.ENTER_IMMERSIVE_DISABLE_TITLE_AND_DOCK_HOVER);
      this.fullscreen = true;
      hilog.info(DOMAIN, TAG, 'remote fullscreen entered session=%{public}s', this.sessionId);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote fullscreen 进入失败：%{public}s', String(error));
    } finally {
      this.fullscreenBusy = false;
      this.closeBubbleMenuAfterFullscreen();
    }
  }

  /** Leaves full screen and restores the pre-fullscreen floating geometry. */
  private async exitFullscreen(): Promise<void> {
    if (!this.fullscreen || this.fullscreenBusy || this.disposed) {
      return;
    }
    const own = this.fullscreenWindow();
    if (own === undefined) {
      return;
    }
    const current = this.currentWindowStatus(own);
    if (current !== undefined && current !== window.WindowStatusType.FULL_SCREEN) {
      // The system may already have left full screen on its own (Esc / system
      // gesture) while this page had not caught up. recover() on a window that
      // is already floating is error 1300001, so never call it: just bring the
      // page state in line with the window.
      this.fullscreen = false;
      hilog.info(DOMAIN, TAG,
        'remote fullscreen exit session=%{public}s window already status=%{public}d, skip recover',
        this.sessionId, current);
      return;
    }
    this.fullscreenBusy = true;
    try {
      await own.recover();
      this.fullscreen = false;
      // recover() returns before the restored geometry has been applied: reading
      // the rect here still reports the fullscreen rectangle. Log it once the
      // restore has settled; an unreadable rect is still logged as such.
      setTimeout((): void => {
        try {
          const rect = own.getWindowProperties().windowRect;
          hilog.info(DOMAIN, TAG,
            'remote fullscreen exit session=%{public}s rect=[%{public}d,%{public}d,%{public}d,%{public}d]',
            this.sessionId, rect.left, rect.top, rect.width, rect.height);
        } catch (rectError) {
          hilog.info(DOMAIN, TAG,
            'remote fullscreen exit session=%{public}s rect=unavailable error=%{public}s',
            this.sessionId, String(rectError));
        }
      }, FULLSCREEN_RECT_LOG_DELAY_MS);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote fullscreen 退出失败：%{public}s', String(error));
    } finally {
      this.fullscreenBusy = false;
      this.closeBubbleMenuAfterFullscreen();
    }
  }

  /**
   * A full-screen enter / exit relayouts the window under the pointer, and the
   * system may then never deliver the onHover(false) that normally re-arms the
   * menu's retract timer. The pointer was on a menu button when it was pressed,
   * so close the menu here instead of waiting for hover events; the next tap on
   * the bubble re-opens it at the new geometry. Called from the finally blocks,
   * so a failed transition also ends this way (the button action is complete
   * either way).
   */
  private closeBubbleMenuAfterFullscreen(): void {
    this.bubbleHoverOwner = '';
    this.bubbleHovered = false;
    this.closeBubbleMenu('fullscreen');
  }

  /** Toggle entry point for the menu's 全屏 / 退出全屏 button. */
  private async toggleFullscreen(): Promise<void> {
    if (this.fullscreen) {
      await this.exitFullscreen();
    } else {
      await this.enterFullscreen();
    }
  }

  // -------------------------------------------------------------------------
  // Floating bubble: position, edge snapping, tap / drag, and its radial menu.
  // The bubble and the menu buttons are siblings of remote_area, so nothing here
  // reaches sendPointer / sendKey (those live only on remote_area / page root).
  // -------------------------------------------------------------------------

  /** Bubble centre in vp, converted from the normalised page state. */
  private bubbleCenterX(): number {
    return this.bubbleViewX;
  }

  private bubbleCenterY(): number {
    return this.bubbleViewY;
  }

  private clampBubble(value: number, min: number, max: number): number {
    if (max <= min) {
      return (min + max) / 2;
    }
    return Math.min(Math.max(value, min), max);
  }

  /**
   * (Re)converts the normalised bubble position for the current picture size.
   * A snapped edge stays on that edge; a free bubble is clamped fully inside.
   * Called from remote_area's onAreaChange, so window resize, fullscreen enter /
   * exit and rotation all land here.
   */
  private layoutBubble(): void {
    const width = this.viewWidth;
    const height = this.viewHeight;
    if (width <= 0 || height <= 0) {
      return;
    }
    const r = BUBBLE_RADIUS_VP;
    // The keyboard shortens the area the bubble may occupy. The normalised
    // coordinates stay relative to the FULL picture, so the keyboard clamp is
    // only reflected in bubbleViewY and closing the keyboard puts the bubble
    // back where the user left it.
    const bottom = this.bubbleUsableBottom();
    if (!this.bubblePlaced) {
      this.bubblePlaced = true;
      if (this.restoreBubblePosition()) {
        // A saved position only exists after the user dragged the bubble; the
        // same live session is being shown again after a phone/tablet reopen.
        this.bubbleUserPositioned = true;
      }
    }
    if (!this.bubbleUserPositioned) {
      // Until the first drag, every picture resize re-applies the bottom-right
      // default instead of converting a stale normalised pair. The PC session
      // window is auto-adjusted about 400 ms after it opens; converting the
      // pre-adjustment pair would leave the bubble about 15 vp from the edges
      // instead of the intended 24.
      this.bubbleEdge = '';
      this.bubbleFx = this.clampBubble(width - (BUBBLE_DEFAULT_MARGIN_VP + r),
        BUBBLE_EDGE_SNAP_VP, width - BUBBLE_EDGE_SNAP_VP) / width;
      this.bubbleFy = this.clampBubble(height - (BUBBLE_DEFAULT_MARGIN_VP + r),
        BUBBLE_EDGE_SNAP_VP, height - BUBBLE_EDGE_SNAP_VP) / height;
    }
    // Convert the normalised centre with the CURRENT size, then re-apply the
    // edge state / clamp so the bubble can never be left off-picture.
    let x = this.bubbleFx * width;
    let y = this.bubbleFy * height;
    if (this.bubbleEdge === 'left' || this.bubbleEdge === 'right') {
      y = this.clampBubble(y, r, bottom - r);
    } else if (this.bubbleEdge === 'top' || this.bubbleEdge === 'bottom') {
      x = this.clampBubble(x, r, width - r);
    } else {
      // A free bubble stays at least the snap distance away from every edge, so
      // "fully inside" and "within the snap threshold" never disagree.
      x = this.clampBubble(x, BUBBLE_EDGE_SNAP_VP, width - BUBBLE_EDGE_SNAP_VP);
      y = this.clampBubble(y, BUBBLE_EDGE_SNAP_VP, bottom - BUBBLE_EDGE_SNAP_VP);
    }
    if (this.bubbleEdge === 'left') {
      x = BUBBLE_EDGE_INSET_VP;
    } else if (this.bubbleEdge === 'right') {
      x = width - BUBBLE_EDGE_INSET_VP;
    } else if (this.bubbleEdge === 'top') {
      y = BUBBLE_EDGE_INSET_VP;
    } else if (this.bubbleEdge === 'bottom') {
      // Against the real picture edge only half the bubble may stick out; above
      // the keyboard the whole bubble must stay visible.
      y = bottom < height ? bottom - r : height - BUBBLE_EDGE_INSET_VP;
    }
    this.bubbleAreaW = width;
    this.bubbleAreaH = height;
    this.bubbleViewX = x;
    this.bubbleViewY = y;
    // Only a user-positioned bubble is persisted: a default that is re-applied
    // on every resize is not a stored choice.
    if (this.bubbleUserPositioned) {
      this.saveBubblePosition();
    }
  }

  private bubbleStoreKey(): string {
    return BUBBLE_STORE_PREFIX + this.sessionId;
  }

  /** Persists the normalised position and edge state for this session. */
  private saveBubblePosition(): void {
    if (this.sessionId.length === 0 || this.bubbleAreaW <= 0 || this.bubbleAreaH <= 0) {
      return;
    }
    const value = this.bubbleFx.toString() + ',' + this.bubbleFy.toString() + ',' +
      this.bubbleEdge;
    try {
      AppStorage.setOrCreate<string>(this.bubbleStoreKey(), value);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '保存气泡位置失败：%{public}s', String(error));
    }
  }

  /** Reads this session's saved bubble position; false when none is valid. */
  private restoreBubblePosition(): boolean {
    if (this.sessionId.length === 0) {
      return false;
    }
    let saved = '';
    try {
      const value = AppStorage.get<string>(this.bubbleStoreKey());
      if (value === undefined) {
        return false;
      }
      saved = value;
    } catch (error) {
      return false;
    }
    if (saved.length === 0) {
      return false;
    }
    const parts = saved.split(',');
    if (parts.length < 2) {
      return false;
    }
    const fx = Number(parts[0]);
    const fy = Number(parts[1]);
    if (!Number.isFinite(fx) || !Number.isFinite(fy) ||
        fx < 0 || fx > 1 || fy < 0 || fy > 1) {
      return false;
    }
    this.bubbleFx = fx;
    this.bubbleFy = fy;
    const edge = parts.length > 2 ? parts[2] : '';
    if (edge === 'left' || edge === 'right' || edge === 'top' || edge === 'bottom') {
      this.bubbleEdge = edge;
    } else {
      this.bubbleEdge = '';
    }
    return true;
  }

  /** Removes this session's saved position when the session really ends. */
  private deleteBubblePosition(): void {
    if (this.sessionId.length === 0) {
      return;
    }
    try {
      AppStorage.delete(this.bubbleStoreKey());
    } catch (error) {
      // Key already gone.
    }
  }

  private onBubbleMenuLongPress(index: number): void {
    this.bubbleMenuLongPressIndex = index;
    this.bubbleMenuLongPressMs = Date.now();
  }

  private onBubbleMenuTap(index: number): void {
    // Safety net: the exclusive gesture group already prevents a tap from the
    // long-press release, but never run the action if one ever arrives.
    const held = this.bubbleMenuLongPressIndex === index &&
      Date.now() - this.bubbleMenuLongPressMs < BUBBLE_MENU_LONG_PRESS_GUARD_MS;
    if (held) {
      return;
    }
    this.runBubbleMenuAction(index);
  }

  private bubbleOpacity(): number {
    if (this.bubbleMenuVisible || this.bubbleHovered || this.bubblePressed) {
      return BUBBLE_ACTIVE_OPACITY;
    }
    return this.bubbleEdge.length > 0 ? BUBBLE_EDGE_OPACITY : BUBBLE_REST_OPACITY;
  }

  /**
   * Pointer ownership for the bubble and the menu buttons: hovering any of them
   * makes the bubble solid, hides the local remote cursor, and keeps the menu
   * open. Leaving all of them arms the ~1 s PC retract timer.
   */
  private onBubblePointerHover(owner: string, isHover: boolean): void {
    if (isHover) {
      this.bubbleHoverOwner = owner;
      this.bubbleHovered = owner === 'bubble';
      // The system pointer is visible there; the locally drawn remote cursor
      // must not stay behind as a ghost under the bubble / buttons.
      this.cursorOverlayHidden = true;
      this.cancelBubbleMenuHide();
      return;
    }
    if (this.bubbleHoverOwner !== owner) {
      // Another bubble / menu element already owns the pointer; its leave will
      // arm the timer when it is really left.
      return;
    }
    this.bubbleHoverOwner = '';
    this.bubbleHovered = false;
    this.scheduleBubbleMenuHide();
  }

  private onBubbleTap(): void {
    if (this.bubbleMenuVisible) {
      this.closeBubbleMenu('bubble-tap');
      return;
    }
    this.openBubbleMenu();
  }

  private onBubbleDragStart(): void {
    // A drag always closes the menu first: the buttons would otherwise fan out
    // around a moving centre.
    this.closeBubbleMenu('drag');
    this.cancelBubbleMenuHide();
    this.bubblePressed = true;
    // From now on the bubble belongs to the user: resizes convert the
    // normalised coordinates instead of re-applying the default corner.
    this.bubbleUserPositioned = true;
    this.bubbleDragOriginX = this.bubbleCenterX();
    this.bubbleDragOriginY = this.bubbleCenterY();
    // Dragging a snapped bubble pulls it out of the edge; it may snap again on
    // release.
    this.bubbleEdge = '';
  }

  private onBubbleDragUpdate(offsetX: number, offsetY: number): void {
    const width = this.bubbleAreaW;
    const height = this.bubbleAreaH;
    if (width <= 0 || height <= 0) {
      return;
    }
    // The keyboard's top is the bottom wall while it is up; the normalised
    // coordinates below still use the full picture height.
    const bottom = this.bubbleUsableBottom();
    // While dragging the centre may reach the very edge (the outer half is then
    // clipped by the window), which is what makes edge snapping possible; a
    // free bubble is clamped fully inside on release.
    const x = this.clampBubble(this.bubbleDragOriginX + offsetX, 0, width);
    const y = this.clampBubble(this.bubbleDragOriginY + offsetY, 0, bottom);
    this.bubbleViewX = x;
    this.bubbleViewY = y;
    this.bubbleFx = x / width;
    this.bubbleFy = y / height;
  }

  private onBubbleDragEnd(): void {
    this.bubblePressed = false;
    this.snapBubbleToEdge();
  }

  /** Snaps a released bubble to the nearest edge when it is close enough. */
  private snapBubbleToEdge(): void {
    const width = this.bubbleAreaW;
    const height = this.bubbleAreaH;
    if (width <= 0 || height <= 0) {
      return;
    }
    const bottom = this.bubbleUsableBottom();
    const r = BUBBLE_RADIUS_VP;
    let x = this.bubbleCenterX();
    let y = this.bubbleCenterY();
    let edge = '';
    let best = BUBBLE_EDGE_SNAP_VP;
    if (x <= best) {
      best = x;
      edge = 'left';
    }
    if (width - x < best) {
      best = width - x;
      edge = 'right';
    }
    if (y < best) {
      best = y;
      edge = 'top';
    }
    if (bottom - y < best) {
      best = bottom - y;
      edge = 'bottom';
    }
    if (edge === 'left' || edge === 'right') {
      // Inset by 10 vp instead of putting the centre exactly on the window edge:
      // the outer pixels belong to the system window-resize border and would
      // steal the drag. The visible shape is still a large part-circle.
      x = edge === 'left' ? BUBBLE_EDGE_INSET_VP : width - BUBBLE_EDGE_INSET_VP;
      y = this.clampBubble(y, r, bottom - r);
    } else if (edge === 'top' || edge === 'bottom') {
      // A bottom snap only half-sticks out of the real picture edge; above the
      // keyboard the whole bubble must stay visible.
      y = edge === 'top' ? BUBBLE_EDGE_INSET_VP :
        (bottom < height ? bottom - r : bottom - BUBBLE_EDGE_INSET_VP);
      x = this.clampBubble(x, r, width - r);
    } else {
      // Not close enough to snap: keep it fully inside the picture, at least
      // the snap distance from every edge.
      x = this.clampBubble(x, BUBBLE_EDGE_SNAP_VP, width - BUBBLE_EDGE_SNAP_VP);
      y = this.clampBubble(y, BUBBLE_EDGE_SNAP_VP, bottom - BUBBLE_EDGE_SNAP_VP);
    }
    this.bubbleEdge = edge;
    this.bubbleUserPositioned = true;
    this.bubbleViewX = x;
    this.bubbleViewY = y;
    this.bubbleFx = x / width;
    this.bubbleFy = y / height;
    this.saveBubblePosition();
  }

  private openBubbleMenu(): void {
    if (this.disposed) {
      return;
    }
    this.cancelBubbleMenuHide();
    // Opening the menu cancels any leftover dismissal swallow state and any
    // stale pressed button (a lost release would otherwise silently drop the
    // next mouse press in pointerDown()).
    this.clearBubbleMenuDismissSwallow('menu-open');
    this.abortSingleFingerInput();
    this.bubbleMenuLongPressIndex = -1;
    this.bubbleMenuEscPending = false;
    // Every open starts on the main ring.
    this.bubbleMenuSubmenu = '';
    const angles = this.computeBubbleMenuAngles();
    if (angles.length === 0) {
      return;
    }
    // Angles first: when the menu becomes visible the buttons must already have
    // their final positions for the appear transition to start at the bubble.
    this.bubbleMenuAngles = angles;
    this.bubbleMenuVisible = true;
  }

  /**
   * 设置 ▸: swap the main ring for its child fan at the SAME anchor. The bubble
   * button does not move and the main ring is hidden while the sub-fan is up.
   */
  private openSettingsSubmenu(): void {
    if (this.bubbleMenuSubmenu === 'settings') {
      return;
    }
    this.bubbleMenuSubmenu = 'settings';
    const angles = this.computeBubbleMenuAngles();
    if (angles.length === 0) {
      // No room for the sub-fan: keep the main ring instead of showing nothing.
      this.bubbleMenuSubmenu = '';
      const mainAngles = this.computeBubbleMenuAngles();
      this.bubbleMenuAngles = mainAngles;
      return;
    }
    this.bubbleMenuAngles = angles;
    // Swapping the ring for the sub-fan removes the old 设置 button, and the
    // system compensates with a hover-leave for it (onBubblePointerHover(
    // 'menu-N', false)), which would start the ~1 s hide timer and close the
    // menu right after opening the sub-fan on a real mouse (touch injection
    // has no hover, so it never reproduced). The old button no longer exists,
    // so its leave event is void: cancel the timer and drop the hover owner.
    // Hovering the sub-fan buttons / the bubble afterwards arms it as usual.
    this.cancelBubbleMenuHide();
    this.bubbleHoverOwner = '';
    hilog.info(DOMAIN, TAG, 'remote bubble menu settings sub-fan opened buttons=%{public}d', angles.length);
  }

  private closeBubbleMenu(reason: string): void {
    this.cancelBubbleMenuHide();
    // Every close clears any leftover dismissal swallow state and any stale
    // pressed button. The dismissing press itself calls closeBubbleMenu() BEFORE
    // setting its swallow flag, so A's one-press swallow still works.
    this.clearBubbleMenuDismissSwallow('menu-close');
    this.abortSingleFingerInput();
    this.bubbleMenuLongPressIndex = -1;
    if (!this.bubbleMenuVisible) {
      return;
    }
    this.bubbleMenuVisible = false;
    this.bubbleMenuSubmenu = '';
    this.bubbleMenuAngles = [];
    this.bubbleMenuFanRadiusVp = 0;
    hilog.info(DOMAIN, TAG, 'remote bubble menu closed reason=%{public}s', reason);
  }

  /** PC only: ~1 s after the pointer leaves the bubble and its buttons. */
  private scheduleBubbleMenuHide(): void {
    if (this.disposed || !this.bubbleMenuVisible) {
      return;
    }
    this.cancelBubbleMenuHide();
    this.bubbleMenuHideTimer = setTimeout((): void => {
      this.bubbleMenuHideTimer = -1;
      this.closeBubbleMenu('pointer-left');
    }, BUBBLE_MENU_HIDE_DELAY_MS);
  }

  private cancelBubbleMenuHide(): void {
    if (this.bubbleMenuHideTimer >= 0) {
      clearTimeout(this.bubbleMenuHideTimer);
      this.bubbleMenuHideTimer = -1;
    }
  }

  /**
   * Ends the "this press only dismisses the menu" swallow state. Cancels the
   * safety fuse as well. Called on the matching release, on a timeout with no
   * further events, when the window loses focus / the page hides (through
   * releaseAllInputs) and when the menu is opened again.
   */
  private clearBubbleMenuDismissSwallow(reason: string): void {
    if (this.bubbleMenuDismissTimer >= 0) {
      clearTimeout(this.bubbleMenuDismissTimer);
      this.bubbleMenuDismissTimer = -1;
    }
    if (this.bubbleMenuDismissSwallowTouch || this.bubbleMenuDismissSwallowMouse) {
      hilog.debug(DOMAIN, TAG, '菜单收起吞事件结束 reason=%{public}s', reason);
    }
    this.bubbleMenuDismissSwallowTouch = false;
    this.bubbleMenuDismissSwallowMouse = false;
  }

  /**
   * (Re)arms the safety fuse for a swallowed dismissal sequence. If the release
   * event is lost (window relayout, a system dialog, a dropped pointer up), the
   * fuse clears the swallow state after 2 s so the next click reaches the remote
   * again instead of the UI staying deaf.
   */
  private armBubbleMenuDismissTimeout(): void {
    if (this.bubbleMenuDismissTimer >= 0) {
      clearTimeout(this.bubbleMenuDismissTimer);
    }
    this.bubbleMenuDismissTimer = setTimeout((): void => {
      this.bubbleMenuDismissTimer = -1;
      hilog.debug(DOMAIN, TAG, '菜单收起吞事件超时，恢复远端输入');
      this.bubbleMenuDismissSwallowTouch = false;
      this.bubbleMenuDismissSwallowMouse = false;
      // If a release was lost during this sequence, a stale pressedMask would
      // still make pointerDown() ignore the next click; release it now.
      this.abortSingleFingerInput();
    }, BUBBLE_MENU_DISMISS_TIMEOUT_MS);
  }

  /**
   * The entries of the fan that is currently shown. The structure lives in
   * model/BubbleMenu.ets (pure, unit-tested):
   *   - main fan: [键盘 (phone/tablet only), 全屏 (not on a phone), 设置 ▸]; there
   *     is no 最小化 / 主列表 / 关闭 any more (see the pcUi/phoneUi comment
   *     above); 设置 owns the settings sub-fan (cursor switches, the info panel,
   *     the phone's rotate switch);
   *   - 设置 sub-fan: settingsSubmenuEntries() — 本地光标? (Sunshine on the 2in1
   *     only: it hides the SYSTEM pointer, and a phone/tablet has none),
   *     远端光标? (Sunshine), 音频? (Sunshine/RDP), 信息面板, 触控屏? (RDP on
   *     every device form), 横竖屏? (phone whose window allows rotation) (no 返回
   *     item; tapping the bubble or outside the menu closes the whole menu).
   */
  private bubbleMenuEntries(): BubbleMenuEntry[] {
    if (this.bubbleMenuSubmenu === 'settings') {
      const entries = settingsSubmenuEntries(this.sunshineProtocol, this.pcUi,
        this.sessionHasAudio(), this.showRotateEntry(), this.showTouchModeEntry());
      // The 录屏 entry's label follows the live recording state (停止录制 while
      // active); the fan itself renders icons only.
      const recordLabel = recordingMenuLabel(this.recordingActive);
      for (let i = 0; i < entries.length; i++) {
        if (entries[i].id === 'record') {
          entries[i].label = recordLabel;
        }
      }
      return entries;
    }
    return mainBubbleMenuEntries(this.pcUi, this.phoneUi, this.sunshineProtocol,
      this.sessionHasAudio(), this.showRotateEntry(), this.pcUi,
      this.showTouchModeEntry());
  }

  /**
   * 横竖屏 entry gate: a phone, in a window form where setPreferredOrientation()
   * works. Split screen and floating windows ignore that call, so the entry is
   * hidden there; the window's status change re-evaluates it and closing the
   * open menu (see onWindowStatusChange) makes the next open rebuild the fan.
   */
  private showRotateEntry(): boolean {
    return this.phoneUi && !this.rotationBlockedByWindow;
  }

  /**
   * 触控屏 entry gate: every RDP session, on every device form (phone, tablet,
   * 2in1). The channel's availability is decided by the native side on the
   * first send; an unavailable channel degrades the switch at runtime.
   */
  private showTouchModeEntry(): boolean {
    return this.rdpProtocol;
  }

  private bubbleMenuCount(): number {
    return this.bubbleMenuEntries().length;
  }

  private bubbleMenuAction(index: number): string {
    const entries = this.bubbleMenuEntries();
    return index >= 0 && index < entries.length ? entries[index].id : '';
  }

  /** Sub-fan switch state: ON buttons are highlighted (光标/音频/信息面板). */
  private bubbleMenuChecked(index: number): boolean {
    const action = this.bubbleMenuAction(index);
    // 键盘 is the main fan's one stateful button: ON = the system keyboard is
    // attached. The remaining switches all live in the settings sub-fan.
    if (action === 'keyboard') {
      return this.softKeyboardOpen;
    }
    if (this.bubbleMenuSubmenu !== 'settings') {
      return false;
    }
    if (action === 'local-cursor') {
      return this.sunshineLocalCursor;
    }
    if (action === 'remote-cursor') {
      // The host cursor is shown (switch ON) when it is not hidden.
      return !this.remoteCursorHidden;
    }
    if (action === 'info-panel') {
      return this.infoPanelVisible;
    }
    if (action === 'audio') {
      return !this.audioMuted;
    }
    if (action === 'touch-mode') {
      return this.rdpTouchMode;
    }
    if (action === 'record') {
      return this.recordingActive;
    }
    return false;
  }

  /**
   * Large fan geometry whenever ANY layer of the current form (main ring or the
   * settings sub-fan) has four or more items. The main ring now tops out at
   * three (keyboard / fullscreen / settings), so this only fires for a Sunshine
   * settings sub-fan (on the 2in1 that is 本地光标 + 远端光标 + 音频 + 信息面板,
   * on a phone 远端光标 + 音频 + 信息面板 + 横竖屏). Both layers share the same
   * size; computeBubbleMenuAngles() may then grow the radius further when a
   * corner leaves too little free arc.
   */
  private bubbleMenuLargeFan(): boolean {
    const mainCount = mainBubbleMenuEntries(this.pcUi, this.phoneUi,
      this.sunshineProtocol, this.sessionHasAudio(), this.showRotateEntry(),
      this.pcUi, this.showTouchModeEntry()).length;
    const subCount = settingsSubmenuEntries(this.sunshineProtocol, this.pcUi,
      this.sessionHasAudio(), this.showRotateEntry(),
      this.showTouchModeEntry()).length;
    return mainCount >= 4 || subCount >= 4;
  }

  /** Button diameter: a four-item layer (either level) uses the larger buttons. */
  private bubbleMenuButtonSize(): number {
    return this.bubbleMenuLargeFan() ? BUBBLE_MENU_BUTTON_LARGE_VP : BUBBLE_MENU_BUTTON_VP;
  }

  private bubbleMenuButtonRadius(): number {
    return this.bubbleMenuButtonSize() / 2;
  }

  /** Radius of the fan currently shown: searched radius, else the preferred. */
  private bubbleMenuRadius(): number {
    return this.bubbleMenuFanRadiusVp > 0 ? this.bubbleMenuFanRadiusVp :
      this.bubbleMenuPreferredRadius();
  }

  /** Preferred fan radius of this size class (the search may grow it). */
  private bubbleMenuPreferredRadius(): number {
    return this.bubbleMenuLargeFan() ? BUBBLE_MENU_RADIUS_LARGE_VP : BUBBLE_MENU_RADIUS_VP;
  }

  /** Clearance from the picture edge for every button circle. */
  private bubbleMenuSafe(): number {
    return this.bubbleMenuButtonRadius() + BUBBLE_MENU_EDGE_GAP_VP;
  }

  private bubbleMenuIconVp(): number {
    return this.bubbleMenuLargeFan() ? BUBBLE_MENU_ICON_LARGE_VP : BUBBLE_MENU_ICON_VP;
  }

  private bubbleMenuButtonX(index: number): number {
    const w = this.bubbleAreaW;
    if (index < 0 || index >= this.bubbleMenuAngles.length || w <= 0) {
      return this.bubbleCenterX();
    }
    // Shared with the unit test so the label self-check sees the exact geometry.
    return fanButtonX(this.bubbleCenterX(), this.bubbleMenuRadius(),
      this.bubbleMenuAngles[index], this.bubbleMenuSafe(), w);
  }

  private bubbleMenuButtonY(index: number): number {
    // The fan is clamped against the usable bottom (the keyboard top while the
    // keyboard is up), not the full picture.
    const h = this.bubbleUsableBottom();
    if (index < 0 || index >= this.bubbleMenuAngles.length || h <= 0) {
      return this.bubbleCenterY();
    }
    return fanButtonY(this.bubbleCenterY(), this.bubbleMenuRadius(),
      this.bubbleMenuAngles[index], this.bubbleMenuSafe(), h);
  }

  private bubbleMenuAngleGap(a: number, b: number): number {
    let diff = Math.abs(a - b) % 360;
    if (diff > 180) {
      diff = 360 - diff;
    }
    return diff;
  }

  /** True when every button circle of this fan is fully inside the picture. */
  private bubbleMenuFits(angles: number[], width: number, height: number,
    radius: number): boolean {
    const safe = this.bubbleMenuSafe();
    for (let i = 0; i < angles.length; i++) {
      const rad = angles[i] * Math.PI / 180;
      const x = this.bubbleCenterX() + radius * Math.cos(rad);
      const y = this.bubbleCenterY() + radius * Math.sin(rad);
      if (x < safe || x > width - safe || y < safe || y > height - safe) {
        return false;
      }
    }
    return true;
  }

  /**
   * True when every button circle of this fan is fully inside the picture and,
   * with requireNoOverlap, no two button circles come closer than the button
   * diameter plus BUBBLE_MENU_BUTTON_GAP_VP. The 1 vp gap keeps a layout that
   * only just touches in vp from ending up sub-pixel overlapping after the
   * button centres are rounded to screen pixels.
   */
  private bubbleMenuAnglesFit(angles: number[], width: number, height: number,
    requireNoOverlap: boolean, radius: number): boolean {
    if (!this.bubbleMenuFits(angles, width, height, radius)) {
      return false;
    }
    if (!requireNoOverlap) {
      return true;
    }
    const diameter = this.bubbleMenuButtonSize() + BUBBLE_MENU_BUTTON_GAP_VP;
    for (let i = 0; i < angles.length; i++) {
      for (let j = i + 1; j < angles.length; j++) {
        const radI = angles[i] * Math.PI / 180;
        const radJ = angles[j] * Math.PI / 180;
        const dx = this.bubbleCenterX() + radius * Math.cos(radI) -
          (this.bubbleCenterX() + radius * Math.cos(radJ));
        const dy = this.bubbleCenterY() + radius * Math.sin(radI) -
          (this.bubbleCenterY() + radius * Math.sin(radJ));
        if (Math.sqrt(dx * dx + dy * dy) < diameter) {
          return false;
        }
      }
    }
    return true;
  }

  /**
   * Best layout of the current fan on one circle of the given radius: the
   * widest span whose button circles are all inside the picture (and, with
   * requireNoOverlap, keep the button-diameter-plus-gap clearance apart),
   * centred as close as possible to `inward`. An empty array means no layout at
   * any allowed span. The gap only makes the no-overlap pass stricter: when the
   * preferred radius cannot satisfy it, computeBubbleMenuAngles() grows the
   * radius, so a just-touching layout never falls through to the overlap-allowed
   * second pass.
   */
  private bubbleMenuSearchAngles(count: number, maxSpan: number, inward: number,
    width: number, height: number, radius: number,
    requireNoOverlap: boolean): number[] {
    for (let span = maxSpan; span >= BUBBLE_MENU_MIN_SPAN_DEG; span -= 10) {
      let bestCenter = 0;
      let bestGap = 361;
      // 1 deg steps: near an edge the set of fitting centres can be only a few
      // degrees wide; a coarser grid would miss it and shrink the span
      // needlessly.
      for (let center = 0; center < 360; center += 1) {
        const angles = bubbleMenuAnglesFor(count, center, span);
        if (!this.bubbleMenuAnglesFit(angles, width, height, requireNoOverlap,
          radius)) {
          continue;
        }
        const gap = this.bubbleMenuAngleGap(center, inward);
        if (gap < bestGap) {
          bestGap = gap;
          bestCenter = center;
        }
      }
      if (bestGap <= 360) {
        return bubbleMenuAnglesFor(count, bestCenter, span);
      }
    }
    return [];
  }

  /**
   * Absolute angles for the menu buttons of the CURRENT fan (main ring or the
   * 设置 sub-fan). Both fans follow the SAME rule: the fan is centred on the
   * direction towards the picture centre and as wide as the preferred span
   * (model/BubbleMenu.ets); when a button circle would cross an edge the
   * search shrinks the span and rotates the fan.
   *
   * Search order: (1) no-overlap first — starting at the preferred radius and
   * growing it by BUBBLE_MENU_RADIUS_STEP_VP up to BUBBLE_MENU_RADIUS_MAX_VP, a
   * snapped-in-a-corner bubble needs a longer arc to keep the same buttons
   * apart on the shorter free arc; (2) only when no radius has such a layout,
   * the preferred radius accepts any fully-inside layout; (3) the narrowest
   * fan as the last-resort fallback, with the per-button clamp (fanButtonX/Y)
   * as the final guard. The first button is always at the -end and the last at
   * the +end, so the last entry keeps the outermost / right-top position.
   */
  private computeBubbleMenuAngles(): number[] {
    const width = this.bubbleAreaW;
    // Every button must stay above the keyboard too, so the fan searches in the
    // area the bubble itself may use.
    const height = this.bubbleUsableBottom();
    const count = this.bubbleMenuCount();
    // The renderer reads this through bubbleMenuRadius(); it must be back to
    // the preferred radius before any return, including the empty one.
    this.bubbleMenuFanRadiusVp = 0;
    if (width <= 0 || height <= 0 || count <= 0) {
      return [];
    }
    // Preferred direction: towards the picture centre. Dead centre has no
    // direction, so the fan opens downwards there.
    let inward = 90;
    const dx = width / 2 - this.bubbleCenterX();
    const dy = height / 2 - this.bubbleCenterY();
    if (Math.abs(dx) > 1 || Math.abs(dy) > 1) {
      inward = Math.atan2(dy, dx) * 180 / Math.PI;
    }
    const submenu = this.bubbleMenuSubmenu !== '';
    const maxSpan = bubbleMenuSpanFor(count, submenu);
    // Pass 1: no overlap, growing the radius when the preferred arc is too
    // tight. The field is set BEFORE the returned angles are assigned to
    // bubbleMenuAngles, so the render that follows sees the same radius.
    for (let radius = this.bubbleMenuPreferredRadius();
         radius <= BUBBLE_MENU_RADIUS_MAX_VP;
         radius += BUBBLE_MENU_RADIUS_STEP_VP) {
      const angles = this.bubbleMenuSearchAngles(count, maxSpan, inward, width,
        height, radius, true);
      if (angles.length > 0) {
        this.bubbleMenuFanRadiusVp = radius;
        return angles;
      }
    }
    // Pass 2: no radius keeps the buttons apart; keep the preferred radius and
    // accept any fully-inside layout (historical behaviour).
    const insideOnly = this.bubbleMenuSearchAngles(count, maxSpan, inward, width,
      height, this.bubbleMenuPreferredRadius(), false);
    if (insideOnly.length > 0) {
      return insideOnly;
    }
    return bubbleMenuAnglesFor(count, inward, BUBBLE_MENU_MIN_SPAN_DEG);
  }

  /**
   * Runs one menu action. 设置 ▸ swaps the fan in place; the sub-fan switches
   * (cursor switches, the info panel) keep the menu open so the highlight
   * refreshes; the rotate switch and the final actions close it first / after.
   */
  private runBubbleMenuAction(index: number): void {
    const action = this.bubbleMenuAction(index);
    hilog.info(DOMAIN, TAG, 'remote bubble menu action=%{public}s', action);
    if (action.length === 0) {
      return;
    }
    if (action === 'settings') {
      this.openSettingsSubmenu();
      return;
    }
    // Cursor switches: the toggle persists its state; the menu stays open so
    // the checked ring follows the new state. Closing happens through the
    // existing paths (tapping the picture / the bubble, hover leave).
    if (action === 'local-cursor') {
      this.toggleSunshineLocalCursor();
      return;
    }
    if (action === 'remote-cursor') {
      this.toggleSunshineRemoteCursor();
      return;
    }
    if (action === 'audio') {
      this.toggleAudioMuted();
      return;
    }
    if (action === 'info-panel') {
      this.infoPanelVisible = !this.infoPanelVisible;
      this.persistInfoPanelVisible(this.infoPanelVisible);
      return;
    }
    if (action === 'record') {
      this.handleRecordingMenuAction();
      return;
    }
    if (action === 'touch-mode') {
      this.toggleRdpTouchMode();
      return;
    }
    if (action === 'rotate') {
      this.toggleOrientation();
      // The rotation re-lays out the picture and onAreaChange would close the
      // menu anyway; close it deterministically here.
      this.closeBubbleMenu('action-rotate');
      return;
    }
    this.closeBubbleMenu('action-' + action);
    if (action === 'keyboard') {
      // The menu is already closed above ('action-keyboard'): attach / detach the
      // system input method. Toggling off from the menu is the same path the
      // IME's own hide key and the back key take.
      this.toggleSoftKeyboard();
    } else if (action === 'fullscreen') {
      this.toggleFullscreen();
    } else if (action === 'paste-remote') {
      // Fire-and-forget: read the local plain text and type it into the remote
      // through sendText (same path as the soft keyboard's sendTextSequence).
      this.pasteLocalClipboardToRemote();
    }
  }

  /**
   * 横竖屏 (phone only): flips the window's preferred orientation. A session
   * window does not follow the system rotation, so this button alone decides
   * its direction. The choice is saved on the current connection record (the
   * session window's source of truth), so reopening the window, killing the
   * process or restarting the app keeps opening this connection in the same
   * direction; a connection never chosen follows the screen at open time. The
   * process-local memory is written as well, but only as the fallback for a
   * session that is not bound to a connection record. The current direction
   * comes from the presented picture shape. The choice is recorded before the
   * request is issued, so a refused call still leaves the next window
   * consistent with the button the user pressed.
   */
  private toggleOrientation(): void {
    if (!this.phoneUi) {
      return;
    }
    if (this.rotationBlockedByWindow) {
      // Split screen / floating windows ignore setPreferredOrientation(); the
      // settings sub-fan already hides the entry there, and this guard keeps a
      // stale tap (or a programmatic call) from issuing a call that cannot work.
      hilog.info(DOMAIN, TAG,
        'remote 横竖屏切换忽略：分屏/悬浮窗下 setPreferredOrientation 不生效');
      return;
    }
    const own = this.fullscreenWindow();
    if (own === undefined) {
      hilog.warn(DOMAIN, TAG, 'remote 横竖屏切换失败：拿不到本窗口实例');
      return;
    }
    const landscape = this.viewWidth > this.viewHeight;
    const target = landscape ? window.Orientation.PORTRAIT : window.Orientation.LANDSCAPE;
    rememberSessionOrientation(target === window.Orientation.LANDSCAPE);
    // Persist on the connection as well: connection record first, process
    // memory only when the session has no connection record (see the doc above).
    this.persistSessionOrientation(target === window.Orientation.LANDSCAPE);
    try {
      // 2in1 上 setPreferredOrientation 不可用（旋转只在 phone/tablet 有定义）；
      // 入口已有 if (!this.phoneUi) return 门控，编译器不识别运行时门控，按官方注释方式抑制。
      // @SuppressWarnings syscap
      own.setPreferredOrientation(target).catch((error: Error): void => {
        hilog.warn(DOMAIN, TAG, 'remote 横竖屏切换失败：%{public}s', String(error));
        this.showCursorNotice('横竖屏切换失败');
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote 横竖屏切换异常：%{public}s', String(error));
      this.showCursorNotice('横竖屏切换失败');
    }
  }

  /**
   * Records the 横竖屏 choice on the saved connection, same pattern as the
   * other per-connection switches: the live record is updated and
   * upsertConnection() persists a normalized copy, so no other field is lost.
   * An orphan session (no connection record) is skipped; the process-local
   * memory still covers the next window in this process.
   */
  private persistSessionOrientation(landscape: boolean): void {
    const entry = this.connectionEntry();
    if (entry === undefined) {
      return;
    }
    const orientation = landscape ? ORIENTATION_LANDSCAPE : ORIENTATION_PORTRAIT;
    if (entry.orientation === orientation) {
      return;
    }
    entry.orientation = orientation;
    upsertConnection(entry);
  }

  /**
   * Disconnect = the same terminal path as the title-bar X.
   *
   * That path is: the main window closes -> RemoteAbility.onWindowStageDestroy
   * clears the window registry -> RemoteAbility.onDestroy calls
   * closeSessionById(). windowStageClose() itself only logs and returns false
   * (keep the default close); it contains no disconnect logic. destroyWindow()
   * is not an option here: its documentation covers system / child / floating /
   * modal windows, not an ability main window. terminateSelf() ends exactly this
   * UIAbility instance, so onDestroy runs the same closeSessionById() and the
   * list + tray observers get their normal notifyChanged() update. No second
   * disconnect implementation is introduced.
   */
  private disconnectThisSession(): void {
    if (this.disconnectRequested || this.disposed) {
      return;
    }
    const context = this.getUIContext().getHostContext();
    if (context === undefined) {
      hilog.warn(DOMAIN, TAG, 'remote bubble menu 断开失败：拿不到 host context');
      return;
    }
    this.disconnectRequested = true;
    hilog.info(DOMAIN, TAG, 'remote bubble menu disconnect session=%{public}s', this.sessionId);
    const ability: common.UIAbilityContext = context as common.UIAbilityContext;
    const close: () => void = (): void => {
      ability.terminateSelf().catch((error: Error): void => {
        this.disconnectRequested = false;
        hilog.warn(DOMAIN, TAG, 'remote bubble menu 断开失败：%{public}s', String(error));
      });
    };
    // A session window restored from the task switcher leaves the connection
    // list in the background; raise it before this instance goes away, or the
    // phone lands on the launcher after disconnecting. 2-in-1 already has the
    // list visible behind the session window.
    if (deviceInfo.deviceType === '2in1') {
      close();
      return;
    }
    const listWant: Want = {
      bundleName: ability.abilityInfo.bundleName,
      abilityName: 'EntryAbility'
    };
    ability.startAbility(listWant).then((): void => {
      close();
    }).catch((error: Error): void => {
      hilog.warn(DOMAIN, TAG, 'remote bubble menu 断开前恢复主列表失败：%{public}s', String(error));
      close();
    });
  }

  // -------------------------------------------------------------------------
  // Remote resolution follow (PC, phone and tablet).
  //
  // Target = the XComponent surface in PHYSICAL pixels. PC is proportionally
  // scaled down to 1920x1200; phone / tablet keep the screen aspect ratio and
  // only cap the long side at 1920, so a portrait window asks for a portrait
  // remote desktop. Both round to even numbers. A session that is refused stops
  // following permanently; one that times out or whose request is not accepted
  // burns that target and only after RESIZE_MAX_FAILED_TARGETS distinct failures
  // stops the follow for the current connection generation (a reconnect clears
  // the count). A target is sent at most once per connection, so an approximate
  // server answer cannot trigger a "few pixels off" loop.
  // -------------------------------------------------------------------------

  /** Identity of one requested target, used to remember failed sizes. */
  private static resizeTargetKey(width: number, height: number): string {
    return width.toString() + 'x' + height.toString();
  }

  /**
   * Picture area in physical px, or [] when it is not known yet. Both the
   * VNC/RDP follow and the Sunshine mode selection read the same XComponent
   * size through this.
   */
  private pictureAreaPx(): number[] {
    if (this.viewWidth <= 0 || this.viewHeight <= 0) {
      return [];
    }
    try {
      // vp2px uses this window's density; the XComponent surface is allocated
      // at this physical size, so this is the picture area in px (not vp).
      const ui = this.getUIContext();
      const width = Math.round(ui.vp2px(this.viewWidth));
      const height = Math.round(ui.vp2px(this.viewHeight));
      return width > 0 && height > 0 ? [width, height] : [];
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'remote resize 读取 surface 物理尺寸失败：%{public}s', String(error));
      return [];
    }
  }

  /** Target remote size in px, or [] when this session must not request one. */
  private resizeTarget(): number[] {
    if (!this.followRemoteSize || this.disposed || this.resizeDisabled) {
      return [];
    }
    const area = this.pictureAreaPx();
    if (area.length !== 2) {
      return [];
    }
    const width = area[0];
    const height = area[1];
    this.resizeAreaW = width;
    this.resizeAreaH = height;
    if (this.resizePcForm) {
      const scale = Math.min(1, FOLLOW_MAX_WIDTH_PX / width, FOLLOW_MAX_HEIGHT_PX / height);
      // Round, then keep the value even and never above the rounded cap.
      const targetW = Math.floor(Math.round(width * scale) / 2) * 2;
      const targetH = Math.floor(Math.round(height * scale) / 2) * 2;
      if (targetW < FOLLOW_MIN_WIDTH_PX || targetH < FOLLOW_MIN_HEIGHT_PX) {
        return [];
      }
      return [targetW, targetH];
    }
    // Phone / tablet: preserve the screen aspect ratio. Portrait stays
    // portrait (the short side becomes the remote width).
    const scale = Math.min(1, FOLLOW_MAX_LONG_SIDE_PX / Math.max(width, height));
    const targetW = Math.floor(Math.round(width * scale) / 2) * 2;
    const targetH = Math.floor(Math.round(height * scale) / 2) * 2;
    if (Math.min(targetW, targetH) < FOLLOW_MOBILE_MIN_SHORT_SIDE_PX) {
      return [];
    }
    return [targetW, targetH];
  }

  // --- Sunshine automatic mode selection -----------------------------------
  //
  // A Sunshine resize is not an in-place RFB/RDP desktop resize: the backend
  // stops the stream, cancels it and restarts it at one of the host's virtual
  // display modes (the stream size is reported as status.resize while this
  // happens). Therefore the window area is mapped onto the host mode table
  // (model/SunshineResolutions.ets) instead of the local scale rules above, and
  // the request is throttled much harder.

  /** Saved connection of this session, or undefined for an orphan session. */
  private connectionEntry(): ConnectionEntry | undefined {
    const session = findSession(this.sessionId);
    if (session === undefined || session.connectionId.length === 0) {
      return undefined;
    }
    return findConnection(session.connectionId);
  }

  /** Configured stream size of the owning connection ('' when unknown). */
  private sunshineConfiguredSize(): number[] {
    const entry = this.connectionEntry();
    if (entry === undefined) {
      return [];
    }
    const width = entry.sunshineWidth;
    const height = entry.sunshineHeight;
    if (typeof width !== 'number' || typeof height !== 'number' ||
        width <= 0 || height <= 0) {
      return [];
    }
    return [width, height];
  }

  /**
   * (Re)initialises the Sunshine follow for a connection generation: the stream
   * restarts at the configured sunshineWidth/Height, so that is the current
   * stream size until the connected status / status.resize says otherwise.
   */
  private resyncSunshineResizeFollow(): void {
    if (!this.sunshineProtocol) {
      return;
    }
    const configured = this.sunshineConfiguredSize();
    if (configured.length === 2) {
      this.sunshineStreamW = configured[0];
      this.sunshineStreamH = configured[1];
    }
    this.sunshineLastTargetW = 0;
    this.sunshineLastTargetH = 0;
  }

  /**
   * Sunshine resize follow timer: 700 ms by default, the debounce a drag needs
   * (it produces many interim sizes). Callers that know the exact remaining
   * wait re-arm with their own delay: the throttle branch passes what is left
   * of the 2 s window, the grace branch the remaining grace + 50 ms.
   */
  private scheduleSunshineResizeFollow(delayMs: number = SUNSHINE_RESIZE_SETTLE_MS): void {
    if (this.disposed || this.sessionId.length === 0 || !this.sunshineFollowWindow) {
      return;
    }
    if (this.sunshineFollowTimer >= 0) {
      clearTimeout(this.sunshineFollowTimer);
    }
    this.sunshineFollowTimer = setTimeout((): void => {
      this.sunshineFollowTimer = -1;
      this.maybeRequestSunshineSize();
    }, delayMs);
  }

  /**
   * Asks the backend to restart the stream at the host mode that best matches
   * the picture area. Guards: connected only, outside the post-resume grace
   * period (re-scheduled instead of dropped), >= 2 s since the previous
   * request, and the target must differ from both the last request and the
   * current stream size.
   */
  private maybeRequestSunshineSize(): void {
    if (this.disposed || this.sessionId.length === 0 || !this.sunshineProtocol ||
        !this.sunshineFollowWindow) {
      // Follow-window OFF: never restart the stream for a window change, not even
      // from the post-reconnect re-evaluation in applyStatus().
      return;
    }
    if (this.lastState !== SESSION_STATE_CONNECTED) {
      return;
    }
    const area = this.pictureAreaPx();
    if (area.length !== 2) {
      return;
    }
    const target = selectSunshineMode(area[0], area[1]);
    if (target.width <= 0 || target.height <= 0) {
      return;
    }
    const now = Date.now();
    const sinceLast = now - this.sunshineLastRequestMs;
    if (sinceLast < SUNSHINE_RESIZE_MIN_INTERVAL_MS) {
      // Throttled: try once more when the 2 s window opens instead of dropping
      // this evaluation. The retry re-checks target vs current stream size, so a
      // just-finished resize restart cannot start another one.
      this.scheduleSunshineResizeFollow(SUNSHINE_RESIZE_MIN_INTERVAL_MS - sinceLast);
      return;
    }
    if (this.sunshineStreamW > 0 && this.sunshineStreamH > 0 &&
        Math.abs(target.width - this.sunshineStreamW) <= FOLLOW_TOLERANCE_PX &&
        Math.abs(target.height - this.sunshineStreamH) <= FOLLOW_TOLERANCE_PX) {
      return;
    }
    if (target.width === this.sunshineLastTargetW &&
        target.height === this.sunshineLastTargetH) {
      return;
    }
    const graceLeftMs = this.sunshineSkipGraceUntil - now;
    if (graceLeftMs > 0) {
      // Still inside the post-resume grace period (the window may be settling):
      // ask again once it has expired instead of dropping this evaluation.
      this.scheduleSunshineResizeFollow(graceLeftMs + 50);
      hilog.debug(DOMAIN, TAG,
        'sunshine resize deferred (grace %{public}d ms left) session=%{public}s target=%{public}dx%{public}d',
        graceLeftMs, this.sessionId, target.width, target.height);
      return;
    }
    // The attempt is throttled even when the native side refuses it.
    const outcome = this.sendResizeRequest(target.width, target.height);
    if (outcome === 'grace') {
      // Not an attempt: keep the throttle history. Only reachable if the grace
      // period was armed after the check above.
      return;
    }
    this.sunshineLastRequestMs = now;
    this.sunshineLastTargetW = target.width;
    this.sunshineLastTargetH = target.height;
    this.sunshineSkipGraceUntil = 0;
    const accepted = outcome === 'sent';
    if (!accepted) {
      hilog.warn(DOMAIN, TAG,
        'sunshine resize 请求未被受理 session=%{public}s area=%{public}dx%{public}d target=%{public}dx%{public}d',
        this.sessionId, area[0], area[1], target.width, target.height);
      return;
    }
    this.sunshineStreamW = target.width;
    this.sunshineStreamH = target.height;
    hilog.info(DOMAIN, TAG,
      'sunshine resize request session=%{public}s area=%{public}dx%{public}d target=%{public}dx%{public}d',
      this.sessionId, area[0], area[1], target.width, target.height);
  }

  // --- Sunshine cursor switches ---------------------------------------------
  //
  // Two INDEPENDENT switches: 本地光标 (this client's own pointer) and 远端光标
  // (the cursor the HOST draws into the video). Turning the host cursor off is
  // what makes the local arrow feel instant; the user decides each end. The host
  // state is host-wide and outlives this app, so it is recorded on the connection.
  // 本地光标 only hides / keeps visible the SYSTEM pointer, so its entry (and the
  // interlock below) exists on the 2in1 only: a phone/tablet has no system
  // pointer, Sunshine sends no cursor shape, and the interlock would lock the
  // switch on and leave a touch picture with no pointer at all.

  /**
   * Asks the backend to hide (true) / show (false) the host cursor and records
   * the result. Returns false when the backend refused / the interface is not
   * available yet. `force` makes the backend send the chord once even when its
   * recorded state already matches (the runtime switch needs that), while the
   * connect-time auto-align keeps the idempotent no-force call.
   */
  private applySunshineHostCursorHidden(hidden: boolean, force: boolean = false): boolean {
    if (!this.sunshineProtocol || this.sessionId.length === 0) {
      return false;
    }
    const accepted = setRemoteCursorHidden(this.sessionId, hidden, force);
    if (!accepted) {
      // A not-connected session still RECORDS the desired state in the backend
      // and sends it once connected (see the NAPI contract), so the preference
      // must not be reverted here — only a refusal on a live session is a real
      // failure.
      if (this.lastState === SESSION_STATE_CONNECTED) {
        hilog.warn(DOMAIN, TAG,
          'sunshine 远端光标切换未被受理 session=%{public}s hidden=%{public}s',
          this.sessionId, String(hidden));
        return false;
      }
      hilog.info(DOMAIN, TAG,
        'sunshine 远端光标期望状态已记录（未连接）session=%{public}s hidden=%{public}s',
        this.sessionId, String(hidden));
    }
    this.remoteCursorHidden = hidden;
    // The two cursor switches must never both be off: hiding the host cursor
    // while the local cursor is off turns the local pointer back on. Only the
    // 2in1 shows 本地光标, so a touch form keeps its recorded value instead of
    // being forced into a switch state it cannot see or undo.
    if (this.pcUi && hidden && !this.sunshineLocalCursor) {
      this.sunshineLocalCursor = true;
    }
    this.persistSunshineCursorState(this.sunshineLocalCursor, hidden);
    // The local cursor switch decides whether the system pointer may be hidden.
    this.refreshCursorVisibility(true);
    return true;
  }

  /**
   * Records the local-cursor preference and the host cursor state on the saved
   * connection. findConnection() returns the live record; upsertConnection()
   * persists a normalized copy, so no other field can be lost.
   */
  private persistSunshineCursorState(localCursor: boolean, hostHidden: boolean): void {
    const entry = this.connectionEntry();
    if (entry === undefined) {
      return;
    }
    if (entry.sunshineLocalCursor === localCursor &&
        entry.sunshineHostCursorHidden === hostHidden) {
      return;
    }
    entry.sunshineLocalCursor = localCursor;
    entry.sunshineHostCursorHidden = hostHidden;
    upsertConnection(entry);
  }

  /**
   * Records the audio-switch preference on the saved connection, same pattern
   * as the cursor helper above: the live record is updated and upsertConnection()
   * persists a normalized copy, so no other field can be lost.
   */
  private persistAudioMuted(muted: boolean): void {
    const entry = this.connectionEntry();
    if (entry === undefined || entry.audioMuted === muted) {
      return;
    }
    entry.audioMuted = muted;
    upsertConnection(entry);
  }

  /** Records the info-panel visibility on the saved connection. */
  private persistInfoPanelVisible(visible: boolean): void {
    const entry = this.connectionEntry();
    if (entry === undefined || entry.infoPanelVisible === visible) {
      return;
    }
    entry.infoPanelVisible = visible;
    upsertConnection(entry);
  }

  /** Records the RDP touch-screen switch on the saved connection. */
  private persistRdpTouchMode(enabled: boolean): void {
    const entry = this.connectionEntry();
    if (entry === undefined || entry.rdpTouchMode === enabled) {
      return;
    }
    entry.rdpTouchMode = enabled;
    upsertConnection(entry);
  }

  /**
   * 触控屏 radial-menu action. Turning it off cancels every injected finger
   * (TouchCancel at its last remote point) and drops the held tap window, then
   * persists the switch; the next one-finger touch uses the mouse-style path.
   * Turning it on does not change the running gesture: fingers that are already
   * down stay local (they are added to the exclusion set) until they lift.
   */
  private toggleRdpTouchMode(): void {
    if (!this.rdpProtocol || this.sessionId.length === 0) {
      return;
    }
    const enabled = !this.rdpTouchMode;
    this.cancelPendingInjectDown('mode-toggle');
    if (!enabled) {
      this.releaseInjectedFingers();
    }
    this.touchLocalGestureIds.clear();
    this.rdpTouchMode = enabled;
    if (enabled && this.touchFingerIds.size > 0) {
      // A gesture that started in mouse mode must not be injected halfway: keep
      // its fingers local until they are all up (the set is pruned on Up).
      this.touchFingerIds.forEach((id: number): void => {
        this.touchLocalGestureIds.add(id);
      });
    }
    this.persistRdpTouchMode(enabled);
    this.showCursorNotice(enabled ? '触控屏模式：开' : '触控屏模式：关');
    hilog.info(DOMAIN, TAG, 'remote 触控屏模式=%{public}s session=%{public}s',
      enabled ? 'on' : 'off', this.sessionId);
  }

  /**
   * 本地光标 radial-menu action: client-side only. It decides whether the system
   * pointer is shown as the cursor; the host cursor is owned by the independent
   * 远端光标 switch. Only the 2in1 renders the entry, so the interlock below is
   * a 2in1 rule too (a touch form has no system pointer to keep).
   */
  private toggleSunshineLocalCursor(): void {
    if (!this.sunshineProtocol || this.sessionId.length === 0) {
      return;
    }
    // With the host cursor hidden the local pointer is the only one on screen,
    // so the last cursor cannot be switched off.
    if (this.pcUi && this.sunshineLocalCursor && this.remoteCursorHidden) {
      this.showCursorNotice('远端光标已关闭，本地光标必须保留');
      this.refreshCursorVisibility(true);
      return;
    }
    this.sunshineLocalCursor = !this.sunshineLocalCursor;
    this.persistSunshineCursorState(this.sunshineLocalCursor, this.remoteCursorHidden);
    this.refreshCursorVisibility(true);
  }

  /** Transient guard message; the radial menu closes on the same tap. */
  private showCursorNotice(message: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: message, duration: 2000 });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '光标提示失败：%{public}s', String(error));
    }
  }

  /**
   * 远端光标 radial-menu action: flips the HOST cursor. "On" shows the host cursor
   * (remoteCursorHidden=false), "off" hides it. The user's tap always sends the
   * chord (force=true) — a stale/inverted backend record must not swallow it —
   * and the status confirms the new state; the saved connection is written back
   * through the usual status sync. Hiding the host cursor first turns the local
   * cursor on when needed (see applySunshineHostCursorHidden).
   */
  private toggleSunshineRemoteCursor(): void {
    if (!this.sunshineProtocol || this.sessionId.length === 0) {
      return;
    }
    this.applySunshineHostCursorHidden(!this.remoteCursorHidden, true);
  }

  /**
   * 音频 radial-menu action: flips the host audio output. The host side owns the
   * state and remembers it per session (it survives reconnects), so the page
   * takes the new value from the status poll; the flip is also saved on the
   * connection for the next connection. A refused request leaves the switch
   * where it was and shows one notice. The menu stays open, like the other
   * sub-fan switches.
   */
  private toggleAudioMuted(): void {
    if (this.sessionId.length === 0 || !this.sessionHasAudio()) {
      return;
    }
    if (!setAudioMuted(this.sessionId, !this.audioMuted)) {
      this.showCursorNotice('音频开关设置失败');
      return;
    }
    this.audioMuted = !this.audioMuted;
    this.persistAudioMuted(this.audioMuted);
  }

  // -------------------------------------------------------------------------
  // 录屏 (session recording)
  // -------------------------------------------------------------------------

  /** Remote host audio is offered only for the protocols that carry audio. */
  private recordingRemoteAudioAvailable(): boolean {
    return recordingSourceAvailability(this.sessionProtocol()).remoteAudio;
  }

  /** 分轨录音 takes effect only when remote host audio and microphone are both selected. */
  private recordingStemsAvailable(): boolean {
    return recordingStemsAvailable(this.sessionProtocol(),
      this.recordingWantRemoteAudio, this.recordingWantMicrophone);
  }

  /** Drop 分轨录音 once either audio source is off (or otherwise unavailable). */
  private syncRecordingStemsAvailability(): void {
    if (!this.recordingStemsAvailable()) {
      this.recordingWantStems = false;
    }
  }

  /**
   * 录屏 radial-menu action: while recording it is 停止录制 (stop flow);
   * otherwise it opens the in-page 录制设置 panel with both switches off.
   */
  private handleRecordingMenuAction(): void {
    if (this.recordingActive) {
      this.closeBubbleMenu('action-record-stop');
      this.stopRecordingFlow();
      return;
    }
    this.closeBubbleMenu('action-record');
    if (this.recordingFinalizing || this.recordingSaving) {
      this.showCursorNotice('正在保存…');
      return;
    }
    if (this.sessionId.length === 0) {
      return;
    }
    this.recordingWantRemoteAudio = false;
    this.recordingWantMicrophone = false;
    this.recordingWantStems = false;
    this.recordingSetupVisible = true;
  }

  private closeRecordingSetup(): void {
    this.recordingSetupVisible = false;
  }

  private recordingTokenId(): number {
    try {
      const info = bundleManager.getBundleInfoForSelfSync(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
      return info.appInfo.accessTokenId;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '录屏获取自身 tokenId 失败：%{public}s', String(error));
      return -1;
    }
  }

  /**
   * checkAccessToken() first; when not granted, show the system permission
   * dialog through requestPermissionsFromUser(). authResults[0] === 0 means
   * granted. Any failure is treated as denied (the caller does not start).
   */
  private async ensureMicrophonePermission(): Promise<boolean> {
    try {
      const manager = abilityAccessCtrl.createAtManager();
      const tokenId = this.recordingTokenId();
      if (tokenId >= 0) {
        let status: abilityAccessCtrl.GrantStatus =
          abilityAccessCtrl.GrantStatus.PERMISSION_DENIED;
        status = await manager.checkAccessToken(tokenId, RECORDING_MICROPHONE_PERMISSION);
        if (status === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED) {
          return true;
        }
      }
      const context = this.getUIContext().getHostContext();
      if (context === undefined) {
        return false;
      }
      const permissionList: Array<Permissions> = [RECORDING_MICROPHONE_PERMISSION];
      const result: PermissionRequestResult =
        await manager.requestPermissionsFromUser(context, permissionList);
      const auth = result.authResults.length > 0 ? result.authResults[0] : -1;
      return auth === 0;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '录屏申请麦克风权限失败：%{public}s', String(error));
      return false;
    }
  }

  private parseRecordingReply(text: string): RecordingCommandReply | undefined {
    if (text.length === 0) {
      return undefined;
    }
    try {
      const parsed = JSON.parse(text) as RecordingCommandReply;
      if (typeof parsed.ok !== 'boolean') {
        return undefined;
      }
      return parsed;
    } catch (error) {
      return undefined;
    }
  }

  /**
   * 开始录制: clip the requested switches with the protocol/availability rules,
   * request the microphone permission when needed, create the sandbox path and
   * start the native recorder at the latest status's remote size.
   */
  private async startRecordingFromSetup(): Promise<void> {
    if (this.recordingStarting || this.recordingSaving || this.recordingFinalizing ||
        this.recordingActive || this.sessionId.length === 0 || this.disposed) {
      return;
    }
    this.recordingStarting = true;
    try {
      const wantMic = this.recordingWantMicrophone;
      let micGranted = false;
      if (wantMic) {
        micGranted = await this.ensureMicrophonePermission();
        if (this.disposed) {
          return;
        }
        if (!micGranted) {
          this.recordingWantMicrophone = false;
          this.showCursorNotice('需要麦克风权限');
          return;
        }
      }
      const sources = normalizeRecordingToggles(this.recordingWantRemoteAudio, wantMic,
        this.sessionProtocol(), micGranted);
      const context = this.getUIContext().getHostContext();
      if (context === undefined) {
        this.showCursorNotice('无法获取应用目录');
        return;
      }
      const dir = context.filesDir + '/recordings';
      try {
        fs.mkdirSync(dir);
      } catch (error) {
        // Already exists: mkdirSync throws when the directory is present.
      }
      const path = dir + '/' + recordingFileName(new Date());
      const latest = sessionStatus(this.sessionId);
      let width = this.remoteDesktopW;
      let height = this.remoteDesktopH;
      if (latest !== undefined) {
        if (typeof latest.width === 'number' && latest.width > 0) {
          width = latest.width;
        }
        if (typeof latest.height === 'number' && latest.height > 0) {
          height = latest.height;
        }
      }
      const echoCancel = sources.microphone
        ? recordingEchoCancelMode(this.deviceType) : 0;
      const stems = this.recordingWantStems && this.recordingStemsAvailable();
      const reply = startRecording(this.sessionId, path, width, height,
        sources.remoteAudio, sources.microphone, echoCancel,
        stems);
      const parsed = this.parseRecordingReply(reply);
      if (parsed === undefined || parsed.ok !== true) {
        const message = parsed !== undefined && typeof parsed.error === 'string' &&
          parsed.error.length > 0 ? parsed.error : '开始录制失败';
        this.showCursorNotice(message);
        return;
      }
      this.recordingActive = true;
      this.recordingElapsedMs = 0;
      this.recordingFinalizing = false;
      this.recordingSaving = false;
      this.recordingStopRequested = false;
      this.recordingPath = path;
      this.recordingNativeState = '';
      this.recordingLastSavedPath = '';
      this.recordingSetupVisible = false;
      this.closeBubbleMenu('recording-started');
    } finally {
      this.recordingStarting = false;
    }
  }

  /**
   * 停止录制: ask the native side to finalize. On acceptance the indicator
   * switches to 「正在保存…」 and the poll drives saved / error handling.
   */
  private stopRecordingFlow(): void {
    if (this.sessionId.length === 0 || !this.recordingActive) {
      return;
    }
    const reply = stopRecording(this.sessionId);
    const parsed = this.parseRecordingReply(reply);
    if (parsed === undefined || parsed.ok !== true) {
      const message = parsed !== undefined && typeof parsed.error === 'string' &&
        parsed.error.length > 0 ? parsed.error : '停止录制失败';
      this.showCursorNotice(message);
      return;
    }
    this.recordingActive = false;
    this.recordingStopRequested = true;
    this.recordingFinalizing = true;
    this.recordingSetupVisible = false;
    this.closeBubbleMenu('recording-stop');
  }

  /**
   * status.recording from each poll: mirror recording/elapsed into the UI,
   * keep 「正在保存…」 through finalizing, hand saved to the album flow and
   * report error once. A stale "recording" poll after our stop is ignored.
   */
  private applyRecordingStatus(recording: RecordingStatusInfo | undefined): void {
    if (recording === undefined) {
      return;
    }
    const state = typeof recording.state === 'string' ? recording.state : '';
    if (state.length === 0) {
      return;
    }
    const previous = this.recordingNativeState;
    this.recordingNativeState = state;
    const statusPath = typeof recording.path === 'string' && recording.path.length > 0 ?
      recording.path : this.recordingPath;
    if (state === 'recording') {
      if (this.recordingStopRequested) {
        return;
      }
      this.recordingActive = true;
      this.recordingFinalizing = false;
      this.recordingSaving = false;
      if (statusPath.length > 0) {
        this.recordingPath = statusPath;
      }
      const elapsed = typeof recording.elapsedMs === 'number' && recording.elapsedMs >= 0 ?
        recording.elapsedMs : 0;
      if (elapsed !== this.recordingElapsedMs) {
        this.recordingElapsedMs = elapsed;
      }
      return;
    }
    if (state === 'finalizing') {
      this.recordingActive = false;
      this.recordingFinalizing = true;
      if (statusPath.length > 0) {
        this.recordingPath = statusPath;
      }
      return;
    }
    if (state === 'saved') {
      this.recordingActive = false;
      if (statusPath.length > 0) {
        this.recordingPath = statusPath;
      }
      if (statusPath.length > 0 && !this.recordingSaving &&
          statusPath !== this.recordingLastSavedPath) {
        this.recordingLastSavedPath = statusPath;
        this.recordingStopRequested = false;
        this.recordingFinalizing = true;
        this.saveRecordingToAlbum(statusPath).catch((error: Error): void => {
          hilog.warn(DOMAIN, TAG, '录屏保存流程异常：%{public}s', String(error));
        });
      }
      return;
    }
    if (state === 'error') {
      if (previous !== 'error') {
        const message = typeof recording.error === 'string' && recording.error.length > 0 ?
          recording.error : '录屏失败';
        this.showCursorNotice(message);
      }
      this.clearRecordingState();
      return;
    }
    if (state === 'idle') {
      if (this.recordingActive || this.recordingFinalizing || this.recordingSaving ||
          this.recordingStopRequested) {
        this.clearRecordingState();
      }
    }
  }

  private clearRecordingState(): void {
    this.recordingActive = false;
    this.recordingElapsedMs = 0;
    this.recordingFinalizing = false;
    this.recordingSaving = false;
    this.recordingSetupVisible = false;
    this.recordingStopRequested = false;
    this.recordingPath = '';
  }

  private deleteRecordingFile(path: string): void {
    if (path.length === 0) {
      return;
    }
    try {
      if (fs.accessSync(path)) {
        fs.unlinkSync(path);
      }
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '删除录屏临时文件失败：%{public}s', String(error));
    }
  }

  /**
   * 保存到相册 (async, re-entry guarded by recordingSaving): ask the system
   * dialog for a destination URI with showAssetsCreationDialog(), copy the
   * sandbox MP4 into that URI, then delete the sandbox file. Empty result or an
   * exception (user cancel / dialog failure) deletes the temp file and shows
   * 「已取消保存」; success shows 「已保存到相册」.
   */
  private async saveRecordingToAlbum(path: string): Promise<void> {
    if (this.recordingSaving) {
      return;
    }
    this.recordingSaving = true;
    this.recordingFinalizing = true;
    try {
      if (this.disposed) {
        return;
      }
      const context = this.getUIContext().getHostContext();
      if (context === undefined) {
        throw new Error('无法获取应用上下文');
      }
      const fileName = path.substring(path.lastIndexOf('/') + 1);
      const dot = fileName.lastIndexOf('.');
      const title = dot > 0 ? fileName.substring(0, dot) : fileName;
      const extension = dot >= 0 && dot + 1 < fileName.length ?
        fileName.substring(dot + 1) : 'mp4';
      const srcUri = fileUri.getUriFromPath(path);
      const helper = photoAccessHelper.getPhotoAccessHelper(context);
      const configs: Array<photoAccessHelper.PhotoCreationConfig> = [{
        title: title,
        fileNameExtension: extension,
        photoType: photoAccessHelper.PhotoType.VIDEO
      }];
      const destUris = await helper.showAssetsCreationDialog([srcUri], configs);
      if (destUris.length === 0 || destUris[0].length === 0) {
        this.deleteRecordingFile(path);
        this.showCursorNotice('已取消保存');
        return;
      }
      const destUri = destUris[0];
      const srcFile = fs.openSync(path, fs.OpenMode.READ_ONLY);
      try {
        const dstFile = fs.openSync(destUri, fs.OpenMode.READ_WRITE);
        try {
          fs.copyFileSync(srcFile.fd, dstFile.fd);
        } finally {
          fs.closeSync(dstFile);
        }
      } finally {
        fs.closeSync(srcFile);
      }
      this.deleteRecordingFile(path);
      this.showCursorNotice('已保存到相册');
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '录屏保存到相册失败：%{public}s', String(error));
      this.showCursorNotice('保存失败，录像文件已保留在应用内');
    } finally {
      this.clearRecordingState();
    }
  }

  /** (Re)starts the debounce; only a real area size change calls this. */
  private scheduleResizeFollow(delayMs: number = FOLLOW_SETTLE_MS): void {
    if (!this.followRemoteSize || this.disposed || this.resizeDisabled) {
      return;
    }
    if (this.sunshineProtocol) {
      // Sunshine must never use the VNC/RDP target rules; its own debounce and
      // mode table take over.
      this.scheduleSunshineResizeFollow();
      return;
    }
    if (this.resizeFollowTimer >= 0) {
      clearTimeout(this.resizeFollowTimer);
    }
    this.resizeFollowTimer = setTimeout((): void => {
      this.resizeFollowTimer = -1;
      this.maybeRequestRemoteSize();
    }, delayMs);
  }

  private maybeRequestRemoteSize(): void {
    if (!this.followRemoteSize || this.disposed || this.resizeDisabled) {
      return;
    }
    // Read the peer count NOW: the first-frame request of this window and the
    // second window's registration can be almost simultaneous, so the listener
    // may not have run since that second session appeared. The count seen at
    // request time decides; a request already sent is never recalled.
    this.syncResizePeerState(false);
    if (this.resizePeerPaused) {
      return;
    }
    if (!this.canvasShown || this.lastState !== SESSION_STATE_CONNECTED) {
      return;
    }
    const target = this.resizeTarget();
    if (target.length !== 2) {
      return;
    }
    const targetW = target[0];
    const targetH = target[1];
    // Remember the newest target even while a request is in flight; the
    // settle path may re-evaluate it once.
    this.resizeWantedW = targetW;
    this.resizeWantedH = targetH;
    if (this.resizePending) {
      return;
    }
    if (this.resizeFailedTargets.has(Remote.resizeTargetKey(targetW, targetH))) {
      // This exact size already timed out / was refused on this connection. It
      // is not retried (only a DIFFERENT window size may try again); the entry
      // is dropped by a reconnect.
      return;
    }
    if (this.remoteDesktopW <= 0 || this.remoteDesktopH <= 0) {
      hilog.info(DOMAIN, TAG, 'remote resize 尚无远端宽高，跳过本次请求 session=%{public}s',
        this.sessionId);
      return;
    }
    if (Math.abs(targetW - this.remoteDesktopW) <= FOLLOW_TOLERANCE_PX &&
        Math.abs(targetH - this.remoteDesktopH) <= FOLLOW_TOLERANCE_PX) {
      return;
    }
    if (targetW === this.resizeRequestedW && targetH === this.resizeRequestedH) {
      // Same target already sent once: never repeat it for an approximate
      // server answer. Only a genuinely new target may send again.
      return;
    }
    this.requestRemoteSize(targetW, targetH);
  }

  /**
   * The ONE place this page asks the backend for a new desktop size (both the
   * Sunshine mode follow and the VNC/RDP follow go through it). During the
   * post-resume grace period nothing is sent, because the stream already runs
   * and the window may still be settling; the caller re-evaluates afterwards.
   */
  private sendResizeRequest(targetW: number, targetH: number): 'sent' | 'refused' | 'grace' {
    const leftMs = this.sunshineSkipGraceUntil - Date.now();
    if (leftMs > 0) {
      hilog.debug(DOMAIN, TAG,
        'sunshine resize skipped (grace %{public}d ms left) session=%{public}s target=%{public}dx%{public}d',
        leftMs, this.sessionId, targetW, targetH);
      return 'grace';
    }
    return requestDesktopSize(this.sessionId, targetW, targetH) ? 'sent' : 'refused';
  }

  /** Starts the no-resize grace period after a resume / connect transition. */
  private armSunshineResizeGrace(): void {
    this.sunshineSkipGraceUntil = Date.now() + SUNSHINE_SKIP_GRACE_MS;
    hilog.debug(DOMAIN, TAG, 'sunshine resize grace armed (%{public}d ms) session=%{public}s',
      SUNSHINE_SKIP_GRACE_MS, this.sessionId);
  }

  private requestRemoteSize(targetW: number, targetH: number): void {
    const beforeW = this.remoteDesktopW;
    const beforeH = this.remoteDesktopH;
    // Picture area in physical px; prevArea is the area of the previous
    // request, so a rotation reads directly as prevArea -> area on one line.
    const areaW = this.resizeAreaW;
    const areaH = this.resizeAreaH;
    const prevAreaW = this.resizeLastAreaW;
    const prevAreaH = this.resizeLastAreaH;
    const outcome = this.sendResizeRequest(targetW, targetH);
    if (outcome === 'grace') {
      // Held back by the post-resume grace period: nothing is in flight.
      return;
    }
    const accepted = outcome === 'sent';
    this.resizeRequestedW = targetW;
    this.resizeRequestedH = targetH;
    this.resizeLastAreaW = areaW;
    this.resizeLastAreaH = areaH;
    if (!accepted) {
      hilog.warn(DOMAIN, TAG,
        'remote resize 请求未被受理 session=%{public}s form=%{public}s area=%{public}dx%{public}d' +
        ' prevArea=%{public}dx%{public}d target=%{public}dx%{public}d remote=%{public}dx%{public}d',
        this.sessionId, this.resizeForm, areaW, areaH, prevAreaW, prevAreaH,
        targetW, targetH, beforeW, beforeH);
      this.noteResizeFailure(targetW, targetH, 'requestDesktopSize returned false');
      return;
    }
    this.resizePending = true;
    this.resizePendingSinceMs = Date.now();
    this.resizeBaselineW = beforeW;
    this.resizeBaselineH = beforeH;
    hilog.info(DOMAIN, TAG,
      'remote resize request session=%{public}s form=%{public}s area=%{public}dx%{public}d' +
      ' prevArea=%{public}dx%{public}d target=%{public}dx%{public}d remoteBefore=%{public}dx%{public}d',
      this.sessionId, this.resizeForm, areaW, areaH, prevAreaW, prevAreaH,
      targetW, targetH, beforeW, beforeH);
    if (this.resizeTimeoutTimer >= 0) {
      clearTimeout(this.resizeTimeoutTimer);
    }
    this.resizeTimeoutTimer = setTimeout((): void => {
      this.resizeTimeoutTimer = -1;
      if (!this.resizePending) {
        return;
      }
      // Final look at the status right at the deadline: the poll runs every
      // 250 ms and a change landing just before the deadline must not be misread
      // as "no response".
      const latest = sessionStatus(this.sessionId);
      if (latest !== undefined && latest.width > 0 && latest.height > 0 &&
          (latest.width !== this.resizeBaselineW || latest.height !== this.resizeBaselineH)) {
        this.remoteDesktopW = latest.width;
        this.remoteDesktopH = latest.height;
        this.settleResize(true, 'remote-size-changed-at-timeout');
        return;
      }
      hilog.warn(DOMAIN, TAG,
        'remote resize 无响应 session=%{public}s target=%{public}dx%{public}d waited=%{public}dms',
        this.sessionId, targetW, targetH, Date.now() - this.resizePendingSinceMs);
      this.settleResize(false, 'no-size-change-within-timeout');
    }, FOLLOW_TIMEOUT_MS);
  }

  /** Called from the status poll: a remote size change settles the request. */
  private settleResize(success: boolean, reason: string): void {
    if (!this.resizePending) {
      return;
    }
    this.resizePending = false;
    if (this.resizeTimeoutTimer >= 0) {
      clearTimeout(this.resizeTimeoutTimer);
      this.resizeTimeoutTimer = -1;
    }
    const afterW = this.remoteDesktopW;
    const afterH = this.remoteDesktopH;
    if (!success) {
      hilog.warn(DOMAIN, TAG,
        'remote resize settle session=%{public}s target=%{public}dx%{public}d before=%{public}dx%{public}d' +
        ' after=%{public}dx%{public}d verdict=failed reason=%{public}s',
        this.sessionId, this.resizeRequestedW, this.resizeRequestedH,
        this.resizeBaselineW, this.resizeBaselineH, afterW, afterH, reason);
      // Keep following: this counts ONE failed target. The whole generation only
      // stops after RESIZE_MAX_FAILED_TARGETS distinct failures; the failed
      // target itself is now in resizeRequested* and is never retried.
      this.noteResizeFailure(this.resizeRequestedW, this.resizeRequestedH, reason);
    } else {
      hilog.info(DOMAIN, TAG,
        'remote resize settled session=%{public}s target=%{public}dx%{public}d before=%{public}dx%{public}d' +
        ' after=%{public}dx%{public}d verdict=size-changed',
        this.sessionId, this.resizeRequestedW, this.resizeRequestedH,
        this.resizeBaselineW, this.resizeBaselineH, afterW, afterH);
    }
    // The window may have moved on while the request was in flight. Re-check
    // the latest target once; the same-target guard still applies, so on a
    // failure only a genuinely different size may send again.
    if (!this.resizeDisabled &&
        (this.resizeWantedW !== this.resizeRequestedW ||
         this.resizeWantedH !== this.resizeRequestedH)) {
      this.scheduleResizeFollow(200);
    }
  }

  /**
   * Stops automatic requests for this window and records why. The reason decides
   * the lifetime: a server rejection (RESIZE_DISABLE_REASON_REJECTED) is a
   * capability verdict and is permanent, while the counted timeout / refused
   * submit failures only cover the connection that produced them and are cleared
   * when the session reconnects (resetResizeFollowForReconnect).
   */
  private disableResizeFollow(reason: string): void {
    if (this.resizeDisabled) {
      return;
    }
    this.resizeDisabled = true;
    this.resizeDisabledReason = reason;
    this.resizePending = false;
    if (this.resizeFollowTimer >= 0) {
      clearTimeout(this.resizeFollowTimer);
      this.resizeFollowTimer = -1;
    }
    if (this.resizeTimeoutTimer >= 0) {
      clearTimeout(this.resizeTimeoutTimer);
      this.resizeTimeoutTimer = -1;
    }
    hilog.warn(DOMAIN, TAG,
      'remote resize follow disabled session=%{public}s target=%{public}dx%{public}d remote=%{public}dx%{public}d reason=%{public}s lifetime=%{public}s',
      this.sessionId, this.resizeRequestedW, this.resizeRequestedH,
      this.remoteDesktopW, this.remoteDesktopH, reason,
      reason === RESIZE_DISABLE_REASON_REJECTED ? 'permanent' : 'generation');
  }

  /**
   * One request timed out or was refused: count it per TARGET and keep following
   * for now. The failed target is remembered (resizeFailedTargets) and never
   * retried, but dragging the window to another size tries a fresh one; only
   * RESIZE_MAX_FAILED_TARGETS distinct failures stop the follow for this
   * connection generation. That keeps a one-off slow server from freezing the
   * window until the next reconnect (p3: a single 5 s timeout did exactly that
   * under the old rule).
   */
  private noteResizeFailure(targetW: number, targetH: number, reason: string): void {
    this.resizeFailedTargets.add(Remote.resizeTargetKey(targetW, targetH));
    const failures = this.resizeFailedTargets.size;
    hilog.warn(DOMAIN, TAG,
      'remote resize attempt failed target=%{public}dx%{public}d reason=%{public}s failures=%{public}d/%{public}d session=%{public}s',
      targetW, targetH, reason, failures, RESIZE_MAX_FAILED_TARGETS, this.sessionId);
    if (failures >= RESIZE_MAX_FAILED_TARGETS) {
      this.disableResizeFollow(reason);
    }
  }

  /**
   * A reconnect (generation bump) is a NEW remote desktop behind the same
   * window. Forget what was requested for the old one: "a target is sent at most
   * once" exists to stop pixel-chasing against an approximate server answer, not
   * to hide the size the new connection came back with (an RDP reconnect can
   * return to 1920x1200 after the old session asked for 1620x1024; keeping the
   * old record then leaves the picture letterboxed until the window changes
   * again). A request still in flight belonged to the dead connection and can
   * never settle here — waiting for it would end in the timeout and disable the
   * follow for the generation that is already gone. The multi-session pause is
   * window state, not connection state, and stays exactly as it is.
   */
  private resetResizeFollowForReconnect(generation: number): void {
    if (!this.followRemoteSize) {
      return;
    }
    // A server rejection is a capability verdict: keep it. A timeout / refused
    // submit only described the connection that just died (a slow apply can take
    // 5 s), and a generation-scoped disable is lifted here together with its
    // failure count: the new connection starts with a clean slate and may ask
    // once per window size again.
    if (this.resizeDisabled && this.resizeDisabledReason !== RESIZE_DISABLE_REASON_REJECTED) {
      hilog.info(DOMAIN, TAG,
        'remote resize follow re-enabled for reconnect session=%{public}s reason=%{public}s',
        this.sessionId, this.resizeDisabledReason);
      this.resizeDisabled = false;
      this.resizeDisabledReason = '';
    }
    this.resizeFailedTargets.clear();
    this.resizePending = false;
    if (this.resizeTimeoutTimer >= 0) {
      clearTimeout(this.resizeTimeoutTimer);
      this.resizeTimeoutTimer = -1;
    }
    this.resizeRequestedW = 0;
    this.resizeRequestedH = 0;
    this.resizeBaselineW = 0;
    this.resizeBaselineH = 0;
    this.resizeWantedW = 0;
    this.resizeWantedH = 0;
    // Arm one re-evaluation for the new generation (fires on its first
    // presented frame, both render paths).
    this.resizeResyncFrameBase = this.renderFrames;
    hilog.info(DOMAIN, TAG,
      'remote resize follow reset for reconnect session=%{public}s generation=%{public}d',
      this.sessionId, generation);
  }

  // -------------------------------------------------------------------------
  // Two or more windows on the same VNC endpoint.
  //
  // A VNC desktop has exactly ONE size. RFB has no multi-client arbitration:
  // the last accepted request wins and the server broadcasts that size to every
  // client. So when two windows of the same server are open, each window
  // requesting its own size just overwrites the other's. The client-side rule
  // (the same one AnyDesk / TeamViewer / noVNC follow): while two or more live
  // sessions share the endpoint, NONE of them requests a size and every window
  // scales the picture it gets; when the count drops back to one, the remaining
  // window follows again. RDP is untouched: its sessions count 0 here (a second
  // RDP session for one account is already forbidden by the connection list).
  // -------------------------------------------------------------------------

  private startSessionsListener(): void {
    if (this.sessionsChangedCallback !== undefined) {
      return;
    }
    const callback: SessionsChangeListener = (): void => {
      this.onSessionsChanged();
    };
    addSessionsListener(callback);
    this.sessionsChangedCallback = callback;
  }

  private stopSessionsListener(): void {
    const callback = this.sessionsChangedCallback;
    this.sessionsChangedCallback = undefined;
    if (callback !== undefined) {
      removeSessionsListener(callback);
    }
  }

  /** Registry changed; only the count of sessions sharing the endpoint matters. */
  private onSessionsChanged(): void {
    this.syncResizePeerState(true);
  }

  /**
   * Re-reads how many live sessions share this session's VNC desktop and logs
   * each pause / resume crossing once (never per registry change). A resume
   * evaluates this window at once, because it may have been resized while the
   * follow was paused. `followOnResume` is false when the caller is already the
   * evaluation that may request right now (maybeRequestRemoteSize).
   */
  private syncResizePeerState(followOnResume: boolean): void {
    if (!this.followRemoteSize || this.disposed || this.sessionId.length === 0) {
      return;
    }
    const count = vncEndpointSessionCount(this.sessionId);
    const paused = count >= 2;
    if (paused === this.resizePeerPaused) {
      return;
    }
    this.resizePeerPaused = paused;
    if (paused) {
      // A request already on its way is not recalled (RFB cannot take one
      // back); only new requests are suppressed from here on.
      hilog.info(DOMAIN, TAG,
        'remote resize follow paused reason=multi-session count=%{public}d session=%{public}s',
        count, this.sessionId);
      return;
    }
    // Only "back to exactly one live session" is the resume the rule describes.
    // 0 means the endpoint can no longer be confirmed (this session was removed
    // / failed, or its owner entry is gone): clear the flag silently, and do not
    // evaluate — a session that is going away must not slip one last request in
    // through the poll lag. A later real resize still follows normally.
    if (count !== 1) {
      return;
    }
    hilog.info(DOMAIN, TAG,
      'remote resize follow resumed count=%{public}d session=%{public}s',
      count, this.sessionId);
    if (followOnResume) {
      // 0 ms: evaluate the current picture area now instead of waiting out the
      // drag debounce. resizeDisabled still wins, so a window that had already
      // stopped following stays stopped.
      this.scheduleResizeFollow(0);
    }
  }

  // -------------------------------------------------------------------------
  // Native GL presenter lifecycle (USE_GL_RENDER). The XComponent's surface
  // events drive attach/detach; the page only adds the session binding and
  // parks the render thread while its window is hidden.
  // -------------------------------------------------------------------------

  private attachRendererSurface(surfaceId: string): void {
    if (!USE_GL_RENDER || this.disposed || surfaceId.length === 0) {
      return;
    }
    // The inner Stack (and with it the XComponent) only mounts once the
    // session is resolved, so sessionId is set by the time this runs.
    if (this.sessionId.length === 0) {
      return;
    }
    if (this.glAttachedSurfaceId === surfaceId) {
      return;
    }
    this.glLastSurfaceId = surfaceId;
    const previous = this.glAttachedSurfaceId;
    this.glAttachedSurfaceId = surfaceId;
    // A surface created while the window is hidden starts parked, so the
    // renderer never presents into an invisible surface.
    const result = attachRenderSurface(this.sessionId, surfaceId, !this.pageVisible);
    hilog.info(DOMAIN, TAG, 'attachRenderSurface session=%{public}s surface=%{public}s' +
      ' (was %{public}s) result=%{public}s', this.sessionId, surfaceId, previous, result);
    if (result !== 'OK:ATTACHED') {
      // Keep the id only when the native side accepted it, so a later surface
      // event can retry.
      this.glAttachedSurfaceId = previous;
      return;
    }
    // A newly attached renderer starts at the contain fit (zoom 1, pan 0):
    // drop whatever transform the previous surface had, so the page and the
    // renderer agree from the first frame on.
    this.resetViewTransform('surface-attached');
    // If a paused session's status poll ran before this surface existed, its
    // resume may have been issued while the renderer was still unattached. The
    // native video setup waits for the source, but retrying here (default
    // windowVisible=true) makes the "打开" path deterministic and keeps the
    // zero-copy surface path instead of a Buffer fallback.
    this.resumePausedStreamAfterShow();
  }

  /**
   * Unbinds the renderer surface. surfaceId is the XComponent surface of the
   * window this call is about (the one saved from its surface events): native
   * only honours the detach when it matches the renderer's current binding, so a
   * late callback from an old window cannot mark the newly attached window as
   * lost. An empty id means none is known here; pass 0 so native skips the
   * identity check and behaves as before.
   */
  private detachRendererSurface(reason: string, surfaceId: string): void {
    if (!USE_GL_RENDER || this.sessionId.length === 0) {
      return;
    }
    if (this.glAttachedSurfaceId.length === 0) {
      return;
    }
    this.glAttachedSurfaceId = '';
    // 原样传 attach 用过的十进制字符串：surface id 是 uint64，Number() 在 > 2^53 时
    // 会把相邻 id 取成同一个值，身份核对会认错窗口。空串被 native 当作 0：不核对，
    // 按旧行为处理。
    const result = detachRenderSurface(this.sessionId, surfaceId, reason);
    hilog.info(DOMAIN, TAG, 'detachRenderSurface reason=%{public}s session=%{public}s' +
      ' surface=%{public}s result=%{public}s', reason, this.sessionId, surfaceId, result);
  }

  /** Reads the native renderer's snapshot; also gates the first-frame UI. */
  private pollRenderStats(): void {
    if (!USE_GL_RENDER || this.sessionId.length === 0) {
      return;
    }
    const stats = renderStats(this.sessionId);
    if (stats === undefined) {
      return;
    }
    this.renderState = stats.state;
    this.renderFps = stats.fps;
    this.infoPanelFps = stats.fps;
    this.renderFrames = stats.frames;
    this.renderUploads = stats.uploads;
    this.renderSkips = stats.skips;
    this.renderSwapFailures = stats.swapFailures;
    this.renderTexW = stats.texWidth;
    this.renderTexH = stats.texHeight;
    // Presented geometry: the native renderer reports the rectangle AND the
    // surface size it drew on, both in surface physical pixels. These values
    // are the truth for input mapping and for vp->pixel conversion; nothing
    // here recomputes a contain layout.
    if (stats.width > 0 && stats.height > 0) {
      this.statsSurfaceW = stats.width;
      this.statsSurfaceH = stats.height;
    }
    if (stats.maxZoom > 1) {
      this.viewMaxZoom = stats.maxZoom;
    }
    const geometryValid = stats.contentW > 0 && stats.contentH > 0 &&
      stats.contentScale > 0 && stats.contentScaleY > 0 &&
      stats.width > 0 && stats.height > 0;
    if (geometryValid) {
      this.statsContentLeft = stats.contentLeft;
      this.statsContentTop = stats.contentTop;
      this.statsContentScale = stats.contentScale;
      this.statsContentScaleY = stats.contentScaleY;
      this.statsContentW = stats.contentW;
      this.statsContentH = stats.contentH;
      this.statsGeometryValid = true;
      // Adopt the renderer's clamped zoom/pan (e.g. after a rotation re-clamped
      // the pan) — unless a gesture is driving them, or the snapshot may still
      // belong to a transform this page has already replaced.
      if (!this.gestureActive && Date.now() >= this.viewSyncGuardUntil &&
          Date.now() - this.viewSendAt > 120 && stats.zoom >= 1) {
        this.viewZoom = stats.zoom;
        this.viewPanX = stats.panX;
        this.viewPanY = stats.panY;
      }
    } else {
      this.statsGeometryValid = false;
    }
    if (stats.frames > 0 && !this.canvasShown) {
      this.canvasShown = true;
      // First frame on the GL path: give the status one poll to report the
      // remote size, then issue the resolution-follow request once.
      this.scheduleResizeFollow();
    }
    // Same one-shot, but for a reconnected desktop: the hook above only fires
    // once per page, so a generation bump arms its own. Any change of the
    // presented-frame count means a swap happened; "differs from" rather than
    // "greater than" also covers a render thread that restarted and reset its
    // counter to 0.
    if (this.resizeResyncFrameBase >= 0 && stats.frames > 0 &&
        stats.frames !== this.resizeResyncFrameBase) {
      this.resizeResyncFrameBase = -1;
      this.scheduleResizeFollow();
    }
    // Input mapping and cursor placement must follow the PRESENTED geometry
    // (the texture), not the lagging status poll: on a remote resolution
    // change this keeps clicks and the cursor correct immediately.
    if (stats.texWidth > 0 && stats.texHeight > 0 &&
        (stats.texWidth !== this.frameWidth || stats.texHeight !== this.frameHeight)) {
      this.frameWidth = stats.texWidth;
      this.frameHeight = stats.texHeight;
    }
    // The presented rectangle (size, zoom, pan) may have changed: hide the
    // system pointer only over the picture, so the black bars keep it.
    this.refreshCursorVisibility();
    if (stats.state === 'running' && stats.frames > 0) {
      this.glReattachCount = 0;
    }
    if (stats.state === 'failed' && stats.error.length > 0 &&
        stats.error !== this.lastRenderError) {
      this.lastRenderError = stats.error;
      hilog.warn(DOMAIN, TAG, '原生渲染线程失败 session=%{public}s error=%{public}s',
        this.sessionId, stats.error);
    }
    // A failed renderer must not leave a permanent black screen: the surface
    // usually still exists, so retry the attach with the last known id (a
    // bounded number of times — a genuinely dead surface reports
    // ALREADY/INVALID and stops here). "session closed" is final; the
    // window/session is going away.
    if (stats.state === 'failed' && stats.error !== 'session closed' &&
        this.glLastSurfaceId.length > 0 && this.glAttachedSurfaceId.length > 0 &&
        this.glReattachCount < 5) {
      this.glReattachCount += 1;
      hilog.warn(DOMAIN, TAG, '渲染失败后重连 attempt=%{public}d/%{public}d session=%{public}s',
        this.glReattachCount, 5, this.sessionId);
      this.glAttachedSurfaceId = '';
      this.attachRendererSurface(this.glLastSurfaceId);
    }
  }

  private setPageVisible(visible: boolean): void {
    this.pageVisible = visible;
    if (!visible) {
      // The lock state may have changed while the page was hidden: initialise
      // the mirrors again from the next key event.
      this.lockStateNeedsSync = true;
    }
    if (this.disposed || this.sessionId.length === 0) {
      return;
    }
    // The pasteboard read permission only exists for a visible window, so the
    // clipboard 'update' listener follows this page's visibility.
    clipboardSetSessionVisible(this.sessionId, visible);
    if (visible) {
      // A hidden window may have had its surface destroyed; onSurfaceCreated
      // re-attaches in that case. Parked renderers resume here.
      if (USE_GL_RENDER) {
        suspendRenderSurface(this.sessionId, false);
      }
      this.startFrameTimer();
      // Content that changed while hidden was never fetched: repaint from a
      // complete frame right away instead of waiting for a diff.
      this.requestFull();
      if (!USE_GL_RENDER) {
        this.applyPending();
      }
    } else {
      // Nobody can see the frames, so stop fetching them; the 1 s status poll
      // keeps reconnects/trust prompts advancing.
      this.releaseAllInputs('page-hidden');
      // A hidden window cannot own the input method client: detach it so the
      // keyboard cannot stay attached to an invisible page (idempotent).
      this.closeSoftKeyboard();
      // A gesture in flight must not survive the window going away.
      this.endGesture();
      if (USE_GL_RENDER) {
        suspendRenderSurface(this.sessionId, true);
      }
      this.stopFrameTimer();
      this.startIdleTimer();
    }
  }

  private startPolling(): void {
    if (this.pageVisible) {
      this.startFrameTimer();
    } else {
      this.startIdleTimer();
    }
  }

  private startFrameTimer(): void {
    // Exactly one poll runs at a time: fast (frames) or slow (status only).
    this.stopIdleTimer();
    if (this.timer >= 0) {
      return;
    }
    if (this.disposed || this.sessionId.length === 0) {
      return;
    }
    this.timer = setInterval((): void => { this.poll(); }, POLL_INTERVAL_MS);
  }

  private stopFrameTimer(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  private startIdleTimer(): void {
    this.stopFrameTimer();
    if (this.idleTimer >= 0) {
      return;
    }
    if (this.disposed || this.sessionId.length === 0) {
      return;
    }
    this.idleTimer = setInterval((): void => { this.poll(); }, 1000);
  }

  private stopIdleTimer(): void {
    if (this.idleTimer >= 0) {
      clearInterval(this.idleTimer);
      this.idleTimer = -1;
    }
  }

  // -------------------------------------------------------------------------
  // Input release: one entry point for focus loss, hide, teardown, reconnect
  // and leaving the connected state.
  // -------------------------------------------------------------------------

  private releaseAllInputs(reason: string): void {
    // The controller is part of "all inputs": stop its ticker and clear the
    // local state. While the stream keeps running (focus loss / page hide / key
    // cancel) only a neutral state is sent and the virtual pad is kept — a
    // re-announced arrival would make Sunshine 2026.914 block all input for
    // about 5 s in its permission query on every arrival (Sunshine#5759).
    // Teardown / disconnect / leaving the connected state still declares the
    // pad removed.
    this.releaseGamepadInputs(reason);
    // A touch that has not pressed yet must not press after the release.
    this.cancelLongPress('release-inputs');
    // A menu-dismiss press owns no remote event; drop its swallow state with
    // the rest of the input state (covers window inactive / page hidden, where
    // the matching release may never arrive).
    this.clearBubbleMenuDismissSwallow('release-inputs');
    // A swallowed paste-shortcut V must not outlive focus loss / hide: its
    // matching release may never arrive.
    this.pasteShortcutVPending = false;
    this.pasteReleasedKeyCodes.clear();
    this.resetTouchPressState();
    this.touchFingerIds.clear();
    this.multiTouchBlocked = false;
    this.multiTouchActive = false;
    const hadLocalState = this.pressedMask !== 0 || this.shiftDown ||
      this.pressedKeysym.size > 0;
    this.pressedMask = 0;
    this.shiftDown = false;
    // The physical lock keys are no longer held, but the lock state itself
    // persists; only the "already down" edges are reset.
    this.capsLockDown = false;
    this.numLockDown = false;
    this.pressedKeysym.clear();
    if (this.sessionId.length === 0) {
      return;
    }
    // The native session releases exactly the keys/buttons it recorded, so the
    // server never keeps a key down just because local bookkeeping was lost.
    if (hadLocalState) {
      hilog.info(DOMAIN, TAG, '释放输入 reason=%{public}s session=%{public}s',
        reason, this.sessionId);
    }
    releaseSessionInput(this.sessionId);
  }

  // -------------------------------------------------------------------------
  // Frame buffer lifetime.
  // -------------------------------------------------------------------------

  /** Invalidates the local mirror and any render that is currently in flight. */
  private invalidateRender(): void {
    this.renderEpoch += 1;
    this.dropFramePixels();
    this.lastVersion = -1;
    this.forceFull = true;
  }

  /** Asks the server for a non-incremental frame when one can be used now. */
  private requestFull(): void {
    this.forceFull = true;
    if (this.sessionId.length > 0 && this.pageVisible && !this.disposed) {
      requestFullFrame(this.sessionId);
    }
  }

  private dropFramePixels(): void {
    const old = this.framePixels;
    this.framePixels = undefined;
    this.frameReady = false;
    if (old === undefined) {
      return;
    }
    if (this.applying) {
      // A render is inside writePixels() on this PixelMap right now; releasing
      // it here would race the write. The render's finally block releases it.
      this.staleFramePixels.push(old);
      return;
    }
    this.releasePixelMap(old);
  }

  private releaseStalePixelMaps(): void {
    if (this.staleFramePixels.length === 0) {
      return;
    }
    const stale = this.staleFramePixels;
    this.staleFramePixels = [];
    for (let i = 0; i < stale.length; i++) {
      this.releasePixelMap(stale[i]);
    }
  }

  private releasePixelMap(pixelMap: image.PixelMap): void {
    try {
      pixelMap.release().catch((error: Error): void => {
        hilog.warn(DOMAIN, TAG, '释放 PixelMap 失败：%{public}s', String(error));
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '释放 PixelMap 异常：%{public}s', String(error));
    }
  }

  private releaseCursorPixelMap(): void {
    const previous = this.cursorPm;
    this.cursorPm = undefined;
    this.cursorLeft = -1;
    this.cursorUsable = false;
    this.cursorShapeW = 0;
    this.cursorShapeH = 0;
    if (previous !== undefined) {
      this.releasePixelMap(previous);
    }
  }

  private async ensureFrameBuffer(): Promise<void> {
    if (this.frameReady || this.frameWidth <= 0 || this.frameHeight <= 0) {
      return;
    }
    const width = this.frameWidth;
    const height = this.frameHeight;
    try {
      const empty = new ArrayBuffer(width * height * 4);
      const options: image.InitializationOptions = {
        size: { width: width, height: height },
        pixelFormat: image.PixelMapFormat.BGRA_8888,
        editable: true,
        alphaType: image.AlphaType.OPAQUE
      };
      const created = await image.createPixelMap(empty, options);
      // The size may have changed (or the page gone) while the PixelMap was
      // being created; keep the mirror consistent with the current frame size.
      if (this.disposed || width !== this.frameWidth || height !== this.frameHeight) {
        this.releasePixelMap(created);
        return;
      }
      this.framePixels = created;
      this.frameReady = true;
      // The mirror starts empty: ask for one complete frame. This is also a
      // real non-incremental request to the server — an idle desktop never
      // volunteers the whole picture by itself.
      this.requestFull();
    } catch (error) {
      hilog.error(DOMAIN, TAG, '创建帧缓冲失败：%{public}s', String(error));
    }
  }

  // A frame belongs to the generation the status snapshot (and therefore the
  // local PixelMap layout) was prepared for. Every reconnect bumps the native
  // generation, so anything else is a stale frame from the previous mirror.
  private static sameGeneration(frameGeneration: number, lastGeneration: number): boolean {
    return frameGeneration === lastGeneration;
  }

  // Applies the changed rectangle to the local framebuffer mirror and blits the
  // whole picture once — the same model vncviewer uses. Only ONE render may run
  // at a time: overlapping applies share regionBuffer/framePixels and could
  // commit versions that were never drawn.
  private async applyPending(): Promise<void> {
    if (this.applying) {
      // A render is in flight and this poll had to be dropped.
      this.perfApplyingSkips += 1;
      return;
    }
    if (this.disposed || !this.pageVisible) {
      return;
    }
    if (!this.canvasReady || this.viewWidth <= 0 || this.frameWidth <= 0) {
      return;
    }
    this.applying = true;
    const epoch = this.renderEpoch;
    try {
      await this.ensureFrameBuffer();
      if (epoch !== this.renderEpoch || this.disposed) {
        return;
      }
      const pixels = this.framePixels;
      if (pixels === undefined) {
        return;
      }
      const needed = this.frameWidth * this.frameHeight * 4;
      if (this.regionBuffer.byteLength < needed) {
        this.regionBuffer = new ArrayBuffer(needed);
      }
      // One call returns both pixels and rectangle, so a frame arriving in
      // between cannot mix sizes and tear the picture. The synchronous segment
      // is timed for the rolling perf summary.
      const takeStart = Remote.nowUs();
      const raw = takeFrameRaw(this.sessionId, this.regionBuffer, this.lastVersion, this.forceFull);
      const takeUs = Remote.nowUs() - takeStart;
      this.perfTakeSum += takeUs;
      this.perfTakeCount += 1;
      if (takeUs > this.perfTakeMax) {
        this.perfTakeMax = takeUs;
      }
      if (raw === 'NONE') {
        return;
      }
      if (raw.startsWith('ERROR')) {
        hilog.warn(DOMAIN, TAG, 'takeFrame：%{public}s', raw);
        if (raw.indexOf('BUFFER_TOO_SMALL') >= 0) {
          this.regionBuffer = new ArrayBuffer(0);
          this.forceFull = true;
        }
        return;
      }
      const meta: FrameMeta | undefined = parseFrameMeta(raw);
      if (meta === undefined || meta.w <= 0 || meta.h <= 0) {
        return;
      }
      // The status snapshot may be older than the frame: a reconnect between
      // the status read and this takeFrame (or while a previous await was in
      // flight) bumps the native generation and rebuilds the mirror with a new
      // layout. Writing such a frame would mix the old picture into the
      // PixelMap prepared for the new generation, so drop it entirely: no
      // PixelMap write, no lastVersion advance. Invalidate the local mirror so
      // the next render cycle rebuilds it from one complete new-generation
      // frame.
      if (!Remote.sameGeneration(meta.generation, this.lastGeneration)) {
        hilog.warn(DOMAIN, TAG,
          '丢弃旧代次帧：帧代次=%{public}d 状态代次=%{public}d session=%{public}s',
          meta.generation, this.lastGeneration, this.sessionId);
        this.forceFull = true;
        this.invalidateRender();
        return;
      }
      if (epoch !== this.renderEpoch || this.disposed || pixels !== this.framePixels) {
        return;
      }
      const area: image.PositionArea = {
        pixels: this.regionBuffer,
        offset: 0,
        stride: meta.w * 4,
        region: { size: { width: meta.w, height: meta.h }, x: meta.x, y: meta.y }
      };
      const writeStart = Remote.nowUs();
      await pixels.writePixels(area);
      const writeUs = Remote.nowUs() - writeStart;
      this.perfWriteSum += writeUs;
      this.perfWriteCount += 1;
      if (writeUs > this.perfWriteMax) {
        this.perfWriteMax = writeUs;
      }
      // The version may only advance once the pixels really landed AND were
      // drawn from the same mirror generation. A reconnect during the await
      // bumps both the epoch and the generation; either mismatch means the
      // pixels just written belong to a layout nobody will draw.
      if (epoch !== this.renderEpoch || this.disposed || pixels !== this.framePixels ||
          !Remote.sameGeneration(meta.generation, this.lastGeneration)) {
        return;
      }
      const drawStart = Remote.nowUs();
      this.drawFrame(pixels);
      const drawUs = Remote.nowUs() - drawStart;
      this.perfDrawSum += drawUs;
      this.perfDrawCount += 1;
      if (drawUs > this.perfDrawMax) {
        this.perfDrawMax = drawUs;
      }
      this.perfAppliedFrames += 1;
      this.lastMetaX = meta.x;
      this.lastMetaY = meta.y;
      this.lastMetaW = meta.w;
      this.lastMetaH = meta.h;
      this.lastMetaFull = meta.full === true;
      if (this.lastMetaFull) {
        this.perfFullFrames += 1;
      }
      this.lastVersion = meta.version;
      this.forceFull = false;
      if (!this.canvasShown) {
        this.canvasShown = true;
        // First frame on the Canvas path: same one-shot follow request.
        this.scheduleResizeFollow();
        // There is a picture now: the pointer rule may hide the system cursor.
        this.refreshCursorVisibility();
      } else if (this.resizeResyncFrameBase >= 0) {
        // A reconnected desktop gets its own one-shot after its first applied
        // frame (the hook above only fires once per page).
        this.resizeResyncFrameBase = -1;
        this.scheduleResizeFollow();
      }
    } catch (error) {
      hilog.error(DOMAIN, TAG, '应用画面失败：%{public}s', String(error));
      // A failed apply must not skip this version: ask for a complete frame.
      this.forceFull = true;
      this.requestFull();
    } finally {
      this.applying = false;
      this.releaseStalePixelMaps();
    }
  }

  /**
   * Blits the whole mirror into the Canvas at the current view scale, centred
   * with letterboxing. The mirror is always a complete remote frame, so a local
   * window resize only needs this redraw — the remote resolution did not change
   * and there is nothing new to ask the server for.
   */
  private drawFrame(pixels: image.PixelMap): void {
    if (this.viewWidth <= 0 || this.viewHeight <= 0 ||
        this.frameWidth <= 0 || this.frameHeight <= 0) {
      return;
    }
    const scale = Math.min(this.viewWidth / this.frameWidth, this.viewHeight / this.frameHeight);
    const offsetX = (this.viewWidth - this.frameWidth * scale) / 2;
    const offsetY = (this.viewHeight - this.frameHeight * scale) / 2;
    const dw = Math.round(this.frameWidth * scale);
    const dh = Math.round(this.frameHeight * scale);
    this.ctx.drawImage(pixels, Math.round(offsetX), Math.round(offsetY), dw, dh);
  }

  /**
   * Repaints the existing mirror after the Canvas size changed. The old content
   * is cleared first so a changed aspect ratio cannot leave stale pixels in the
   * new letterbox area; when there is no drawable mirror yet the first-frame
   * path (ensureFrameBuffer + requestFull) owns the screen.
   */
  private redrawAfterResize(): void {
    const pixels = this.framePixels;
    if (!this.canvasShown || !this.frameReady || pixels === undefined || this.disposed) {
      return;
    }
    if (this.viewWidth <= 0 || this.viewHeight <= 0) {
      return;
    }
    this.ctx.clearRect(0, 0, this.viewWidth, this.viewHeight);
    this.drawFrame(pixels);
  }

  // Cursor is drawn locally, so moving the mouse needs no framebuffer update.
  private async updateCursorShape(cw: number, ch: number): Promise<void> {
    if (cw <= 0 || ch <= 0) {
      return;
    }
    try {
      const buffer = new ArrayBuffer(cw * ch * 4);
      copyCursor(this.sessionId, buffer);
      const options: image.InitializationOptions = {
        size: { width: cw, height: ch },
        pixelFormat: image.PixelMapFormat.RGBA_8888,
        editable: false,
        alphaType: image.AlphaType.UNPREMUL
      };
      const created = await image.createPixelMap(buffer, options);
      if (this.disposed) {
        this.releasePixelMap(created);
        return;
      }
      const previous = this.cursorPm;
      this.cursorPm = created;
      if (previous !== undefined) {
        this.releasePixelMap(previous);
      }
    } catch (error) {
      hilog.error(DOMAIN, TAG, '更新光标失败：%{public}s', String(error));
    }
  }

  // Monotonic, sub-millisecond clock. Date.now() only has ms resolution, which
  // is too coarse for takeFrame/drawImage segments. getUptime(..., true) is
  // NANOSECONDS, so /1000 yields microseconds (a /1e6 here would yield
  // milliseconds and make every 2 s window test effectively 2000 s long).
  // Timing must never change the render path, so a failed call falls back to
  // the wall clock instead of propagating into applyPending().
  private static nowUs(): number {
    try {
      return systemDateTime.getUptime(systemDateTime.TimeType.ACTIVE, true) / 1000;
    } catch (error) {
      return Date.now() * 1000;
    }
  }

  // Computes `[left, top, width, height]` for the local cursor, or an empty
  // array when the pointer is outside the picture. Pure so the poll fallback
  // and the per-event path place the cursor identically. left/top/scale* are
  // the picture geometry in vp (from renderStats in GL mode, or the contain fit
  // on the Canvas path), so the overlay follows zoom and pan.
  private static cursorRect(cw: number, ch: number, hotX: number, hotY: number,
                            left: number, top: number,
                            scaleX: number, scaleY: number,
                            contentW: number, contentH: number,
                            px: number, py: number): number[] {
    if (cw <= 0 || ch <= 0 || contentW <= 0 || contentH <= 0 ||
        scaleX <= 0 || scaleY <= 0 || px < 0 || py < 0) {
      return [];
    }
    if (px < left || py < top || px > left + contentW || py > top + contentH) {
      return [];
    }
    return [
      Math.round(px - hotX * scaleX),
      Math.round(py - hotY * scaleY),
      Math.max(1, Math.round(cw * scaleX)),
      Math.max(1, Math.round(ch * scaleY))
    ];
  }

  // The local cursor follows the physical pointer: no server round trip. Called
  // on every pointer event (instant) and from the poll as a fallback for shape
  // or size changes.
  private placeCursor(): void {
    if (!this.cursorUsable || this.cursorPm === undefined || !this.canvasShown ||
        this.disposed) {
      return;
    }
    let rect: number[] = [];
    const pxPerVpX = this.surfacePixelsPerVpX();
    const pxPerVpY = this.surfacePixelsPerVpY();
    if (USE_GL_RENDER && this.statsGeometryValid && pxPerVpX > 0 && pxPerVpY > 0) {
      // Same geometry input mapping uses: the cursor cannot drift away from
      // the remote pointer at zoom != 1.
      rect = Remote.cursorRect(this.cursorShapeW, this.cursorShapeH,
        this.cursorHotX, this.cursorHotY,
        this.statsContentLeft / pxPerVpX, this.statsContentTop / pxPerVpY,
        this.statsContentScale / pxPerVpX, this.statsContentScaleY / pxPerVpY,
        this.statsContentW / pxPerVpX, this.statsContentH / pxPerVpY,
        this.viewPointerX, this.viewPointerY);
    } else if (this.viewWidth > 0 && this.viewHeight > 0 &&
               this.frameWidth > 0 && this.frameHeight > 0) {
      const scale = Math.min(this.viewWidth / this.frameWidth, this.viewHeight / this.frameHeight);
      const contentW = this.frameWidth * scale;
      const contentH = this.frameHeight * scale;
      rect = Remote.cursorRect(this.cursorShapeW, this.cursorShapeH,
        this.cursorHotX, this.cursorHotY,
        (this.viewWidth - contentW) / 2, (this.viewHeight - contentH) / 2,
        scale, scale, contentW, contentH,
        this.viewPointerX, this.viewPointerY);
    }
    if (rect.length === 0) {
      // Pointer in the letterbox margin or not on the picture: leave the cursor
      // where it was instead of moving it into the black border.
      return;
    }
    // @State writes re-render the Image layer; skip writes whose rounded value
    // did not change.
    if (this.cursorLeft !== rect[0]) {
      this.cursorLeft = rect[0];
    }
    if (this.cursorTop !== rect[1]) {
      this.cursorTop = rect[1];
    }
    if (this.cursorDrawW !== rect[2]) {
      this.cursorDrawW = rect[2];
    }
    if (this.cursorDrawH !== rect[3]) {
      this.cursorDrawH = rect[3];
    }
  }

  /** 「知道了」: hide the Sunshine black-picture bar for the rest of this
   * session window (the same session never pops it again, even if the picture
   * goes black again after a reconnect). The next poll keeps it hidden because
   * applyStatus() checks pictureBlackHintDismissed. */
  private dismissPictureBlackHint(): void {
    this.pictureBlackHintDismissed = true;
    this.pictureBlackHintVisible = false;
  }

  private applyStatus(status: SessionStatus): void {
    // 录屏 status is additive and independent of the session state machine;
    // apply it before the early returns below so a saved/error recording during
    // a reconnect, pairing or disconnect is still handled while the page lives.
    this.applyRecordingStatus((status as SessionStatusWithRecording).recording);
    // 码率 / 网速 / 延迟 sampling for the info panel: the cumulative Sunshine
    // media counters are differenced over a ≥1 s window here — never in
    // build(). sampleInfoPanelPerf also toggles the row-visibility flags.
    this.sampleInfoPanelPerf(status.perf);
    const width = status.width === undefined ? 0 : status.width;
    const height = status.height === undefined ? 0 : status.height;
    // Authoritative "remote current size" for the resolution follow (the
    // status fields, not the presented texture, which can lag a generation).
    if (width > 0 && height > 0) {
      this.remoteDesktopW = width;
      this.remoteDesktopH = height;
    }
    if (this.followRemoteSize && !this.resizeDisabled) {
      const support = status.resizeSupport;
      if (support === 'rejected') {
        this.disableResizeFollow(RESIZE_DISABLE_REASON_REJECTED);
      } else if (this.resizePending && width > 0 && height > 0 &&
          (width !== this.resizeBaselineW || height !== this.resizeBaselineH)) {
        // ANY remote size change settles the request, exact or approximate.
        this.settleResize(true, 'remote-size-changed');
      }
    }
    if (!USE_GL_RENDER && width > 0 && height > 0 &&
        (width !== this.frameWidth || height !== this.frameHeight)) {
      // Canvas path: the local mirror must be rebuilt for the new size. The
      // GL path takes its geometry from the PRESENTED texture instead
      // (pollRenderStats), so the status poll never drags it back to a stale
      // resolution for one cycle.
      this.invalidateRender();
      this.frameWidth = width;
      this.frameHeight = height;
      // The picture rectangle changed with the new stream size: re-apply the
      // pointer rule so the black bars keep the normal cursor.
      this.refreshCursorVisibility();
    }
    // A reconnect (generation bump) rebuilt the native mirror: the local
    // PixelMap now describes a picture that no longer exists. Drop it, so the
    // next frame starts from a fresh mirror, and ask for a complete frame
    // instead of waiting for the server to volunteer one. Inputs pressed on the
    // old generation must be released as well.
    const generation = status.generation === undefined ? 0 : status.generation;
    if (generation > 0) {
      if (this.lastGeneration >= 0 && generation !== this.lastGeneration) {
        this.releaseAllInputs('generation');
        // A reconnect rebuilds the native mirror and renderer state: the view
        // transform restarts at the contain fit on both sides.
        this.resetViewTransform('reconnect');
        this.invalidateRender();
        this.requestFull();
        // The new desktop may have come back at another size: forget the old
        // connection's requested target and evaluate once after its first frame.
        this.resetResizeFollowForReconnect(generation);
        // Sunshine: a new generation means the stream restarted at the
        // configured size; the connect boundary below then adopts the actual
        // negotiated size and re-evaluates once (see the connected transition).
        if (this.sunshineProtocol) {
          this.resyncSunshineResizeFollow();
        }
      }
      this.lastGeneration = generation;
    }
    // Leaving "connected" (reconnect, failure, trust prompt, disconnect) means
    // the server side may never have seen the key/button releases.
    const wasConnected = this.lastState === SESSION_STATE_CONNECTED;
    // Previous poll was the host-busy prompt: an accepted answer must keep both
    // buttons disabled while the native side switches phases.
    const wasConfirm = this.lastState === SESSION_STATE_CONFIRM_REQUIRED;
    if (wasConnected && status.state !== SESSION_STATE_CONNECTED) {
      this.releaseAllInputs('state-left-connected');
      // The soft keyboard only makes sense while connected: leaving the state
      // detaches the input method client (idempotent, no-op otherwise).
      this.closeSoftKeyboard();
      // The black-picture hint belongs to a connected picture; leaving the
      // state (reconnect / failure / disconnect) hides it immediately.
      this.pictureBlackHintVisible = false;
    }
    this.lastState = status.state;
    // Sunshine only: native streamPaused (absent or false = stream running).
    // Only meaningful while connected (the native side only emits it there), but
    // keep the previous value across connecting/reconnecting: a pause->resume
    // may complete inside one poll interval, and the next connected poll must
    // still be recognized as "coming back from pause" (see the connect boundary
    // below). Terminal states clear it.
    const wasStreamPaused = this.streamPaused;
    if (this.sunshineProtocol && status.state === SESSION_STATE_CONNECTED) {
      this.streamPaused = status.streamPaused === true;
    } else if (!this.sunshineProtocol || status.state === SESSION_STATE_FAILED ||
               status.state === SESSION_STATE_DISCONNECTED) {
      this.streamPaused = false;
    }
    // A paused connected state that becomes a running connected state without an
    // observed intermediate reconnect still needs the connect-boundary pass.
    const resumedFromPause = wasStreamPaused && !this.streamPaused;
    // Sunshine: `resize` is the stream size the backend restarts at, so it IS
    // the current stream size for the dedupe in maybeRequestSunshineSize().
    if (this.sunshineProtocol && status.resize !== undefined) {
      this.sunshineStreamW = status.resize.width;
      this.sunshineStreamH = status.resize.height;
    }
    // Sunshine: the host cursor state is authoritative in the status; keep the
    // saved connection in sync whenever it changes (it may change on the host
    // side or by another client). Applied BEFORE the connect boundary below, so
    // the mode the boundary re-asserts on a fresh connection is not immediately
    // overwritten by the stale pre-command value of this same poll.
    if (this.sunshineProtocol && typeof status.remoteCursorHidden === 'boolean' &&
        this.remoteCursorHidden !== status.remoteCursorHidden) {
      this.remoteCursorHidden = status.remoteCursorHidden;
      // The host cursor going off must not leave the picture without a pointer:
      // turn the local cursor on when it is the only one left. Only the 2in1
      // has that pointer (本地光标), so a phone/tablet just adopts the host
      // state and leaves its recorded local-cursor preference alone.
      if (this.pcUi && status.remoteCursorHidden && !this.sunshineLocalCursor) {
        this.sunshineLocalCursor = true;
        this.refreshCursorVisibility(true);
      }
      this.persistSunshineCursorState(this.sunshineLocalCursor, status.remoteCursorHidden);
    }
    // Audio (Sunshine / RDP): the host side is authoritative and remembers the
    // switch across reconnects, so adopt its value whenever it differs. VNC has
    // no audio and its status never carries the field.
    if (this.sessionHasAudio() && typeof status.audioMuted === 'boolean' &&
        this.audioMuted !== status.audioMuted) {
      this.audioMuted = status.audioMuted;
      this.persistAudioMuted(status.audioMuted);
    }
    // Sunshine connection boundaries. Every boundary — the window's first
    // connection, a resume from pause, a network drop, the host ending the
    // stream, or our own resize restart — adopts the negotiated stream size and
    // re-evaluates the picture area once right here, so the stream reaches the
    // mode the picture needs without the user resizing the window again. Only
    // the resume arms the no-resize grace period.
    if (this.sunshineProtocol && status.state === SESSION_STATE_CONNECTED &&
        (!wasConnected || resumedFromPause)) {
      // A fresh connection starts with a clean controller state; the first
      // connected transition also emits the probe-armed self-check line.
      this.gamepadRaw = emptyGamepadRaw();
      this.gamepadLastSent = undefined;
      if (!this.probeArmedLogged) {
        this.probeArmedLogged = true;
        logLine(GAMEPAD_PROBE_TAG,
          `probe armed session=${this.sessionId} proto=sunshine`);
      }
      if (!this.sunshineFirstConnectionDone) {
        // First connection: the page was already laid out before the session
        // connected, so this is the one evaluation that must send. Arming the
        // grace period here would only swallow it — nothing would retry.
        this.sunshineFirstConnectionDone = true;
      } else if (wasStreamPaused) {
        // Connected transition that ends a pause: the resume re-reports the
        // window area (the page was hidden) while the window may still be
        // settling, so hold size requests for the grace period.
        // maybeRequestSunshineSize() re-schedules itself until it expires (K).
        this.armSunshineResizeGrace();
      }
      // All three cases: the negotiated stream size is the dedupe baseline, so
      // only a genuinely different host mode restarts the stream.
      if (width > 0 && height > 0) {
        this.sunshineStreamW = width;
        this.sunshineStreamH = height;
      }
      // lastState is already "connected", so this can send (throttled) now.
      this.maybeRequestSunshineSize();
      // Remote cursor: the switch state is the recorded host cursor state
      // (status-authoritative). Re-assert it once per connection; the backend
      // treats "already in that state" as a no-op. The local cursor switch never
      // touches the host — the two ends are independent.
      this.applySunshineHostCursorHidden(this.remoteCursorHidden);
    }
    // Clipboard edge: one take per version bump.
    const clip = status.clipboard;
    if (clip !== undefined && typeof clip.version === 'number' &&
        clip.version !== this.lastClipboardVersion) {
      this.lastClipboardVersion = clip.version;
      onRemoteClipboardVersion(this.sessionId, clip.version);
    }
    // Cursor shape and position come from the server but are drawn locally.
    const cursor: CursorInfo | undefined = status.cursor;
    let cw = 0;
    let ch = 0;
    let hotX = 0;
    let hotY = 0;
    let cursorVersion = 0;
    let cursorBlank = false;
    if (cursor !== undefined) {
      cw = cursor.w;
      ch = cursor.h;
      hotX = cursor.hotX;
      hotY = cursor.hotY;
      cursorVersion = cursor.version;
      cursorBlank = cursor.blank === true;
    }
    // Log-only snapshot of what the server last told us about the cursor.
    this.lastCursorBlank = cursorBlank;
    this.lastCursorW = cw;
    this.lastCursorH = ch;
    if (cursorBlank) {
      // The server told us it drew the pointer into the picture itself.
      this.releaseCursorPixelMap();
    } else if (cw > 0 && ch > 0 && cursorVersion !== this.lastCursorVersion && this.canvasShown) {
      this.lastCursorVersion = cursorVersion;
      this.cursorShapeW = cw;
      this.cursorShapeH = ch;
      this.cursorHotX = hotX;
      this.cursorHotY = hotY;
      this.cursorUsable = true;
      this.updateCursorShape(cw, ch);
    }
    if (this.canvasShown && !cursorBlank) {
      // Fallback for shape/size changes only; pointer events reposition the
      // cursor immediately, without waiting for the next poll.
      this.placeCursor();
    }
    // The host-busy prompt only lives while its phase does: leaving it (pairing,
    // trust, connected, failed, disconnect) folds the card away and re-enables
    // its buttons for a future prompt. Checked before the pairing early return.
    if (status.state !== SESSION_STATE_CONFIRM_REQUIRED && this.needsConfirm) {
      this.clearConfirm();
    }
    // The connecting note (native status.error while state=connecting) only
    // lives while the state is connecting. Cleared ahead of the branches (some
    // return early); only the connecting case below sets it again.
    this.connectingHint = '';
    // State machine -> status text.
    // Sunshine pairing: the client generates the code and the user enters it
    // on the host's web page. The phase stays pairing-required while waiting,
    // so every poll refreshes the displayed code and the pair-failed note.
    if (status.state === SESSION_STATE_PAIRING_REQUIRED) {
      const pairing = status.pairing;
      this.pairingHost = pairing !== undefined && typeof pairing.host === 'string' ?
        pairing.host : '';
      this.pairingReason = pairing !== undefined && typeof pairing.reason === 'string' ?
        pairing.reason : '';
      this.pairingPin = pairing !== undefined && typeof pairing.pin === 'string' ?
        pairing.pin : '';
      this.pairingFailed = status.errorCode === SESSION_ERROR_PAIR_FAILED;
      this.pairingError = status.error.length > 0 ? status.error : '';
      this.needsPairing = true;
      this.needsTrust = false;
      this.fingerprint = '';
      this.failureVisible = false;
      this.clearTrustMismatch();
      this.statusText = '需要配对';
      return;
    }
    // Any other state means the pairing wait is over (connected / failed /
    // disconnected / reconnect): fold the panel away.
    if (this.needsPairing) {
      this.clearPairing();
    }
    // Sunshine host-busy confirmation: the host runs another app and the backend
    // waits for the user's answer (30 s, then refusal). Only a status that
    // actually carries the `confirm` object opens the card; without it the phase
    // is not actionable and the normal connecting/waiting display stays.
    if (status.state === SESSION_STATE_CONFIRM_REQUIRED) {
      const confirmInfo = status.confirm;
      this.needsTrust = false;
      this.fingerprint = '';
      this.clearTrustMismatch();
      this.failureVisible = false;
      this.reconnectingHintVisible = false;
      this.reconnectingResizeHint = false;
      if (confirmInfo !== undefined) {
        const runningName = typeof confirmInfo.runningAppName === 'string' &&
          confirmInfo.runningAppName.length > 0 ? confirmInfo.runningAppName :
          (typeof confirmInfo.runningApp === 'string' ? confirmInfo.runningApp : '');
        const targetName = typeof confirmInfo.targetAppName === 'string' &&
          confirmInfo.targetAppName.length > 0 ? confirmInfo.targetAppName :
          (typeof confirmInfo.targetApp === 'string' ? confirmInfo.targetApp : '');
        // A fresh prompt (or a different app pair) re-enables the buttons; a
        // poll of the SAME prompt keeps an already accepted answer disabled.
        if (!wasConfirm || this.confirmRunningAppName !== runningName ||
            this.confirmTargetAppName !== targetName) {
          this.confirmBusy = false;
        }
        this.needsConfirm = true;
        this.confirmRunningAppName = runningName;
        this.confirmTargetAppName = targetName;
        this.statusText = '等待确认';
      } else {
        this.clearConfirm();
        this.statusText = '连接中…';
      }
      return;
    }
    if (status.state === SESSION_STATE_TRUST_REQUIRED) {
      this.clearTrustMismatch();
      this.needsTrust = true;
      this.fingerprint = status.fingerprint === undefined ? '' : status.fingerprint;
      this.statusText = '需要确认身份';
      this.failureVisible = false;
      return;
    }
    this.needsTrust = false;
    this.fingerprint = '';
    // Legacy native builds may still stop at failed/fingerprint-mismatch for
    // Sunshine. It is no longer terminal (the backend recovers automatically),
    // so the Sunshine panel only shows a preparing note with no button.
    if (status.state === SESSION_STATE_FAILED &&
        status.errorCode === 'fingerprint-mismatch') {
      if (!this.needsTrustReset) {
        this.mismatchTrusted = this.trustedFingerprintForSession();
        this.mismatchError = '';
        this.mismatchSunshine = this.sessionProtocol() === 'sunshine';
      }
      const seen = status.fingerprint === undefined ? '' : status.fingerprint;
      if (this.mismatchCurrent !== seen) {
        this.mismatchCurrent = seen;
      }
      this.needsTrustReset = true;
    } else if (this.needsTrustReset) {
      this.clearTrustMismatch();
    }
    // Every state except a terminal failure leaves the overlay hidden; the
    // failed branch below re-opens it (fingerprint-mismatch keeps its own panel).
    this.failureVisible = false;
    // The reconnect note only lives while the state is reconnecting; the
    // reconnecting case below re-enables it for Sunshine.
    this.reconnectingHintVisible = false;
    this.reconnectingResizeHint = false;
    switch (status.state) {
      case SESSION_STATE_CONNECTED:
        // The stream is up: the pairing phase is over.
        // Native only emits pictureBlack for protocol=sunshine (and only while
        // connected), so `=== true` keeps VNC/RDP and older native libraries at
        // "hidden". A dismissal wins over a later true; a false value hides it.
        this.pictureBlackHintVisible =
          !this.pictureBlackHintDismissed && status.pictureBlack === true;
        // The negotiated stream size is authoritative once the stream is up.
        if (this.sunshineProtocol && width > 0 && height > 0) {
          this.sunshineStreamW = width;
          this.sunshineStreamH = height;
        }
        this.statusText = this.streamPaused ? '已暂停（应用在后台）' : '已连接（实时刷新）';
        // A resume can complete after the user backgrounded the app again (the
        // foreground/background events only fire on transitions). Pause once the
        // stream is up so the OS background constraint cannot kill it again;
        // the native side is the final authority (it also refuses a new stream
        // while the background intent is set) and ignores a stale call.
        if (this.sunshineProtocol && !this.pcUi && !this.isAppInForeground() &&
            !this.streamPaused && this.sessionId.length > 0) {
          if (pauseSunshineStream(this.sessionId)) {
            this.streamPaused = true;
          }
        }
        // The mirror case: the page is (re)created or the status poll catches a
        // paused stream while the application is in the foreground. Resuming here
        // keeps such a session from staying paused with no background->foreground
        // transition left to resume it (e.g. the session window was rebuilt).
        if (this.isAppInForeground()) {
          this.resumePausedStreamAfterShow();
        }
        if (!USE_GL_RENDER) {
          // GL mode: the native render thread consumes frames itself; the
          // Canvas path polls them here.
          this.applyPending();
        }
        return;
      case 'reconnecting': {
        const retry = status.retryInMs === undefined ? 0 : status.retryInMs;
        // Sunshine reconnects on its own and keeps the last frame on screen, so
        // without a note the window looks frozen. VNC/RDP keep their existing
        // behaviour (text in the status string only, nothing on the picture).
        // A reconnect carrying status.resize is our own request being applied:
        // say what is happening instead of a generic reconnect.
        this.reconnectingHintVisible = this.sunshineProtocol;
        this.reconnectingResizeHint = this.sunshineProtocol && status.resize !== undefined;
        this.statusText = this.reconnectingResizeHint ? '正在按窗口调整分辨率…' :
          '连接中断，正在重连（' + Math.max(1, Math.ceil(retry / 1000)) + 's）';
        return;
      }
      case 'failed': {
        const detail = this.failureReason(status);
        this.statusText = '失败：' + detail;
        if (status.errorCode !== 'fingerprint-mismatch') {
          this.failureDetail = detail;
          this.failureVisible = true;
        }
        return;
      }
      case 'disconnected':
        // Sunshine can end the stream with a reason ("主机结束了串流") and then
        // the window would keep the last frame silently. Reuse the failed
        // panel (same 重新连接 / 返回连接列表 actions) when there is an error
        // text; VNC/RDP keep their silent 已断开 behaviour.
        if (status.errorCode === SESSION_ERROR_CANCELLED) {
          // User declined the host-busy prompt (or its 30 s budget expired):
          // same "user cancelled" class as closing the window, not a failure.
          // Close the page/window; the list then shows 未连接 for this row.
          this.statusText = '已取消';
          this.failureVisible = false;
          this.clearConfirm();
          this.leavePage();
          return;
        }
        if (this.sessionProtocol() === 'sunshine' && status.error.length > 0) {
          this.failureDetail = status.error;
          this.failureVisible = true;
        }
        this.statusText = '已断开';
        return;
      case 'connecting':
        // Sunshine reports the step the backend is on while the phase stays
        // connecting (e.g. 正在主机上启动应用…: launching the app on the host
        // takes 9-10 s); the first-frame waiting layer shows it.
        this.connectingHint = this.sunshineProtocol && status.error.length > 0 ?
          status.error : '';
        this.statusText = '连接中…';
        return;
      default:
        this.statusText = status.state;
        return;
    }
  }

  /**
   * Reason shown by the terminal-failure overlay. The native error text wins;
   * when it is empty the errorCode is translated so the overlay never shows a
   * bare machine code.
   */
  private failureReason(status: SessionStatus): string {
    if (status.error.length > 0) {
      return status.error;
    }
    switch (status.errorCode) {
      case SESSION_ERROR_SESSION_TAKEN_OVER:
        return '该账号的远程会话已被其它连接接管：同一 Windows 账号只允许一个远程会话';
      case 'auth-failed':
        return '密码错误';
      case 'fingerprint-mismatch':
        return '服务端指纹与已信任值不一致，已拒绝连接';
      case 'network':
        return '网络连接中断';
      case 'protocol':
        return '协议不匹配或服务器拒绝';
      default:
        return '连接失败';
    }
  }

  /**
   * Overlay 重新连接: the same primitive the connection list's 重连 uses. The
   * poll hides the overlay when the state leaves failed; hiding it now gives
   * immediate feedback, and a failed retry brings it back with the new reason.
   */
  private retryFromFailure(): void {
    if (this.sessionId.length === 0) {
      return;
    }
    reconnectSession(this.sessionId);
    this.failureVisible = false;
    this.statusText = '正在重新连接…';
  }

  private poll(): void {
    const pollStart = Remote.nowUs();
    if (this.perfPollLast > 0) {
      const intervalUs = pollStart - this.perfPollLast;
      this.perfPollSum += intervalUs;
      this.perfPollCount += 1;
      if (intervalUs > this.perfPollMax) {
        this.perfPollMax = intervalUs;
      }
    }
    this.perfPollLast = pollStart;
    const onceStart = Remote.nowUs();
    this.pollOnce();
    const onceUs = Remote.nowUs() - onceStart;
    this.perfOnceSum += onceUs;
    this.perfOnceCount += 1;
    if (onceUs > this.perfOnceMax) {
      this.perfOnceMax = onceUs;
    }
    this.maybeLogPerf();
    // The UI-lag window must also close while no mouse event arrives; the
    // guard inside keeps the page hidden / detached session silent.
    this.flushUiLagIfDue();
  }

  private pollOnce(): void {
    if (this.sessionId.length === 0 || this.disposed) {
      return;
    }
    const statusStart = Remote.nowUs();
    const status = sessionStatus(this.sessionId);
    const statusUs = Remote.nowUs() - statusStart;
    this.perfStatusSum += statusUs;
    this.perfStatusCount += 1;
    if (statusUs > this.perfStatusMax) {
      this.perfStatusMax = statusUs;
    }
    if (status === undefined) {
      this.badStatusCount += 1;
      if (this.badStatusCount >= 10 && this.badStatusCount % 50 === 10) {
        hilog.warn(DOMAIN, TAG, 'sessionStatus 解析失败 session=%{public}s', this.sessionId);
      }
      if (this.badStatusCount === 10) {
        this.statusText = '状态不可用（原生层未就绪）';
      }
      return;
    }
    this.badStatusCount = 0;
    const applyStart = Remote.nowUs();
    this.applyStatus(status);
    const applyUs = Remote.nowUs() - applyStart;
    this.perfApplySum += applyUs;
    this.perfApplyCount += 1;
    if (applyUs > this.perfApplyMax) {
      this.perfApplyMax = applyUs;
    }
    if (USE_GL_RENDER) {
      const renderStart = Remote.nowUs();
      this.pollRenderStats();
      const renderUs = Remote.nowUs() - renderStart;
      this.perfRenderSum += renderUs;
      this.perfRenderCount += 1;
      if (renderUs > this.perfRenderMax) {
        this.perfRenderMax = renderUs;
      }
    }
  }

  // "avg/max" in milliseconds for one accumulator.
  private static perfAvgMax(sumUs: number, count: number, maxUs: number): string {
    if (count === 0) {
      return '0.00/0.00';
    }
    return (sumUs / count / 1000).toFixed(2) + '/' + (maxUs / 1000).toFixed(2);
  }

  // Plain average in milliseconds (the TianguanPoll line prints avg and max as
  // separate fields).
  private static perfAvg(sumUs: number, count: number): string {
    if (count === 0) {
      return '0.00';
    }
    return (sumUs / count / 1000).toFixed(2);
  }

  private static perfMs(micros: number): string {
    return (micros / 1000).toFixed(2);
  }

  // One debug-level line every 2 s with the rendering segments. Timing never
  // changes the rendering path (no added await or synchronization point).
  private maybeLogPerf(): void {
    const now = Remote.nowUs();
    if (this.perfWindowStart <= 0) {
      this.perfWindowStart = now;
      return;
    }
    const elapsedMs = (now - this.perfWindowStart) / 1000;
    if (elapsedMs < 2000) {
      return;
    }
    const line = 'TianguanPerf ' + elapsedMs.toFixed(0) + 'ms' +
      ' session=' + this.sessionId +
      ' poll=' + Remote.perfAvgMax(this.perfPollSum, this.perfPollCount, this.perfPollMax) +
      ' take=' + Remote.perfAvgMax(this.perfTakeSum, this.perfTakeCount, this.perfTakeMax) +
      ' write=' + Remote.perfAvgMax(this.perfWriteSum, this.perfWriteCount, this.perfWriteMax) +
      ' draw=' + Remote.perfAvgMax(this.perfDrawSum, this.perfDrawCount, this.perfDrawMax) +
      ' takeN=' + this.perfTakeCount +
      ' applied=' + this.perfAppliedFrames +
      ' applyingSkip=' + this.perfApplyingSkips +
      ' cursor={blank:' + (this.lastCursorBlank ? 1 : 0) +
      ',w:' + this.lastCursorW +
      ',h:' + this.lastCursorH +
      ',visible:' + (this.cursorPm !== undefined && this.cursorLeft >= -64 ? 1 : 0) +
      ',left:' + this.cursorLeft +
      ',top:' + this.cursorTop + '}' +
      ' ptr={' + this.viewPointerX + ',' + this.viewPointerY + '}' +
      ' lastMeta={x:' + this.lastMetaX + ',y:' + this.lastMetaY +
      ',w:' + this.lastMetaW + ',h:' + this.lastMetaH +
      ',full:' + (this.lastMetaFull ? 1 : 0) + '}' +
      ' full=' + this.perfFullFrames + '/' + this.perfAppliedFrames +
      (USE_GL_RENDER ?
        ' render={state:' + this.renderState +
        ',fps:' + this.renderFps.toFixed(1) +
        ',frames:' + this.renderFrames +
        ',uploads:' + this.renderUploads +
        ',skips:' + this.renderSkips +
        ',swapFail:' + this.renderSwapFailures +
        ',tex:' + this.renderTexW + 'x' + this.renderTexH +
        ',view:' + this.viewStateText() +
        (this.lastRenderError.length > 0 ? ',error:' + this.lastRenderError : '') + '}' : '');
    // Debug level: these are periodic (2 s) timing summaries, not errors. The
    // default log level stays quiet; raise it only when diagnosing a stall.
    // The TianguanPoll segments are sessionStatus (sync NAPI + JSON parse),
    // applyStatus (ArkUI state writes) and pollRenderStats (sync NAPI read);
    // n is the number of polls in the window.
    const pollLine = 'TianguanPoll n=' + this.perfOnceCount +
      ' avg=' + Remote.perfAvg(this.perfOnceSum, this.perfOnceCount) +
      'ms max=' + Remote.perfMs(this.perfOnceMax) +
      'ms session=' + this.sessionId +
      ' status=' + Remote.perfAvgMax(this.perfStatusSum, this.perfStatusCount,
        this.perfStatusMax) +
      ' apply=' + Remote.perfAvgMax(this.perfApplySum, this.perfApplyCount,
        this.perfApplyMax) +
      ' render=' + Remote.perfAvgMax(this.perfRenderSum, this.perfRenderCount,
        this.perfRenderMax);
    hilog.debug(DOMAIN, TAG, '%{public}s', pollLine);
    hilog.debug(DOMAIN, TAG, '%{public}s', line);
    this.perfWindowStart = now;
    this.perfPollSum = 0;
    this.perfPollCount = 0;
    this.perfPollMax = 0;
    this.perfTakeSum = 0;
    this.perfTakeCount = 0;
    this.perfTakeMax = 0;
    this.perfWriteSum = 0;
    this.perfWriteCount = 0;
    this.perfWriteMax = 0;
    this.perfDrawSum = 0;
    this.perfDrawCount = 0;
    this.perfDrawMax = 0;
    this.perfOnceSum = 0;
    this.perfOnceCount = 0;
    this.perfOnceMax = 0;
    this.perfStatusSum = 0;
    this.perfStatusCount = 0;
    this.perfStatusMax = 0;
    this.perfApplySum = 0;
    this.perfApplyCount = 0;
    this.perfApplyMax = 0;
    this.perfRenderSum = 0;
    this.perfRenderCount = 0;
    this.perfRenderMax = 0;
    this.perfApplyingSkips = 0;
    this.perfAppliedFrames = 0;
    this.perfFullFrames = 0;
  }

  // -------------------------------------------------------------------------
  // UI input-lag probe (diagnostics only).
  //
  // Blind spot: the native queue stamps queuedAtUs, so the "system produced the
  // event -> ArkTS handler ran" part of a pointer event was never measured.
  // event.timestamp is the event's own stamp in ns since system start
  // (BaseEvent.timestamp, common.d.ts) and
  // systemDateTime.getUptime(TimeType.ACTIVE, true) is the same monotonic boot
  // clock in ns (the repo already times frame segments with it, see nowUs()),
  // so their difference is that delay. Per event: one syscall, a few arithmetic
  // operations and one array push; the string is built only when a window
  // closes, so the pointer path itself stays allocation-free.
  // -------------------------------------------------------------------------
  private probeInputLag(event: MouseEvent): void {
    const stampNs = event.timestamp;
    // Hidden page / dead session: no sampling, no output. Dropping the open
    // window stops a later resume from reporting one that spans the gap.
    if (!this.pageVisible || this.disposed ||
        this.lastState !== SESSION_STATE_CONNECTED || !(stampNs > 0)) {
      this.resetUiLagWindow();
      return;
    }
    let lagMs = 0;
    try {
      const nowNs = systemDateTime.getUptime(systemDateTime.TimeType.ACTIVE, true);
      lagMs = (nowNs - stampNs) / 1e6;
    } catch (error) {
      // Timing must never break the pointer path: drop this sample instead.
      return;
    }
    if (!(lagMs >= 0)) {
      // A stamp on a different clock base would show as a negative lag; never
      // let that poison min/avg.
      return;
    }
    const nowMs = Date.now();
    if (this.uiLagWindowStartMs === 0) {
      this.uiLagWindowStartMs = nowMs;
    }
    this.uiLagCount += 1;
    this.uiLagSumMs += lagMs;
    if (this.uiLagCount === 1 || lagMs < this.uiLagMinMs) {
      this.uiLagMinMs = lagMs;
    }
    if (lagMs > this.uiLagMaxMs) {
      this.uiLagMaxMs = lagMs;
    }
    if (this.uiLagSamples.length < UI_LAG_P95_SAMPLES) {
      this.uiLagSamples.push(lagMs);
    }
    this.flushUiLagIfDue();
  }

  private resetUiLagWindow(): void {
    this.uiLagWindowStartMs = 0;
    this.uiLagCount = 0;
    this.uiLagSumMs = 0;
    this.uiLagMinMs = 0;
    this.uiLagMaxMs = 0;
    if (this.uiLagSamples.length > 0) {
      this.uiLagSamples = [];
    }
  }

  /**
   * Closes the 5 s window (when due) and logs one WARN line. Called from the
   * pointer handler and from poll(), so the line still appears after the mouse
   * stops moving and its cadence matches the native "sunshine perf" lines.
   */
  private flushUiLagIfDue(): void {
    const count = this.uiLagCount;
    if (count === 0 || this.uiLagWindowStartMs === 0) {
      return;
    }
    if (Date.now() - this.uiLagWindowStartMs < UI_LAG_WINDOW_MS) {
      return;
    }
    if (this.pageVisible && !this.disposed &&
        this.lastState === SESSION_STATE_CONNECTED) {
      const samples = this.uiLagSamples;
      samples.sort((a: number, b: number): number => a - b);
      let p95 = 0;
      if (samples.length > 0) {
        const index = Math.min(samples.length - 1, Math.ceil(samples.length * 0.95) - 1);
        p95 = samples[index];
      }
      const line = 'sunshine ui: uiLag=' + (this.uiLagSumMs / count).toFixed(1) +
        '/' + p95.toFixed(1) +
        ' (min=' + this.uiLagMinMs.toFixed(1) +
        ' max=' + this.uiLagMaxMs.toFixed(1) +
        ') ms samples=' + count;
      hilog.warn(DOMAIN, TAG, '%{public}s', line);
    }
    this.resetUiLagWindow();
  }

  // -------------------------------------------------------------------------
  // Two-finger view transform: pinch zooms, two-finger drag pans (GL mode).
  //
  // Units: ArkUI gesture events are vp relative to the remote_area Column; the
  // native renderer's geometry is in surface physical pixels. The conversion
  // factor is the surface size renderStats reports divided by the component
  // size in vp — the actual surface this renderer draws on — and only falls
  // back to the display density when no snapshot exists yet.
  //
  // The picture geometry used for input mapping is NEVER recomputed there: it
  // is read from renderStats (contentLeft/contentTop/contentScale*), so clicks
  // keep matching what the renderer presented at any zoom/pan. The local
  // computeViewGeometry() below exists only to predict/limit gesture motion
  // (same formula and rounding as app/native/view_geometry.h) and is clamped
  // by the native side again on every setViewTransform.
  // -------------------------------------------------------------------------

  /** Compact one-line view state for the 2 s perf summary and gesture logs. */
  private viewStateText(): string {
    return 'zoom=' + this.viewZoom.toFixed(3) +
      ',pan=' + this.viewPanX.toFixed(1) + ',' + this.viewPanY.toFixed(1) +
      ',content=' + this.statsContentLeft + ',' + this.statsContentTop +
      ',' + this.statsContentW + 'x' + this.statsContentH +
      ',scale=' + this.statsContentScale.toFixed(4) + ',' + this.statsContentScaleY.toFixed(4) +
      ',surf=' + this.statsSurfaceW + 'x' + this.statsSurfaceH +
      ',vp=' + this.viewWidth + 'x' + this.viewHeight;
  }

  private deviceDensity(): number {
    if (this.densityPixels > 0) {
      return this.densityPixels;
    }
    try {
      const info = display.getDefaultDisplaySync();
      if (info.densityPixels > 0) {
        this.densityPixels = info.densityPixels;
      }
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '读取屏幕密度失败：%{public}s', String(error));
    }
    return this.densityPixels > 0 ? this.densityPixels : 1;
  }

  /** Surface physical pixels per vp, for converting gesture coordinates. */
  private surfacePixelsPerVpX(): number {
    if (this.statsSurfaceW > 0 && this.viewWidth > 0) {
      return this.statsSurfaceW / this.viewWidth;
    }
    return this.deviceDensity();
  }

  private surfacePixelsPerVpY(): number {
    if (this.statsSurfaceH > 0 && this.viewHeight > 0) {
      return this.statsSurfaceH / this.viewHeight;
    }
    return this.deviceDensity();
  }

  private clampViewZoom(zoom: number): number {
    const max = this.viewMaxZoom > 1 ? this.viewMaxZoom : MAX_VIEW_ZOOM_FALLBACK;
    if (!Number.isFinite(zoom)) {
      return 1;
    }
    return Math.min(Math.max(zoom, 1), max);
  }

  /**
   * Predicted presentation rectangle for a requested zoom/pan in surface
   * pixels, computed exactly like app/native/view_geometry.h (float32 scale,
   * same rounding, same clamp). Gesture maths and the resize re-clamp use it;
   * input mapping reads the native renderStats fields instead.
   */
  private computeViewGeometry(zoom: number, panX: number, panY: number): ViewGeometry | undefined {
    const surfW = this.statsSurfaceW;
    const surfH = this.statsSurfaceH;
    const fbW = this.frameWidth;
    const fbH = this.frameHeight;
    if (surfW <= 0 || surfH <= 0 || fbW <= 0 || fbH <= 0) {
      return undefined;
    }
    const z = this.clampViewZoom(zoom);
    // The native geometry uses float32; Math.fround reproduces it exactly. This
    // matters at .5 rounding boundaries, where a double would predict a
    // rectangle one surface pixel away from the one the renderer actually drew.
    const base = Math.fround(Math.min(Math.fround(surfW / fbW), Math.fround(surfH / fbH)));
    const scale = Math.fround(base * Math.fround(z));
    const contentW = Math.max(1, Math.floor(Math.fround(Math.fround(fbW * scale) + 0.5)));
    const contentH = Math.max(1, Math.floor(Math.fround(Math.fround(fbH * scale) + 0.5)));
    // Integer centring uses truncation, exactly like the native int division.
    const centredLeft = Math.trunc((surfW - contentW) / 2);
    const centredTop = Math.trunc((surfH - contentH) / 2);
    let left = centredLeft;
    let panXEff = 0;
    if (contentW > surfW) {
      const minLeft = surfW - contentW;
      let wanted = centredLeft + (Number.isFinite(panX) ? panX : 0);
      if (wanted < minLeft) {
        wanted = minLeft;
      }
      if (wanted > 0) {
        wanted = 0;
      }
      left = wanted;
      panXEff = left - centredLeft;
    }
    let top = centredTop;
    let panYEff = 0;
    if (contentH > surfH) {
      const minTop = surfH - contentH;
      let wanted = centredTop + (Number.isFinite(panY) ? panY : 0);
      if (wanted < minTop) {
        wanted = minTop;
      }
      if (wanted > 0) {
        wanted = 0;
      }
      top = wanted;
      panYEff = top - centredTop;
    }
    return {
      zoom: z,
      left: left,
      top: top,
      contentW: contentW,
      contentH: contentH,
      scaleX: contentW / fbW,
      scaleY: contentH / fbH,
      panX: panXEff,
      panY: panYEff
    };
  }

  private clearStatsGeometry(): void {
    this.statsGeometryValid = false;
    this.statsContentLeft = 0;
    this.statsContentTop = 0;
    this.statsContentScale = 0;
    this.statsContentScaleY = 0;
    this.statsContentW = 0;
    this.statsContentH = 0;
  }

  private cancelViewSendTimer(): void {
    if (this.viewSendTimer >= 0) {
      clearTimeout(this.viewSendTimer);
      this.viewSendTimer = -1;
    }
  }

  private cancelGeometryRefresh(): void {
    if (this.geometryRefreshTimer >= 0) {
      clearTimeout(this.geometryRefreshTimer);
      this.geometryRefreshTimer = -1;
    }
  }

  /** Coalesces gesture updates into at most one setViewTransform per interval. */
  private scheduleViewTransform(): void {
    if (!USE_GL_RENDER || this.disposed) {
      return;
    }
    if (this.viewSendTimer >= 0) {
      return;
    }
    const elapsed = Date.now() - this.viewSendAt;
    const wait = elapsed >= VIEW_SEND_INTERVAL_MS ? 0 : VIEW_SEND_INTERVAL_MS - elapsed;
    this.viewSendTimer = setTimeout((): void => {
      this.flushViewTransform();
    }, wait);
  }

  private flushViewTransform(): void {
    this.cancelViewSendTimer();
    if (!USE_GL_RENDER || this.disposed || this.sessionId.length === 0 ||
        this.glAttachedSurfaceId.length === 0) {
      return;
    }
    this.viewSendAt = Date.now();
    const result = setViewTransform(this.sessionId, this.viewZoom, this.viewPanX, this.viewPanY);
    if (result !== 'OK' && result !== this.lastViewTransformError) {
      this.lastViewTransformError = result;
      hilog.warn(DOMAIN, TAG,
        'setViewTransform 失败 session=%{public}s result=%{public}s view=%{public}s',
        this.sessionId, result, this.viewStateText());
    }
  }

  /**
   * Reads renderStats again shortly after a transform or resize, so the
   * geometry used by input mapping catches up without waiting for the 250 ms
   * status poll (and a tap right after a pinch still lands on target).
   */
  private scheduleGeometryRefresh(delayMs: number): void {
    if (!USE_GL_RENDER || this.disposed) {
      return;
    }
    this.cancelGeometryRefresh();
    this.geometryRefreshTimer = setTimeout((): void => {
      this.geometryRefreshTimer = -1;
      if (this.disposed) {
        return;
      }
      this.pollRenderStats();
    }, delayMs);
  }

  /**
   * Drops the local zoom/pan and asks the native renderer for the contain fit.
   * Called when a session is (re)created/reconnected or a surface is attached:
   * the native renderer starts at 1/0 in those cases, so both sides must agree.
   */
  private resetViewTransform(reason: string): void {
    this.cancelViewSendTimer();
    this.gestureActive = false;
    this.gestureAnchorValid = false;
    this.gestureScale = 1;
    this.viewZoom = 1;
    this.viewPanX = 0;
    this.viewPanY = 0;
    this.clearStatsGeometry();
    // The next stats snapshot may still describe the transform before the
    // reset; do not adopt it back into the local state.
    this.viewSyncGuardUntil = Date.now() + VIEW_SYNC_GUARD_MS;
    if (!USE_GL_RENDER || this.sessionId.length === 0 ||
        this.glAttachedSurfaceId.length === 0) {
      return;
    }
    this.viewSendAt = Date.now();
    const result = setViewTransform(this.sessionId, 1, 0, 0);
    hilog.info(DOMAIN, TAG, '视图变换重置 reason=%{public}s session=%{public}s result=%{public}s',
      reason, this.sessionId, result);
    if (result !== 'OK') {
      this.lastViewTransformError = result;
      hilog.warn(DOMAIN, TAG, '重置视图变换失败 session=%{public}s result=%{public}s',
        this.sessionId, result);
    }
    this.scheduleGeometryRefresh(60);
  }

  /** Releases a button the first finger pressed, without a stray click. */
  private abortSingleFingerInput(): void {
    if (this.pressedMask === 0) {
      return;
    }
    this.pressedMask = 0;
    // Cancel the two-quick-taps double-click detection: this was a gesture.
    this.lastTapMs = 0;
    if (this.sessionId.length > 0 && this.lastRemoteX >= 0 && this.lastRemoteY >= 0) {
      hilog.debug(DOMAIN, TAG,
        '远端指针 source=abort mask=0 remote=%{public}d,%{public}d',
        this.lastRemoteX, this.lastRemoteY);
      sendPointer(this.sessionId, this.lastRemoteX, this.lastRemoteY, 0);
    }
  }

  // -------------------------------------------------------------------------
  // RDP 触控屏模式: fingers on the remote RDPEI touch channel.
  //
  // One finger is the remote touch, but its Down is first held for
  // TOUCH_INJECT_TAP_WINDOW_MS: a second finger (a local pinch) or a quick lift
  // inside that window resolves the touch locally, so a pinch never reaches the
  // remote as a complete click. Two fingers always belong to the local view
  // gesture exactly like in mouse mode; any finger already injected is
  // cancelled (phase 3) at its last remote point, not released as a tap.
  // -------------------------------------------------------------------------

  /**
   * True when ArkUI derived this TouchEvent from a pointer device instead of a
   * real contact on the screen. On the 2in1 one physical mouse action arrives
   * twice: as onMouse (the mouse path already forwarded it) and as a synthetic
   * TouchEvent whose source is the pointer. Only a real finger / pen may enter
   * the RDPEI channel — injecting the synthetic copy too would deliver every
   * mouse click a second time, as a touch click. The check keys on the event's
   * own source (SourceType / SourceTool), not on the 150 ms dedupe heuristic,
   * so a real finger that happens to land right after a mouse action is still
   * injected.
   */
  private isPointerDerivedTouch(event: TouchEvent): boolean {
    return event.source === SourceType.Mouse ||
      event.sourceTool === SourceTool.MOUSE ||
      event.sourceTool === SourceTool.TOUCHPAD ||
      event.sourceTool === SourceTool.JOYSTICK;
  }

  /**
   * Forwards every finger that changed in this event to the remote RDPEI
   * channel. changedTouches names the fingers of this transition (Down adds,
   * Move moves, Up/Cancel lifts); touches is only a fallback when a runtime
   * reports no changed list. No local press/long-press/double-click logic runs
   * here. A touch that a pointer device synthesized is not forwarded at all
   * (see isPointerDerivedTouch): the mouse path owns that action.
   */
  private forwardInjectTouch(event: TouchEvent): void {
    if (this.isPointerDerivedTouch(event)) {
      hilog.debug(DOMAIN, TAG,
        '触控屏模式忽略指针合成触摸 type=%{public}s source=%{public}d sourceTool=%{public}d',
        Remote.touchTypeName(event.type), event.source, event.sourceTool);
      return;
    }
    let phase = 1;
    if (event.type === TouchType.Down) {
      phase = 0;
    } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
      phase = 2;
    }
    let changed = event.changedTouches;
    if (changed.length === 0 && phase !== 2) {
      changed = event.touches;
    }
    for (let i = 0; i < changed.length; i++) {
      const touch = changed[i];
      // A Move or a Down that follows a cancelled sequence must not continue a
      // finger whose contact never existed remotely.
      if (this.touchLocalGestureIds.has(touch.id)) {
        if (phase === 2) {
          this.touchLocalGestureIds.delete(touch.id);
        }
        continue;
      }
      // The tap window: a Down is not sent yet. A Move only updates the held
      // point (nothing reaches the remote), an Up inside the window is a quick
      // tap (Down + Up), and a second finger cancels the held Down without
      // sending anything (see handOverInjectToLocalGesture).
      if (phase === 1 &&
          this.updatePendingInjectDown(touch.id, touch.x, touch.y)) {
        continue;
      }
      if (phase === 2 && this.touchPendingId === touch.id) {
        if (event.type === TouchType.Cancel) {
          this.cancelPendingInjectDown('cancel-touch');
        } else {
          this.flushPendingTap();
        }
        continue;
      }
      const point = this.mapToRemote(touch.x, touch.y);
      let rx = point[0];
      let ry = point[1];
      if (rx < 0 || ry < 0) {
        if (phase === 2) {
          // Never lose a release: use the last known-good remote point.
          rx = this.lastRemoteX;
          ry = this.lastRemoteY;
          if (rx >= 0 && ry >= 0) {
            this.touchInjectLastPos.set(touch.id, [rx, ry]);
            this.sendTouchPhase(phase, touch.id, rx, ry);
          }
        }
        // Down/Move outside the picture (letterbox): nothing to inject.
        continue;
      }
      if (phase === 0) {
        // Held for the tap window; the timer sends it when no second finger
        // arrived in time.
        this.startPendingInjectDown(touch.id, touch.x, touch.y);
        continue;
      }
      this.lastRemoteX = rx;
      this.lastRemoteY = ry;
      // Remember where this finger was last sent — the mode switch / a local
      // gesture cancels it there.
      this.touchInjectLastPos.set(touch.id, [rx, ry]);
      this.sendTouchPhase(phase, touch.id, rx, ry);
    }
    // A Cancel ends the whole sequence, so a held Down must not survive it.
    if (event.type === TouchType.Cancel) {
      this.cancelPendingInjectDown('cancel-touch');
    }
  }

  /**
   * Sends one phase for one finger and keeps the injected set in step. The
   * contact id is mapped here so every caller uses the same RDPEI externalId.
   */
  private sendTouchPhase(phase: number, rawId: number, x: number, y: number): void {
    if (!this.rdpTouchMode || this.sessionId.length === 0) {
      return;
    }
    const contact = this.touchContactId(rawId);
    const result = sendTouch(this.sessionId, phase, contact, x, y);
    if (result === 'NOT_READY' || result === 'UNSUPPORTED') {
      this.degradeRdpTouchMode(result);
      return;
    }
    if (result !== 'QUEUED' && result !== 'COALESCED') {
      hilog.warn(DOMAIN, TAG,
        '触摸注入失败 phase=%{public}d id=%{public}d result=%{public}s',
        phase, contact, result);
      return;
    }
    if (phase === 0) {
      this.noteInjectedFinger(rawId, true);
    } else if (phase === 2 || phase === 3) {
      this.noteInjectedFinger(rawId, false);
    }
  }

  /**
   * The native side reports the touch channel unavailable (dynamic channel not
   * established yet, or the session is not RDP): switch this window back to the
   * mouse-style path and say so once. The preference is not persisted — the
   * next window tries the channel again.
   */
  private degradeRdpTouchMode(result: string): void {
    if (!this.rdpTouchMode) {
      return;
    }
    this.cancelPendingInjectDown('channel-unavailable');
    this.rdpTouchMode = false;
    this.touchInjectedIds.clear();
    this.touchInjectLastPos.clear();
    this.touchLocalGestureIds.clear();
    hilog.warn(DOMAIN, TAG,
      '触控屏模式不可用（result=%{public}s），本窗口回退鼠标式触摸 session=%{public}s',
      result, this.sessionId);
    if (!this.touchUnavailableNotified) {
      this.touchUnavailableNotified = true;
      this.showCursorNotice('触控屏模式不可用，已切换为鼠标');
    }
  }

  /**
   * Starts the tap window of one finger. Its Down is not sent now: the finger
   * and its latest point are held, and the timer injects the Down once
   * TOUCH_INJECT_TAP_WINDOW_MS passed with no second finger
   * (handOverInjectToLocalGesture) and no Up (flushPendingTap) meanwhile.
   */
  private startPendingInjectDown(id: number, vpX: number, vpY: number): void {
    this.cancelPendingInjectDown('new-down');
    this.touchPendingId = id;
    this.touchPendingX = vpX;
    this.touchPendingY = vpY;
    this.touchPendingTimer = setTimeout((): void => {
      this.touchPendingTimer = -1;
      this.injectPendingDown();
    }, TOUCH_INJECT_TAP_WINDOW_MS);
  }

  /** A Move inside the window only moves the held point. */
  private updatePendingInjectDown(id: number, vpX: number, vpY: number): boolean {
    if (this.touchPendingId !== id) {
      return false;
    }
    this.touchPendingX = vpX;
    this.touchPendingY = vpY;
    return true;
  }

  /**
   * The window expired with the finger still down, so the held Down goes out
   * now, at the point the finger has reached, and the finger joins the injected
   * set.
   */
  private injectPendingDown(): void {
    const id = this.touchPendingId;
    if (id < 0) {
      return;
    }
    // The window injects only a finger that is still down. A second finger
    // cancelled the held Down earlier, so this is the "one finger, still
    // pressed" case; a swallowed Up or a Cancel without a change list must not
    // leave a pressed contact behind.
    if (this.disposed || !this.rdpTouchMode) {
      this.cancelPendingInjectDown('abort');
      return;
    }
    if (!this.touchFingerIds.has(id)) {
      this.cancelPendingInjectDown('not-down');
      return;
    }
    const vpX = this.touchPendingX;
    const vpY = this.touchPendingY;
    this.touchPendingId = -1;
    const point = this.mapToRemote(vpX, vpY);
    const rx = point[0];
    const ry = point[1];
    if (rx < 0 || ry < 0) {
      return;
    }
    this.lastRemoteX = rx;
    this.lastRemoteY = ry;
    this.touchInjectLastPos.set(id, [rx, ry]);
    this.sendTouchPhase(0, id, rx, ry);
  }

  /**
   * The held finger lifted inside the window, so this is a quick tap: Down and
   * Up go out immediately, in that order. They are separate calls (and the
   * FreeRDP patch makes every state transition its own frame), so the Up cannot
   * swallow the Down.
   */
  private flushPendingTap(): void {
    const id = this.touchPendingId;
    if (id < 0) {
      return;
    }
    const vpX = this.touchPendingX;
    const vpY = this.touchPendingY;
    this.touchPendingId = -1;
    if (this.touchPendingTimer >= 0) {
      clearTimeout(this.touchPendingTimer);
      this.touchPendingTimer = -1;
    }
    const point = this.mapToRemote(vpX, vpY);
    let rx = point[0];
    let ry = point[1];
    if (rx < 0 || ry < 0) {
      // Never lose a release: use the last known-good remote point.
      rx = this.lastRemoteX;
      ry = this.lastRemoteY;
    }
    if (rx < 0 || ry < 0) {
      return;
    }
    this.lastRemoteX = rx;
    this.lastRemoteY = ry;
    this.touchInjectLastPos.set(id, [rx, ry]);
    this.sendTouchPhase(0, id, rx, ry);
    // A Down that already degraded the mode must not be followed by an Up.
    if (this.rdpTouchMode) {
      this.sendTouchPhase(2, id, rx, ry);
    }
  }

  /** Drops the held Down of the window, sending nothing. */
  private cancelPendingInjectDown(outcome: string): void {
    const id = this.touchPendingId;
    if (id < 0) {
      return;
    }
    this.touchPendingId = -1;
    if (this.touchPendingTimer >= 0) {
      clearTimeout(this.touchPendingTimer);
      this.touchPendingTimer = -1;
    }
  }

  /**
   * A second finger landed, so this gesture belongs to the local view (pinch /
   * two-finger pan) exactly as in mouse mode. A Down still inside its tap
   * window is dropped here without sending anything — that is what keeps a
   * pinch from arriving as one complete click. Every finger already injected is
   * cancelled on the remote (TouchCancel at its last remote point, not
   * TouchEnd: this is not the user's lift), and every finger of the gesture is
   * excluded until all of them are up.
   */
  private handOverInjectToLocalGesture(event: TouchEvent): void {
    this.cancelPendingInjectDown('cancel-second-finger');
    this.releaseInjectedFingers();
    // A pending Down of a finger that was never injected belongs to this local
    // gesture too; it is simply dropped.
    const ids: number[] = [];
    for (let i = 0; i < event.touches.length; i++) {
      ids.push(event.touches[i].id);
    }
    for (let i = 0; i < event.changedTouches.length; i++) {
      const id = event.changedTouches[i].id;
      if (ids.indexOf(id) < 0) {
        ids.push(id);
      }
    }
    for (let i = 0; i < ids.length; i++) {
      this.touchLocalGestureIds.add(ids[i]);
    }
  }

  /**
   * TouchObject.id -> RDPEI externalId. The externalId is a label FreeRDP keeps
   * next to its own slot index, so 0 would be legal; the historical 1..254
   * range is kept (+1). Ids outside 0..253 wrap into that range.
   */
  private touchContactId(rawId: number): number {
    const normalized = rawId >= 0 && rawId <= 253 ? rawId :
      ((rawId % 254) + 254) % 254;
    return normalized + 1;
  }

  /** Adds/removes one finger of the injected set. */
  private noteInjectedFinger(id: number, down: boolean): void {
    if (down) {
      this.touchInjectedIds.add(id);
    } else {
      this.touchInjectedIds.delete(id);
      this.touchInjectLastPos.delete(id);
    }
  }

  /**
   * Cancels every finger that is still injected on the remote, then forgets
   * the set. Used when the mode switches off or a local gesture takes the touch
   * over: the remote must not keep a contact pressed that no later Up will
   * release.
   */
  private releaseInjectedFingers(): void {
    const ids: number[] = [];
    this.touchInjectedIds.forEach((id: number): void => {
      ids.push(id);
    });
    ids.sort((a: number, b: number): number => a - b);
    for (let i = 0; i < ids.length; i++) {
      const id = ids[i];
      const pos = this.touchInjectLastPos.get(id);
      if (pos === undefined) {
        continue;
      }
      this.sendTouchPhase(3, id, pos[0], pos[1]);
    }
    this.touchInjectedIds.clear();
    this.touchInjectLastPos.clear();
  }

  /** Drops excluded ids that are not down any more (see the onTouch caller). */
  private pruneLocalGestureIds(event: TouchEvent): void {
    if (this.touchLocalGestureIds.size === 0) {
      return;
    }
    const downIds: number[] = [];
    for (let i = 0; i < event.touches.length; i++) {
      downIds.push(event.touches[i].id);
    }
    const lifted: number[] = [];
    this.touchLocalGestureIds.forEach((id: number): void => {
      if (downIds.indexOf(id) < 0) {
        lifted.push(id);
      }
    });
    for (let i = 0; i < lifted.length; i++) {
      this.touchLocalGestureIds.delete(lifted[i]);
    }
  }

  // -------------------------------------------------------------------------
  // Touch press delay and three-finger block. The touch sequence is shared
  // with the two-finger view gestures: a press must not go out before it is
  // known that the touch is not a pinch, and three or more fingers must not
  // reach the remote at all.
  // -------------------------------------------------------------------------

  /**
   * Updates the set of fingers currently down and returns its size.
   * event.touches may be empty on Up/Cancel, so membership is tracked by the
   * stable TouchObject.id instead of a length: Down adds the changed fingers
   * (and re-syncs from touches, which lists every finger), Up removes the
   * changed ones and Cancel ends the whole sequence.
   */
  private updateTouchFingers(event: TouchEvent): number {
    const touches = event.touches;
    const changed = event.changedTouches;
    if (event.type === TouchType.Down) {
      // A second finger's Down reports both fingers in touches, so rebuilding
      // here also heals a missed Up.
      if (touches.length > 0) {
        this.touchFingerIds.clear();
        for (let i = 0; i < touches.length; i++) {
          this.touchFingerIds.add(touches[i].id);
        }
      }
      for (let i = 0; i < changed.length; i++) {
        this.touchFingerIds.add(changed[i].id);
      }
    } else if (event.type === TouchType.Up) {
      if (changed.length > 0) {
        // changedTouches names exactly the pointer that went up. touches may be
        // empty here, so the remaining fingers must come from this set only.
        for (let i = 0; i < changed.length; i++) {
          this.touchFingerIds.delete(changed[i].id);
        }
      } else if (touches.length > 0) {
        // No changed list: touches is the only evidence available.
        this.touchFingerIds.clear();
        for (let i = 0; i < touches.length; i++) {
          this.touchFingerIds.add(touches[i].id);
        }
      } else {
        this.touchFingerIds.clear();
      }
    } else if (event.type === TouchType.Cancel) {
      // A cancel ends every pointer of this sequence.
      this.touchFingerIds.clear();
    } else if (touches.length > 0) {
      // Move: touches is authoritative. Rebuilding keeps a missed Up from
      // leaving a phantom finger that would block single-finger input.
      this.touchFingerIds.clear();
      for (let i = 0; i < touches.length; i++) {
        this.touchFingerIds.add(touches[i].id);
      }
    }
    return this.touchFingerIds.size;
  }

  private static touchTypeName(type: TouchType): string {
    if (type === TouchType.Down) {
      return 'down';
    }
    if (type === TouchType.Up) {
      return 'up';
    }
    if (type === TouchType.Move) {
      return 'move';
    }
    return 'cancel';
  }

  /**
   * True when this TouchEvent is the synthetic touch PC derives from the last
   * real mouse action (the mouse path already forwarded that action). The
   * caller must have updated the finger count first: only a one-finger sequence
   * can be such a duplicate, two or more fingers never have a mouse
   * counterpart, and the three-finger block has to be entered from the finger
   * count on every device.
   */
  private isMouseDuplicateTouch(event: TouchEvent): boolean {
    if (this.lastMouseEventMs <= 0 || this.lastMouseX < 0 || this.lastMouseY < 0) {
      return false;
    }
    const elapsed = Date.now() - this.lastMouseEventMs;
    if (elapsed >= MOUSE_TOUCH_DEDUPE_MS) {
      return false;
    }
    let x = this.lastTouchX;
    let y = this.lastTouchY;
    if (event.touches.length > 0) {
      x = event.touches[0].x;
      y = event.touches[0].y;
    } else if (event.changedTouches.length > 0) {
      x = event.changedTouches[0].x;
      y = event.changedTouches[0].y;
    }
    if (x < 0 || y < 0) {
      return false;
    }
    const dx = x - this.lastMouseX;
    const dy = y - this.lastMouseY;
    if (dx * dx + dy * dy >= MOUSE_TOUCH_DEDUPE_VP * MOUSE_TOUCH_DEDUPE_VP) {
      return false;
    }
    hilog.debug(DOMAIN, TAG,
      '丢弃与鼠标重复的触摸 type=%{public}s x=%{public}d y=%{public}d mouse=%{public}d,%{public}d dtMs=%{public}d fingers=%{public}d',
      Remote.touchTypeName(event.type), Math.round(x), Math.round(y),
      Math.round(this.lastMouseX), Math.round(this.lastMouseY), elapsed,
      this.touchFingerIds.size);
    return true;
  }

  /**
   * Drops the pending single-finger press and its long-press timer. Logged
   * when a press was still waiting, so the debug trace says why a long press
   * did not become a right click.
   */
  private cancelLongPress(reason: string): void {
    if (this.longPressTimer >= 0) {
      clearTimeout(this.longPressTimer);
      this.longPressTimer = -1;
    }
    if (this.pressPending) {
      hilog.debug(DOMAIN, TAG,
        '长按取消 reason=%{public}s fingers=%{public}d blocked=%{public}s',
        reason, this.touchFingerIds.size, String(this.multiTouchBlocked));
    }
    this.pressPending = false;
  }

  /** Forgets every piece of single-finger press state, sending nothing. */
  private resetTouchPressState(): void {
    if (this.longPressTimer >= 0) {
      clearTimeout(this.longPressTimer);
      this.longPressTimer = -1;
    }
    this.pressPending = false;
    this.pressSent = false;
    this.longPressFired = false;
    this.touchDownX = -1;
    this.touchDownY = -1;
  }

  /** True when the finger travelled more than TAP_SLOP_VP from its Down point. */
  private exceedsTapSlop(): boolean {
    if (this.touchDownX < 0 || this.touchDownY < 0) {
      return false;
    }
    const dx = this.lastTouchX - this.touchDownX;
    const dy = this.lastTouchY - this.touchDownY;
    return dx * dx + dy * dy > TAP_SLOP_VP * TAP_SLOP_VP;
  }

  /**
   * The touch is a drag, not a tap or a long press: send the deferred left
   * press now. pointerDown() sends move + press, so the drag starts at the
   * current point with the left button already down.
   */
  private sendDeferredPress(): void {
    if (!this.pressPending) {
      return;
    }
    this.pressPending = false;
    if (this.longPressTimer >= 0) {
      clearTimeout(this.longPressTimer);
      this.longPressTimer = -1;
    }
    hilog.debug(DOMAIN, TAG,
      '长按取消 reason=move 转为左键拖拽 x=%{public}d y=%{public}d',
      this.lastTouchX, this.lastTouchY);
    this.pointerDown(this.lastTouchX, this.lastTouchY, 1);
    this.pressSent = this.pressedMask !== 0;
  }

  /**
   * Sends a right click: move to the point, press the right button, release.
   * The mask comes from Remote.buttonMask so RFB and RDP receive exactly the
   * same right-button bit as a mouse right click. Nothing else is sent for
   * this touch until the finger lifts.
   */
  private sendLongPressRightClick(): void {
    const rightMask = Remote.buttonMask(MouseButton.Right);
    this.longPressFired = true;
    this.pressPending = false;
    hilog.debug(DOMAIN, TAG,
      '长按触发右键单击 mask=%{public}d x=%{public}d y=%{public}d',
      rightMask, this.lastTouchX, this.lastTouchY);
    this.sendPointerReport(this.lastTouchX, this.lastTouchY, 0);
    this.sendPointerReport(this.lastTouchX, this.lastTouchY, rightMask);
    this.sendPointerReport(this.lastTouchX, this.lastTouchY, 0);
  }

  /**
   * Arms the single-finger long-press timer on Down. If exactly one finger is
   * still down, no second finger joined and the finger stayed inside the tap
   * slop when it expires, the touch becomes a right click; every other outcome
   * is resolved by the move/Up/cancel paths.
   */
  private armLongPress(): void {
    this.resetTouchPressState();
    this.pressPending = true;
    this.touchDownX = this.lastTouchX;
    this.touchDownY = this.lastTouchY;
    hilog.debug(DOMAIN, TAG, '触摸长按计时开始 x=%{public}d y=%{public}d',
      this.lastTouchX, this.lastTouchY);
    this.longPressTimer = setTimeout((): void => {
      this.longPressTimer = -1;
      if (!this.pressPending) {
        return;
      }
      // hasMouse is deliberately NOT a condition here: a real mouse event in
      // the past (or hovering) must no longer disable the touch path, otherwise
      // a touchscreen long press never becomes a right click on PC.
      if (this.disposed || this.multiTouchBlocked ||
          this.touchFingerIds.size !== 1) {
        this.pressPending = false;
        hilog.debug(DOMAIN, TAG,
          '长按到期未触发 fingers=%{public}d blocked=%{public}s',
          this.touchFingerIds.size, String(this.multiTouchBlocked));
        return;
      }
      if (this.exceedsTapSlop()) {
        // The timer can win the race against a Move that crossed the slop:
        // a drag must not turn into a right click.
        this.sendDeferredPress();
        return;
      }
      this.sendLongPressRightClick();
    }, LONG_PRESS_MS);
  }

  /**
   * Three or more fingers: freeze the view where it is and stay out of the
   * way. The live gesture is ended (final transform flushed, baseline
   * dropped), so the frozen zoom/pan become the base of the next two-finger
   * gesture and nothing jumps when the extra fingers lift. Pinch/pan callbacks
   * return immediately while this is set.
   */
  private enterMultiTouchBlock(): void {
    if (this.multiTouchBlocked) {
      return;
    }
    this.multiTouchBlocked = true;
    this.multiTouchActive = true;
    this.cancelLongPress('three-fingers');
    // The only remote event that can still go out here is releasing a button
    // the first finger already pressed while dragging. Leaving the button down
    // would be worse.
    this.abortSingleFingerInput();
    this.resetTouchPressState();
    this.endGesture();
    hilog.info(DOMAIN, TAG,
      '三指及以上手势屏蔽 session=%{public}s fingers=%{public}d view=%{public}s',
      this.sessionId, this.touchFingerIds.size, this.viewStateText());
  }

  /** Every finger is up again: leave the block, zoom/pan stay where they are. */
  private leaveMultiTouchBlock(): void {
    if (!this.multiTouchBlocked) {
      return;
    }
    this.multiTouchBlocked = false;
    this.multiTouchActive = false;
    hilog.info(DOMAIN, TAG, '三指及以上手势结束 session=%{public}s view=%{public}s',
      this.sessionId, this.viewStateText());
  }

  /**
   * Path-independent three-finger enforcement for the gesture callbacks. The
   * recognizers stay registered for two fingers and keep reporting while extra
   * fingers are down, so a pinch/pan callback is the place where the finger
   * count must be checked even when the touch path never ran (on PC a touch
   * that looks like the mouse duplicate is dropped, although two or more
   * fingers are never dropped). Returns true when this callback must return
   * without touching zoom/pan or sending anything.
   */
  private blockGestureOnExtraFingers(event: GestureEvent | undefined): boolean {
    if (!USE_GL_RENDER) {
      return false;
    }
    if (this.multiTouchBlocked) {
      return true;
    }
    let listed = 0;
    if (event !== undefined && event.fingerList !== undefined) {
      listed = event.fingerList.length;
    }
    // fingerList is the GestureEvent's own count; the touch ids are the
    // fallback (and cover callbacks that carry no event).
    const fingers = listed > 0 ? listed : this.touchFingerIds.size;
    if (fingers < MIN_BLOCKED_FINGERS) {
      return false;
    }
    hilog.debug(DOMAIN, TAG,
      '三指及以上屏蔽 reason=gesture-callback fingers=%{public}d listed=%{public}d view=%{public}s',
      fingers, listed, this.viewStateText());
    this.enterMultiTouchBlock();
    return true;
  }

  private beginGesture(): void {
    if (!USE_GL_RENDER || this.disposed || this.sessionId.length === 0) {
      return;
    }
    // A pinch/pan recognizer has started: this touch can no longer become a
    // single-finger click or long press, so drop the pending press and never
    // press for the rest of the gesture.
    this.cancelLongPress('pinch');
    if (this.gestureActive) {
      return;
    }
    const geom = this.computeViewGeometry(this.viewZoom, this.viewPanX, this.viewPanY);
    if (geom === undefined) {
      // No presented geometry yet: a two-finger gesture must not invent one.
      return;
    }
    this.gestureActive = true;
    this.multiTouchActive = true;
    this.gestureStartZoom = geom.zoom;
    this.gestureStartPanX = geom.panX;
    this.gestureStartPanY = geom.panY;
    this.gestureScale = 1;
    this.gesturePanRawX = 0;
    this.gesturePanRawY = 0;
    this.gesturePanBaseX = 0;
    this.gesturePanBaseY = 0;
    this.gestureAnchorValid = false;
    // The first of the two fingers may already have pressed a remote button:
    // release it before the view starts moving. Any long-press state is over.
    this.abortSingleFingerInput();
    this.resetTouchPressState();
    hilog.info(DOMAIN, TAG, '双指手势开始 session=%{public}s view=%{public}s',
      this.sessionId, this.viewStateText());
  }

  /**
   * Anchors the pinch: remembers the remote pixel under the pinch centre and
   * restarts the scale/pan measurement from the current transform.
   */
  private setPinchAnchor(centerX: number, centerY: number): void {
    if (!this.gestureActive) {
      return;
    }
    const geom = this.computeViewGeometry(this.viewZoom, this.viewPanX, this.viewPanY);
    if (geom === undefined || geom.scaleX <= 0 || geom.scaleY <= 0) {
      return;
    }
    const pxPerVpX = this.surfacePixelsPerVpX();
    const pxPerVpY = this.surfacePixelsPerVpY();
    if (pxPerVpX <= 0 || pxPerVpY <= 0) {
      return;
    }
    this.gestureCenterSurfX = centerX * pxPerVpX;
    this.gestureCenterSurfY = centerY * pxPerVpY;
    this.gestureAnchorRemoteX = (this.gestureCenterSurfX - geom.left) / geom.scaleX;
    this.gestureAnchorRemoteY = (this.gestureCenterSurfY - geom.top) / geom.scaleY;
    this.gestureAnchorValid = true;
    this.gestureStartZoom = geom.zoom;
    this.gestureStartPanX = geom.panX;
    this.gestureStartPanY = geom.panY;
    this.gestureScale = 1;
    // The two-finger pan offset is measured from here on, so a pinch that
    // starts after the drag already moved does not double-count that motion.
    this.gesturePanBaseX = this.gesturePanRawX;
    this.gesturePanBaseY = this.gesturePanRawY;
  }

  /** Recomputes zoom/pan from the current gesture state and schedules a send. */
  private applyGestureView(): void {
    if (!this.gestureActive || this.disposed) {
      return;
    }
    const zoom = this.clampViewZoom(this.gestureStartZoom * this.gestureScale);
    // Centred layout at this zoom: its left/top are the "pan 0" reference.
    const centred = this.computeViewGeometry(zoom, 0, 0);
    if (centred === undefined) {
      return;
    }
    const dx = (this.gesturePanRawX - this.gesturePanBaseX) * this.surfacePixelsPerVpX();
    const dy = (this.gesturePanRawY - this.gesturePanBaseY) * this.surfacePixelsPerVpY();
    let panX = this.gestureStartPanX + dx;
    let panY = this.gestureStartPanY + dy;
    if (this.gestureAnchorValid) {
      // Keep the remote pixel that was under the pinch centre under the same
      // surface point: left = centre - anchor * scale, converted to a pan
      // request relative to the centred layout. The gesture's two-finger drag
      // adds on top of that.
      const scaleX = centred.contentW / this.frameWidth;
      const scaleY = centred.contentH / this.frameHeight;
      panX = this.gestureCenterSurfX - this.gestureAnchorRemoteX * scaleX - centred.left + dx;
      panY = this.gestureCenterSurfY - this.gestureAnchorRemoteY * scaleY - centred.top + dy;
    }
    const geom = this.computeViewGeometry(zoom, panX, panY);
    if (geom === undefined) {
      return;
    }
    this.viewZoom = geom.zoom;
    this.viewPanX = geom.panX;
    this.viewPanY = geom.panY;
    this.scheduleViewTransform();
  }

  private endGesture(): void {
    if (!this.gestureActive) {
      return;
    }
    this.gestureActive = false;
    this.gestureAnchorValid = false;
    this.gestureScale = 1;
    this.gesturePanRawX = 0;
    this.gesturePanRawY = 0;
    if (!USE_GL_RENDER || this.disposed) {
      return;
    }
    // Send the final transform now, then read the presented geometry back so a
    // tap immediately after the gesture maps against what is on screen.
    this.flushViewTransform();
    this.scheduleGeometryRefresh(80);
    hilog.info(DOMAIN, TAG, '双指手势结束 session=%{public}s view=%{public}s',
      this.sessionId, this.viewStateText());
  }

  private onPinchStart(event: GestureEvent): void {
    // Three or more fingers are the system's: no transform, no pointer event.
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (!USE_GL_RENDER || this.multiTouchBlocked) {
      return;
    }
    this.beginGesture();
    this.setPinchAnchor(event.pinchCenterX, event.pinchCenterY);
  }

  private onPinchUpdate(event: GestureEvent): void {
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (!USE_GL_RENDER || this.disposed || this.multiTouchBlocked) {
      return;
    }
    this.beginGesture();
    if (!this.gestureActive) {
      return;
    }
    if (!this.gestureAnchorValid) {
      this.setPinchAnchor(event.pinchCenterX, event.pinchCenterY);
    }
    this.gestureScale = event.scale > 0 ? event.scale : 1;
    this.applyGestureView();
  }

  private onPinchEnd(event: GestureEvent): void {
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (this.multiTouchBlocked) {
      return;
    }
    this.endGesture();
  }

  private onTwoFingerPanStart(event: GestureEvent): void {
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (!USE_GL_RENDER || this.multiTouchBlocked) {
      return;
    }
    this.beginGesture();
    if (!this.gestureActive) {
      return;
    }
    this.gesturePanRawX = event.offsetX;
    this.gesturePanRawY = event.offsetY;
    this.gesturePanBaseX = event.offsetX;
    this.gesturePanBaseY = event.offsetY;
  }

  private onTwoFingerPanUpdate(event: GestureEvent): void {
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (!USE_GL_RENDER || this.disposed || this.multiTouchBlocked) {
      return;
    }
    this.beginGesture();
    if (!this.gestureActive) {
      return;
    }
    this.gesturePanRawX = event.offsetX;
    this.gesturePanRawY = event.offsetY;
    this.applyGestureView();
  }

  private onTwoFingerPanEnd(event: GestureEvent): void {
    if (this.blockGestureOnExtraFingers(event)) {
      return;
    }
    if (this.multiTouchBlocked) {
      return;
    }
    this.endGesture();
  }

  /**
   * Window/surface size changed (rotation, window resize). The native renderer
   * re-clamps the pan against the new surface size while drawing; re-sending
   * the transform triggers that redraw, and the following stats read adopts
   * the re-clamped pan.
   */
  private handleViewResize(): void {
    if (!USE_GL_RENDER || this.disposed) {
      return;
    }
    if (this.gestureActive) {
      this.endGesture();
    }
    this.scheduleViewTransform();
    this.scheduleGeometryRefresh(100);
  }

  private static buttonMask(button: MouseButton): number {
    if (button === MouseButton.Right) {
      return 4;
    }
    if (button === MouseButton.Middle) {
      return 2;
    }
    return 1;
  }

  private pointerDown(x: number, y: number, mask: number): void {
    // One physical click on PC can arrive twice: onMouse plus a synthetic
    // TouchEvent. Forwarding both turned a single click into a double click, so
    // ignore a press while another button is already being held.
    if (this.pressedMask !== 0) {
      return;
    }
    this.pressedMask = mask;
    // Move first: the working desktop path sends move, press, release; sending
    // the press without moving the pointer can be ignored by the server.
    this.sendPointerReport(x, y, 0);
    this.sendPointerReport(x, y, mask);
  }

  private pointerUp(x: number, y: number, fromTouch: boolean): void {
    if (this.pressedMask === 0) {
      return;
    }
    this.pressedMask = 0;
    // Release with the last known-good remote coordinates: the physical point
    // may be outside the picture (letterbox) by now, and dropping the release
    // would leave the button pressed on the server forever.
    const point = this.mapToRemote(x, y);
    let rx = point[0];
    let ry = point[1];
    if (rx < 0 || ry < 0) {
      rx = this.lastRemoteX;
      ry = this.lastRemoteY;
    }
    if (rx >= 0 && ry >= 0) {
      this.lastRemoteX = rx;
      this.lastRemoteY = ry;
      hilog.debug(DOMAIN, TAG,
        '远端指针 source=release mask=0 remote=%{public}d,%{public}d',
        rx, ry);
      sendPointer(this.sessionId, rx, ry, 0);
    }
    // Touch screens have no double-click gesture: two quick taps at the same
    // spot become a real double click. A mouse already sends its own.
    const now = Date.now();
    const near = Math.abs(x - this.lastTapX) < 24 && Math.abs(y - this.lastTapY) < 24;
    if (fromTouch && now - this.lastTapMs < 400 && near && rx >= 0 && ry >= 0) {
      hilog.debug(DOMAIN, TAG,
        '远端指针 source=doubleclick mask=1,0 remote=%{public}d,%{public}d', rx, ry);
      sendPointer(this.sessionId, rx, ry, 1);
      sendPointer(this.sessionId, rx, ry, 0);
      this.lastTapMs = 0;
      return;
    }
    this.lastTapMs = now;
    this.lastTapX = x;
    this.lastTapY = y;
  }

  /**
   * Remembers where the last remote tap landed, in remote_area-local px, and
   * when. Opening the soft keyboard uses it to bring that point above the
   * keyboard; an old tap (KEYBOARD_SHIFT_TAP_WINDOW_MS) no longer counts.
   */
  private recordRemoteTap(localY: number): void {
    if (localY < 0) {
      return;
    }
    this.lastRemoteTapLocalYPx = this.getUIContext().vp2px(localY);
    this.lastRemoteTapAtMs = Date.now();
  }

  // Maps a view point (vp) to remote pixels; returns -1,-1 when outside the
  // picture. GL mode maps through the geometry the native renderer reported for
  // the frame on screen (contentLeft/contentTop/contentScale*), converted from
  // vp to surface pixels first, so clicks stay exact at any zoom/pan. Only when
  // no snapshot exists (first frame) does it fall back to the old contain
  // formula in vp.
  private mapToRemote(x: number, y: number): number[] {
    const geometry = this.pictureGeometry();
    return geometry === undefined ? [-1, -1] : remotePointInPicture(x, y, geometry);
  }

  /**
   * Presented picture rectangle in vp, from the same renderStats() geometry the
   * native renderer drew with (or the contain fit before the first snapshot).
   * undefined when there is nothing to show (no frame / no layout).
   */
  private pictureGeometry(): PictureGeometry | undefined {
    if (this.frameWidth <= 0 || this.frameHeight <= 0 ||
        this.viewWidth <= 0 || this.viewHeight <= 0) {
      return undefined;
    }
    if (USE_GL_RENDER && this.statsGeometryValid) {
      const pxPerVpX = this.surfacePixelsPerVpX();
      const pxPerVpY = this.surfacePixelsPerVpY();
      if (pxPerVpX > 0 && pxPerVpY > 0 && this.statsContentScale > 0 &&
          this.statsContentScaleY > 0 && this.statsContentW > 0 &&
          this.statsContentH > 0) {
        return {
          left: this.statsContentLeft / pxPerVpX,
          top: this.statsContentTop / pxPerVpY,
          width: this.statsContentW / pxPerVpX,
          height: this.statsContentH / pxPerVpY,
          frameWidth: this.frameWidth,
          frameHeight: this.frameHeight
        };
      }
    }
    return containGeometry(this.frameWidth, this.frameHeight,
      this.viewWidth, this.viewHeight);
  }

  /**
   * Applies the pointer rule: hide the system pointer (and show the locally
   * drawn remote cursor) ONLY while the pointer is on the presented picture.
   * Over the black bars, while connecting / waiting for the first frame, and
   * whenever the picture rectangle is unknown, the normal system pointer stays
   * visible. Called on pointer movement and on every geometry change (window
   * resize, stream resolution/zoom change, fullscreen enter/exit); it only
   * toggles the cursor attribute, never rebuilds a component.
   *
   * `force` re-issues the system-pointer call even when this page's cached state
   * already matches: setPointerVisible() is process-global and another session
   * window may have left it hidden, so entering this page must re-assert it.
   */
  private refreshCursorVisibility(force: boolean = false): void {
    if (this.disposed) {
      return;
    }
    const geometry = this.pictureGeometry();
    const onPicture = this.canvasShown && geometry !== undefined &&
      this.pointerOverPicture && this.viewPointerX >= 0 && this.viewPointerY >= 0 &&
      pointInPicture(this.viewPointerX, this.viewPointerY, geometry);
    // 本地光标 switch (Sunshine): this client shows its own pointer as the
    // cursor, so the system pointer stays visible over the picture too. The
    // 远端光标 switch is independent and only affects what the host draws.
    // The expression stays as-is on a phone/tablet: the recorded preference is
    // still honoured, but with no system pointer there the rule has no effect.
    const localCursorMode = this.sunshineProtocol && this.sunshineLocalCursor;
    const hideSystemPointer = hidesSystemPointer(onPicture, localCursorMode);
    // The locally drawn remote cursor is the opposite of the system pointer: it
    // shows only when the system pointer is hidden.
    if (this.cursorOverlayHidden !== !hideSystemPointer) {
      this.cursorOverlayHidden = !hideSystemPointer;
    }
    if (force || this.hostPointerVisible !== !hideSystemPointer) {
      this.hostPointerVisible = !hideSystemPointer;
      this.setHostCursorVisible(!hideSystemPointer);
    }
  }

  // The UIContext FocusController transfers synchronously, which is what a
  // click handler needs.
  private requestViewFocus(): void {
    // The soft keyboard anchor owns the focus from attach() until detach(): the
    // IME client is bound to this page's focused node, so moving the focus back
    // to remote_area here (a picture touch, a window status change, page show)
    // would detach or break the IME session and drop the keyboard. The picture
    // still receives every pointer event — focus and hit testing are separate.
    if (this.softKeyboardOpen) {
      return;
    }
    try {
      this.getUIContext().getFocusController().activate(true);
      this.getUIContext().getFocusController().requestFocus('remote_area');
      this.getUIContext().getFocusController().requestFocus('page_root');
    } catch (error) {
      // Focus transfer is best effort: if it fails, keys simply may not arrive.
    }
  }

  private forwardWheel(event: AxisEvent): void {
    if (event.action !== AxisAction.UPDATE && event.action !== AxisAction.END) {
      return;
    }
    const vertical = event.getVerticalAxisValue();
    if (vertical === 0 || !this.canvasShown) {
      return;
    }
    const point = this.mapToRemote(this.viewPointerX, this.viewPointerY);
    if (point[0] < 0 || point[1] < 0) {
      return;
    }
    const mask = vertical > 0 ? 16 : 8;
    sendPointer(this.sessionId, point[0], point[1], mask);
    sendPointer(this.sessionId, point[0], point[1], 0);
  }

  private sendPointerReport(x: number, y: number, mask: number): void {
    const point = this.mapToRemote(x, y);
    if (point[0] < 0 || point[1] < 0) {
      return;
    }
    this.lastRemoteX = point[0];
    this.lastRemoteY = point[1];
    hilog.debug(DOMAIN, TAG,
      '远端指针 source=report mask=%{public}d remote=%{public}d,%{public}d',
      mask, point[0], point[1]);
    sendPointer(this.sessionId, point[0], point[1], mask);
  }

  private sendPointerAt(x: number, y: number, mask: number): void {
    const point = this.mapToRemote(x, y);
    if (point[0] >= 0 && point[1] >= 0) {
      this.lastRemoteX = point[0];
      this.lastRemoteY = point[1];
      sendPointer(this.sessionId, point[0], point[1], mask);
      return;
    }
    // Dragged outside the picture (letterbox): keep sending at the last valid
    // point while a button is held, so the release still ends the drag inside
    // the remote desktop.
    if (mask !== 0 && this.lastRemoteX >= 0 && this.lastRemoteY >= 0) {
      sendPointer(this.sessionId, this.lastRemoteX, this.lastRemoteY, mask);
    }
  }

  // --- Raw gamepad probe ----------------------------------------------------
  // Registered on the page root container (the focused node: the real-device
  // dump shows focus sits on page_root, not on the XComponent Stack). The probe
  // only logs and consumes controller keys; it never forwards anything, so it
  // is not a second keyboard forwarding path.

  /** The probe only runs for a connected Sunshine session, as this round's spec. */
  private gamepadProbeActive(): boolean {
    return GAMEPAD_PROBE_ENABLED && this.sunshineProtocol &&
      this.lastState === SESSION_STATE_CONNECTED;
  }

  /**
   * Rate limiter for probe lines: one (prefix, code, type) group logs at most 10
   * lines per second; further repetitions are counted and reported as one
   * summary line when the next second starts. Returns true when this line may be
   * logged now.
   */
  private probeAllow(prefix: string, code: number, type: number): boolean {
    const key = prefix + '|' + code + '|' + type;
    const now = Date.now();
    let window = this.probeWindows.get(key);
    if (window === undefined) {
      const created: ProbeWindow = { startMs: now, lines: 0, suppressed: 0 };
      this.probeWindows.set(key, created);
      window = created;
    }
    if (now - window.startMs >= 1000) {
      if (window.suppressed > 0) {
        logLine(GAMEPAD_PROBE_TAG,
          `${prefix} summary code=${code} type=${type} suppressed=${window.suppressed}`);
      }
      window.startMs = now;
      window.lines = 0;
      window.suppressed = 0;
    }
    window.lines += 1;
    if (window.lines <= 10) {
      return true;
    }
    window.suppressed += 1;
    return false;
  }

  /** Applies one gamepad key event to the raw state (10167 maps to nothing). */
  private applyGamepadKeyEvent(event: KeyEvent): void {
    const next = applyGamepadKey(this.gamepadRaw, event.keyCode,
      event.type === KeyType.Down);
    if (next === this.gamepadRaw) {
      return;
    }
    this.gamepadRaw = next;
    this.ensureGamepadSendTimer();
  }

  /**
   * Applies every axis of one FocusAxisEvent to the raw state. Returns true when
   * an axis changed the state; axes the mapping ignores leave the same object.
   */
  private applyGamepadAxisEvent(event: FocusAxisEvent): boolean {
    const before = this.gamepadRaw;
    event.axisMap.forEach((value: number, axis: AxisModel): void => {
      this.gamepadRaw = applyGamepadAxis(this.gamepadRaw, Number(axis), value);
    });
    this.ensureGamepadSendTimer();
    return this.gamepadRaw !== before;
  }

  /**
   * 16 ms coalescing ticker: events only update the raw state; each tick sends
   * the derived snapshot when it differs from the last one sent (dedupe).
   */
  private ensureGamepadSendTimer(): void {
    if (this.gamepadSendTimer >= 0) {
      return;
    }
    this.gamepadSendTimer = setInterval((): void => {
      if (!this.gamepadProbeActive()) {
        this.releaseGamepadInputs('not-active');
        return;
      }
      const out = gamepadOutOf(this.gamepadRaw);
      if (this.gamepadLastSent !== undefined && sameGamepadOut(out, this.gamepadLastSent)) {
        return;
      }
      if (sendGamepadState(this.sessionId, out.buttons, out.lt, out.rt,
        out.lx, out.ly, out.rx, out.ry)) {
        this.gamepadLastSent = out;
      }
    }, 16);
  }

  /**
   * Stops the ticker and clears the local controller state. When the stream is
   * still running (focus loss / page hide / key cancel) the virtual pad is
   * kept and only a neutral (all buttons up) state is sent: declaring the pad
   * removed would make the next gamepad event a fresh arrival, and Sunshine
   * 2026.914 runs a ~5 s permission query on every arrival on its single input
   * thread, stalling all queued keyboard / mouse input (upstream
   * Sunshine#5759). This goes through the native `releaseGamepadButtons`, which
   * decides by its own arrival flag: before arrival it sends nothing at all, so
   * no arrival packet can be triggered here. Every other release (disconnect /
   * teardown / leaving the connected state / generation change / page destroy)
   * still declares the pad removed. The next gamepad event re-establishes the
   * state either way.
   */
  private releaseGamepadInputs(reason: string): void {
    if (this.gamepadSendTimer >= 0) {
      clearInterval(this.gamepadSendTimer);
      this.gamepadSendTimer = -1;
    }
    this.gamepadRaw = emptyGamepadRaw();
    this.gamepadLastSent = undefined;
    if (this.sessionId.length === 0) {
      return;
    }
    if (keepsGamepadOnRelease(reason)) {
      const ok = releaseGamepadButtons(this.sessionId);
      hilog.info(DOMAIN, TAG,
        'gamepad neutral session=%{public}s reason=%{public}s ok=%{public}d',
        this.sessionId, reason, ok ? 1 : 0);
      return;
    }
    releaseGamepad(this.sessionId);
    hilog.info(DOMAIN, TAG, 'gamepad released session=%{public}s reason=%{public}s',
      this.sessionId, reason);
  }

  /**
   * Unconditional preIme entry record: no session / connection gate, so the very
   * first line of the key callback always leaves a line when the callback runs.
   * The other probes stay gated to Sunshine + connected.
   */
  private logGamepadPreImeEntry(event: KeyEvent): void {
    if (!this.probeAllow('preIme', event.keyCode, event.type)) {
      return;
    }
    // KeyEvent has no BaseEvent.source; keySource (Unknown/Keyboard) is its
    // equivalent and intentionCode covers the rest.
    logLine(GAMEPAD_PROBE_TAG,
      `preIme code=${event.keyCode} text=${event.keyText} type=${event.type} ` +
      `dev=${event.deviceId} keySrc=${event.keySource} intent=${event.intentionCode}`);
  }

  /** Full key record for the onKeyEvent path. */
  private logGamepadKey(event: KeyEvent, prefix: string): void {
    if (!this.gamepadProbeActive()) {
      return;
    }
    if (!this.probeAllow(prefix, event.keyCode, event.type)) {
      return;
    }
    // KeyEvent has no BaseEvent.source; keySource (Unknown/Keyboard) is its
    // equivalent and intentionCode covers the rest.
    logLine(GAMEPAD_PROBE_TAG,
      `${prefix} code=${event.keyCode} text=${event.keyText} type=${event.type} ` +
      `dev=${event.deviceId} keySrc=${event.keySource} intent=${event.intentionCode}`);
  }

  /** Mouse press / release only; moves are deliberately not logged. */
  private logGamepadMouse(event: MouseEvent): void {
    if (!this.gamepadProbeActive()) {
      return;
    }
    if (event.action !== MouseAction.Press && event.action !== MouseAction.Release) {
      return;
    }
    if (!this.probeAllow('mouse', event.button, event.action)) {
      return;
    }
    logLine(GAMEPAD_PROBE_TAG,
      `mouse button=${event.button} action=${event.action} dev=${event.deviceId} ` +
      `src=${event.source}`);
  }

  /** Touch press / release and touch hover enter / exit; moves are not logged. */
  private logGamepadTouch(event: TouchEvent): void {
    if (!this.gamepadProbeActive()) {
      return;
    }
    if (event.type !== TouchType.Down && event.type !== TouchType.Up &&
        event.type !== TouchType.Cancel && event.type !== TouchType.HOVER_ENTER &&
        event.type !== TouchType.HOVER_EXIT) {
      return;
    }
    if (!this.probeAllow('hover', event.type, 0)) {
      return;
    }
    logLine(GAMEPAD_PROBE_TAG,
      `hover touch type=${event.type} dev=${event.deviceId} src=${event.source}`);
  }

  /** Hover enter / leave from the onHover path (no hover move is logged). */
  private logGamepadHover(isHover: boolean, event: HoverEvent): void {
    if (!this.gamepadProbeActive() || event === undefined) {
      return;
    }
    if (!this.probeAllow('hover', isHover ? 1 : 0, 0)) {
      return;
    }
    logLine(GAMEPAD_PROBE_TAG,
      `hover enter=${isHover ? 1 : 0} dev=${event.deviceId} src=${event.source}`);
  }

  /**
   * onKeyEvent probe: logs keyCode / keyText / Down-Up / deviceId / intention and
   * consumes every controller key code or a key from a device already identified
   * as a gamepad. Only a controller-only key code (2301..2315 or 10167) identifies
   * an unknown device; the shared D-pad codes 2012..2015 do not, because a
   * physical keyboard's arrow keys use them too. Keyboard keys return false and
   * keep the existing key path. A marked device that emits a mapped keyboard key
   * outside the controller codes is unmarked (self-healing for a reused
   * deviceId) and that key returns false without being consumed.
   */
  private handleGamepadProbeKey(event: KeyEvent): boolean {
    if (!this.gamepadProbeActive()) {
      return false;
    }
    // Full record first (prefix onKey), then the gamepad passthrough.
    this.logGamepadKey(event, 'onKey');
    const fromKnownGamepad = this.gamepadDeviceIds.indexOf(event.deviceId) >= 0;
    const padKey = isGamepadKeyCode(event.keyCode);
    if (shouldUnmarkGamepadDevice(event.keyCode, fromKnownGamepad,
        KEYCODE_KEYSYM.get(event.keyCode) !== undefined)) {
      // The key is a keyboard key from a device marked as a gamepad: a reused
      // deviceId (unplugged controller, another device on the same port). Drop
      // the mark so the following keys from it take the keyboard path.
      const knownIndex = this.gamepadDeviceIds.indexOf(event.deviceId);
      if (knownIndex >= 0) {
        this.gamepadDeviceIds.splice(knownIndex, 1);
      }
      logLine(GAMEPAD_PROBE_TAG,
        `unmark code=${event.keyCode} dev=${event.deviceId}: ` +
        'keyboard key from a device marked as a gamepad, mark removed');
      return false;
    }
    if (isGamepadIdentifyKey(event.keyCode) && !fromKnownGamepad) {
      this.gamepadDeviceIds.push(event.deviceId);
    }
    if (padKey || fromKnownGamepad) {
      // 2301..2315, 2012..2015 and 10167 are consumed once the device is known:
      // never forwarded as a keyboard key and never allowed to move the UI focus.
      this.applyGamepadKeyEvent(event);
      return true;
    }
    return false;
  }

  /**
   * onFocusAxisEvent probe: logs each axis value, skipping a value unchanged since
   * the previous event for that axis. At most 60 lines per second; further lines
   * are counted and reported as one summary line when the next second starts.
   * An axis that changes the gamepad state identifies its device as a gamepad;
   * axes the mapping ignores (e.g. scroll) do not, since a keyboard and mouse can
   * share one wireless receiver.
   */
  private handleGamepadAxisProbe(event: FocusAxisEvent): void {
    if (!this.gamepadProbeActive()) {
      return;
    }
    // Feed the passthrough state first, then consume the event so it cannot
    // also drive focus / scrolling, and keep the rate-limited raw log.
    const changed = this.applyGamepadAxisEvent(event);
    const deviceId = event.deviceId;
    if (changed && deviceId !== undefined &&
        this.gamepadDeviceIds.indexOf(deviceId) < 0) {
      this.gamepadDeviceIds.push(deviceId);
    }
    // FocusAxisEvent.stopPropagation 是 ArkUI.Full 成员，phone/tablet/2in1 都可调用；
    // SDK 26 syscap 白名单按同名同签名命中 CrownEvent 的条目而误报，按官方注释方式抑制。
    // @SuppressWarnings syscap
    event.stopPropagation();
    const now = Date.now();
    if (this.axisWindowStartMs === 0 || now - this.axisWindowStartMs >= 1000) {
      if (this.axisWindowSuppressed > 0) {
        logLine(GAMEPAD_PROBE_TAG,
          `axis summary: ${this.axisWindowSuppressed} lines suppressed in the previous second`);
      }
      this.axisWindowStartMs = now;
      this.axisWindowLines = 0;
      this.axisWindowSuppressed = 0;
    }
    event.axisMap.forEach((value: number, axis: AxisModel): void => {
      const previous = this.axisLastValues.get(Number(axis));
      if (previous !== undefined && previous === value) {
        return;
      }
      this.axisLastValues.set(Number(axis), value);
      if (this.axisWindowLines < 60) {
        this.axisWindowLines += 1;
        logLine(GAMEPAD_PROBE_TAG,
          `axis=${axis} value=${value} dev=${event.deviceId}`);
      } else {
        this.axisWindowSuppressed += 1;
      }
    });
  }

  // -------------------------------------------------------------------------
  // System soft keyboard (IME client).
  //
  // A phone / tablet has no physical keyboard, so the 键盘 menu entry makes the
  // system input method this page's editor. The page renders no editable
  // component at all: it becomes an IME CLIENT through @kit.IMEKit (API 26, no
  // permission needed), the same contract a custom edit box uses —
  //   1) a focusable, invisible, full-size anchor (id 'ime_anchor') takes the
  //      focus, because attach() needs a focused client window;
  //   2) the controller attaches with a plain TEXT config — that attach is what
  //      shows the keyboard — and subscribes its events once it has resolved
  //      (this platform rejects on() while the client is not attached);
  //   3) everything the IME commits becomes remote input: text through
  //      sendText() (the native side does the per-protocol splitting), deletions
  //      and Enter through ordinary keysym press/release pairs;
  //   4) the keyboard hiding (its own 收起 key, or the back gesture) detaches the
  //      client and gives the focus back to the picture.
  // A committed string is NEVER rendered, echoed or logged: it may be a
  // password. Only a length and the native reply are ever diagnostic-visible.
  // -------------------------------------------------------------------------

  private toggleSoftKeyboard(): void {
    if (this.softKeyboardOpen) {
      this.closeSoftKeyboard();
      return;
    }
    this.showSoftKeyboard();
  }

  /**
   * 键盘 menu action: attach the system input method and show the keyboard.
   * Only a connected session can take the input; anywhere else the keyboard
   * would just cover the page, so the user gets a notice instead.
   */
  private showSoftKeyboard(): void {
    if (this.disposed) {
      return;
    }
    if (!this.keyForwardingActive()) {
      this.showCursorNotice('未连接，无法打开键盘');
      return;
    }
    if (this.softKeyboardOpen || this.imeController !== undefined) {
      return;
    }
    // Focus FIRST: attach() requires the client window to be focused, and the
    // anchor must keep that focus for the whole IME session (requestViewFocus()
    // returns early and remote_area stops taking focus on touch while
    // softKeyboardOpen is true).
    if (!this.focusImeAnchor()) {
      hilog.warn(DOMAIN, TAG,
        '软键盘启动失败：输入法锚点未获焦 session=%{public}s', this.sessionId);
      this.showCursorNotice('软键盘启动失败');
      return;
    }
    let controller: inputMethod.InputMethodController | undefined = undefined;
    try {
      controller = inputMethod.getController();
    } catch (error) {
      hilog.warn(DOMAIN, TAG,
        '软键盘启动失败：获取输入法控制器异常：%{public}s session=%{public}s',
        String(error), this.sessionId);
      this.showCursorNotice('软键盘启动失败');
      return;
    }
    const client: inputMethod.InputMethodController = controller;
    this.imeController = client;
    // Set before the (async) attach resolves: the focus rules must already be in
    // force, and a rejection resets it below.
    this.softKeyboardOpen = true;
    const config: inputMethod.TextConfig = {
      inputAttribute: {
        textInputType: inputMethod.TextInputType.TEXT,
        enterKeyType: inputMethod.EnterKeyType.DONE
      }
    };
    client.attach(true, config).then((): void => {
      // Closed while attach() was in flight (back key, page teardown): detach()
      // already ran, so there is nothing left to subscribe on.
      if (this.imeController !== client) {
        return;
      }
      // Subscribe only AFTER attach() has resolved. The client is not attached
      // for the whole attach call, and every on() issued before it is rejected
      // with 12800009 "input method client detached. need to be attached
      // first!" — and one rejection used to skip the remaining subscriptions,
      // which left the IME silent (no commit ever reached the page). Nothing
      // can be typed before this attach has shown the keyboard, so subscribing
      // here loses no commit.
      if (!this.subscribeIme(client)) {
        // The client IS attached now: closeSoftKeyboard() detaches it, which is
        // also what drops the subscriptions that did register.
        this.closeSoftKeyboard();
        this.showCursorNotice('软键盘启动失败');
        return;
      }
      hilog.info(DOMAIN, TAG, '软键盘已弹出 session=%{public}s', this.sessionId);
    }).catch((error: Error): void => {
      // Unsubscribe + detach + drop the state + give the focus back:
      // closeSoftKeyboard() is the one place that does that, and it is idempotent.
      this.closeSoftKeyboard();
      hilog.warn(DOMAIN, TAG,
        '软键盘启动失败：attach 异常：%{public}s session=%{public}s',
        String(error), this.sessionId);
      this.showCursorNotice('软键盘启动失败');
    });
  }

  /**
   * Puts the focus on the invisible IME anchor. FocusController.requestFocus()
   * returns void (no verdict) and a throw is the only failure observable here;
   * whether the anchor really holds the focus is proven by attach().
   */
  private focusImeAnchor(): boolean {
    try {
      const focus = this.getUIContext().getFocusController();
      focus.activate(true);
      focus.requestFocus('ime_anchor');
      return true;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '输入法锚点获焦失败：%{public}s', String(error));
      return false;
    }
  }

  /**
   * Subscribes the IME events this page uses. It is called AFTER attach() has
   * resolved (see showSoftKeyboard()): a subscription before that point is
   * rejected on this platform with 12800009 "input method client detached",
   * and one rejection skips the subscriptions after it. Returns false if the
   * platform rejected a subscription; the caller then closes the keyboard.
   * Signatures are the SDK's (@ohos.inputMethod.d.ts, InputMethodController):
   * insertText(text: string), deleteLeft / deleteRight(length: number),
   * sendFunctionKey(functionKey: FunctionKey), sendKeyboardStatus(status:
   * KeyboardStatus). selectByRange / selectByMovement / moveCursor /
   * handleExtendAction and the preview-text events are deliberately NOT
   * subscribed: this page has no text box to select, move in or preview.
   */
  private subscribeIme(controller: inputMethod.InputMethodController): boolean {
    try {
      controller.on('insertText', (text: string): void => {
        this.sendTextSequence(text);
      });
      controller.on('deleteLeft', (length: number): void => {
        this.sendImeDelete(IME_KEYSYM_BACKSPACE, length);
      });
      controller.on('deleteRight', (length: number): void => {
        this.sendImeDelete(IME_KEYSYM_DELETE, length);
      });
      controller.on('sendFunctionKey', (_functionKey: inputMethod.FunctionKey): void => {
        // TextConfig asks for EnterKeyType.DONE, i.e. every function key is an
        // enter-type key; the remote gets a real Enter.
        this.sendSyntheticKey(IME_KEYSYM_RETURN);
      });
      controller.on('sendKeyboardStatus', (status: inputMethod.KeyboardStatus): void => {
        this.onImeKeyboardStatus(status);
      });
      return true;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, '订阅输入法事件失败：%{public}s', String(error));
      return false;
    }
  }

  /**
   * Unsubscribes by event type only: this page owns this controller instance, so
   * there is no other subscriber whose callback must be preserved.
   */
  private unsubscribeIme(controller: inputMethod.InputMethodController): void {
    try {
      controller.off('insertText');
      controller.off('deleteLeft');
      controller.off('deleteRight');
      controller.off('sendFunctionKey');
      controller.off('sendKeyboardStatus');
    } catch (error) {
      // 12800009 (client already detached) lands here; detach() then drops the
      // callbacks together with the session.
      hilog.warn(DOMAIN, TAG, '退订输入法事件失败：%{public}s', String(error));
    }
  }

  /** setTimeout as a Promise, for the non-ASCII repeat gap between packets. */
  private sleepMs(ms: number): Promise<void> {
    return new Promise<void>((resolve) => {
      setTimeout((): void => {
        resolve();
      }, ms);
    });
  }

  /**
   * One committed insertion, forwarded as typing. The string is split on '\n':
   * a line break inside a commit must be a Return on the remote (a text run that
   * carried '\n' would be a paste, not typing), so every non-empty segment is
   * sent as text and each '\n' becomes one Enter press between the segments.
   * Each segment is planned by model/TextTyping.ets (planTextTyping): text
   * steps are protocol packets with no adjacent equal code points and at most
   * 32 UTF-8 bytes, key steps are single real key presses.
   *
   * Adjacent repeated printable ASCII characters: the first stays in the text
   * packet and every later one is pressed as a real key (sendKey with the
   * character's code as keysym, wrapped in Shift down/up when the character
   * needs Shift on a US layout). Four host layers make a second text packet
   * wrong there: Windows merges adjacent equal key presses inside one SendInput
   * Unicode batch into a repeat (e.g. `add` becomes `ad`); Windows does not
   * deliver the Unicode release of U+002D ('-'), so two '-' presses have no
   * release between them; conhost merges adjacent equal key-down records from
   * the input buffer into wRepeatCount=2 by design; and .NET Console.ReadKey
   * returns N+1 keys for rc=N (bug), turning `--` into `---`. A different key
   * event between the two equal characters prevents the merge, and a real key
   * code for the second character was measured correct. Adjacent repeated
   * non-ASCII characters stay text packets split across two packets, awaiting
   * TEXT_DUP_GAP_MS before the second one (their Unicode releases are delivered
   * normally, so the gap is enough).
   *
   * Returns true only when every send reported QUEUED and the session stayed
   * input-capable throughout.
   */
  private async sendTextSequence(text: string): Promise<boolean> {
    if (!this.keyForwardingActive()) {
      hilog.warn(DOMAIN, TAG,
        '输入法文本未转发：会话已不可输入 session=%{public}s', this.sessionId);
      return false;
    }
    let queued = true;
    const segments = text.split('\n');
    for (let i = 0; i < segments.length; i++) {
      if (i > 0) {
        this.sendSyntheticKey(IME_KEYSYM_RETURN);
      }
      const segment = segments[i];
      if (segment.length > 0) {
        const steps = planTextTyping(segment);
        for (let j = 0; j < steps.length; j++) {
          const step = steps[j];
          if (step.gapMs > 0) {
            await this.sleepMs(step.gapMs);
            if (this.disposed || !this.keyForwardingActive()) {
              return false;
            }
          }
          if (step.kind === 'key') {
            const keysym = step.text.charCodeAt(0);
            if (step.shift) {
              if (!this.sendForwardedKey(0xffe1, 1)) {
                queued = false;
              }
            }
            if (!this.sendSyntheticKey(keysym)) {
              queued = false;
            }
            if (step.shift) {
              if (!this.sendForwardedKey(0xffe1, 0)) {
                queued = false;
              }
            }
          } else {
            if (!this.sendImeText(step.text)) {
              queued = false;
            }
          }
        }
      }
    }
    return queued;
  }

  /**
   * Sends one text run; never logs the run itself (it can be a password).
   * Returns true only when the native side accepted it (QUEUED).
   */
  private sendImeText(text: string): boolean {
    const reply = sendText(this.sessionId, text);
    if (reply === 'QUEUED') {
      return true;
    }
    // Length (UTF-16 code units) and the native reply only — never the text.
    hilog.warn(DOMAIN, TAG,
      '文本未入队 字符=%{public}d 返回=%{public}s session=%{public}s',
      text.length, reply, this.sessionId);
    return false;
  }

  /**
   * 粘贴到远端 (PC Sunshine main-fan entry): read the local system clipboard's
   * plain text once and type it into the remote through the same sendText path
   * as the soft keyboard (newlines become remote Returns). Ctrl+V and every
   * other key still take the normal keyboard forwarding path. The text itself
   * is never rendered or logged — only its length.
   */
  private async pasteLocalClipboardToRemote(): Promise<void> {
    if (this.disposed) {
      return;
    }
    if (!this.keyForwardingActive()) {
      this.showCursorNotice('未连接，无法粘贴');
      return;
    }
    const read = await readLocalClipboardTextOnce();
    if (this.disposed || !this.keyForwardingActive()) {
      return;
    }
    if (read.result === 'denied') {
      this.showCursorNotice('未授权读取本机剪贴板');
      return;
    }
    if (read.result === 'failed') {
      this.showCursorNotice('读取本机剪贴板失败');
      return;
    }
    if (read.result === 'empty') {
      this.showCursorNotice('本机剪贴板没有文本');
      return;
    }
    const bytes = utf8Length(read.text);
    if (bytes > 65536) {
      this.showCursorNotice('文本过大，最多 65536 字节');
      return;
    }
    if (!(await this.sendTextSequence(read.text))) {
      this.showCursorNotice('粘贴失败：文本未入队');
      return;
    }
    hilog.info(DOMAIN, TAG,
      'remote 粘贴到远端 字符=%{public}d session=%{public}s',
      read.text.length, this.sessionId);
  }

  /** deleteLeft / deleteRight: one key press per deleted character, at least one. */
  private sendImeDelete(keysym: number, length: number): void {
    const count = length > 1 ? Math.trunc(length) : 1;
    for (let i = 0; i < count; i++) {
      this.sendSyntheticKey(keysym);
    }
  }

  /** Press + release of one key, exactly as the physical keyboard path sends it. */
  private sendSyntheticKey(keysym: number): boolean {
    const down = this.sendForwardedKey(keysym, 1);
    const up = this.sendForwardedKey(keysym, 0);
    return down && up;
  }

  /**
   * The IME reports the keyboard's own hide key / the back gesture folding it
   * away. That leaves exactly the state closeSoftKeyboard() produces, so it is
   * the one authority: no attached client is ever left behind an invisible
   * keyboard.
   */
  private onImeKeyboardStatus(status: inputMethod.KeyboardStatus): void {
    if (status === inputMethod.KeyboardStatus.HIDE) {
      this.closeSoftKeyboard();
    }
  }

  /**
   * Detach the input method and give the focus back to the picture. Idempotent:
   * every cleanup path (teardown, page hidden, leaving "connected", back key,
   * the menu toggle, the IME's own hide key, a failed attach) calls it and only
   * the first call does anything.
   */
  private closeSoftKeyboard(): void {
    const controller = this.imeController;
    const wasOpen = this.softKeyboardOpen;
    this.imeController = undefined;
    this.softKeyboardOpen = false;
    if (controller === undefined) {
      if (wasOpen) {
        this.requestViewFocus();
      }
      return;
    }
    this.unsubscribeIme(controller);
    controller.detach().then((): void => {
      hilog.info(DOMAIN, TAG, '软键盘已收起 session=%{public}s', this.sessionId);
    }).catch((error: Error): void => {
      hilog.warn(DOMAIN, TAG, '软键盘 detach 失败：%{public}s session=%{public}s',
        String(error), this.sessionId);
    });
    this.requestViewFocus();
  }

  // 粘贴到远端 shortcut exists only on HarmonyOS PC (2in1) Sunshine sessions;
  // VNC / RDP and phone / tablet keep forwarding Ctrl+Alt+Shift+V to the host.
  private pasteShortcutActive(): boolean {
    return this.pcUi && this.sunshineProtocol;
  }

  // The chord is recognized from the modifiers this page already forwarded:
  // Shift is tracked by shiftDown, Ctrl / Alt come from the pressed-key map.
  private pasteShortcutModifiersDown(): boolean {
    return this.shiftDown &&
      (this.pressedKeysym.has(KeyCode.KEYCODE_CTRL_LEFT) ||
      this.pressedKeysym.has(KeyCode.KEYCODE_CTRL_RIGHT)) &&
      (this.pressedKeysym.has(KeyCode.KEYCODE_ALT_LEFT) ||
      this.pressedKeysym.has(KeyCode.KEYCODE_ALT_RIGHT));
  }

  // Raise every key this page already forwarded so the host sees the modifiers
  // released before typed text arrives (Moonlight's raiseAllKeys()). Only the
  // keyboard state is touched: gamepad / touch stay untouched, unlike
  // releaseAllInputs(). The keysyms are copied first because the map is not
  // mutated while iterating. The modifiers are usually still held physically,
  // so HarmonyOS keeps auto-repeating them; remember their keyCodes and let
  // handleKeyPreIme() swallow those repeated Downs until the physical Up.
  private releaseForwardedKeys(reason: string): void {
    const keysyms: number[] = [];
    this.pressedKeysym.forEach((keysym: number, keyCode: number): void => {
      keysyms.push(keysym);
      if (reason === 'paste-shortcut') {
        this.pasteReleasedKeyCodes.add(keyCode);
      }
    });
    for (const keysym of keysyms) {
      this.sendForwardedKey(keysym, 0);
    }
    this.pressedKeysym.clear();
    this.shiftDown = false;
    if (keysyms.length > 0) {
      hilog.info(DOMAIN, TAG,
        '粘贴快捷键抬起已转发按键 reason=%{public}s session=%{public}s',
        reason, this.sessionId);
    }
  }

  // The single keyboard entry point: bound on the page root's onKeyPreIme, so
  // it runs before the input method sees the key. Returning true declares the
  // key handled: no local default action, no IME handling and no second
  // onKeyEvent pass (there must be exactly one forwarding path).
  private handleKeyPreIme(event: KeyEvent): boolean {
    // Unconditional first line of the callback: it runs before every early
    // return and condition, so a silent log proves the callback never fired
    // rather than the probe log being filtered. It does not change the handling
    // below.
    this.logGamepadPreImeEntry(event);
    // System navigation / power keys and device-control keys stay with the
    // platform: never swallow them, never forward them. Back must keep driving
    // onBackPress (ending the session); home/power/recents and volume/brightness/
    // media/camera keys keep their system behaviour.
    if (SYSTEM_NAV_KEYS.has(event.keyCode) ||
        DEVICE_CONTROL_KEYS.has(event.keyCode)) {
      return false;
    }
    // Raw gamepad probe: a controller key must reach the probe's onKeyEvent
    // (which logs it and consumes it, so the D-pad cannot move the UI focus).
    // Letting it through here — without forwarding a keysym — is what makes the
    // probe see it. Only a controller-only key code (2301..2315 or 10167) or any
    // key from an already-known gamepad device takes this detour: a physical
    // keyboard's arrow keys share 2012..2015 with the D-pad, so an unknown
    // device's arrow keys keep the normal forwarding path below and never mark
    // that device as a gamepad.
    if (GAMEPAD_PROBE_ENABLED && this.gamepadProbeActive() &&
        isGamepadProbeKey(event.keyCode, event.deviceId, this.gamepadDeviceIds)) {
      return false;
    }
    // Esc closes an open radial menu and is NOT forwarded: it is the local
    // menu's dismiss key, and the remote desktop must not receive that press.
    // Its Up is swallowed too, so the remote never sees half a key. With no
    // menu open, Esc keeps its existing behaviour (forwarded).
    if (event.keyCode === KeyCode.KEYCODE_ESCAPE) {
      if (this.bubbleMenuVisible) {
        this.bubbleMenuEscPending = event.type === KeyType.Down;
        this.closeBubbleMenu('esc');
        return true;
      }
      if (this.bubbleMenuEscPending) {
        this.bubbleMenuEscPending = false;
        if (event.type === KeyType.Up || event.type === KeyType.CANCEL) {
          return true;
        }
      }
    }
    if (this.softKeyboardOpen) {
      // The system input method owns the keyboard while its session is up: the
      // soft keyboard produces key events of its own, and forwarding those as
      // physical keys on top of the IME's insertText would send every character
      // twice. The system navigation keys above already kept their platform
      // behaviour, so the back key still reaches onBackPress.
      return false;
    }
    // Modifiers released synthetically by the paste shortcut are usually still
    // held physically; HarmonyOS auto-repeats them (~45 ms) and each repeated
    // Down would re-press the modifier on the host, turning the pasted Enters /
    // real keys into chords that the console drops. Swallow every Down of such a
    // key until its physical Up arrives, which resumes normal forwarding.
    if (this.pasteReleasedKeyCodes.has(event.keyCode)) {
      if (event.type === KeyType.Down) {
        event.stopPropagation();
        return true;
      }
      this.pasteReleasedKeyCodes.delete(event.keyCode);
    }
    if (!this.keyForwardingActive()) {
      return false;
    }
    // 粘贴到远端 shortcut (PC + Sunshine): Ctrl+Alt+Shift+V, the Moonlight chord.
    // The V press is swallowed with its release; the modifiers already forwarded
    // are raised on the host first so the typed text is not modified there.
    if (this.pasteShortcutActive() && event.keyCode === KeyCode.KEYCODE_V) {
      if (this.pasteShortcutVPending) {
        if (event.type === KeyType.Up || event.type === KeyType.CANCEL) {
          this.pasteShortcutVPending = false;
        }
        event.stopPropagation();
        return true;
      }
      if (event.type === KeyType.Down && this.pasteShortcutModifiersDown()) {
        this.pasteShortcutVPending = true;
        this.releaseForwardedKeys('paste-shortcut');
        hilog.info(DOMAIN, TAG, 'remote 粘贴快捷键 Ctrl+Alt+Shift+V session=%{public}s', this.sessionId);
        this.pasteLocalClipboardToRemote();
        event.stopPropagation();
        return true;
      }
    }
    // forwardKey() reports whether the key has a keysym and was sent. An
    // unmapped key (vendor/Fn/TV key) is passed through to the platform as
    // well: no stopPropagation, no forwarding, only the rate-limited log.
    if (!this.forwardKey(event)) {
      return false;
    }
    event.stopPropagation();
    return true;
  }

  // "Connected" is the only state in which mapped keys are swallowed. Resolving,
  // connecting, trust-required, failed and disconnected all keep the original
  // behaviour (return false), so the system/IME still works there.
  private keyForwardingActive(): boolean {
    return this.sessionId.length > 0 && this.sessionResolved &&
      this.lastState === SESSION_STATE_CONNECTED;
  }

  private keysymFor(event: KeyEvent): number {
    const mapped = KEYCODE_KEYSYM.get(event.keyCode);
    if (mapped !== undefined) {
      return mapped;
    }
    // Last resort for layout-specific printable keys missing from the table.
    // keyText for letters/digits is the constant name ("KEYCODE_A"), never a
    // single character, so it cannot mis-map anything the table covers.
    const text = event.keyText;
    if (text !== undefined && text.length === 1) {
      const code = text.charCodeAt(0);
      if (code >= 0x20) {
        return code;
      }
    }
    return 0;
  }

  // The KeyEvent lock flags are a one-shot initialiser, not a per-event source:
  // on this platform they may be present but never change with the key. They
  // are read only after page start / window inactive / page hidden, and only
  // until one event has provided a defined value; the local toggle then owns
  // the state. If an event lacks both flags the marker stays set for next time.
  private syncLockStateIfNeeded(event: KeyEvent): void {
    if (!this.lockStateNeedsSync) {
      return;
    }
    let synced = false;
    if (event.isCapsLockOn !== undefined) {
      this.capsLockLocal = event.isCapsLockOn;
      synced = true;
    }
    if (event.isNumLockOn !== undefined) {
      this.numLockLocal = event.isNumLockOn;
      synced = true;
    }
    if (synced) {
      this.lockStateNeedsSync = false;
      // The initial value is now known: make the RDP side match it before the
      // current key is forwarded (absolute state, not a relative toggle).
      this.pushLockStateToRemote();
    }
  }

  // RDP keeps its own CapsLock/NumLock state; VNC treats keysyms as final
  // characters. Push the absolute local mirrors so a session that starts with
  // CapsLock already on is consistent (VNC returns 'OK' and does nothing).
  // Called only when the mirror changes, and only while connected.
  private pushLockStateToRemote(): void {
    if (!this.keyForwardingActive()) {
      return;
    }
    const reply = syncRemoteLockState(this.sessionId, this.capsLockLocal, this.numLockLocal);
    if (reply === 'OK') {
      return;
    }
    const now = Date.now();
    if (now - this.lastLockSyncFailureLogMs >= KEY_LOG_INTERVAL_MS) {
      this.lastLockSyncFailureLogMs = now;
      hilog.warn(DOMAIN, TAG,
        '同步远端锁定状态失败 caps=%{public}d num=%{public}d 返回=%{public}s session=%{public}s',
        this.capsLockLocal ? 1 : 0, this.numLockLocal ? 1 : 0, reply, this.sessionId);
    }
  }

  // Returns true when the key produced a keysym and was forwarded; false when
  // it has no mapping (the caller then lets the platform keep its default
  // behaviour). KeyType.CANCEL always returns true: it is handled here as
  // "all held keys cancelled".
  private forwardKey(event: KeyEvent): boolean {
    // KeyType.CANCEL means every key that was down has been cancelled: release
    // them on the server through the same path as focus loss.
    if (event.type === KeyType.CANCEL) {
      this.releaseAllInputs('key-cancel');
      return true;
    }
    // One-shot initialisation from the KeyEvent flags after page start / focus
    // loss / hide; from then on the local mirror below is the only source.
    this.syncLockStateIfNeeded(event);
    // Track modifiers locally: the server did not apply the Shift keysym we
    // sent, so shifted characters are translated to their own keysym instead.
    if (event.keyCode === KeyCode.KEYCODE_SHIFT_LEFT ||
        event.keyCode === KeyCode.KEYCODE_SHIFT_RIGHT) {
      this.shiftDown = event.type === KeyType.Down;
    }
    // The lock mirror flips on the first Down of a physical press only, so key
    // auto-repeat cannot flip it repeatedly.
    if (event.keyCode === KeyCode.KEYCODE_CAPS_LOCK) {
      if (event.type === KeyType.Down && !this.capsLockDown) {
        this.capsLockLocal = !this.capsLockLocal;
        this.pushLockStateToRemote();
      }
      this.capsLockDown = event.type === KeyType.Down;
    } else if (event.keyCode === KeyCode.KEYCODE_NUM_LOCK) {
      if (event.type === KeyType.Down && !this.numLockDown) {
        this.numLockLocal = !this.numLockLocal;
        this.pushLockStateToRemote();
      }
      this.numLockDown = event.type === KeyType.Down;
    }
    let keysym = this.keysymFor(event);
    const down = event.type === KeyType.Down;
    // The remote treats the keysym as the final character and does not apply
    // its own lock state, so CapsLock / NumLock are translated here too.
    // Letters: uppercase = Shift XOR CapsLock. Other printable ASCII keeps the
    // existing Shift-only upper-case conversion (CapsLock never affects them).
    if (keysym >= 0x61 && keysym <= 0x7a) {
      const upper = this.shiftDown !== this.capsLockLocal;
      keysym = upper ? keysym - 0x20 : keysym;
    } else if (this.shiftDown && keysym >= 0x20 && keysym <= 0x7e) {
      const shifted = Remote.shiftedKeysym(keysym);
      if (shifted !== 0) {
        keysym = shifted;
      }
    }
    // NumLock off turns the keypad digits/decimal into navigation keys.
    if (!this.numLockLocal) {
      const navKeysym = NUMPAD_NAV_KEYSYM.get(event.keyCode);
      if (navKeysym !== undefined) {
        keysym = navKeysym;
      }
    }
    if (keysym === 0) {
      // No keysym: the caller returns false so the platform keeps its default
      // behaviour for this key. Only the rate-limited diagnostic remains.
      this.logUnmappedKey(event.keyCode);
      return false;
    }
    if (down) {
      // Remember what was pressed per physical key so the release always uses
      // the same keysym even if the modifiers changed in between.
      this.pressedKeysym.set(event.keyCode, keysym);
      this.sendForwardedKey(keysym, 1);
    } else if (event.type === KeyType.Up) {
      const pressedSym = this.pressedKeysym.get(event.keyCode);
      if (pressedSym !== undefined) {
        keysym = pressedSym;
        this.pressedKeysym.delete(event.keyCode);
      }
      this.sendForwardedKey(keysym, 0);
    }
    return true;
  }

  // sendKey's non-QUEUED replies (NOT_CONNECTED / NOT_READY / INVALID_SESSION)
  // are otherwise silent and indistinguishable from "the key did nothing".
  private sendForwardedKey(keysym: number, pressed: number): boolean {
    const reply = sendKey(this.sessionId, keysym, pressed);
    if (reply === 'QUEUED') {
      return true;
    }
    const now = Date.now();
    if (keysym !== this.lastSendFailureKeysym ||
        now - this.lastSendFailureLogMs >= KEY_LOG_INTERVAL_MS) {
      this.lastSendFailureKeysym = keysym;
      this.lastSendFailureLogMs = now;
      hilog.warn(DOMAIN, TAG,
        '转发按键未入队 keysym=%{public}d pressed=%{public}d 返回=%{public}s session=%{public}s',
        keysym, pressed, reply, this.sessionId);
    }
    return false;
  }

  private logUnmappedKey(keyCode: number): void {
    const now = Date.now();
    if (keyCode !== this.lastUnmappedKeyCode ||
        now - this.lastUnmappedLogMs >= KEY_LOG_INTERVAL_MS) {
      this.lastUnmappedKeyCode = keyCode;
      this.lastUnmappedLogMs = now;
      hilog.info(DOMAIN, TAG, '按键无 keysym 映射，保持本机行为 keyCode=%{public}d', keyCode);
    }
  }

  // US layout: the shifted symbol for the unshifted ASCII keysym.
  private static shiftedKeysym(sym: number): number {
    const pairs: Map<number, number> = new Map<number, number>([
      [0x61, 0x41], [0x62, 0x42], [0x63, 0x43], [0x64, 0x44], [0x65, 0x45],
      [0x66, 0x46], [0x67, 0x47], [0x68, 0x48], [0x69, 0x49], [0x6a, 0x4a],
      [0x6b, 0x4b], [0x6c, 0x4c], [0x6d, 0x4d], [0x6e, 0x4e], [0x6f, 0x4f],
      [0x70, 0x50], [0x71, 0x51], [0x72, 0x52], [0x73, 0x53], [0x74, 0x54],
      [0x75, 0x55], [0x76, 0x56], [0x77, 0x57], [0x78, 0x58], [0x79, 0x59],
      [0x7a, 0x5a],
      [0x31, 0x21], [0x32, 0x40], [0x33, 0x23], [0x34, 0x24], [0x35, 0x25],
      [0x36, 0x5e], [0x37, 0x26], [0x38, 0x2a], [0x39, 0x28], [0x30, 0x29],
      [0x2d, 0x5f], [0x3d, 0x2b], [0x5b, 0x7b], [0x5d, 0x7d],
      [0x5c, 0x7c], [0x3b, 0x3a], [0x27, 0x22], [0x2c, 0x3c],
      [0x2e, 0x3e], [0x2f, 0x3f], [0x60, 0x7e]
    ]);
    const shifted = pairs.get(sym);
    return shifted === undefined ? 0 : shifted;
  }

  /** 确认并信任: persist the fingerprint, reconnect this session. */
  private trustAndReconnect(): void {
    if (this.fingerprint.length === 0) {
      return;
    }
    const session = findSession(this.sessionId);
    const endpoint = session === undefined ? '' : session.endpoint;
    if (endpoint.length === 0) {
      // Without an endpoint the fingerprint cannot be stored, so reconnecting
      // would just land on "trust required" again. Fail closed rather than
      // claiming the server is trusted.
      this.statusText = '无法确定该服务器地址，请在连接列表里确认身份';
      return;
    }
    // Same protocol-scoped key as the connection list: VNC keeps the legacy
    // "host:port" key, RDP uses "rdp:host:port". An orphan session has no
    // connection entry, so it falls back to the endpoint it was adopted with.
    const entry = session !== undefined && session.connectionId.length > 0
      ? findConnection(session.connectionId) : undefined;
    trustFingerprint(entry === undefined ? endpoint : pinKeyFor(entry), this.fingerprint);
    reconnectSession(this.sessionId);
    // The reconnect is already in flight; do not wait for the next 1 s status
    // poll to learn the generation changed. Invalidate the in-flight render and
    // the local mirror NOW and make the next render request a complete frame.
    this.resetViewTransform('trust-reconnect');
    this.invalidateRender();
    this.forceFull = true;
    this.needsTrust = false;
    this.statusText = '已信任，正在重连…';
  }

  /**
   * Trust-store pin of the saved connection this session belongs to. An orphan
   * session (no connection entry) falls back to the endpoint it was adopted
   * with, the same key trustAndReconnect writes for that case.
   */
  private trustedFingerprintForSession(): string {
    const session = findSession(this.sessionId);
    if (session === undefined) {
      return '';
    }
    if (session.connectionId.length > 0) {
      const entry = findConnection(session.connectionId);
      if (entry !== undefined) {
        return readTrustedFingerprint(pinKeyFor(entry));
      }
    }
    return session.endpoint.length > 0 ? readTrustedFingerprint(session.endpoint) : '';
  }

  /**
   * Protocol of the saved connection this session belongs to, or '' when it
   * cannot be confirmed (orphan session / unknown connection).
   */
  private sessionProtocol(): string {
    const session = findSession(this.sessionId);
    if (session === undefined || session.connectionId.length === 0) {
      return '';
    }
    const entry = findConnection(session.connectionId);
    return entry === undefined ? '' : entry.protocol;
  }

  /**
   * True when the saved protocol carries audio (Sunshine and RDP; VNC has none).
   * The settings sub-fan shows its 音频 switch only for these protocols.
   */
  private sessionHasAudio(): boolean {
    const protocol = this.sessionProtocol();
    return protocol === 'sunshine' || protocol === 'rdp';
  }

  private clearTrustMismatch(): void {
    this.needsTrustReset = false;
    this.mismatchCurrent = '';
    this.mismatchTrusted = '';
    this.mismatchError = '';
    this.mismatchSunshine = false;
  }

  /** Folds the Sunshine pairing panel and forgets the displayed code. */
  private clearPairing(): void {
    this.needsPairing = false;
    this.pairingHost = '';
    this.pairingReason = '';
    this.pairingPin = '';
    this.pairingFailed = false;
    this.pairingError = '';
  }

  /** Folds the Sunshine host-busy card and re-enables its buttons. */
  private clearConfirm(): void {
    this.needsConfirm = false;
    this.confirmRunningAppName = '';
    this.confirmTargetAppName = '';
    this.confirmBusy = false;
  }

  /**
   * 结束并启动 / 取消 in the host-busy card. The answer goes to the native side,
   * which either restarts the target app (state leaves confirm-required) or ends
   * the session (state=disconnected + errorCode=cancelled). True means accepted:
   * both buttons stay disabled until the phase moves, so a second tap cannot
   * answer twice. The native side also refuses an answer after its 30 s budget
   * expired (false); that status arrives on the next poll.
   */
  private answerSunshineConfirm(allow: boolean): void {
    if (this.sessionId.length === 0 || this.confirmBusy) {
      return;
    }
    const accepted = resolveSunshineConfirm(this.sessionId, allow);
    if (!accepted) {
      logLine(TAG, 'sunshine confirm 未被受理（相位已结束或会话不可用） session=' +
        this.sessionId + ' allow=' + String(allow));
      this.statusText = '确认未被受理，请重试';
      return;
    }
    this.confirmBusy = true;
    this.statusText = allow ? '正在结束主机上的应用并启动…' : '已取消，正在结束会话…';
  }

  /** User-facing line for status.pairing.reason ('' for unknown values). */
  private pairingReasonLabel(reason: string): string {
    switch (reason) {
      case 'not-paired':
        return '尚未配对';
      case 'host-revoked':
        return '主机已移除本设备，正在重新配对';
      case 'certificate-changed':
        return '主机证书已变化，正在重新配对';
      case 'pair-failed':
        return '上次配对失败，已更换新的配对码';
      default:
        return '';
    }
  }

  /**
   * 重新确认指纹: make this session forget the trusted pin and reconnect with no
   * expected fingerprint. It then enters trust-required and the existing
   * 确认并信任 panel appears with the server's current fingerprint; this action
   * alone never trusts a fingerprint.
   */
  private resetTrustedFingerprint(): void {
    const result = forgetTrustedFingerprint(this.sessionId);
    if (result !== 'OK') {
      this.mismatchError = result.length > 0 ? result : '未知错误';
      return;
    }
    this.mismatchError = '';
    this.statusText = '已清除本机信任，等待重新确认指纹…';
  }

  /**
   * 离开本窗口 = 关闭窗口并结束它所属的会话（若有）。
   *
   * A Remote page is the main page of its own UIAbility window, so
   * window.destroyWindow() is not supported for it and router.back() has no
   * previous page to go back to (that combination made 返回连接列表 look dead).
   * The one path verified on a real device is disconnectThisSession()'s:
   * terminateSelf() ends exactly this ability instance, RemoteAbility.onDestroy
   * calls closeSessionById() for the session bound to this window (if any), and
   * the list + tray observers get their normal update. On phone/tablet the
   * connection list is raised before the instance goes away. Every existing
   * caller keeps using this function (the panels' 返回连接列表, onBackPress when
   * no session is bound, and endSessionAndWindow's fallback); the
   * disconnectRequested guard in disconnectThisSession makes repeats idempotent.
   */
  private leavePage(): void {
    this.disconnectThisSession();
  }

  /**
   * The system back action on a session window (phone back key / back gesture).
   *
   * The page is router-managed (@Entry), so onBackPress is the supported hook.
   * Returning true means this page handles the return itself: it does NOT let
   * the platform merely background the window while the session keeps running
   * (that was the phone's only behaviour without a title bar). Instead it takes
   * the same "closing the window = disconnecting" path as the desktop title-bar
   * X: close this session, then terminate this window.
   *
   * The session id is this window's own binding, so a back press can never close
   * another session. A second back press while the close is still in flight
   * falls back to the platform default rather than trapping the user on a page
   * whose own close did not complete.
   */
  onBackPress(): boolean {
    // The soft keyboard is up: the back key means "fold the keyboard away", not
    // "end the session". Swallowing it here is what makes the second back press
    // the one that disconnects.
    if (this.softKeyboardOpen) {
      this.closeSoftKeyboard();
      return true;
    }
    if (this.sessionId.length === 0) {
      // Nothing was ever bound to this window: just leave.
      this.leavePage();
      return true;
    }
    if (this.backCloseRequested) {
      return false;
    }
    this.backCloseRequested = true;
    this.endSessionAndWindow();
    return true;
  }

  /**
   * Ends this page's session and closes its window. This is exactly the path
   * the connection list's 断开 uses (`closeSessionById` + `closeRemoteWindow`):
   * the card drops back to 未连接 immediately, the window terminates itself via
   * RemoteAbility's programmatic-close flag (onDestroy then only drops the
   * window instead of closing a second time), and closeRemoteWindow falls back
   * to destroyWindow() if the instance does not react. teardown() runs first so
   * the renderer and input are already parked when the window goes away.
   */
  private endSessionAndWindow(): void {
    const sessionId = this.sessionId;
    if (sessionId.length === 0) {
      this.leavePage();
      return;
    }
    this.teardown();
    closeSessionById(sessionId);
    closeRemoteWindow(sessionId).then((): void => {}).catch((error: Error): void => {
      hilog.warn(DOMAIN, TAG, '返回时关闭会话窗口失败，直接销毁本窗口：%{public}s',
        String(error));
      this.leavePage();
    });
  }

  // -------------------------------------------------------------------------
  // Bubble / menu rendering. All three are plain Stack nodes positioned inside
  // the picture area; they draw themselves, no text glyphs are used for the
  // icons, so they look identical on every font / theme.
  // -------------------------------------------------------------------------

  /** The bubble's "more" glyph: three short bars. */
  @Builder
  private bubbleGlyph() {
    Column({ space: 4 }) {
      Row().width(16).height(2).borderRadius(1).backgroundColor('#F2F2F2')
      Row().width(16).height(2).borderRadius(1).backgroundColor('#F2F2F2')
      Row().width(16).height(2).borderRadius(1).backgroundColor('#F2F2F2')
    }
  }

  /**
   * Info panel (settings sub-fan's 信息面板 switch): a small dark overlay in the
   * top-left of the picture, a sibling of remote_area like the bubble / menu.
   * Hit-test transparent and non-focusable: pointers pass through to the
   * picture, so local / remote cursor behaviour is untouched. Row data comes
   * straight from existing page fields (no parsing / recomputation in build);
   * the Sunshine-only bitrate / network / latency rows come from
   * sampleInfoPanelPerf() below.
   */
  /**
   * 码率 / 网速 / 延迟 sampling for the info panel, from one status.perf
   * (called from applyStatus, so never inside build()). RTT is stored
   * directly. The cumulative Sunshine media counters (videoBytes / audioBytes,
   * zeroed by a reconnect) are differenced against a baseline at least
   * PERF_RATE_WINDOW_MS old; until such a window completes the panel shows
   * '—'. A byte regression (fresh stream) only re-arms the baseline.
   */
  private sampleInfoPanelPerf(perf: SessionPerfInfo | undefined): void {
    this.infoPanelVideoSeen = perf !== undefined && perf.videoBytes !== undefined;
    this.infoPanelRttSeen = perf !== undefined && perf.rttMsAvg !== undefined;
    this.infoPanelDisplaySeen = perf !== undefined && perf.captureToSwapMsAvg !== undefined;
    if (perf === undefined) {
      return;
    }
    if (perf.rttMsAvg !== undefined) {
      this.infoPanelRttMs = Math.round(perf.rttMsAvg);
    }
    // 「画面延迟」: 抓屏到上屏 + 显示端落后量。displayBehindMsAvg only exists in
    // the Surface zero-copy path, so the Buffer fallback counts it as 0.
    const captureToSwapMs = perf.captureToSwapMsAvg;
    if (captureToSwapMs !== undefined) {
      const displayBehindMs = perf.displayBehindMsAvg;
      this.infoPanelDisplayMs = Math.round(captureToSwapMs +
        (displayBehindMs !== undefined ? displayBehindMs : 0));
    }
    const videoBytes = perf.videoBytes;
    if (videoBytes === undefined) {
      // VNC / RDP (or a status without counters): nothing to difference, so
      // the next Sunshine sample starts a fresh baseline.
      this.perfBaseVideoBytes = -1;
      this.infoPanelRateValid = false;
      return;
    }
    const audioBytes = perf.audioBytes === undefined ? 0 : perf.audioBytes;
    const nowMs = Date.now();
    if (this.perfBaseVideoBytes < 0 || videoBytes < this.perfBaseVideoBytes ||
        audioBytes < this.perfBaseAudioBytes) {
      // First sample, or the counters regressed (reconnect zeroed them):
      // re-arm the baseline only; rateValid = false keeps '—' on screen until
      // the next window completes.
      this.perfBaseVideoBytes = videoBytes;
      this.perfBaseAudioBytes = audioBytes;
      this.perfBaseAtMs = nowMs;
      this.infoPanelRateValid = false;
      return;
    }
    if (nowMs - this.perfBaseAtMs < PERF_RATE_WINDOW_MS) {
      return;
    }
    const elapsedSec = (nowMs - this.perfBaseAtMs) / 1000;
    // Bytes per second over the elapsed window (absent audio counts as 0).
    this.infoPanelVideoBps = (videoBytes - this.perfBaseVideoBytes) / elapsedSec;
    this.infoPanelTotalBps = (videoBytes - this.perfBaseVideoBytes +
      audioBytes - this.perfBaseAudioBytes) / elapsedSec;
    this.perfBaseVideoBytes = videoBytes;
    this.perfBaseAudioBytes = audioBytes;
    this.perfBaseAtMs = nowMs;
    this.infoPanelRateValid = true;
  }

  /** Bits per second -> '18.4 Mbps' at ≥ 1 Mbps, '760 kbps' below (decimal). */
  private static infoPanelBitrateString(bitsPerSec: number): string {
    if (bitsPerSec >= 1000000) {
      return (bitsPerSec / 1000000).toFixed(1) + ' Mbps';
    }
    return String(Math.round(bitsPerSec / 1000)) + ' kbps';
  }

  private infoPanelBitrateText(): string {
    return this.infoPanelRateValid ?
      Remote.infoPanelBitrateString(this.infoPanelVideoBps * 8) : '—';
  }

  private infoPanelNetworkText(): string {
    return this.infoPanelRateValid ?
      Remote.infoPanelBitrateString(this.infoPanelTotalBps * 8) : '—';
  }

  private infoPanelRttText(): string {
    return String(this.infoPanelRttMs) + ' ms';
  }

  private infoPanelDisplayText(): string {
    return String(this.infoPanelDisplayMs) + ' ms';
  }

  private infoPanelLocalText(): string {
    if (this.viewWidth <= 0 || this.viewHeight <= 0) {
      return '—';
    }
    // The page fields are in vp; show px so both W×H rows share one unit
    // (same conversion as pictureAreaPx()).
    const ui = this.getUIContext();
    const width = Math.round(ui.vp2px(this.viewWidth));
    const height = Math.round(ui.vp2px(this.viewHeight));
    return width > 0 && height > 0 ? width + '×' + height : '—';
  }

  private infoPanelRemoteText(): string {
    return this.remoteDesktopW > 0 && this.remoteDesktopH > 0 ?
      Math.round(this.remoteDesktopW) + '×' + Math.round(this.remoteDesktopH) : '—';
  }

  private infoPanelFpsText(): string {
    return this.infoPanelFps >= 0 ? String(Math.round(this.infoPanelFps)) : '—';
  }

  @Builder
  private infoPanel() {
    // Two columns, one Row per line: a fixed-width label Text, then the value
    // Text, so every value starts on the same vertical line. The label column
    // is '66fp' = 6 CJK characters at the 11fp body font (the old 12-display-
    // cell padEnd target), in fp so it scales with the system font size like
    // fontSize does; the widest label 「本地 W×H」 is about 4.5 CJK wide, so it
    // still leaves a gap. Space padding can never align this panel: in this
    // font the space / Latin advance is only ~0.63 of a CJK glyph.
    //
    // Each value Text reads its @State fields directly (this.infoPanelXxx, or
    // a method that does), which is what ArkUI's property-level dependency
    // tracking refreshes; a @Builder fed with per-row object parameters froze
    // on this build.
    //
    // HitTestMode.None on EVERY node (Column, every Row, every Text): it only
    // disables the node it is attached to, so without it on the Texts the panel
    // still swallowed taps / drags meant for the remote picture.
    Column() {
      Row() {
        Text('本地 W×H')
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .width('66fp')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
        Text(this.infoPanelLocalText())
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
      }
      .focusable(false)
      .hitTestBehavior(HitTestMode.None)
      Row() {
        Text('远程 W×H')
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .width('66fp')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
        Text(this.infoPanelRemoteText())
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
      }
      .focusable(false)
      .hitTestBehavior(HitTestMode.None)
      Row() {
        Text('帧率')
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .width('66fp')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
        Text(this.infoPanelFpsText())
          .fontSize(11)
          .fontColor('#F2F2F2')
          .fontFamily('monospace')
          .focusable(false)
          .hitTestBehavior(HitTestMode.None)
      }
      .focusable(false)
      .hitTestBehavior(HitTestMode.None)
      // Sunshine-only rows: rendered while the latest status.perf carried the
      // source key (bitrate / network watch videoBytes, latency rttMsAvg), so
      // VNC / RDP keeps the three rows above. '—' until the first ≥1 s
      // differencing window completes (see sampleInfoPanelPerf).
      if (this.infoPanelVideoSeen) {
        Row() {
          Text('码率')
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .width('66fp')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
          Text(this.infoPanelBitrateText())
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
        }
        .focusable(false)
        .hitTestBehavior(HitTestMode.None)
        Row() {
          Text('网速')
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .width('66fp')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
          Text(this.infoPanelNetworkText())
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
        }
        .focusable(false)
        .hitTestBehavior(HitTestMode.None)
      }
      if (this.infoPanelRttSeen) {
        Row() {
          Text('延迟')
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .width('66fp')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
          Text(this.infoPanelRttText())
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
        }
        .focusable(false)
        .hitTestBehavior(HitTestMode.None)
      }
      // 「画面延迟」: only while the latest perf carried captureToSwapMsAvg
      // (Sunshine + connected), so VNC / RDP never gets the row.
      if (this.infoPanelDisplaySeen) {
        Row() {
          Text('画面延迟')
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .width('66fp')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
          Text(this.infoPanelDisplayText())
            .fontSize(11)
            .fontColor('#F2F2F2')
            .fontFamily('monospace')
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
        }
        .focusable(false)
        .hitTestBehavior(HitTestMode.None)
      }
    }
    .alignItems(HorizontalAlign.Start)
    .padding({ left: 10, right: 10, top: 8, bottom: 8 })
    .backgroundColor('#B3202124')
    .borderRadius(8)
    .border({ width: 1, color: '#33FFFFFF' })
    .shadow({ radius: 4, color: '#66000000', offsetY: 1 })
    .position({ x: 8, y: 8 })
    .focusable(false)
    .hitTestBehavior(HitTestMode.None)
  }

  /**
   * Menu button icon: the HarmonyOS system symbol font, not a hand-drawn path.
   * Every literal $r('sys.symbol.<name>') is validated by the ArkTS build; the
   * action -> name mapping lives in model/BubbleMenu.ets (MENU_SYMBOL_NAMES) and
   * the unit test re-checks each name against the SDK's sysResource symbol table.
   * SymbolGlyph centres itself inside the button's Stack and is sized by fontSize
   * only, so no manual offset compensation is needed.
   */
  @Builder
  private bubbleMenuGlyph(index: number) {
    if (this.bubbleMenuSymbol(index) === 'keyboard') {
      SymbolGlyph($r('sys.symbol.keyboard'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'fullscreen') {
      SymbolGlyph($r('sys.symbol.fullscreen'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'exit_full_screen') {
      SymbolGlyph($r('sys.symbol.exit_full_screen'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'gearshape') {
      SymbolGlyph($r('sys.symbol.gearshape'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'info_circle') {
      SymbolGlyph($r('sys.symbol.info_circle'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'rectangle_portrait_rotate') {
      SymbolGlyph($r('sys.symbol.rectangle_portrait_rotate'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'hand_tap') {
      SymbolGlyph($r('sys.symbol.hand_tap'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'arrow_up_left') {
      SymbolGlyph($r('sys.symbol.arrow_up_left'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'mouse_fill') {
      SymbolGlyph($r('sys.symbol.mouse_fill'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'speaker_wave_2') {
      SymbolGlyph($r('sys.symbol.speaker_wave_2'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'speaker_slash') {
      SymbolGlyph($r('sys.symbol.speaker_slash'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'record_circle') {
      SymbolGlyph($r('sys.symbol.record_circle'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else if (this.bubbleMenuSymbol(index) === 'text_clipboard') {
      SymbolGlyph($r('sys.symbol.text_clipboard'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    } else {
      SymbolGlyph($r('sys.symbol.xmark'))
        .fontSize(this.bubbleMenuIconVp()).fontColor(['#FFF2F2F2'])
    }
  }

  /** The mapped system symbol name of this button (see MENU_SYMBOL_NAMES). */
  private bubbleMenuSymbol(index: number): string {
    return menuSymbolName(this.bubbleMenuAction(index), this.fullscreen,
      this.audioMuted);
  }

  @Builder
  private bubbleMenuButton(index: number) {
    Stack({ alignContent: Alignment.Center }) {
      this.bubbleMenuGlyph(index)
    }
    .width(this.bubbleMenuButtonSize())
    .height(this.bubbleMenuButtonSize())
    .borderRadius(this.bubbleMenuButtonRadius())
    .backgroundColor('#CC202124')
    // The ON state of a switch is a brand-coloured ring: the button keeps the
    // main ring's fill/size, so it does not look larger than the other items.
    .border({
      width: this.bubbleMenuChecked(index) ? 2 : 1,
      color: this.bubbleMenuChecked(index) ? $r('app.color.brand') : '#40FFFFFF'
    })
    .shadow({ radius: 6, color: '#66000000', offsetY: 2 })
    // The fan point is the final position; the appear / disappear transition
    // translates the same node to the bubble centre with a smaller scale, so
    // the buttons pop out of the bubble and retract back into it.
    .position({
      x: this.bubbleMenuButtonX(index) - this.bubbleMenuButtonRadius(),
      y: this.bubbleMenuButtonY(index) - this.bubbleMenuButtonRadius()
    })
    .focusable(false)
    // PC hover keeps the bubble solid and the menu open (no text hint since
    // 2026-11-29: the menu shows icons only).
    .onHover((isHover: boolean) => {
      this.onBubblePointerHover('menu-' + index, isHover);
    })
    // Touch: a long press runs nothing (the guard below swallows its release);
    // the TapGesture is the only path that runs the action.
    .gesture(
      GestureGroup(GestureMode.Exclusive,
        LongPressGesture({ fingers: 1, repeat: false, duration: BUBBLE_MENU_LONG_PRESS_MS })
          .onAction(() => {
            this.onBubbleMenuLongPress(index);
          }),
        TapGesture({ count: 1, fingers: 1, distanceThreshold: BUBBLE_DRAG_SLOP_VP })
          .onAction(() => {
            this.onBubbleMenuTap(index);
          })
      )
    )
    .transition(TransitionEffect.translate({
      x: this.bubbleCenterX() - this.bubbleMenuButtonX(index),
      y: this.bubbleCenterY() - this.bubbleMenuButtonY(index)
    })
      .combine(TransitionEffect.scale({ x: 0.4, y: 0.4 }))
      .combine(TransitionEffect.OPACITY)
      .animation({ duration: BUBBLE_MENU_ANIM_MS, curve: Curve.EaseOut }))
  }

  build() {
    Column({ space: 8 }) {
      if (this.needsTrust) {
        Column({ space: 8 }) {
          Text('服务端指纹：' + this.fingerprint).fontSize(14).fontWeight(FontWeight.Medium)
          Text('请与服务端核对。确认后记住该指纹，之后不一致将拒绝连接。').fontSize(12)
          Button('确认并信任').onClick(() => { this.trustAndReconnect(); })
        }
        .width('100%')
        .borderRadius(12)
        .backgroundColor($r('app.color.warning_surface'))
      }
      // Sunshine pairing: the client generates the code; the user enters it on
      // the host's Sunshine web page. The phase stays pairing-required while
      // waiting, so this panel refreshes pairing.pin on every status poll.
      if (this.needsPairing) {
        Column({ space: 8 }) {
          Text(this.pairingHost.length > 0 ? '需要配对：' + this.pairingHost : '需要配对')
            .fontSize(14)
            .fontWeight(FontWeight.Medium)
          if (this.pairingReason.length > 0) {
            Text(this.pairingReasonLabel(this.pairingReason))
              .fontSize(12)
              .fontColor($r('app.color.text_secondary'))
          }
          if (this.pairingPin.length > 0) {
            Text(this.pairingPin)
              .fontSize(40)
              .fontWeight(FontWeight.Bold)
              .fontFamily('monospace')
              .fontFeature('"tnum" on')
              .letterSpacing(8)
              .fontColor($r('app.color.brand'))
          }
          Text('请在主机的 Sunshine 网页端「PIN」页输入此配对码（5 分钟内有效）')
            .fontSize(12)
            .fontColor($r('app.color.text_secondary'))
          if (this.pairingHost.length > 0) {
            Text('通常为 https://' + this.pairingHost + ':47990/pin')
              .fontSize(12)
              .fontColor($r('app.color.text_secondary'))
          }
          if (this.pairingFailed && this.pairingError.indexOf('重复配对记录') >= 0) {
            // Host-side rejection: a duplicate pairing record is left on the
            // host or this client was disabled there. A new code cannot help,
            // so show the native instruction verbatim and add the known-issue
            // pointer.
            Text(this.pairingError)
              .fontSize(12)
              .fontColor($r('app.color.danger'))
            Text('这是 Sunshine 2026.9xx 的已知问题：请在主机网页端「PIN」页删除本设备的全部记录后只重试一次，每重试一次主机都会新增一条记录')
              .fontSize(11)
              .fontColor($r('app.color.brand'))
              .decoration({ type: TextDecorationType.Underline })
          } else if (this.pairingFailed) {
            Text('配对失败：PIN 不正确或已过期，已更换新的配对码，请重新输入')
              .fontSize(12)
              .fontColor($r('app.color.danger'))
          } else if (this.pairingPin.length === 0) {
            Text('正在生成配对码…')
              .fontSize(12)
              .fontColor($r('app.color.text_secondary'))
          } else {
            Text('等待网页端确认配对码…')
              .fontSize(12)
              .fontColor($r('app.color.text_secondary'))
          }
        }
        .width('100%')
        .padding(12)
        .borderRadius(12)
        .backgroundColor($r('app.color.warning_surface'))
        .alignItems(HorizontalAlign.Start)
      }
      // Legacy fingerprint-mismatch handling. Sunshine now recovers
      // automatically, so its branch is one informational line and no button;
      // VNC/RDP keep the interactive trust re-confirmation flow.
      if (this.needsTrustReset) {
        Column({ space: 8 }) {
          if (this.mismatchSunshine) {
            Text('主机证书已变化，正在准备重新配对…')
              .fontSize(13)
              .fontColor($r('app.color.text_secondary'))
          } else {
            Text('服务端指纹与已信任值不一致，已拒绝连接')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('app.color.danger'))
            Text('已信任：' + (this.mismatchTrusted.length > 0
              ? this.mismatchTrusted : '（未取到）'))
              .fontSize(13)
            Text('当前看到：' + (this.mismatchCurrent.length > 0
              ? this.mismatchCurrent : '（未取到）'))
              .fontSize(13)
            Text('指纹变化通常是因为服务器重装或更新了证书，也可能是连接被冒充。请先与服务端核对指纹。')
              .fontSize(12)
              .fontColor($r('app.color.text_secondary'))
            if (this.mismatchError.length > 0) {
              Text('重新确认指纹失败：' + this.mismatchError)
                .fontSize(12)
                .fontColor($r('app.color.danger'))
            }
            Row({ space: 8 }) {
              Button('重新确认指纹')
                .fontSize(14)
                .fontColor(Color.White)
                .backgroundColor($r('app.color.brand'))
                .height(40)
                .borderRadius(12)
                .onClick(() => { this.resetTrustedFingerprint(); })
              Button('返回连接列表')
                .fontSize(14)
                .height(40)
                .borderRadius(12)
                .onClick(() => { this.leavePage(); })
            }
          }
        }
        .width('100%')
        .padding(12)
        .borderRadius(12)
        .backgroundColor($r('app.color.warning_surface'))
        .alignItems(HorizontalAlign.Start)
      }
      if (this.resolutionFailed) {
        Column({ space: 12 }) {
          Text('会话不可用').fontSize(16).fontWeight(FontWeight.Medium)
          Text(this.statusText).fontSize(13).textAlign(TextAlign.Center)
          Text('远程输入已禁用，避免作用到其它会话。').fontSize(12)
            .fontColor($r('app.color.text_secondary'))
          Button('返回连接列表').onClick(() => { this.leavePage(); })
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else if (this.sessionResolved) {
        Stack({ alignContent: Alignment.BottomEnd }) {
          Column() {
            Stack({ alignContent: Alignment.TopStart }) {
              if (USE_GL_RENDER) {
                // The native EGL renderer owns this surface (frames, layout,
                // vsync); the controller subclass reports surface lifetime.
                // The XComponent itself stays transparent to hit testing so
                // every pointer/touch/wheel event reaches this Column exactly
                // as it did with the Canvas.
                XComponent({ type: XComponentType.SURFACE, controller: this.glController })
                  .onLoad((): void => {
                    // Surface creation is reported through the controller;
                    // onLoad only covers runtimes that report the id here.
                    try {
                      this.attachRendererSurface(this.glController.getXComponentSurfaceId());
                    } catch (error) {
                      hilog.warn(DOMAIN, TAG, '读取 surfaceId 失败：%{public}s', String(error));
                    }
                  })
                  .onDestroy((): void => {
                    // 这个回调不带 surfaceId：用它销毁前页面记录的那个（attach 时
                    // 保存的当前绑定）。空串时 detachRendererSurface 不会调用 native。
                    this.detachRendererSurface('component-destroyed', this.glAttachedSurfaceId);
                  })
                  .width('100%')
                  .height('100%')
                  .hitTestBehavior(HitTestMode.None)
              } else {
                Canvas(this.ctx)
                  .width('100%')
                  .height('100%')
                  .draggable(false)
                  .onReady(() => {
                    this.canvasReady = true;
                  })
              }
              if (!this.cursorOverlayHidden && this.cursorPm !== undefined &&
                  this.cursorLeft >= -64) {
                Image(this.cursorPm)
                  .width(this.cursorDrawW)
                  .height(this.cursorDrawH)
                  .position({ x: this.cursorLeft, y: this.cursorTop })
                  .hitTestBehavior(HitTestMode.None)
                  .draggable(false)
              }
            }
            .width('100%')
            .height('100%')
          }
          .width('100%')
          .height('100%')
          .id('remote_area')
          .key('remote_area')
          .draggable(false)
          // Keyboard focus belongs to the IME anchor while the soft keyboard is
          // up (focusOnTouch would pull it off the anchor and break the IME
          // session). Hit testing is unaffected, so a tap still reaches the
          // remote picture exactly as before.
          .focusable(true)
          .focusOnTouch(!this.softKeyboardOpen)
          .defaultFocus(true)
          .tabIndex(0)
          .onAreaChange((oldValue: Area, newValue: Area) => {
            const width = Number(newValue.width);
            const height = Number(newValue.height);
            // The keyboard top is a screen coordinate; this origin converts it
            // to the Stack-local px the bubble clamp / shift formula use.
            try {
              const originY = this.getUIContext().vp2px(Number(newValue.globalPosition.y));
              if (originY >= 0) {
                this.remoteAreaOriginYPx = originY;
              }
            } catch (error) {
              // Keep the last known origin.
            }
            this.viewWidth = width;
            this.viewHeight = height;
            // A pure window move also fires onAreaChange; a real size change
            // only changes how the existing mirror is scaled. Resizing this
            // window does not by itself change the remote resolution (the
            // follow request below does, once it settles), so the complete
            // picture is already here: repaint it at the new scale instead of
            // asking the server for a redundant full frame. Full-frame requests
            // remain on the first frame, generation changes, desktop-size
            // changes and page re-show (those need new pixels).
            const resized = width !== this.lastAreaWidth || height !== this.lastAreaHeight;
            this.lastAreaWidth = width;
            this.lastAreaHeight = height;
            if (resized) {
              // A relayout moves the picture under the bubble / menu, so the
              // menu no longer matches its fan: close it instead of animating
              // buttons from a stale centre. layoutBubble() then re-converts the
              // normalised position for the new size (edge snapping preserved)
              // and clamps the bubble back inside the picture.
              this.closeBubbleMenu('area-resize');
              if (this.keyboardHeightPx > 0) {
                // Rotation / resize while the keyboard is up moves its top
                // edge too: re-derive the shift before re-placing the bubble.
                this.computeKeyboardShift();
              }
              this.layoutBubble();
              this.redrawAfterResize();
              if (USE_GL_RENDER) {
                this.handleViewResize();
              }
              // Ask the remote desktop to match this new picture size once the
              // drag / rotation settles. Fullscreen/maximize/rotation all go
              // through this path.
              this.scheduleResizeFollow();
            }
            this.placeCursor();
            // Window resize / rotation / fullscreen changes the picture
            // rectangle: re-apply the pointer rule for the current pointer.
            this.refreshCursorVisibility();
          })
          // Keys are handled on the page root only: key events bubble, so two
          // handlers forwarded every key twice and broke Shift combinations.
          .onAxisEvent((event: AxisEvent) => {
            this.forwardWheel(event);
          })
          .onHover((isHover: boolean, event: HoverEvent) => {
            // Raw gamepad probe: hover enter / leave (prefix hover).
            this.logGamepadHover(isHover, event);
            // The system pointer is shown outside the picture; the locally
            // drawn remote cursor must not stay behind as a ghost when the
            // pointer moves up into the bubble or its radial menu. Entering the
            // area does not by itself hide the pointer: refreshCursorVisibility()
            // hides it only when the point is on the presented picture, so the
            // black bars keep the normal cursor.
            this.pointerOverPicture = isHover;
            if (isHover && event !== undefined && typeof event.x === 'number' &&
                typeof event.y === 'number') {
              this.viewPointerX = event.x;
              this.viewPointerY = event.y;
            }
            // Entering / leaving re-asserts the process-global pointer state
            // (another session window may have left it hidden).
            this.refreshCursorVisibility(true);
          })
          .onTouch((event: TouchEvent) => {
            // Raw gamepad probe: touch press / release and hover enter / exit
            // (prefix hover); moves are not logged.
            this.logGamepadTouch(event);
            // RDP 触控屏模式: gesture ownership (all device forms; the 2in1 too).
            //  - one finger is the remote touch: every changed finger goes to
            //    the remote RDPEI channel (forwardInjectTouch), but the Down is
            //    first held for TOUCH_INJECT_TAP_WINDOW_MS so a second finger
            //    or a quick lift inside the window resolves it locally; the
            //    local press/long-press/release/double-click path below is
            //    skipped for that finger;
            //  - two fingers belong to the local view gesture (pinch /
            //    two-finger pan) exactly like in mouse mode: the event falls
            //    through to the local path below and nothing is injected;
            //  - a finger already injected when the second finger lands is
            //    cancelled (TouchCancel) at its last remote point, and the
            //    whole gesture stays excluded until every finger is up;
            //  - a TouchEvent that PC synthesized from a mouse action is not a
            //    finger at all: forwardInjectTouch drops it by its source
            //    (isPointerDerivedTouch) and the mouse path already forwarded
            //    that action, so no click is delivered twice.
            if (this.rdpTouchMode) {
              if (event.type !== TouchType.Up &&
                  event.type !== TouchType.Cancel) {
                // A Down/Move lists every finger still down; an excluded id
                // missing here has lifted, and keeping it would swallow the
                // next finger that reuses the runtime id.
                this.pruneLocalGestureIds(event);
              }
              const fingers = this.updateTouchFingers(event);
              if (fingers >= 2) {
                this.handOverInjectToLocalGesture(event);
              } else if (this.touchLocalGestureIds.size === 0) {
                if (event.type === TouchType.Down) {
                  this.pointerOverPicture = true;
                  this.refreshCursorVisibility();
                  this.closeBubbleMenu('picture-touch');
                  this.requestViewFocus();
                }
                this.forwardInjectTouch(event);
                return;
              } else if (fingers === 0) {
                // The last finger of the local gesture is up: nothing is left
                // to exclude, and the local path below closes its two-finger
                // state. The release itself was already sent when the gesture
                // was handed over.
                this.touchLocalGestureIds.clear();
              }
              // Fall through: two or more fingers, or the remaining finger of
              // the local gesture, must not inject.
            }
            // On PC one physical mouse action also produces a synthetic
            // TouchEvent. The mouse path keeps that action; only this single
            // touch is dropped (isMouseDuplicateTouch) so handling both can no
            // longer forward every click twice. Everything else runs on any
            // device: the touch path is not disabled by a mouse having been
            // seen (that is what made the PC touchscreen unable to click or
            // long-press at all).
            // Track the fingers by identifier: event.touches may be empty on
            // Up/Cancel, and the count gates the long press and the
            // three-finger block below. It is updated before the de-duplication
            // so three or more fingers always enter the block.
            const fingers = this.updateTouchFingers(event);
            if (USE_GL_RENDER) {
              if (fingers >= MIN_BLOCKED_FINGERS) {
                // Three or more fingers are the system's: no view transform,
                // and no remote pointer event from here on.
                this.enterMultiTouchBlock();
              } else if (fingers === 0) {
                // Every finger is up: a three-finger block is over.
                this.leaveMultiTouchBlock();
              }
            }
            // A mouse never produces a second finger, so only a one-finger
            // sequence can be its duplicate. The drop happens after the count
            // above so the block still works on a device with a mouse.
            if (fingers <= 1 && this.isMouseDuplicateTouch(event)) {
              return;
            }
            // Two fingers belong to the view gestures in GL mode: never forward
            // them as a remote pointer, and release a button the first finger
            // may already have pressed before the second one landed. The flag
            // clears on a fresh one-finger Down, so a stray Up ordering can
            // never let the remaining gesture finger click the remote.
            if (USE_GL_RENDER &&
                (fingers >= 2 || this.multiTouchActive || this.multiTouchBlocked)) {
              this.multiTouchActive = true;
              // No press for a gesture: a second finger cancels the pending
              // press and long-press timer, and a press already sent is
              // released here.
              this.cancelLongPress('multi-finger');
              this.abortSingleFingerInput();
              this.resetTouchPressState();
              const freshSingleDown = !this.multiTouchBlocked &&
                event.type === TouchType.Down && fingers === 1;
              if (!freshSingleDown) {
                if (!this.multiTouchBlocked && fingers === 0) {
                  this.multiTouchActive = false;
                  // A menu-dismiss sequence interrupted by extra fingers ends
                  // here; do not keep swallowing later taps.
                  this.clearBubbleMenuDismissSwallow('multi-finger');
                }
                return;
              }
              // A new one-finger touch starts here: the gesture is over.
              this.multiTouchActive = false;
            }
            // A press that dismisses an open radial menu belongs to the local
            // menu only: swallow this whole one-finger sequence (down, every
            // move, and the release) so the remote pointer never sees the
            // dismissal click. With no menu open, the path below is unchanged.
            const menuDismissTouch = this.bubbleMenuDismissSwallowTouch ||
              ((this.bubbleMenuVisible || this.bubbleMenuDismissSwallowMouse) &&
               event.type === TouchType.Down);
            if (menuDismissTouch) {
              const firstSwallowedEvent = !this.bubbleMenuDismissSwallowTouch;
              if (firstSwallowedEvent) {
                hilog.debug(DOMAIN, TAG,
                  '菜单收起吞掉触摸 type=%{public}s fingers=%{public}d',
                  Remote.touchTypeName(event.type), fingers);
                if (this.bubbleMenuVisible) {
                  this.closeBubbleMenu('picture-touch');
                }
                // A touch on remote_area: let the position rule decide whether
                // the local cursor belongs here (black bars keep it hidden).
                this.pointerOverPicture = true;
                this.refreshCursorVisibility();
                this.requestViewFocus();
              }
              this.bubbleMenuDismissSwallowTouch = true;
              // Every event of the swallowed sequence resets the lost-release
              // fuse; silence for BUBBLE_MENU_DISMISS_TIMEOUT_MS clears it.
              this.armBubbleMenuDismissTimeout();
              // Drop any pending local press; it must not become a click.
              this.cancelLongPress('menu-dismiss');
              this.abortSingleFingerInput();
              this.resetTouchPressState();
              if (event.type === TouchType.Up ||
                  event.type === TouchType.Cancel || fingers === 0) {
                this.clearBubbleMenuDismissSwallow('touch-release');
              }
              return;
            }
            if (event.touches.length > 0) {
              this.lastTouchX = event.touches[0].x;
              this.lastTouchY = event.touches[0].y;
              this.viewPointerX = this.lastTouchX;
              this.viewPointerY = this.lastTouchY;
              this.pointerOverPicture = true;
              // Move the local cursor now, not on the next poll; the visibility
              // follows the picture rectangle (black bars show nothing local).
              this.placeCursor();
              this.refreshCursorVisibility();
            }
            if (event.type === TouchType.Down) {
              // A touch on the picture means the pointer is no longer over the
              // bubble / menu: restore the local cursor and retract an open
              // menu. This stays inside the existing touch path; no pointer
              // event is added or removed by it.
              this.pointerOverPicture = true;
              this.refreshCursorVisibility();
              this.closeBubbleMenu('picture-touch');
              this.requestViewFocus();
              // Do not press yet: this touch may still become a pinch, a tap
              // or a long press. The mask-0 move keeps the remote pointer (and
              // its hover) where the press will happen.
              this.sendPointerAt(this.lastTouchX, this.lastTouchY, 0);
              this.armLongPress();
            } else if (event.type === TouchType.Move) {
              if (this.longPressFired) {
                // The right click already went out on the timer: send nothing
                // at all until the finger lifts (the local cursor above still
                // follows the finger).
                return;
              }
              if (this.pressPending && this.exceedsTapSlop()) {
                // The finger travelled: this is a drag, not a tap or a long
                // press. Press the left button first so the move below drags
                // with it held.
                this.sendDeferredPress();
              }
              this.sendPointerAt(this.lastTouchX, this.lastTouchY, this.pressedMask);
            } else if (event.type === TouchType.Up) {
              if (this.longPressFired) {
                // The right click was already sent when the timer expired;
                // this touch must not add a left click on release.
                hilog.debug(DOMAIN, TAG, '长按右键抬手，不补发指针事件');
              } else if (this.pressPending) {
                // Quick tap: lifted before the long-press timer and never
                // moved past the slop, so no press went out yet. Send press +
                // release now so the tap still clicks exactly once.
                this.cancelLongPress('tap');
                this.pointerDown(this.lastTouchX, this.lastTouchY, 1);
                this.pointerUp(this.lastTouchX, this.lastTouchY, true);
                // Only a completed single-finger tap is what the soft keyboard
                // shift follows; a drag, long press or two-finger gesture is
                // not recorded.
                this.recordRemoteTap(this.lastTouchY);
              } else if (this.pressSent) {
                this.pointerUp(this.lastTouchX, this.lastTouchY, true);
              }
              this.resetTouchPressState();
            } else if (event.type === TouchType.Cancel) {
              // A cancelled touch must not turn into a click or a right click.
              this.cancelLongPress('cancel');
              this.pointerUp(this.lastTouchX, this.lastTouchY, true);
              this.resetTouchPressState();
            }
          })
          .onMouse((event: MouseEvent) => {
            // UI-lag probe: read the event's own stamp first. It only counts
            // (and closes a window at most every 5 s); the pointer path below
            // is untouched.
            this.probeInputLag(event);
            // Raw gamepad probe: mouse press / release only (prefix mouse).
            this.logGamepadMouse(event);
            if (!this.hasMouse) {
              this.hasMouse = true;
              hilog.debug(DOMAIN, TAG,
                '首个真实鼠标事件 action=%{public}d x=%{public}d y=%{public}d：触摸路径不再整体禁用（只按时间/距离丢弃本次合成触摸）',
                event.action, Math.round(event.x), Math.round(event.y));
            }
            // Remember where and when the mouse last acted: the synthetic touch
            // derived from this action is recognised by these two, see
            // isMouseDuplicateTouch().
            this.lastMouseEventMs = Date.now();
            this.lastMouseX = event.x;
            this.lastMouseY = event.y;
            // Any press or long-press still waiting for the touch must not fire
            // once the mouse owns this action.
            this.cancelLongPress('mouse');
            if (event.action === MouseAction.Press) {
              // Diagnostic for the "first click after the menu closed" report:
              // this line proves whether the press reached this page and which
              // local state (menu / swallow / pressed) saw it.
              hilog.debug(DOMAIN, TAG,
                '鼠标按下 x=%{public}d y=%{public}d menu=%{public}s swallow=%{public}s/%{public}s pressed=%{public}d',
                Math.round(event.x), Math.round(event.y), String(this.bubbleMenuVisible),
                String(this.bubbleMenuDismissSwallowTouch),
                String(this.bubbleMenuDismissSwallowMouse), this.pressedMask);
            }
            // A mouse press that dismisses an open menu is consumed: neither it
            // nor its moves and release may reach the remote pointer, and they
            // must not move the locally drawn remote cursor either. Without an
            // open menu the existing press/move/release path is unchanged.
            const menuDismissPress = event.action === MouseAction.Press &&
              (this.bubbleMenuVisible || this.bubbleMenuDismissSwallowTouch);
            if (menuDismissPress) {
              hilog.debug(DOMAIN, TAG,
                '菜单收起吞掉鼠标按下 x=%{public}d y=%{public}d',
                Math.round(event.x), Math.round(event.y));
              this.closeBubbleMenu('picture-press');
              this.bubbleMenuDismissSwallowMouse = true;
              this.armBubbleMenuDismissTimeout();
              // Focus normally follows touch, not mouse clicks, so grab it here;
              // otherwise key events never reach onKeyPreIme.
              this.requestViewFocus();
              this.cancelLongPress('menu-dismiss');
              this.abortSingleFingerInput();
              this.resetTouchPressState();
              return;
            }
            if (this.bubbleMenuDismissSwallowMouse) {
              // A swallowed move must not update viewPointerX/Y: the poll's
              // placeCursor() would then draw the local cursor away from the
              // remote pointer, which never moved.
              if (event.action === MouseAction.Release) {
                this.clearBubbleMenuDismissSwallow('mouse-release');
              } else {
                this.armBubbleMenuDismissTimeout();
              }
              return;
            }
            this.viewPointerX = event.x;
            this.viewPointerY = event.y;
            // The pointer is over remote_area; only the presented picture
            // hides the system pointer (the black bars keep the normal one).
            this.pointerOverPicture = true;
            this.refreshCursorVisibility();
            // The local cursor follows every pointer event; the poll only acts
            // as the fallback for server-side shape/size changes.
            this.placeCursor();
            if (event.action === MouseAction.Press) {
              if (this.pressedMask !== 0) {
                // A second physical press cannot arrive before the previous
                // release; that release must have been lost. Release the stale
                // button explicitly instead of letting pointerDown() silently
                // drop this press (which is exactly a "first click does
                // nothing, second works" symptom).
                hilog.debug(DOMAIN, TAG,
                  '鼠标按下发现上次抬起丢失，先释放旧按键 pressed=%{public}d',
                  this.pressedMask);
                this.abortSingleFingerInput();
              }
              this.requestViewFocus();
              this.pointerDown(event.x, event.y, Remote.buttonMask(event.button));
            } else if (event.action === MouseAction.Release) {
              this.pointerUp(event.x, event.y, false);
            } else {
              this.sendPointerAt(event.x, event.y, this.pressedMask);
            }
          })
          // Gestures on the picture area, all in one parallel group:
          //  - the one-finger pan only consumes drags so the system does not
          //    treat a drag on the remote desktop as moving the app window
          //    (its handlers stay empty on purpose);
          //  - two-finger pinch/drag drive the native view transform (GL mode;
          //    the handlers are inert on the Canvas path). Pinch zooms about
          //    the pinch centre, the two-finger pan moves the picture, and both
          //    are clamped again natively. Gesture recognizers do not consume
          //    the single-finger/mouse remote pointer events: onTouch/onMouse
          //    keep their existing paths.
          //  - three or more fingers are ignored: a recognizer may keep
          //    reporting while extra fingers are down, so every handler checks
          //    multiTouchBlocked AND the finger count itself (blockGestureOnExtraFingers),
          //    which does not depend on the touch path having run.
          .parallelGesture(
            GestureGroup(GestureMode.Parallel,
              PanGesture({ fingers: 1, distance: 1 })
                .onActionStart(() => {})
                .onActionUpdate(() => {})
                .onActionEnd(() => {}),
              PinchGesture({ fingers: 2, distance: 1 })
                .onActionStart((event: GestureEvent) => { this.onPinchStart(event); })
                .onActionUpdate((event: GestureEvent) => { this.onPinchUpdate(event); })
                .onActionEnd((event: GestureEvent) => { this.onPinchEnd(event); })
                .onActionCancel((event: GestureEvent) => { this.onPinchEnd(event); }),
              PanGesture({ fingers: 2, distance: 1 })
                .onActionStart((event: GestureEvent) => { this.onTwoFingerPanStart(event); })
                .onActionUpdate((event: GestureEvent) => { this.onTwoFingerPanUpdate(event); })
                .onActionEnd((event: GestureEvent) => { this.onTwoFingerPanEnd(event); })
                .onActionCancel((event: GestureEvent) => { this.onTwoFingerPanEnd(event); })
            )
          )
          // Secondary UI only: the Canvas stays mounted underneath while the
          // first frame is on its way. A failed session is not "waiting" any
          // more: the interactive failure overlay below replaces this hint.
          // reconnectingHintVisible suppresses the generic hint for Sunshine
          // (the centred reconnect note below says the same thing, once).
          // streamPaused also uses this overlay (the last frame is still on
          // screen, but the stream is deliberately stopped while the app is in
          // the background). The host-busy card below replaces this hint while
          // confirm-required is waiting for an answer.
          if ((!this.canvasShown || this.streamPaused) && !this.failureVisible &&
              !this.reconnectingHintVisible && !this.needsConfirm) {
            Column({ space: 12 }) {
              LoadingProgress().width(36).height(36)
              // While pairing the stream is really waiting for the host's web
              // page to confirm the generated code (up to 5 minutes): say so
              // instead of a misleading 等待首帧…. A Sunshine connecting step
              // (connectingHint, e.g. the host launching the app) is said here too.
              Text(this.streamPaused ? '已暂停（应用在后台）'
                : (this.connectingHint.length > 0 ? this.connectingHint
                  : (this.needsPairing ? '等待网页端确认配对码…'
                    : (this.needsTrust ? '等待身份确认' : '等待首帧…')))).fontSize(16)
            }
            .width('100%')
            .height('100%')
            .justifyContent(FlexAlign.Center)
            .hitTestBehavior(HitTestMode.None)
          }
          // Sunshine only: the host runs another app and the backend waits for
          // the user's answer (state=confirm-required, status.confirm). A
          // central interactive card in the same overlay style as the failure
          // panel, so it works both before the first frame and over the last
          // rendered frame, on PC and phone. It swallows taps outside its two
          // buttons so a click cannot reach the remote picture underneath.
          if (this.needsConfirm) {
            Column({ space: 18 }) {
              Text('主机正在运行：' + this.confirmRunningAppName)
                .fontSize(16)
                .fontColor(Color.White)
                .textAlign(TextAlign.Center)
                .width('100%')
                .constraintSize({ maxWidth: 520 })
              Text('启动「' + this.confirmTargetAppName +
                '」需要先结束主机上正在运行的应用。是否继续？')
                .fontSize(14)
                .fontColor(Color.White)
                .textAlign(TextAlign.Center)
                .width('100%')
                .constraintSize({ maxWidth: 520 })
              Row({ space: 12 }) {
                Button('结束并启动')
                  .fontSize(14)
                  .fontColor(Color.White)
                  .backgroundColor($r('app.color.brand'))
                  .height(40)
                  .borderRadius(12)
                  .focusable(false)
                  .enabled(!this.confirmBusy)
                  .onClick(() => { this.answerSunshineConfirm(true); })
                Button('取消')
                  .fontSize(14)
                  .height(40)
                  .borderRadius(12)
                  .focusable(false)
                  .enabled(!this.confirmBusy)
                  .onClick(() => { this.answerSunshineConfirm(false); })
              }
            }
            .width('100%')
            .height('100%')
            .padding({ left: 24, right: 24 })
            .justifyContent(FlexAlign.Center)
            .backgroundColor('rgba(0,0,0,0.55)')
            .focusable(false)
            .onClick(() => {})
          }
          // Sunshine only: the picture has been continuously black for >= 3 s,
          // usually because the host console has no logged-in session (an RDP
          // session moved it away). A top overlay, so the picture layout (and
          // therefore the remote resize follow) is untouched and the floating
          // bubble / radial menu at the bottom-right stays clear. It swallows
          // its own clicks so a tap cannot reach the remote picture; 知道了
          // dismisses it for this session window and pictureBlack=false hides it.
          if (this.pictureBlackHintVisible) {
            Row({ space: 12 }) {
              Text('画面持续全黑：主机的控制台上可能没有登录会话（例如正被远程桌面占用）。' +
                '请在主机上断开远程桌面或重新登录到控制台后重试。')
                .fontSize(13)
                .fontColor(Color.White)
                .layoutWeight(1)
              Button('知道了')
                .fontSize(13)
                .fontColor(Color.White)
                .backgroundColor('#33FFFFFF')
                .height(32)
                .borderRadius(8)
                .focusable(false)
                .onClick(() => { this.dismissPictureBlackHint(); })
            }
            .width('100%')
            .padding({ left: 12, right: 12, top: 10, bottom: 10 })
            .backgroundColor('#E6202124')
            .position({ x: 0, y: 0 })
            .focusable(false)
            .onClick(() => {})
          }
          // Sunshine only: a dropped stream is being re-established in the
          // background while the last frame stays on screen. A centred, small,
          // hit-test-transparent note (spinner + text) explains the frozen
          // picture; applyStatus turns it off as soon as the state changes.
          if (this.reconnectingHintVisible) {
            Column() {
              Row({ space: 8 }) {
                LoadingProgress().width(22).height(22).color(Color.White)
                // A requested resolution change restarts the stream; say so
                // instead of the generic reconnect wording.
                Text(this.reconnectingResizeHint ? '正在按窗口调整分辨率…' : '正在重新连接…')
                  .fontSize(14)
                  .fontColor(Color.White)
              }
              .padding({ left: 16, right: 16, top: 10, bottom: 10 })
              .backgroundColor('#B3202124')
              .borderRadius(12)
            }
            .width('100%')
            .height('100%')
            .justifyContent(FlexAlign.Center)
            .hitTestBehavior(HitTestMode.None)
            .focusable(false)
          }
          // Terminal failure overlay: works both before the first frame and over
          // the last rendered frame (a taken-over session never gets a new
          // one). It is interactive, unlike the old plain failure text.
          //
          // Every overlay control below (this failure overlay and its buttons,
          // the floating bubble and its radial menu buttons) is explicitly
          // .focusable(false). They are driven only by clicks / gestures / hover
          // and never need focus; without this they become the page's only
          // focusable small controls, so the system draws its blue focus box
          // around them whenever the page / window regains focus, and clicking
          // one then also moves keyboard focus off remote_area / page_root,
          // which is what onKeyPreIme listens on. The two keyboard entry points
          // keep their focus attributes unchanged.
          if (this.failureVisible) {
            Column({ space: 18 }) {
              Text('连接已断开：' + this.failureDetail)
                .fontSize(16)
                .fontColor(Color.White)
                .textAlign(TextAlign.Center)
                .width('100%')
                .constraintSize({ maxWidth: 520 })
              Row({ space: 12 }) {
                Button('重新连接')
                  .fontSize(14)
                  .fontColor(Color.White)
                  .backgroundColor($r('app.color.brand'))
                  .height(40)
                  .borderRadius(12)
                  .focusable(false)
                  .onClick(() => { this.retryFromFailure(); })
                Button('返回连接列表')
                  .fontSize(14)
                  .height(40)
                  .borderRadius(12)
                  .focusable(false)
                  .onClick(() => { this.leavePage(); })
              }
            }
            .width('100%')
            .height('100%')
            .padding({ left: 24, right: 24 })
            .justifyContent(FlexAlign.Center)
            .backgroundColor('rgba(0,0,0,0.55)')
            .focusable(false)
            // Swallow taps outside the two buttons so a click cannot fall
            // through onto the remote picture underneath.
            .onClick(() => {})
          }
          // ---- Info panel ---------------------------------------------------
          // Also a SIBLING of remote_area (see above) and hit-test transparent:
          // it never steals input from the picture.
          if (this.infoPanelVisible) {
            this.infoPanel()
          }
          // ---- 录屏 indicator ------------------------------------------------
          // Small top-left chip: red dot + elapsed while recording, and only
          // the chip itself is hit-testable (a tap on it stops the recording);
          // the 「正在保存…」 chip never intercepts picture gestures.
          if (this.recordingActive) {
            Row({ space: 6 }) {
              Row() {
              }
              .width(8)
              .height(8)
              .borderRadius(4)
              .backgroundColor($r('app.color.danger'))
              Text(formatRecordingElapsed(this.recordingElapsedMs))
                .fontSize(11)
                .fontColor('#F2F2F2')
                .fontFamily('monospace')
                .fontFeature('"tnum" on')
            }
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .backgroundColor('#B3202124')
            .borderRadius(8)
            .border({ width: 1, color: '#33FFFFFF' })
            .shadow({ radius: 4, color: '#66000000', offsetY: 1 })
            .position({ x: 8, y: 8 })
            .focusable(false)
            .onClick(() => { this.stopRecordingFlow(); })
          } else if (this.recordingFinalizing || this.recordingSaving) {
            Row() {
              Text('正在保存…')
                .fontSize(11)
                .fontColor('#F2F2F2')
            }
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .backgroundColor('#B3202124')
            .borderRadius(8)
            .border({ width: 1, color: '#33FFFFFF' })
            .shadow({ radius: 4, color: '#66000000', offsetY: 1 })
            .position({ x: 8, y: 8 })
            .focusable(false)
            .hitTestBehavior(HitTestMode.None)
          }
          // ---- System soft keyboard anchor ----------------------------------
          // The IME client needs a focused node, and this page has no editable
          // component, so this invisible full-size node stands in for one: it
          // never paints, never takes a hit (HitTestMode.None), never takes the
          // default focus, and is the only focusable sibling below the bubble
          // and its menu (which stay on top and keep the pointer). It sits
          // after the picture and the overlays so the existing layer order is
          // untouched.
          Stack() {
          }
          .width('100%')
          .height('100%')
          .hitTestBehavior(HitTestMode.None)
          .focusable(true)
          .defaultFocus(false)
          .id('ime_anchor')
          // ---- Floating bubble and radial menu ----------------------------
          // Everything below is a SIBLING of remote_area inside this Stack, so
          // its mouse/touch events are hit-tested here and never enter the
          // remote pointer/key paths bound to remote_area or the page root.
          //
          // Tap = open / close the fan; drag past BUBBLE_DRAG_SLOP_VP = move the
          // bubble. Tap and pan are an exclusive gesture group, so a tap can
          // never drag and a drag can never tap. On release near an edge the
          // bubble snaps to it with its centre 10 vp inside, so the visible shape
          // is a large part-circle clear of the window-resize border.
          //
          // The bubble's position is normalised page state (bubbleFx / bubbleFy)
          // converted with the current picture size; a new session starts
          // bottom-right, fully visible, 24 vp clear of both edges.
          if (this.bubblePlaced) {
            Stack({ alignContent: Alignment.Center }) {
              this.bubbleGlyph()
            }
            .width(BUBBLE_DIAMETER_VP)
            .height(BUBBLE_DIAMETER_VP)
            .borderRadius(BUBBLE_RADIUS_VP)
            .backgroundColor('#B3202124')
            .border({
              width: 1,
              color: this.bubbleMenuVisible ? '#B3FFFFFF' : '#66FFFFFF'
            })
            .shadow({ radius: 6, color: '#55000000', offsetY: 1 })
            .opacity(this.bubbleOpacity())
            .position({
              x: this.bubbleCenterX() - BUBBLE_RADIUS_VP,
              y: this.bubbleCenterY() - BUBBLE_RADIUS_VP
            })
            .focusable(false)
            .onHover((isHover: boolean) => {
              this.onBubblePointerHover('bubble', isHover);
            })
            .onTouch((event: TouchEvent) => {
              // Visual feedback only: the gesture group below owns tap / drag.
              if (event.type === TouchType.Down) {
                this.bubblePressed = true;
                this.cursorOverlayHidden = true;
                this.cancelBubbleMenuHide();
              } else if (event.type === TouchType.Up ||
                         event.type === TouchType.Cancel) {
                this.bubblePressed = false;
              }
            })
            .gesture(
              GestureGroup(GestureMode.Exclusive,
                TapGesture({ count: 1, fingers: 1, distanceThreshold: BUBBLE_DRAG_SLOP_VP })
                  .onAction(() => {
                    this.onBubbleTap();
                  }),
                PanGesture({ fingers: 1, distance: BUBBLE_DRAG_SLOP_VP })
                  .onActionStart(() => {
                    this.onBubbleDragStart();
                  })
                  .onActionUpdate((event: GestureEvent) => {
                    this.onBubbleDragUpdate(event.offsetX, event.offsetY);
                  })
                  .onActionEnd(() => {
                    this.onBubbleDragEnd();
                  })
                  .onActionCancel(() => {
                    this.onBubbleDragEnd();
                  })
              )
            )
          }
          if (this.bubbleMenuVisible && this.bubbleMenuAngles.length > 0) {
            // The fan is computed so every button circle stays fully inside the
            // picture. Main ring: [键盘?, 全屏?, 设置 ▸] — at most three entries
            // (model/BubbleMenu.ets), so three slots. The 设置 sub-fan is a
            // separate if-branch (same anchor, main ring hidden), so switching
            // fans plays the same 200 ms retract/pop-out transition as
            // open/close; it is the only layer with up to five entries.
            if (this.bubbleMenuSubmenu === '') {
              this.bubbleMenuButton(0)
              if (this.bubbleMenuAngles.length > 1) {
                this.bubbleMenuButton(1)
              }
              if (this.bubbleMenuAngles.length > 2) {
                this.bubbleMenuButton(2)
              }
            } else {
              // Sub-fan: icons only, no text labels (2026-11-29 user request);
              // the switch state itself is shown by the highlighted button.
              this.bubbleMenuButton(0)
              if (this.bubbleMenuAngles.length > 1) {
                this.bubbleMenuButton(1)
              }
              if (this.bubbleMenuAngles.length > 2) {
                this.bubbleMenuButton(2)
              }
              if (this.bubbleMenuAngles.length > 3) {
                this.bubbleMenuButton(3)
              }
              if (this.bubbleMenuAngles.length > 4) {
                this.bubbleMenuButton(4)
              }
            }
          }
          // ---- 录制设置 overlay ---------------------------------------------
          // Page-drawn small panel in the same style as the info panel / menu,
          // centred over a dim backdrop that swallows taps so a click cannot
          // reach the remote picture while the panel is open.
          if (this.recordingSetupVisible) {
            Column() {
              Column({ space: 14 }) {
                Text('录屏')
                  .fontSize(16)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(Color.White)
                if (this.recordingRemoteAudioAvailable()) {
                  Row({ space: 8 }) {
                    Checkbox()
                      .select(this.recordingWantRemoteAudio)
                      .selectedColor($r('app.color.brand'))
                      .unselectedColor('#99FFFFFF')
                      .onChange((checked: boolean) => {
                        this.recordingWantRemoteAudio = checked;
                        this.syncRecordingStemsAvailability();
                      })
                    Text('远程主机音频')
                      .fontSize(14)
                      .fontColor(Color.White)
                  }
                  .width('100%')
                }
                Row({ space: 8 }) {
                  Checkbox()
                    .select(this.recordingWantMicrophone)
                    .selectedColor($r('app.color.brand'))
                    .unselectedColor('#99FFFFFF')
                    .onChange((checked: boolean) => {
                      this.recordingWantMicrophone = checked;
                      this.syncRecordingStemsAvailability();
                    })
                  Text('本地麦克风')
                    .fontSize(14)
                    .fontColor(Color.White)
                }
                .width('100%')
                Row({ space: 8 }) {
                  Checkbox()
                    .select(this.recordingWantStems)
                    .selectedColor($r('app.color.brand'))
                    .unselectedColor('#99FFFFFF')
                    .enabled(this.recordingStemsAvailable())
                    .onChange((checked: boolean) => {
                      this.recordingWantStems = checked;
                    })
                  Text('分轨录音（远程 / 麦克风 / 混轨）')
                    .fontSize(14)
                    .fontColor(Color.White)
                }
                .width('100%')
                .opacity(this.recordingStemsAvailable() ? 1 : 0.4)
                Row({ space: 12 }) {
                  Button('开始录制')
                    .fontSize(14)
                    .fontColor(Color.White)
                    .backgroundColor($r('app.color.brand'))
                    .height(40)
                    .borderRadius(12)
                    .layoutWeight(1)
                    .focusable(false)
                    .onClick(() => {
                      this.startRecordingFromSetup().catch((error: Error): void => {
                        hilog.warn(DOMAIN, TAG, '录屏启动流程异常：%{public}s', String(error));
                      });
                    })
                  Button('取消')
                    .fontSize(14)
                    .height(40)
                    .borderRadius(12)
                    .layoutWeight(1)
                    .focusable(false)
                    .onClick(() => { this.closeRecordingSetup(); })
                }
                .width('100%')
              }
              .width('86%')
              .constraintSize({ maxWidth: 320 })
              .padding(16)
              .borderRadius(12)
              .backgroundColor('#E6202124')
              .border({ width: 1, color: '#33FFFFFF' })
              .shadow({ radius: 6, color: '#66000000', offsetY: 2 })
              .alignItems(HorizontalAlign.Start)
              .focusable(false)
              .onClick(() => {})
            }
            .width('100%')
            .height('100%')
            .justifyContent(FlexAlign.Center)
            .alignItems(HorizontalAlign.Center)
            .backgroundColor('rgba(0,0,0,0.55)')
            .focusable(false)
            .onClick(() => {})
          }
        }
        .width('100%')
        .layoutWeight(1)
        // The soft keyboard does not resize this page, so the picture (with the
        // overlays, bubble and fan inside this Stack) is translated up by the
        // shift computed for the last tap. translate is a render transform: it
        // does not re-layout the picture or trigger the onAreaChange resize
        // follow. On a PC keyboardShiftPx stays 0, so this is a no-op.
        .translate({ y: -this.keyboardShiftVp() })
      } else {
        Column({ space: 12 }) {
          LoadingProgress().width(36).height(36)
          Text(this.statusText).fontSize(16)
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      }
    }
      .width('100%')
      .height('100%')
      .backgroundColor($r('app.color.page_background'))
      .alignItems(HorizontalAlign.Start)
      // The page root is the only keyboard entry point. onKeyPreIme runs
      // before the input method and before onKeyEvent; returning true from it
      // consumes the key there, so there must be no second (onKeyEvent)
      // forwarding path or every key would be sent twice. The onKeyEvent below
      // is the raw gamepad probe: it only logs and consumes controller keys and
      // never forwards a key, so it cannot double-send anything.
      .id('page_root')
      .key('page_root')
      .focusable(true)
      .defaultFocus(true)
      // One focus group for the session page; arrow keys must not step focus out
      // of it (belt and braces: the probe also consumes every controller key).
      .focusScopeId('session', true, false)
      .onKeyEvent((event: KeyEvent): boolean => this.handleGamepadProbeKey(event))
      .onFocusAxisEvent((event: FocusAxisEvent): void => this.handleGamepadAxisProbe(event))
      .onKeyPreIme((event: KeyEvent): boolean => this.handleKeyPreIme(event))
  }
}
