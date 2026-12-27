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

// The chroma of a pixel: samples sit where the surface says (tex::chroma_site) and are interpolated linearly, whatever the
// filter of the draw, as measured on Apple's device.
static float2 chroma_of(texture2d<float, access::read> luma, texture2d<float, access::read> chroma,
                        constant piano_video_codec& codec, uint2 p)
{
    const int2 shift = int2(codec.shift_x, codec.shift_y);
    const int2 base = int2(p) >> shift;
    if (!(codec.shift_x | codec.shift_y))
        return chroma_at(luma, chroma, codec, base);
    const float2 site = float2(codec.site_x, codec.site_y);
    float2 distance = (float2(p & 1u) - site) * float2(shift); // in pixels
    if (codec.flags & PIANO_VIDEO_HOLD)
        distance = select(distance, 0.0f, site == 0.5f); // a sample that sits on a pixel comes back from there as it is
    const int2 side = int2(sign(distance));
    const float2 weight = 0.5f * abs(distance);
    return mix(mix(chroma_at(luma, chroma, codec, base), chroma_at(luma, chroma, codec, base + int2(side.x, 0)), weight.x),
               mix(chroma_at(luma, chroma, codec, base + int2(0, side.y)), chroma_at(luma, chroma, codec, base + side), weight.x),
               weight.y);
}

// Value = (code - 384) / 510, codes of ten bits.
static float4 extended_decoded(constant piano_video_codec& codec, float4 texel, float alpha)
{
    const bool wide = codec.kind == PIANO_VIDEO_XR_WIDE;
    // read() returns an individual lane. Ignore the six low padding bits as in linearize_xr.
    const float4 code = wide ? floor(texel * (65535.0f / 64.0f) + 0.5f / 64.0f) : texel * 1023.0f;
    float4 v = (code - 384.0f) / 510.0f;
    if (wide)
        v = float4(v.zyx, saturate(v.w));
    else
        v.w = alpha;
    if (codec.flags & PIANO_VIDEO_SRGB)
        v.xyz = srgb_to_linear(v.xyz);
    return v;
}

static float4 extended_encoded(constant piano_video_codec& codec, float4 v)
{
    if (codec.plane)
        return float4(saturate(v.w));
    if (codec.flags & PIANO_VIDEO_SRGB)
        v.xyz = linear_to_srgb(v.xyz);
    // A shader store can bypass the fragment export clamp. Alpha is linear in both wide formats.
    v.w = saturate(v.w);
    const float4 code = clamp(rint(v * 510.0f + 384.0f), 0.0f, 1023.0f);
    if (codec.kind == PIANO_VIDEO_XR_WIDE)
        return code.zyxw * (64.0f / 65535.0f);
    return float4(code.xyz / 1023.0f, codec.flags & PIANO_VIDEO_ALPHA ? 0.0f : 1.0f);
}

// One plane of a 3D extended-range texture (MTL 552-555); no other coded format has 3D textures.
fragment float4 volume_decode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                 texture3d<float, access::read> image [[texture(0)]])
{
    return extended_decoded(codec, image.read(uint3(uint2(position.xy), codec.slice)), 1.0f);
}

fragment float4 volume_encode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                 texture3d<float, access::read> image [[texture(0)]])
{
    return extended_encoded(codec, image.read(uint3(uint2(position.xy), codec.slice)));
}

fragment float4 video_decode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                texture2d<float, access::read> plane0 [[texture(0)]],
                                texture2d<float, access::read> plane1 [[texture(1)]])
{
    const uint2 p = uint2(position.xy);
    if (codec.kind >= PIANO_VIDEO_XR)
        return extended_decoded(codec, plane0.read(p), codec.flags & PIANO_VIDEO_ALPHA ? plane1.read(p).x : 1.0f);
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

// The chroma sample a pass stores: the picture where the sample sits.
static float2 chroma_stored(texture2d<float, access::read> image, constant piano_video_codec& codec, uint2 c)
{
    const uint2 shift = uint2(codec.shift_x, codec.shift_y), origin = c << shift;
    const float2 site = float2(codec.site_x, codec.site_y) * float2(shift);
    return mix(mix(encoded(image, codec, origin).yz, encoded(image, codec, origin + uint2(shift.x, 0)).yz, site.x),
               mix(encoded(image, codec, origin + uint2(0, shift.y)).yz, encoded(image, codec, origin + shift).yz, site.x), site.y);
}

fragment float4 video_encode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                texture2d<float, access::read> image [[texture(0)]])
{
    const uint2 p = uint2(position.xy);
    if (codec.kind >= PIANO_VIDEO_XR)
        return extended_encoded(codec, image.read(p));
    switch (codec.kind) {
    case PIANO_VIDEO_WORD: return float4(encoded(image, codec, p), 0);
    case PIANO_VIDEO_INTERLEAVED: {
        const float2 c = chroma_stored(image, codec, p);
        const float y0 = encoded(image, codec, uint2(2 * p.x, p.y)).x, y1 = encoded(image, codec, uint2(2 * p.x + 1, p.y)).x;
        return codec.flags & PIANO_VIDEO_REVERSED ? float4(c.x, y0, c.y, y1) : float4(y0, c.x, y1, c.y);
    }
    case PIANO_VIDEO_PACKED: {
        float3 word;
        for (uint i = 0; i < 3; ++i) {
            const uint index = 3 * p.x + i;
            word[i] = codec.plane ? chroma_stored(image, codec, uint2(index / 2, p.y))[index & 1]
                                  : encoded(image, codec, uint2(index, p.y)).x;
        }
        return float4(word, 0);
    }
    default: {
        float2 v = codec.plane ? chroma_stored(image, codec, p) : float2(encoded(image, codec, p).x, 0);
        if (codec.flags & PIANO_VIDEO_TEN_IN_16)
            v = rint(saturate(v) * 1023.0f) * (64.0f / 65535.0f);
        return float4(v, 0, 1);
    }
    }
}

// PVRTC1. A block carries two low-resolution colours, five bits per colour channel and four of alpha, and one
// modulation value per texel. Both colours are interpolated bilinearly between block centres, in integers, and
// the grid of blocks repeats at the edges.
struct PvrtcImage {
    texture2d<uint, access::read> blocks;
    bool two_bits;
    int2 grid, extent; // blocks and texels per block

    uint2 block(int2 at) const { return blocks.read(uint2(at & (grid - 1))).xy; }

    // The modulation of a texel in eighths; 14 is one half with a transparent texel. -1: a checkerboard texel of a
    // two-bit block, and `mode` says which neighbours give its value.
    int stored(int2 texel, thread uint& mode) const
    {
        const uint2 bits = block(texel >> int2(two_bits ? 3 : 2, 2));
        const uint2 p = uint2(texel & (extent - 1));
        const uint modulation = bits.x;
        mode = 0;
        const int4 eighths(0, 3, 5, 8);
        if (!two_bits) {
            const uint value = modulation >> (2 * (4 * p.y + p.x)) & 3;
            return bits.y & 1 ? int4(0, 4, 14, 8)[value] : eighths[value];
        }
        if (!(bits.y & 1))
            return modulation >> (8 * p.y + p.x) & 1 ? 8 : 0;
        // The low bits of texel (0, 0) and of the centre texel choose the interpolation; both read as their high bit.
        mode = !(modulation & 1) ? 1 : modulation >> 20 & 1 ? 3 : 2;
        if ((p.x ^ p.y) & 1)
            return -1;
        const uint index = 4 * p.y + p.x / 2;
        uint value = modulation >> (2 * index) & 3;
        if (!index || (mode > 1 && index == 10))
            value = value >> 1 ? 3 : 0;
        return eighths[value];
    }
    int modulation(int2 texel) const
    {
        uint mode, unused;
        const int value = stored(texel, mode);
        if (value >= 0)
            return value;
        const int2 dx(1, 0), dy(0, 1);
        const int across = mode == 3 ? 0 : stored(texel - dx, unused) + stored(texel + dx, unused);
        const int along = mode == 2 ? 0 : stored(texel - dy, unused) + stored(texel + dy, unused);
        return mode == 1 ? (across + along + 2) / 4 : (across + along + 1) / 2;
    }
};

// Depth of a pixel's samples: plane is MTLMultisampleDepthResolveFilter, 0 the first, 1 the nearest, 2 the farthest.
struct ResolvedDepth { float value [[depth(any)]]; };

fragment ResolvedDepth depth_resolve_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                        depth2d_ms<float> samples [[texture(0)]])
{
    const uint2 pixel = uint2(position.xy);
    float value = samples.read(pixel, 0);
    for (uint i = 1; i < samples.get_num_samples(); ++i) {
        const float next = samples.read(pixel, i);
        value = codec.plane == 0 ? value : codec.plane == 1 ? min(value, next) : max(value, next);
    }
    return {value};
}

// Every sample as it is, into depth that has as many.
fragment ResolvedDepth depth_samples_fs(float4 position [[position]], uint sample [[sample_id]],
                                        depth2d_ms<float> samples [[texture(0)]])
{
    return {samples.read(uint2(position.xy), sample)};
}

fragment ResolvedDepth depth_texel_fs(float4 position [[position]], depth2d<float> image [[texture(0)]])
{
    return {image.read(uint2(position.xy))};
}

static int4 pvrtc_colour(uint bits, bool second)
{
    // The first colour gives its lowest bit to the block's modulation mode: one blue bit less.
    const uint v = second ? bits >> 16 : bits & 0xfffe;
    if (v & 0x8000)
        return int4(v >> 10 & 31, v >> 5 & 31, second ? v & 31 : (v & 30) | (v >> 4 & 1), 15);
    const uint r = v >> 8 & 15, g = v >> 4 & 15, b = v & 15;
    return int4(r << 1 | r >> 3, g << 1 | g >> 3, second ? b << 1 | b >> 3 : b << 1 | b >> 2, (v >> 12 & 7) << 1);
}

fragment float4 pvrtc_decode_fs(float4 position [[position]], constant piano_video_codec& codec [[buffer(0)]],
                                texture2d<uint, access::read> blocks [[texture(0)]])
{
    const bool two_bits = codec.flags & PIANO_VIDEO_TWO_BITS;
    const PvrtcImage image{blocks, two_bits, int2(blocks.get_width(), blocks.get_height()), int2(two_bits ? 8 : 4, 4)};
    const int2 texel = int2(position.xy), corner = texel - image.extent / 2;
    const int2 base = corner >> int2(two_bits ? 3 : 2, 2), f = corner & (image.extent - 1);
    int4 first = 0, second = 0;
    for (int i = 0; i < 4; ++i) {
        const int2 side(i & 1, i >> 1);
        const int2 weight = select(image.extent - f, f, side != 0);
        const uint bits = image.block(base + side).y;
        first += pvrtc_colour(bits, false) * (weight.x * weight.y);
        second += pvrtc_colour(bits, true) * (weight.x * weight.y);
    }
    const int4 high = int4(int3(two_bits ? 2 : 1), two_bits ? 1 : 0), low = int4(int3(two_bits ? 7 : 6), two_bits ? 5 : 4);
    first = (first >> high) + (first >> low);
    second = (second >> high) + (second >> low);
    const int m = image.modulation(texel);
    const bool clear = m > 10;
    int4 value = (first * (8 - (clear ? 4 : m)) + second * (clear ? 4 : m)) / 8;
    if (clear)
        value.w = 0;
    return float4(float3(value.xyz) / 255.0f, codec.flags & PIANO_VIDEO_ALPHA ? value.w / 255.0f : 1.0f);
}
