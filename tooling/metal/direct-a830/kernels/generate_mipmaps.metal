// SPDX-License-Identifier: MIT
// Identical Metal Shading Language version of generate_mipmaps.comp for
// host-side Apple Metal reference execution against the Direct mock buffers.
#ifdef __METAL_VERSION__
#include <metal_stdlib>
using namespace metal;
#endif

struct MipmapParams {
    uint src_w;
    uint src_h;
    uint dst_w;
    uint dst_h;
    uint src_pitch_words;
    uint dst_pitch_words;
    uint format;
    uint reserved;
};

constant uint FMT_R8_UNORM      = 1u;
constant uint FMT_RG8_UNORM     = 2u;
constant uint FMT_RGBA8_UNORM   = 3u;
constant uint FMT_RGBA8_SRGB    = 4u;
constant uint FMT_BGR10A2_UNORM = 5u;
constant uint FMT_BGR10_XR      = 6u;
constant uint FMT_BGRA10_XR     = 7u;
constant uint FMT_R16_FLOAT     = 8u;
constant uint FMT_RG16_FLOAT    = 9u;
constant uint FMT_RGBA16_FLOAT  = 10u;
constant uint FMT_R32_FLOAT     = 11u;
constant uint FMT_RG32_FLOAT    = 12u;
constant uint FMT_RGBA32_FLOAT  = 13u;

static inline float srgb_to_linear(float c)
{
    float hi = pow(max((c + 0.055f) / 1.055f, 0.0001f), 2.4f);
    return c <= 0.04045f ? (c / 12.92f) : hi;
}

static inline float linear_to_srgb(float c)
{
    float x = clamp(c, 0.0f, 1.0f);
    float hi = 1.055f * pow(max(x, 0.0001f), 1.0f / 2.4f) - 0.055f;
    return x <= 0.0031308f ? (12.92f * x) : hi;
}

static inline uint pack_unorm(float v, float scale)
{
    return uint(clamp(floor(clamp(v, 0.0f, 1.0f) * scale + 0.5f), 0.0f, scale));
}

static inline float2 unpack_half2(uint w)
{
    return float2(as_type<half2>(w));
}

static inline uint pack_half2(float2 v)
{
    return as_type<uint>(half2(v));
}

static inline void axis_tap(uint i, uint big, uint small, thread uint& x0, thread uint& x1, thread float& t)
{
    uint num = (2u * i + 1u) * big - small;
    uint den = 2u * small;
    x0 = num / den;
    uint rem = num - x0 * den;
    t = float(rem) / float(den);
    x1 = min(x0 + 1u, big - 1u);
}

static inline float load_r8(device const uint* src_words, uint pitch, uint x, uint y)
{
    uint w = src_words[y * pitch + (x >> 2u)];
    return float((w >> ((x & 3u) * 8u)) & 0xffu) / 255.0f;
}

static inline float2 load_rg8(device const uint* src_words, uint pitch, uint x, uint y)
{
    uint w = src_words[y * pitch + (x >> 1u)];
    uint h = (w >> ((x & 1u) * 16u)) & 0xffffu;
    return float2(float(h & 0xffu), float((h >> 8u) & 0xffu)) / 255.0f;
}

static inline float load_r16f(device const uint* src_words, uint pitch, uint x, uint y)
{
    float2 h = unpack_half2(src_words[y * pitch + (x >> 1u)]);
    return (x & 1u) == 0u ? h.x : h.y;
}

static inline float4 unpack_rgba8(uint w)
{
    return float4(
        float(w & 0xffu),
        float((w >> 8u) & 0xffu),
        float((w >> 16u) & 0xffu),
        float((w >> 24u) & 0xffu)
    ) / 255.0f;
}

static inline float4 unpack_rgba8_srgb(uint w)
{
    float4 c = unpack_rgba8(w);
    return float4(srgb_to_linear(c.r), srgb_to_linear(c.g), srgb_to_linear(c.b), c.a);
}

static inline float4 unpack_bgr10a2(uint w)
{
    return float4(
        float(w & 0x3ffu) / 1023.0f,
        float((w >> 10u) & 0x3ffu) / 1023.0f,
        float((w >> 20u) & 0x3ffu) / 1023.0f,
        float((w >> 30u) & 0x3u) / 3.0f
    );
}

static inline float4 load_bgra10_xr(device const uint* src_words, uint base)
{
    uint w0 = src_words[base];
    uint w1 = src_words[base + 1u];
    return float4(
        float((w0 >> 6u) & 0x3ffu),
        float((w0 >> 22u) & 0x3ffu),
        float((w1 >> 6u) & 0x3ffu),
        float((w1 >> 22u) & 0x3ffu)
    ) / 1023.0f;
}

static inline float4 load_rgba16f(device const uint* src_words, uint base)
{
    return float4(unpack_half2(src_words[base]), unpack_half2(src_words[base + 1u]));
}

static inline float2 load_rg32f(device const uint* src_words, uint base)
{
    return float2(as_type<float>(src_words[base]), as_type<float>(src_words[base + 1u]));
}

static inline float4 load_rgba32f(device const uint* src_words, uint base)
{
    return float4(
        as_type<float>(src_words[base]),
        as_type<float>(src_words[base + 1u]),
        as_type<float>(src_words[base + 2u]),
        as_type<float>(src_words[base + 3u])
    );
}

#ifdef __METAL_VERSION__
kernel void generate_mipmaps(
    device const uint* src_words [[buffer(0)]],
    device uint* dst_words [[buffer(1)]],
    constant MipmapParams& p [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]])
#else
static void generate_mipmaps(const uint* src_words, uint* dst_words, const MipmapParams& p, uint2 gid)
#endif
{
    uint gx = gid.x;
    uint dy = gid.y;
    if (dy >= p.dst_h)
        return;

    uint y0, y1;
    float ty;
    axis_tap(dy, p.src_h, p.dst_h, y0, y1, ty);
    uint dst_row = dy * p.dst_pitch_words;

    if (p.format == FMT_R8_UNORM) {
        uint x_base = gx * 4u;
        if (x_base >= p.dst_w)
            return;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1;
                float tx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, tx);
                float top = mix(load_r8(src_words, p.src_pitch_words, x0, y0),
                                load_r8(src_words, p.src_pitch_words, x1, y0), tx);
                float bot = mix(load_r8(src_words, p.src_pitch_words, x0, y1),
                                load_r8(src_words, p.src_pitch_words, x1, y1), tx);
                packed |= pack_unorm(mix(top, bot, ty), 255.0f) << (k * 8u);
            }
        }
        dst_words[dst_row + gx] = packed;
        return;
    }

    if (p.format == FMT_RG8_UNORM) {
        uint x_base = gx * 2u;
        if (x_base >= p.dst_w)
            return;
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1;
                float tx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, tx);
                float2 top = mix(load_rg8(src_words, p.src_pitch_words, x0, y0),
                                 load_rg8(src_words, p.src_pitch_words, x1, y0), tx);
                float2 bot = mix(load_rg8(src_words, p.src_pitch_words, x0, y1),
                                 load_rg8(src_words, p.src_pitch_words, x1, y1), tx);
                float2 c = mix(top, bot, ty);
                uint rg = pack_unorm(c.r, 255.0f) | (pack_unorm(c.g, 255.0f) << 8u);
                packed |= rg << (k * 16u);
            }
        }
        dst_words[dst_row + gx] = packed;
        return;
    }

    if (p.format == FMT_R16_FLOAT) {
        uint x_base = gx * 2u;
        if (x_base >= p.dst_w)
            return;
        uint x0, x1;
        float tx;
        axis_tap(x_base, p.src_w, p.dst_w, x0, x1, tx);
        float v0 = mix(mix(load_r16f(src_words, p.src_pitch_words, x0, y0),
                           load_r16f(src_words, p.src_pitch_words, x1, y0), tx),
                       mix(load_r16f(src_words, p.src_pitch_words, x0, y1),
                           load_r16f(src_words, p.src_pitch_words, x1, y1), tx), ty);
        float v1 = 0.0f;
        if (x_base + 1u < p.dst_w) {
            axis_tap(x_base + 1u, p.src_w, p.dst_w, x0, x1, tx);
            v1 = mix(mix(load_r16f(src_words, p.src_pitch_words, x0, y0),
                         load_r16f(src_words, p.src_pitch_words, x1, y0), tx),
                     mix(load_r16f(src_words, p.src_pitch_words, x0, y1),
                         load_r16f(src_words, p.src_pitch_words, x1, y1), tx), ty);
        }
        dst_words[dst_row + gx] = pack_half2(float2(v0, v1));
        return;
    }

    if (gx >= p.dst_w)
        return;

    uint x0, x1;
    float tx;
    axis_tap(gx, p.src_w, p.dst_w, x0, x1, tx);
    uint r0 = y0 * p.src_pitch_words;
    uint r1 = y1 * p.src_pitch_words;

    if (p.format == FMT_RGBA8_UNORM) {
        float4 top = mix(unpack_rgba8(src_words[r0 + x0]), unpack_rgba8(src_words[r0 + x1]), tx);
        float4 bot = mix(unpack_rgba8(src_words[r1 + x0]), unpack_rgba8(src_words[r1 + x1]), tx);
        float4 c = mix(top, bot, ty);
        dst_words[dst_row + gx] =
            pack_unorm(c.r, 255.0f) | (pack_unorm(c.g, 255.0f) << 8u) |
            (pack_unorm(c.b, 255.0f) << 16u) | (pack_unorm(c.a, 255.0f) << 24u);
    } else if (p.format == FMT_RGBA8_SRGB) {
        float4 top = mix(unpack_rgba8_srgb(src_words[r0 + x0]), unpack_rgba8_srgb(src_words[r0 + x1]), tx);
        float4 bot = mix(unpack_rgba8_srgb(src_words[r1 + x0]), unpack_rgba8_srgb(src_words[r1 + x1]), tx);
        float4 c = mix(top, bot, ty);
        dst_words[dst_row + gx] =
            pack_unorm(linear_to_srgb(c.r), 255.0f) |
            (pack_unorm(linear_to_srgb(c.g), 255.0f) << 8u) |
            (pack_unorm(linear_to_srgb(c.b), 255.0f) << 16u) |
            (pack_unorm(c.a, 255.0f) << 24u);
    } else if (p.format == FMT_BGR10A2_UNORM || p.format == FMT_BGR10_XR) {
        float4 top = mix(unpack_bgr10a2(src_words[r0 + x0]), unpack_bgr10a2(src_words[r0 + x1]), tx);
        float4 bot = mix(unpack_bgr10a2(src_words[r1 + x0]), unpack_bgr10a2(src_words[r1 + x1]), tx);
        float4 c = mix(top, bot, ty);
        uint alpha = p.format == FMT_BGR10A2_UNORM ? (pack_unorm(c.a, 3.0f) << 30u) : 0u;
        dst_words[dst_row + gx] =
            pack_unorm(c.r, 1023.0f) | (pack_unorm(c.g, 1023.0f) << 10u) |
            (pack_unorm(c.b, 1023.0f) << 20u) | alpha;
    } else if (p.format == FMT_BGRA10_XR) {
        float4 top = mix(load_bgra10_xr(src_words, r0 + x0 * 2u), load_bgra10_xr(src_words, r0 + x1 * 2u), tx);
        float4 bot = mix(load_bgra10_xr(src_words, r1 + x0 * 2u), load_bgra10_xr(src_words, r1 + x1 * 2u), tx);
        float4 c = mix(top, bot, ty);
        uint base = dst_row + gx * 2u;
        dst_words[base] = (pack_unorm(c.r, 1023.0f) << 6u) | (pack_unorm(c.g, 1023.0f) << 22u);
        dst_words[base + 1u] = (pack_unorm(c.b, 1023.0f) << 6u) | (pack_unorm(c.a, 1023.0f) << 22u);
    } else if (p.format == FMT_RG16_FLOAT) {
        float2 top = mix(unpack_half2(src_words[r0 + x0]), unpack_half2(src_words[r0 + x1]), tx);
        float2 bot = mix(unpack_half2(src_words[r1 + x0]), unpack_half2(src_words[r1 + x1]), tx);
        dst_words[dst_row + gx] = pack_half2(mix(top, bot, ty));
    } else if (p.format == FMT_RGBA16_FLOAT) {
        float4 top = mix(load_rgba16f(src_words, r0 + x0 * 2u), load_rgba16f(src_words, r0 + x1 * 2u), tx);
        float4 bot = mix(load_rgba16f(src_words, r1 + x0 * 2u), load_rgba16f(src_words, r1 + x1 * 2u), tx);
        float4 c = mix(top, bot, ty);
        uint base = dst_row + gx * 2u;
        dst_words[base] = pack_half2(c.xy);
        dst_words[base + 1u] = pack_half2(c.zw);
    } else if (p.format == FMT_R32_FLOAT) {
        float top = mix(as_type<float>(src_words[r0 + x0]), as_type<float>(src_words[r0 + x1]), tx);
        float bot = mix(as_type<float>(src_words[r1 + x0]), as_type<float>(src_words[r1 + x1]), tx);
        dst_words[dst_row + gx] = as_type<uint>(mix(top, bot, ty));
    } else if (p.format == FMT_RG32_FLOAT) {
        float2 top = mix(load_rg32f(src_words, r0 + x0 * 2u), load_rg32f(src_words, r0 + x1 * 2u), tx);
        float2 bot = mix(load_rg32f(src_words, r1 + x0 * 2u), load_rg32f(src_words, r1 + x1 * 2u), tx);
        float2 c = mix(top, bot, ty);
        uint base = dst_row + gx * 2u;
        dst_words[base] = as_type<uint>(c.x);
        dst_words[base + 1u] = as_type<uint>(c.y);
    } else if (p.format == FMT_RGBA32_FLOAT) {
        float4 top = mix(load_rgba32f(src_words, r0 + x0 * 4u), load_rgba32f(src_words, r0 + x1 * 4u), tx);
        float4 bot = mix(load_rgba32f(src_words, r1 + x0 * 4u), load_rgba32f(src_words, r1 + x1 * 4u), tx);
        float4 c = mix(top, bot, ty);
        uint base = dst_row + gx * 4u;
        dst_words[base] = as_type<uint>(c.r);
        dst_words[base + 1u] = as_type<uint>(c.g);
        dst_words[base + 2u] = as_type<uint>(c.b);
        dst_words[base + 3u] = as_type<uint>(c.a);
    }
}
