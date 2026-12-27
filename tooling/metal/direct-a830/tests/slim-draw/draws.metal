// SPDX-License-Identifier: MIT
// The shaders of scenes.hpp.
#include <metal_stdlib>
using namespace metal;

struct Corner {
    float4 position;
    float4 value;
};

struct Plain {
    float4 position [[position]];
    float4 value [[flat]];
};
vertex Plain corner_vs(uint id [[vertex_id]], uint instance [[instance_id]], constant Corner *corners [[buffer(0)]]) {
    float4 position = corners[id].position;
    position.x += 0.5 * float(instance) * position.w;
    return {position, corners[id].value};
}
fragment float4 flat_fs(Plain in [[stage_in]]) { return in.value; }

struct Infinite {
    float4 position [[position]];
    float positive;
    float negative;
    float level [[flat]];
    float one;
};
vertex Infinite infinite_vs(uint id [[vertex_id]], constant Corner *corners [[buffer(0)]]) {
    return {corners[id].position, corners[id].value.x, corners[id].value.y, corners[id].value.x, 1};
}
// Both differ from point to point: the compiler hands a varying that does not on as a flat one.
[[patch(triangle, 3)]] vertex Infinite infinite_patch_vs(float3 place [[position_in_patch]], constant Corner *corners [[buffer(0)]]) {
    return {float4(place, 1), corners[0].value.x + place.x, corners[0].value.y - place.x, corners[0].value.x, place.y};
}
fragment float4 infinite_fs(Infinite in [[stage_in]]) { return float4(in.positive, in.negative, in.level, in.one); }

// Apple's GPU leaves the weights undivided in a function that interpolates nothing else.
struct Lit {
    float4 position [[position]];
    float one;
};
vertex Lit lit_vs(uint id [[vertex_id]], constant Corner *corners [[buffer(0)]]) { return {corners[id].position, 1}; }
fragment float4 weights_fs(Lit in [[stage_in]], float3 weights [[barycentric_coord]], uint primitive [[primitive_id]]) {
    return float4(weights, float(primitive) * in.one);
}
struct Shares {
    float4 position [[position]];
    float4 share [[sample_perspective]];
};
vertex Shares shares_vs(uint id [[vertex_id]], constant Corner *corners [[buffer(0)]]) { return {corners[id].position, corners[id].value}; }
fragment float4 shares_fs(Shares in [[stage_in]]) { return in.share; }
struct LitSample {
    float4 position [[position]];
    float one [[sample_perspective]];
};
fragment float4 sample_weights_fs(LitSample in [[stage_in]], float3 weights [[barycentric_coord, sample_perspective]]) {
    return float4(weights, in.one);
}

fragment float4 sample_id_fs(Plain in [[stage_in]], uint id [[sample_id]]) { return float4(id & 1, id >> 1 & 1, id == 3, 1); }

struct Modes {
    float4 position [[position]];
    float perspective;
    float screen [[center_no_perspective]];
    float first [[flat]];
};
vertex Modes modes_vs(uint id [[vertex_id]], constant Corner *corners [[buffer(0)]]) {
    return {corners[id].position, corners[id].value.x, corners[id].value.x, corners[id].value.x};
}
fragment float4 modes_fs(Modes in [[stage_in]]) { return float4(in.perspective, in.screen, in.first, in.position.w); }

struct Masked {
    float4 color [[color(0)]];
    uint mask [[sample_mask]];
};
fragment Masked mask_fs(Plain in [[stage_in]]) { return {in.value, 5}; }

fragment float4 discard_fs(Plain in [[stage_in]]) {
    if (in.position.x < 16)
        discard_fragment();
    return in.value;
}
[[early_fragment_tests]] fragment float4 early_discard_fs(Plain in [[stage_in]]) {
    if (in.position.x < 16)
        discard_fragment();
    return in.value;
}

struct Deep {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
};
fragment Deep depth_fs(Plain in [[stage_in]]) { return {in.value, in.position.x < 16 ? 0.125 : 0.875}; }

vertex void store_vs(uint id [[vertex_id]], uint instance [[instance_id]], device uint *stored [[buffer(1)]]) {
    stored[id + 16 * instance] = 2 * id + 1 + 100 * instance;
}
fragment void store_fs(Lit in [[stage_in]], device uint *stored [[buffer(1)]]) {
    uint2 at = uint2(in.position.xy);
    stored[at.y * 32 + at.x] = 1 + at.x + 100 * at.y;
}
