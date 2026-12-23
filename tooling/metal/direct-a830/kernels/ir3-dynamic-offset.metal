// SPDX-License-Identifier: MIT
// The shape of MPS's cnnConvWinograd kernels (Vision classification): samples and a gather whose
// texel offsets are computed at run time. Three dynamic accesses take more than the translator's
// 512 offset arms (16 x 16 per two-lane offset), so this function compiles only through the
// dynamic Offset operand (shaderImageGatherExtended + maintenance8). The last sample keeps a
// constant offset as the control.
#include <metal_stdlib>
using namespace metal;

kernel void dynamic_offset(texture2d<float> source [[texture(0)]],
                           sampler filter [[sampler(0)]],
                           device float4* output [[buffer(0)]],
                           constant int4* offsets [[buffer(1)]],
                           uint i [[thread_position_in_grid]])
{
    const float2 uv = (float2(i & 15, i >> 4) + 0.5f) * 0.0625f;
    const int4 o = offsets[i & 7];
    output[4 * i + 0] = source.gather(filter, uv, o.xy);
    output[4 * i + 1] = source.sample(filter, uv, level(0), o.zw);
    output[4 * i + 2] = source.sample(filter, uv, level(0), o.yx);
    output[4 * i + 3] = source.sample(filter, uv, level(0), int2(-8, 7));
}
