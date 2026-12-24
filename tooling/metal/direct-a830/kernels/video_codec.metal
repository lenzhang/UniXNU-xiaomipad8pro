/* SPDX-License-Identifier: MIT */
#include <metal_stdlib>
#include "video_codec.h"
using namespace metal;

// Converts between the memory of a video or extended-range format and its companion image, a texture
// every draw can sample and render to. The planes are read and written through ordinary UNORM formats.

vertex float4 video_codec_vs(uint id [[vertex_id]])
{
    return float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
}

static float3 transform(constant float* rows, float3 v)
{
    return float3(dot(float3(rows[0], rows[1], rows[2]), v) + rows[3],
                  dot(float3(rows[4], rows[5], rows[6]), v) + rows[7],
                  dot(float3(rows[8], rows[9], rows[10]), v) + rows[11]);
}

static float3 srgb_to_linear(float3 v)
{
    const float3 a = abs(v);
    return copysign(select(powr((a + 0.055f) / 1.055f, 2.4f), a / 12.92f, a <= 0.04045f), v);
}

static float3 linear_to_srgb(float3 v)
{
    const float3 a = abs(v);
    return copysign(select(1.055f * powr(a, 1.0f / 2.4f) - 0.055f, a * 12.92f, a <= 0.0031308f), v);
}

static float ten_in_16(constant piano_video_codec& codec)
{
    return codec.flags & PIANO_VIDEO_TEN_IN_16 ? 65535.0f / (64.0f * 1023.0f) : 1.0f;
}

static float word_sample(texture2d<float, access::read> plane, uint index, uint y)
{
    return plane.read(uint2(index / 3, y))[index % 3];
}

static float2 chroma_at(texture2d<float, access::read> luma, texture2d<float, access::read> chroma,
                        constant piano_video_codec& codec, int2 position)
{
    const uint2 last = ((uint2(codec.width, codec.height) - 1) >> uint2(codec.shift_x, codec.shift_y));
    const uint2 p = uint2(clamp(position, int2(0), int2(last)));
    switch (codec.kind) {
    case PIANO_VIDEO_PACKED:
        return float2(word_sample(chroma, 2 * p.x, p.y), word_sample(chroma, 2 * p.x + 1, p.y));
    case PIANO_VIDEO_INTERLEAVED: {
        const float4 pair = luma.read(p);
        return codec.flags & PIANO_VIDEO_REVERSED ? pair.xz : pair.yw;
    }
    default:
        return chroma.read(p).xy * ten_in_16(codec);
    }
}

// The chroma of a pixel: samples sit in the middle of the pixels they cover on each subsampled axis and
// are interpolated linearly, whatever the filter of the draw, as measured on Apple's device.
static float2 chroma_of(texture2d<float, access::read> luma, texture2d<float, access::read> chroma,
                        constant piano_video_codec& codec, uint2 p)
{
    const int2 shift = int2(codec.shift_x, codec.shift_y);
    const int2 base = int2(p) >> shift;
    if (codec.flags & PIANO_VIDEO_HOLD || !(codec.shift_x | codec.shift_y))
        return chroma_at(luma, chroma, codec, base);
    const int2 side = select(int2(-1), int2(1), (p & 1u) != 0) * shift;
    const float2 weight = 0.25f * float2(shift);
    return mix(mix(chroma_at(luma, chroma, codec, base), chroma_at(luma, chroma, codec, base + int2(side.x, 0)), weight.x),
               mix(chroma_at(luma, chroma, codec, base + int2(0, side.y)), chroma_at(luma, chroma, codec, base + side), weight.x),
               weight.y);
}

fragment float4 video_decode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                texture2d<float, access::read> plane0 [[texture(0)]],
                                texture2d<float, access::read> plane1 [[texture(1)]])
{
    const uint2 p = uint2(position.xy);
    if (codec.kind >= PIANO_VIDEO_XR) {
        // Value = (code - 384) / 510, codes of ten bits.
        const bool wide = codec.kind == PIANO_VIDEO_XR_WIDE;
        float4 v = (plane0.read(p) * (wide ? 65535.0f / 64.0f : 1023.0f) - 384.0f) / 510.0f;
        if (wide)
            v = float4(v.zyx, saturate(v.w));
        else
            v.w = codec.flags & PIANO_VIDEO_ALPHA ? plane1.read(p).x : 1.0f;
        if (codec.flags & PIANO_VIDEO_SRGB)
            v.xyz = srgb_to_linear(v.xyz);
        return v;
    }
    float3 ycc;
    switch (codec.kind) {
    case PIANO_VIDEO_PACKED: ycc.x = word_sample(plane0, p.x, p.y); break;
    case PIANO_VIDEO_INTERLEAVED:
        ycc.x = plane0.read(uint2(p.x / 2, p.y))[2 * (p.x & 1) + (codec.flags & PIANO_VIDEO_REVERSED ? 1 : 0)];
        break;
    case PIANO_VIDEO_WORD: ycc = plane0.read(p).xyz; break;
    default: ycc.x = plane0.read(p).x * ten_in_16(codec); break;
    }
    if (codec.kind != PIANO_VIDEO_WORD)
        ycc.yz = chroma_of(plane0, plane1, codec, p);
    float3 rgb = saturate(transform(codec.decode, ycc));
    if (codec.flags & PIANO_VIDEO_SRGB)
        rgb = srgb_to_linear(rgb);
    return float4(rgb, 1);
}

static float3 encoded(texture2d<float, access::read> image, constant piano_video_codec& codec, uint2 p)
{
    float3 rgb = saturate(image.read(min(p, uint2(codec.width, codec.height) - 1)).xyz);
    if (codec.flags & PIANO_VIDEO_SRGB)
        rgb = linear_to_srgb(rgb);
    return transform(codec.encode, rgb);
}

static float2 chroma_mean(texture2d<float, access::read> image, constant piano_video_codec& codec, uint2 c)
{
    const uint2 shift = uint2(codec.shift_x, codec.shift_y), origin = c << shift, count = uint2(1) << shift;
    float2 sum = 0;
    for (uint y = 0; y < count.y; ++y)
        for (uint x = 0; x < count.x; ++x)
            sum += encoded(image, codec, origin + uint2(x, y)).yz;
    return sum / float(count.x * count.y);
}

fragment float4 video_encode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                texture2d<float, access::read> image [[texture(0)]])
{
    const uint2 p = uint2(position.xy);
    if (codec.kind >= PIANO_VIDEO_XR) {
        const float4 source = image.read(p);
        if (codec.plane)
            return float4(saturate(source.w));
        float4 v = source;
        if (codec.flags & PIANO_VIDEO_SRGB)
            v.xyz = linear_to_srgb(v.xyz);
        const float4 code = clamp(rint(v * 510.0f + 384.0f), 0.0f, 1023.0f);
        if (codec.kind == PIANO_VIDEO_XR_WIDE)
            return code.zyxw * (64.0f / 65535.0f);
        return float4(code.xyz / 1023.0f, codec.flags & PIANO_VIDEO_ALPHA ? 0.0f : 1.0f);
    }
    switch (codec.kind) {
    case PIANO_VIDEO_WORD: return float4(encoded(image, codec, p), 0);
    case PIANO_VIDEO_INTERLEAVED: {
        const float2 c = chroma_mean(image, codec, p);
        const float y0 = encoded(image, codec, uint2(2 * p.x, p.y)).x, y1 = encoded(image, codec, uint2(2 * p.x + 1, p.y)).x;
        return codec.flags & PIANO_VIDEO_REVERSED ? float4(c.x, y0, c.y, y1) : float4(y0, c.x, y1, c.y);
    }
    case PIANO_VIDEO_PACKED: {
        float3 word;
        for (uint i = 0; i < 3; ++i) {
            const uint index = 3 * p.x + i;
            word[i] = codec.plane ? chroma_mean(image, codec, uint2(index / 2, p.y))[index & 1]
                                  : encoded(image, codec, uint2(index, p.y)).x;
        }
        return float4(word, 0);
    }
    default: {
        float2 v = codec.plane ? chroma_mean(image, codec, p) : float2(encoded(image, codec, p).x, 0);
        if (codec.flags & PIANO_VIDEO_TEN_IN_16)
            v = rint(saturate(v) * 1023.0f) * (64.0f / 65535.0f);
        return float4(v, 0, 1);
    }
    }
}
