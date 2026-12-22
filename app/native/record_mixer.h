// SPDX-License-Identifier: GPL-3.0-or-later
//
// Record mixer for session recording.
//
// Mixes the remote-host audio stream and the local microphone stream into
// one stereo 48 kHz S16LE stream. Each source has a bounded one-second ring
// buffer; push() runs on the audio callback thread and only takes a mutex,
// so it never blocks on I/O or allocates. Standard library only, so the host
// unit test can build it without any OHOS header.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tianguan {
namespace record {

constexpr int kSourceRemote = 0;
constexpr int kSourceMic = 1;
constexpr int kSourceCount = 2;

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr size_t kBufferFrames = static_cast<size_t>(kSampleRate);

class RecordMixer {
 public:
  RecordMixer();

  void setEnabled(int source, bool enabled);
  void push(int source, const int16_t* interleaved, size_t frames, int channels);
  size_t pull(int16_t* out, size_t frames);
  void reset();

 private:
  struct Source {
    std::vector<int16_t> ring;
    size_t readFrame = 0;
    size_t frameCount = 0;
    bool enabled = true;
  };

  Source sources_[kSourceCount];
  std::mutex mutex_;
};

}  // namespace record
}  // namespace tianguan
