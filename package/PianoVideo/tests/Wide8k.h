// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// 8K (7680x4320 coded) layouts for the placement tests, built DIRECTLY: the geometry configure() functions still refuse a width
// above their cap (the 8K envelope is a separate change), so the geometry fields are the driver's own formulas evaluated at
// 7680x4320 with only those width/height caps lifted (a scratch copy of VideoGeometry.h, outside the repository), held here as
// constants. agrees() checks the table against configure() itself as soon as configure() accepts 8K, so the table cannot drift
// from the formulas once the caps move. populate() is the real one: slots, scratch generations, N pairs, the split.
#pragma once
#include <stdint.h>
#include "VideoBuffers.h"

namespace wide8k
{
using namespace pianovideo::session;
enum Kind { kAvc, kHevc8, kHevc10, kVp9p0, kVp9p2, kAv1, kKinds };
inline const char *name(Kind k)
{
  static const char *const n[kKinds] = {"AVC 8-bit", "HEVC Main 8-bit", "HEVC Main10", "VP9 profile 0", "VP9 profile 2", "AV1 Main 8-bit"};
  return n[k];
}
constexpr uint32_t kWidth = 7680, kHeight = 4320;
inline unsigned depth(Kind k) { return k == kHevc10 || k == kVp9p2 ? 10 : 8; }

inline void fill(AvcGeometry &g)
{
  g = AvcGeometry{};
  g.width = 7680; g.height = 4320; g.stride = 7680; g.scanlines = 4320; g.uvOffset = 33177600; g.raw = 49766400; g.dpb = 50098176;
  g.bin = 199065600; g.comvPerPicture = 17107968; g.nonComv = 1217536; g.line = 16990720;
}
inline void fill(HevcGeometry &g, unsigned depth)
{
  g = HevcGeometry{};
  g.width = 7680; g.height = 4320; g.bitDepth = depth; g.scanlines = 4320; g.bin = 199065600; g.comvPerPicture = 33177600;
  g.nonComv = 2157824; g.line = 12423168;
  g.stride = depth == 10 ? 15360 : 7680; g.uvOffset = depth == 10 ? 66355200 : 33177600; g.raw = depth == 10 ? 99532800 : 49766400;
  g.dpb = depth == 10 ? 66670592 : 50098176;
}
inline void fill(Vp9Geometry &g, unsigned depth)
{
  g = Vp9Geometry{};
  g.width = 7680; g.height = 4320; g.bitDepth = depth; g.scanlines = 4320; g.bin = 199065600; g.line = 2386432;
  g.stride = depth == 10 ? 15360 : 7680; g.uvOffset = depth == 10 ? 66355200 : 33177600; g.raw = depth == 10 ? 99532800 : 49766400;
  g.dpb = depth == 10 ? 66670592 : 50098176;
}
inline void fill(Av1Geometry &g)
{
  g = Av1Geometry{};
  g.width = 7680; g.height = 4320; g.bitDepth = 8; g.stride = 7680; g.scanlines = 4320; g.uvOffset = 33177600; g.raw = 49766400;
  g.dpb = 50098176; g.bin = 199065600; g.comvPerUnit = 11489280; g.line = 11756544; g.partial = 66670592; g.partialCapacity = 68329472;
}

// The layout of the codec at 8K, as populate() makes it for a stream that states minDpb pictures (0: none stated).
inline bool build(Layout &l, Kind k, unsigned minDpb = 0)
{
  l = Layout{};
  l.minDpb = minDpb;
  l.general = true;
  switch (k) {
    case kAvc: l.avcWide = true; fill(l.geometry); break;
    case kHevc8: case kHevc10: l.hevc = true; fill(l.hevcGeometry, depth(k)); break;
    case kVp9p0: case kVp9p2: l.vp9 = true; fill(l.vp9Geometry, depth(k)); break;
    case kAv1: l.av1 = true; fill(l.av1Geometry); break;
    default: return false;
  }
  return l.populate();
}

// Does the driver's own configure() give these numbers? True when it still refuses 8K (nothing to compare) or when it agrees.
inline bool agrees(Kind k)
{
  switch (k) {
    case kAvc: { AvcGeometry c, t; fill(t); return !c.configure(kWidth, kHeight) || (c.stride == t.stride && c.scanlines == t.scanlines && c.uvOffset == t.uvOffset && c.raw == t.raw && c.dpb == t.dpb && c.bin == t.bin && c.comvPerPicture == t.comvPerPicture && c.nonComv == t.nonComv && c.line == t.line); }
    case kHevc8: case kHevc10: { HevcGeometry c, t; fill(t, depth(k)); return !c.configure(kWidth, kHeight, depth(k)) || (c.stride == t.stride && c.scanlines == t.scanlines && c.uvOffset == t.uvOffset && c.raw == t.raw && c.dpb == t.dpb && c.bin == t.bin && c.comvPerPicture == t.comvPerPicture && c.nonComv == t.nonComv && c.line == t.line); }
    case kVp9p0: case kVp9p2: { Vp9Geometry c, t; fill(t, depth(k)); return !c.configure(kWidth, kHeight, depth(k)) || (c.stride == t.stride && c.scanlines == t.scanlines && c.uvOffset == t.uvOffset && c.raw == t.raw && c.dpb == t.dpb && c.bin == t.bin && c.line == t.line); }
    case kAv1: { Av1Geometry c, t; fill(t); return !c.configure(kWidth, kHeight, 8) || (c.stride == t.stride && c.scanlines == t.scanlines && c.uvOffset == t.uvOffset && c.raw == t.raw && c.dpb == t.dpb && c.bin == t.bin && c.comvPerUnit == t.comvPerUnit && c.line == t.line && c.partial == t.partial && c.partialCapacity == t.partialCapacity); }
    default: return false;
  }
}

constexpr uint32_t kMiB = 1024 * 1024;
// A slot of the layout: 16 KiB aligned capacity plus its 16 KiB invalid guard (Layout::add), independently of Layout.
constexpr uint64_t slotBytes(uint64_t capacity) { return ((capacity + 16383) & ~16383ull) + 16384; }
constexpr uint64_t roundMiB2(uint64_t bytes) { return (bytes + 2 * kMiB - 1) / (2 * kMiB) * (2 * kMiB); }
// The non-pixel part (bitstream x2, persist, both scratch generations) and the pixel part (the DPB and RAW), from the buffers'
// own capacities: what the two runs must hold, and the sum the whole layout must hold.
struct Parts { uint64_t nonPixel = 0, pixel = 0; };
inline Parts parts(const Layout &l)
{
  Parts p;
  for (unsigned i = 0; i < l.used; ++i)
    (l.buf[i].type == Dpb || l.buf[i].type == Raw ? p.pixel : p.nonPixel) += slotBytes(l.buf[i].capacity);
  return p;
}
} // namespace wide8k
