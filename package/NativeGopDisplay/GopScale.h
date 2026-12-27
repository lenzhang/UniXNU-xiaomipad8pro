// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang.
// A desktop of another size than the panel, stretched to it by the CPU: what the copy path draws when the DPU's scaler does not take
// that size (GopDirectScanout.h scaledBase). The integer bilinear rows are yzddmr6/onepluspad-2pro-macos 8ba1bacd308c,
// drivers/soc/display/NativeGopDisplay/GopScale.h (LICENSE.GopScale, NOTICE, UPSTREAM). Changed here: the whole source to the whole
// panel only, and one workspace per band worker.
#pragma once
#include "GopCompose.h"

namespace gopscale {

using gopcompose::RowSource;
using gopcompose::Tables;

// The two source pixels an output pixel lies between, and the second one's share in 1/256.
struct Axis {
  uint32_t lo = 0, hi = 0, weight = 0;
};
inline Axis axis(uint32_t d, uint32_t length, uint32_t count)
{
  const int64_t p = (int64_t(d) * 2 + 1) * count * 256 / (int64_t(length) * 2) - 128;
  if (p <= 0) return {};
  if (p >= int64_t(count - 1) * 256) return {count - 1, count - 1, 0};
  return {uint32_t(p / 256), uint32_t(p / 256 + 1), uint32_t(p & 255)};
}

inline uint32_t lerp(uint32_t a, uint32_t b, uint32_t w)
{
  const uint32_t rb = ((((a & 0x00ff00ffu) * (256 - w) + (b & 0x00ff00ffu) * w + 0x00800080u) >> 8) & 0x00ff00ffu);
  const uint32_t gg = ((((a & 0x0000ff00u) * (256 - w) + (b & 0x0000ff00u) * w + 0x00008000u) >> 8) & 0x0000ff00u);
  return 0xff000000u | rb | gg;
}

// One band worker's rows. The two converted source rows are kept from one output row to the next.
class Stretch {
 public:
  static size_t bytes(uint32_t sourceWidth, uint32_t width) { return size_t(sourceWidth) * 16 + size_t(width) * sizeof(Axis); }

  void init(uint8_t *workspace, const RowSource &source, uint32_t width, uint32_t height)
  {
    raw = workspace;
    row[0] = reinterpret_cast<uint32_t *>(workspace + size_t(source.width) * 8);
    row[1] = row[0] + source.width;
    xmap = reinterpret_cast<Axis *>(row[1] + source.width);
    panelHeight = height;
    for (uint32_t x = 0; x < width; ++x) xmap[x] = axis(x, width, source.width);
  }
  // Panel row y, [x0, x1), opaque.
  void draw(uint32_t *out, uint32_t y, uint32_t x0, uint32_t x1, const RowSource &source, const Tables &tables)
  {
    const Axis v = axis(y, panelHeight, source.height);
    if (held[0] != v.lo && held[1] == v.lo) {
      uint32_t *const p = row[0];
      row[0] = row[1];
      row[1] = p;
      held[1] = held[0];
      held[0] = v.lo;
    }
    load(0, v.lo, source, tables);
    if (v.hi != v.lo) load(1, v.hi, source, tables);
    const uint32_t *const a = row[0], *const b = v.hi != v.lo ? row[1] : row[0];
    for (uint32_t x = x0; x < x1; ++x) {
      const Axis h = xmap[x];
      out[x] = lerp(lerp(a[h.lo], a[h.hi], h.weight), lerp(b[h.lo], b[h.hi], h.weight), v.weight);
    }
  }

 private:
  void load(unsigned i, uint32_t y, const RowSource &source, const Tables &tables)
  {
    if (held[i] == y) return;
    memcpy(raw, source.bytes + uint64_t(y) * source.rowBytes, size_t(source.width) * gopcompose::bytesPerPixel(source.format));
    gopcompose::convertSpan(source.format, raw, row[i], source.width, tables);
    held[i] = y;
  }
  uint8_t *raw = nullptr;
  uint32_t *row[2] = {};
  Axis *xmap = nullptr;
  uint32_t held[2] = {UINT32_MAX, UINT32_MAX}, panelHeight = 0;
};

}  // namespace gopscale
