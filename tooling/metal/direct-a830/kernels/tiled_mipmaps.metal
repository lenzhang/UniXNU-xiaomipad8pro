// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// Both views select a single level and slice. Hardware handles the tile
// layout (including the transition to the linear tail) and sRGB sampling.
kernel void tiled_mipmaps(texture2d<float, access::sample> src [[texture(0)]],
                          texture2d<float, access::write> dst [[texture(1)]],
                          constant uint& encoding [[buffer(0)]],
                          uint2 xy [[thread_position_in_grid]])
{
    uint2 extent(dst.get_width(), dst.get_height());
    if (any(xy >= extent))
        return;
    constexpr sampler linearEdge(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(xy) + 0.5f) / float2(extent);
    float4 c = src.sample(linearEdge, uv, level(0.0f));
    if (encoding == 1) {
        // Storage uses the matching UNORM view. Alpha is already linear.
        float3 x = saturate(c.rgb);
        c.rgb = select(1.055f * pow(x, float3(1.0f / 2.4f)) - 0.055f,
                       12.92f * x, x <= 0.0031308f);
    } else if (encoding == 2) {
        // XR is affine. Canonicalize the high ten bits of each UNORM16 lane.
        c = floor(c * (65535.0f / 64.0f) + 0.5f) * (64.0f / 65535.0f);
    } else if (encoding == 3) {
        c.a = 0.0f;
    }
    dst.write(c, xy);
}
