// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void gather_offset(texture2d<float> source [[texture(0)]],
                          sampler filter [[sampler(0)]],
                          device float4* output [[buffer(0)]],
                          uint i [[thread_position_in_grid]])
{
    const float2 uv = float2(i) * 0.00390625f;
    output[i] = source.gather(filter, uv, int2(-8, 7));
}
