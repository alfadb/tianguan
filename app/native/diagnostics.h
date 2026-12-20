// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>
#include <cstddef>
namespace tianguan {
std::string runDiagnostics();
// ArkTS-side diagnostic logging (ArkTS `hilog.*` is invisible on non-debug device
// builds while native OH_LOG_Print is not). Writes tag + message at W level;
// tag <= 256 and message <= 1024 bytes, NUL cuts short, empty input is ignored.
// Never throws.
void logLine(const std::string& tag, const std::string& message);
std::string runNetworkTest(const std::string& dataDir);

// Multi-session API (docs/napi-contract.md). Every runtime call takes the
// sessionId returned by createSession().
std::string createSession(const std::string& optionsJson);
// Non-blocking close (F7): removes the session from the registry, sets stop,
// shuts the socket down (waking a blocked read) and hands the thread join to a
// detached reaper thread. Returns "CLOSED" immediately; it never waits for the
// session thread, whose getaddrinfo() cannot be cancelled. "INVALID_SESSION"
// when the id is not (or no longer) in the registry.
std::string closeSession(const std::string& sessionId);
// Number of closed sessions whose thread has not been reaped yet: the quit
// flow polls this until 0 or a deadline and then terminates. The value is a
// snapshot; it never blocks and may stay > 0 for as long as getaddrinfo() runs.
// A process that exits with reapers still running is safe: a reaper only owns
// its session object and a process-lifetime counter, so process teardown simply
// kills it.
size_t pendingCloses();
std::string listSessions();
std::string sessionStatus(const std::string& sessionId);
std::string reconnectSession(const std::string& sessionId);
// Drops this session's expected/observed fingerprint and reconnects through the
// same generation-bumping trigger as reconnectSession(): the next attempt runs
// with no pin, stops at state=trust-required and reports the fingerprint the
// server presents now. Allowed in any phase; returns "OK" or "INVALID_SESSION".
// It trusts nothing and never touches the ArkTS trust store: the user still has
// to confirm, and the UI still saves the pin and calls reconnectSession().
std::string forgetTrustedFingerprint(const std::string& sessionId);
// Sunshine only, pairing contract (matches upstream Moonlight: the client shows
// the code, the user enters it on the host):
//   * when a session needs pairing it enters state=pairing-required; the native
//     backend generates a 4-digit decimal code (0000-9999, leading zeros kept)
//     from a CSPRNG and exposes it as statusJson().pairing.pin together with
//     pairing.host / pairing.appVersion / pairing.reason
//     (not-paired | host-revoked | certificate-changed | pair-failed);
//   * the phase stays pairing-required for the whole in-flight /pair request
//     (Sunshine hangs getservercert until the user submits the same code on the
//     host's PIN page); on success it moves to connecting -> connected;
//   * pairing is fully automatic: before pairing the backend deletes the host's
//     local pin record (if any) and generates a fresh client identity for that
//     host, so a host that removed this device, a host whose certificate changed,
//     and a client whose local record was lost all recover without any manual
//     "forget pairing" action. Every automatic re-code retry (max 3) rotates the
//     identity again, so records left on the host by a half-finished attempt
//     belong to an old certificate;
//   * on a wrong code or a timeout the backend automatically generates and shows
//     a NEW code and retries without user action; consecutive transport failures
//     still end in failed/network; the getservercert wait stays 5 minutes;
//   * there is no client-side PIN entry or "forget pairing" API (submitPin and
//     forgetSunshinePairing were removed) and the code is never logged.
// Sunshine only: hide/show the host's cursor ("local cursor" mode). Sunshine draws
// its cursor inside the video, so the client hides it with the Ctrl+Alt+Shift+N
// shortcut and shows its own. The host state is process-global and cannot be
// queried, so the client records it (statusJson().remoteCursorHidden) and ArkTS
// persists it; it goes back to "shown" when Sunshine restarts. Returns true when
// the request is satisfied or accepted; false for an unknown / non-Sunshine /
// not-connected session (in the not-connected case the desired state is still
// recorded and sent once the connection is established).
// force == true (the user flipped the UI switch): skip the recorded-state
// comparison and always send one toggle, recording `hidden` once it is sent — the
// record may be inverted, so comparing would leave the switch stuck. force ==
// false (default, automatic alignment on connect): only send when the record
// differs. Returns false for an unknown / non-Sunshine / not-connected session.
bool setRemoteCursorHidden(const std::string& sessionId, bool hidden,
                           bool force = false);

// Sunshine / RDP: session-level "audio muted" flag. Default false (audio on); it
// survives reconnects and generation changes, is not persisted (it dies with the
// session) and is not a createSession() option. Returns true when the session
// exists and its protocol is sunshine or rdp -- also when not connected: the
// value is recorded and every later connection attempt applies it. Returns false
// for an unknown or VNC session and does nothing in that case.
bool setAudioMuted(const std::string& sessionId, bool muted);

// Writes the pending region or a full BGRA_8888 frame into dst. Returns JSON
// metadata, "NONE" when there is nothing newer than afterVersion, or
// "ERROR:BUFFER_TOO_SMALL" without touching dst.
// afterVersion is the version of the last successful handoff to this consumer.
// A partial region is only safe when it matches: it is then the union of all
// changes committed since, cut out of the full mirror. Any other value (missed
// handoff, reconnect, resize, first call) makes this return the whole mirror.
std::string takeFrame(const std::string& sessionId, void* dst, size_t capacity,
                      int afterVersion, bool forceFull);

// Struct form of takeFrame() for in-process consumers (the native GL
// renderer): identical lock, delivery semantics and baseline, but no JSON.
// The status tells the caller which takeFrame() string the answer would be.
struct FrameGrab {
  bool delivered = false;  // pixels were copied into dst
  bool full = false;       // the copy covers the whole mirror
  int x = 0, y = 0, w = 0, h = 0;  // rectangle copied into dst (packed rows)
  int version = 0;         // mirror version after this grab
  int generation = 0;      // connection that produced that version
  int fbWidth = 0, fbHeight = 0;   // current mirror geometry
  // steady_clock microseconds (since epoch) of the commit that produced this
  // version, 0 when the producer does not timestamp frames. A consumer computes
  // lag = now - commitTimeUs; the value is only meaningful together with the
  // same clock (render.h's RenderFramePerf.lagAvgMs). Sunshine commits set it.
  long long commitTimeUs = 0;
};
enum FrameGrabStatus {
  FrameGrabNone,            // "NONE"
  FrameGrabDelivered,       // metadata above is valid
  FrameGrabInvalidSession,  // "INVALID_SESSION"
  FrameGrabTooSmall         // "ERROR:BUFFER_TOO_SMALL"
};
// Optional per-call timings for a timing consumer (the native renderer's
// per-second summary). Filled only when the out pointer is non-null; the
// measurement adds two clock reads and no synchronization.
struct FrameGrabTiming {
  long long lockWaitUs = 0;  // waiting for the pix mutex
  long long copyUs = 0;      // copying the rectangle into dst (0 on no copy)
};
FrameGrabStatus takeFrameStruct(const std::string& sessionId, void* dst,
                                size_t capacity, int afterVersion, bool forceFull,
                                FrameGrab& out, FrameGrabTiming* timing = nullptr);
// Copies that session's current cursor image (RGBA_8888) into dst and returns
// the number of bytes written; 0 when the session has no cursor image.
size_t copyCursorFor(const std::string& sessionId, void* dst, size_t capacity);
std::string sendPointer(const std::string& sessionId, int x, int y, int mask);
// RDP only (MS-RDPEI): queues one finger of the RDP touch channel. phase
// 0 = down, 1 = move, 2 = up, 3 = cancel; id 0..254 is the RDPEI externalId
// (only a label FreeRDP stores next to its internal contact slot — the wire
// contactId is the slot index and is chosen by FreeRDP); x/y are desktop
// pixels. Down/up/cancel are never merged or dropped; only consecutive moves
// of the same finger coalesce. Returns "QUEUED" / "COALESCED",
// "NOT_CONNECTED", "NOT_READY" (the RDPEI channel is not established yet),
// "INVALID_SESSION", "UNSUPPORTED" (non-RDP session) or "FAIL touch: ...".
// The session thread sends it through the RDPEI channel; a missing channel is
// reported, never degraded to a mouse click.
std::string sendTouch(const std::string& sessionId, int phase, int id, int x,
                      int y);
std::string sendKey(const std::string& sessionId, int keysym, int pressed);
// Sends a whole already-composed UTF-8 string (the result of the phone IME
// committing a composition) as keyboard input. NUL bytes are filtered, the
// text must be valid UTF-8, and the filtered byte length is capped at 64 KiB.
// It is enqueued like a key event and forwarded by the session thread: VNC
// sends one Unicode keysym press/release per code point, RDP one Unicode
// keyboard event per UTF-16 code unit, Sunshine one LiSendUtf8TextEvent.
// releaseSessionInput() and reconnect drop it exactly like key input. Returns
// "QUEUED", "INVALID_SESSION", "NOT_CONNECTED" or "FAIL text: ...".
std::string sendText(const std::string& sessionId, const std::string& text);
// RDP only: set the remote CapsLock/NumLock state to the given absolute values
// with the RDP Client Synchronize Event (Sync PDU). The page calls this when its
// local lock state changes; the CapsLock/NumLock key events themselves are not
// forwarded. A newer call replaces a pending older one; the session thread
// sends it, never the caller. VNC is a no-op. Returns "OK", or
// "INVALID_SESSION" for an unknown session.
std::string syncRemoteLockState(const std::string& sessionId, bool capsLock,
                                bool numLock);
// Releases the buttons/keys this session pressed and drops queued pointer/key/text
// input. Queued clipboard text is deliberately KEPT: it was already reported to
// the caller as delivered and is unrelated to releasing input, so dropping it
// would lose that text without any retry.
std::string releaseSessionInput(const std::string& sessionId);
// True when a queued input with this kind survives releaseSessionInput().
// kind matches the native input queue (0 = pointer, 1 = key, 2 = clipboard,
// 3 = composed text). Composed text is key-like input, so it is dropped too.
// Inline so the host self-check can assert the retained-kind policy without a
// live session.
inline bool keepQueuedInputOnRelease(int kind) {
  return kind == 2;
}
std::string setClipboard(const std::string& sessionId, const std::string& text);
// Sunshine only: gamepad passthrough. `buttons` is the Moonlight button bitmap
// (A_FLAG/B_FLAG/...), triggers 0..255, sticks -32768..32767 (clamped). Returns
// false for an unknown / non-Sunshine / not-connected session (nothing is queued).
// The first state of a stream sends a controller arrival event; identical repeated
// states are not sent again. Safe to call from the NAPI thread.
bool sendGamepadState(const std::string& sessionId, uint32_t buttons,
                      int leftTrigger, int rightTrigger, int leftStickX,
                      int leftStickY, int rightStickX, int rightStickY);
// Sunshine only: remove the gamepad before losing focus / closing (empty MC event
// with mask 0). Returns false when there is no connected Sunshine session.
bool releaseGamepad(const std::string& sessionId);
// Sunshine only: lift every button / recenter the sticks while keeping the
// virtual pad announced (empty neutral MC event with mask 0x0001). Does nothing
// before the pad has arrived (never sends an arrival). Returns false when there
// is no connected Sunshine session.
bool releaseGamepadButtons(const std::string& sessionId);
std::string takeClipboard(const std::string& sessionId);
std::string requestFullFrame(const std::string& sessionId);
// VNC and RDP: queues a client-initiated resize request asking the server to
// change the framebuffer to width x height. VNC uses ExtendedDesktopSize,
// RDP uses the DISPLAY_CONTROL (MS-RDPEDISP) monitor-layout PDU. The write
// itself happens on the session thread (socket ownership); at most one request
// is in flight, a newer call replaces a size that has not been sent yet.
// Returns false when the session does not exist, is not connected, is not VNC
// or RDP, or the size is out of range: [1, 4096] for VNC, [200, 4096] for RDP
// (DISPLAY_CONTROL's own minimum is 200). Acceptance is reported by the status
// JSON field resizeSupport ("unknown" / "ok" / "rejected"; RDP has no reject
// answer and stays "unknown" when the request is ignored).
bool requestDesktopSize(const std::string& sessionId, int width, int height);
// Sunshine only: record that the application moved to the background and, when a
// stream is currently running, pause it. The latest intent is stored per session
// (appInBackground) even when the phase does not allow pausing right now
// (connecting / reconnecting): the session thread then refuses to start a new
// stream, and pauses immediately after a connection if the application is still
// in the background. Pausing stops the media WITHOUT sending /cancel (the app on
// the host keeps running) and keeps the session connected; statusJson().streamPaused
// becomes true until the resume request is claimed. Returns true only when a
// pause request was newly queued; false for an unknown / non-Sunshine session or
// when the intent was only recorded.
bool pauseSunshineStream(const std::string& sessionId);
// Sunshine only: record that the application returned to the foreground. The
// background intent is always cleared (even for a connecting session, which
// must not stay stuck at the background gate). A resume is queued only when the
// session is paused, no resume is in flight and windowVisible is true; without
// a visible window the session stays paused (a stream started now would have no
// surface and fall back to Buffer mode). Returns true when a resume request was
// newly queued.
bool resumeSunshineStream(const std::string& sessionId,
                          bool windowVisible = true);
// Sunshine only: answer the "the host is running an application this client did
// not start" question (state=confirm-required, statusJson().confirm). Synchronous
// bool: true when the answer was accepted, false when the session is unknown, is
// not a Sunshine session, is not in confirm-required, or the parameters are
// invalid. allow=true lets the session thread execute exactly one /cancel +
// /launch for the target app; allow=false ends this connection attempt in
// state=disconnected with errorCode="cancelled" and error
// "已取消：主机正在运行 <runningAppName>" WITHOUT sending /cancel. The 30 s
// timeout published in confirm.timeoutMs behaves like allow=false. Only the
// first answer is consumed; the phase leaves confirm-required immediately after.
bool resolveSunshineConfirm(const std::string& sessionId, bool allow);

// Legacy single-session wrappers. They resolve the "default" session that
// startSession() creates, so the existing ArkTS pages keep compiling until they
// move to the explicit-session API above.
std::string startSession(const std::string& dataDir);
std::string stopSession();
std::string sessionStatus();
std::string sendPointer(int x, int y, int mask, bool flush = false);
std::string sendKey(int keysym, int pressed, bool flush = false);
std::string requestFullFrame();
// Copy the last changed rectangle (BGRA8888) or the cursor image (RGBA8888)
// into the caller's buffer; returns the number of bytes written.
size_t copyRegion(void* dst, size_t capacity);
size_t copyCursor(void* dst, size_t capacity);
// Copy the pending changed region together with its rectangle in one step.
// Returns "x,y,w,h", or "NONE" when there is nothing new to draw.
std::string takeRegion(void* dst, size_t capacity);
}
