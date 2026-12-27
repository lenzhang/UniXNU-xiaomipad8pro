// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. See full-cursor-1227/.
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/display/NativeGopDisplay/GopCompose.h
#pragma once
#include <stdint.h>

namespace gopcompose {
// Straight-alpha 'BGRA' pixel (0xAARRGGBB, what WindowServer Layer 1 cursor surfaces hold) over an opaque panel pixel:
// each channel (src * alpha + dst * (255 - alpha)) / 255, matching DpuCursor DRM_MODE_BLEND_COVERAGE.
inline uint32_t blendOver(uint32_t dst, uint32_t src)
{
  const uint32_t alpha = src >> 24;
  if (alpha == 255) return src;
  if (!alpha) return dst;
  const uint32_t inverse = 255 - alpha;
  uint32_t out = 0xff000000u;
  for (unsigned shift = 0; shift < 24; shift += 8) {
    const uint32_t t = (src >> shift & 255) * alpha + (dst >> shift & 255) * inverse + 128;
    out |= ((t + (t >> 8)) >> 8) << shift;
  }
  return out;
}
} // namespace gopcompose
