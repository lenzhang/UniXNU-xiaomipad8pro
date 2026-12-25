// SPDX-License-Identifier: GPL-2.0-or-later
// The functions of tess.inc (the metalmatrix tessellation family).
#include <metal_stdlib>
using namespace metal;

struct TessUni {
    float2 size;      // target in pixels
    float bend;       // displacement in pixels, 0 at the target's border; tess_amplified: from one view to the next
    uint patches;     // patches per row of the grid cases
};
struct TessPoint {
    float2 pos [[attribute(0)]];   // pixels
    float4 col [[attribute(1)]];
};
struct TessPatch {
    patch_control_point<TessPoint> cp;
    float4 tint [[attribute(2)]];  // per patch
    float2 shift [[attribute(3)]]; // per instance
};
struct TessOut {
    float4 pos [[position]];
    float4 col;
};
struct TessClear { float4 pos [[position]]; };

static float4 clip(float2 p, constant TessUni &u, float z = 0.5f) {
    return float4(p.x / u.size.x * 2 - 1, 1 - p.y / u.size.y * 2, z, 1);
}
// A displacement of the position alone, so a point that two patches share moves once. The position
// is rounded first: the two patches add its terms in different orders.
static float2 bend(float2 p, constant TessUni &u) {
    p = round(p * 16) / 16;
    if (u.bend == 0)
        return p;
    const float2 t = p / u.size;
    const float fade = 16 * t.x * (1 - t.x) * t.y * (1 - t.y);
    return p + u.bend * fade * float2(sin(t.y * 12), cos(t.x * 9));
}

// Colour = the domain point: linear over the patch, so any triangulation of the same points shows it.
[[patch(triangle, 3)]] vertex TessOut tess_tri(TessPatch in [[stage_in]], float3 at [[position_in_patch]],
                                               constant TessUni &u [[buffer(4)]]) {
    const float2 p = in.cp[0].pos * at.x + in.cp[1].pos * at.y + in.cp[2].pos * at.z;
    return {clip(bend(p + in.shift, u), u), float4(at, 1) * in.tint};
}
[[patch(quad, 4)]] vertex TessOut tess_quad(TessPatch in [[stage_in]], float2 at [[position_in_patch]],
                                            constant TessUni &u [[buffer(4)]]) {
    const float2 p = mix(mix(in.cp[0].pos, in.cp[1].pos, at.x), mix(in.cp[3].pos, in.cp[2].pos, at.x), at.y);
    return {clip(bend(p + in.shift, u), u), float4(at, 0.25f, 1) * in.tint};
}
// Colour = the control points' colours, and the patch and instance the function is told.
[[patch(triangle, 3)]] vertex TessOut tess_tri_ids(TessPatch in [[stage_in]], float3 at [[position_in_patch]],
                                                   uint id [[patch_id]], uint instance [[instance_id]],
                                                   uint base [[base_instance]], constant TessUni &u [[buffer(4)]]) {
    const float2 p = in.cp[0].pos * at.x + in.cp[1].pos * at.y + in.cp[2].pos * at.z;
    return {clip(p + in.shift, u), float4(id, instance, base, in.cp[0].col.r)};
}
// A disc around the first control point: the outline shows each edge's own subdivision. (Without a use of
// in.cp here the Metal linker of Xcode's 32023 toolchain crashes on this file.)
[[patch(quad, 4)]] vertex TessOut tess_disc(TessPatch in [[stage_in]], float2 at [[position_in_patch]],
                                            constant TessUni &u [[buffer(4)]]) {
    const float2 s = at * 2 - 1;
    const float r = max(abs(s.x), abs(s.y));
    const float2 d = r == 0 ? float2(0) : normalize(s) * r;
    return {clip(in.cp[0].pos + d * (u.size.x * 0.5f - 1.25f), u), in.tint};
}
// Every domain point the tessellator makes, as a word of a 241 x 241 grid (240 has the divisors of small levels). Plain
// stores: invocations that share a word store the same value, and the case does not depend on atomics in a render stage.
struct TessMarks { uint seen[241 * 241]; };
static void mark(device TessMarks &out, uint patch_id, float2 at) {
    const uint2 q = uint2(round(at * 240));
    out.seen[q.y * 241 + q.x] = patch_id + 1;
}
[[patch(triangle, 3)]] vertex TessClear tess_tri_mark(float3 at [[position_in_patch]], uint id [[patch_id]],
                                                      device TessMarks &out [[buffer(5)]]) {
    mark(out, id, at.xy);
    return {float4(at.x * 2 - 1, at.y * 2 - 1, 0.5f, 1)};
}
[[patch(quad, 4)]] vertex TessClear tess_quad_mark(float2 at [[position_in_patch]], uint id [[patch_id]],
                                                   device TessMarks &out [[buffer(5)]]) {
    mark(out, id, at);
    return {float4(at * 2 - 1, 0.5f, 1)};
}
[[patch(quad, 4)]] vertex TessOut tess_amplified(TessPatch in [[stage_in]], float2 at [[position_in_patch]],
                                                 uint amp [[amplification_id]], uint count [[amplification_count]],
                                                 constant TessUni &u [[buffer(4)]]) {
    const float2 p = mix(mix(in.cp[0].pos, in.cp[1].pos, at.x), mix(in.cp[3].pos, in.cp[2].pos, at.x), at.y);
    return {clip(p + float2(amp * u.bend, 0), u), float4(at, amp, count)};
}

// Colour = a value of each domain point that no plane fits: which three points make a triangle shows in every pixel of it.
static float4 scatter(float2 at) {
    const uint2 q = uint2(round(at * 240));
    const uint h = (q.x * 7919u + q.y * 104729u) ^ (q.x * q.y * 31u);
    return float4(h % 61u, h % 53u, h % 47u, 1) / float4(60, 52, 46, 1);
}
[[patch(triangle, 3)]] vertex TessOut tess_tri_mesh(TessPatch in [[stage_in]], float3 at [[position_in_patch]],
                                                    constant TessUni &u [[buffer(4)]]) {
    return {clip(in.cp[0].pos * at.x + in.cp[1].pos * at.y + in.cp[2].pos * at.z, u), scatter(at.xy)};
}
[[patch(quad, 4)]] vertex TessOut tess_quad_mesh(TessPatch in [[stage_in]], float2 at [[position_in_patch]],
                                                 constant TessUni &u [[buffer(4)]]) {
    const float2 p = mix(mix(in.cp[0].pos, in.cp[1].pos, at.x), mix(in.cp[3].pos, in.cp[2].pos, at.x), at.y);
    return {clip(p, u), scatter(at)};
}
// An ordinary vertex function beside the patches: a rectangle of the draw's first instance.
vertex TessOut tess_plain(uint v [[vertex_id]], uint i [[instance_id]], constant TessUni &u [[buffer(4)]]) {
    const float2 p = float2(i * 16 + (v & 1) * 16, 8 + (v >> 1) * 8);
    return {clip(p, u), float4(0.25f, float(v & 1), float(v >> 1), 1)};
}
// Simdgroup and quadgroup functions whose value does not depend on how the points are spread over simdgroups.
[[patch(quad, 4)]] vertex TessOut tess_quad_simd(TessPatch in [[stage_in]], float2 at [[position_in_patch]],
                                                 uint id [[patch_id]], constant TessUni &u [[buffer(4)]]) {
    const float2 p = mix(mix(in.cp[0].pos, in.cp[1].pos, at.x), mix(in.cp[3].pos, in.cp[2].pos, at.x), at.y);
    const uint active = simd_sum(1u), lane = simd_prefix_exclusive_sum(1u);
    const ulong mask = ulong(simd_active_threads_mask());
    const bool counts = active == popcount(uint(mask)) + popcount(uint(mask >> 32)) && simd_max(lane) == active - 1 &&
                        simd_sum(uint(simd_is_first())) == 1 && simd_or(simd_is_first() ? 1u << (lane & 31) : 0u) == 1;
    const bool values = simd_min(id) <= id && simd_max(id) >= id && simd_all(id < 100) && !simd_any(id > 100) &&
                        simd_sum(id) >= id && simd_broadcast_first(active) == active;
    const bool quad = quad_max(id) >= id && quad_all(id < 100) && quad_shuffle_xor(id, 0) == id;
    return {clip(p, u), float4(counts, values, quad, 1)};
}

fragment float4 tess_fs(TessOut in [[stage_in]]) { return in.col; }
fragment float4 tess_fs_face(TessOut in [[stage_in]], bool front [[front_facing]]) { return front ? in.col : 1 - in.col; }
fragment float4 tess_fs_primitive(TessOut in [[stage_in]], uint id [[primitive_id]]) { return float4(id, in.col.xy, 1); }
fragment float4 tess_fs_one() { return float4(1, 0, 0, 0); }

// The factors of tess.compute and tess.anim: `n` quad patches, every shared edge with one factor.
static float edge(uint x, uint y, uint vertical, float phase, float high) {
    const uint h = (x * 7919u + y * 104729u + vertical * 31u) % 97u;
    return 1 + (high - 1) * (0.5f + 0.5f * sin(phase + float(h)));
}
struct TessLevel { uint2 grid; float phase, high; };
kernel void tess_factors(device MTLQuadTessellationFactorsHalf *out [[buffer(0)]], constant TessLevel &l [[buffer(1)]],
                         uint i [[thread_position_in_grid]]) {
    const uint x = i % l.grid.x, y = i / l.grid.x;
    out[i].edgeTessellationFactor[0] = half(edge(x, y, 1, l.phase, l.high));     // u = 0
    out[i].edgeTessellationFactor[1] = half(edge(x, y, 0, l.phase, l.high));     // v = 0
    out[i].edgeTessellationFactor[2] = half(edge(x + 1, y, 1, l.phase, l.high)); // u = 1
    out[i].edgeTessellationFactor[3] = half(edge(x, y + 1, 0, l.phase, l.high)); // v = 1
    out[i].insideTessellationFactor[0] = half(1 + (i * 5) % uint(l.high));
    out[i].insideTessellationFactor[1] = half(1 + (i * 3) % uint(l.high));
}
