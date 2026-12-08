// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host-side unit test for app/native/text_input.h.
//
// Standard library only: this binary must build and run on the development
// host without the OHOS EGL/GLES headers or any device. It is wired into CTest
// by app/native/CMakeLists.txt in the host (non-OHOS) branch only.

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

#include "../text_input.h"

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

std::vector<uint32_t> CodePoints(std::initializer_list<uint32_t> values) {
  return std::vector<uint32_t>(values);
}

std::vector<uint16_t> Units(std::initializer_list<uint16_t> values) {
  return std::vector<uint16_t>(values);
}

}  // namespace

#define CHECK(cond) Check((cond), #cond, __LINE__)

int main() {
  using tianguan::utf8ToCodePoints;
  using tianguan::utf8ToUtf16Units;

  // --- ASCII: one byte per code point / UTF-16 unit ---
  {
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints("abc", cps));
    const std::vector<uint32_t> expected = CodePoints({0x61, 0x62, 0x63});
    CHECK(cps == expected);

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units("abc", units));
    const std::vector<uint16_t> expectedUnits = Units({0x61, 0x62, 0x63});
    CHECK(units == expectedUnits);
  }

  // --- empty input is valid and yields no elements ---
  {
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints("", cps));
    CHECK(cps.empty());

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units("", units));
    CHECK(units.empty());
  }

  // --- Chinese "中文测试": three bytes per code point ---
  {
    const std::string text = "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95";
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints(text, cps));
    const std::vector<uint32_t> expected = CodePoints({0x4E2D, 0x6587, 0x6D4B, 0x8BD5});
    CHECK(cps == expected);

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units(text, units));
    const std::vector<uint16_t> expectedUnits =
        Units({0x4E2D, 0x6587, 0x6D4B, 0x8BD5});
    CHECK(units == expectedUnits);
  }

  // --- mixed ASCII / Chinese / digits / punctuation: "a中1, b。!" ---
  {
    const std::string text = "a\xE4\xB8\xAD" "1, b\xE3\x80\x82" "!";
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints(text, cps));
    const std::vector<uint32_t> expected =
        CodePoints({0x61, 0x4E2D, 0x31, 0x2C, 0x20, 0x62, 0x3002, 0x21});
    CHECK(cps == expected);
  }

  // --- 4-byte emoji U+1F600: one code point, a surrogate pair in UTF-16 ---
  {
    const std::string text = "\xF0\x9F\x98\x80";
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints(text, cps));
    const std::vector<uint32_t> expected = CodePoints({0x1F600});
    CHECK(cps == expected);

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units(text, units));
    const std::vector<uint16_t> expectedUnits = Units({0xD83D, 0xDE00});
    CHECK(units == expectedUnits);
  }

  // --- mixed text with an emoji in the middle: "A中😀!" ---
  {
    const std::string text = "A\xE4\xB8\xAD" "\xF0\x9F\x98\x80" "!";
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints(text, cps));
    const std::vector<uint32_t> expected = CodePoints({0x41, 0x4E2D, 0x1F600, 0x21});
    CHECK(cps == expected);

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units(text, units));
    const std::vector<uint16_t> expectedUnits = Units({0x41, 0x4E2D, 0xD83D, 0xDE00, 0x21});
    CHECK(units == expectedUnits);
  }

  // --- two- and three-byte boundary values ---
  {
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints("\xC3\xA9", cps));  // U+00E9 é
    const std::vector<uint32_t> expected = CodePoints({0xE9});
    CHECK(cps == expected);

    CHECK(utf8ToCodePoints("\xE2\x82\xAC", cps));  // U+20AC €
    const std::vector<uint32_t> expectedEuro = CodePoints({0x20AC});
    CHECK(cps == expectedEuro);
  }

  // --- U+10FFFF (the highest code point) is valid and maps to U+DBFF U+DFFF ---
  {
    const std::string text = "\xF4\x8F\xBF\xBF";
    std::vector<uint32_t> cps;
    CHECK(utf8ToCodePoints(text, cps));
    const std::vector<uint32_t> expected = CodePoints({0x10FFFF});
    CHECK(cps == expected);

    std::vector<uint16_t> units;
    CHECK(utf8ToUtf16Units(text, units));
    const std::vector<uint16_t> expectedUnits = Units({0xDBFF, 0xDFFF});
    CHECK(units == expectedUnits);
  }

  // --- malformed sequences are rejected ---
  {
    std::vector<uint32_t> cps;
    // Stray continuation byte.
    CHECK(!utf8ToCodePoints("\x80", cps));
    // Truncated three-byte sequence (E4 B8, missing the third byte).
    CHECK(!utf8ToCodePoints("\xE4\xB8", cps));
    // UTF-16 high surrogate U+D800 encoded as UTF-8 (ED A0 80).
    CHECK(!utf8ToCodePoints("\xED\xA0\x80", cps));
    // Above U+10FFFF: F4 90 80 80 encodes U+110000.
    CHECK(!utf8ToCodePoints("\xF4\x90\x80\x80", cps));
    // Overlong encoding of U+0000 (C0 80).
    CHECK(!utf8ToCodePoints("\xC0\x80", cps));
    // More overlong / truncated / invalid leads.
    CHECK(!utf8ToCodePoints("\xE0\x80\x80", cps));      // overlong three-byte
    CHECK(!utf8ToCodePoints("\xF0\x80\x80\x80", cps));  // overlong four-byte
    CHECK(!utf8ToCodePoints("\xC2", cps));              // truncated two-byte
    CHECK(!utf8ToCodePoints("\xF0\x9F\x98", cps));      // truncated four-byte
    CHECK(!utf8ToCodePoints("\xED\xBF\xBF", cps));      // low surrogate U+DFFF
    CHECK(!utf8ToCodePoints("\xFF", cps));              // invalid lead byte
    // A valid prefix followed by an invalid byte rejects the whole string.
    CHECK(!utf8ToCodePoints("abc\x80", cps));
    CHECK(cps.empty());
  }

  // --- failure leaves the caller's output untouched ---
  {
    std::vector<uint32_t> cps = CodePoints({0x2A});
    CHECK(!utf8ToCodePoints("\xE4\xB8", cps));
    const std::vector<uint32_t> expected = CodePoints({0x2A});
    CHECK(cps == expected);

    std::vector<uint16_t> units = Units({0x2A});
    CHECK(!utf8ToUtf16Units("\xED\xA0\x80", units));
    const std::vector<uint16_t> expectedUnits = Units({0x2A});
    CHECK(units == expectedUnits);
  }

  if (gFailures == 0) {
    std::printf("ALL PASS (%d checks)\n", gChecks);
    return 0;
  }
  std::printf("FAILED: %d of %d checks failed\n", gFailures, gChecks);
  return 1;
}
