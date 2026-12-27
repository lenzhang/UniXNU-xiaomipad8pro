// SPDX-License-Identifier: GPL-2.0-or-later
// Link with DirectTextureDescriptors.cpp from the producer under comparison.
#include <cassert>
#include <cstdio>
#include "DirectTextureDescriptors.hpp"
#include "DpuFlip.h"

#include "../../NativeGopDisplay/GopVideoPixels.h"
#include "../../NativeGopDisplay/GopShot.h"
#include "../../NativeGopDisplay/SurfacePixels.h"
#include <algorithm>
#include <cstring>
#include <vector>

static uint32_t crc32(const void *data, size_t bytes)
{
  const auto *p = static_cast<const uint8_t *>(data);
  uint32_t table[256];
  for (unsigned i = 0; i < 256; ++i) {
    uint32_t n = i;
    for (unsigned b = 0; b < 8; ++b) n = (n >> 1) ^ (n & 1 ? 0xedb88320u : 0);
    table[i] = n;
  }
  uint32_t crc = ~0u;
  for (size_t i = 0; i < bytes; ++i) crc = table[(crc ^ p[i]) & 255] ^ (crc >> 8);
  return ~crc;
}

static void videoPixels()
{
  // The chroma plane precedes luma. Both have independent pitch and origin.
  uint8_t backing[42];
  std::memset(backing, 0xa5, sizeof backing);
  gopvideo::Image v{{17, 7, 4, 4, 1}, {1, 6, 2, 2, 2}, 4, 4, sizeof backing,
                    true, false, false, {0, 0, 4, 4}, {-1, 1, 4, 4}};
  assert(v.valid());
  const uint8_t levels[] = {16, 235, 82, 145};
  for (unsigned i = 0; i < 4; ++i) std::memset(backing + 17 + i * 7, levels[i], 4);
  for (unsigned i = 0; i < 2; ++i) std::memset(backing + 1 + i * 6, 128, 4);
  uint32_t screen[24];
  std::fill_n(screen, 24, 0xff112233);
  for (unsigned i = 1; i <= 4; ++i) std::fill_n(screen + i * 4, 3, 0);
  screen[4] = 0xff112233;
  screen[9] = 0x80800000;
  for (int y = 0; y < 6; ++y) v.row(backing, screen + y * 4, y, 0, 4, true);
  assert(screen[4] == 0xff112233 && screen[9] == 0xffff7f7f && screen[18] == 0xff969696);
  assert(crc32(screen, sizeof screen) == 0xeb9fcf2a);
  assert(v.pixel(81, 90, 240) == 0xfffe0000);
  // Crop across a chroma pair, scale vertically, and check the last visible texel.
  backing[3] = 90;
  backing[4] = 240;
  backing[19] = 81;
  v.source = {1, 0, 2, 1};
  v.destination = {0, 0, 4, 2};
  v.row(backing, screen, 1, 0, 4, false);
  assert(screen[0] == 0xff000000 && screen[1] == screen[0] && screen[2] == 0xfffe0000 && screen[3] == screen[2]);
  auto bad = v;
  --bad.allocation;
  assert(!bad.valid());
  bad = v;
  bad.uv.offset = 16;
  assert(!bad.valid());
  bad = v;
  bad.uv.pitch = UINT64_MAX;
  assert(!bad.valid());
  bad = v;
  bad.y.offset = UINT64_MAX;
  assert(!bad.valid());
  bad = v;
  bad.source.x = INT32_MAX;
  assert(!bad.valid());
  bad = v;
  bad.linear = false;
  assert(!bad.valid());
  bad = v;
  bad.uv.width = 1;
  assert(!bad.valid());
  v.bt709 = v.fullRange = true;
  assert(v.pixel(128, 128, 128) == 0xff808080 && v.pixel(0, 128, 128) == 0xff000000);
}

// A deterministic reference for the *decoded* rows. No CPU simulation of
// flag coding. The actual GPU and both physical links need the same pattern.
static void capturePixels()
{
  constexpr size_t pitch = GOP_SHOT_ROW_BYTES + 256, offset = 4096;
  constexpr size_t bytes = GOP_SHOT_ROW_BYTES * GOP_SHOT_HEIGHT;
  std::vector<uint8_t> frame(offset + (GOP_SHOT_HEIGHT - 1) * pitch + GOP_SHOT_ROW_BYTES, 0xa5);
  std::vector<uint8_t> visible(bytes);
  const uint32_t colors[] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
  for (unsigned y = 0; y < GOP_SHOT_HEIGHT; ++y)
    for (unsigned x = 0; x < GOP_SHOT_WIDTH; ++x)
      std::memcpy(frame.data() + offset + y * pitch + x * 4, &colors[x / 800], 4);
  assert(!gop_shot_bounds(true, frame.size(), offset, pitch));
  assert(gop_shot_bounds(true, frame.size() - 1, offset, pitch));
  size_t pos = 0;
  uint64_t at = 0;
  while (auto count = gop_shot_chunk(pos, pitch, &at)) {
    std::memcpy(visible.data() + pos, frame.data() + offset + at, count);
    pos += count;
  }
  assert(pos == bytes && crc32(visible.data(), bytes) == 0xaf1539ca);
  gopshot::CaptureState capture;
  const auto epoch = capture.epoch;
  capture.beginWrite();
  assert(capture.check(epoch, true) == EBUSY);
  capture.finishWrite();
  assert(capture.check(epoch, true) == EBUSY);
  const auto awake = capture.epoch;
  capture.setPower(false);
  assert(capture.check(awake, true) == ENXIO);
  capture.setPower(true);
  assert(capture.check(awake, true) == EBUSY && !capture.check(capture.epoch, true));
}

namespace tex = piano::a830::tex;
using namespace pianodpu::flip;

// WindowServer's desktop as three console logs of Step 93 describe it, and the one layout three parties must agree on: what
// surfacePixels says of the surface, what Direct draws there, and what the DPU accepts to fetch.
constexpr SurfacePlane kDesktop{SurfaceLosslessBgra, 1, 2, 0, 3200, 2136, 4, 27983872};
static void desktopPixels()
{
  static_assert(SurfacePanelWidth == pianodpu::kPanelWidth && SurfacePanelHeight == pianodpu::kPanelHeight);
  static_assert(SurfaceLosslessBgra == kFourccLosslessBgra);
  constexpr auto p = surfacePixels(kDesktop, true);
  static_assert(p.compressed() && !p.flagsOffset && p.offset == p.flagsBytes);
  tex::TextureSpec spec{};
  spec.format = tex::Format::bgra8_unorm;
  spec.mode = tex::LayoutMode::ubwc;
  spec.width = 3200;
  spec.height = 2136;
  const auto layout = tex::TextureLayout::create(spec);
  const auto &m = layout.mips().front();
  assert(p.flagsOffset == m.flag_offset && p.flagsBytesPerRow == m.flag_pitch && p.flagsBytes == m.flag_slice_bytes);
  assert(p.offset == m.offset && p.bytesPerRow == m.row_pitch && p.bytes == m.slice_bytes);
  assert(p.offset + p.bytes == layout.size_bytes() && layout.size_bytes() == 27582464);
  UbwcRequest u{};
  u.flip.version = kUbwcVersion;
  u.flip.size = sizeof u;
  u.flip.width = kDesktop.width;
  u.flip.height = kDesktop.height;
  u.flip.format = kDesktop.pixelFormat;
  u.flip.planes = 2;
  u.flip.offset = p.offset;
  u.flip.rowBytes = p.bytesPerRow;
  u.plane = {p.flagsOffset, p.flagsBytesPerRow, kQcomCompressed, p.flagsBytes, p.bytes};
  const auto need = checkSurface(u.flip, kUbwcVersion, &u.plane);
  assert(need.result == kPianoDpuFlipShown && !need.offset && need.bytes == layout.size_bytes());

  const auto plain = [](auto change) {
    auto plane = kDesktop;
    change(plane);
    return !surfacePixels(plane, true).compressed();
  };
  static_assert(!surfacePixels(kDesktop, false).compressed());   // the switch off: rows at both ends
  // The last tile has to fit: one byte less and both ends see rows.
  auto tight = kDesktop;
  tight.surfaceBytes = layout.size_bytes();
  assert(surfacePixels(tight, true).compressed() && plain([&](auto &s) { s.surfaceBytes = layout.size_bytes() - 1; }));
  assert(plain([](auto &s) { s.surfaceBytes = 0; }));
  // Linear frames, XR's formats, video, two-plane surfaces and an element that is no pixel keep IOSurface's rows.
  assert(plain([](auto &s) { s.compressionType = 0; }));
  for (uint32_t format : {0x42475241u /* BGRA */, 0x26623338u /* &b38 */, 0x26773372u /* &w3r */, 0x34323076u /* 420v */})
    assert(plain([&](auto &s) { s.pixelFormat = format; }));
  assert(plain([](auto &s) { s.planes = 0; }) && plain([](auto &s) { s.planes = 2; }));
  assert(plain([](auto &s) { s.bytesPerElement = 1024; }) && plain([](auto &s) { s.offset = 4096; }));
  // The cursor, a scaled mode and an external head's frame are read as rows.
  for (auto size : {std::pair{64u, 64u}, {512u, 512u}, {2560u, 1709u}, {3840u, 2160u}, {3201u, 2136u}, {3200u, 2135u}})
    assert(plain([&](auto &s) { s.width = size.first; s.height = size.second; }));
}

int main()
{
  videoPixels();
  capturePixels();
  desktopPixels();
  for (auto format : {tex::Format::bgra8_unorm, tex::Format::bgra8_srgb}) {
    for (unsigned width : {3200u, 3201u}) {
      tex::TextureSpec spec{};
      spec.format = format;
      spec.mode = tex::LayoutMode::ubwc;
      spec.width = width;
      spec.height = 2136;
      const auto layout = tex::TextureLayout::create(spec);
      const auto &m = layout.mips().front();
      assert(m.mode == tex::LayoutMode::ubwc && !spec.mutable_format);
      UbwcRequest u{};
      auto &r = u.flip;
      r.version = kUbwcVersion;
      r.size = sizeof u;
      r.width = m.width;
      r.height = m.height;
      r.format = kFourccBgra;
      r.planes = 2;
      r.offset = m.offset;
      r.rowBytes = m.row_pitch;
      // The test supplies the modifier explicitly. A texture descriptor
      // alone does not export it to the consumer.
      u.plane = {m.flag_offset, m.flag_pitch, 0x0500000000000001ull, m.flag_slice_bytes, m.slice_bytes};
      const auto check = [&] { return checkSurface(r, kUbwcVersion, &u.plane); };
      const auto need = check();
      assert(need.result == kPianoDpuFlipShown && !need.offset && need.bytes == layout.size_bytes());
      std::printf("%u x %u stride %u data %llu flags %u/%llu total %llu\n", m.width, m.height,
                  m.row_pitch, (unsigned long long)m.slice_bytes, m.flag_pitch,
                  (unsigned long long)m.flag_slice_bytes, (unsigned long long)need.bytes);
      --u.plane.dataBytes;
      assert(check().result == kPianoDpuFlipSize);
      ++u.plane.dataBytes;
      --u.plane.metaBytes;
      assert(check().result == kPianoDpuFlipSize);
      ++u.plane.metaBytes;
      u.plane.modifier = 0;
      assert(check().result == kPianoDpuFlipFormat);
      spec.mode = tex::LayoutMode::linear;
      spec.linear_import = tex::LinearImport{m.row_pitch, 0, 0x26424741, 0, false, true};
      const auto imported = tex::TextureLayout::create(spec);
      assert(imported.mips().front().mode == tex::LayoutMode::linear &&
             !imported.mips().front().flag_slice_bytes && imported.size_bytes() < need.bytes);
    }
  }
}
