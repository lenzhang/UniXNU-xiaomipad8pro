// SPDX-License-Identifier: MIT
// Host arithmetic and layout checks, with no device or Metal runtime.
#include "../gfx/DirectGraphicsXR.h"
#include "../gfx/air.h"
#include "../present/DirectScanoutPlanner.hpp"
#include "../rop/DirectClear.hpp"
#include "../rop/DirectRopStatePm4.hpp"
#include "../tex/FormatCaps.hpp"
#include "../tex/VideoFormats.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace piano::a830;
using F = tex::Format;
using float3 = float __attribute__((ext_vector_type(3)));
using float4 = float __attribute__((ext_vector_type(4)));
using half4 = _Float16 __attribute__((ext_vector_type(4)));
using int3 = int __attribute__((ext_vector_type(3)));

static float4 make_float4(float3 v, float a) { return {v.x, v.y, v.z, a}; }
static float4 make_float4(float v) { return (float4)v; }
static float3 abs(float3 x) { return __builtin_elementwise_abs(x); }
static float3 powr(float3 x, float p) { return {powf(x.x, p), powf(x.y, p), powf(x.z, p)}; }
static float3 copysign(float3 x, float3 y) { return __builtin_elementwise_copysign(x, y); }
static float3 select(float3 a, float3 b, int3 mask) { return mask ? b : a; }
static float saturate(float x) { return std::clamp(x, 0.f, 1.f); }
static float4 rint(float4 x) { return __builtin_elementwise_rint(x); }
static float4 clamp(float4 x, float lo, float hi)
{
    return __builtin_elementwise_min(__builtin_elementwise_max(x, (float4)lo), (float4)hi);
}
#include "codec.inc"
#include "range.inc"
#include "stock.inc"

constexpr F formats[]{F::bgr10_xr, F::bgra10_xr, F::bgr10_xr_srgb, F::bgra10_xr_srgb};
static piano_video_codec uniforms(F f)
{
    const auto codec = tex::video_codec(f).value();
    return {.kind = codec.kind, .flags = codec.flags};
}

static float light(unsigned code, bool gamma)
{
    const double x = (int(code) - 384) / 510.;
    if (!gamma) return float(x);
    return float(std::abs(x) <= .04045 ? x / 12.92 :
                 std::copysign(std::pow((std::abs(x) + .055) / 1.055, 2.4), x));
}

// The raw-plane ROP swaps R and B for BGR10A2. RGBA16 has no swap.
static uint64_t store(F f, float4 pixel)
{
    auto u = uniforms(f);
    const auto v = extended_encoded(u, __builtin_convertvector(
        __builtin_convertvector(pixel, half4), float4));
    if (u.kind == PIANO_VIDEO_XR)
        return lroundf(v.z * 1023) | lroundf(v.y * 1023) << 10 | lroundf(v.x * 1023) << 20 |
               lroundf(v.w * 3) << 30;
    uint64_t result = 0;
    for (unsigned c = 0; c < 4; ++c)
        result |= uint64_t(lroundf(v[c] * 65535)) << (16 * c);
    return result;
}

static float4 load(F f, uint64_t word)
{
    auto u = uniforms(f);
    float4 v{};
    if (u.kind == PIANO_VIDEO_XR) {
        for (unsigned c = 0; c < 3; ++c) v[2-c] = ((word >> (10*c)) & 1023) / 1023.f;
    } else {
        for (unsigned c = 0; c < 4; ++c) v[c] = ((word >> (16*c)) & 65535) / 65535.f;
    }
    return extended_decoded(u, v, 1);
}

static void ramps(F f)
{
    const auto u = uniforms(f);
    const bool wide = u.kind == PIANO_VIDEO_XR_WIDE;
    for (unsigned i = 0; i < 1024; ++i) {
        const unsigned b = i, g = (i * 509 + 384) % 1024, r = (i * 83 + 894) % 1024, a = 384 + i % 511;
        const uint64_t expected = wide ? uint64_t(b) << 6 | uint64_t(g) << 22 | uint64_t(r) << 38 | uint64_t(a) << 54 :
            0xc0000000u | b | (g << 10) | (r << 20);
        const bool gamma = u.flags & PIANO_VIDEO_SRGB;
        const float4 value{light(r, gamma), light(g, gamma), light(b, gamma), wide ? light(a, false) : 1.f};
        const auto decoded = load(f, expected);
        for (int c = 0; c < 4; ++c) assert(std::abs(value[c] - decoded[c]) < 2e-6f);
        assert(store(f, value) == expected && store(f, decoded) == expected);
    }
}

static void layout(F f)
{
    using namespace tex;
    const auto& caps = requireCaps(f);
    const auto codec = video_codec(f).value();
    assert(caps.render == Path::staged && caps.blend == Path::staged && codec.image == F::rgba16_float);
    assert(requireCaps(codec.raw[0]).rbSwap == !codec.alpha);
    const auto layout = TextureLayout::create({.format = f, .width = 17, .height = 5,
                                               .linear_import = LinearImport{192, 64}});
    const uint64_t end = 64 + 4 * 192 + 17 * caps.bytes;
    const auto bounded = layout.bounded(end);
    const auto d = pack_texture(bounded, {}, {0x10000, end}).sampled;
    assert(d[0] == 0x10040 && (d[6] & 0xffffff) == 8 * 192 && !(d[4] & 32));
    try { layout.bounded(end - 1); assert(false); } catch (const std::invalid_argument&) {}
    try { pack_texture(bounded, {}, {0x10000, end - 1}); assert(false); } catch (const std::invalid_argument&) {}
    const auto tight = TextureLayout::create({.format = f, .width = 17, .height = 5,
        .linear_import = LinearImport{.row_pitch = 17u * caps.bytes, .allow_repack = true}});
    assert(tight.needs_linear_repack());
}

static void scanout()
{
    using namespace present;
    Surface s{.width = 17, .height = 5, .bytes_per_row = 192, .alloc_size = 5*192, .plane_count = 1};
    for (auto code : {'w30r', '&w3r', 'w40a', '&w4a', 'BGRA', 'RGhA'}) {
        s.pixel_format = code;
        const auto p = plan(s, {17, 5, 128, 5*128}, {});
        if (code == 'BGRA') assert(p.action == Action::kDirectGpuOpaqueBgra8);
        else if (code == 'RGhA') assert(p.action == Action::kDirectGpuConvertRgba16f);
        else assert(tex::surfaceKey(code) && p.action == Action::kRefused &&
                    p.refusal == (code == '&w4a' ? Refusal::kWideGamut64 : Refusal::kUnknownFormat));
    }
}

int main()
{
    scanout();
    for (F f : formats) {
        layout(f);
        ramps(f);
        assert(directExtendedRange(*tex::video_codec(f)) != GFX_RANGE_NONE);
    }
    puts("XR10: 4096 ramp pixels, 4 pitched and tight layouts, 8 short spans, 6 scanout plans");
}
