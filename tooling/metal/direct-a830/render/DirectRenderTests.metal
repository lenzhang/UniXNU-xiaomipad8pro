// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

constant float vertexShift [[function_constant(0)]];
constant float exposure [[function_constant(2)]];

struct Vertex {
    float4 position [[attribute(0)]];
    float2 uv [[attribute(3)]];
};

struct Varying {
    float4 position [[position]];
    float2 uv [[user(uv), center_perspective]];
};

vertex Varying quad_vs(Vertex in [[stage_in]], constant float4 &offset [[buffer(1)]]) {
    return {in.position + offset, in.uv};
}

vertex Varying special_vs(Vertex in [[stage_in]]) {
    return {in.position + float4(vertexShift, 0, 0, 0), in.uv};
}

fragment float4 textured_fs(Varying in [[stage_in]], texture2d<float> texture [[texture(0)]],
                            sampler filtering [[sampler(0)]], constant float4 &tint [[buffer(4)]]) {
    return texture.sample(filtering, in.uv) * tint;
}

fragment float4 hdr_fs(Varying in [[stage_in]]) {
    return float4(2.0f, in.uv, 1);
}

fragment float4 special_fs(Varying in [[stage_in]]) {
    return float4(exposure, in.uv, 1);
}

vertex Varying mesh_vs(Vertex in [[stage_in]], uint instance [[instance_id]],
                       uint index [[vertex_id]]) {
    float4 offset = float4(float(instance) * .02f, float(index & 1) * .03f, 0, 0);
    return {in.position + offset, in.uv};
}

fragment float4 flat_fs(Varying in [[stage_in]]) {
    return float4(in.uv, .25f, 1);
}

fragment float4 msaa_fs(Varying in [[stage_in]], uint sample [[sample_id]]) {
    return float4(float(sample) / 3, in.uv, 1);
}

struct Mrt {
    float4 first [[color(0)]];
    float4 second [[color(1)]];
};

fragment Mrt mrt_fs(Varying in [[stage_in]]) {
    return {float4(.2f, .4f, .6f, 1), float4(in.uv, .1f, .5f)};
}

vertex Varying bases_vs(Vertex in [[stage_in]], uint baseVertex [[base_vertex]],
                        uint baseInstance [[base_instance]]) {
    return {in.position + float4(float(baseVertex) * .01f, float(baseInstance) * .02f, 0, 0), in.uv};
}

fragment float4 texel_buffer_fs(Varying in [[stage_in]], texture_buffer<float> lookup [[texture(2)]]) {
    return lookup.read(uint(in.uv.x * 3.0f));
}

// Distinct immediate pools keep each stage below the individual limit while
// their untrimmed sum crosses the Gen8 graphics constant budget.
inline float immediate_chain(float x, float y) {
#define STEP(i) x = fma(x, float(i) + .12345f, y);
#define FOUR(i) STEP(i) STEP(i + 1) STEP(i + 2) STEP(i + 3)
#define BLOCK(i) FOUR(i) FOUR(i + 4) FOUR(i + 8) FOUR(i + 12)
#define LINE(i) BLOCK(i) BLOCK(i + 16) BLOCK(i + 32) BLOCK(i + 48)
#define PAGE(i) LINE(i) LINE(i + 64) LINE(i + 128) LINE(i + 192)
    PAGE(0) PAGE(256) PAGE(512) PAGE(768) BLOCK(1024) BLOCK(1040)
    return x;
}

vertex Varying budget_vs(Vertex in [[stage_in]]) {
    return {in.position, float2(immediate_chain(in.uv.x, in.uv.y), in.uv.y)};
}

fragment float4 budget_fs(Varying in [[stage_in]]) {
    return float4(immediate_chain(in.uv.x, in.uv.y), in.uv, 1);
}

// Quarter-texel steps include every center and all 2x2 bilinear neighborhoods.
vertex float4 xr_vs(uint id [[vertex_id]]) {
    return float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
}

fragment float4 xr_fs(float4 position [[position]], texture2d<float> image [[texture(3)]],
                      sampler filtering [[sampler(1)]]) {
    float2 uv = ((position.xy - 0.5f) * 0.25f + 0.5f) / 32.0f;
    return image.sample(filtering, uv);
}

vertex Varying xr_displace_vs(Vertex in [[stage_in]], texture2d<float> src [[texture(3)]],
                              sampler filtering [[sampler(1)]]) {
    float4 color = src.sample(filtering, in.uv, level(0.0f));
    return {in.position + float4(0, 0, color.r * 0.01f, 0), color.ga};
}

fragment float4 xr_pair_fs(Varying in [[stage_in]], texture2d<float> a [[texture(3)]],
                           texture2d<float> b [[texture(15)]], sampler filtering [[sampler(1)]]) {
    return a.sample(filtering, in.uv) + b.sample(filtering, in.uv) * 0.25f;
}

kernel void xr_compute(texture2d<float> src [[texture(0)]], device float4* out [[buffer(0)]]) {
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    out[0] = src.sample(linear, float2(0.5f), level(0.0f));
}

using Tone = float(float);
[[visible]] float toneDouble(float value) { return value * 2.0f; }
[[visible]] float toneSquare(float value) { return value * value; }
fragment float4 table_fs(Varying in [[stage_in]], visible_function_table<Tone> table [[buffer(4)]]) {
    return float4(table[0](in.uv.x), in.uv.y, 0.0f, 1.0f);
}
