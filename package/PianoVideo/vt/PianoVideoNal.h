// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Bounded RBSP reads shared by AVC and HEVC. HEVC also bounds individual syntax elements.
#pragma once
#include <stdint.h>
namespace pianovideo { namespace nal {
constexpr uint32_t Unspecified = 0x14000003;
inline uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8 | p[1]; }
inline uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }
// The bits of a NAL unit behind its header, without the emulation prevention bytes.
struct Bits {
  const uint8_t *p; uint32_t n, byte = 0, bit = 0, zeros = 0; bool good = true;
  uint32_t read(unsigned count) {
    if (count > 32) good = false;
    uint32_t value = 0;
    for (unsigned i = 0; good && i < count; ++i) {
      if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
      if (byte >= n) { good = false; break; }
      value = value << 1 | (p[byte] >> (7 - bit) & 1);
      if (++bit == 8) { zeros = p[byte] ? 0 : zeros + 1; ++byte; bit = 0; }
    }
    return good ? value : 0;
  }
  void skip(unsigned count) { for (; good && count > 32; count -= 32) read(32); read(count); }
  uint32_t ue(uint32_t maximum = 0xfffffffeu) {
    unsigned count = 0;
    while (good && !read(1)) if (++count > 31) good = false;
    if (!good) return 0;
    const uint32_t value = (1u << count) - 1 + read(count);
    if (value > maximum) good = false;
    return good ? value : 0;
  }
  int32_t se(int32_t low = INT32_MIN + 1, int32_t high = INT32_MAX) {
    const uint32_t code = ue();
    const int32_t value = code & 1 ? int32_t(code / 2) + 1 : -int32_t(code / 2);
    if (value < low || value > high) good = false;
    return good ? value : 0;
  }
  bool align() {
    if (!good || read(1) != 1) return false;
    while (bit) if (read(1)) return false;
    return good;
  }
  bool end() { return align() && byte == n; }
};
// video_signal_type of both VUIs, as HFI_PROP_SIGNAL_COLOR_INFO has it.
inline uint32_t signal(Bits &b) {
  const uint32_t format = b.read(3), full = b.read(1), described = b.read(1), colour = described ? b.read(24) : 3;
  if (!b.good) return Unspecified;
  return colour | described << 24 | full << 25 | format << 26 | 1u << 29;
}
} }
