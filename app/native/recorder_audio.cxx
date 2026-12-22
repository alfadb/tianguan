// SPDX-License-Identifier: GPL-3.0-or-later
//
// Audio track for session recording (see recorder_audio.h).
//
// Pipeline: remote PCM (converted to 48 kHz stereo S16LE with libswresample
// when the input format differs) and the optional microphone are mixed by
// RecordMixer. A feeder thread paces one 1024-frame AAC block every
// 1024/48000 s, pulls the mixed/stem PCM into each OH_AudioCodec input buffer
// and submits it. Encoded output buffers are written to the shared OH_AVMuxer
// and returned to their encoder.
//
// Threading:
//   * OnNeedInputBuffer/OnNewOutputBuffer/OnError run on AVCodec callback
//     threads. Input buffers go into a queue guarded by mutex_.
//   * OnMicReadData runs on the system audio thread: it only pushes mono PCM
//     into the mixer, never blocks on I/O and never throws.
//   * pushRemotePcm runs on the remote audio callback thread; the matching
//     format fast path goes straight to the mixer, the conversion path
//     serializes on swrMutex_.
//   * Each encoder's input queue, eos and error are protected by mutex_; cv_
//     wakes the feeder and waitEos().
#include "recorder_audio.h"

#include "record_mixer.h"
#include "recorder_aec.h"

#include <hilog/log.h>
#include <multimedia/native_audio_channel_layout.h>
#include <multimedia/player_framework/native_avbuffer.h>
#include <multimedia/player_framework/native_avcodec_audiocodec.h>
#include <multimedia/player_framework/native_avcodec_base.h>
#include <multimedia/player_framework/native_avformat.h>
#include <multimedia/player_framework/native_avmuxer.h>
#include <ohaudio/native_audiocapturer.h>
#include <ohaudio/native_audiostreambuilder.h>
#include <ohaudio/native_audiostream_base.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// FFmpeg 的 swresample / libavutil 头没有 extern "C" 保护（上游按 C 使用），
// C++ 里必须自己包一层，否则链接不到静态库里的 C 符号。
extern "C" {
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

namespace tianguan {
namespace record {
namespace {

const char* kTag = "TianguanRecord";
const unsigned int kDomain = 0x0000;
const int32_t kAacBitrate = 128000;
const int32_t kRemoteStemBitrate = 96000;
const int32_t kMicStemBitrate = 64000;
const int kAacFrameSamples = 1024;
// 1024 stereo S16LE frames = 4096 bytes, the encoder input request size.
const size_t kPcmBytesPerBlock = 4096;
const int kInputWaitMs = 20;
const int kEosInputWaitMs = 200;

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

void LogError(const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "%{public}s", line);
}

void SetError(std::string* errorMsg, const std::string& message) {
  if (errorMsg != nullptr) *errorMsg = message;
}

class AudioTrackImpl : public AudioTrack {
 public:
  explicit AudioTrackImpl(const AudioTrackOptions& options) : options_(options) {}
  ~AudioTrackImpl() override { destroy(); }

  bool attach(OH_AVMuxer* muxer, int32_t* trackIndex, std::string* errorMsg) override;
  int audioTrackCount() const override {
    return static_cast<int>(encoders_.size());
  }
  bool start(std::string* errorMsg) override;
  void pushRemotePcm(const int16_t* data, size_t frames, int sampleRate,
                     int channels) override;
  void pushPlaybackPcm(const int16_t* data, size_t frames, int sampleRate,
                       int channels) override;
  void endOfStream() override;
  bool waitEos(int timeoutMs) override;
  void destroy() override;

 private:
  struct InputSlot {
    uint32_t index;
    OH_AVBuffer* buffer;
  };

  struct AacEncoder {
    enum class Kind { Mixed, Remote, Mic };
    OH_AVCodec* codec = nullptr;
    int32_t trackIndex = -1;
    int channels = 0;
    int64_t bitrate = 0;
    Kind kind = Kind::Mixed;
    std::deque<InputSlot> inputs;
    bool eos = false;
    bool error = false;
    bool started = false;
    bool loggedNoInput = false;
  };

  static void OnError(OH_AVCodec* codec, int32_t errorCode, void* userData);
  static void OnStreamChanged(OH_AVCodec* codec, OH_AVFormat* format,
                               void* userData);
  static void OnNeedInputBuffer(OH_AVCodec* codec, uint32_t index,
                                 OH_AVBuffer* buffer, void* userData);
  static void OnNewOutputBuffer(OH_AVCodec* codec, uint32_t index,
                                 OH_AVBuffer* buffer, void* userData);
  static void OnMicReadData(OH_AudioCapturer* capturer, void* userData,
                             void* audioData, int32_t audioDataSize);
  static void OnFastStatusChange(OH_AudioCapturer* capturer, void* userData,
                                  OH_AudioStream_FastStatus status);
  static void OnSensitiveRecordPermit(OH_AudioCapturer* capturer,
                                      void* userData, bool isPermitted);

  AacEncoder* findEncoderLocked(OH_AVCodec* codec);
  bool startEncoder(AacEncoder* encoder, std::string* errorMsg);
  bool startCapturer(std::string* errorMsg);
  void releaseCapturer();
  void feederLoop();
  void handleOutputBuffer(OH_AVCodec* codec, uint32_t index, OH_AVBuffer* buffer);
  bool ensureResamplerLocked(int sampleRate, int channels);
  template <typename Sink>
  void convertTo48kStereo(const int16_t* data, size_t frames, int sampleRate,
                          int channels, Sink&& sink);

  AudioTrackOptions options_;
  OH_AVMuxer* muxer_ = nullptr;
  bool attached_ = false;
  bool started_ = false;

  std::vector<std::unique_ptr<AacEncoder>> encoders_;
  OH_AudioCapturer* capturer_ = nullptr;
  bool capturerStarted_ = false;

  RecordMixer mixer_;
  std::unique_ptr<EchoCanceller> aec_;
  // Scratch buffers: playbackMono_ is used on the renderer callback thread,
  // micAecBuffer_ on the system audio capture thread.
  std::vector<int16_t> playbackMono_;
  std::vector<int16_t> micAecBuffer_;
  std::thread feeder_;

  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_ = false;
  // Written only by the feeder thread; read by endOfStream() after join().
  int64_t framesFed_ = 0;

  // Swresample state for remote PCM whose format differs from 48 kHz stereo.
  std::mutex swrMutex_;
  SwrContext* swr_ = nullptr;
  int swrRate_ = 0;
  int swrChannels_ = 0;
  std::vector<uint8_t> swrBuffer_;

  // Output-callback-only state, atomic so callback threads never race.
  std::atomic<bool> loggedWriteFailure_{false};
  std::atomic<bool> loggedSmallBuffer_{false};
  std::atomic<bool> loggedPushFailure_{false};
  std::atomic<bool> loggedSetAttrFailure_{false};
};

bool AudioTrackImpl::attach(OH_AVMuxer* muxer, int32_t* trackIndex,
                            std::string* errorMsg) {
  if (muxer == nullptr || trackIndex == nullptr) {
    SetError(errorMsg, "音频轨参数无效");
    return false;
  }
  if (attached_) {
    SetError(errorMsg, "音频轨已添加");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    encoders_.clear();
  }
  struct Spec {
    AacEncoder::Kind kind;
    int channels;
    int64_t bitrate;
    bool stem;
  };
  std::vector<Spec> specs;
  const bool stems =
      options_.stems && options_.remoteAudio && options_.microphone;
  if (options_.stems && !stems) {
    LogInfo("audio: stems requested but needs both remote and microphone; using "
            "single mixed track");
  }
  specs.push_back({AacEncoder::Kind::Mixed, kChannels, kAacBitrate, false});
  if (stems) {
    specs.push_back({AacEncoder::Kind::Remote, kChannels, kRemoteStemBitrate,
                     true});
    specs.push_back({AacEncoder::Kind::Mic, 1, kMicStemBitrate, true});
  }
  for (const Spec& spec : specs) {
    OH_AVFormat* format = OH_AVFormat_Create();
    if (format == nullptr) {
      if (!spec.stem) {
        SetError(errorMsg, "音频格式创建失败");
        return false;
      }
      LogError("audio: audio stem format create failed; dropping track");
      continue;
    }
    OH_AVFormat_SetStringValue(format, OH_MD_KEY_CODEC_MIME,
                               OH_AVCODEC_MIMETYPE_AUDIO_AAC);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_AUD_SAMPLE_RATE, kSampleRate);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_AUD_CHANNEL_COUNT,
                            spec.channels);
    OH_AVFormat_SetIntValue(format, OH_MD_KEY_PROFILE,
                            static_cast<int32_t>(AAC_PROFILE_LC));
    int32_t index = -1;
    const OH_AVErrCode result = OH_AVMuxer_AddTrack(muxer, &index, format);
    OH_AVFormat_Destroy(format);
    if (result != AV_ERR_OK) {
      if (!spec.stem) {
        SetError(errorMsg, "添加音频轨失败: " +
                               std::to_string(static_cast<int>(result)));
        return false;
      }
      LogError("audio: audio stem AddTrack failed (%d); dropping track",
               static_cast<int>(result));
      continue;
    }
    std::unique_ptr<AacEncoder> encoder(new AacEncoder());
    encoder->trackIndex = index;
    encoder->channels = spec.channels;
    encoder->bitrate = spec.bitrate;
    encoder->kind = spec.kind;
    int position = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      encoders_.push_back(std::move(encoder));
      position = static_cast<int>(encoders_.size()) - 1;
    }
    LogInfo("audio: track %d: index=%d channels=%d bitrate=%lld", position,
            static_cast<int>(index), spec.channels,
            static_cast<long long>(spec.bitrate));
  }
  int count = 0;
  int32_t mixedTrackIndex = -1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    count = static_cast<int>(encoders_.size());
    if (count > 0) mixedTrackIndex = encoders_[0]->trackIndex;
  }
  if (count <= 0) {
    SetError(errorMsg, "添加音频轨失败");
    return false;
  }
  muxer_ = muxer;
  attached_ = true;
  *trackIndex = mixedTrackIndex;
  LogInfo("audio: %d audio track(s)", count);
  return true;
}

AudioTrackImpl::AacEncoder* AudioTrackImpl::findEncoderLocked(
    OH_AVCodec* codec) {
  if (codec == nullptr) return nullptr;
  for (auto& encoder : encoders_) {
    if (encoder->codec == codec) return encoder.get();
  }
  return nullptr;
}

bool AudioTrackImpl::startEncoder(AacEncoder* encoder,
                                  std::string* errorMsg) {
  OH_AVCodec* codec =
      OH_AudioCodec_CreateByMime(OH_AVCODEC_MIMETYPE_AUDIO_AAC, true);
  if (codec == nullptr) {
    SetError(errorMsg, "音频编码器创建失败");
    return false;
  }

  OH_AVCodecCallback callbacks;
  std::memset(&callbacks, 0, sizeof(callbacks));
  callbacks.onError = &AudioTrackImpl::OnError;
  callbacks.onStreamChanged = &AudioTrackImpl::OnStreamChanged;
  callbacks.onNeedInputBuffer = &AudioTrackImpl::OnNeedInputBuffer;
  callbacks.onNewOutputBuffer = &AudioTrackImpl::OnNewOutputBuffer;
  OH_AVErrCode result = OH_AudioCodec_RegisterCallback(codec, callbacks, this);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "音频编码器注册回调失败: " +
                           std::to_string(static_cast<int>(result)));
    (void)OH_AudioCodec_Destroy(codec);
    return false;
  }

  OH_AVFormat* format = OH_AVFormat_Create();
  if (format == nullptr) {
    SetError(errorMsg, "音频编码格式创建失败");
    (void)OH_AudioCodec_Destroy(codec);
    return false;
  }
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_AUD_CHANNEL_COUNT,
                          encoder->channels);
  OH_AVFormat_SetIntValue(format, OH_MD_KEY_AUD_SAMPLE_RATE, kSampleRate);
  OH_AVFormat_SetLongValue(format, OH_MD_KEY_BITRATE,
                           static_cast<int64_t>(encoder->bitrate));
  OH_AVFormat_SetIntValue(
      format, OH_MD_KEY_AUDIO_SAMPLE_FORMAT,
      static_cast<int32_t>(OH_BitsPerSample::SAMPLE_S16LE));
  OH_AVFormat_SetLongValue(
      format, OH_MD_KEY_CHANNEL_LAYOUT,
      static_cast<int64_t>(encoder->channels == 1
                               ? OH_AudioChannelLayout::CH_LAYOUT_MONO
                               : OH_AudioChannelLayout::CH_LAYOUT_STEREO));
  result = OH_AudioCodec_Configure(codec, format);
  OH_AVFormat_Destroy(format);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "音频编码器配置失败: " +
                           std::to_string(static_cast<int>(result)));
    (void)OH_AudioCodec_Destroy(codec);
    return false;
  }

  result = OH_AudioCodec_Prepare(codec);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "音频编码器准备失败: " +
                           std::to_string(static_cast<int>(result)));
    (void)OH_AudioCodec_Destroy(codec);
    return false;
  }

  encoder->codec = codec;
  result = OH_AudioCodec_Start(codec);
  if (result != AV_ERR_OK) {
    SetError(errorMsg, "音频编码器启动失败: " +
                           std::to_string(static_cast<int>(result)));
    encoder->codec = nullptr;
    (void)OH_AudioCodec_Destroy(codec);
    return false;
  }
  encoder->started = true;
  return true;
}

bool AudioTrackImpl::startCapturer(std::string* errorMsg) {
  OH_AudioStreamBuilder* builder = nullptr;
  OH_AudioStream_Result result =
      OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_CAPTURER);
  if (result != AUDIOSTREAM_SUCCESS || builder == nullptr) {
    SetError(errorMsg, "麦克风采集器创建失败: " +
                           std::to_string(static_cast<int>(result)));
    return false;
  }
  struct Step {
    const char* name;
    OH_AudioStream_Result result;
  };
  const bool systemSource = options_.echoCancel == EchoCancelMode::System;
  const Step steps[] = {
      {"SetCapturerInfo",
       OH_AudioStreamBuilder_SetCapturerInfo(
           builder, systemSource ? AUDIOSTREAM_SOURCE_TYPE_VOICE_COMMUNICATION
                                  : AUDIOSTREAM_SOURCE_TYPE_MIC)},
      {"SetSamplingRate",
       OH_AudioStreamBuilder_SetSamplingRate(builder, kSampleRate)},
      {"SetChannelCount", OH_AudioStreamBuilder_SetChannelCount(builder, 1)},
      {"SetSampleFormat",
       OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_S16LE)},
      {"SetEncodingType",
       OH_AudioStreamBuilder_SetEncodingType(builder,
                                             AUDIOSTREAM_ENCODING_TYPE_RAW)},
      {"SetCapturerReadDataCallback",
       OH_AudioStreamBuilder_SetCapturerReadDataCallback(
           builder, &AudioTrackImpl::OnMicReadData, this)},
      {"SetCapturerFastStatusChangeCallback",
       OH_AudioStreamBuilder_SetCapturerFastStatusChangeCallback(
           builder, &AudioTrackImpl::OnFastStatusChange, this)},
      {"SetSensitiveRecordPermitCallback",
       OH_AudioStreamBuilder_SetSensitiveRecordPermitCallback(
           builder, &AudioTrackImpl::OnSensitiveRecordPermit, this)},
  };
  for (const Step& step : steps) {
    if (step.result == AUDIOSTREAM_SUCCESS) continue;
    SetError(errorMsg, std::string("麦克风参数设置失败(") + step.name + "): " +
                           std::to_string(static_cast<int>(step.result)));
    (void)OH_AudioStreamBuilder_Destroy(builder);
    return false;
  }
  OH_AudioCapturer* created = nullptr;
  result = OH_AudioStreamBuilder_GenerateCapturer(builder, &created);
  (void)OH_AudioStreamBuilder_Destroy(builder);
  if (result != AUDIOSTREAM_SUCCESS || created == nullptr) {
    SetError(errorMsg, "麦克风采集器生成失败: " +
                           std::to_string(static_cast<int>(result)));
    if (created != nullptr) (void)OH_AudioCapturer_Release(created);
    return false;
  }
  result = OH_AudioCapturer_Start(created);
  if (result != AUDIOSTREAM_SUCCESS) {
    SetError(errorMsg, "麦克风采集启动失败: " +
                           std::to_string(static_cast<int>(result)));
    (void)OH_AudioCapturer_Release(created);
    return false;
  }
  capturer_ = created;
  capturerStarted_ = true;
  const char* mode = "none";
  switch (options_.echoCancel) {
    case EchoCancelMode::System: mode = "system"; break;
    case EchoCancelMode::Software: mode = "software"; break;
    case EchoCancelMode::None:
    default: mode = "none"; break;
  }
  LogInfo("audio: capturer started: source=%s, echoCancel=%s",
          systemSource ? "voice-communication" : "mic", mode);
  return true;
}

bool AudioTrackImpl::start(std::string* errorMsg) {
  if (started_) {
    SetError(errorMsg, "音频轨已启动");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = false;
    framesFed_ = 0;
    for (auto& encoder : encoders_) {
      encoder->inputs.clear();
      encoder->eos = false;
      encoder->error = false;
      encoder->started = false;
      encoder->loggedNoInput = false;
    }
  }
  loggedWriteFailure_.store(false);
  loggedSmallBuffer_.store(false);
  loggedPushFailure_.store(false);
  loggedSetAttrFailure_.store(false);

  for (size_t i = 0; i < encoders_.size(); ++i) {
    AacEncoder* encoder = encoders_[i].get();
    std::string encodeError;
    if (startEncoder(encoder, &encodeError)) continue;
    if (i == 0) {
      if (errorMsg != nullptr) *errorMsg = encodeError;
      destroy();
      return false;
    }
    LogError("audio: stem encoder start failed (track %d): %s",
             static_cast<int>(encoder->trackIndex), encodeError.c_str());
    std::lock_guard<std::mutex> lock(mutex_);
    encoder->codec = nullptr;
    encoder->error = true;
  }
  if (options_.microphone &&
      options_.echoCancel == EchoCancelMode::Software) {
    aec_ = EchoCanceller::create();
    if (!aec_) {
      LogWarn("audio: software AEC create failed; mic stays unprocessed");
    }
  }
  if (options_.microphone && !startCapturer(errorMsg)) {
    destroy();
    return false;
  }
  try {
    feeder_ = std::thread(&AudioTrackImpl::feederLoop, this);
  } catch (...) {
    SetError(errorMsg, "音频喂料线程创建失败");
    destroy();
    return false;
  }
  started_ = true;
  return true;
}

bool AudioTrackImpl::ensureResamplerLocked(int sampleRate, int channels) {
  if (swr_ != nullptr && swrRate_ == sampleRate && swrChannels_ == channels) {
    return true;
  }
  swr_free(&swr_);
  swrRate_ = 0;
  swrChannels_ = 0;
  AVChannelLayout inLayout;
  std::memset(&inLayout, 0, sizeof(inLayout));
  const uint64_t inMask =
      channels == 1 ? AV_CH_LAYOUT_MONO : AV_CH_LAYOUT_STEREO;
  av_channel_layout_from_mask(&inLayout, inMask);
  AVChannelLayout outLayout;
  std::memset(&outLayout, 0, sizeof(outLayout));
  av_channel_layout_from_mask(&outLayout, AV_CH_LAYOUT_STEREO);
  const int allocResult = swr_alloc_set_opts2(
      &swr_, &outLayout, AV_SAMPLE_FMT_S16, kSampleRate, &inLayout,
      AV_SAMPLE_FMT_S16, sampleRate, 0, nullptr);
  av_channel_layout_uninit(&inLayout);
  av_channel_layout_uninit(&outLayout);
  if (allocResult < 0 || swr_ == nullptr) {
    LogWarn("audio: swr_alloc_set_opts2 failed [%d] (%dHz %dch)", allocResult,
            sampleRate, channels);
    swr_free(&swr_);
    return false;
  }
  const int initResult = swr_init(swr_);
  if (initResult < 0) {
    LogWarn("audio: swr_init failed [%d] (%dHz %dch)", initResult, sampleRate,
            channels);
    swr_free(&swr_);
    return false;
  }
  swrRate_ = sampleRate;
  swrChannels_ = channels;
  return true;
}

template <typename Sink>
void AudioTrackImpl::convertTo48kStereo(const int16_t* data, size_t frames,
                                        int sampleRate, int channels,
                                        Sink&& sink) {
  if (data == nullptr || frames == 0) return;
  if (channels != 1 && channels != 2) return;
  if (sampleRate <= 0) return;
  if (sampleRate == kSampleRate && channels == kChannels) {
    sink(data, frames);
    return;
  }
  if (frames > static_cast<size_t>(INT_MAX)) return;
  std::lock_guard<std::mutex> lock(swrMutex_);
  if (!ensureResamplerLocked(sampleRate, channels)) return;
  // Enough output room for this input plus 64 frames of resampler delay.
  const size_t outFrames = frames * static_cast<size_t>(kSampleRate) /
                               static_cast<size_t>(sampleRate) +
                           64;
  const size_t neededBytes =
      outFrames * static_cast<size_t>(kChannels) * sizeof(int16_t);
  if (swrBuffer_.size() < neededBytes) swrBuffer_.resize(neededBytes);
  const int outCapacity = static_cast<int>(
      swrBuffer_.size() / (static_cast<size_t>(kChannels) * sizeof(int16_t)));
  const uint8_t* inPtr = reinterpret_cast<const uint8_t*>(data);
  uint8_t* outPtr = swrBuffer_.data();
  // swr_convert returns 0 while the resampler is still filling its delay.
  const int converted = swr_convert(swr_, &outPtr, outCapacity, &inPtr,
                                    static_cast<int>(frames));
  if (converted <= 0) return;
  sink(reinterpret_cast<const int16_t*>(swrBuffer_.data()),
       static_cast<size_t>(converted));
}

void AudioTrackImpl::pushRemotePcm(const int16_t* data, size_t frames,
                                   int sampleRate, int channels) {
  if (!options_.remoteAudio) return;
  convertTo48kStereo(data, frames, sampleRate, channels,
                     [this](const int16_t* pcm, size_t outFrames) {
                       mixer_.push(kSourceRemote, pcm, outFrames, kChannels);
                     });
}

void AudioTrackImpl::pushPlaybackPcm(const int16_t* data, size_t frames,
                                     int sampleRate, int channels) {
  if (!aec_) return;
  convertTo48kStereo(data, frames, sampleRate, channels,
                     [this](const int16_t* pcm, size_t outFrames) {
                       playbackMono_.resize(outFrames);
                       for (size_t i = 0; i < outFrames; ++i) {
                         const int32_t sum =
                             static_cast<int32_t>(pcm[2 * i]) +
                             static_cast<int32_t>(pcm[2 * i + 1]);
                         playbackMono_[i] = static_cast<int16_t>(sum / 2);
                       }
                       aec_->pushReference(playbackMono_.data(), outFrames);
                     });
}

void AudioTrackImpl::feederLoop() {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  int16_t remoteStereo[kAacFrameSamples * kChannels];
  int16_t micStereo[kAacFrameSamples * kChannels];
  int16_t mixedStereo[kAacFrameSamples * kChannels];
  int16_t micMono[kAacFrameSamples];
  while (true) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (stop_) break;
      const int64_t targetUs = framesFed_ * 1000000LL / kSampleRate;
      const std::chrono::steady_clock::time_point target =
          t0 + std::chrono::microseconds(targetUs);
      cv_.wait_until(lock, target, [this]() { return stop_; });
      if (stop_) break;
    }

    std::vector<AacEncoder*> active;
    std::vector<InputSlot> slots;
    int32_t missingTrack = -1;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      auto allReady = [this]() {
        for (const auto& encoder : encoders_) {
          if (encoder->codec == nullptr || encoder->error) continue;
          if (encoder->inputs.empty()) return false;
        }
        return true;
      };
      const bool gotInput =
          cv_.wait_for(lock, std::chrono::milliseconds(kInputWaitMs),
                       [&]() { return stop_ || allReady(); });
      if (stop_) break;
      if (!gotInput || !allReady()) {
        for (const auto& encoder : encoders_) {
          if (encoder->codec == nullptr || encoder->error) continue;
          if (encoder->inputs.empty() && !encoder->loggedNoInput) {
            encoder->loggedNoInput = true;
            missingTrack = encoder->trackIndex;
            break;
          }
        }
      } else {
        for (const auto& encoder : encoders_) {
          if (encoder->codec == nullptr || encoder->error) continue;
          active.push_back(encoder.get());
          slots.push_back(encoder->inputs.front());
          encoder->inputs.pop_front();
        }
      }
    }
    if (missingTrack >= 0) {
      LogWarn("audio: no input buffer for track %d; skipping tick",
              static_cast<int>(missingTrack));
      continue;
    }
    if (active.empty()) continue;

    (void)mixer_.pullSource(kSourceRemote, remoteStereo, kAacFrameSamples);
    (void)mixer_.pullSource(kSourceMic, micStereo, kAacFrameSamples);
    mixStereo(remoteStereo, micStereo, mixedStereo, kAacFrameSamples);
    for (int i = 0; i < kAacFrameSamples; ++i) {
      const int32_t sum = static_cast<int32_t>(micStereo[2 * i]) +
                          static_cast<int32_t>(micStereo[2 * i + 1]);
      micMono[i] = static_cast<int16_t>(sum / 2);
    }

    const int64_t pts = framesFed_ * 1000000LL / kSampleRate;
    for (size_t i = 0; i < active.size(); ++i) {
      AacEncoder* encoder = active[i];
      const InputSlot& slot = slots[i];
      const int16_t* source = mixedStereo;
      size_t bytes = kPcmBytesPerBlock;
      if (encoder->kind == AacEncoder::Kind::Remote) {
        source = remoteStereo;
      } else if (encoder->kind == AacEncoder::Kind::Mic) {
        source = micMono;
        bytes = static_cast<size_t>(kAacFrameSamples) * sizeof(int16_t);
      }
      OH_AVCodecBufferAttr attr;
      std::memset(&attr, 0, sizeof(attr));
      attr.size = 0;
      attr.offset = 0;
      attr.pts = pts;
      attr.flags = 0;
      uint8_t* addr = OH_AVBuffer_GetAddr(slot.buffer);
      const int32_t capacity = OH_AVBuffer_GetCapacity(slot.buffer);
      if (addr != nullptr && capacity >= static_cast<int32_t>(bytes)) {
        std::memcpy(addr, source, bytes);
        attr.size = static_cast<int32_t>(bytes);
      } else if (!loggedSmallBuffer_.exchange(true)) {
        LogWarn("audio: encoder input buffer too small (%d < %zu bytes)",
                static_cast<int>(capacity), bytes);
      }
      const OH_AVErrCode attrResult =
          OH_AVBuffer_SetBufferAttr(slot.buffer, &attr);
      if (attrResult != AV_ERR_OK && !loggedSetAttrFailure_.exchange(true)) {
        LogWarn("audio: OH_AVBuffer_SetBufferAttr failed: %d",
                static_cast<int>(attrResult));
      }
      OH_AVCodec* codec = encoder->codec;
      if (codec != nullptr) {
        // Still push when the buffer was too small (size=0) so the codec never
        // stalls waiting for this index to come back.
        const OH_AVErrCode pushResult =
            OH_AudioCodec_PushInputBuffer(codec, slot.index);
        if (pushResult != AV_ERR_OK && !loggedPushFailure_.exchange(true)) {
          LogWarn("audio: OH_AudioCodec_PushInputBuffer failed: %d",
                  static_cast<int>(pushResult));
        }
      }
    }
    framesFed_ += kAacFrameSamples;
  }
}

void AudioTrackImpl::releaseCapturer() {
  if (capturer_ == nullptr) return;
  if (capturerStarted_) {
    const OH_AudioStream_Result result = OH_AudioCapturer_Stop(capturer_);
    if (result != AUDIOSTREAM_SUCCESS) {
      LogWarn("audio: OH_AudioCapturer_Stop failed: %d",
              static_cast<int>(result));
    }
    capturerStarted_ = false;
  }
  const OH_AudioStream_Result result = OH_AudioCapturer_Release(capturer_);
  if (result != AUDIOSTREAM_SUCCESS) {
    LogWarn("audio: OH_AudioCapturer_Release failed: %d",
            static_cast<int>(result));
  }
  capturer_ = nullptr;
}

void AudioTrackImpl::endOfStream() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (feeder_.joinable()) feeder_.join();
  releaseCapturer();
  aec_.reset();
  std::vector<AacEncoder*> encoders;
  int64_t pts = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pts = framesFed_ * 1000000LL / kSampleRate;
    for (auto& encoder : encoders_) encoders.push_back(encoder.get());
  }
  for (AacEncoder* encoder : encoders) {
    if (encoder->codec == nullptr) continue;
    InputSlot slot;
    bool haveSlot = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (cv_.wait_for(
              lock, std::chrono::milliseconds(kEosInputWaitMs),
              [encoder]() { return !encoder->inputs.empty(); })) {
        slot = encoder->inputs.front();
        encoder->inputs.pop_front();
        haveSlot = true;
      }
    }
    if (!haveSlot) {
      LogWarn("audio: no input buffer available for EOS (track %d)",
              static_cast<int>(encoder->trackIndex));
      continue;
    }
    OH_AVCodecBufferAttr attr;
    std::memset(&attr, 0, sizeof(attr));
    attr.size = 0;
    attr.offset = 0;
    attr.pts = pts;
    attr.flags = AVCODEC_BUFFER_FLAGS_EOS;
    const OH_AVErrCode attrResult =
        OH_AVBuffer_SetBufferAttr(slot.buffer, &attr);
    if (attrResult != AV_ERR_OK) {
      LogWarn("audio: EOS OH_AVBuffer_SetBufferAttr failed: %d",
              static_cast<int>(attrResult));
    }
    const OH_AVErrCode result =
        OH_AudioCodec_PushInputBuffer(encoder->codec, slot.index);
    if (result != AV_ERR_OK) {
      LogWarn("audio: EOS OH_AudioCodec_PushInputBuffer failed: %d",
              static_cast<int>(result));
    }
  }
}

bool AudioTrackImpl::waitEos(int timeoutMs) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (encoders_.empty()) return false;
  auto done = [this]() {
    for (const auto& encoder : encoders_) {
      if (!encoder->eos && !encoder->error) return false;
    }
    return true;
  };
  if (timeoutMs < 0) {
    cv_.wait(lock, done);
  } else {
    cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), done);
  }
  for (const auto& encoder : encoders_) {
    if (!encoder->eos || encoder->error) return false;
  }
  return true;
}

void AudioTrackImpl::destroy() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (feeder_.joinable()) feeder_.join();
  releaseCapturer();
  aec_.reset();
  std::vector<std::unique_ptr<AacEncoder>> encoders;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    encoders.swap(encoders_);
  }
  for (auto& encoder : encoders) {
    if (encoder->codec == nullptr) continue;
    if (encoder->started) {
      const OH_AVErrCode stopResult = OH_AudioCodec_Stop(encoder->codec);
      if (stopResult != AV_ERR_OK) {
        LogWarn("audio: OH_AudioCodec_Stop failed: %d",
                static_cast<int>(stopResult));
      }
      encoder->started = false;
    }
    const OH_AVErrCode destroyResult = OH_AudioCodec_Destroy(encoder->codec);
    if (destroyResult != AV_ERR_OK) {
      LogWarn("audio: OH_AudioCodec_Destroy failed: %d",
              static_cast<int>(destroyResult));
    }
    encoder->codec = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(swrMutex_);
    swr_free(&swr_);
    swrRate_ = 0;
    swrChannels_ = 0;
    swrBuffer_.clear();
  }
  mixer_.reset();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = false;
    framesFed_ = 0;
  }
  started_ = false;
  attached_ = false;
  muxer_ = nullptr;
}

void AudioTrackImpl::OnError(OH_AVCodec* codec, int32_t errorCode,
                             void* userData) {
  AudioTrackImpl* self = static_cast<AudioTrackImpl*>(userData);
  if (self == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(self->mutex_);
    AacEncoder* encoder = self->findEncoderLocked(codec);
    if (encoder != nullptr) encoder->error = true;
  }
  LogWarn("audio: encoder error code=%d", static_cast<int>(errorCode));
  self->cv_.notify_all();
}

void AudioTrackImpl::OnStreamChanged(OH_AVCodec* codec, OH_AVFormat* format,
                                     void* userData) {
  (void)codec;
  (void)format;
  (void)userData;
}

void AudioTrackImpl::OnNeedInputBuffer(OH_AVCodec* codec, uint32_t index,
                                       OH_AVBuffer* buffer, void* userData) {
  AudioTrackImpl* self = static_cast<AudioTrackImpl*>(userData);
  if (self == nullptr || buffer == nullptr) return;
  try {
    {
      std::lock_guard<std::mutex> lock(self->mutex_);
      AacEncoder* encoder = self->findEncoderLocked(codec);
      if (encoder != nullptr) {
        InputSlot slot;
        slot.index = index;
        slot.buffer = buffer;
        encoder->inputs.push_back(slot);
      }
    }
    self->cv_.notify_all();
  } catch (...) {
    // Never let an allocation failure escape the C callback.
  }
}

void AudioTrackImpl::OnNewOutputBuffer(OH_AVCodec* codec, uint32_t index,
                                       OH_AVBuffer* buffer, void* userData) {
  AudioTrackImpl* self = static_cast<AudioTrackImpl*>(userData);
  if (self != nullptr && buffer != nullptr) {
    self->handleOutputBuffer(codec, index, buffer);
  } else if (codec != nullptr) {
    OH_AudioCodec_FreeOutputBuffer(codec, index);
  }
}

void AudioTrackImpl::handleOutputBuffer(OH_AVCodec* codec, uint32_t index,
                                        OH_AVBuffer* buffer) {
  OH_AVCodecBufferAttr attr;
  std::memset(&attr, 0, sizeof(attr));
  OH_AVErrCode result = OH_AVBuffer_GetBufferAttr(buffer, &attr);
  if (result != AV_ERR_OK) {
    LogWarn("audio: OH_AVBuffer_GetBufferAttr failed: %d",
            static_cast<int>(result));
    OH_AudioCodec_FreeOutputBuffer(codec, index);
    return;
  }
  const bool eos = (attr.flags & AVCODEC_BUFFER_FLAGS_EOS) != 0;
  int32_t trackIndex = -1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    AacEncoder* encoder = findEncoderLocked(codec);
    if (encoder != nullptr) {
      trackIndex = encoder->trackIndex;
      if (eos) encoder->eos = true;
    }
  }
  if (eos) {
    cv_.notify_all();
    OH_AudioCodec_FreeOutputBuffer(codec, index);
    return;
  }
  if (attr.size > 0 && muxer_ != nullptr && trackIndex >= 0) {
    result = OH_AVMuxer_WriteSampleBuffer(muxer_,
                                          static_cast<uint32_t>(trackIndex),
                                          buffer);
    if (result != AV_ERR_OK && !loggedWriteFailure_.exchange(true)) {
      LogWarn("audio: OH_AVMuxer_WriteSampleBuffer failed: %d",
              static_cast<int>(result));
    }
  }
  // The muxer only reads the buffer; it stays owned by the encoder.
  OH_AudioCodec_FreeOutputBuffer(codec, index);
}

void AudioTrackImpl::OnMicReadData(OH_AudioCapturer* capturer, void* userData,
                                   void* audioData, int32_t audioDataSize) {
  (void)capturer;
  if (userData == nullptr || audioData == nullptr || audioDataSize <= 0) return;
  try {
    AudioTrackImpl* self = static_cast<AudioTrackImpl*>(userData);
    const size_t frames = static_cast<size_t>(audioDataSize) / sizeof(int16_t);
    if (frames > 0) {
      const int16_t* in = static_cast<const int16_t*>(audioData);
      if (self->aec_) {
        if (self->micAecBuffer_.size() < frames)
          self->micAecBuffer_.resize(frames);
        self->aec_->process(in, frames, self->micAecBuffer_.data());
        self->mixer_.push(kSourceMic, self->micAecBuffer_.data(), frames, 1);
      } else {
        self->mixer_.push(kSourceMic, in, frames, 1);
      }
    }
  } catch (...) {
    // Audio callback thread: drop the block rather than unwind into the
    // system audio service.
  }
}

void AudioTrackImpl::OnFastStatusChange(OH_AudioCapturer* capturer,
                                        void* userData,
                                        OH_AudioStream_FastStatus status) {
  (void)capturer;
  (void)userData;
  LogInfo("audio: fast status changed: %d", static_cast<int>(status));
}

void AudioTrackImpl::OnSensitiveRecordPermit(OH_AudioCapturer* capturer,
                                             void* userData, bool isPermitted) {
  (void)capturer;
  (void)userData;
  LogInfo("audio: sensitive record permit: %d", isPermitted ? 1 : 0);
}

}  // namespace

std::unique_ptr<AudioTrack> makeAudioTrack(const AudioTrackOptions& options) {
  return std::unique_ptr<AudioTrack>(new AudioTrackImpl(options));
}

}  // namespace record
}  // namespace tianguan
