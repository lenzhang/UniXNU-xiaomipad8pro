// SPDX-License-Identifier: GPL-2.0-or-later
// Adapt the BSD-2-Clause-Patent SM8750 cursor cases to Piano's real Flipper
// and existing shadow-register, RAM, SMMU and frame-clock models.
#define main pianoFlipSuite
#include "dpu_flip_host.cpp"
#undef main
#include "../../NativeGopDisplay/GopLayerRoles.h"

int main()
{
  testram::bind();
  using R = PianoDpuCursorResult;
  using namespace gopcompose;
  CHECK(blendOver(0xff000000, 0x06555555) == 0xff020202);
  CHECK(blendOver(0xff000000, 0x80ffffff) == 0xff808080);
  CHECK(blendOver(0xff102030, 0x00abcdef) == 0xff102030);
  CHECK(slotKind(3, kFormatBGRA, 512, 512, 3200, 2136) == SlotKind::cursor);
  for (unsigned a = 0; a <= 255; ++a) {
    const uint32_t dst = a & 1 ? 0xff0147bd : 0xfffe9242;
    const uint32_t src = a << 24 | 0xc8560a;
    uint32_t expected = 0xff000000;
    for (unsigned i = 0; i < 24; i += 8)
      expected |= (((src >> i & 255) * a + (dst >> i & 255) * (255 - a) + 127) / 255) << i;
    uint32_t pixel = dst;
    blendSpan(&pixel, &src, 1);
    CHECK(pixel == expected);
  }
  Rig r;
  CHECK(readyCursor(r));
  std::vector<FakeSurface> images;
  for (unsigned i = 0; i < 17; ++i)
    images.emplace_back(testram::kWindowStretch + 0x6000000 + (i << 21), 512 * 2048);
  auto show = [&](unsigned i) {
    auto c = cursorReq(&images[i], 1500, 100);
    c.glyph.width = c.glyph.height = c.glyphW = c.glyphH = 512;
    c.glyph.rowBytes = 2048;
    return r.f.requestCursor(c);
  };
  for (unsigned i = 0; i < 16; ++i) CHECK(show(i) == R::shown);
  CHECK(r.hw.liveCookies == 16);
  const auto invalidations = r.hw.leafInvalidations;
  CHECK(show(0) == R::shown && r.hw.leafInvalidations == invalidations);
  CHECK(show(16) == R::shown && images[0].refs && !images[1].refs && images[2].refs);
  FakeSurface glyph(testram::kWindowStretch + 0xa000000, 65536);
  auto c = cursorReq(&glyph);
  CHECK(r.f.requestCursor(c) == R::shown);
  for (unsigned side = 0; side < 2; ++side) {
    CHECK(r.dpu.rd(cursorStagePa(side)) == 0x40000602);
    CHECK(r.dpu.rd(cursorStagePa(side) + 8) == 0x03ff0000);
  }
  const uint64_t dma = kMdp + 0x2c000;
  CHECK(r.dpu.rd(dma + 0x30) == 0x237ff && r.dpu.rd(dma + 0x34) == 0x03020001 && r.dpu.rd(dma + 0x38) == 0x80000000);
  CHECK(r.dpu.rd(dma + 0x60) == 0x3ffff && r.dpu.rd(dma + 0x64) == 0xfe00 && r.dpu.rd(dma + 0x134) == 9);
  c = cursorReq(&glyph, 1601, 100);
  CHECK(r.f.requestCursor(c, true) == R::shown && !r.dpu.pendingFlush && r.dpu.act(8, kOutXy) == (100u << 16 | 1601));
  r.dpu.latchNever = true;
  c = cursorReq(&glyph, 1602, 100);
  CHECK(r.f.requestCursor(c, true) == R::latch && r.dpu.act(8, kOutXy) != (100u << 16 | 1602));
  r.dpu.latchNever = false;
  r.f.revert("model done");
  CHECK(!r.hw.liveCookies);
  for (auto &image : images) CHECK(!image.refs);
  std::printf("N41: 256 coverage steps, 2 mixers, 17 images, move and withheld edge, %d failures\n", failures);
  return failures != 0;
}
