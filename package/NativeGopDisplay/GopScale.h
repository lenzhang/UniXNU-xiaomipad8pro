// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang.
// A desktop of another size than the panel, stretched to it by the CPU: what the copy path draws when the DPU's scaler does not take
// that size (GopDirectScanout.h scaledBase). The integer bilinear rows are yzddmr6/onepluspad-2pro-macos 8ba1bacd308c,
// drivers/soc/display/NativeGopDisplay/GopScale.h (LICENSE.GopScale, NOTICE, UPSTREAM). Changed here: the whole source to the whole
// panel or one part of it, and one workspace per band worker.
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

// WindowServer's cursor is straight alpha on Piano. Interpolate coverage
// and covered colour, returning straight BGRA for both DMA4 and blendOver.
// Each weight sum is 65536, so even 255 * 255 * 65536 fits in a word.
inline uint32_t cursorPixel(const uint8_t *a, const uint8_t *b, Axis x, uint32_t v)
{
  uint32_t alpha = 0, red = 0, green = 0, blue = 0;
  auto tap = [&](const uint8_t *row, uint32_t i, uint32_t weight) {
    const uint8_t *p = row + size_t(i) * 4;
    const uint32_t covered = weight * p[3];
    alpha += covered;
    red += covered * p[2];
    green += covered * p[1];
    blue += covered * p[0];
  };
  tap(a, x.lo, (256 - v) * (256 - x.weight));
  tap(a, x.hi, (256 - v) * x.weight);
  tap(b, x.lo, v * (256 - x.weight));
  tap(b, x.hi, v * x.weight);
  if (alpha < 32768) return 0;
  auto channel = [alpha](uint32_t sum) { return (sum + alpha / 2) / alpha; };
  return ((alpha + 32768) >> 16 << 24) | channel(red) << 16 | channel(green) << 8 | channel(blue);
}

inline bool cursorFits(const RowSource &s, const gopcompose::CursorGeometry &g)
{
  const auto &r = g.source;
  return s.bytes && s.format == gopcompose::kFormatBGRA && s.rowBytes >= uint64_t(s.width) * 4 &&
         !r.empty() && r.x >= 0 && r.y >= 0 && r.right() <= s.width && r.bottom() <= s.height;
}

// Caller checks the source layout once. x and y are relative to the
// destination origin even when only a clipped glyph or damage span is drawn.
inline void cursorRow(uint32_t *out, const RowSource &s, const gopcompose::CursorGeometry &g, uint32_t x, uint32_t y, uint32_t count)
{
  const auto &r = g.source;
  const Axis v = axis(y, uint32_t(g.height), uint32_t(r.h));
  const uint8_t *start = s.bytes + uint64_t(r.y) * s.rowBytes + size_t(r.x) * 4;
  const uint8_t *a = start + v.lo * s.rowBytes, *b = start + v.hi * s.rowBytes;
  for (uint32_t i = 0; i < count; ++i)
    out[i] = cursorPixel(a, b, axis(x + i, uint32_t(g.width), uint32_t(r.w)), v.weight);
}

inline void blendCursorRow(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *s,
                           const gopcompose::Overlay &o, const gopcompose::Rect &onPanel)
{
  if (!o.geometry.transformed()) {
    gopcompose::blendOverlayRow(line, scratch, y, x0, x1, s, o, onPanel);
    return;
  }
  const auto span = gopcompose::overlaySpan(o, onPanel, y, x0, x1);
  if (span.empty() || !s || !cursorFits(*s, o.geometry)) return;
  const uint32_t count = uint32_t(span.to - span.from);
  auto *pixels = static_cast<uint32_t *>(scratch);
  cursorRow(pixels, *s, o.geometry, uint32_t(span.sx), uint32_t(span.sy), count);
  gopcompose::blendSpan(line + span.from, pixels, count);
}

// One band worker's rows. The two converted source rows are kept from one output row to the next.
class Stretch {
 public:
  static size_t bytes(uint32_t sourceWidth, uint32_t width) { return size_t(sourceWidth) * 16 + size_t(width) * sizeof(Axis); }

  void init(uint8_t *workspace, const RowSource &source, uint32_t width, uint32_t height, gopcompose::Placement placement = {})
  {
    place = placement.empty() ? gopcompose::Placement{0, 0, uint16_t(width), uint16_t(height)} : placement;
    raw = workspace;
    row[0] = reinterpret_cast<uint32_t *>(workspace + size_t(source.width) * 8);
    row[1] = row[0] + source.width;
    xmap = reinterpret_cast<Axis *>(row[1] + source.width);
    for (uint32_t x = 0; x < place.w; ++x) xmap[x] = axis(x, place.w, source.width);
  }
  // Panel row y, [x0, x1), opaque: black outside the frame's place.
  void draw(uint32_t *out, uint32_t y, uint32_t x0, uint32_t x1, const RowSource &source, const Tables &tables)
  {
    const uint32_t from = uint32_t(gopcompose::max64(x0, place.x)), to = uint32_t(gopcompose::min64(x1, int64_t(place.x) + place.w));
    if (y < place.y || y - place.y >= place.h || from >= to) {
      for (uint32_t x = x0; x < x1; ++x) out[x] = gopcompose::kBlack;
      return;
    }
    for (uint32_t x = x0; x < from; ++x) out[x] = gopcompose::kBlack;
    for (uint32_t x = to; x < x1; ++x) out[x] = gopcompose::kBlack;
    const Axis v = axis(y - place.y, place.h, source.height);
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
    for (uint32_t x = from; x < to; ++x) {
      const Axis h = xmap[x - place.x];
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
  uint32_t held[2] = {UINT32_MAX, UINT32_MAX};
  gopcompose::Placement place;
};

}  // namespace gopscale
