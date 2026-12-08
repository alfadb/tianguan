// SPDX-License-Identifier: GPL-3.0-or-later
//
// Strict UTF-8 decoding helpers shared by the text-input path.
//
// sendText() receives a string that ArkTS already assembled (the result of the
// phone IME committing a whole composition), so it must be well-formed UTF-8.
// These helpers are strict on purpose: a malformed sequence is rejected instead
// of being repaired, because a repair would silently type different characters
// on the remote desktop. Header-only and standard-library only so the host unit
// test can include it without any OHOS header.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tianguan {

// Decodes valid UTF-8 into Unicode code points. Returns false (leaving `out`
// untouched) for a truncated sequence, a stray continuation byte, an overlong
// encoding, a UTF-16 surrogate code point (U+D800..U+DFFF) or a value above
// U+10FFFF.
inline bool utf8ToCodePoints(const std::string& utf8, std::vector<uint32_t>& out) {
  std::vector<uint32_t> decoded;
  decoded.reserve(utf8.size());
  const unsigned char* data =
      reinterpret_cast<const unsigned char*>(utf8.data());
  const size_t size = utf8.size();
  size_t i = 0;
  while (i < size) {
    const unsigned char first = data[i];
    uint32_t codePoint = 0;
    size_t extra = 0;
    if (first < 0x80) {
      codePoint = first;
      extra = 0;
    } else if (first >= 0xC2 && first <= 0xDF) {
      // 0xC0/0xC1 are overlong two-byte leads and fall through to the reject.
      codePoint = first & 0x1F;
      extra = 1;
    } else if (first >= 0xE0 && first <= 0xEF) {
      codePoint = first & 0x0F;
      extra = 2;
    } else if (first >= 0xF0 && first <= 0xF4) {
      // 0xF5..0xFF would encode values above U+10FFFF.
      codePoint = first & 0x07;
      extra = 3;
    } else {
      return false;  // stray continuation byte or an invalid lead byte
    }
    if (i + extra >= size) return false;  // truncated sequence
    for (size_t k = 1; k <= extra; ++k) {
      const unsigned char next = data[i + k];
      if ((next & 0xC0) != 0x80) return false;
      codePoint = (codePoint << 6) | (next & 0x3F);
    }
    // Overlong forms: a sequence must use the shortest possible encoding.
    if ((extra == 1 && codePoint < 0x80) ||
        (extra == 2 && codePoint < 0x800) ||
        (extra == 3 && codePoint < 0x10000))
      return false;
    // Surrogates are not Unicode scalar values and never appear in UTF-8.
    if (codePoint >= 0xD800 && codePoint <= 0xDFFF) return false;
    if (codePoint > 0x10FFFF) return false;
    decoded.push_back(codePoint);
    i += extra + 1;
  }
  out.swap(decoded);
  return true;
}

// Decodes valid UTF-8 into UTF-16 code units (what an RDP Unicode keyboard
// event carries): non-BMP code points become a surrogate pair. Returns false
// (leaving `out` untouched) exactly when utf8ToCodePoints() rejects the input.
inline bool utf8ToUtf16Units(const std::string& utf8,
                             std::vector<uint16_t>& out) {
  std::vector<uint32_t> codePoints;
  if (!utf8ToCodePoints(utf8, codePoints)) return false;
  std::vector<uint16_t> units;
  units.reserve(codePoints.size());
  for (size_t i = 0; i < codePoints.size(); ++i) {
    const uint32_t codePoint = codePoints[i];
    if (codePoint <= 0xFFFF) {
      units.push_back(static_cast<uint16_t>(codePoint));
    } else {
      const uint32_t value = codePoint - 0x10000;
      units.push_back(static_cast<uint16_t>(0xD800 + (value >> 10)));
      units.push_back(static_cast<uint16_t>(0xDC00 + (value & 0x3FF)));
    }
  }
  out.swap(units);
  return true;
}

}  // namespace tianguan
