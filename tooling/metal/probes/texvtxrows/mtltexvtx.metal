// SPDX-License-Identifier: MIT
// Shaders of mtltexvtx (the Mesa texture / vertex audit's rows, W-136). Every value written is exact in the
// target format, so the Mac's GPU and the tablet compare byte for byte.
#include <metal_stdlib>
using namespace metal;

// One triangle over the whole target, from the vertex id alone.
vertex float4 tv_full(uint vid [[vertex_id]])
{
    const float2 p = float2(float((vid << 1) & 2), float(vid & 2));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

fragment float4 tv_red() { return float4(1.0, 0.0, 0.0, 1.0); }

// S12: uv = pixel / size * 2 - 0.5, so the middle half samples the texture and the rest the border.
fragment float4 tv_border(float4 pos [[position]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                          constant float2& size [[buffer(0)]])
{
    return t.sample(s, pos.xy / size * 2.0 - 0.5, level(0.0));
}

// S14: one linear sample at the middle of a 2 x 2 texture (four equal weights).
fragment float4 tv_reduce(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return t.sample(s, float2(0.5, 0.5), level(0.0));
}

// T19 / T20: draw 0 writes a pattern that differs on every row and column; draw 1 reads it back through
// framebuffer fetch and writes it with red and green swapped.
fragment float4 tv_pattern(float4 pos [[position]])
{
    const uint2 p = uint2(pos.xy);
    return float4(float(p.x * 4u) / 255.0, float(p.y * 4u) / 255.0, 85.0 / 255.0, 1.0);
}

fragment float4 tv_fbf(float4 prior [[color(0)]])
{
    return float4(prior.g, prior.r, prior.b, 1.0);
}

struct TwoColors {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};

// The memoryless form: attachment 0 lives only in the tile, attachment 1 is stored.
fragment TwoColors tv_fbf2(float4 prior [[color(0)]])
{
    TwoColors out;
    out.c0 = prior;
    out.c1 = float4(prior.g, prior.r, prior.b, 1.0);
    return out;
}

// V20: the position from a high attribute index.
struct In15 { float2 pos [[attribute(15)]]; };
struct In16 { float2 pos [[attribute(16)]]; };
struct In20 { float2 pos [[attribute(20)]]; };
struct In30 { float2 pos [[attribute(30)]]; };
vertex float4 tv_attr15(In15 in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }
vertex float4 tv_attr16(In16 in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }
vertex float4 tv_attr20(In20 in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }
vertex float4 tv_attr30(In30 in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }

// V2 / V23: a position and a fetched colour, passed flat so the target gets the fetched value itself.
struct ColorIn {
    float2 pos [[attribute(0)]];
    float3 color [[attribute(1)]];
};
struct ColorOut {
    float4 pos [[position]];
    float4 color [[flat]];
};
vertex ColorOut tv_vcolor(ColorIn in [[stage_in]])
{
    ColorOut out;
    out.pos = float4(in.pos, 0.0, 1.0);
    out.color = float4(in.color, 1.0);
    return out;
}
fragment float4 tv_color(ColorOut in [[stage_in]]) { return in.color; }

// V24: a quad (x in [-1, 1]) narrowed to column iid of four; the colour comes per instance.
vertex ColorOut tv_icolor(ColorIn in [[stage_in]], uint iid [[instance_id]])
{
    ColorOut out;
    out.pos = float4(in.pos.x * 0.25 - 0.75 + 0.5 * float(iid), in.pos.y, 0.0, 1.0);
    out.color = float4(in.color, 1.0);
    return out;
}

// V23: a float4 attribute wider than its stride (the position is .xy).
struct WideIn { float4 pos [[attribute(0)]]; };
vertex float4 tv_wide(WideIn in [[stage_in]]) { return float4(in.pos.xy, 0.0, 1.0); }

// V29: indexed positions.
struct PosIn { float2 pos [[attribute(0)]]; };
vertex float4 tv_pos(PosIn in [[stage_in]]) { return float4(in.pos, 0.0, 1.0); }

// T8: sample 0 of a multisample texture, read through a view of another format.
fragment float4 tv_msread(float4 pos [[position]], texture2d_ms<float> t [[texture(0)]])
{
    return t.read(uint2(pos.xy), 0);
}

// T24 / extra cube row: layer `layer` of a 2D array view.
fragment float4 tv_layer(float4 pos [[position]], texture2d_array<float> t [[texture(0)]],
                         constant uint& layer [[buffer(0)]])
{
    return t.read(uint2(pos.xy) / 4u, layer);
}

// Extra row: a cube view of a six-layer 2D array; the face is picked by the direction.
fragment float4 tv_cube(float4 pos [[position]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    const uint face = min(uint(pos.x) / 3u, 5u);
    const float3 dirs[6] = {float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0),
                            float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)};
    return t.sample(s, dirs[face], level(0.0));
}

// T22 / T23: texel reads of an uncompressed view.
fragment uint4 tv_readu(float4 pos [[position]], texture2d<uint> t [[texture(0)]])
{
    return t.read(uint2(pos.xy));
}

// T30: read-modify-write of a storage texture, then a neighbour read in a second dispatch.
kernel void tv_rmw(texture2d<uint, access::read_write> t [[texture(0)]], uint2 g [[thread_position_in_grid]])
{
    const uint v = t.read(g).x;
    t.write(uint4(v * 3u + 1u), g);
}

kernel void tv_gather(texture2d<uint, access::read> t [[texture(0)]], device uint* out [[buffer(0)]],
                      uint2 g [[thread_position_in_grid]])
{
    out[g.y * 16u + g.x] = t.read(uint2(g.x ^ 1u, g.y)).x;
}

// S18 (control): a compute sample of the border, the texture value inside, and the border again.
// S14 in a compute kernel: one linear sample in the middle of the 2 x 2 texture.
kernel void tv_reduce_cs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                         device float4* out [[buffer(0)]])
{
    out[0] = t.sample(s, float2(0.5, 0.5), level(0.0));
}

kernel void tv_border_cs(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                         device float4* out [[buffer(0)]])
{
    out[0] = t.sample(s, float2(-0.25, -0.25), level(0.0));
    out[1] = t.sample(s, float2(0.5, 0.5), level(0.0));
    out[2] = t.sample(s, float2(1.25, 0.5), level(0.0));
}
