/* SPDX-License-Identifier: MIT */
#include <metal_stdlib>
using namespace metal;

struct Mode { uint planes; uint full; };   // planes: 1 a BGRA texture, 2 Y and CbCr
struct Out { float4 position [[position]]; float2 uv; };

static float4 picture(float4 first, float4 second, constant Mode &mode)
{
    if (mode.planes == 1)
        return float4(first.rgb, 1);
    // BT.709. Video range: 16...235 and 16...240 of 255.
    const float y = mode.full ? first.r : (first.r * 255 - 16) / 219;
    const float2 c = mode.full ? second.rg - 128.0 / 255 : (second.rg * 255 - 128) / 224;
    return float4(saturate(float3(y + 1.5748 * c.y, y - 0.18732 * c.x - 0.46812 * c.y, y + 1.8556 * c.x)), 1);
}

vertex Out probe_vs(uint id [[vertex_id]])
{
    const float2 at = float2((id << 1) & 2, id & 2);
    return {float4(at * float2(2, -2) + float2(-1, 1), 0, 1), at};
}

fragment float4 probe_fs(Out in [[stage_in]], texture2d<float> first [[texture(0)]], texture2d<float> second [[texture(1)]],
                         constant Mode &mode [[buffer(0)]])
{
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    return picture(first.sample(linear, in.uv), second.sample(linear, in.uv), mode);
}

struct Planes { texture2d<float> first [[id(0)]]; texture2d<float> second [[id(1)]]; };
fragment float4 probe_arguments_fs(Out in [[stage_in]], constant Mode &mode [[buffer(0)]], constant Planes &planes [[buffer(1)]])
{
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    return picture(planes.first.sample(linear, in.uv), planes.second.sample(linear, in.uv), mode);
}

kernel void probe_read(texture2d<float, access::read> first [[texture(0)]], texture2d<float, access::read> second [[texture(1)]],
                       texture2d<float, access::write> out [[texture(2)]], constant Mode &mode [[buffer(0)]],
                       uint2 at [[thread_position_in_grid]])
{
    out.write(picture(first.read(at), second.read(mode.planes == 2 ? at / 2 : at), mode), at);
}

kernel void probe_sample(texture2d<float> first [[texture(0)]], texture2d<float> second [[texture(1)]],
                         texture2d<float, access::write> out [[texture(2)]], constant Mode &mode [[buffer(0)]],
                         uint2 at [[thread_position_in_grid]])
{
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    const float2 uv = (float2(at) + 0.5) / float2(out.get_width(), out.get_height());
    out.write(picture(first.sample(linear, uv), second.sample(linear, uv), mode), at);
}
