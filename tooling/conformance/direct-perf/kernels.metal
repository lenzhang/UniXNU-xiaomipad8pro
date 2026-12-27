// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/bench/metal/Benchmark.mm
// Copyright (c) 2026 yzddmr6 and contributors. Piano additions: `mark` in seededKernel, the exact answer of `seeded`, `turns`.
#include <metal_stdlib>
using namespace metal;

constant uint seed [[function_constant(0)]];

kernel void touch(device uint *words [[buffer(0)]], uint at [[thread_position_in_grid]]) { words[at] += 1; }

kernel void arithmetic(device uint *words [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    uint value = at;
    for (uint i = 0; i < 4096; i++) value = value * 1664525 + 1013904223;
    words[at] = value;
}

// The same arithmetic with a length that the program chooses.
kernel void turns(device uint *words [[buffer(0)]], constant uint &count [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    uint value = at;
    for (uint i = 0; i < count; i++) value = value * 1664525 + 1013904223;
    words[at] = value;
}

// `mark` names the variant that ran: a pipeline taken from a cache under the wrong key answers with another seed.
kernel void seededKernel(device float4 *values [[buffer(0)]], device uint *mark [[buffer(1)]], texture2d<float> image [[texture(0)]],
                         uint at [[thread_position_in_grid]]) {
    float4 sum = values[at];
    for (uint i = 0; i < 16; i++) {
        sum = fma(sum, float4(seed & 255, 1, 2, 3), image.read(uint2(at + i, seed >> 20)));
        if (sum.x > float(i)) sum.yz = sin(sum.xy) + exp2(sum.wz);
    }
    values[at] = sum;
    mark[at] = seed ^ at;
}

struct Varyings {
    float4 position [[position]];
    float2 place;
};
vertex Varyings sheet(uint id [[vertex_id]]) {
    float2 corner = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0);
    return {float4(corner.x * 2 - 1, 1 - corner.y * 2, 0, 1), corner};
}
constexpr sampler smooth(filter::linear, address::clamp_to_edge);
// On a white image the answer is the seed's low 16 bits.
fragment float4 seeded(Varyings in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    return image.sample(smooth, in.place + float2(float(seed & 1023) / 1024)) * float(seed & 0xffff);
}
