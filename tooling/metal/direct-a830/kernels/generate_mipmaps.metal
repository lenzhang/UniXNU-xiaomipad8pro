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

// float(1 / c) correctly rounded, in integer arithmetic (c = 1..16384), so the
// child-centre coordinate below does not depend on the device's divide.
static inline float rcp_f32(uint c)
{
    uint msb = 31u - clz(c);
    if ((c & (c - 1u)) == 0u)
        return as_type<float>((127u - msb) << 23u);
    uint e = msb + 1u;
    uint a = 1u << (7u + e); // 2^(23 + e) / 2^16
    uint qh = a / c;
    uint t = (a - qh * c) << 16u;
    uint q = (qh << 16u) + t / c;
    uint rem = t - (t / c) * c;
    return as_type<float>(((127u - e) << 23u) + (q + (2u * rem > c ? 1u : 0u) - 0x800000u));
}

// Apple's generateMipmapsForTexture: is a hardware bilinear sample of the parent
// at each child centre (measured on an Apple M5 Pro, 2026-12-15, bit-exact for
// UNORM8 at every level of odd chains up to 16383 wide):
// uv = float(i + 0.5) * float(1 / child), u = float(uv * parent), x0 = floor(u - 0.5),
// and the x1 weight is frac(u - 0.5) rounded half up to 1/256. Even sizes give
// 128: the exact 2x2 box. Odd sizes shift the 2x2 footprint across the parent.
static inline void axis_tap(uint i, uint parent, uint child, thread uint& x0, thread uint& x1, thread uint& w)
{
    float uv = (float(i) + 0.5f) * rcp_f32(child);
    float u = uv * float(parent);
    // floor(u * 256 - 127.5) from the bits of u (0.5 <= u < 16384), exactly.
    uint b = as_type<uint>(u);
    uint sh = 142u - (b >> 23u);
    uint m = (b & 0x7fffffu) | 0x800000u;
    uint fixed_u = (m - (255u << (sh - 1u))) >> sh;
    x0 = fixed_u >> 8u;
    w = fixed_u & 255u;
    x1 = min(x0 + 1u, parent - 1u);
}

// 8-bit UNORM: the sampler result keeps 12 bits (scale 4080 = 255 * 16), rounded half up.
static inline uint filter_unorm8(uint a00, uint a01, uint a10, uint a11, uint wx, uint wy)
{
    uint top = a00 * (256u - wx) + a01 * wx;
    uint bot = a10 * (256u - wx) + a11 * wx;
    return (top * (256u - wy) + bot * wy + 2048u) >> 12u;
}

// The store rounds float(q / 4080) half up to 8 bits. At a tie (q % 16 == 8) that
// float lies just above the half below 128 and just below it from 128 on.
static inline uint store_unorm8(uint q)
{
    uint k = q >> 4u;
    uint r = q & 15u;
    return k + ((r > 8u || (r == 8u && k < 128u)) ? 1u : 0u);
}

static inline uint unorm8_channel(uint w00, uint w01, uint w10, uint w11, uint shift, uint wx, uint wy)
{
    return store_unorm8(filter_unorm8((w00 >> shift) & 0xffu, (w01 >> shift) & 0xffu,
                                      (w10 >> shift) & 0xffu, (w11 >> shift) & 0xffu, wx, wy));
}

// sRGB texels decode to 12-bit linear (scale 4095) before filtering.
static inline uint srgb_decode12(uint v)
{
    // Both lie within 0.005 of a rounding edge; pin them against pow error.
    if (v == 34u)
        return 66u;
    if (v == 80u)
        return 329u;
    return uint(floor(srgb_to_linear(float(v) / 255.0f) * 4095.0f + 0.5f));
}

// The filtered 12-bit linear value encodes to 8-bit sRGB rounded half up, except
// that Apple's encoder rounds up these four, each within 0.0007 below the half.
static inline uint srgb_encode8(uint q)
{
    uint k = uint(floor(linear_to_srgb(float(q) / 4095.0f) * 255.0f + 0.5f));
    return k + ((q == 804u || q == 1371u || q == 2121u || q == 2569u) ? 1u : 0u);
}

static inline uint srgb_channel(uint w00, uint w01, uint w10, uint w11, uint shift, uint wx, uint wy)
{
    uint top = srgb_decode12((w00 >> shift) & 0xffu) * (256u - wx) + srgb_decode12((w01 >> shift) & 0xffu) * wx;
    uint bot = srgb_decode12((w10 >> shift) & 0xffu) * (256u - wx) + srgb_decode12((w11 >> shift) & 0xffu) * wx;
    return srgb_encode8((top * (256u - wy) + bot * wy + 32768u) >> 16u);
}

static inline uint load_u8(device const uint* src_words, uint pitch, uint x, uint y)
{
    return (src_words[y * pitch + (x >> 2u)] >> ((x & 3u) * 8u)) & 0xffu;
}

static inline uint load_u16(device const uint* src_words, uint pitch, uint x, uint y)
{
    return (src_words[y * pitch + (x >> 1u)] >> ((x & 1u) * 16u)) & 0xffffu;
}

static inline float load_r16f(device const uint* src_words, uint pitch, uint x, uint y)
{
    float2 h = unpack_half2(src_words[y * pitch + (x >> 1u)]);
    return (x & 1u) == 0u ? h.x : h.y;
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

    uint y0, y1, wy;
    axis_tap(dy, p.src_h, p.dst_h, y0, y1, wy);
    float fy = float(wy) / 256.0f;
    uint dst_row = dy * p.dst_pitch_words;
    uint pitch = p.src_pitch_words;

    if (p.format == FMT_R8_UNORM) {
        uint x_base = gx * 4u;
        if (x_base >= p.dst_w)
            return;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1, wx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, wx);
                uint q = filter_unorm8(load_u8(src_words, pitch, x0, y0), load_u8(src_words, pitch, x1, y0),
                                       load_u8(src_words, pitch, x0, y1), load_u8(src_words, pitch, x1, y1), wx, wy);
                packed |= store_unorm8(q) << (k * 8u);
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
                uint x0, x1, wx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, wx);
                uint t00 = load_u16(src_words, pitch, x0, y0), t01 = load_u16(src_words, pitch, x1, y0);
                uint t10 = load_u16(src_words, pitch, x0, y1), t11 = load_u16(src_words, pitch, x1, y1);
                uint rg = unorm8_channel(t00, t01, t10, t11, 0u, wx, wy) |
                          (unorm8_channel(t00, t01, t10, t11, 8u, wx, wy) << 8u);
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
        float v0 = 0.0f, v1 = 0.0f;
        for (uint k = 0u; k < 2u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1, wx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, wx);
                float fx = float(wx) / 256.0f;
                float v = mix(mix(load_r16f(src_words, pitch, x0, y0), load_r16f(src_words, pitch, x1, y0), fx),
                              mix(load_r16f(src_words, pitch, x0, y1), load_r16f(src_words, pitch, x1, y1), fx), fy);
                if (k == 0u)
                    v0 = v;
                else
                    v1 = v;
            }
        }
        dst_words[dst_row + gx] = pack_half2(float2(v0, v1));
        return;
    }

    if (gx >= p.dst_w)
        return;

    uint x0, x1, wx;
    axis_tap(gx, p.src_w, p.dst_w, x0, x1, wx);
    float fx = float(wx) / 256.0f;
    uint r0 = y0 * pitch;
    uint r1 = y1 * pitch;

    if (p.format == FMT_RGBA8_UNORM || p.format == FMT_RGBA8_SRGB) {
        uint t00 = src_words[r0 + x0], t01 = src_words[r0 + x1];
        uint t10 = src_words[r1 + x0], t11 = src_words[r1 + x1];
        uint alpha = unorm8_channel(t00, t01, t10, t11, 24u, wx, wy) << 24u;
        if (p.format == FMT_RGBA8_UNORM) {
            dst_words[dst_row + gx] = unorm8_channel(t00, t01, t10, t11, 0u, wx, wy) |
                                      (unorm8_channel(t00, t01, t10, t11, 8u, wx, wy) << 8u) |
                                      (unorm8_channel(t00, t01, t10, t11, 16u, wx, wy) << 16u) | alpha;
        } else {
            dst_words[dst_row + gx] = srgb_channel(t00, t01, t10, t11, 0u, wx, wy) |
                                      (srgb_channel(t00, t01, t10, t11, 8u, wx, wy) << 8u) |
                                      (srgb_channel(t00, t01, t10, t11, 16u, wx, wy) << 16u) | alpha;
        }
    } else if (p.format == FMT_BGR10A2_UNORM || p.format == FMT_BGR10_XR) {
        float4 top = mix(unpack_bgr10a2(src_words[r0 + x0]), unpack_bgr10a2(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_bgr10a2(src_words[r1 + x0]), unpack_bgr10a2(src_words[r1 + x1]), fx);
        float4 c = mix(top, bot, fy);
        uint alpha = p.format == FMT_BGR10A2_UNORM ? (pack_unorm(c.a, 3.0f) << 30u) : 0u;
        dst_words[dst_row + gx] =
            pack_unorm(c.r, 1023.0f) | (pack_unorm(c.g, 1023.0f) << 10u) |
            (pack_unorm(c.b, 1023.0f) << 20u) | alpha;
    } else if (p.format == FMT_BGRA10_XR) {
        float4 top = mix(load_bgra10_xr(src_words, r0 + x0 * 2u), load_bgra10_xr(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_bgra10_xr(src_words, r1 + x0 * 2u), load_bgra10_xr(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = (pack_unorm(c.r, 1023.0f) << 6u) | (pack_unorm(c.g, 1023.0f) << 22u);
        dst_words[base + 1u] = (pack_unorm(c.b, 1023.0f) << 6u) | (pack_unorm(c.a, 1023.0f) << 22u);
    } else if (p.format == FMT_RG16_FLOAT) {
        float2 top = mix(unpack_half2(src_words[r0 + x0]), unpack_half2(src_words[r0 + x1]), fx);
        float2 bot = mix(unpack_half2(src_words[r1 + x0]), unpack_half2(src_words[r1 + x1]), fx);
        dst_words[dst_row + gx] = pack_half2(mix(top, bot, fy));
    } else if (p.format == FMT_RGBA16_FLOAT) {
        float4 top = mix(load_rgba16f(src_words, r0 + x0 * 2u), load_rgba16f(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_rgba16f(src_words, r1 + x0 * 2u), load_rgba16f(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = pack_half2(c.xy);
        dst_words[base + 1u] = pack_half2(c.zw);
    } else if (p.format == FMT_R32_FLOAT) {
        float top = mix(as_type<float>(src_words[r0 + x0]), as_type<float>(src_words[r0 + x1]), fx);
        float bot = mix(as_type<float>(src_words[r1 + x0]), as_type<float>(src_words[r1 + x1]), fx);
        dst_words[dst_row + gx] = as_type<uint>(mix(top, bot, fy));
    } else if (p.format == FMT_RG32_FLOAT) {
        float2 top = mix(load_rg32f(src_words, r0 + x0 * 2u), load_rg32f(src_words, r0 + x1 * 2u), fx);
        float2 bot = mix(load_rg32f(src_words, r1 + x0 * 2u), load_rg32f(src_words, r1 + x1 * 2u), fx);
        float2 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = as_type<uint>(c.x);
        dst_words[base + 1u] = as_type<uint>(c.y);
    } else if (p.format == FMT_RGBA32_FLOAT) {
        float4 top = mix(load_rgba32f(src_words, r0 + x0 * 4u), load_rgba32f(src_words, r0 + x1 * 4u), fx);
        float4 bot = mix(load_rgba32f(src_words, r1 + x0 * 4u), load_rgba32f(src_words, r1 + x1 * 4u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 4u;
        dst_words[base] = as_type<uint>(c.r);
        dst_words[base + 1u] = as_type<uint>(c.g);
        dst_words[base + 2u] = as_type<uint>(c.b);
        dst_words[base + 3u] = as_type<uint>(c.a);
    }
}
