// SPDX-License-Identifier: MIT
// A fragment function that gives the stencil reference: alone, beside a depth and a color, and of a pixel it may drop.
#include <metal_stdlib>
using namespace metal;

struct Alone { uint stencil [[stencil]]; };
fragment Alone alone(float4 position [[position]]) { return {uint(position.x) & 7}; }

struct All {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
    uint stencil [[stencil]];
};
fragment All beside(float4 position [[position]], constant uint &reference [[buffer(0)]]) {
    return {position / 64, position.x / 64, reference};
}
fragment All dropped(float4 position [[position]], constant uint &reference [[buffer(0)]]) {
    if (uint(position.y) & 1) discard_fragment();
    return {position / 64, position.x / 64, reference + uint(position.x)};
}
