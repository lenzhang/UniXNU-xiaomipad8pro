// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

vertex float4 vertices(device const float2* positions [[buffer(0)]],
                       uint index [[vertex_id]])
{
    return float4(positions[index], 0, 1);
}

fragment float4 red()
{
    return float4(1, 0, 0, 1);
}
