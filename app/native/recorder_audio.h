// SPDX-License-Identifier: GPL-3.0-or-later
//
// Audio track for session recording: AAC 48 kHz mixed track plus optional
// remote/microphone stems. Declarations only; the implementation is provided
// by the audio-track translation unit.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

struct OH_AVMuxer;

namespace tianguan {
namespace record {

enum class EchoCancelMode { None = 0, System = 1, Software = 2 };

struct AudioTrackOptions {
  bool remoteAudio = false;
  bool microphone = false;
  EchoCancelMode echoCancel = EchoCancelMode::None;
  bool stems = false;
};

class AudioTrack {
 public:
  virtual ~AudioTrack() = default;

  // Called before OH_AVMuxer_Start: adds the AAC 48 kHz / 2 channel track.
  virtual bool attach(OH_AVMuxer* muxer, int32_t* trackIndex, std::string* errorMsg) = 0;

  // Number of audio tracks actually added to the muxer (1..3).
  virtual int audioTrackCount() const = 0;

  virtual bool start(std::string* errorMsg) = 0;
  virtual void pushRemotePcm(const int16_t* data, size_t frames, int sampleRate,
                             int channels) = 0;
  // Reference signal for software AEC: the PCM the local renderer actually
  // wrote (zeros when muted), fed regardless of remoteAudio.
  virtual void pushPlaybackPcm(const int16_t* data, size_t frames, int sampleRate,
                               int channels) = 0;

  virtual void endOfStream() = 0;
  virtual bool waitEos(int timeoutMs) = 0;
  virtual void destroy() = 0;
};

std::unique_ptr<AudioTrack> makeAudioTrack(const AudioTrackOptions& options);

}  // namespace record
}  // namespace tianguan
