// SPDX-License-Identifier: MIT
// Scanout kernels of the direct presenter (Phase 3b: WindowServer IOSurface zero-copy presentation, without Vulkan).
// A frame is imported without a copy (its pages pinned, mapped into the GPU's context), and one compute kernel stores the scanout's
// rows: a compositor BGRA frame with its alpha made opaque (direct_scanout_opaque_bgra8), a half-float frame converted through the
// display driver's own table of 8-bit codes (direct_scanout_rgba16f_to_bgrx8). No CPU touches a pixel.
//
// Buffer-only, like the direct compute ABI (PianoA830): every argument is a device buffer or the one uniform struct in buffer(3), no
// textures, samplers, threadgroup memory or imageblocks. The slots are the legacy scanout kernels' (scanout_convert.ll): 0 source,
// 1 scanout, 2 the half codes, 3 the words of the frame. The kernels read and write 32-bit words only, so a row pitch that is a
// multiple of 4 bytes is enough and the 64-bit physical loads of the translated AIR stay 32-bit accesses on the GPU.
//
// Shape: one thread is one pixel and no kernel depends on its threadgroup, so the pipeline's fixed threadgroup is chosen by the planner
// (DirectScanoutPlanner.hpp: 64x1x1, one wave of 64 lanes covering 256 consecutive bytes of a row, or 16x4x1 for narrow rows). Consecutive
// lanes read and write consecutive words: every access of a wave is one contiguous run.
#include <metal_stdlib>
using namespace metal;

// The words of one frame (buffer(3)): the legacy kernels' `constant uint4 &p`, with the pitches in bytes.
struct DirectScanoutParams {
    uint width;            // pixels a row of the frame, the same as the scanout's
    uint height;           // rows
    uint src_stride_bytes; // bytes a source row, a multiple of 4, at least width * 4 (opaque) or width * 8 (half float)
    uint dst_stride_bytes; // bytes a scanout row, a multiple of 4, at least width * 4
};

// A BGRA8 frame ('BGRA', or '&BGA' whose plane 0 holds linear BGRA8 pixels) copied to the scanout's BGRX8 rows with alpha 0xff.
// The display fetches the scanout with its per-pixel alpha (SSPP SRC_FORMAT 0x237ff, bit 8: alpha enable) and blends it over its own
// background; the compositor's framebuffer alpha is not opacity, so a frame copied as it is showed translucent tinted blocks wherever
// the alpha was below 1 (around Liquid Glass, i23c80d087). The bytes after each row (the pitch's padding) are never written.
kernel void direct_scanout_opaque_bgra8(
    device const uint* source [[buffer(0)]],
    device uint* scanout [[buffer(1)]],
    constant DirectScanoutParams& p [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;
    // 64-bit arithmetic: no product of a row index and a pitch can wrap.
    const size_t row = size_t(gid.y);
    const size_t at = size_t(gid.x);
    const uint pixel = source[row * size_t(p.src_stride_bytes >> 2) + at];
    scanout[row * size_t(p.dst_stride_bytes >> 2) + at] = pixel | 0xff000000u;
}

// An RGBA 16F frame ('RGhA', IEEE-754 binary16, red in the low half) converted to the scanout's BGRX8 rows. Each half's 16-bit pattern
// indexes the table of the 8-bit code of every pattern (buffer(2), 65536 words, built by the planner from the display driver's table:
// linear light encoded to sRGB, or values already sRGB-encoded), so the bytes are exactly what the display driver's CPU path stores:
// negatives (the sign bit, so -0.0 too) and NaNs 0, +infinity 255, the rest by the table's thresholds (round to nearest).
// The frame's alpha half is not read as a colour: the scanout pixel is opaque.
kernel void direct_scanout_rgba16f_to_bgrx8(
    device const uint* source [[buffer(0)]],
    device uint* scanout [[buffer(1)]],
    device const uint* codes [[buffer(2)]],
    constant DirectScanoutParams& p [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;
    const size_t row = size_t(gid.y);
    const size_t pixel = size_t(gid.x) * 2u;   // two words a pixel: red | green << 16, blue | alpha << 16
    const uint rg = source[row * size_t(p.src_stride_bytes >> 2) + pixel];
    const uint ba = source[row * size_t(p.src_stride_bytes >> 2) + pixel + 1u];
    const uint bgrx = (codes[rg & 0xffffu] << 16u) | (codes[rg >> 16u] << 8u) | codes[ba & 0xffffu];
    scanout[row * size_t(p.dst_stride_bytes >> 2) + size_t(gid.x)] = bgrx | 0xff000000u;
}
