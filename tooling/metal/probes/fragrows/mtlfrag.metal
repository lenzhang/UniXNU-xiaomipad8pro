// SPDX-License-Identifier: MIT
// Shaders of mtlfrag (W-136): the rows of the Mesa fragment audit (blend, clears, render-target formats, depth
// plane, MRT holes, layers, visibility) as Metal draws with exact expected pixels.
#include <metal_stdlib>
using namespace metal;

// Rectangles are window pixels (origin top left, y down) turned into clip space here. z is the clip z.
struct Params {
    float2 size;
    float z;
    float pad;
    float4 color;
    float4 rect;    // x0, y0, x1, y1
};

struct VOut {
    float4 position [[position]];
    float4 color;
};

struct VOutLayer {
    float4 position [[position]];
    uint layer [[render_target_array_index]];
    float4 color;
};

static float4 clip(float2 window, constant Params& p)
{
    return float4(window.x / p.size.x * 2.0 - 1.0, 1.0 - window.y / p.size.y * 2.0, p.z, 1.0);
}

static float2 corner(uint vid, float4 r)
{
    const uint i = vid % 6;
    const float x = (i == 1 || i == 3 || i == 4) ? r.z : r.x;
    const float y = (i == 2 || i == 4 || i == 5) ? r.w : r.y;
    return float2(x, y);
}

// Six vertices per rectangle (two triangles).
vertex VOut vs_rect(uint vid [[vertex_id]], constant Params& p [[buffer(1)]])
{
    return {clip(corner(vid, p.rect), p), p.color};
}

// One rectangle per instance, instance i to layer i: red on layer 0, blue on layer 1.
vertex VOutLayer vs_layer(uint vid [[vertex_id]], uint iid [[instance_id]], constant Params& p [[buffer(1)]])
{
    return {clip(corner(vid, p.rect), p), iid, iid == 0 ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 0.0, 1.0, 1.0)};
}

fragment float4 fs_color(VOut in [[stage_in]])
{
    return in.color;
}

// Integer targets take the vertex colour as integers.
fragment uint4 fs_uint(VOut in [[stage_in]])
{
    return uint4(in.color);
}

fragment float4 fs_layer(VOutLayer in [[stage_in]])
{
    return in.color;
}

// A fragment function with a side effect: it marks its pixel in a buffer (a plain store).
fragment float4 fs_mark(VOut in [[stage_in]], device uint* marks [[buffer(0)]])
{
    marks[uint(in.position.y) * 16u + uint(in.position.x)] = 1u;
    return in.color;
}

[[early_fragment_tests]] fragment float4 fs_mark_early(VOut in [[stage_in]], device uint* marks [[buffer(0)]])
{
    marks[uint(in.position.y) * 16u + uint(in.position.x)] = 1u;
    return in.color;
}

// Discards the right half (x >= 8).
fragment float4 fs_discard(VOut in [[stage_in]])
{
    if (in.position.x >= 8.0)
        discard_fragment();
    return in.color;
}

[[early_fragment_tests]] fragment float4 fs_discard_early(VOut in [[stage_in]])
{
    if (in.position.x >= 8.0)
        discard_fragment();
    return in.color;
}

// Three colour outputs: green, the vertex colour, blue.
struct MrtOut {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
};

fragment MrtOut fs_mrt(VOut in [[stage_in]])
{
    return {float4(0.0, 1.0, 0.0, 1.0), in.color, float4(0.0, 0.0, 1.0, 1.0)};
}

// Samples 0 and 1 of four: a resolve averages the colour with the clear (R19).
struct HalfOut {
    float4 color [[color(0)]];
    uint mask [[sample_mask]];
};

fragment HalfOut fs_half_samples(VOut in [[stage_in]])
{
    return {in.color, 0x3u};
}

// Graphics-stage buffer atomics: each vertex sets its bit, each fragment adds 1 to a counter and keeps the value
// it saw at its pixel (so the values are 0..255, each once).
vertex VOut vs_atomic(uint vid [[vertex_id]], constant Params& p [[buffer(1)]], device atomic_uint* bits [[buffer(2)]])
{
    atomic_fetch_or_explicit(bits, 1u << vid, memory_order_relaxed);
    return {clip(corner(vid, p.rect), p), p.color};
}

fragment float4 fs_atomic(VOut in [[stage_in]], device atomic_uint* count [[buffer(0)]], device uint* seen [[buffer(1)]])
{
    seen[uint(in.position.y) * 16u + uint(in.position.x)] = atomic_fetch_add_explicit(count, 1u, memory_order_relaxed);
    return in.color;
}
