// SPDX-License-Identifier: GPL-3.0-or-later
//
// Session recording coordinator (see recorder.h): one Recorder per session
// owns the shared OH_AVMuxer, the video track and the optional audio track.
//
// Threading:
//   * recordingStart/Stop/Release/StatusJson run on the NAPI/diagnostic thread.
//   * recordingSubmitFrame runs on the render thread (GL context current).
//   * recordingPushRemotePcm runs on the audio callback thread and must stay
//     non-blocking: it does one map lookup, then try-locks the audio mutex.
//   * finalize() is claimed exactly once by an atomic flag: either the render
//     thread (via recordingSubmitFrame when the state is Finalizing) or the
//     detached watchdog thread spawned by recordingStop().
#include "recorder.h"

#include "recorder_audio.h"
#include "recorder_video.h"

#include <hilog/log.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avmuxer.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>

namespace tianguan {
namespace {

const char* kTag = "TianguanRecord";
const unsigned int kDomain = 0x0000;
const int64_t kMinSubmitIntervalUs = 33000;  // 30 fps cap for new frames
const int64_t kIdleSubmitIntervalUs = 1000000;  // 1 fps fallback while static
const int kFinishWaitMs = 1000;
const int kWatchdogMs = 2000;
const int kReleaseWaitMs = 3000;

void LogWarn(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "%{public}s", line);
}

void LogInfo(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "%{public}s", line);
}

std::string jsonEscape(const std::string& text) {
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

enum class RecorderState { Idle, Recording, Finalizing, Saved, Error };

const char* stateName(RecorderState state) {
  switch (state) {
    case RecorderState::Recording: return "recording";
    case RecorderState::Finalizing: return "finalizing";
    case RecorderState::Saved: return "saved";
    case RecorderState::Error: return "error";
    case RecorderState::Idle:
    default: return "idle";
  }
}

struct Recorder {
  std::mutex mutex;
  std::condition_variable cv;
  std::atomic<RecorderState> state{RecorderState::Idle};
  std::atomic<bool> finishing{false};

  // Protected by videoMutex / audioMutex: submit and pushRemotePcm may race
  // with finalize().
  std::mutex videoMutex;
  std::mutex audioMutex;
  std::unique_ptr<record::VideoTrack> video;
  std::unique_ptr<record::AudioTrack> audio;

  OH_AVMuxer* muxer = nullptr;
  int fd = -1;
  std::string path;
  int width = 0;
  int height = 0;
  std::string error;
  int64_t elapsedMs = 0;
  bool elapsedFrozen = false;
  std::chrono::steady_clock::time_point t0;

  // Render-thread-only, guarded by videoMutex.
  bool haveSubmitted = false;
  int64_t lastSubmitUs = 0;          // Real elapsed time, used for throttling.
  int64_t lastSubmittedPtsUs = 0;    // Grid-snapped pts of the last submit.
  // Last frame actually handed to the video track: finish() resubmits it once
  // on the render thread so a static picture still gets a tail duration. The
  // matrix is copied because the caller's array may be stack-local.
  bool haveLastFrame = false;
  unsigned int lastTexture = 0;
  bool lastExternal = false;
  float lastMatrix[16] = {1.0f, 0.0f, 0.0f, 0.0f,
                          0.0f, 1.0f, 0.0f, 0.0f,
                          0.0f, 0.0f, 1.0f, 0.0f,
                          0.0f, 0.0f, 0.0f, 1.0f};
  int lastFrameWidth = 0;
  int lastFrameHeight = 0;
};

std::mutex g_recordersMutex;
std::map<std::string, std::shared_ptr<Recorder>> g_recorders;

std::shared_ptr<Recorder> findRecorder(const char* sessionId) {
  if (sessionId == nullptr) return nullptr;
  std::lock_guard<std::mutex> lock(g_recordersMutex);
  // Linear scan avoids constructing a temporary std::string (and its heap
  // allocation for a session id) on the no-recording render path.
  std::map<std::string, std::shared_ptr<Recorder>>::iterator it =
      g_recorders.begin();
  for (; it != g_recorders.end(); ++it) {
    if (it->first == sessionId) return it->second;
  }
  return nullptr;
}

int64_t elapsedMsSince(std::chrono::steady_clock::time_point t0) {
  return static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
}

// Snap an elapsed time in microseconds onto the 1/30 s frame grid (nearest
// grid point). This keeps the 90 kHz pts deltas a multiple of 3000 ticks so
// the muxer does not emit a 90000/1 frame rate and non-monotonic dts warnings.
int64_t snapToFrameGrid(int64_t elapsedUs) {
  const int64_t n = (elapsedUs * 30 + 500000) / 1000000;
  return n * 1000000LL / 30;
}

// Finalizes the recording exactly once. Runs either on the render thread (with
// its GL context) or on the watchdog thread (no GL context; VideoTrack skips
// glDelete and logs it). Tracks are torn down in reverse creation order.
// fromRenderThread is true only when called from recordingSubmitFrame: in that
// case one last frame is submitted before endOfStream() so a static picture
// still gets a tail duration.
void finish(const std::shared_ptr<Recorder>& rec, bool fromRenderThread) {
  bool expected = false;
  if (!rec->finishing.compare_exchange_strong(expected, true)) return;
  LogInfo("recorder: finalize start");

  // endOfStream: audio first, then video.
  if (rec->audio) {
    std::lock_guard<std::mutex> lock(rec->audioMutex);
    rec->audio->endOfStream();
  }
  if (rec->video) {
    std::lock_guard<std::mutex> lock(rec->videoMutex);
    if (fromRenderThread && rec->video && rec->haveLastFrame) {
      const int64_t elapsedUs = static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - rec->t0)
              .count());
      if (!rec->haveSubmitted ||
          elapsedUs - rec->lastSubmitUs >= kMinSubmitIntervalUs) {
        int64_t ptsUs = snapToFrameGrid(elapsedUs);
        if (rec->haveSubmitted && ptsUs <= rec->lastSubmittedPtsUs)
          ptsUs = rec->lastSubmittedPtsUs + 1000000LL / 30;
        rec->haveSubmitted = true;
        rec->lastSubmitUs = elapsedUs;
        rec->lastSubmittedPtsUs = ptsUs;
        rec->video->submit(rec->lastTexture, rec->lastExternal,
                           rec->lastMatrix, rec->lastFrameWidth,
                           rec->lastFrameHeight, ptsUs);
      }
    }
    rec->video->endOfStream();
  }

  // Drain: video first, then audio.
  bool videoOk = true;
  bool audioOk = true;
  if (rec->video) videoOk = rec->video->waitEos(kFinishWaitMs);
  if (rec->audio) audioOk = rec->audio->waitEos(kFinishWaitMs);

  // Destroy tracks (audio, then video).
  if (rec->audio) {
    std::lock_guard<std::mutex> lock(rec->audioMutex);
    rec->audio->destroy();
    rec->audio.reset();
  }
  if (rec->video) {
    std::lock_guard<std::mutex> lock(rec->videoMutex);
    rec->video->destroy();
    rec->video.reset();
  }

  if (rec->muxer != nullptr) {
    OH_AVMuxer_Stop(rec->muxer);
    OH_AVMuxer_Destroy(rec->muxer);
    rec->muxer = nullptr;
  }
  if (rec->fd >= 0) {
    ::close(rec->fd);
    rec->fd = -1;
  }

  {
    std::lock_guard<std::mutex> lock(rec->mutex);
    if (!videoOk || !audioOk) {
      rec->state.store(RecorderState::Error);
      rec->error = "编码器未正常结束";
      LogWarn("recorder: %s: encoder did not finish cleanly", rec->path.c_str());
    } else {
      rec->state.store(RecorderState::Saved);
    }
    if (!rec->elapsedFrozen) {
      rec->elapsedMs = elapsedMsSince(rec->t0);
      rec->elapsedFrozen = true;
    }
    rec->cv.notify_all();
  }
}

}  // namespace

int recordingStart(const char* sessionId, const char* outPath, int frameWidth,
                   int frameHeight, const RecordingOptions& opts,
                   std::string* errorMsg) {
  if (errorMsg != nullptr) errorMsg->clear();
  auto setError = [&](const std::string& message) -> int {
    if (errorMsg != nullptr) *errorMsg = message;
    LogWarn("recorder: start failed: %s", message.c_str());
    return -1;
  };

  if (sessionId == nullptr || sessionId[0] == '\0') return setError("会话 id 不能为空");
  if (outPath == nullptr || outPath[0] == '\0') return setError("录制路径不能为空");
  if (frameWidth <= 0 || frameHeight <= 0) return setError("录制尺寸无效");

  {
    std::lock_guard<std::mutex> lock(g_recordersMutex);
    std::map<std::string, std::shared_ptr<Recorder>>::iterator it =
        g_recorders.find(sessionId);
    if (it != g_recorders.end()) {
      const RecorderState st = it->second->state.load();
      if (st == RecorderState::Recording || st == RecorderState::Finalizing)
        return setError("该会话已在录制");
    }
  }

  const std::string path(outPath);
  std::shared_ptr<Recorder> rec = std::make_shared<Recorder>();
  rec->path = path;
  rec->width = frameWidth;
  rec->height = frameHeight;

  auto cleanup = [&]() {
    if (rec->audio) {
      rec->audio->destroy();
      rec->audio.reset();
    }
    if (rec->video) {
      rec->video->destroy();
      rec->video.reset();
    }
    if (rec->muxer != nullptr) {
      OH_AVMuxer_Destroy(rec->muxer);
      rec->muxer = nullptr;
    }
    if (rec->fd >= 0) {
      ::close(rec->fd);
      rec->fd = -1;
    }
    if (!path.empty()) ::unlink(path.c_str());
  };

  rec->fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (rec->fd < 0) return setError("无法创建录制文件: " + path);

  rec->muxer = OH_AVMuxer_Create(static_cast<int32_t>(rec->fd),
                                 AV_OUTPUT_FORMAT_MPEG_4);
  if (rec->muxer == nullptr) {
    const std::string message = "创建混流器失败";
    cleanup();
    return setError(message);
  }

  rec->video = record::makeVideoTrack();
  if (!rec->video) {
    const std::string message = "创建视频轨失败";
    cleanup();
    return setError(message);
  }
  std::string trackError;
  if (!rec->video->start(frameWidth, frameHeight, &trackError)) {
    const std::string message =
        "视频编码器启动失败" + (trackError.empty() ? std::string() : ": " + trackError);
    cleanup();
    return setError(message);
  }
  int32_t videoTrackIndex = -1;
  trackError.clear();
  if (!rec->video->attach(rec->muxer, &videoTrackIndex, &trackError)) {
    const std::string message =
        "视频轨添加失败" + (trackError.empty() ? std::string() : ": " + trackError);
    cleanup();
    return setError(message);
  }

  if (opts.remoteAudio || opts.microphone) {
    record::AudioTrackOptions audioOpts;
    audioOpts.remoteAudio = opts.remoteAudio;
    audioOpts.microphone = opts.microphone;
    audioOpts.stems = opts.stems;
    switch (opts.echoCancel) {
      case 1:
        audioOpts.echoCancel = record::EchoCancelMode::System;
        break;
      case 2:
        audioOpts.echoCancel = record::EchoCancelMode::Software;
        break;
      default:
        audioOpts.echoCancel = record::EchoCancelMode::None;
        break;
    }
    rec->audio = record::makeAudioTrack(audioOpts);
    if (!rec->audio) {
      const std::string message = "创建音频轨失败";
      cleanup();
      return setError(message);
    }
    int32_t audioTrackIndex = -1;
    trackError.clear();
    if (!rec->audio->attach(rec->muxer, &audioTrackIndex, &trackError)) {
      const std::string message =
          "音频轨添加失败" + (trackError.empty() ? std::string() : ": " + trackError);
      cleanup();
      return setError(message);
    }
  }

  const OH_AVErrCode muxerResult = OH_AVMuxer_Start(rec->muxer);
  if (muxerResult != AV_ERR_OK) {
    const std::string message =
        "混流器启动失败: " + std::to_string(static_cast<int>(muxerResult));
    cleanup();
    return setError(message);
  }

  if (rec->audio) {
    trackError.clear();
    if (!rec->audio->start(&trackError)) {
      const std::string message =
          "音频编码器启动失败" + (trackError.empty() ? std::string() : ": " + trackError);
      cleanup();
      return setError(message);
    }
  }

  rec->t0 = std::chrono::steady_clock::now();
  rec->state.store(RecorderState::Recording);

  {
    std::lock_guard<std::mutex> lock(g_recordersMutex);
    std::map<std::string, std::shared_ptr<Recorder>>::iterator it =
        g_recorders.find(sessionId);
    if (it != g_recorders.end()) {
      const RecorderState st = it->second->state.load();
      if (st == RecorderState::Recording || st == RecorderState::Finalizing) {
        cleanup();
        return setError("该会话已在录制");
      }
    }
    g_recorders[sessionId] = rec;
  }
  LogInfo("recorder: started %s (%dx%d, audio=%d)", path.c_str(), frameWidth,
          frameHeight, rec->audio ? 1 : 0);
  return 0;
}

int recordingStop(const char* sessionId) {
  if (sessionId == nullptr || sessionId[0] == '\0') return -1;
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return -1;

  bool startWatchdog = false;
  {
    std::lock_guard<std::mutex> lock(rec->mutex);
    const RecorderState st = rec->state.load();
    if (st == RecorderState::Recording) {
      rec->state.store(RecorderState::Finalizing);
      if (!rec->elapsedFrozen) {
        rec->elapsedMs = elapsedMsSince(rec->t0);
        rec->elapsedFrozen = true;
      }
      startWatchdog = true;
      rec->cv.notify_all();
    } else if (st == RecorderState::Finalizing) {
      // Already requested; either the render thread or the existing watchdog
      // owns the finalize.
      return 0;
    } else {
      return 0;
    }
  }

  if (startWatchdog) {
    LogInfo("recorder: stop requested");
    std::thread([rec]() {
      std::unique_lock<std::mutex> lock(rec->mutex);
      rec->cv.wait_for(lock, std::chrono::milliseconds(kWatchdogMs),
                       [&rec]() {
                         return rec->state.load() != RecorderState::Finalizing;
                       });
      const bool stillFinalizing =
          rec->state.load() == RecorderState::Finalizing;
      lock.unlock();
      if (stillFinalizing) finish(rec, false);
    }).detach();
  }
  return 0;
}

void recordingRelease(const char* sessionId) {
  if (sessionId == nullptr || sessionId[0] == '\0') return;
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return;

  const RecorderState st = rec->state.load();
  if (st == RecorderState::Recording || st == RecorderState::Finalizing)
    recordingStop(sessionId);

  {
    std::unique_lock<std::mutex> lock(rec->mutex);
    rec->cv.wait_for(lock, std::chrono::milliseconds(kReleaseWaitMs), [&rec]() {
      const RecorderState s = rec->state.load();
      return s == RecorderState::Saved || s == RecorderState::Error ||
             s == RecorderState::Idle;
    });
  }

  {
    std::lock_guard<std::mutex> lock(g_recordersMutex);
    std::map<std::string, std::shared_ptr<Recorder>>::iterator it =
        g_recorders.find(sessionId);
    if (it != g_recorders.end() && it->second == rec) g_recorders.erase(it);
  }
}

bool recordingActiveFor(const char* sessionId) {
  if (sessionId == nullptr || sessionId[0] == '\0') return false;
  std::lock_guard<std::mutex> lock(g_recordersMutex);
  for (std::map<std::string, std::shared_ptr<Recorder>>::const_iterator it =
           g_recorders.begin();
       it != g_recorders.end(); ++it) {
    if (it->first == sessionId) {
      const RecorderState st = it->second->state.load();
      return st == RecorderState::Recording || st == RecorderState::Finalizing;
    }
  }
  return false;
}

std::string recordingStatusJson(const char* sessionId) {
  if (sessionId == nullptr || sessionId[0] == '\0')
    return "{\"state\":\"idle\"}";
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return "{\"state\":\"idle\"}";

  std::lock_guard<std::mutex> lock(rec->mutex);
  const RecorderState st = rec->state.load();
  if (st == RecorderState::Idle) return "{\"state\":\"idle\"}";

  int64_t elapsed = rec->elapsedMs;
  if (st == RecorderState::Recording) elapsed = elapsedMsSince(rec->t0);

  std::string out = "{\"state\":\"";
  out += stateName(st);
  out += "\",\"elapsedMs\":" + std::to_string(elapsed);
  out += ",\"path\":\"" + jsonEscape(rec->path) + "\"";
  out += ",\"width\":" + std::to_string(rec->width);
  out += ",\"height\":" + std::to_string(rec->height);
  int audioTracks = 0;
  {
    std::lock_guard<std::mutex> audioLock(rec->audioMutex);
    if (rec->audio) audioTracks = rec->audio->audioTrackCount();
  }
  if (audioTracks > 0) out += ",\"audioTracks\":" + std::to_string(audioTracks);
  out += ",\"error\":\"" + jsonEscape(rec->error) + "\"}";
  return out;
}

void recordingSubmitFrame(const char* sessionId, unsigned texture, bool external,
                          const float* texMatrix16, int frameWidth, int frameHeight,
                          bool newFrame) {
  if (sessionId == nullptr || sessionId[0] == '\0') return;
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return;

  if (rec->state.load() == RecorderState::Finalizing) {
    // The render thread has a GL context: finalize synchronously so the
    // VideoTrack can release its GL objects. finish() itself claims the work.
    if (!rec->finishing.load()) finish(rec, true);
    return;
  }

  bool shouldFinish = false;
  {
    std::lock_guard<std::mutex> lock(rec->videoMutex);
    const RecorderState st = rec->state.load();
    if (st == RecorderState::Finalizing) {
      shouldFinish = true;
    } else if (st == RecorderState::Recording && rec->video) {
      const int64_t elapsedUs = static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - rec->t0)
              .count());
      const int64_t minIntervalUs =
          newFrame ? kMinSubmitIntervalUs : kIdleSubmitIntervalUs;
      if (rec->haveSubmitted &&
          elapsedUs - rec->lastSubmitUs < minIntervalUs)
        return;
      int64_t ptsUs = snapToFrameGrid(elapsedUs);
      if (rec->haveSubmitted && ptsUs <= rec->lastSubmittedPtsUs)
        ptsUs = rec->lastSubmittedPtsUs + 1000000LL / 30;
      rec->haveSubmitted = true;
      rec->lastSubmitUs = elapsedUs;
      rec->lastSubmittedPtsUs = ptsUs;
      rec->lastTexture = texture;
      rec->lastExternal = external;
      rec->lastFrameWidth = frameWidth;
      rec->lastFrameHeight = frameHeight;
      if (texMatrix16 != nullptr) {
        std::memcpy(rec->lastMatrix, texMatrix16, sizeof(rec->lastMatrix));
      } else {
        static const float kIdentity[16] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f};
        std::memcpy(rec->lastMatrix, kIdentity, sizeof(rec->lastMatrix));
      }
      rec->haveLastFrame = true;
      rec->video->submit(rec->lastTexture, rec->lastExternal, rec->lastMatrix,
                          rec->lastFrameWidth, rec->lastFrameHeight, ptsUs);
    }
  }
  if (shouldFinish) finish(rec, true);
}

void recordingPushRemotePcm(const char* sessionId, const int16_t* data,
                            size_t frames, int sampleRate, int channels) {
  if (sessionId == nullptr || sessionId[0] == '\0') return;
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return;
  if (rec->state.load() != RecorderState::Recording) return;

  // Never block on the audio callback thread: drop the buffer if the track is
  // being torn down instead of waiting for the mutex.
  std::unique_lock<std::mutex> lock(rec->audioMutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  if (rec->state.load() != RecorderState::Recording || !rec->audio) return;
  rec->audio->pushRemotePcm(data, frames, sampleRate, channels);
}

void recordingPushPlaybackPcm(const char* sessionId, const int16_t* data,
                              size_t frames, int sampleRate, int channels) {
  if (sessionId == nullptr || sessionId[0] == '\0') return;
  std::shared_ptr<Recorder> rec = findRecorder(sessionId);
  if (!rec) return;
  if (rec->state.load() != RecorderState::Recording) return;

  // Never block on the audio callback thread: drop the buffer if the track is
  // being torn down instead of waiting for the mutex.
  std::unique_lock<std::mutex> lock(rec->audioMutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  if (rec->state.load() != RecorderState::Recording || !rec->audio) return;
  rec->audio->pushPlaybackPcm(data, frames, sampleRate, channels);
}

}  // namespace tianguan
