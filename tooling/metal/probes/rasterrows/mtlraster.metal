// SPDX-License-Identifier: MIT
// Shaders of mtlraster (W-136): the rows of the Mesa raster audit as Metal draws with exact expected pixels.
#include <metal_stdlib>
using namespace metal;

// Positions are window pixels (Metal's: origin top left, y down) turned into clip space here, so a probe
// states every primitive where it lands. z is the clip z of every vertex.
struct Params {
    float2 size;
    float z;
    float point_size;
};

struct VOut {
    float4 position [[position]];
    float4 color;
};

struct VOutPoint {
    float4 position [[position]];
    float size [[point_size]];
    float4 color;
};

struct VOutViewport {
    float4 position [[position]];
    uint viewport [[viewport_array_index]];
    float4 color;
};

static float4 clip(float2 window, constant Params& p)
{
    return float4(window.x / p.size.x * 2.0 - 1.0, 1.0 - window.y / p.size.y * 2.0, p.z, 1.0);
}

vertex VOut vs_pixels(uint vid [[vertex_id]], const device float2* points [[buffer(0)]],
                      constant Params& p [[buffer(1)]])
{
    return {clip(points[vid], p), float4(1.0, 0.0, 0.0, 1.0)};
}

vertex VOutPoint vs_points(uint vid [[vertex_id]], const device float2* points [[buffer(0)]],
                           constant Params& p [[buffer(1)]])
{
    return {clip(points[vid], p), p.point_size, float4(1.0, 0.0, 0.0, 1.0)};
}

fragment float4 fs_color(VOut in [[stage_in]])
{
    return in.color;
}

// The point sprite coordinate: the top half of a point (Metal's origin is the top left) red, the bottom half blue.
fragment float4 fs_point_coord(float2 coord [[point_coord]])
{
    return coord.y < 0.5 ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 0.0, 1.0, 1.0);
}

// The window depth the viewport transform made, as red.
fragment float4 fs_depth(VOut in [[stage_in]])
{
    return float4(in.position.z, 0.0, 0.0, 1.0);
}

// Rasterization disabled: the vertex stage's buffer writes are the whole result.
vertex void vs_write(uint vid [[vertex_id]], device uint* out [[buffer(0)]])
{
    out[vid] = vid * 2u + 1u;
}

// Every primitive into viewport 1.
vertex VOutViewport vs_viewport1(uint vid [[vertex_id]], const device float2* points [[buffer(0)]],
                                 constant Params& p [[buffer(1)]])
{
    return {clip(points[vid], p), 1u, float4(1.0, 0.0, 0.0, 1.0)};
}

fragment float4 fs_viewport(VOutViewport in [[stage_in]])
{
    return in.color;
}

// Two amplifications: the first red, the second blue; the view mapping moves the second to viewport 1.
vertex VOutViewport vs_amplified(uint vid [[vertex_id]], ushort amplification [[amplification_id]],
                                 const device float2* points [[buffer(0)]], constant Params& p [[buffer(1)]])
{
    const float4 color = amplification ? float4(0.0, 0.0, 1.0, 1.0) : float4(1.0, 0.0, 0.0, 1.0);
    return {clip(points[vid], p), 0u, color};
}

// One triangle patch: the corners from a buffer, the tessellator's barycentric position between them.
[[patch(triangle, 3)]]
vertex VOut vs_patch(uint patch [[patch_id]], float3 bary [[position_in_patch]],
                     const device float2* points [[buffer(0)]], constant Params& p [[buffer(1)]])
{
    const uint base = patch * 3u;
    const float2 window = points[base] * bary.x + points[base + 1u] * bary.y + points[base + 2u] * bary.z;
    return {clip(window, p), float4(1.0, 0.0, 0.0, 1.0)};
}
