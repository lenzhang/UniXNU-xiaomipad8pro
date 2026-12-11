// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void parallel_reduce(device const float* values [[buffer(0)]],
                             device float* out [[buffer(1)]],
                             uint group [[threadgroup_position_in_grid]],
                             uint lane [[thread_index_in_threadgroup]])
{
    threadgroup float tile[64];
    tile[lane] = values[group * 64 + lane];
    for (uint stride = 32; stride; stride >>= 1) {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (lane < stride)
            tile[lane] += tile[lane + stride];
    }
    if (lane == 0)
        out[group] = tile[0];
}
