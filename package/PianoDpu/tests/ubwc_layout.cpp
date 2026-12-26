// SPDX-License-Identifier: GPL-2.0-or-later
// Link with DirectTextureDescriptors.cpp from the producer under comparison.
#include <cassert>
#include <cstdio>
#include "DirectTextureDescriptors.hpp"
#include "DpuFlip.h"

namespace tex = piano::a830::tex;
using namespace pianodpu::flip;

int main()
{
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
