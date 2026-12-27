// SPDX-License-Identifier: MIT
// Atomic functions of 32-bit integer textures, and derivatives in a kernel.
#include <metal_stdlib>
using namespace metal;

kernel void add(texture2d<uint, access::read_write> t [[texture(0)]], uint2 at [[thread_position_in_grid]]) {
    t.atomic_fetch_add(at, uint4(1));
}
kernel void least(texture2d_array<int, access::read_write> t [[texture(0)]], device int *out [[buffer(0)]],
                  uint2 at [[thread_position_in_grid]]) {
    out[at.x] = t.atomic_fetch_min(at, 1, int4(at.y)).x;
}
kernel void join(texture3d<uint, access::read_write> t [[texture(0)]], uint3 at [[thread_position_in_grid]]) {
    t.atomic_fetch_or(at, uint4(1u << at.x));
}
kernel void swap(texture_buffer<uint, access::read_write> t [[texture(0)]], device uint *out [[buffer(0)]],
                 uint at [[thread_position_in_grid]]) {
    out[at] = t.atomic_exchange(at, uint4(at)).x;
}
// machine.c's recipe in README.md makes these dfdx and dfdy, which the Metal compiler takes in no kernel.
kernel void slope(device const float *in [[buffer(0)]], device float2 *out [[buffer(1)]],
                  uint at [[thread_position_in_grid]]) {
    out[at] = float2(fabs(in[at]), rint(in[at]));
}
