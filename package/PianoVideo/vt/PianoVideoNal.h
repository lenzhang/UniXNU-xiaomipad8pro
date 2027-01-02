// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Bounded RBSP reads shared by AVC and HEVC. HEVC also bounds individual syntax elements.
#pragma once
#include <stdint.h>
#include <string.h>
namespace pianovideo { namespace nal {
constexpr uint32_t MaxAu = 8u << 20, MaxSets = 4096;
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
struct Picture {
  uint32_t codedWidth = 0, codedHeight = 0, width = 0, height = 0, left = 0, top = 0, right = 0, bottom = 0;
  bool crop(uint64_t l, uint64_t r, uint64_t t, uint64_t b) { // in units of two samples, 4:2:0
    if ((l + r) * 2 >= codedWidth || (t + b) * 2 >= codedHeight) return false;
    left = uint32_t(l * 2); right = uint32_t(r * 2); top = uint32_t(t * 2); bottom = uint32_t(b * 2);
    width = codedWidth - left - right; height = codedHeight - top - bottom;
    return true;
  }
  bool same(const Picture &p) const {
    return codedWidth == p.codedWidth && codedHeight == p.codedHeight && left == p.left && top == p.top && right == p.right && bottom == p.bottom;
  }
};
// A record's parameter sets, each behind a start code: the firmware takes all of them with the first picture.
struct Sets {
  uint8_t data[MaxSets] = {}; uint32_t bytes = 0;
  bool add(const uint8_t *p, uint32_t n) {
    if (n > MaxSets - bytes || MaxSets - bytes - n < 4) return false;
    const uint8_t start[4] = {0, 0, 0, 1};
    memcpy(data + bytes, start, 4); memcpy(data + bytes + 4, p, n); bytes += 4 + n;
    return true;
  }
  bool same(const Sets &s) const { return bytes && bytes == s.bytes && !memcmp(data, s.data, bytes); }
};
// ISO 14496-15. AVC also arrives with short length fields. A length extending past the snapshot invalidates the AU. Fewer bytes
// behind a unit than a length field has are no unit: they are left out, as by Apple's decoder on a Mac (measured, W-637).
template <class Unit> inline bool each(const uint8_t *p, uint32_t n, Unit unit, unsigned length = 4) {
  if (!p || n > MaxAu || !length || length > 4) return false;
  for (uint32_t at = 0; at != n;) {
    if (n - at < length) return at != 0;
    uint32_t bytes = 0;
    for (unsigned i = 0; i < length; ++i) bytes = bytes << 8 | p[at++];
    if (bytes > n - at) return false;
    if (bytes) unit(p + at, bytes);
    at += bytes;
  }
  return true;
}

// Normalize directly into the session lease. The edit, if any, touches
// only a NAL already copied within the output bound.
template <class Keep, class Edit>
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap,
                          const Sets *sets, unsigned length, Keep keep, Edit edit) {
  uint32_t at = sets ? sets->bytes : 0;
  if (cap > MaxAu) cap = MaxAu;
  if (!out || at > cap) return 0;
  if (sets) memcpy(out, sets->data, at);
  bool fits = true;
  const bool whole = each(p, n, [&](const uint8_t *unit, uint32_t bytes) {
    if (!fits || !keep(unit, bytes)) return;
    if (cap - at < 4 || bytes > cap - at - 4) { fits = false; return; }
    const uint8_t start[4] = {0, 0, 0, 1};
    memcpy(out + at, start, 4); memcpy(out + at + 4, unit, bytes);
    edit(out + at + 4);
    at += 4 + bytes;
  }, length);
  return whole && fits ? at : 0;
}
} }
