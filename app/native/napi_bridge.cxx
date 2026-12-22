// SPDX-License-Identifier: GPL-3.0-or-later
#include "diagnostics.h"
#include "recorder.h"
#include "render.h"
#include <napi/native_api.h>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace {
struct Work {
  napi_async_work work = nullptr;
  napi_deferred deferred = nullptr;
  std::string result;
  std::string directory;
  bool network = false;
  bool failed = false;
};
void Execute(napi_env, void* data) {
  Work* work = static_cast<Work*>(data);
  try {
    work->result = work->network ? tianguan::runNetworkTest(work->directory)
                                 : tianguan::runDiagnostics();
  } catch (const std::exception& error) {
    work->failed = true;
    work->result = std::string("Native diagnostics could not complete: ") + error.what();
  } catch (...) {
    work->failed = true;
    work->result = "Native diagnostics could not complete: unknown exception";
  }
}
void Complete(napi_env env, napi_status status, void* data) {
  std::unique_ptr<Work> work(static_cast<Work*>(data));
  napi_value value;
  if (status != napi_ok || work->failed) {
    napi_value message;
    const char* reason = work->failed ? work->result.c_str() : "Native diagnostics could not complete";
    napi_create_string_utf8(env, reason, NAPI_AUTO_LENGTH, &message);
    napi_create_error(env, nullptr, message, &value);
    napi_reject_deferred(env, work->deferred, value);
  } else {
    napi_create_string_utf8(env, work->result.c_str(), work->result.size(), &value);
    napi_resolve_deferred(env, work->deferred, value);
  }
  napi_delete_async_work(env, work->work);
}
napi_value Run(napi_env env, napi_callback_info) {
  std::unique_ptr<Work> work(new Work);
  napi_value promise, name;
  if (napi_create_promise(env, &work->deferred, &promise) != napi_ok) {
    napi_throw_error(env, nullptr, "Could not create diagnostics promise");
    return nullptr;
  }
  napi_create_string_utf8(env, "tianguan diagnostics", NAPI_AUTO_LENGTH, &name);
  napi_status status = napi_create_async_work(env, nullptr, name, Execute, Complete, work.get(), &work->work);
  if (status == napi_ok) status = napi_queue_async_work(env, work->work);
  if (status != napi_ok) {
    if (work->work) napi_delete_async_work(env, work->work);
    napi_value message, error;
    napi_create_string_utf8(env, "Could not queue native diagnostics", NAPI_AUTO_LENGTH, &message);
    napi_create_error(env, nullptr, message, &error);
    napi_reject_deferred(env, work->deferred, error);
  } else {
    work.release();
  }
  return promise;
}
napi_value RunNetwork(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  napi_status args = napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
  if (args != napi_ok || argc < 1) {
    napi_throw_error(env, nullptr, "runNetworkTest requires the application files directory");
    return nullptr;
  }
  size_t length = 0;
  if (napi_get_value_string_utf8(env, argv[0], nullptr, 0, &length) != napi_ok || length > 4096) {
    napi_throw_error(env, nullptr, "invalid directory argument");
    return nullptr;
  }
  std::unique_ptr<Work> work(new Work);
  std::string directory(length + 1, '\0');
  size_t copied = 0;
  if (napi_get_value_string_utf8(env, argv[0], &directory[0], directory.size(), &copied) != napi_ok) {
    napi_throw_error(env, nullptr, "invalid directory argument");
    return nullptr;
  }
  directory.resize(copied);
  work->directory = std::move(directory);
  work->network = true;
  napi_value promise, name;
  if (napi_create_promise(env, &work->deferred, &promise) != napi_ok) {
    napi_throw_error(env, nullptr, "Could not create network test promise");
    return nullptr;
  }
  napi_create_string_utf8(env, "tianguan network test", NAPI_AUTO_LENGTH, &name);
  napi_status status = napi_create_async_work(env, nullptr, name, Execute, Complete, work.get(), &work->work);
  if (status == napi_ok) status = napi_queue_async_work(env, work->work);
  if (status != napi_ok) {
    if (work->work) napi_delete_async_work(env, work->work);
    napi_value message, error;
    napi_create_string_utf8(env, "Could not queue network test", NAPI_AUTO_LENGTH, &message);
    napi_create_error(env, nullptr, message, &error);
    napi_reject_deferred(env, work->deferred, error);
  } else {
    work.release();
  }
  return promise;
}
napi_value MakeString(napi_env env, const std::string& text) {
  napi_value value = nullptr;
  // A clipboard string can be up to 1 MiB; never return an uninitialized value
  // if the engine refuses to allocate it.
  if (napi_create_string_utf8(env, text.c_str(), text.size(), &value) != napi_ok)
    napi_create_string_utf8(env, "", 0, &value);
  return value;
}
// Reads a UTF-8 string argument, rejecting lengths above the caller's limit so
// a huge ArkTS string can never force an unbounded native allocation.
bool GetStringArg(napi_env env, napi_value value, size_t limit, std::string& out) {
  size_t length = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &length) != napi_ok) return false;
  if (length > limit) return false;
  out.assign(length + 1, '\0');
  size_t copied = 0;
  if (napi_get_value_string_utf8(env, value, &out[0], out.size(), &copied) != napi_ok) return false;
  out.resize(copied);
  return true;
}
bool GetIntArg(napi_env env, napi_value value, int& out) {
  int32_t number = 0;
  if (napi_get_value_int32(env, value, &number) != napi_ok) return false;
  out = number;
  return true;
}
bool GetDoubleArg(napi_env env, napi_value value, double& out) {
  if (napi_get_value_double(env, value, &out) != napi_ok) return false;
  return true;
}
// JSON-escapes a native error string for the recording reply objects.
std::string JsonEscape(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
          out += buffer;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}
// logLine(tag, message): ArkTS-side W-level diagnostics through OH_LOG_Print.
// ArkTS hilog.* is invisible on non-debug device builds. Validation/truncation is
// done in tianguan::logLine(); anything invalid is silently ignored (void).
napi_value LogLine(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string tag;
  std::string message;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 2 && GetStringArg(env, argv[0], 64 * 1024, tag) &&
      GetStringArg(env, argv[1], 64 * 1024, message)) {
    tianguan::logLine(tag, message);
  }
  return nullptr;
}
// sendGamepadState(sessionId, buttons, leftTrigger, rightTrigger, leftStickX,
// leftStickY, rightStickX, rightStickY): Sunshine only, Moonlight button bitmap as
// an unsigned 32-bit value (ArkTS passes number | 0). False for an unknown /
// non-Sunshine / not-connected session.
napi_value SendGamepadState(napi_env env, napi_callback_info info) {
  size_t argc = 8;
  napi_value argv[8];
  std::string id;
  uint32_t buttons = 0;
  int leftTrigger = 0, rightTrigger = 0;
  int leftStickX = 0, leftStickY = 0, rightStickX = 0, rightStickY = 0;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 8 && GetStringArg(env, argv[0], 256, id) &&
      napi_get_value_uint32(env, argv[1], &buttons) == napi_ok &&
      GetIntArg(env, argv[2], leftTrigger) && GetIntArg(env, argv[3], rightTrigger) &&
      GetIntArg(env, argv[4], leftStickX) && GetIntArg(env, argv[5], leftStickY) &&
      GetIntArg(env, argv[6], rightStickX) && GetIntArg(env, argv[7], rightStickY))
    accepted = tianguan::sendGamepadState(id, buttons, leftTrigger, rightTrigger,
                                          leftStickX, leftStickY, rightStickX,
                                          rightStickY);
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// releaseGamepad(sessionId): Sunshine only, empty MC event with mask 0 (window
// blur / before close).
napi_value ReleaseGamepad(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 1 || !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  napi_value result = nullptr;
  if (napi_get_boolean(env, tianguan::releaseGamepad(id), &result) != napi_ok)
    return nullptr;
  return result;
}
// releaseGamepadButtons(sessionId): Sunshine only, neutral (all-up) MC event
// that keeps the virtual pad announced (window blur / page hide / key cancel).
napi_value ReleaseGamepadButtons(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 1 || !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  napi_value result = nullptr;
  if (napi_get_boolean(env, tianguan::releaseGamepadButtons(id), &result) != napi_ok)
    return nullptr;
  return result;
}
napi_value StartSession(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1)
    return MakeString(env, "FAIL session: missing files directory");
  std::string dir;
  if (!GetStringArg(env, argv[0], 4096, dir))
    return MakeString(env, "FAIL session: invalid directory");
  return MakeString(env, tianguan::startSession(dir));
}
napi_value StopSession(napi_env env, napi_callback_info) {
  return MakeString(env, tianguan::stopSession());
}
napi_value SessionStatus(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok) argc = 0;
  if (argc >= 1) {
    std::string id;
    if (!GetStringArg(env, argv[0], 256, id))
      return MakeString(env, "{\"state\":\"failed\",\"error\":\"invalid session id\",\"errorCode\":\"none\"}");
    return MakeString(env, tianguan::sessionStatus(id));
  }
  // Zero arguments keeps the legacy text status the existing pages parse.
  return MakeString(env, tianguan::sessionStatus());
}
napi_value SendPointer(napi_env env, napi_callback_info info) {
  size_t argc = 4;
  napi_value argv[4];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok)
    return MakeString(env, "FAIL pointer: invalid arguments");
  if (argc >= 4) {
    std::string id;
    int x = 0, y = 0, mask = 0;
    if (!GetStringArg(env, argv[0], 256, id) || !GetIntArg(env, argv[1], x) ||
        !GetIntArg(env, argv[2], y) || !GetIntArg(env, argv[3], mask))
      return MakeString(env, "INVALID_SESSION");
    return MakeString(env, tianguan::sendPointer(id, x, y, mask));
  }
  if (argc >= 3) {
    int x = 0, y = 0, mask = 0;
    if (!GetIntArg(env, argv[0], x) || !GetIntArg(env, argv[1], y) ||
        !GetIntArg(env, argv[2], mask))
      return MakeString(env, "FAIL pointer: invalid arguments");
    return MakeString(env, tianguan::sendPointer(x, y, mask, true));
  }
  return MakeString(env, "FAIL pointer: need x, y, mask");
}
// sendTouch(sessionId, phase, id, x, y) -> string. RDP only: one finger of the
// MS-RDPEI touch channel; phase 0 = down, 1 = move, 2 = up, 3 = cancel, id is
// the RDPEI externalId (0..254), x/y are desktop pixels.
napi_value SendTouch(napi_env env, napi_callback_info info) {
  size_t argc = 5;
  napi_value argv[5];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 5)
    return MakeString(env, "FAIL touch: need sessionId, phase, id, x, y");
  std::string sessionId;
  int phase = 0, finger = 0, x = 0, y = 0;
  if (!GetStringArg(env, argv[0], 256, sessionId) ||
      !GetIntArg(env, argv[1], phase) || !GetIntArg(env, argv[2], finger) ||
      !GetIntArg(env, argv[3], x) || !GetIntArg(env, argv[4], y))
    return MakeString(env, "FAIL touch: invalid arguments");
  return MakeString(env, tianguan::sendTouch(sessionId, phase, finger, x, y));
}
napi_value SendKey(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok)
    return MakeString(env, "FAIL key: invalid arguments");
  if (argc >= 3) {
    std::string id;
    int keysym = 0, pressed = 0;
    if (!GetStringArg(env, argv[0], 256, id) || !GetIntArg(env, argv[1], keysym) ||
        !GetIntArg(env, argv[2], pressed))
      return MakeString(env, "INVALID_SESSION");
    return MakeString(env, tianguan::sendKey(id, keysym, pressed));
  }
  if (argc >= 2) {
    int keysym = 0, pressed = 0;
    if (!GetIntArg(env, argv[0], keysym) || !GetIntArg(env, argv[1], pressed))
      return MakeString(env, "FAIL key: invalid arguments");
    return MakeString(env, tianguan::sendKey(keysym, pressed, true));
  }
  return MakeString(env, "FAIL key: need keysym, pressed");
}
napi_value SendText(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 2)
    return MakeString(env, "FAIL text: invalid arguments");
  std::string id;
  if (!GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "FAIL text: invalid arguments");
  // 64 KiB is the contract limit; reject instead of silently truncating. Probe
  // the UTF-8 length first so an over-limit string and a non-string argument
  // get different results.
  size_t textLength = 0;
  if (napi_get_value_string_utf8(env, argv[1], nullptr, 0, &textLength) != napi_ok)
    return MakeString(env, "FAIL text: invalid arguments");
  if (textLength > 65536) return MakeString(env, "FAIL text: too large");
  std::string text;
  if (!GetStringArg(env, argv[1], 65536, text))
    return MakeString(env, "FAIL text: invalid arguments");
  return MakeString(env, tianguan::sendText(id, text));
}
napi_value RequestFullFrame(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok) argc = 0;
  if (argc >= 1) {
    std::string id;
    if (!GetStringArg(env, argv[0], 256, id)) return MakeString(env, "INVALID_SESSION");
    return MakeString(env, tianguan::requestFullFrame(id));
  }
  return MakeString(env, tianguan::requestFullFrame());
}
// VNC and RDP: requestDesktopSize(sessionId, width, height) -> boolean. True
// means the request was accepted and queued for the session thread (which owns
// the socket); the server's verdict is reported by sessionStatus().resizeSupport.
napi_value RequestDesktopSize(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  std::string id;
  int width = 0, height = 0;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 3 && GetStringArg(env, argv[0], 256, id) &&
      GetIntArg(env, argv[1], width) && GetIntArg(env, argv[2], height))
    accepted = tianguan::requestDesktopSize(id, width, height);
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// Sunshine only: pauseSunshineStream(sessionId) -> boolean. True means the pause
// request was queued for the session thread (the stream is stopped without a
// /cancel, the host app keeps running); false means the session is unknown, not
// Sunshine, not connected, or already paused/resuming.
napi_value PauseSunshineStream(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 1 && GetStringArg(env, argv[0], 256, id))
    accepted = tianguan::pauseSunshineStream(id);
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// Sunshine only: resumeSunshineStream(sessionId, windowVisible?) -> boolean.
// True means the resume was queued for a paused stream; the session thread
// re-runs /resume. windowVisible=false keeps the session paused (the background
// intent is still cleared) because a stream started without a surface falls
// back to Buffer mode.
napi_value ResumeSunshineStream(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string id;
  bool windowVisible = true;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 1 && GetStringArg(env, argv[0], 256, id)) {
    if (argc >= 2 && napi_get_value_bool(env, argv[1], &windowVisible) != napi_ok)
      return nullptr;
    accepted = tianguan::resumeSunshineStream(id, windowVisible);
  }
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// Sunshine only: resolveSunshineConfirm(sessionId, allow) -> boolean. Answers
// the state=confirm-required question ("the host is running an application this
// client did not start"). true = accepted (the session thread consumes it once):
// allow=true runs exactly one /cancel + /launch, allow=false ends this attempt
// in disconnected/cancelled WITHOUT /cancel. false = unknown session, not a
// Sunshine session, phase is not confirm-required, or invalid arguments. The
// 30 s timeout published in statusJson().confirm.timeoutMs acts like allow=false.
napi_value ResolveSunshineConfirm(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string id;
  bool allow = false;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 2 && GetStringArg(env, argv[0], 256, id) &&
      napi_get_value_bool(env, argv[1], &allow) == napi_ok)
    accepted = tianguan::resolveSunshineConfirm(id, allow);
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
napi_value CreateSession(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string options;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 64 * 1024, options))
    return MakeString(env, "ERROR:invalid options");
  return MakeString(env, tianguan::createSession(options));
}
napi_value CloseSession(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::closeSession(id));
}
// Non-blocking counterpart of closeSession(): never joins a session thread, so
// a quit flow can poll it from the UI thread without stalling.
napi_value PendingCloses(napi_env env, napi_callback_info) {
  napi_value value = nullptr;
  if (napi_create_uint32(env, static_cast<uint32_t>(tianguan::pendingCloses()), &value) != napi_ok)
    return nullptr;
  return value;
}
napi_value ListSessions(napi_env env, napi_callback_info) {
  return MakeString(env, tianguan::listSessions());
}
napi_value ReconnectSession(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::reconnectSession(id));
}
// forgetTrustedFingerprint(sessionId): drop the session's trust anchor and
// reconnect (same trigger as reconnectSession). Returns "OK" or
// "INVALID_SESSION"; the follow-up attempt stops at trust-required.
napi_value ForgetTrustedFingerprint(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::forgetTrustedFingerprint(id));
}
// submitPin was removed: pairing now uses the upstream Moonlight flow. The native
// backend generates the 4-digit code itself, exposes it as
// statusJson().pairing.pin while state=pairing-required, and the user enters the
// same code on the host's Sunshine PIN page. No client-side PIN API remains.
// setRemoteCursorHidden(sessionId, hidden): Sunshine only. Requests the "local
// cursor" mode (hide the host cursor, show the client's); the host state is
// process-global and recorded client-side. True when satisfied/accepted; false
// for an unknown / non-Sunshine / not-connected session (the desired state is
// still recorded and sent after the next connection).
napi_value SetRemoteCursorHidden(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  std::string id;
  bool hidden = false;
  bool force = false;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 2 && GetStringArg(env, argv[0], 256, id) &&
      napi_get_value_bool(env, argv[1], &hidden) == napi_ok) {
    if (argc >= 3 && napi_get_value_bool(env, argv[2], &force) != napi_ok)
      force = false;
    accepted = tianguan::setRemoteCursorHidden(id, hidden, force);
  }
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// setAudioMuted(sessionId, muted): Sunshine / RDP session-level audio switch.
// True when the value was recorded (also while not connected); false for an
// unknown / VNC session, where nothing is done.
napi_value SetAudioMuted(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string id;
  bool muted = false;
  bool accepted = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) == napi_ok &&
      argc >= 2 && GetStringArg(env, argv[0], 256, id) &&
      napi_get_value_bool(env, argv[1], &muted) == napi_ok) {
    accepted = tianguan::setAudioMuted(id, muted);
  }
  napi_value result = nullptr;
  if (napi_get_boolean(env, accepted, &result) != napi_ok) return nullptr;
  return result;
}
// startRecording(sessionId, outPath, width, height, remoteAudio, microphone,
// echoCancel, stems): starts the native recorder for this session. echoCancel
// is 0 none / 1 system / 2 software; anything else is rejected. stems is a
// boolean (false = one mixed audio track, true = mixed / remote / microphone
// stems). Returns
// {"ok":true} on success or {"ok":false,"error":"..."} (the error text from
// recordingStart, JSON escaped); missing or mistyped arguments also return a
// JSON error.
napi_value StartRecording(napi_env env, napi_callback_info info) {
  size_t argc = 8;
  napi_value argv[8];
  std::string sessionId;
  std::string outPath;
  int width = 0;
  int height = 0;
  bool remoteAudio = false;
  bool microphone = false;
  bool stems = false;
  double echoCancelValue = 0;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 8)
    return MakeString(env, "{\"ok\":false,\"error\":\"缺少录制参数\"}");
  if (!GetStringArg(env, argv[0], 256, sessionId))
    return MakeString(env, "{\"ok\":false,\"error\":\"会话 id 参数无效\"}");
  if (!GetStringArg(env, argv[1], 4096, outPath))
    return MakeString(env, "{\"ok\":false,\"error\":\"录制路径参数无效\"}");
  if (!GetIntArg(env, argv[2], width) || !GetIntArg(env, argv[3], height))
    return MakeString(env, "{\"ok\":false,\"error\":\"录制尺寸参数无效\"}");
  if (napi_get_value_bool(env, argv[4], &remoteAudio) != napi_ok ||
      napi_get_value_bool(env, argv[5], &microphone) != napi_ok)
    return MakeString(env, "{\"ok\":false,\"error\":\"音频开关参数无效\"}");
  if (!GetDoubleArg(env, argv[6], echoCancelValue) ||
      (echoCancelValue != 0 && echoCancelValue != 1 && echoCancelValue != 2))
    return MakeString(
        env, "{\"ok\":false,\"error\":\"回声消除模式参数无效（只接受 0/1/2）\"}");
  if (napi_get_value_bool(env, argv[7], &stems) != napi_ok)
    return MakeString(env, "{\"ok\":false,\"error\":\"分轨录音参数无效\"}");
  tianguan::RecordingOptions options;
  options.remoteAudio = remoteAudio;
  options.microphone = microphone;
  options.echoCancel = static_cast<int>(echoCancelValue);
  options.stems = stems;
  std::string errorMsg;
  if (tianguan::recordingStart(sessionId.c_str(), outPath.c_str(), width, height,
                               options, &errorMsg) == 0)
    return MakeString(env, "{\"ok\":true}");
  if (errorMsg.empty()) errorMsg = "启动录制失败";
  return MakeString(env, "{\"ok\":false,\"error\":\"" + JsonEscape(errorMsg) + "\"}");
}
// stopRecording(sessionId): asks the native recorder to finalize. Returns
// {"ok":true} or {"ok":false,"error":"..."}.
napi_value StopRecording(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string sessionId;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok ||
      argc < 1 || !GetStringArg(env, argv[0], 256, sessionId))
    return MakeString(env, "{\"ok\":false,\"error\":\"缺少有效的会话 id\"}");
  if (tianguan::recordingStop(sessionId.c_str()) != 0)
    return MakeString(env, "{\"ok\":false,\"error\":\"该会话没有正在进行的录制\"}");
  return MakeString(env, "{\"ok\":true}");
}
// syncRemoteLockState(sessionId, capsLock, numLock): absolute RDP lock-state
// sync; VNC is a no-op. Returns "OK" or "INVALID_SESSION".
napi_value SyncRemoteLockState(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  std::string id;
  bool capsLock = false;
  bool numLock = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 3 ||
      !GetStringArg(env, argv[0], 256, id) ||
      napi_get_value_bool(env, argv[1], &capsLock) != napi_ok ||
      napi_get_value_bool(env, argv[2], &numLock) != napi_ok)
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::syncRemoteLockState(id, capsLock, numLock));
}
napi_value TakeFrame(napi_env env, napi_callback_info info) {
  size_t argc = 4;
  napi_value argv[4];
  std::string id;
  void* data = nullptr;
  size_t length = 0;
  int afterVersion = 0;
  bool forceFull = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 4 ||
      !GetStringArg(env, argv[0], 256, id) ||
      napi_get_arraybuffer_info(env, argv[1], &data, &length) != napi_ok ||
      !GetIntArg(env, argv[2], afterVersion) ||
      napi_get_value_bool(env, argv[3], &forceFull) != napi_ok)
    return MakeString(env, "ERROR:INVALID_ARGUMENTS");
  return MakeString(env, tianguan::takeFrame(id, data, length, afterVersion, forceFull));
}
napi_value ReleaseSessionInput(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::releaseSessionInput(id));
}
napi_value SetClipboard(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string id;
  std::string text;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "INVALID_SESSION");
  // 1 MiB is the contract limit; reject instead of silently truncating.
  if (!GetStringArg(env, argv[1], 1024 * 1024, text))
    return MakeString(env, "ERROR:TOO_LARGE");
  return MakeString(env, tianguan::setClipboard(id, text));
}
napi_value TakeClipboard(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string id;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, id))
    return MakeString(env, "");
  return MakeString(env, tianguan::takeClipboard(id));
}
napi_value CopyRegion(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1)
    return MakeString(env, "FAIL region: need buffer");
  void* data = nullptr;
  size_t length = 0;
  if (napi_get_arraybuffer_info(env, argv[0], &data, &length) != napi_ok)
    return MakeString(env, "FAIL region: not an ArrayBuffer");
  return MakeString(env, "OK " + std::to_string(tianguan::copyRegion(data, length)));
}
napi_value TakeRegion(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1)
    return MakeString(env, "NONE");
  void* data = nullptr;
  size_t length = 0;
  if (napi_get_arraybuffer_info(env, argv[0], &data, &length) != napi_ok)
    return MakeString(env, "NONE");
  return MakeString(env, tianguan::takeRegion(data, length));
}
napi_value CopyCursor(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok)
    return MakeString(env, "FAIL cursor: invalid arguments");
  if (argc >= 2) {
    std::string id;
    void* data = nullptr;
    size_t length = 0;
    if (!GetStringArg(env, argv[0], 256, id))
      return MakeString(env, "INVALID_SESSION");
    if (napi_get_arraybuffer_info(env, argv[1], &data, &length) != napi_ok)
      return MakeString(env, "FAIL cursor: not an ArrayBuffer");
    return MakeString(env, "OK " + std::to_string(tianguan::copyCursorFor(id, data, length)));
  }
  if (argc >= 1) {
    void* data = nullptr;
    size_t length = 0;
    if (napi_get_arraybuffer_info(env, argv[0], &data, &length) != napi_ok)
      return MakeString(env, "FAIL cursor: not an ArrayBuffer");
    return MakeString(env, "OK " + std::to_string(tianguan::copyCursor(data, length)));
  }
  return MakeString(env, "FAIL cursor: need buffer");
}
// Remote-page native renderer (render.h): one EGL thread per session bound to
// that session's XComponent surface. The optional third argument starts the
// renderer parked (a surface created while the window is hidden).
napi_value AttachRenderSurface(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  std::string sessionId;
  std::string surfaceId;
  bool startSuspended = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2 ||
      !GetStringArg(env, argv[0], 256, sessionId) ||
      !GetStringArg(env, argv[1], 32, surfaceId))
    return MakeString(env, "ERROR:INVALID_ARGUMENTS");
  if (argc >= 3 && napi_get_value_bool(env, argv[2], &startSuspended) != napi_ok)
    startSuspended = false;
  return MakeString(env, tianguan::attachRenderSurface(sessionId, surfaceId, startSuspended));
}
// detachRenderSurface(sessionId, surfaceId?, reason?): surfaceId identifies the
// XComponent surface the caller currently holds. Prefer the same decimal string
// attachRenderSurface received — the id is uint64 and a JS number would lose
// precision above 2^53; a number is still accepted for compatibility. Native
// only honours the detach when it names a target the renderer actually knows
// (pending/in-flight/retry/bound), so a late callback from a destroyed window
// cannot black out the window that was attached in the meantime. 0, an
// unparsable string or no argument skips that identity check.
// reason is optional and only labels the native log lines.
namespace {
uint64_t ParseSurfaceIdArg(napi_env env, napi_value value) {
  napi_valuetype type = napi_undefined;
  if (napi_typeof(env, value, &type) != napi_ok) return 0;
  if (type == napi_string) {
    std::string text;
    if (!GetStringArg(env, value, 32, text) || text.empty()) return 0;
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] < '0' || text[i] > '9') return 0;
    }
    return std::strtoull(text.c_str(), nullptr, 10);
  }
  if (type == napi_number) {
    double number = 0.0;
    if (!GetDoubleArg(env, value, number) || !(number >= 0.0) ||
        number >= 18446744073709551616.0)
      return 0;
    return static_cast<uint64_t>(number);
  }
  return 0;
}
}  // namespace
napi_value DetachRenderSurface(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value argv[3];
  std::string sessionId;
  std::string reason = "detach";
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, sessionId))
    return MakeString(env, "INVALID_SESSION");
  const uint64_t surfaceId = argc >= 2 ? ParseSurfaceIdArg(env, argv[1]) : 0;
  if (argc >= 3 && !GetStringArg(env, argv[2], 64, reason)) reason = "detach";
  return MakeString(env, tianguan::detachRenderSurface(sessionId, surfaceId, reason.c_str()));
}
napi_value RenderStats(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value argv[1];
  std::string sessionId;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1 ||
      !GetStringArg(env, argv[0], 256, sessionId))
    return MakeString(env, "ERROR:NO_RENDERER");
  return MakeString(env, tianguan::renderStats(sessionId));
}
napi_value SuspendRenderSurface(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value argv[2];
  std::string sessionId;
  bool suspended = false;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 2 ||
      !GetStringArg(env, argv[0], 256, sessionId) ||
      napi_get_value_bool(env, argv[1], &suspended) != napi_ok)
    return MakeString(env, "INVALID_SESSION");
  return MakeString(env, tianguan::setRenderSurfaceSuspended(sessionId, suspended));
}
// View transform for the native renderer: zoom multiple of the contain fit
// (clamped natively to [1, maxZoom]) plus a pan offset in surface pixels,
// clamped by the renderer against the live surface size. Returns "OK" or an
// error string.
napi_value SetViewTransform(napi_env env, napi_callback_info info) {
  size_t argc = 4;
  napi_value argv[4];
  std::string sessionId;
  double zoom = 1.0;
  double panX = 0.0;
  double panY = 0.0;
  if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 4 ||
      !GetStringArg(env, argv[0], 256, sessionId) || !GetDoubleArg(env, argv[1], zoom) ||
      !GetDoubleArg(env, argv[2], panX) || !GetDoubleArg(env, argv[3], panY))
    return MakeString(env, "ERROR:INVALID_ARGUMENTS");
  return MakeString(env, tianguan::setViewTransform(sessionId, zoom, panX, panY));
}
napi_value Init(napi_env env, napi_value exports) {
  napi_property_descriptor properties[] = {
    {"runDiagnostics", nullptr, Run, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"runNetworkTest", nullptr, RunNetwork, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"startSession", nullptr, StartSession, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"stopSession", nullptr, StopSession, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sessionStatus", nullptr, SessionStatus, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sendPointer", nullptr, SendPointer, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sendTouch", nullptr, SendTouch, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sendKey", nullptr, SendKey, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sendText", nullptr, SendText, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"requestFullFrame", nullptr, RequestFullFrame, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"requestDesktopSize", nullptr, RequestDesktopSize, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"pauseSunshineStream", nullptr, PauseSunshineStream, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"resumeSunshineStream", nullptr, ResumeSunshineStream, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"resolveSunshineConfirm", nullptr, ResolveSunshineConfirm, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"copyRegion", nullptr, CopyRegion, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"copyCursor", nullptr, CopyCursor, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"takeRegion", nullptr, TakeRegion, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"createSession", nullptr, CreateSession, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"closeSession", nullptr, CloseSession, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"pendingCloses", nullptr, PendingCloses, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"listSessions", nullptr, ListSessions, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"reconnectSession", nullptr, ReconnectSession, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"forgetTrustedFingerprint", nullptr, ForgetTrustedFingerprint, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"setRemoteCursorHidden", nullptr, SetRemoteCursorHidden, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"setAudioMuted", nullptr, SetAudioMuted, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"logLine", nullptr, LogLine, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"sendGamepadState", nullptr, SendGamepadState, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"releaseGamepad", nullptr, ReleaseGamepad, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"releaseGamepadButtons", nullptr, ReleaseGamepadButtons, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"syncRemoteLockState", nullptr, SyncRemoteLockState, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"takeFrame", nullptr, TakeFrame, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"releaseSessionInput", nullptr, ReleaseSessionInput, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"setClipboard", nullptr, SetClipboard, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"takeClipboard", nullptr, TakeClipboard, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"attachRenderSurface", nullptr, AttachRenderSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"detachRenderSurface", nullptr, DetachRenderSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"renderStats", nullptr, RenderStats, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"setViewTransform", nullptr, SetViewTransform, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"suspendRenderSurface", nullptr, SuspendRenderSurface, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"startRecording", nullptr, StartRecording, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"stopRecording", nullptr, StopRecording, nullptr, nullptr, nullptr, napi_default, nullptr}
  };
  if (napi_define_properties(env, exports, 41, properties) != napi_ok) return nullptr;
  return exports;
}
napi_module module = {1, 0, nullptr, Init, "tianguan_diag", nullptr, {0}};
}
extern "C" __attribute__((constructor, visibility("default"))) void RegisterTianguanDiag() {
  napi_module_register(&module);
}
