// SPDX-License-Identifier: MIT
// The three known-positive rows of the GPU profile (tooling/metal/direct-a830/render/DirectPerfProfile.hpp).
#include <metal_stdlib>
using namespace metal;

struct Out {
    float4 position [[position]];
    float2 uv;
};

// One full-screen triangle per instance.
vertex Out perfrows_vs(uint vid [[vertex_id]])
{
    const float2 p = float2((vid << 1) & 2, vid & 2);
    return {float4(p * 2.0 - 1.0, 0.0, 1.0), p};
}

// Fill-bound: a constant half-transparent colour, blended 16 times over a large target (RB/RAS work per pixel,
// almost no shading or texturing).
fragment float4 perfrows_fill_fs(Out in [[stage_in]])
{
    return float4(0.25, 0.5, 0.75, 0.5);
}

// Texture-heavy: 24 bilinear taps close together (cache-friendly), so the filter throughput of TP is the limit.
fragment float4 perfrows_tex_fs(Out in [[stage_in]], texture2d<float> image [[texture(0)]],
                                sampler s [[sampler(0)]])
{
    float4 sum = 0.0;
    for (int i = 0; i < 24; ++i)
        sum += image.sample(s, in.uv + float2(i % 5, i / 5) * (1.0 / 2048.0));
    return sum * (1.0 / 24.0);
}

// ALU-heavy: a long chain of full-precision FMAs that cannot fold (it starts from the pixel position).
fragment float4 perfrows_alu_fs(Out in [[stage_in]], constant uint& iterations [[buffer(0)]])
{
    float a = in.position.x * 1e-3, b = in.position.y * 1e-3, c = 0.5;
    for (uint i = 0; i < iterations; ++i) {
        a = fma(a, 0.9999, b);
        b = fma(b, 0.9998, c);
        c = fma(c, 0.9997, a);
    }
    return float4(fract(a), fract(b), fract(c), 1.0);
}
