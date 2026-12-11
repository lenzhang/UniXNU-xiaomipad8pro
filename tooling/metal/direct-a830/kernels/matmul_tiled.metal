// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void matmul_tiled(device const float* a [[buffer(0)]],
                         device const float* b [[buffer(1)]],
                         device float* out [[buffer(2)]],
                         uint2 group [[threadgroup_position_in_grid]],
                         uint2 lane [[thread_position_in_threadgroup]])
{
    // Each 8x8 group produces an 8x8 output tile of a 512x512 product.
    // Its A and B tiles each occupy 16 KiB of threadgroup memory.
    threadgroup float tiles[8192];
    uint x = 8 * group.x + lane.x;
    uint y = 8 * group.y + lane.y;
    for (uint i = 0; i < 64; ++i) {
        uint ak = i * 8 + lane.x;
        uint bk = i * 8 + lane.y;
        tiles[lane.y * 512 + ak] = a[y * 512 + ak];
        tiles[4096 + bk * 8 + lane.x] = b[bk * 512 + x];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float sum = 0.0f;
    for (uint k = 0; k < 512; ++k)
        sum = fma(tiles[lane.y * 512 + k], tiles[4096 + k * 8 + lane.x], sum);
    out[y * 512 + x] = sum;
}
