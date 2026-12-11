// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void matmul_tiled(device const float* a [[buffer(0)]],
                         device const float* b [[buffer(1)]],
                         device float* out [[buffer(2)]],
                         constant uint& side [[buffer(3)]],
                         uint2 group [[threadgroup_position_in_grid]],
                         uint2 lane [[thread_position_in_threadgroup]])
{
    // Each 8x8 group produces an 8x8 output tile. Two 8x512 tiles occupy 32 KiB.
    threadgroup float left[8][512];
    threadgroup float right[512][8];
    uint x = 8 * group.x + lane.x;
    uint y = 8 * group.y + lane.y;
    float sum = 0.0f;
    for (uint base = 0; base < side; base += 512) {
        uint width = min(512u, side - base);
        for (uint k = lane.x; k < width; k += 8)
            left[lane.y][k] = y < side ? a[y * side + base + k] : 0.0f;
        for (uint k = lane.y; k < width; k += 8)
            right[k][lane.x] = x < side ? b[(base + k) * side + x] : 0.0f;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint k = 0; k < width; ++k)
            sum = fma(left[lane.y][k], right[k][lane.x], sum);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (x < side && y < side)
        out[y * side + x] = sum;
}
