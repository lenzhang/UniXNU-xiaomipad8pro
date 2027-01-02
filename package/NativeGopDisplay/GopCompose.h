// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay's composition and swap pipeline, portable and host-tested (tests/gop_host.cpp): no kernel header, no allocation,
// surfaces are opaque pointers. NativeGopDisplay.cpp is the kernel side: it reads the family's swap request, maps the IOSurfaces, holds
// the references and the lock, and calls these pieces (docs/drivers/native-gop-display.md §5a).
//
//   - Geometry: rectangles, clipping at the panel's edges, the damage of a cursor change (its old and new rectangles).
//   - Pixels: the base formats (baseFormat) into the panel's 0xAARRGGBB, straight-alpha 'BGRA'
//     over an opaque pixel, one composed row (the base, black where it has no pixel, the overlay blended over it).
//   - Layers: what a swap does to each of the family's four layers (bit set with a surface: shown; bit set without: off; bit clear:
//     unchanged) and which surfaces it takes off the screen.
//   - The pipeline: the copy thread's one waiting job (newest state wins, a refresh never displaces a swap's job), the job the copy
//     thread is drawing, and the rules that close the race of 2026-11-11: by default a swap completes only once its own job is done
//     (the family hands the surface the swap replaces back to WindowServer at the completion, and WindowServer draws its next frame
//     into it at once; no read of it is left by then); with native-gop-display-defer=1 only a swap that takes a surface off the
//     screen while the copy thread reads it waits. A refresh copy in the way stops at its next row.
//   - The fence rule: a job is drawn only once the GPU retired the fence of its swap (never a frame still being drawn: the previous
//     one stays on the panel); a frame whose wait hit the hang guard is retried on the next ticks.
//   - The panel (copy thread): flipped or not, whether the boot framebuffer holds the composition, where the cursor was drawn; the
//     plan of a job (flip it, compose the whole panel, or only the cursor's old and new rectangles).
//   - Refresh copies: the ticks after a frame (1, 2, 4, 8, 16, 30) and which of them a fence-covered frame still needs.
//   - Damage (2026-11-12): the swap's dirty region (IOMFBSwapRec's, as the family keeps it in the request), so a frame whose GPU work
//     was fence-covered recomposes only what changed since the frame before it; the audit points that check the region against the
//     panel, and the plan's rules for when the whole panel is composed instead.
//   - The panel before the first frame: keep the boot framebuffer by default (startPlan).
#pragma once
#include "../include/PianoDisplayProducer.h"
#include <stdint.h>
#include "GopCursorPixels.h"
#include <string.h>

namespace gopcompose {

static constexpr uint32_t kFormatBGRA = 'BGRA', kFormatRGhA = 'RGhA', kFormatB3A8 = 'b3a8';
// What an application's full-screen layer may hold besides, which macOS 27.3's WindowServer hands on without asking the display
// (AppleDisplay::detachable_layer_impl): BGR10A2, BGR10_XR, BGRA10_XR and B5G6R5. The copy reads them; no pipe is given one.
static constexpr uint32_t kFormatL10R = 'l10r';
static constexpr uint32_t kFormatW30R = 'w30r';
static constexpr uint32_t kFormatW40A = 'w40a';
static constexpr uint32_t kFormatL565 = 'L565';
// Apple uses &BGA for lossless BGRA. The compositor can also use that tag for
// a linear backing, with plane 0 holding BGRA pixels at its own offset and pitch.
static constexpr uint32_t kFormatBGRALossless = '&BGA';

static constexpr uint32_t kBlack = 0xff000000u;
static constexpr unsigned kLayers = 4;         // the family's layers in a swap (IOMFBSwapIORequest: surfaces at 2944 + 8 * i)
static constexpr unsigned kRefreshTicks = 30;  // refresh copies on ticks 1, 2, 4, 8, 16 and 30 after a frame

inline int64_t min64(int64_t a, int64_t b) {return a < b ? a : b;}
inline int64_t max64(int64_t a, int64_t b) {return a > b ? a : b;}

// ------------------------------------------------------------------------------------------------------------------- geometry
struct Rect {
  int32_t x = 0, y = 0, w = 0, h = 0;
  bool empty() const {return w <= 0 || h <= 0;}
  int64_t right() const {return int64_t(x) + w;}
  int64_t bottom() const {return int64_t(y) + h;}
  int64_t area() const {return empty() ? 0 : int64_t(w) * h;}
  bool operator==(const Rect &o) const {return x == o.x && y == o.y && w == o.w && h == o.h;}
};
// [x0, x1) x [y0, y1), empty when either side is; coordinates far outside any panel are clamped first.
inline Rect makeRect(int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
  const int64_t limit = int64_t(1) << 29;   // a width or height up to 2^30 still fits int32_t
  x0 = max64(-limit, min64(limit, x0));
  y0 = max64(-limit, min64(limit, y0));
  x1 = max64(-limit, min64(limit, x1));
  y1 = max64(-limit, min64(limit, y1));
  if (x1 <= x0 || y1 <= y0) return {};
  return {int32_t(x0), int32_t(y0), int32_t(x1 - x0), int32_t(y1 - y0)};
}
inline Rect panelRect(uint32_t width, uint32_t height) {return makeRect(0, 0, width, height);}
inline Rect intersect(const Rect &a, const Rect &b)
{
  if (a.empty() || b.empty()) return {};
  return makeRect(max64(a.x, b.x), max64(a.y, b.y), min64(a.right(), b.right()), min64(a.bottom(), b.bottom()));
}
// The bounding box (an empty side is ignored).
inline Rect unite(const Rect &a, const Rect &b)
{
  if (a.empty()) return b;
  if (b.empty()) return a;
  return makeRect(min64(a.x, b.x), min64(a.y, b.y), max64(a.right(), b.right()), max64(a.bottom(), b.bottom()));
}

// What a cursor change redraws: where the cursor was drawn and where it is now (both on the panel already). One rectangle when they
// overlap or their bounding box is at most twice the two, else the two apart (a jump across the screen redraws 2 x 128 x 128 pixels,
// not the box between them).
struct Damage {
  unsigned count = 0;
  Rect rect[2];
};
inline Damage cursorDamage(const Rect &drawn, const Rect &now)
{
  Damage d;
  if (drawn.empty() && now.empty()) return d;
  if (drawn.empty() || now.empty()) {
    d.rect[d.count++] = drawn.empty() ? now : drawn;
    return d;
  }
  const Rect box = unite(drawn, now);
  if (!intersect(drawn, now).empty() || box.area() <= 2 * (drawn.area() + now.area())) {
    d.rect[d.count++] = box;
    return d;
  }
  d.rect[0] = drawn;
  d.rect[1] = now;
  d.count = 2;
  return d;
}

// --------------------------------------------------------------------------------------------------------------------- pixels
// round(a * b / 255) for a, b in [0, 255], exactly.
inline uint32_t mul255(uint32_t a, uint32_t b)
{
  const uint32_t t = a * b + 128;
  return (t + (t >> 8)) >> 8;
}
// A premultiplied 'BGRA' pixel (the little-endian word 0xAARRGGBB, desktop over video) over an opaque panel pixel:
// each channel src + dst * (255 - alpha) / 255, saturated (a non-premultiplied pixel brighter than its alpha cannot wrap); the result
// is opaque. Fully transparent (all zero): dst as it is.
inline uint32_t blendDesktopOver(uint32_t dst, uint32_t src)
{
  const uint32_t alpha = src >> 24;
  if (alpha == 255) return src;
  if (!src) return dst;
  const uint32_t inverse = 255 - alpha;
  uint32_t out = kBlack;
  for (unsigned shift = 0; shift < 24; shift += 8) {
    const uint32_t v = (src >> shift & 255) + mul255(dst >> shift & 255, inverse);
    out |= (v > 255 ? 255 : v) << shift;
  }
  return out;
}
inline void blendSpan(uint32_t *dst, const uint32_t *src, uint32_t count)
{
  for (uint32_t i = 0; i < count; i++) dst[i] = blendOver(dst[i], src[i]);
}

// A half float's value in [0, 1] as a byte, in integer arithmetic (no floating point in the kernel).
inline uint8_t halfToByte(uint16_t half)
{
  const unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;
  if (half & 0x8000 || (exponent == 31 && mantissa)) return 0;   // negative or NaN
  if (exponent >= 15) return 255;                                 // 1.0 and above
  const uint32_t scaled = (exponent ? 1024 + mantissa : mantissa) * 255;   // value * 255 = scaled * 2^(exponent - 25), subnormals 2^-24
  const unsigned shift = exponent ? 25 - exponent : 24;
  return static_cast<uint8_t>((scaled + (1u << (shift - 1))) >> shift);
}
// The conversion tables, made once.
struct Tables {
  uint8_t half[16384];   // 'RGhA': indexed by a half float >> 2 (8 bits of mantissa left, finer than a byte's step in [0, 1]);
                         // +infinity shares its index with NaNs and reads 0 (Core Animation's frames hold none)
  uint8_t xr10[1024];    // 'b3a8', 'w30r', 'w40a': a 10-bit extended-range channel (384 is 0.0, 894 is 1.0)
  void init()
  {
    for (uint32_t index = 0; index < 16384; index++) half[index] = halfToByte(static_cast<uint16_t>(index << 2 | 2));
    for (uint32_t value = 0; value < 1024; value++)
      xr10[value] = value <= 384 ? 0 : value >= 894 ? 255 : static_cast<uint8_t>((value - 384) * 255 / 510);
  }
};
// What a one-plane surface of Apple's compressed spelling holds where its storage is plain rows (GopDirectScanout.h packedRgbLayout).
constexpr uint32_t plainFormat(uint32_t format)
{
  switch (format) {
  case kFormatBGRALossless: return kFormatBGRA;
  case '&RhA': return kFormatRGhA;
  case '&l1r': return kFormatL10R;
  case '&w3r': return kFormatW30R;
  case '&w4a': return kFormatW40A;
  default: return format;
  }
}
inline bool baseFormat(uint32_t format)
{
  return format == kFormatBGRA || format == kFormatRGhA || format == kFormatB3A8 || format == kFormatL10R || format == kFormatW30R ||
         format == kFormatW40A || format == kFormatL565;
}

struct FrameLayout {
  uint64_t width, height, rowBytes, offset;
  uint32_t format, planes;
  bool operator==(const FrameLayout &) const = default;
};
constexpr unsigned bytesPerPixel(uint32_t format)
{
  return format == kFormatRGhA || format == kFormatW40A ? 8 : format == kFormatL565 ? 2 : 4;
}

// Only visible bytes of the final row need to be mapped.
constexpr bool surfaceRowsFit(uint64_t length, uint64_t offset, uint64_t stride, uint64_t rowBytes, uint64_t height)
{
  if (!height || stride < rowBytes || offset > length || rowBytes > length - offset) return false;
  return height == 1 || stride <= (length - offset - rowBytes) / (height - 1);
}

template <typename Pixel, typename Convert>
void convertPixels(const void *src, uint32_t *out, uint32_t count, Convert convert)
{
  for (uint32_t x = 0; x < count; x++) {
    Pixel p;
    memcpy(&p, static_cast<const uint8_t *>(src) + size_t(x) * sizeof p, sizeof p);
    out[x] = convert(p);
  }
}
constexpr uint32_t opaque(uint32_t r, uint32_t g, uint32_t b) {return kBlack | r << 16 | g << 8 | b;}
// count pixels as read from a base surface into out (0xAARRGGBB), in place (src == out) if a pixel has 4 bytes. No alpha is shown.
inline void convertSpan(uint32_t format, const void *src, uint32_t *out, uint32_t count, const Tables &t)
{
  switch (format) {
  case kFormatBGRA:
    if (src != out) memmove(out, src, size_t(count) * 4);
    return;
  case kFormatB3A8:   // blue in the low bits of all but 'RGhA'
  case kFormatW30R:
    return convertPixels<uint32_t>(src, out, count, [&t](uint32_t p) {
      return opaque(t.xr10[p >> 20 & 1023], t.xr10[p >> 10 & 1023], t.xr10[p & 1023]);
    });
  case kFormatL10R:
    return convertPixels<uint32_t>(src, out, count, [](uint32_t p) {return opaque(p >> 22 & 255, p >> 12 & 255, p >> 2 & 255);});
  case kFormatW40A:   // ten bits at the top of each 16
    return convertPixels<uint64_t>(src, out, count, [&t](uint64_t p) {
      return opaque(t.xr10[p >> 38 & 1023], t.xr10[p >> 22 & 1023], t.xr10[p >> 6 & 1023]);
    });
  case kFormatL565:
    return convertPixels<uint16_t>(src, out, count, [](uint32_t p) {
      const uint32_t r = p >> 11, g = p >> 5 & 63, b = p & 31;
      return opaque(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2);
    });
  case kFormatRGhA:
    return convertPixels<uint64_t>(src, out, count, [&t](uint64_t p) {
      return opaque(t.half[p >> 2 & 0x3fff], t.half[p >> 18 & 0x3fff], t.half[p >> 34 & 0x3fff]);
    });
  }
}

// A surface's pixels as the composition reads them.
struct RowSource {
  const uint8_t *bytes = nullptr;   // pixel (0, 0) (base offset, or plane 0's offset for 'b3a8', applied)
  uint64_t rowBytes = 0;
  uint32_t width = 0, height = 0, format = 0;
};

// The swap describes a source crop and a destination starting at x1,y1.
// A missing or malformed rectangle defaults independently to the natural size.
struct CursorGeometry {
  Rect source{};
  int32_t width = 0, height = 0;
  bool operator==(const CursorGeometry &other) const {
    return source == other.source && width == other.width && height == other.height;
  }
  bool transformed() const { return width > 0 && height > 0; }
};
inline CursorGeometry cursorGeometry(Rect src, Rect dst, uint32_t w, uint32_t h)
{
  if (src.empty() || src.x < 0 || src.y < 0 || src.right() > w || src.bottom() > h) src = panelRect(w, h);
  if (dst.empty() || dst.w > 65536 || dst.h > 65536) { dst.w = src.w; dst.h = src.h; }
  return {src, dst.w, dst.h};
}
// The overlay: layer 1, WindowServer's cursor.
struct Overlay {
  bool visible = false;        // layer 1 has a surface
  int32_t x = 0, y = 0;        // where the surface's pixel (0, 0) is on the panel (the swap's layer-1 origin)
  Rect glyph;                  // the part of the surface drawn (surface coordinates)
  int32_t hotX = 0, hotY = 0;  // its hot spot (surface coordinates, inside the glyph): logged; drawing the glyph at its place puts it
                               // where WindowServer wants it
  CursorGeometry geometry{};   // nonempty only for a sampled cursor
};

// Map the visible portion, including the half-source-pixel bilinear fringe.
inline void placeCursor(Overlay &o, const CursorGeometry &g)
{
  if (!o.visible || !g.transformed() || g.source.empty()) return;
  const Rect in = intersect(o.glyph, g.source);
  if (in.empty()) { o.glyph = {}; return; }
  if (!g.source.x && !g.source.y && g.width == g.source.w && g.height == g.source.h) {
    o.glyph = in;
    return;
  }
  auto edge = [](int64_t x, int32_t from, int32_t to, bool end) {
    const int64_t fringe = from == to ? 0 : (int64_t(to) + 2 * from - 1) / (2 * from);
    return (x * to + (end ? from - 1 : 0)) / from + (end ? fringe : -fringe);
  };
  o.geometry = g;
  o.glyph = intersect(panelRect(uint32_t(g.width), uint32_t(g.height)),
      makeRect(edge(in.x - g.source.x, g.source.w, g.width, false), edge(in.y - g.source.y, g.source.h, g.height, false),
               edge(in.right() - g.source.x, g.source.w, g.width, true), edge(in.bottom() - g.source.y, g.source.h, g.height, true)));
}
// IOSurface::getImageOriginAndExtents's six words, as AppleParavirtDisplay::program_hardware_cursor_gated uses them: the glyph's
// rectangle in the surface (x, y, width, height), then the hot spot (x, y) inside it. A missing or empty rectangle, one that starts
// outside the surface, or a hot spot outside it (AppleParavirtDisplay refuses such a cursor): the whole surface; one that runs past the
// surface is cut.
inline Rect glyphRect(uint32_t width, uint32_t height, const uint32_t *words)
{
  const Rect all = makeRect(0, 0, width, height);
  if (!words || !words[2] || !words[3] || words[0] >= width || words[1] >= height) return all;
  const Rect glyph = makeRect(words[0], words[1], int64_t(words[0]) + min64(words[2], int64_t(width) - words[0]),
                              int64_t(words[1]) + min64(words[3], int64_t(height) - words[1]));
  if (words[4] < words[0] || words[4] >= glyph.right() || words[5] < words[1] || words[5] >= glyph.bottom()) return all;
  return glyph;
}
inline void hotSpot(const uint32_t *words, int32_t *x, int32_t *y)
{
  *x = words ? int32_t(words[4] & 0x7fffffff) : 0;
  *y = words ? int32_t(words[5] & 0x7fffffff) : 0;
}
// The glyph's rectangle on the panel, clipped at its edges; empty when hidden or entirely off the panel.
inline Rect overlayOnPanel(const Overlay &o, uint32_t panelWidth, uint32_t panelHeight)
{
  if (!o.visible || o.glyph.empty()) return {};
  return intersect(makeRect(int64_t(o.x) + o.glyph.x, int64_t(o.y) + o.glyph.y, int64_t(o.x) + o.glyph.right(),
                            int64_t(o.y) + o.glyph.bottom()),
                   panelRect(panelWidth, panelHeight));
}
// The overlay drawn into a desktop of another size before the DPU stretches that to the panel: its hot spot goes to the desktop's pixel
// that lands where the panel has it.
inline Overlay overlayOnSource(Overlay o, uint32_t panelWidth, uint32_t panelHeight, uint32_t width, uint32_t height)
{
  if (!panelWidth || !panelHeight) return o;
  o.x = int32_t((int64_t(o.x) + o.hotX) * width / panelWidth - o.hotX);
  o.y = int32_t((int64_t(o.y) + o.hotY) * height / panelHeight - o.hotY);
  return o;
}
// The DPU stretches this backing to the panel. Map both the destination
// corner and its size back to that raster before sampling the cursor once.
inline void cursorOnDesktop(Overlay &o, CursorGeometry g, uint32_t pw, uint32_t ph, uint32_t w, uint32_t h)
{
  if (!pw || !ph || !o.visible) return;
  if (!g.transformed()) { o = overlayOnSource(o, pw, ph, w, h); return; }
  o.x = int32_t(int64_t(o.x) * w / pw);
  o.y = int32_t(int64_t(o.y) * h / ph);
  g.width = int32_t(max64(1, (int64_t(g.width) * w + pw / 2) / pw));
  g.height = int32_t(max64(1, (int64_t(g.height) * h + ph / 2) / ph));
  placeCursor(o, g);
}
// Where row y of the panel meets the overlay within [x0, x1): the panel span [from, to) and the surface pixel (sx, sy) at from.
struct Span {
  int32_t from = 0, to = 0, sx = 0, sy = 0;
  bool empty() const {return to <= from;}
};
inline Span overlaySpan(const Overlay &o, const Rect &onPanel, int32_t y, int32_t x0, int32_t x1)
{
  Span s;
  if (onPanel.empty() || y < onPanel.y || y >= onPanel.bottom()) return s;
  s.from = int32_t(max64(x0, onPanel.x));
  s.to = int32_t(min64(x1, onPanel.right()));
  if (s.to <= s.from) return {};
  s.sx = int32_t(int64_t(s.from) - o.x);
  s.sy = int32_t(int64_t(y) - o.y);
  return s;
}

// One row y of a panel rectangle [x0, x1), in three steps the kernel times apart. line is indexed by panel x (the panel's width);
// scratch holds (x1 - x0) * 8 bytes. Uncached memory is read once per row, in one run (single uncached loads are the copy's cost).
// 1. The base's part of the row: into line for 4-byte formats, into scratch for the others. Returns its pixels from x0 (0: none there).
inline uint32_t readBaseSpan(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *base)
{
  if (!base || !base->bytes || !baseFormat(base->format) || y < 0 || uint32_t(y) >= base->height || x0 < 0 || x1 <= x0 ||
      uint32_t(x0) >= base->width)
    return 0;
  const uint32_t count = uint32_t(min64(x1, base->width) - x0);
  const unsigned pixelBytes = bytesPerPixel(base->format);
  const uint8_t *src = base->bytes + uint64_t(y) * base->rowBytes + uint64_t(x0) * pixelBytes;
  memcpy(pixelBytes != 4 ? scratch : static_cast<void *>(line + x0), src, size_t(count) * pixelBytes);
  return count;
}
// 2. Converted in place; black where the base has no pixel.
inline void convertBaseSpan(uint32_t *line, const void *scratch, int32_t x0, int32_t x1, uint32_t count, const RowSource *base,
                            const Tables &t)
{
  if (count) convertSpan(base->format, bytesPerPixel(base->format) != 4 ? scratch : line + x0, line + x0, count, t);
  for (int64_t x = int64_t(x0) + count; x < x1; x++) line[x] = kBlack;
}
// 3. The overlay over it: its part of the row read in one run into scratch (4 bytes a pixel), blended. Returns the pixels blended.
inline uint32_t blendOverlayRow(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *overlay,
                                const Overlay &o, const Rect &onPanel)
{
  if (!overlay || !overlay->bytes || overlay->format != kFormatBGRA) return 0;
  const Span s = overlaySpan(o, onPanel, y, x0, x1);
  if (s.empty() || s.sx < 0 || s.sy < 0 || uint32_t(s.sy) >= overlay->height || int64_t(s.sx) + (s.to - s.from) > overlay->width)
    return 0;
  const uint32_t count = uint32_t(s.to - s.from);
  memcpy(scratch, overlay->bytes + uint64_t(s.sy) * overlay->rowBytes + uint64_t(s.sx) * 4, size_t(count) * 4);
  blendSpan(line + s.from, static_cast<const uint32_t *>(scratch), count);
  return count;
}
// The three at once (the host tests' composition).
inline void composeRow(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *base, const RowSource *overlay,
                       const Overlay &o, const Rect &onPanel, const Tables &t)
{
  const uint32_t count = readBaseSpan(line, scratch, y, x0, x1, base);
  convertBaseSpan(line, scratch, x0, x1, count, base, t);
  blendOverlayRow(line, scratch, y, x0, x1, overlay, o, onPanel);
}

// --------------------------------------------------------------------------------------------------------------------- damage
// The swap's dirty region (2026-11-12): IOMobileFramebufferLegacy::swap_submit copies 16 bytes of the client's IOMFBSwapRec (+664)
// into the request at +417 and the low bit of rec +716 to +552; getCurrentDirtyRegion_gated() hands +417 out when that bit is set
// (the k27 collection's IOMobileGraphicsFamily, read with the k27 tree's scripts/kc-disasm.py). The 16 bytes are an IOMFBRect, the type
// of the layers' rectangles beside it (+17 + 16 i source, +81 + 16 i destination, whose words AppleParavirtDisplay passes as ints):
// x, y, width, height in panel pixels. What the region means is WindowServer's: taken as the part of the frame that differs from the
// frame swapped before it (a panel's partial update); the audit below checks that against the panel and turns damage off if not.
// Words that cannot be panel pixels (a coordinate or size past 2^16: a float, a flag word) are no region: the frame is composed whole.
struct DirtyRegion {
  bool known = false;   // the swap says what changed (its bit, sane words)
  Rect rect;            // with known: clipped to the panel; empty means nothing in layer 0 changed
};
inline DirtyRegion dirtyRegion(bool valid, const uint32_t *words, uint32_t panelWidth, uint32_t panelHeight)
{
  DirtyRegion d;
  if (!valid || !words) return d;
  const uint32_t limit = 1u << 16;
  if (words[0] >= limit || words[1] >= limit || words[2] > limit || words[3] > limit) return d;
  d.known = true;
  d.rect = intersect(makeRect(words[0], words[1], int64_t(words[0]) + words[2], int64_t(words[1]) + words[3]),
                     panelRect(panelWidth, panelHeight));
  return d;
}
// The swaps programmed must follow one another: a region names what changed since the frame before it, so a swap that never reached
// the driver (the family drops obsolete, aborted, no-op and dummy swaps in clean_queue_gated, the driver those with drop reasons; a
// cancelled one never comes) takes its change along. The family numbers the swaps it starts (+980, one after the other, cursor swaps
// included): a programmed swap whose number does not follow the last one makes the next frame whole (the gap may have been a frame
// even when the swap after it moves only the cursor; also the first swap, and a number that goes back). Spurious gaps (a cancelled
// swap) only cost a whole composition.
struct SwapSequence {
  bool have = false, gap = true;
  uint32_t last = 0;
  void next(uint32_t id)   // every programmed swap, in order
  {
    if (!have || id != last + 1) gap = true;
    have = true;
    last = id;
  }
  bool takeGap()           // a new frame: whether a swap went missing since the last frame (then it is whole)
  {
    const bool g = gap;
    gap = false;
    return g;
  }
};
// Up to kAuditPoints panel pixels outside a plan's rectangles and the cursor's old and new rectangles (where the panel must still
// show the frame before: the dirty region said nothing changed there), spread over the panel by a small generator whose state the
// caller keeps (each job samples other points). The caller compares each point's composition from the new frame with the panel.
static constexpr unsigned kAuditPoints = 32;
struct AuditPoints {
  unsigned count = 0;
  int32_t x[kAuditPoints], y[kAuditPoints];
};
inline uint32_t auditRandom(uint32_t &state)
{
  state = state * 1664525u + 1013904223u;   // Numerical Recipes' LCG; the high bits are the usable ones
  return state >> 8;
}
inline bool inside(const Rect &r, int32_t x, int32_t y) {return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();}
inline void auditPointsInto(AuditPoints &p, uint32_t &state, uint32_t panelWidth, uint32_t panelHeight, const Rect *exclude, unsigned excludeCount,
                               unsigned want = kAuditPoints)
{
  p.count = 0;
  if (!panelWidth || !panelHeight) return;
  if (want > kAuditPoints) want = kAuditPoints;
  for (unsigned tries = 0; tries < 4 * want && p.count < want; tries++) {
    const int32_t x = int32_t(auditRandom(state) % panelWidth), y = int32_t(auditRandom(state) % panelHeight);
    bool excluded = false;
    for (unsigned i = 0; i < excludeCount && !excluded; i++) excluded = inside(exclude[i], x, y);
    if (excluded) continue;
    p.x[p.count] = x;
    p.y[p.count] = y;
    p.count++;
  }
}

inline AuditPoints auditPoints(uint32_t &state, uint32_t panelWidth, uint32_t panelHeight, const Rect *exclude, unsigned excludeCount,
                               unsigned want = kAuditPoints)
{
  AuditPoints p;
  auditPointsInto(p, state, panelWidth, panelHeight, exclude, excludeCount, want);
  return p;
}

// --------------------------------------------------------------------------------------------------------------------- layers
// One swap as the family hands it over (IOMFBSwapIORequest): bit i of the mask (+984) says layer i is part of it; its surface (+2944
// + 8 * i) is what the layer shows from then on, nullptr turning it off (AppleParavirtDisplay: a null layer-1 surface hides its host
// cursor); a layer whose bit is clear stays as it is. Layer 1's origin on the panel (+97, +101) is read when bit 1 is set. dirty: the
// swap's dirty region (above), used for a new frame on layer 0.
// The part of the panel a full-screen application's frame of another shape gets, black around it (empty: the frame is not such a one).
struct Placement {
  uint16_t x = 0, y = 0, w = 0, h = 0;
  constexpr bool empty() const {return !w || !h;}
  constexpr bool operator==(const Placement &) const = default;
};
struct SwapLayers {
  uint32_t mask = 0;
  const void *surface[kLayers] = {};
  int32_t x1 = 0, y1 = 0;
  DirtyRegion dirty;
  uint32_t scaledWidth = 0, scaledHeight = 0;
  Placement placed;
  // Per-slot destination rectangles from the swap (+81 + 16*i), used when CA puts the cursor somewhere other than slot 1.
  Rect destination[kLayers] = {};
  uint32_t geometryMask = 0;
  CursorGeometry cursor{};
};
struct LayerState {   // what each layer shows
  const void *surface[kLayers] = {};
  int32_t x1 = 0, y1 = 0;
  uint32_t scaledWidth = 0, scaledHeight = 0;
  Placement placed;
  CursorGeometry cursor{};
};
struct LayerChange {
  bool base = false;        // layer 0 has a new frame (a surface, possibly the same one again)
  bool baseOff = false;     // layer 0 was turned off: the panel shows black under the overlay
  bool overlay = false;     // layer 1 was shown, moved, given another image or hidden
  bool other = false;       // layer 2 or 3 is part of the swap (not composited: no position is known for them)
  const void *taken[kLayers] = {};      // the surface each layer takes on (the state's new references)
  const void *released[kLayers] = {};   // the surface each layer gives up: off the screen once the swap completes
};
inline LayerChange applySwap(LayerState &state, const SwapLayers &swap)
{
  LayerChange c;
  for (unsigned i = 0; i < kLayers; i++) {
    if (!(swap.mask >> i & 1)) continue;
    const void *next = swap.surface[i], *previous = state.surface[i];
    if (next != previous) {
      c.taken[i] = next;
      c.released[i] = previous;
    }
    if (i == 0) {
      c.base = next != nullptr;
      c.baseOff = !next && previous;
      state.scaledWidth = next ? swap.scaledWidth : 0;
      state.scaledHeight = next ? swap.scaledHeight : 0;
      state.placed = next ? swap.placed : Placement{};
    } else if (i == 1) {
      state.cursor = next ? swap.cursor : CursorGeometry{};
      c.overlay = next || previous;   // hidden -> hidden changes nothing
      if (next) {
        state.x1 = swap.x1;
        state.y1 = swap.y1;
      }
    } else {
      c.other = true;
    }
    state.surface[i] = next;
  }
  return c;
}

// --------------------------------------------------------------------------------------------------------------------- the jobs
struct ScanoutSource {
  pianodisplay::Fence producer;
  const void *memory = nullptr;
  uint32_t seed = 0;
};
// What the copy thread draws: a snapshot of the layers (the caller holds a reference to base and overlay for the job's life).
struct VideoInput {
  const void *surface = nullptr;
  const void *memory = nullptr;
  Rect source, destination;
  uint32_t seed = 0;
  bool ready = false;
};
struct Job {
  enum Kind : uint8_t {kNone = 0, kCursor = 1, kFull = 2};
  Kind kind = kNone;
  // Keep the flags in one byte so the queued job still fits in its original storage.
  bool refresh : 1 = false;   // a refresh copy (no swap waits for it)
  bool last : 1 = false;      // the countdown's last refresh (tick 30) runs even after a fence-covered frame
  bool fenced : 1 = false;    // wait for the GPU's fence first
  bool surfaceAcquire : 1 = false;  // ordinary presentation can acquire just this base surface
  bool flip : 1 = false;      // flip mode: a full job may be shown by the DPU itself
  bool frameAll : 1 = true;   // layer 0 requires a full refresh
  bool video : 1 = false;     // detached two-plane video under the desktop
  bool overlayChanged : 1 = false;  // layer 1 was shown, moved, given another image or hidden
  uint8_t scanoutActive = 0, scanoutChanged = 0;  // raw IOMFB slot masks before the cursor policy
  uint32_t fence = 0;
  // Damage to layer 0 for a job that does not refresh the whole panel.
  Rect frameDamage;
  const void *base = nullptr;      // layer 0 (nullptr: black)
  const void *overlay = nullptr;   // layer 1 (nullptr: hidden)
  int32_t x1 = 0, y1 = 0;
  uint64_t serial = 0;    // the order of the jobs: they run in increasing serials
  bool scanoutFullscreen = false, scanoutFamilyReady = false;
  bool gpuRepair = false; // rebuild the firmware framebuffer after an expired writer retires
  bool cursorPositionOnly = false;   // the overlay change only moves an already mapped DMA4 image
  uint64_t cursorSerial = 0;   // the cursor change, even when merged into a later desktop
  CursorGeometry cursor{};
  bool ordered = false;   // a cursor handover must stay with its frame
  ScanoutSource scanout[2];  // both supported layers, including unchanged layers
  uint32_t scaledWidth = 0, scaledHeight = 0;
  Placement placed;
  uint64_t fenceSequence = 0;  // full issued sequence for an ordinary PROGRAM snapshot

  VideoInput underlay;
  bool onlyCursorPosition() const { return kind == kCursor && cursorPositionOnly; }
};
inline bool intermediateRefresh(const Job &job)
{
  return job.refresh && !job.last && !job.frameAll && !job.gpuRepair;
}
// A waiting job and a newer one: the newer state, the larger kind, a refresh only if both were, the fence of whichever has one, the
// union of what both had to compose of layer 0 (the frames merged were never drawn, so each one's change is still to show).
inline Job mergeJobs(const Job &older, const Job &newer)
{
  Job j = newer;
  // An intermediate countdown refresh (not tick 30 / forced / gpuRepair) carries no new base frame;
  // merging a cursor move over it keeps the job cursor-only so it neither forces a full-panel copy
  // nor turns a flip-mode cursor move into a base reshow.
  if (older.kind > j.kind && !(intermediateRefresh(older) && newer.kind == Job::kCursor)) j.kind = older.kind;
  j.refresh = older.refresh && newer.refresh;
  j.last = j.refresh && (older.last || newer.last);
  j.gpuRepair = j.refresh && (older.gpuRepair || newer.gpuRepair);
  if (!newer.overlayChanged) j.cursorSerial = older.cursorSerial;
  j.ordered = older.ordered || newer.ordered;
  j.overlayChanged = older.overlayChanged || newer.overlayChanged;
  j.cursorPositionOnly = j.overlayChanged && (!older.overlayChanged || older.cursorPositionOnly) &&
                         (!newer.overlayChanged || newer.cursorPositionOnly);
  if (!newer.fenced && older.fenced && !j.onlyCursorPosition()) {
    j.fenced = true;
    j.fence = older.fence;
    j.fenceSequence = older.fenceSequence;
    if (newer.cursorPositionOnly) j.surfaceAcquire = older.surfaceAcquire;
  }
  if (j.overlay && j.overlayChanged && !j.cursorPositionOnly) j.surfaceAcquire = false;
  // A cursor-only update can overtake a desktop swap waiting for the worker.
  // Carry the base change and its rectangle proof into the combined job.
  j.scanoutChanged |= older.scanoutChanged;
  if (!(newer.scanoutChanged & 1u)) j.scanoutFullscreen = older.scanoutFullscreen;
  j.frameAll = older.frameAll || newer.frameAll;
  // A final/repair refresh leaves frameAll=false to mean "recompose panel.sinceFull"; once merged with a
  // non-refresh cursor job (j.refresh becomes false), promote frameAll so planJob never treats it as empty damage.
  if (older.refresh && !j.refresh && j.kind == Job::kFull && !older.frameAll) j.frameAll = true;
  j.frameDamage = j.frameAll ? Rect() : unite(older.frameDamage, newer.frameDamage);
  return j;
}
struct Slot {   // the copy thread's one waiting job (under the caller's lock)
  bool busy = false;
  Job job;
};
enum class Offer : uint8_t {Taken, Merged, Dropped};
// A refresh never displaces a swap's job (that job draws a newer state anyway); anything else is merged into what waits. Merged: the
// waiting job's references are the caller's to drop (*displaced); Dropped: the new job's.
inline Offer offer(Slot &slot, const Job &job, Job *displaced)
{
  if (!slot.busy) {
    slot.busy = true;
    slot.job = job;
    return Offer::Taken;
  }
  if (job.refresh && !slot.job.refresh) return Offer::Dropped;
  *displaced = slot.job;
  slot.job = mergeJobs(slot.job, job);
  return Offer::Merged;
}
struct Busy {   // the job the copy thread is drawing (under the caller's lock)
  uint64_t serial = 0;   // 0: none
  const void *base = nullptr, *overlay = nullptr;
  bool refresh = false;  // a refresh copy: it may stop at the next row (abortBusy)
  const void *video = nullptr;
};
// Whether completing the swap now would hand a surface back to WindowServer that the copy thread is reading.
inline bool readsReleased(const Busy &busy, const LayerChange &change)
{
  if (!busy.serial) return false;
  for (unsigned i = 0; i < kLayers; i++)
    if (change.released[i] && (change.released[i] == busy.base || change.released[i] == busy.overlay || change.released[i] == busy.video)) return true;
  return false;
}
// native-gop-display-defer: when a swap completes.
enum DeferMode : uint32_t {
  kDeferNever = 0,    // at once (before 2026-11-12): the copy thread may still read a surface WindowServer is drawing again
  kDeferWhenRead = 1, // at once, unless the copy thread is reading a surface the swap takes off the screen: then once that read is done
  kDeferAlways = 2,   // (default) once the swap's own job is done (flip mode: the replaced surface is free once the new one latched)
};
struct Admission {
  bool hadJob = false;
  Offer offer = Offer::Taken;
  Job displaced;            // with Offer::Merged: its references to drop
  uint64_t waitSerial = 0;  // the swap completes once the job with this serial (and so every earlier one) is done; 0: now
  bool abortBusy = false;   // the job in the way is a refresh copy: it stops at its next row (it re-reads the frame on screen, and
                            // this swap's job draws a newer state), so the swap waits for one row, not a whole copy
};
inline bool hasReleased(const LayerChange &change)
{
  for (unsigned i = 0; i < kLayers; i++)
    if (change.released[i]) return true;
  return false;
}
// Guard against LIFO head-insertion cursor inversions in IOMobileFramebufferLegacy's kSwapQueueFirst:
// if a same-glyph cursor move arrives with an older swapID than the newest cursor update already applied,
// strip layer 1 so the cursor never snaps backward. Surface show/hide/glyph-switch updates are never dropped.
inline bool staleCursorMove(bool sameGlyph, uint32_t swapID, uint32_t &lastCursorSwapID, bool &hasCursorSwapID)
{
  if (!swapID) return false;
  const bool newer = !hasCursorSwapID || static_cast<int32_t>(swapID - lastCursorSwapID) > 0;
  if (sameGlyph && !newer) return true;
  lastCursorSwapID = swapID;
  hasCursorSwapID = true;
  return false;
}
inline bool dropStaleCursorMove(SwapLayers &composedJob, SwapLayers &composed, const LayerState &current,
                                uint32_t swapID, uint32_t &lastCursorSwapID, bool &hasCursorSwapID)
{
  if (!(composedJob.mask & 2u)) return false;
  const bool sameGlyph = composedJob.surface[1] && composedJob.surface[1] == current.surface[1];
  if (!staleCursorMove(sameGlyph, swapID, lastCursorSwapID, hasCursorSwapID)) return false;
  composedJob.mask &= ~2u;
  composed.mask &= ~2u;
  return true;
}
// A swap's job into the slot and its completion rule in one step under the caller's lock, so the copy thread cannot take a waiting
// job (that may read a surface this swap releases) between the check and the offer: the offer merges it into this swap's job, whose
// snapshot holds only the surfaces on screen after the swap.
inline void admitSwapInto(Admission &a, Slot &slot, const Busy &busy, const Job &job, const LayerChange &change, uint32_t defer)
{
  a = {};
  if (job.kind != Job::kNone) {
    a.hadJob = true;
    a.offer = offer(slot, job, &a.displaced);
  }
  if (defer == kDeferNever) return;
  if (defer == kDeferAlways && a.hadJob) a.waitSerial = job.serial;
  if (readsReleased(busy, change) && busy.serial > a.waitSerial) a.waitSerial = busy.serial;
  a.abortBusy = busy.refresh && a.waitSerial && a.waitSerial >= busy.serial;
}

inline Admission admitSwap(Slot &slot, const Busy &busy, const Job &job, const LayerChange &change, uint32_t defer)
{
  Admission a;
  admitSwapInto(a, slot, busy, job, change, defer);
  return a;
}
// The copy thread takes the waiting job (under the lock) and is busy with it until finishJob.
inline bool takeJob(Slot &slot, Busy &busy, Job *job)
{
  if (!slot.busy) return false;
  *job = slot.job;
  slot.busy = false;
  slot.job = Job();
  busy.serial = job->serial;
  busy.base = job->base;
  busy.overlay = job->overlay;
  busy.video = job->underlay.surface;
  busy.refresh = job->refresh;
  return true;
}
// While the base waits, snapshot only the newest independent cursor. Leave
// the slot intact until the DPU accepts it. The worker retains this overlay
// under the lock and can then poll its producer without holding the lock.
inline bool waitingCursor(const Slot &slot, const Job &frame, Job &move)
{
  if (frame.kind != Job::kFull || !frame.base || !frame.overlay || frame.video ||
      frame.refresh || frame.ordered) return false;
  const Job &next = slot.busy && slot.job.overlayChanged ? slot.job : frame;
  if (!next.overlayChanged || !next.overlay || next.ordered || next.video) return false;
  move = next;
  move.serial = next.cursorSerial;
  move.kind = Job::kCursor;
  move.base = nullptr;
  move.underlay = {};
  return true;
}

// The pointer while the copy thread composes a frame into memory: the direct frame before it is still on the panel with the pointer on
// its own plane. The plane goes on moving, and stays when the composed picture, which is then without a pointer, takes over.
// The copy thread's alone.
struct ComposeCursor {
  bool kept = false;     // the newest composition left the pointer to its plane
  bool active = false;   // its bands are running: the plane may move
  uint64_t moves = 0, us = 0, maxUs = 0;   // since boot: the places the plane got meanwhile, and what the looks took
};

// Transfer the snapshot's reference to the frame. A newer job may already
// occupy the slot. Only remove the exact cursor-only job we presented.
inline bool acceptCursor(Slot &slot, Busy &busy, Job &frame, Job &move, Job &removed)
{
  const void *old = frame.overlay;
  frame.overlay = busy.overlay = move.overlay;
  move.overlay = old;
  frame.x1 = move.x1;
  frame.y1 = move.y1;
  frame.cursor = move.cursor;
  frame.scanout[1] = move.scanout[1];
  frame.overlayChanged = frame.cursorPositionOnly = false;
  if (!slot.busy || slot.job.cursorSerial != move.serial) return false;
  if (slot.job.kind == Job::kCursor) {
    removed = slot.job;
    slot = {};
  } else {
    slot.job.overlayChanged = slot.job.cursorPositionOnly = false;
  }
  return true;
}

// The job is done (under the lock): *done is its serial; true when a swap waits for it (or for an earlier one).
inline bool finishJob(Busy &busy, uint64_t *done, uint64_t waitSerial)
{
  *done = busy.serial;
  busy = Busy();
  return waitSerial && *done >= waitSerial;
}

// --------------------------------------------------------------------------------------------------------------------- the panel
struct PanelState {   // the copy thread's
  bool flipped = false;   // the DPU scans a WindowServer surface, not the boot framebuffer
  bool current = false;   // the boot framebuffer holds the composition (false before the first and while a surface is flipped)
  Rect cursor;            // where the overlay is drawn in the boot framebuffer (empty: nowhere)
  Rect sinceFull;         // the bounding box of the frames' damage composed since the last whole composition (a refresh's area)
};
struct Plan {
  static constexpr unsigned kMaxRects = 3;
  bool tryFlip = false;      // offer the base to the DPU first (flip mode, a swap's full job, no cursor on the panel)
  unsigned count = 0;        // the rectangles to compose into the boot framebuffer (when not flipped)
  Rect rect[kMaxRects];
  bool full = false;         // rect[0] is the whole panel (statistics and thumbnails come from those)
  bool damage = false;       // a frame (or its refresh) composed from its damage: frameRect and the cursor's rectangles
  Rect frameRect;            // with damage: the part of layer 0 recomposed (possibly empty)
  bool bootBack = false;     // then ask the DPU for the boot framebuffer back (flip mode)
  bool cursorForced = false; // the composition fallback has a visible cursor
};

enum class CursorWork { legacy, frame, update, shadow };
inline CursorWork cursorWork(bool enabled, const PanelState &panel, const Job &job, bool cursorRequested)
{
  if (!enabled || !job.flip || job.refresh || !cursorRequested)
    return CursorWork::legacy;
  // A software cursor already in the splash needs a new frame to replace
  // its pixels. A cursor-only swap also cannot establish a missing base.
  if (job.kind == Job::kFull) return job.base ? CursorWork::frame : CursorWork::shadow;
  if (!panel.cursor.empty() || (!panel.flipped && !panel.current && job.base && !job.onlyCursorPosition()))
    return CursorWork::shadow;
  return CursorWork::update;
}
inline Plan fullCopyPlan(const Rect &bounds)
{
  Plan plan;
  plan.full = true;
  plan.count = 1;
  plan.rect[0] = bounds;
  return plan;
}
// One more rectangle of a damage plan: every rectangle it overlaps is folded into it (again while it grows), then it is added. Composing
// a pixel twice would be harmless, but costs; a plan gets at most three (the frame's damage and the cursor's two).
inline void addRect(Plan &plan, const Rect &r)
{
  if (r.empty()) return;
  Rect merged = r;
  for (bool grew = true; grew;) {
    grew = false;
    for (unsigned i = 0; i < plan.count; i++)
      if (!intersect(plan.rect[i], merged).empty()) {
        merged = unite(merged, plan.rect[i]);
        plan.rect[i] = plan.rect[--plan.count];
        grew = true;
        break;
      }
  }
  if (plan.count < Plan::kMaxRects)
    plan.rect[plan.count++] = merged;
  else
    plan.rect[Plan::kMaxRects - 1] = unite(plan.rect[Plan::kMaxRects - 1], merged);
}
// cursor: the overlay's rectangle on the panel for this job (overlayOnPanel; empty when hidden). damageOk (the copy thread's verdict,
// 2026-11-12): a frame may be composed from its damage: damage copies are on for the boot, the frame's GPU work was fence-covered (a
// refresh: the frame on screen was), no whole composition is due. Then a frame whose job knows its damage, on a boot framebuffer that
// is on the panel and holds the composition, recomposes only that damage and the cursor's old and new rectangles; every other frame
// the whole panel, as before.
inline Plan planJob(const PanelState &panel, const Job &job, const Rect &cursor, const Rect &whole, bool damageOk = false)
{
  Plan plan;
  if (job.kind == Job::kNone) return plan;
  if (panel.flipped && job.refresh) return plan;   // the DPU reads the surface itself every frame
  const bool fullJob = job.kind == Job::kFull;
  if (fullJob || panel.flipped || (!panel.current && job.base)) {
    if (panel.flipped && !fullJob && cursor.empty()) return plan;   // still no cursor over the flipped surface
    if (job.flip && !job.refresh && fullJob && job.base && cursor.empty()) plan.tryFlip = true;
    plan.cursorForced = job.flip && !cursor.empty();
    if (damageOk && fullJob && !job.frameAll && panel.current && !panel.flipped) {
      plan.damage = true;
      plan.frameRect = intersect(job.refresh ? panel.sinceFull : job.frameDamage, whole);
      addRect(plan, plan.frameRect);
      if (job.overlayChanged || !(panel.cursor == cursor)) {   // an unchanged cursor stays drawn where the frame did not change
        const Damage d = cursorDamage(panel.cursor, cursor);
        for (unsigned i = 0; i < d.count; i++) addRect(plan, d.rect[i]);
      }
      return plan;
    }
    plan.rect[0] = whole;
    plan.count = 1;
    plan.full = true;
    plan.bootBack = job.flip || panel.flipped;
    return plan;
  }
  const Damage damage = cursorDamage(panel.cursor, cursor);
  plan.count = damage.count;
  for (unsigned i = 0; i < damage.count; i++) plan.rect[i] = damage.rect[i];
  return plan;
}
// The pixels a plan composes (its rectangles may overlap only by a merge's bounding box, so this is what it costs).
inline int64_t planArea(const Plan &plan)
{
  int64_t area = 0;
  for (unsigned i = 0; i < plan.count; i++) area += plan.rect[i].area();
  return area;
}
// A refresh stopped part way (abortBusy): its rows were the same frame again, the cursor drawn where it was or where the job had it;
// the next damage covers both.
inline void abortedJob(PanelState &panel, const Plan &plan, const Rect &cursor)
{
  if (plan.count) panel.cursor = unite(panel.cursor, cursor);
}
inline void commitJob(PanelState &panel, const Plan &plan, bool flipped, const Rect &cursor)
{
  if (plan.tryFlip && flipped) {
    panel.flipped = true;
    panel.current = false;
    panel.cursor = Rect();
    panel.sinceFull = Rect();
    return;
  }
  if (!plan.count) return;
  if (plan.full) {
    panel.current = true;
    panel.sinceFull = Rect();
  }
  if (plan.damage) panel.sinceFull = unite(panel.sinceFull, plan.frameRect);
  panel.cursor = cursor;
  if (plan.bootBack) panel.flipped = false;
}
// The copy thread's damage verdict for one job (planJob's damageOk). enabled: native-gop-display-damage and no failed audit;
// covered: the job's frame (a refresh: the frame on screen) was fence-covered; fullDue: the periodic whole composition is due.
inline bool damageAllowed(bool enabled, bool covered, bool fullDue)
{
  return enabled && covered && !fullDue;
}

// ------------------------------------------------------------------------------------------------------------- refresh copies
// native-gop-display-refresh: which of a frame's refresh copies run.
enum RefreshPolicy : uint32_t {
  kRefreshOff = 0,        // none
  kRefreshUncovered = 1,  // all six after a frame no GPU fence covered (none known, or the wait gave up); only the last after one it did
  kRefreshAlways = 2,     // all six after every frame (before 2026-11-12)
};
// One VBL tick of a countdown (left > 0 after a frame): decrements it; true when this tick is one of 1, 2, 4, 8, 16, 30; *last for 30.
inline bool refreshTick(unsigned &left, bool *last)
{
  if (!left) return false;
  const unsigned elapsed = kRefreshTicks - --left;
  *last = !left;
  return !(elapsed & (elapsed - 1)) || !left;
}
// The work loop's VBL tick while the display is off (2026-11-12): none once nothing needs it. darkStop: native-gop-display-vbl not 0;
// dark: the display's power is known and off. A swap queued or waiting, a refresh countdown or an undrawn job's retry keep it.
inline bool vblStops(bool darkStop, bool dark, unsigned refreshLeft, bool unfinished, bool waiting, bool queued)
{
  return darkStop && dark && !refreshLeft && !unfinished && !waiting && !queued;
}
// The tick while the display is on and nothing moves (2026-11-12, native-gop-display-vbl=2, flip mode's rule since 2026-11-11): none
// once no refresh is counting down, no undrawn job waits for a retry, and no swap is queued or waiting for its completion. A waiting
// swap still needs its completion and the following vsyncs delivered to WindowServer; the family's completion path starts a fresh grace.
inline bool vblIdleStops(bool idleStop, unsigned refreshLeft, bool unfinished, bool waiting, bool queued)
{
  return idleStop && !refreshLeft && !unfinished && !waiting && !queued;
}
// The family's queue as swap_begin_gated leaves it (a VBL tick, a submission, a deferred completion; the periodic line's counters).
// Behind: a swap queued behind the current one, which waits for its completion rule (native-gop-display-defer, flip mode):
// WindowServer swapping faster than the copies go, the back-pressure that rule exists for (expected in animations and while the GPU
// finishes slow first frames). Stalled: a swap queued while none is current, which nothing in progress will program (0 expected).
enum class QueueTick : uint8_t {Idle, Behind, Stalled};
inline QueueTick queueTick(bool queued, bool current)
{
  if (!queued) return QueueTick::Idle;
  return current ? QueueTick::Behind : QueueTick::Stalled;
}
// On the copy thread, when a refresh job runs: whether it copies (covered: the last frame's copy waited for its fence and saw it
// retired, so it read the finished frame).
inline bool refreshNeeded(uint32_t policy, bool covered, bool last)
{
  if (policy == kRefreshOff) return false;
  if (policy == kRefreshUncovered && covered && !last) return false;
  return true;
}

// What the copy thread does with a job (after the fence wait of a fenced one). retired: the job's fence passed (true without one, or
// when the GPU does not answer). panelFinished: the fence the panel's state needs (the newest drawn or refused swap job's) passed.
// A frame the GPU is still drawing is never read: the previous composition stays, and the work loop retries on the next ticks.
enum class Verdict : uint8_t {Draw, NotNeeded, Unfinished};
inline Verdict verdict(const Job &job, bool retired, uint32_t policy, bool covered, bool panelFinished)
{
  if (job.refresh) {
    if (!panelFinished) return Verdict::Unfinished;
    return refreshNeeded(policy, covered, job.last) ? Verdict::Draw : Verdict::NotNeeded;
  }
  if (job.fenced && !retired) return Verdict::Unfinished;
  return Verdict::Draw;
}

// ------------------------------------------------------------------------------------------------------- the work loop's side
// Under the family's gate: the layers as the swaps left them, the jobs they need, the refresh countdown, the swap that waits.
struct Pipeline {
  LayerState layers;
  uint64_t serial = 0;
  unsigned refreshLeft = 0;
  bool pending = false;     // the current swap waits for its completion rule
  uint64_t waitSerial = 0;  // ... the job it waits for (admitSwap)
  bool damage = false;      // native-gop-display-damage: a new frame's job takes its swap's dirty region
  bool afterOff = false;    // layer 0 was turned off since the last frame: the panel shows black, not the frame the region is about
  uint8_t videoSlot = kLayers;   // pass-through slot holding the video (kLayers: none)

  void snapshot(Job &job) const
  {
    job.base = layers.surface[0];
    job.overlay = layers.surface[1];
    job.x1 = layers.x1;
    job.y1 = layers.y1;
    job.cursor = layers.cursor;
    job.scaledWidth = layers.scaledWidth;
    job.scaledHeight = layers.scaledHeight;
    job.placed = layers.placed;
    job.video = videoSlot < kLayers && layers.surface[videoSlot];
  }
  // The job a swap needs (kind kNone: none; it then completes at once) and what it did to the layers. A new frame starts the refresh
  // countdown; layer 0 off ends it. A new frame with a dirty region (and damage on) names what of layer 0 changed; one without, the
  // first after layer 0 was off (the panel is black then, not the frame before), or layer 0 turned off, needs the whole panel; a cursor
  // change alone, nothing of layer 0.
  // video: the slot of the video role, kLayers without one. A new video frame is a job of its own (kFull, nothing
  // of layer 0 to compose), and the swap that starts or ends the video (videoEdge) is one too: the end composes the desktop whole, so the
  // desktop's own presentation takes the base pipes back (PianoDpu restores the BGRA program in that flip). The defaults change nothing.
  Job swapJob(const SwapLayers &swap, bool fenced, uint32_t fence, bool flip, LayerChange *change, unsigned video = kLayers,
              bool videoEdge = false)
  {
    const bool visible = layers.surface[1] != nullptr;
    *change = applySwap(layers, swap);
    videoSlot = uint8_t(video < kLayers ? video : kLayers);
    const bool videoFrame = video < kLayers && (swap.mask >> video & 1) && layers.surface[video];
    Job job;
    job.ordered = change->overlay && (change->base || change->baseOff || visible != bool(layers.surface[1]));
    if (change->base || change->baseOff) {
      job.kind = Job::kFull;
      job.frameAll = !(change->base && damage && swap.dirty.known && !afterOff);
      if (!job.frameAll) job.frameDamage = swap.dirty.rect;
      afterOff = change->baseOff;
    } else if (change->overlay) {
      job.kind = Job::kCursor;
      job.frameAll = false;
    }
    if (job.kind == Job::kNone && (videoFrame || videoEdge)) {
      job.kind = Job::kFull;
      job.frameAll = false;
    }
    if (videoEdge && video >= kLayers) {   // the video ended: the whole desktop
      job.kind = Job::kFull;
      job.frameAll = true;
    }
    if (change->base)
      refreshLeft = kRefreshTicks;
    else if (change->baseOff)
      refreshLeft = 0;
    if (job.kind == Job::kNone) return job;
    job.overlayChanged = change->overlay;
    job.fenced = fenced;
    job.fence = fence;
    job.flip = flip;
    snapshot(job);
    job.serial = ++serial;
    if (job.overlayChanged) job.cursorSerial = job.serial;
    return job;
  }
  // A VBL tick that programmed no new frame: the refresh job due, if any (none while a swap waits, or with nothing on layer 0). It
  // names no area: the copy thread recomposes the whole panel, or after a fence-covered frame only what it drew since its last whole
  // composition (planJob).
  bool refreshJob(Job *job)
  {
    if (pending || !layers.surface[0] || !refreshLeft) return false;
    bool last = false;
    if (!refreshTick(refreshLeft, &last)) return false;
    *job = Job();
    job->kind = Job::kFull;
    job->refresh = true;
    job->last = last;
    job->frameAll = false;
    snapshot(*job);
    job->serial = ++serial;
    return true;
  }
  // A refresh asked for out of the countdown (a thumbnail that is due on a static screen): it always runs, over the whole panel.
  bool forcedRefreshJob(Job *job)
  {
    if (pending || !layers.surface[0]) return false;
    *job = Job();
    job->kind = Job::kFull;
    job->refresh = true;
    job->last = true;
    snapshot(*job);
    job->serial = ++serial;
    return true;
  }
  // A tick while the copy thread left a swap's job undrawn (its fence had not passed): the whole panel again from the current state,
  // drawn once the GPU is done.
  bool retryJob(bool unfinished, Job *job)
  {
    return unfinished && forcedRefreshJob(job);
  }
  // The DPU is blanked awaiting native pixels. Queue this even if VBL stopped
  // or a swap is waiting. If a swap job already occupies the slot it can do the copy.
  Job nativeRecoveryJob()
  {
    Job job;
    job.kind = Job::kFull;
    job.refresh = true;
    job.last = true;
    snapshot(job);
    job.serial = ++serial;
    return job;
  }
  // The swap that waited completes; a flipped frame needs no refresh copies.
  void swapDone(bool flipped)
  {
    pending = false;
    waitSerial = 0;
    if (flipped) refreshLeft = 0;
  }
};

// ------------------------------------------------------------------------------------------- the panel before the first frame
// Keep the loader's splash and XNU's meter, or the text console's current contents, until
// WindowServer presents its first frame. A secondary framebuffer starts black. Explicit
// diagnostics take priority: colour bars first, then the requested solid colour.
enum class StartFill : uint8_t {Keep, Black, Colour, Bars};
struct StartPlan {
  StartFill kind;
  uint32_t pixel;   // Black, Colour: the panel's 0xAARRGGBB
};
inline StartPlan startPlan(bool bars, bool fillGiven, uint32_t fillRgb, bool bootFramebuffer)
{
  if (bars) return {StartFill::Bars, 0};
  if (fillGiven) return {StartFill::Colour, kBlack | (fillRgb & 0xffffffu)};
  if (bootFramebuffer) return {StartFill::Keep, 0};
  return {StartFill::Black, kBlack};
}
// XNU's own choice (PE_create_console, pexpert/arm/pe_init.c of the k27 tree): the graphics console only when the boot framebuffer
// has a display mode (boot_args Video.v_display, DarwinBoot's) and neither -v nor vc-text is set; the text console otherwise.
inline bool textConsole(uint64_t display, bool verbose, uint32_t vcText)
{
  return !display || verbose || vcText;
}
// The boot displayed surface (the mode-sized geometry WindowServer reads on layer 0 before its first swap) is borrowed until
// the first ready, non-dropped swap replaces it. Empty ticks, rejected submissions and dropped requests do not end the handoff;
// once it ends no later displayed-surface query may recreate the boot surface over the family's live layers.
struct BootHandoff {
  bool started = false;
  bool beginSwap(bool ready, uint32_t dropReasons)
  {
    if (started || !ready || (dropReasons & ~8u)) return false;
    started = true;
    return true;
  }
};

}  // namespace gopcompose
