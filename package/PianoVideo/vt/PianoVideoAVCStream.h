// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// H.264: avcC records and access units.
#pragma once
#include "PianoVideoCaps.h"
#include "PianoVideoNal.h"
namespace pianovideo { namespace decode { namespace avc {
struct Sps : nal::Picture {
  uint32_t profile = 0, constraints = 0, level = 0, refs = 0, pocType = 0, color = nal::Unspecified;
  uint32_t fixedTick = 0, timeScale = 0, maxReorder = 0;
  uint32_t held = 0; // max_dec_frame_buffering, if the stream has it
};
inline void scaling(nal::Bits &b, unsigned count) {
  int last = 8, next = 8;
  for (unsigned i = 0; b.good && i < count; ++i) {
    if (next) next = (unsigned(last) + unsigned(b.se())) & 255;
    if (next) last = next;
  }
}
inline void hrd(nal::Bits &b) {
  const uint32_t count = b.ue(); b.skip(8);
  for (uint32_t i = 0; b.good && i <= count; ++i) { b.ue(); b.ue(); b.skip(1); }
  b.skip(20);
}
inline void vui(nal::Bits &b, Sps &s) {
  if (b.read(1) && b.read(8) == 255) b.skip(32); // aspect ratio
  if (b.read(1)) b.skip(1); // overscan
  if (b.read(1)) s.color = nal::signal(b);
  if (b.read(1)) { b.ue(); b.ue(); } // chroma location
  if (b.read(1)) {
    const uint32_t tick = b.read(32), scale = b.read(32);
    if (b.read(1) && tick && scale) { s.fixedTick = tick; s.timeScale = scale; }
  }
  const bool nal = b.read(1); if (nal) hrd(b);
  const bool vcl = b.read(1); if (vcl) hrd(b);
  if (nal || vcl) b.skip(1);
  b.skip(1);
  if (!b.read(1)) return;
  b.skip(1); b.ue(); b.ue(); b.ue(); b.ue(); s.maxReorder = b.ue();
  const uint32_t held = b.ue();
  if (b.good && held <= 16) s.held = held ? held : 1;
}
inline bool sps(const uint8_t *p, uint32_t n, Sps &s) {
  if (n < 4 || (p[0] & 31) != 7) return false;
  nal::Bits b{p + 1, n - 1}; s = Sps{};
  s.profile = b.read(8); s.constraints = b.read(8); s.level = b.read(8); b.ue();
  if (s.profile != 66 && s.profile != 77 && s.profile != 100) return false;
  if (s.profile == 100) {
    if (b.ue() != 1 || b.ue() || b.ue()) return false; // 4:2:0, 8 bits
    b.skip(1);
    if (b.read(1)) for (unsigned i = 0; i < 8; ++i) if (b.read(1)) scaling(b, i < 6 ? 16 : 64);
  }
  b.ue(); s.pocType = b.ue();
  if (!s.pocType) b.ue();
  if (s.pocType == 1) {
    b.skip(1); b.se(); b.se();
    const uint32_t cycle = b.ue();
    for (uint32_t i = 0; b.good && i < cycle; ++i) b.se();
  }
  s.refs = b.ue(); b.skip(1);
  const uint32_t across = b.ue(), down = b.ue();
  if (!b.read(1)) return false; // progressive frames only
  if (across >= caps::kMaxWidth / 16 || down >= caps::kMaxHeight / 16) return false;
  s.codedWidth = (across + 1) * 16; s.codedHeight = (down + 1) * 16; b.skip(1);
  uint32_t c[4] = {};
  if (b.read(1)) for (uint32_t &side : c) side = b.ue();
  if (!b.good || !s.crop(c[0], c[1], c[2], c[3]) || !caps::codedDimensionsSupported(s.codedWidth, s.codedHeight) ||
      !caps::dimensionsSupported(s.width, s.height)) return false;
  if (b.read(1)) vui(b, s);
  return true;
}
// H.264 table A-1: the macroblocks a level's pictures may take together.
inline uint32_t levelMacroblocks(uint32_t level, uint32_t constraints) {
  if (level == 11 && constraints & 0x10) return 396; // level 1b
  switch (level) {
  case 10: return 396;
  case 11: return 900;
  case 12: case 13: case 20: return 2376;
  case 21: return 4752;
  case 22: case 30: return 8100;
  case 31: return 18000;
  case 32: return 20480;
  case 40: case 41: return 32768;
  case 42: return 34816;
  case 50: return 110400;
  case 51: case 52: return 184320;
  default: return 696320;
  }
}
// The pictures the stream may have the decoder hold: what it says, or as many as its level allows.
inline uint32_t held(const Sps &s) {
  const uint32_t level = levelMacroblocks(s.level, s.constraints) / (s.codedWidth / 16 * (s.codedHeight / 16));
  const uint32_t most = s.held ? s.held : level < 16 ? level : 16, refs = s.refs < 16 ? s.refs : 16;
  return most > refs ? most : refs ? refs : 1;
}
struct Config {
  nal::Sets sets; // every SPS, then every PPS
  uint32_t dpbFrames = 0, lengthSize = 4;
  Sps s; // the first: they share one picture
  bool valid() const { return sets.bytes != 0; }
  bool same(const Config &c) const { return lengthSize == c.lengthSize && sets.same(c.sets); }
  uint32_t parameterBytes() const { return sets.bytes; }
  // V4L2_MPEG_VIDEO_H264_PROFILE_*: Baseline 0, Main 2, High 4.
  uint32_t hfiProfile() const { return s.profile == 100 ? 4 : s.profile == 77 ? 2 : 0; }
  uint32_t hfiLevel() const {
    switch (s.level) { case 9: return 1; case 10: return 0; case 11: return s.constraints & 0x10 ? 1 : 2; case 12: return 3; case 13: return 4;
      case 20: return 5; case 21: return 6; case 22: return 7; case 30: return 8; case 31: return 9; case 32: return 10; case 40: return 11; case 41: return 12; case 42: return 13;
      case 50: return 14; case 51: return 15; case 52: return 16; case 60: return 17; case 61: return 18; default: return 19; }
  }
};
// ISO/IEC 14496-15 5.3.3.1.
inline bool config(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.s.color = nal::Unspecified;
  if (!p || n < 7 || p[0] != 1) return false;
  c.lengthSize = (p[4] & 3) + 1;
  uint32_t at = 5;
  const auto parse = [&](bool pps) {
    if (at == n) return false;
    const uint32_t count = pps ? p[at] : p[at] & 31; ++at;
    for (uint32_t i = 0; i < count; ++i) {
      if (n - at < 2 || nal::be16(p + at) > n - at - 2) return false;
      const uint8_t *unit = p + at + 2; const uint32_t bytes = nal::be16(p + at); at += 2 + bytes;
      if (!bytes) return false;
      if (!pps) {
        Sps s;
        if (!sps(unit, bytes, s) || (i && !s.same(c.s))) return false;
        if (!i) c.s = s;
        if (held(s) > c.dpbFrames) c.dpbFrames = held(s);
      }
      if (!c.sets.add(unit, bytes)) return false;
    }
    return count != 0;
  };
  if (parse(false) && parse(true)) return true;
  c.sets.bytes = 0;
  return false;
}
inline bool intraSlice(const uint8_t *unit, uint32_t length) {
  nal::Bits b{unit + 1, length - 1};
  b.ue();   // first_mb_in_slice
  const uint32_t type = b.ue();
  return b.good && type % 5 == 2;
}
// Compute the expanded size during the same walk that identifies the picture. intra: every slice is an I slice.
inline uint32_t accessUnit(const uint8_t *p, uint32_t n, const Config &c, uint32_t &bytes, bool *intra = nullptr) {
  uint32_t type = 0;
  bytes = 0;
  if (intra) *intra = true;
  const bool whole = nal::each(p, n, [&](const uint8_t *unit, uint32_t length) {
    const uint32_t t = unit[0] & 31;
    if (!type && (t == 1 || t == 5)) type = t;
    if (intra && t == 1 && !intraSlice(unit, length)) *intra = false;
    bytes += 4 + length;
  }, c.lengthSize);
  return whole && bytes <= nal::MaxAu ? type : 0;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  return nal::normalize(p, n, out, cap, prepend ? &c.sets : nullptr, c.lengthSize,
                        [](const uint8_t *, uint32_t) { return true; }, [](uint8_t *) {});
}
} } }
