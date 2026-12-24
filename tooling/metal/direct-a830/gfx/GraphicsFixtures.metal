/* SPDX-License-Identifier: MIT */
#include <metal_stdlib>
using namespace metal;

struct QuadIn {
    float2 xy [[attribute(0)]];
    float2 uv [[attribute(15)]];
};
struct Quad {
    float4 position [[position]];
    float2 uv [[user(uv), center_perspective]];
    float alpha [[user(alpha), centroid_perspective]];
};
vertex Quad quad_vs(QuadIn in [[stage_in]]) {
    return {float4(in.xy, 0.5, 1), in.uv, in.uv.x};
}
fragment float4 quad_fs(Quad in [[stage_in]], texture2d<float> y [[texture(0)]],
                        texture2d<float> cbcr [[texture(15)]], sampler plane [[sampler(15)]],
                        constant float4x4 &matrix [[buffer(30)]]) {
    float4 yc = float4(y.sample(plane, in.uv).r, cbcr.sample(plane, in.uv).rg, 1);
    float4 color = matrix * yc;
    return float4(color.rgb * in.alpha, in.alpha);
}

struct MeshIn {
    float3 position [[attribute(0)]];
    half4 color [[attribute(5)]];
};
struct Mesh {
    float4 position [[position]];
    half4 color [[user(color), center_perspective]];
    uint instance [[user(instance), flat]];
    float pointSize [[point_size]];
};
vertex Mesh mesh_vs(MeshIn in [[stage_in]], uint vertexIndex [[vertex_id]],
                    uint instance [[instance_id]], const device float4 *offsets [[buffer(0)]]) {
    return {float4(in.position, 1) + offsets[instance] + float(vertexIndex & 1) * .01f,
            in.color, instance, 1 + float(vertexIndex & 3)};
}
fragment half4 mesh_fs(Mesh in [[stage_in]], bool front [[front_facing]]) {
    half sign = front ? 1 : -1;
    return in.color * (sign * half(1 + (in.instance & 3)));
}

struct GBuffer {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
    float4 motion [[color(3)]];
    float4 material [[color(7)]];
    float depth [[depth(any)]];
};
fragment GBuffer gbuffer_fs(Quad in [[stage_in]]) {
    return {float4(in.uv, .1, 1), float4(in.uv.yx, .9, 1),
            float4(in.uv - .25, in.alpha, 1), float4(in.alpha, .2, .3, 1),
            in.position.z * .75f};
}
fragment float4 cutout_fs(Quad in [[stage_in]], texture2d<float> source [[texture(8)]]) {
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    float4 pixel = source.sample(s, in.uv);
    if (pixel.a < in.alpha)
        discard_fragment();
    return pixel;
}

vertex Quad transform_vs(QuadIn in [[stage_in]], constant float4x4 &matrix [[buffer(4)]],
                         uint baseVertex [[base_vertex]], uint baseInstance [[base_instance]]) {
    float4 position = matrix * float4(in.xy, 0.5, 1);
    position.xy += float2(baseVertex, baseInstance) * 0.001;
    return {position, in.uv, in.uv.x};
}
fragment float4 transform_fs(Quad in [[stage_in]], constant float4 &color [[buffer(4)]]) {
    return color * float4(in.uv, in.alpha, in.position.w);
}

// A writable-by-declaration table of device pointers, only read by this module.
// The three entries are needed three times per iteration, with atomics through
// another argument between the groups, like a particle emitter's pointer table.
struct GlobalTable {
    device float *entries[3];
};
fragment float4 global_loop_fs(Quad in [[stage_in]],
                               device GlobalTable &table [[buffer(4)]],
                               constant uint &count [[buffer(5)]],
                               device atomic_uint *stats [[buffer(6)]]) {
    device atomic_uint *dynamic_stats = reinterpret_cast<device atomic_uint *>(
        reinterpret_cast<ulong>(stats) + ulong(count & 0x80000000));
    float sum = 0;
#pragma clang loop unroll_count(1)
    for (uint i = 0; i < count; ++i) {
        float a = table.entries[0][i] + table.entries[1][i] + table.entries[2][i];
        atomic_fetch_add_explicit(dynamic_stats, 1, memory_order_relaxed);
        float b = table.entries[0][i + 1] + table.entries[1][i + 1] + table.entries[2][i + 1];
        atomic_fetch_or_explicit(dynamic_stats, 2, memory_order_relaxed);
        float c = table.entries[0][i + 2] + table.entries[1][i + 2] + table.entries[2][i + 2];
        sum += a + b + c;
    }
    return float4(sum, in.uv, in.alpha);
}

fragment float4 msaa_fs(Quad in [[stage_in]], uint sample [[sample_id]]) {
    return float4(in.uv, float(sample) / 4, in.alpha);
}

fragment float4 coverage_fs(Quad in [[stage_in]], uint coverage [[sample_mask]]) {
    return float4(in.uv, float(coverage) / 15, in.alpha);
}

fragment float4 primid_fs(Quad in [[stage_in]], uint pid [[primitive_id]]) {
    return float4(in.uv, float(pid) * 0.25f, in.alpha);
}

vertex Quad sampled_vs(QuadIn in [[stage_in]], texture2d<float> displacement [[texture(2)]],
                       sampler samples [[sampler(1)]]) {
    float z = displacement.sample(samples, in.uv, level(0)).r;
    return {float4(in.xy, z, 1), in.uv, in.uv.x};
}

// Deliberate side effect to check that the pipeline disables binning.
// expected-warning@+2 0-1 {{writable resources in non-void vertex function}}
// expected-note@+2 0-1 {{writable buffer defined here}}
vertex Quad writes_vs(QuadIn in [[stage_in]], uint id [[vertex_id]],
                      device float *feedback [[buffer(6)]]) {
    feedback[id] = in.uv.x;
    return {float4(in.xy, .5, 1), in.uv, in.uv.x};
}
