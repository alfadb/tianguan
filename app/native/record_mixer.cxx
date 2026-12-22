// SPDX-License-Identifier: GPL-3.0-or-later
//
// Record mixer implementation. See record_mixer.h.
#include "record_mixer.h"

namespace tianguan {
namespace record {
namespace {

constexpr size_t kRingSamples = kBufferFrames * static_cast<size_t>(kChannels);

int16_t Saturate(int32_t value) {
  if (value > 32767) return 32767;
  if (value < -32768) return -32768;
  return static_cast<int16_t>(value);
}

}  // namespace

RecordMixer::RecordMixer() {
  for (int i = 0; i < kSourceCount; ++i) {
    sources_[i].ring.assign(kRingSamples, 0);
  }
}

void RecordMixer::setEnabled(int source, bool enabled) {
  if (source < 0 || source >= kSourceCount) return;
  std::lock_guard<std::mutex> lock(mutex_);
  sources_[source].enabled = enabled;
}

void RecordMixer::push(int source, const int16_t* interleaved, size_t frames,
                       int channels) {
  if (source < 0 || source >= kSourceCount) return;
  if (channels != 1 && channels != 2) return;
  if (interleaved == nullptr) return;
  if (frames == 0) return;

  std::lock_guard<std::mutex> lock(mutex_);
  Source& dst = sources_[source];
  if (!dst.enabled) return;

  for (size_t i = 0; i < frames; ++i) {
    int16_t left;
    int16_t right;
    if (channels == 1) {
      left = interleaved[i];
      right = left;
    } else {
      left = interleaved[i * 2];
      right = interleaved[i * 2 + 1];
    }
    if (dst.frameCount == kBufferFrames) {
      // Full: drop the oldest frame so the newest one fits.
      dst.readFrame = (dst.readFrame + 1) % kBufferFrames;
      --dst.frameCount;
    }
    const size_t writeFrame = (dst.readFrame + dst.frameCount) % kBufferFrames;
    dst.ring[writeFrame * 2] = left;
    dst.ring[writeFrame * 2 + 1] = right;
    ++dst.frameCount;
  }
}

size_t RecordMixer::pull(int16_t* out, size_t frames) {
  if (out == nullptr || frames == 0) return 0;

  std::lock_guard<std::mutex> lock(mutex_);
  size_t activeFrames = 0;
  for (size_t i = 0; i < frames; ++i) {
    int32_t sumLeft = 0;
    int32_t sumRight = 0;
    bool any = false;
    for (int s = 0; s < kSourceCount; ++s) {
      Source& src = sources_[s];
      if (!src.enabled || src.frameCount == 0) continue;
      const size_t index = src.readFrame * 2;
      sumLeft += src.ring[index];
      sumRight += src.ring[index + 1];
      src.readFrame = (src.readFrame + 1) % kBufferFrames;
      --src.frameCount;
      any = true;
    }
    out[i * 2] = Saturate(sumLeft);
    out[i * 2 + 1] = Saturate(sumRight);
    if (any) ++activeFrames;
  }
  return activeFrames;
}

size_t RecordMixer::pullSource(int source, int16_t* out, size_t frames) {
  if (out == nullptr || frames == 0) return 0;
  if (source < 0 || source >= kSourceCount) {
    for (size_t i = 0; i < frames * 2; ++i) out[i] = 0;
    return 0;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  Source& src = sources_[source];
  size_t produced = 0;
  if (src.enabled) {
    while (produced < frames && src.frameCount > 0) {
      const size_t index = src.readFrame * 2;
      out[produced * 2] = src.ring[index];
      out[produced * 2 + 1] = src.ring[index + 1];
      src.readFrame = (src.readFrame + 1) % kBufferFrames;
      --src.frameCount;
      ++produced;
    }
  }
  for (size_t i = produced * 2; i < frames * 2; ++i) out[i] = 0;
  return produced;
}

void mixStereo(const int16_t* a, const int16_t* b, int16_t* out, size_t frames) {
  if (out == nullptr) return;
  for (size_t i = 0; i < frames * 2; ++i) {
    const int32_t left = a != nullptr ? a[i] : 0;
    const int32_t right = b != nullptr ? b[i] : 0;
    out[i] = Saturate(left + right);
  }
}

void RecordMixer::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (int i = 0; i < kSourceCount; ++i) {
    sources_[i].readFrame = 0;
    sources_[i].frameCount = 0;
  }
}

}  // namespace record
}  // namespace tianguan
