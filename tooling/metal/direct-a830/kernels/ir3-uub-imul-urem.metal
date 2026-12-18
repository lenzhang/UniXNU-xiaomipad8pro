// SPDX-License-Identifier: MIT
// Upstream Mesa acdc92ace4fe (MR !46098): nir_unsigned_upper_bound for
// nir_op_imul with a constant must not clamp overflowing products to
// (max / const_val) * const_val.
//
// In pitchsweep's eval_fmt, t = h_prev * 0x297A2D39u, h = t ^ (t >> 15),
// and the BGRA8/RGBA8 alpha channel evaluates 1u + ((h >> 24) % 254u).
// Apple's Metal compiler collapses (t ^ (t >> 15)) >> 24 to t >> 24 and
// lowers ((t >> 24) % 254u) to:
//   q = (t > 0xFDFFFFFFu)
//   r = ((q ? ((t >> 24) + 2u) : (t >> 24)) & 0xFFu) + 1u
// Without acdc92ace4fe, nir_unsigned_upper_bound(t) yields
// (0xFFFFFFFFu / 0x297A2D39u) * 0x297A2D39u = 0xF8DD0F56u < 0xFDFFFFFFu,
// so nir_opt_uub folds (t > 0xFDFFFFFFu) to false and drops the select and
// (& 0xFFu), leaving 1u + (t >> 24) (254 -> 255, 255 -> 256 instead of 1, 2).
#include <metal_stdlib>
using namespace metal;

kernel void uub_imul_urem(device const uint* src [[buffer(0)]],
                          device uint* dst [[buffer(1)]],
                          uint tid [[thread_position_in_grid]])
{
    uint t = src[tid] * 0x297A2D39u;
    uint h = t ^ (t >> 15);
    dst[tid] = 1u + ((h >> 24) % 254u);
}
