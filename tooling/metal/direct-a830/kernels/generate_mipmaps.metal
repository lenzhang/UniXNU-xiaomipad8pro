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

constant uint FMT_R8_UNORM       = 1u;
constant uint FMT_RG8_UNORM      = 2u;
constant uint FMT_RGBA8_UNORM    = 3u;
constant uint FMT_RGBA8_SRGB     = 4u;
constant uint FMT_BGR10A2_UNORM  = 5u;
constant uint FMT_BGR10_XR       = 6u;
constant uint FMT_BGRA10_XR      = 7u;
constant uint FMT_R16_FLOAT      = 8u;
constant uint FMT_RG16_FLOAT     = 9u;
constant uint FMT_RGBA16_FLOAT   = 10u;
constant uint FMT_R32_FLOAT      = 11u;
constant uint FMT_RG32_FLOAT     = 12u;
constant uint FMT_RGBA32_FLOAT   = 13u;
constant uint FMT_R8_SRGB        = 14u;
constant uint FMT_RG8_SRGB       = 15u;
constant uint FMT_R8_SNORM       = 16u;
constant uint FMT_RG8_SNORM      = 17u;
constant uint FMT_RGBA8_SNORM    = 18u;
constant uint FMT_R16_UNORM      = 19u;
constant uint FMT_RG16_UNORM     = 20u;
constant uint FMT_RGBA16_UNORM   = 21u;
constant uint FMT_R16_SNORM      = 22u;
constant uint FMT_RG16_SNORM     = 23u;
constant uint FMT_RGBA16_SNORM   = 24u;
constant uint FMT_B5G6R5_UNORM   = 25u;
constant uint FMT_A1BGR5_UNORM   = 26u;
constant uint FMT_ABGR4_UNORM    = 27u;
constant uint FMT_BGR5A1_UNORM   = 28u;
constant uint FMT_RG11B10_FLOAT  = 29u;
constant uint FMT_RGB9E5_FLOAT   = 30u;
constant uint FMT_BGR10_XR_SRGB  = 31u;
constant uint FMT_BGRA10_XR_SRGB = 32u;
constant uint FMT_NEAREST_1B     = 33u;
constant uint FMT_NEAREST_2B     = 34u;
constant uint FMT_NEAREST_4B     = 35u;
constant uint FMT_NEAREST_8B     = 36u;
constant uint FMT_NEAREST_16B    = 37u;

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

static inline float xr_srgb_to_linear(float c)
{
    float a = c < 0.0f ? -c : c;
    float hi = pow((a + 0.055f) / 1.055f, 2.4f);
    float l = a <= 0.04045f ? (a / 12.92f) : hi;
    return c < 0.0f ? -l : l;
}

static inline float linear_to_xr_srgb(float c)
{
    float a = c < 0.0f ? -c : c;
    float hi = 1.055f * pow(max(a, 0.0001f), 1.0f / 2.4f) - 0.055f;
    float s = a <= 0.0031308f ? (12.92f * a) : hi;
    return c < 0.0f ? -s : s;
}

static inline uint pack_unorm(float v, float scale)
{
    return uint(clamp(floor(clamp(v, 0.0f, 1.0f) * scale + 0.5f), 0.0f, scale));
}

static inline float unpack_snorm8(uint b)
{
    int s = int(b & 0xffu);
    if (s >= 128)
        s -= 256;
    return max(float(s) / 127.0f, -1.0f);
}

static inline uint pack_snorm8(float v)
{
    int s = int(clamp(floor(clamp(v, -1.0f, 1.0f) * 127.0f + 0.5f), -127.0f, 127.0f));
    return uint(s) & 0xffu;
}

static inline float unpack_snorm16(uint u)
{
    int s = int(u & 0xffffu);
    if (s >= 32768)
        s -= 65536;
    return max(float(s) / 32767.0f, -1.0f);
}

static inline uint pack_snorm16(float v)
{
    int s = int(clamp(floor(clamp(v, -1.0f, 1.0f) * 32767.0f + 0.5f), -32767.0f, 32767.0f));
    return uint(s) & 0xffffu;
}

static inline uint pack_xr10(float v)
{
    return uint(clamp(floor(v * 510.0f + 384.5f), 0.0f, 1023.0f));
}

static inline float decode_fp11(uint bits)
{
    uint e = (bits >> 6u) & 0x1fu;
    uint m = bits & 0x3fu;
    if (e == 0u)
        return float(m) * (1.0f / 1048576.0f);
    if (e == 31u)
        return as_type<float>(0x7f800000u | (m << 17u));
    return as_type<float>(((e + 112u) << 23u) | (m << 17u));
}

static inline float decode_fp10(uint bits)
{
    uint e = (bits >> 5u) & 0x1fu;
    uint m = bits & 0x1fu;
    if (e == 0u)
        return float(m) * (1.0f / 524288.0f);
    if (e == 31u)
        return as_type<float>(0x7f800000u | (m << 18u));
    return as_type<float>(((e + 112u) << 23u) | (m << 18u));
}

static inline uint encode_fp11(float v)
{
    if (!(v > 0.0f))
        return 0u;
    if (v >= 65024.0f)
        return 0x7bfu;
    uint fb = as_type<uint>(v);
    int e = int((fb >> 23u) & 0xffu) - 127;
    if (e < -14)
        return min(uint(v * 1048576.0f), 0x3fu);
    return (uint(e + 15) << 6u) | ((fb & 0x7fffffu) >> 17u);
}

static inline uint encode_fp10(float v)
{
    if (!(v > 0.0f))
        return 0u;
    if (v >= 64512.0f)
        return 0x3dfu;
    uint fb = as_type<uint>(v);
    int e = int((fb >> 23u) & 0xffu) - 127;
    if (e < -14)
        return min(uint(v * 524288.0f), 0x1fu);
    return (uint(e + 15) << 5u) | ((fb & 0x7fffffu) >> 18u);
}

static inline float4 unpack_rg11b10(uint w)
{
    return float4(decode_fp11(w & 0x7ffu), decode_fp11((w >> 11u) & 0x7ffu),
                  decode_fp10((w >> 22u) & 0x3ffu), 0.0f);
}

static inline float4 unpack_rgb9e5(uint w)
{
    uint e = (w >> 27u) & 0x1fu;
    float scale = as_type<float>((e + 103u) << 23u);
    return float4(float(w & 0x1ffu) * scale, float((w >> 9u) & 0x1ffu) * scale,
                  float((w >> 18u) & 0x1ffu) * scale, 0.0f);
}

static inline uint pack_rgb9e5(float4 c)
{
    float r = clamp(c.r, 0.0f, 65408.0f);
    float g = clamp(c.g, 0.0f, 65408.0f);
    float b = clamp(c.b, 0.0f, 65408.0f);
    float mx = max(r, max(g, b));
    if (!(mx > 0.0f))
        return 0u;
    int exp_biased = max(int((as_type<uint>(mx) >> 23u) & 0xffu) - 127 + 16, 0);
    float inv_scale = as_type<float>(uint(151 - exp_biased) << 23u);
    if (floor(mx * inv_scale + 0.5f) >= 512.0f && exp_biased < 31) {
        exp_biased += 1;
        inv_scale *= 0.5f;
    }
    uint rm = min(511u, uint(floor(r * inv_scale + 0.5f)));
    uint gm = min(511u, uint(floor(g * inv_scale + 0.5f)));
    uint bm = min(511u, uint(floor(b * inv_scale + 0.5f)));
    return rm | (gm << 9u) | (bm << 18u) | (uint(exp_biased) << 27u);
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

static inline float4 unpack_bgr10_xr_srgb(uint w)
{
    return float4(
        xr_srgb_to_linear((float(w & 0x3ffu) - 384.0f) / 510.0f),
        xr_srgb_to_linear((float((w >> 10u) & 0x3ffu) - 384.0f) / 510.0f),
        xr_srgb_to_linear((float((w >> 20u) & 0x3ffu) - 384.0f) / 510.0f),
        1.0f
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

static inline float4 load_bgra10_xr_srgb(device const uint* src_words, uint base)
{
    uint w0 = src_words[base];
    uint w1 = src_words[base + 1u];
    return float4(
        xr_srgb_to_linear((float((w0 >> 6u) & 0x3ffu) - 384.0f) / 510.0f),
        xr_srgb_to_linear((float((w0 >> 22u) & 0x3ffu) - 384.0f) / 510.0f),
        xr_srgb_to_linear((float((w1 >> 6u) & 0x3ffu) - 384.0f) / 510.0f),
        (float((w1 >> 22u) & 0x3ffu) - 384.0f) / 510.0f
    );
}

static inline float4 unpack_rgba8_snorm(uint w)
{
    return float4(unpack_snorm8(w), unpack_snorm8(w >> 8u), unpack_snorm8(w >> 16u), unpack_snorm8(w >> 24u));
}

static inline float2 unpack_rg16_unorm(uint w)
{
    return float2(float(w & 0xffffu), float((w >> 16u) & 0xffffu)) / 65535.0f;
}

static inline float4 load_rgba16_unorm(device const uint* src_words, uint base)
{
    uint w0 = src_words[base];
    uint w1 = src_words[base + 1u];
    return float4(float(w0 & 0xffffu), float((w0 >> 16u) & 0xffffu),
                  float(w1 & 0xffffu), float((w1 >> 16u) & 0xffffu)) / 65535.0f;
}

static inline float2 unpack_rg16_snorm(uint w)
{
    return float2(unpack_snorm16(w), unpack_snorm16(w >> 16u));
}

static inline float4 load_rgba16_snorm(device const uint* src_words, uint base)
{
    uint w0 = src_words[base];
    uint w1 = src_words[base + 1u];
    return float4(unpack_snorm16(w0), unpack_snorm16(w0 >> 16u),
                  unpack_snorm16(w1), unpack_snorm16(w1 >> 16u));
}

static inline float4 unpack_packed16(uint u, uint fmt)
{
    if (fmt == FMT_B5G6R5_UNORM)
        return float4(float(u & 31u) / 31.0f, float((u >> 5u) & 63u) / 63.0f, float((u >> 11u) & 31u) / 31.0f, 0.0f);
    if (fmt == FMT_A1BGR5_UNORM)
        return float4(float(u & 1u), float((u >> 1u) & 31u) / 31.0f, float((u >> 6u) & 31u) / 31.0f, float((u >> 11u) & 31u) / 31.0f);
    if (fmt == FMT_ABGR4_UNORM)
        return float4(float(u & 15u) / 15.0f, float((u >> 4u) & 15u) / 15.0f, float((u >> 8u) & 15u) / 15.0f, float((u >> 12u) & 15u) / 15.0f);
    return float4(float(u & 31u) / 31.0f, float((u >> 5u) & 31u) / 31.0f, float((u >> 10u) & 31u) / 31.0f, float((u >> 15u) & 1u));
}

static inline uint pack_packed16(float4 c, uint fmt)
{
    if (fmt == FMT_B5G6R5_UNORM)
        return pack_unorm(c.r, 31.0f) | (pack_unorm(c.g, 63.0f) << 5u) | (pack_unorm(c.b, 31.0f) << 11u);
    if (fmt == FMT_A1BGR5_UNORM)
        return pack_unorm(c.r, 1.0f) | (pack_unorm(c.g, 31.0f) << 1u) | (pack_unorm(c.b, 31.0f) << 6u) | (pack_unorm(c.a, 31.0f) << 11u);
    if (fmt == FMT_ABGR4_UNORM)
        return pack_unorm(c.r, 15.0f) | (pack_unorm(c.g, 15.0f) << 4u) | (pack_unorm(c.b, 15.0f) << 8u) | (pack_unorm(c.a, 15.0f) << 12u);
    return pack_unorm(c.r, 31.0f) | (pack_unorm(c.g, 31.0f) << 5u) | (pack_unorm(c.b, 31.0f) << 10u) | (pack_unorm(c.a, 1.0f) << 15u);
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
    uint y_near = wy >= 128u ? y1 : y0;
    uint dst_row = dy * p.dst_pitch_words;
    uint pitch = p.src_pitch_words;

    if (p.format == FMT_R8_UNORM || p.format == FMT_R8_SRGB || p.format == FMT_R8_SNORM || p.format == FMT_NEAREST_1B) {
        uint x_base = gx * 4u;
        if (x_base >= p.dst_w)
            return;
        uint packed = 0u;
        for (uint k = 0u; k < 4u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1, wx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, wx);
                uint byte_val = 0u;
                if (p.format == FMT_R8_UNORM) {
                    uint q = filter_unorm8(load_u8(src_words, pitch, x0, y0), load_u8(src_words, pitch, x1, y0),
                                           load_u8(src_words, pitch, x0, y1), load_u8(src_words, pitch, x1, y1), wx, wy);
                    byte_val = store_unorm8(q);
                } else if (p.format == FMT_R8_SRGB) {
                    byte_val = srgb_channel(load_u8(src_words, pitch, x0, y0), load_u8(src_words, pitch, x1, y0),
                                            load_u8(src_words, pitch, x0, y1), load_u8(src_words, pitch, x1, y1), 0u, wx, wy);
                } else if (p.format == FMT_R8_SNORM) {
                    float fx = float(wx) / 256.0f;
                    float top = mix(unpack_snorm8(load_u8(src_words, pitch, x0, y0)),
                                    unpack_snorm8(load_u8(src_words, pitch, x1, y0)), fx);
                    float bot = mix(unpack_snorm8(load_u8(src_words, pitch, x0, y1)),
                                    unpack_snorm8(load_u8(src_words, pitch, x1, y1)), fx);
                    byte_val = pack_snorm8(mix(top, bot, fy));
                } else {
                    uint x_near = wx >= 128u ? x1 : x0;
                    byte_val = load_u8(src_words, pitch, x_near, y_near);
                }
                packed |= byte_val << (k * 8u);
            }
        }
        dst_words[dst_row + gx] = packed;
        return;
    }

    if (p.format == FMT_RG8_UNORM || p.format == FMT_RG8_SRGB || p.format == FMT_RG8_SNORM ||
        p.format == FMT_R16_FLOAT || p.format == FMT_R16_UNORM || p.format == FMT_R16_SNORM ||
        p.format == FMT_B5G6R5_UNORM || p.format == FMT_A1BGR5_UNORM || p.format == FMT_ABGR4_UNORM ||
        p.format == FMT_BGR5A1_UNORM || p.format == FMT_NEAREST_2B) {
        uint x_base = gx * 2u;
        if (x_base >= p.dst_w)
            return;
        if (p.format == FMT_R16_FLOAT) {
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
        uint packed = 0u;
        for (uint k = 0u; k < 2u; ++k) {
            uint px = x_base + k;
            if (px < p.dst_w) {
                uint x0, x1, wx;
                axis_tap(px, p.src_w, p.dst_w, x0, x1, wx);
                uint out16 = 0u;
                if (p.format == FMT_NEAREST_2B) {
                    uint x_near = wx >= 128u ? x1 : x0;
                    out16 = load_u16(src_words, pitch, x_near, y_near);
                } else {
                    uint t00 = load_u16(src_words, pitch, x0, y0), t01 = load_u16(src_words, pitch, x1, y0);
                    uint t10 = load_u16(src_words, pitch, x0, y1), t11 = load_u16(src_words, pitch, x1, y1);
                    float fx = float(wx) / 256.0f;
                    if (p.format == FMT_RG8_UNORM) {
                        out16 = unorm8_channel(t00, t01, t10, t11, 0u, wx, wy) |
                                (unorm8_channel(t00, t01, t10, t11, 8u, wx, wy) << 8u);
                    } else if (p.format == FMT_RG8_SRGB) {
                        out16 = srgb_channel(t00, t01, t10, t11, 0u, wx, wy) |
                                (srgb_channel(t00, t01, t10, t11, 8u, wx, wy) << 8u);
                    } else if (p.format == FMT_RG8_SNORM) {
                        float2 a00 = float2(unpack_snorm8(t00), unpack_snorm8(t00 >> 8u));
                        float2 a01 = float2(unpack_snorm8(t01), unpack_snorm8(t01 >> 8u));
                        float2 a10 = float2(unpack_snorm8(t10), unpack_snorm8(t10 >> 8u));
                        float2 a11 = float2(unpack_snorm8(t11), unpack_snorm8(t11 >> 8u));
                        float2 c = mix(mix(a00, a01, fx), mix(a10, a11, fx), fy);
                        out16 = pack_snorm8(c.x) | (pack_snorm8(c.y) << 8u);
                    } else if (p.format == FMT_R16_UNORM) {
                        float top = mix(float(t00), float(t01), fx);
                        float bot = mix(float(t10), float(t11), fx);
                        out16 = uint(clamp(floor(mix(top, bot, fy) + 0.5f), 0.0f, 65535.0f));
                    } else if (p.format == FMT_R16_SNORM) {
                        float top = mix(unpack_snorm16(t00), unpack_snorm16(t01), fx);
                        float bot = mix(unpack_snorm16(t10), unpack_snorm16(t11), fx);
                        out16 = pack_snorm16(mix(top, bot, fy));
                    } else {
                        float4 top = mix(unpack_packed16(t00, p.format), unpack_packed16(t01, p.format), fx);
                        float4 bot = mix(unpack_packed16(t10, p.format), unpack_packed16(t11, p.format), fx);
                        out16 = pack_packed16(mix(top, bot, fy), p.format);
                    }
                }
                packed |= out16 << (k * 16u);
            }
        }
        dst_words[dst_row + gx] = packed;
        return;
    }

    if (gx >= p.dst_w)
        return;

    uint x0, x1, wx;
    axis_tap(gx, p.src_w, p.dst_w, x0, x1, wx);
    float fx = float(wx) / 256.0f;
    uint x_near = wx >= 128u ? x1 : x0;
    uint r0 = y0 * pitch;
    uint r1 = y1 * pitch;
    uint rn = y_near * pitch;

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
    } else if (p.format == FMT_RGBA8_SNORM) {
        float4 top = mix(unpack_rgba8_snorm(src_words[r0 + x0]), unpack_rgba8_snorm(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_rgba8_snorm(src_words[r1 + x0]), unpack_rgba8_snorm(src_words[r1 + x1]), fx);
        float4 c = mix(top, bot, fy);
        dst_words[dst_row + gx] = pack_snorm8(c.r) | (pack_snorm8(c.g) << 8u) |
                                  (pack_snorm8(c.b) << 16u) | (pack_snorm8(c.a) << 24u);
    } else if (p.format == FMT_BGR10A2_UNORM || p.format == FMT_BGR10_XR) {
        float4 top = mix(unpack_bgr10a2(src_words[r0 + x0]), unpack_bgr10a2(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_bgr10a2(src_words[r1 + x0]), unpack_bgr10a2(src_words[r1 + x1]), fx);
        float4 c = mix(top, bot, fy);
        uint alpha = p.format == FMT_BGR10A2_UNORM ? (pack_unorm(c.a, 3.0f) << 30u) : 0u;
        dst_words[dst_row + gx] =
            pack_unorm(c.r, 1023.0f) | (pack_unorm(c.g, 1023.0f) << 10u) |
            (pack_unorm(c.b, 1023.0f) << 20u) | alpha;
    } else if (p.format == FMT_BGR10_XR_SRGB) {
        float4 top = mix(unpack_bgr10_xr_srgb(src_words[r0 + x0]), unpack_bgr10_xr_srgb(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_bgr10_xr_srgb(src_words[r1 + x0]), unpack_bgr10_xr_srgb(src_words[r1 + x1]), fx);
        float4 c = mix(top, bot, fy);
        dst_words[dst_row + gx] =
            pack_xr10(linear_to_xr_srgb(c.r)) |
            (pack_xr10(linear_to_xr_srgb(c.g)) << 10u) |
            (pack_xr10(linear_to_xr_srgb(c.b)) << 20u) | (3u << 30u);
    } else if (p.format == FMT_BGRA10_XR) {
        float4 top = mix(load_bgra10_xr(src_words, r0 + x0 * 2u), load_bgra10_xr(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_bgra10_xr(src_words, r1 + x0 * 2u), load_bgra10_xr(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = (pack_unorm(c.r, 1023.0f) << 6u) | (pack_unorm(c.g, 1023.0f) << 22u);
        dst_words[base + 1u] = (pack_unorm(c.b, 1023.0f) << 6u) | (pack_unorm(c.a, 1023.0f) << 22u);
    } else if (p.format == FMT_BGRA10_XR_SRGB) {
        float4 top = mix(load_bgra10_xr_srgb(src_words, r0 + x0 * 2u), load_bgra10_xr_srgb(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_bgra10_xr_srgb(src_words, r1 + x0 * 2u), load_bgra10_xr_srgb(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = (pack_xr10(linear_to_xr_srgb(c.r)) << 6u) | (pack_xr10(linear_to_xr_srgb(c.g)) << 22u);
        dst_words[base + 1u] = (pack_xr10(linear_to_xr_srgb(c.b)) << 6u) | (pack_xr10(c.a) << 22u);
    } else if (p.format == FMT_RG16_UNORM) {
        float2 top = mix(unpack_rg16_unorm(src_words[r0 + x0]), unpack_rg16_unorm(src_words[r0 + x1]), fx);
        float2 bot = mix(unpack_rg16_unorm(src_words[r1 + x0]), unpack_rg16_unorm(src_words[r1 + x1]), fx);
        float2 c = mix(top, bot, fy);
        dst_words[dst_row + gx] = pack_unorm(c.x, 65535.0f) | (pack_unorm(c.y, 65535.0f) << 16u);
    } else if (p.format == FMT_RGBA16_UNORM) {
        float4 top = mix(load_rgba16_unorm(src_words, r0 + x0 * 2u), load_rgba16_unorm(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_rgba16_unorm(src_words, r1 + x0 * 2u), load_rgba16_unorm(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = pack_unorm(c.r, 65535.0f) | (pack_unorm(c.g, 65535.0f) << 16u);
        dst_words[base + 1u] = pack_unorm(c.b, 65535.0f) | (pack_unorm(c.a, 65535.0f) << 16u);
    } else if (p.format == FMT_RG16_SNORM) {
        float2 top = mix(unpack_rg16_snorm(src_words[r0 + x0]), unpack_rg16_snorm(src_words[r0 + x1]), fx);
        float2 bot = mix(unpack_rg16_snorm(src_words[r1 + x0]), unpack_rg16_snorm(src_words[r1 + x1]), fx);
        float2 c = mix(top, bot, fy);
        dst_words[dst_row + gx] = pack_snorm16(c.x) | (pack_snorm16(c.y) << 16u);
    } else if (p.format == FMT_RGBA16_SNORM) {
        float4 top = mix(load_rgba16_snorm(src_words, r0 + x0 * 2u), load_rgba16_snorm(src_words, r0 + x1 * 2u), fx);
        float4 bot = mix(load_rgba16_snorm(src_words, r1 + x0 * 2u), load_rgba16_snorm(src_words, r1 + x1 * 2u), fx);
        float4 c = mix(top, bot, fy);
        uint base = dst_row + gx * 2u;
        dst_words[base] = pack_snorm16(c.r) | (pack_snorm16(c.g) << 16u);
        dst_words[base + 1u] = pack_snorm16(c.b) | (pack_snorm16(c.a) << 16u);
    } else if (p.format == FMT_RG11B10_FLOAT) {
        float4 top = mix(unpack_rg11b10(src_words[r0 + x0]), unpack_rg11b10(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_rg11b10(src_words[r1 + x0]), unpack_rg11b10(src_words[r1 + x1]), fx);
        float4 c = mix(top, bot, fy);
        dst_words[dst_row + gx] = encode_fp11(c.r) | (encode_fp11(c.g) << 11u) | (encode_fp10(c.b) << 22u);
    } else if (p.format == FMT_RGB9E5_FLOAT) {
        float4 top = mix(unpack_rgb9e5(src_words[r0 + x0]), unpack_rgb9e5(src_words[r0 + x1]), fx);
        float4 bot = mix(unpack_rgb9e5(src_words[r1 + x0]), unpack_rgb9e5(src_words[r1 + x1]), fx);
        dst_words[dst_row + gx] = pack_rgb9e5(mix(top, bot, fy));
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
    } else if (p.format == FMT_NEAREST_4B) {
        dst_words[dst_row + gx] = src_words[rn + x_near];
    } else if (p.format == FMT_NEAREST_8B) {
        uint sbase = rn + x_near * 2u;
        uint dbase = dst_row + gx * 2u;
        dst_words[dbase] = src_words[sbase];
        dst_words[dbase + 1u] = src_words[sbase + 1u];
    } else if (p.format == FMT_NEAREST_16B) {
        uint sbase = rn + x_near * 4u;
        uint dbase = dst_row + gx * 4u;
        dst_words[dbase] = src_words[sbase];
        dst_words[dbase + 1u] = src_words[sbase + 1u];
        dst_words[dbase + 2u] = src_words[sbase + 2u];
        dst_words[dbase + 3u] = src_words[sbase + 3u];
    }
}
