// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// Separate scalar reads, as MLX's quantized matvec emits them. The runtime
// element offset makes every ragged tail and 32-bit wrap a model input.
kernel void adjacent_halves(const device ushort *from [[buffer(0)]],
                            device uint2 *to [[buffer(1)]],
                            constant uint &first [[buffer(2)]],
                            uint lane [[thread_position_in_grid]]) {
    const uint at = first + 4 * lane;
    const uint lo = from[at];
    const uint hi = from[at + 1];
    to[lane] = uint2(lo, hi);
}

kernel void separated_halves(const device ushort *from [[buffer(0)]],
                             device uint2 *to [[buffer(1)]],
                             constant uint &first [[buffer(2)]],
                             uint lane [[thread_position_in_grid]]) {
    const uint at = first + 4 * lane;
    const uint lo = from[at];
    const uint hi = from[at + 2];
    to[lane] = uint2(lo, hi);
}
