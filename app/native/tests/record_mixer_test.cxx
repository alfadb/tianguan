// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host-side unit test for app/native/record_mixer.h / record_mixer.cxx.
//
// Standard library only: this binary must build and run on the development
// host without the OHOS headers or any device. It is wired into CTest by
// app/native/CMakeLists.txt in the host (non-OHOS) branch only.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "../record_mixer.h"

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

}  // namespace

#define CHECK(cond) Check((cond), #cond, __LINE__)

int main() {
  using tianguan::record::kBufferFrames;
  using tianguan::record::kSourceCount;
  using tianguan::record::kSourceMic;
  using tianguan::record::kSourceRemote;
  using tianguan::record::RecordMixer;

  // --- 1. Single source data passes through unchanged ---
  {
    RecordMixer mixer;
    const int16_t input[] = {100, -100, 32767, -32768, 0, 12345};
    mixer.push(kSourceRemote, input, 3, 2);
    int16_t out[6] = {};
    CHECK(mixer.pull(out, 3) == 3);
    for (int i = 0; i < 6; ++i) CHECK(out[i] == input[i]);
  }

  // --- 2. Two sources sum and saturate to the int16 range ---
  {
    RecordMixer mixer;
    const int16_t high[] = {32767, 32767, 20000, -20000};
    const int16_t low[] = {32767, 32767, -20000, 20000};
    mixer.push(kSourceRemote, high, 2, 2);
    mixer.push(kSourceMic, low, 2, 2);
    int16_t out[4] = {};
    CHECK(mixer.pull(out, 2) == 2);
    CHECK(out[0] == 32767);
    CHECK(out[1] == 32767);
    CHECK(out[2] == 0);
    CHECK(out[3] == 0);

    const int16_t minA[] = {-32768, -32768};
    const int16_t minB[] = {-32768, -32768};
    mixer.push(kSourceRemote, minA, 1, 2);
    mixer.push(kSourceMic, minB, 1, 2);
    int16_t outMin[2] = {};
    CHECK(mixer.pull(outMin, 1) == 1);
    CHECK(outMin[0] == -32768);
    CHECK(outMin[1] == -32768);
  }

  // --- 3. Mono input is copied to both output channels ---
  {
    RecordMixer mixer;
    const int16_t mono[] = {123, -456, 32767};
    mixer.push(kSourceRemote, mono, 3, 1);
    int16_t out[6] = {};
    CHECK(mixer.pull(out, 3) == 3);
    CHECK(out[0] == 123 && out[1] == 123);
    CHECK(out[2] == -456 && out[3] == -456);
    CHECK(out[4] == 32767 && out[5] == 32767);
  }

  // --- 4. Buffer overflow drops the oldest frames ---
  {
    RecordMixer mixer;
    std::vector<int16_t> input(kBufferFrames * 2);
    for (size_t i = 0; i < kBufferFrames; ++i) {
      input[i * 2] = static_cast<int16_t>(static_cast<int>(i % 20000) - 10000);
      input[i * 2 + 1] =
          static_cast<int16_t>(static_cast<int>((i * 7) % 20000) - 10000);
    }
    mixer.push(kSourceRemote, input.data(), kBufferFrames, 2);

    const int16_t newest[] = {1111, -2222};
    mixer.push(kSourceRemote, newest, 1, 2);

    std::vector<int16_t> out(kBufferFrames * 2);
    CHECK(mixer.pull(out.data(), kBufferFrames) == kBufferFrames);
    // Old frame 0 was evicted; frame 1 is now first.
    CHECK(out[0] == input[1 * 2]);
    CHECK(out[1] == input[1 * 2 + 1]);
    // Last old frame precedes the newest frame.
    const size_t lastOld = (kBufferFrames - 1) * 2;
    CHECK(out[(kBufferFrames - 2) * 2] == input[lastOld]);
    CHECK(out[(kBufferFrames - 2) * 2 + 1] == input[lastOld + 1]);
    // The newest frame is at the tail.
    CHECK(out[(kBufferFrames - 1) * 2] == newest[0]);
    CHECK(out[(kBufferFrames - 1) * 2 + 1] == newest[1]);

    int16_t empty[2] = {7, 7};
    CHECK(mixer.pull(empty, 1) == 0);
    CHECK(empty[0] == 0 && empty[1] == 0);
  }

  // --- 5. pull pads shortage with silence and returns the real frame count ---
  {
    RecordMixer mixer;
    const int16_t input[] = {10, 20, 30, 40};
    mixer.push(kSourceRemote, input, 2, 2);
    int16_t out[8];
    for (int i = 0; i < 8; ++i) out[i] = 99;
    CHECK(mixer.pull(out, 4) == 2);
    CHECK(out[0] == 10 && out[1] == 20);
    CHECK(out[2] == 30 && out[3] == 40);
    CHECK(out[4] == 0 && out[5] == 0);
    CHECK(out[6] == 0 && out[7] == 0);

    int16_t none[4] = {5, 5, 5, 5};
    CHECK(mixer.pull(none, 2) == 0);
    CHECK(none[0] == 0 && none[1] == 0 && none[2] == 0 && none[3] == 0);
  }

  // --- 6. Writes to a disabled source are discarded ---
  {
    RecordMixer mixer;
    mixer.setEnabled(kSourceMic, false);
    const int16_t mic[] = {1000, 1000, 2000, 2000};
    mixer.push(kSourceMic, mic, 2, 2);
    int16_t out[4] = {9, 9, 9, 9};
    CHECK(mixer.pull(out, 2) == 0);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);

    // The other source still works and the disabled source contributes silence.
    const int16_t remote[] = {7, 8};
    mixer.push(kSourceRemote, remote, 1, 2);
    CHECK(mixer.pull(out, 1) == 1);
    CHECK(out[0] == 7 && out[1] == 8);
  }

  // --- 7. reset clears both sources ---
  {
    RecordMixer mixer;
    const int16_t a[] = {1, 2, 3, 4};
    const int16_t b[] = {5, 6, 7, 8};
    mixer.push(kSourceRemote, a, 2, 2);
    mixer.push(kSourceMic, b, 2, 2);
    mixer.reset();
    int16_t out[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    CHECK(mixer.pull(out, 4) == 0);
    for (int i = 0; i < 8; ++i) CHECK(out[i] == 0);
  }

  // --- Misc guards: invalid channels and null data are ignored ---
  {
    RecordMixer mixer;
    const int16_t input[] = {1, 2, 3, 4};
    mixer.push(kSourceRemote, input, 2, 3);
    mixer.push(kSourceRemote, nullptr, 2, 2);
    int16_t out[2] = {9, 9};
    CHECK(mixer.pull(out, 1) == 0);
    CHECK(out[0] == 0 && out[1] == 0);
    CHECK(kSourceCount == 2);
  }

  if (gFailures == 0) {
    std::printf("ALL PASS (%d checks)\n", gChecks);
    return 0;
  }
  std::printf("FAILED: %d of %d checks failed\n", gFailures, gChecks);
  return 1;
}
