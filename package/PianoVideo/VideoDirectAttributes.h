// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Direct output (VideoDirect.h): the pixel buffer attributes that make CoreVideo allocate the VPU's linear layout. No
// dependencies: the VideoToolbox endpoint and its host tests include it alone.
// Checked against CoreVideo on a Mac (27.2.1; the same call reproduces the tablet's 27.3 layout for today's attributes):
//   3840x2160 x420, BytesPerRowAlignment 256, PlaneAlignment 4096, ExtendedPixelsBottom 16
//     -> plane 0 at 4096, 7680 bytes a row; plane 1 at 4096 + 7680 x 2176; allocation 25073536
//   today (64 / 256 / none) -> plane 0 at 512, plane 1 at 512 + 7680 x 2160: not the VPU's layout, copied.
//   854x480 420v (coded 864x480), 128 / 4096 -> plane 0 at 4096, allocation 651008 = 4096 + 645120 + 1792: the RAW buffer
//     (647168) ends 256 bytes later. IOSurfaceAllocSize 651264 is taken as it is, 647168 is not (CoreVideo takes the larger
//     of the key and its own size).
// The coded-size extensions and the use of IOSurfaceAllocSize are adapted from yzddmr6/onepluspad-2pro-macos c5dee36f
// drivers/soc/video/VideoZeroCopy.h (BSD-2-Clause-Patent; UPSTREAM). Different here: the size includes plane 0's offset, and
// it is only asked for when the picture ends inside a page.
#pragma once
#include <stdint.h>

namespace pianovideo
{
namespace session
{
struct DirectAttributes {
  uint32_t bytesPerRowAlignment = 0, planeAlignment = 0, extendedPixelsBottom = 0, extendedPixelsRight = 0;
  // IOSurfaceAllocSize: plane 0's offset and the whole RAW buffer. 0 when the picture fills its last 4 KiB page: CoreVideo's
  // own size is enough, and a client's own IOSurfaceAllocSize must not meet a different one (CoreVideo refuses the pair).
  uint32_t allocationBytes = 0;
};
// The pixel buffer attributes that make CoreVideo allocate the VPU's layout (VideoGeometry.h: the coded size's stride and
// scanlines) for an active width x height picture. The coded size is never below the active one.
inline DirectAttributes directAttributes(uint32_t width, uint32_t height, uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
{
  DirectAttributes a;
  const uint32_t sampleBytes = depth == 10 ? 2 : 1, rowAlignment = depth == 10 ? 256 : 128;
  const auto stride = [=](uint32_t samples) { return (samples * sampleBytes + rowAlignment - 1) & ~(rowAlignment - 1); };
  const uint32_t scanlines = (codedHeight + 31) & ~31u;
  const uint32_t picture = stride(codedWidth) * (scanlines + scanlines / 2);
  a.bytesPerRowAlignment = rowAlignment;
  a.planeAlignment = 4096;
  a.extendedPixelsBottom = scanlines - height;
  a.extendedPixelsRight = stride(codedWidth) > stride(width) ? codedWidth - width : 0;
  a.allocationBytes = picture & 4095 ? a.planeAlignment + ((picture + 4095) & ~4095u) : 0;
  return a;
}

} // namespace session
} // namespace pianovideo
