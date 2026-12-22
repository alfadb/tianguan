// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host-side unit test for app/native/recorder_aec.h / recorder_aec.cxx.
//
// Links the host Speex DSP static archive from .work/speexdsp-host; wired into
// CTest by app/native/CMakeLists.txt in the host (non-OHOS) branch only.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "../recorder_aec.h"

namespace {

int gChecks = 0;
int gFailures = 0;

void Check(bool ok, const char* expression, int line) {
  ++gChecks;
  if (!ok) {
    ++gFailures;
    std::printf("FAIL: %s (line %d)\n", expression, line);
  }
}

uint32_t gRng = 0x12345678u;

uint32_t NextRandom() {
  uint32_t x = gRng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  gRng = x;
  return x;
}

// Uniform white noise in [-12000, 12000], deterministic.
int16_t WhiteNoise() {
  return static_cast<int16_t>(static_cast<int32_t>(NextRandom() % 24001u) - 12000);
}

int AbsInt(int value) { return value < 0 ? -value : value; }

}  // namespace

#define CHECK(cond) Check((cond), #cond, __LINE__)

int main() {
  using tianguan::record::EchoCanceller;
  const int kSampleRate = 48000;
  const int kFrame = 480;
  const double kTwoPi = 6.283185307179586;

  // --- 1. Without a reference the output tracks the microphone input ---
  {
    std::unique_ptr<EchoCanceller> aec = EchoCanceller::create();
    CHECK(aec != nullptr);
    if (aec) {
      const size_t total = static_cast<size_t>(kSampleRate);
      int maxDiff = 0;
      for (size_t offset = 0; offset < total; offset += kFrame) {
        int16_t mic[kFrame];
        int16_t out[kFrame];
        for (int i = 0; i < kFrame; ++i) {
          const double phase =
              kTwoPi * 440.0 * static_cast<double>(offset + i) / kSampleRate;
          mic[i] = static_cast<int16_t>(10000.0 * std::sin(phase));
        }
        const size_t produced = aec->process(mic, kFrame, out);
        CHECK(produced == static_cast<size_t>(kFrame));
        for (int i = 0; i < kFrame; ++i) {
          const int diff = AbsInt(static_cast<int>(out[i]) - static_cast<int>(mic[i]));
          if (diff > maxDiff) maxDiff = diff;
        }
      }
      std::printf("Test 1: max |out-in| without reference = %d LSB\n", maxDiff);
      CHECK(maxDiff <= 2);
      CHECK(aec->framesProcessed() == static_cast<uint64_t>(total));
      CHECK(aec->referenceUnderrun());
    }
  }

  // --- 2. Pure echo (reference delayed 100 ms, gain 0.8) is cancelled ---
  {
    const size_t total = 3u * static_cast<size_t>(kSampleRate);
    const size_t delay = static_cast<size_t>(4800);  // 100 ms
    std::vector<int16_t> ref(total);
    std::vector<int16_t> mic(total, 0);
    std::vector<int16_t> out(total, 0);
    for (size_t n = 0; n < total; ++n) ref[n] = WhiteNoise();
    for (size_t n = delay; n < total; ++n) {
      const double echoed = static_cast<double>(ref[n - delay]) * 0.8;
      mic[n] = static_cast<int16_t>(std::lround(echoed));
    }

    std::unique_ptr<EchoCanceller> aec = EchoCanceller::create();
    CHECK(aec != nullptr);
    if (aec) {
      for (size_t offset = 0; offset < total; offset += kFrame) {
        aec->pushReference(ref.data() + offset, kFrame);
        const size_t produced = aec->process(mic.data() + offset, kFrame, out.data() + offset);
        CHECK(produced == static_cast<size_t>(kFrame));
      }
      // 前 1 秒作为自适应期，只统计后 2 秒。
      const size_t start = static_cast<size_t>(kSampleRate);
      double micEnergy = 0.0;
      double outEnergy = 0.0;
      for (size_t n = start; n < total; ++n) {
        const double m = static_cast<double>(mic[n]);
        const double o = static_cast<double>(out[n]);
        micEnergy += m * m;
        outEnergy += o * o;
      }
      const double erle =
          10.0 * std::log10(micEnergy / (outEnergy > 0.0 ? outEnergy : 1e-9));
      std::printf("Test 2: ERLE over last 2 s (after 1 s adaptation) = %.2f dB\n", erle);
      CHECK(erle >= 15.0);
      CHECK(!aec->referenceUnderrun());
      CHECK(aec->framesProcessed() == static_cast<uint64_t>(total));
    }
  }

  // --- 3. Reference underrun: output still equals the microphone input ---
  {
    std::unique_ptr<EchoCanceller> aec = EchoCanceller::create();
    CHECK(aec != nullptr);
    if (aec) {
      const int kFrames = 20;
      int maxDiff = 0;
      for (int f = 0; f < kFrames; ++f) {
        int16_t mic[kFrame];
        int16_t out[kFrame];
        for (int i = 0; i < kFrame; ++i) {
          mic[i] = static_cast<int16_t>((f * 37 + i * 13) % 20001 - 10000);
        }
        aec->process(mic, kFrame, out);
        for (int i = 0; i < kFrame; ++i) {
          const int diff = AbsInt(static_cast<int>(out[i]) - static_cast<int>(mic[i]));
          if (diff > maxDiff) maxDiff = diff;
        }
      }
      std::printf("Test 3: max |out-in| with reference underrun = %d LSB\n", maxDiff);
      CHECK(maxDiff == 0);
      CHECK(aec->referenceUnderrun());
      CHECK(aec->framesProcessed() == static_cast<uint64_t>(kFrames * kFrame));

      // A null reference pointer is treated as silence: output still equals input.
      aec->pushReference(nullptr, kFrame);
      int16_t mic[kFrame];
      int16_t out[kFrame];
      for (int i = 0; i < kFrame; ++i) mic[i] = static_cast<int16_t>(i * 50 - 12000);
      aec->process(mic, kFrame, out);
      for (int i = 0; i < kFrame; ++i) CHECK(out[i] == mic[i]);

      // A null microphone pointer is treated as silence.
      int16_t silenceOut[kFrame];
      for (int i = 0; i < kFrame; ++i) silenceOut[i] = 12345;
      aec->process(nullptr, kFrame, silenceOut);
      for (int i = 0; i < kFrame; ++i) CHECK(silenceOut[i] == 0);
    }
  }

  // --- 4. Arbitrary chunk sizes: output length equals input length ---
  {
    std::unique_ptr<EchoCanceller> aec = EchoCanceller::create();
    CHECK(aec != nullptr);
    if (aec) {
      const size_t total = 3u * static_cast<size_t>(kSampleRate);
      const size_t chunks[] = {320, 640, 100};
      std::vector<int16_t> ref(total);
      std::vector<int16_t> mic(total);
      std::vector<int16_t> out(total, 12345);
      for (size_t n = 0; n < total; ++n) {
        ref[n] = WhiteNoise();
        mic[n] = WhiteNoise();
      }
      size_t fed = 0;
      size_t chunkIndex = 0;
      bool wroteAll = true;
      while (fed < total) {
        size_t chunk = chunks[chunkIndex % 3];
        ++chunkIndex;
        if (chunk > total - fed) chunk = total - fed;
        aec->pushReference(ref.data() + fed, chunk);
        const size_t produced = aec->process(mic.data() + fed, chunk, out.data() + fed);
        if (produced > chunk) wroteAll = false;
        fed += chunk;
      }
      CHECK(fed == total);
      for (size_t n = 0; n < total; ++n) {
        if (out[n] == 12345 && mic[n] != 12345) {
          wroteAll = false;
          break;
        }
      }
      CHECK(wroteAll);
      CHECK(aec->framesProcessed() == static_cast<uint64_t>(total));
      std::printf("Test 4: arbitrary chunk input total=%zu frames consumed=%llu\n",
                  total, static_cast<unsigned long long>(aec->framesProcessed()));
    }
  }

  // --- 5. Reference backlog beyond the filter length is dropped ---
  {
    std::unique_ptr<EchoCanceller> aec = EchoCanceller::create();
    CHECK(aec != nullptr);
    if (aec) {
      const size_t filterLength = 14400;
      std::vector<int16_t> ref(filterLength * 3);
      for (size_t n = 0; n < ref.size(); ++n) ref[n] = WhiteNoise();
      aec->pushReference(ref.data(), ref.size());

      std::vector<int16_t> mic(kFrame, 0);
      std::vector<int16_t> out(kFrame, 0);
      // 积压被裁剪到正好 filterLength：前 30 帧（14400 样本）都够用，无 underrun。
      for (int f = 0; f < 30; ++f) aec->process(mic.data(), kFrame, out.data());
      CHECK(!aec->referenceUnderrun());
      // 第 31 帧参考已耗尽 -> underrun。若未裁剪，这里仍应有余量。
      aec->process(mic.data(), kFrame, out.data());
      CHECK(aec->referenceUnderrun());
      CHECK(aec->framesProcessed() == static_cast<uint64_t>(31 * kFrame));
      std::printf("Test 5: backlog capped to %zu samples, underrun on frame 31\n",
                  filterLength);
    }
  }

  if (gFailures == 0) {
    std::printf("ALL PASS (%d checks)\n", gChecks);
    return 0;
  }
  std::printf("FAILED: %d of %d checks failed\n", gFailures, gChecks);
  return 1;
}
