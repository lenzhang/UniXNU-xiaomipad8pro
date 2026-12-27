// SPDX-License-Identifier: MIT
// Compile the same source to the scalar-stride and vector-stride AIR forms.
#include <metal_stdlib>
using namespace metal;

kernel void transpose_tile(const device half *x [[buffer(0)]], device half *out [[buffer(1)]]) {
    // The header is in unused padding before the first row of the tile.
    const ushort stride = as_type<ushort>(x[2]);
    const ushort ox = as_type<ushort>(x[3]);
    simdgroup_half8x8 block;
    simdgroup_load(block, x, stride, ulong2(ox, 1), x[0] < 0);
    simdgroup_store(block, out, 11, ulong2(1, 3), x[1] < 0);
    // Same declaration, constant flag. Expose the load separately.
    simdgroup_store(block, out + 128, 8);
}
