// SPDX-License-Identifier: MIT
// Every argument shape the binding contract has to describe once: arrays, overlapping access, constants that
// gate arguments, nested argument buffers, linked functions and function tables.
#include <metal_stdlib>
using namespace metal;

constant bool gateColor [[function_constant(0)]];
constant bool gateWrite [[function_constant(1)]];

struct Leaf {
    texture2d<float> image [[id(0)]];
    device float* out [[id(1)]];
};
struct Scene {
    array<texture2d<float>, 3> layers [[id(0)]];
    constant Leaf* leaf [[id(4)]];
    float4 tint [[id(6)]];
    array<float2, 4> offsets [[id(8)]];
    packed_float3 packed [[id(14)]];
};
struct Plain {
    float4x4 transform;
    struct { half3 a; uint b; } inner[2];
    packed_float3 tail;
};

kernel void array_of_textures(array<texture2d<float>, 3> in [[texture(1)]],
                              array<texture2d<float, access::write>, 2> out [[texture(5)]],
                              device float4* sum [[buffer(0)]], constant Plain& plain [[buffer(7)]],
                              uint2 id [[thread_position_in_grid]])
{
    float4 c = in[0].read(id) + in[1].read(id) + in[2].read(id);
    out[0].write(c, id);
    out[1].write(c * plain.transform, id);
    sum[id.x] = c + plain.inner[1].b;
}

// The same slots read through one argument and written through another.
kernel void overlapping(texture2d<float> in [[texture(0)]],
                        texture2d<float, access::read_write> both [[texture(1)]],
                        const device uint* reads [[buffer(0)]], device uint* writes [[buffer(1)]],
                        uint2 id [[thread_position_in_grid]])
{
    both.write(in.read(id) + both.read(id), id);
    writes[id.x] = reads[id.x];
}

kernel void two_constants(texture2d<float> in [[texture(0)]],
                          texture2d<float> color [[texture(1), function_constant(gateColor)]],
                          texture2d<float, access::write> out [[texture(2), function_constant(gateWrite)]],
                          constant Scene& scene [[buffer(2), function_constant(gateColor)]],
                          device float4* result [[buffer(0)]], uint2 id [[thread_position_in_grid]])
{
    float4 c = in.read(id);
    if (gateColor)
        c += color.read(id) + scene.layers[1].read(id) + scene.leaf->image.read(id) + scene.tint;
    if (gateWrite)
        out.write(c, id);
    result[0] = c;
}

[[user_annotation("reads a scene")]] kernel void nested(constant Scene& scene [[buffer(3)]], device float4* result [[buffer(0)]],
                   uint2 id [[thread_position_in_grid]])
{
    result[id.x] = scene.layers[0].read(id) + scene.layers[2].read(id) + scene.leaf->image.read(id) +
                   scene.offsets[id.x & 3].xyxy + float4(float3(scene.packed), 1);
    scene.leaf->out[0] = 1;
}

[[visible]] float4 shade(float4 color, float2 at);   // linked.metal
[[visible]] float half_of(float x) { return x * 0.5f; }

kernel void linked(texture2d<float> in [[texture(0)]], constant Scene& scene [[buffer(1)]],
                   constant Scene& gated [[buffer(2), function_constant(gateColor)]],
                   device float4* result [[buffer(0)]], uint2 id [[thread_position_in_grid]])
{
    float4 c = shade(in.read(id) + scene.layers[0].read(id), float2(id));
    if (gateColor)
        c += gated.layers[2].read(id);
    result[id.x] = c;
}

kernel void tabled(visible_function_table<float(float)> table [[buffer(1)]],
                   texture2d<float> gated [[texture(0), function_constant(gateColor)]],
                   constant Scene& scene [[buffer(2), function_constant(gateColor)]],
                   device float* result [[buffer(0)]], uint id [[thread_position_in_grid]])
{
    float v = table[id & 1](float(id));
    if (gateColor)
        v += gated.read(uint2(id)).x + scene.layers[1].read(uint2(id)).x;
    result[id] = v;
}

struct VertexIn {
    float3 position [[attribute(0)]];
    float2 uv [[attribute(2), function_constant(gateColor)]];
    float4 unread [[attribute(4)]];
};
struct Varyings { float4 position [[position]]; float2 uv; };
vertex Varyings draw_v(VertexIn in [[stage_in]], constant Plain& plain [[buffer(4)]])
{
    return {plain.transform * float4(in.position, 1), gateColor ? in.uv : float2(0)};
}
fragment float4 draw_f(Varyings in [[stage_in]], constant Scene& scene [[buffer(0)]],
                       array<texture2d<float>, 2> extra [[texture(2)]], sampler s [[sampler(0)]])
{
    return extra[1].sample(s, in.uv) + scene.layers[2].sample(s, in.uv);
}

[[stitchable]] float4 stitched(float4 color, constant float2& at, texture2d<float> image, sampler s, half amount)
{
    return color + image.sample(s, at) * float(amount);
}
