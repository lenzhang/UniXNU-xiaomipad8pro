// SPDX-License-Identifier: GPL-2.0-or-later
// A triangle drawn with four samples, the same target resolved by a kernel, and the result composited: the shapes of the three
// pipelines a video editor lost (W-574). Built three ways by debug-library-check.sh.
#include <metal_stdlib>
using namespace metal;
constant float2 corners[3] = {{-1, -1}, {3, -1}, {-1, 3}};
struct Shape { float4 position [[position]]; float4 color; };
struct Settings { float4 color; float2 offset; uint samples; };

vertex Shape shape_vertex(uint id [[vertex_id]], constant Settings &settings [[buffer(0)]])
{
    Shape out;
    const float2 corner = corners[id] * 0.5f + settings.offset;
    out.position = float4(corner, 0, 1);
    out.color = settings.color * float4(corner * 0.25f + 0.5f, 1, 1);
    return out;
}

fragment float4 shape_fragment(Shape in [[stage_in]])
{
    float4 color = in.color;
    for (uint i = 0; i < 2; i++) {
        const float keep = 1.0f - 0.125f * float(i);
        color.rgb *= keep;
    }
    return color;
}

kernel void average_resolve(texture2d_ms<float> source [[texture(0)]], texture2d<float, access::write> target [[texture(1)]],
                            constant Settings &settings [[buffer(0)]], uint2 at [[thread_position_in_grid]])
{
    float4 sum = 0;
    for (uint sample = 0; sample < settings.samples; sample++) {
        const float4 value = source.read(at, sample);
        sum += value;
    }
    target.write(sum / float(settings.samples), at);
}

vertex Shape composite_vertex(uint id [[vertex_id]])
{
    Shape out;
    out.position = float4(corners[id], 0, 1);
    out.color = 1;
    return out;
}

fragment float4 composite_fragment(Shape in [[stage_in]], texture2d<float> picture [[texture(0)]])
{
    const float4 value = picture.read(uint2(in.position.xy));
    return value * in.color;
}
