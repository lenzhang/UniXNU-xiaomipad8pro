// SPDX-License-Identifier: MIT
// Host arithmetic and layout checks, with no device or Metal runtime.
#include "../gfx/DirectGraphicsXR.h"
#include "../gfx/DirectGraphicsPipeline.hpp"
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
[[maybe_unused]] static float4 floor(float4 x) { return __builtin_elementwise_floor(x); }
static float4 rint(float4 x) { return __builtin_elementwise_rint(x); }
static float4 clamp(float4 x, float lo, float hi)
{
    return __builtin_elementwise_min(__builtin_elementwise_max(x, (float4)lo), (float4)hi);
}
#include "codec.inc"
#include "range.inc"
#include "stock.inc"
#include "blend.inc"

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

using Pixel = std::array<float, 4>;
static Pixel clear_color(F f, double level)
{
    struct { double red, green, blue, alpha; } clear{level, level, level, level};
    const auto codec = tex::video_codec(f);
#include "clear.inc"
    return {float(clear.red), float(clear.green), float(clear.blue), float(clear.alpha)};
}

static void clears()
{
    static constexpr struct { F format; uint64_t bits, word; } stock[]{
#include "../rop/DirectClearMac.inc"
    };
    unsigned count = 0;
    for (const auto& [format, bits, word] : stock) {
        if (format != F::bgr10_xr && format != F::bgr10_xr_srgb) continue;
        const double value = std::bit_cast<double>(bits);
        const auto clear = clear_color(format, value);
        assert(store(format, std::bit_cast<float4>(clear)) == word);
        const auto packed = rop::pack_clear(format, {value, value, value, value});
        assert(packed[0] == (word & 0x3fffffff));
        ++count;
    }
    assert(count);
    printf("Saved Mac clears through companion and RB packer: %u\n", count);
}

// Run the actual blend routing and PM4 reference. For shader blends use
// the simulator's float arithmetic between the two XR clamps, then round
// to the half companion. This checks the math, not Mesa or ir3 emission.
static Pixel draw(F f, const ExtendedDraw& draw, Pixel dst, bool& shader)
{
    const auto codec = tex::video_codec(f).value();
    gfx::Options opts;
    opts.extended[0].range = directExtendedRange(codec);
    rop::RopState state{};
    state.color_attachment_count = 1;
    auto& b = state.blend.attachments[0];
    b = {true, draw.operation, draw.operation, draw.source, draw.destination, draw.source, draw.destination,
         uint8_t(codec.alpha ? 15 : 7)};
    blend_in_shader(opts, state.blend);
    const auto& out = opts.extended[0];
    shader = out.blends;
    assert(shader != b.blending_enabled);
    using B = rop::BlendFactor;
    using O = rop::BlendOperation;
    if (shader)
        b = {true, O(out.rgb_operation), O(out.alpha_operation), B(out.source_rgb), B(out.destination_rgb),
             B(out.source_alpha), B(out.destination_alpha), b.write_mask};
    const auto clamp_pixel = [&](Pixel p, bool written) {
        const auto limits = gfx_xr_limits(gfx_extended_range(out.range), written);
        for (int c = 0; c < 3; ++c) p[c] = std::clamp(p[c], limits.low, limits.high);
        p[3] = saturate(p[3]);
        return p;
    };
    state.color_formats[0] = shader ? rop::PixelFormat::RGBA32Float : rop::PixelFormat::RGBA16Float;
    state.blend.blend_color = clamp_pixel({3, -3, .5f, 2}, false);
    rop::RopRegisters registers;
    assert(rop::decode_rop_stream(rop::emit_rop_state(state), registers));
    const auto result = rop::simulate_rop_pixel(registers, {state.color_formats[0]}, 0,
        {.position = {}, .source = clamp_pixel(draw.color, !shader)},
        {.color = shader ? clamp_pixel(dst, false) : dst});
    assert(result.color_written);
    auto pixel = shader ? clamp_pixel(result.pixel.color, false) : result.pixel.color;
    for (float& v : pixel) v = float(_Float16(v));
    return pixel;
}

static void chains()
{
    unsigned hardware = 0, shaders = 0;
    float worst = 0, worst_held = 0;
    unsigned outside = 0;
    for (const auto& row : extended_reference()) {
        for (auto f : formats) {
            const auto codec = tex::video_codec(f).value();
            auto held = row.clear;
            if (!codec.alpha) held[3] = 1;
            for (const auto& step : row.draws) {
                bool shader;
                held = draw(f, step, held, shader);
                ++(shader ? shaders : hardware);
            }
            const auto word = store(f, std::bit_cast<float4>(held));
            // Check quantization independently of the fragment's float result.
            const auto packed = rop::pack_clear(f, {held[0], held[1], held[2], held[3]});
            if (codec.alpha)
                assert(word == (uint64_t(packed[1]) << 32 | packed[0]));
            else
                assert(word == (0xc0000000u | (packed[0] & 1023) << 20 | (packed[0] & 0xffc00) | packed[0] >> 20));
            const auto sampled = load(f, word);
            const auto& expected = row.result[directExtendedRange(codec) - 1];
            for (int c = 0; c < 4; ++c) {
                const float want = c == 3 && !codec.alpha ? 1 : expected[c];
                // DirectRenderTests applies .008 to the pre-quantization value.
                const float before = f == F::bgr10_xr_srgb && c != 3 ?
                    std::clamp(held[c], gfx_xr_minimum(true), gfx_xr_maximum(true)) : held[c];
                const float delta = std::abs(before - want);
                assert(delta <= .008f);
                worst_held = std::max(worst_held, delta);
                const float diff = std::abs(sampled[c] - want);
                if (diff > .008f) {
                    printf("Post-store delta: chain %td format %u channel %d got %f expected %f held %f\n",
                           &row - extended_reference().data(), tex::format_info(f).metal, c, sampled[c], want, held[c]);
                    ++outside;
                }
                worst = std::max(worst, diff);
            }
        }
    }
    assert(hardware && shaders);
    printf("Saved Mac chains: %zu format cases, %u ROP and %u shader-model draws, max error %.6f before "
           "and %.6f after quantization (%u outside .008 after)\n",
           extended_reference().size() * std::size(formats), hardware, shaders, worst_held, worst, outside);
}

static int composed()
{
    int failures = 0;
    for (F f : formats) {
        const auto& caps = tex::requireCaps(f);
        if (caps.sample != tex::Path::shader || caps.store != tex::Path::staged ||
            caps.filter != (caps.srgb ? tex::Path::staged : tex::Path::native)) {
            printf("MTL %u does not describe XR shader reads and staged stores\n", tex::format_info(f).metal);
            ++failures;
        }
    }
    for (F f : {F::bgra10_xr, F::bgra10_xr_srgb}) {
        const auto zero = store(f, {});
        const auto dirty = load(f, zero | 0x003f003f003f003full);
        for (int c = 0; c < 4; ++c) {
            if (dirty[c] != 0) {
                printf("MTL %u lane %d padding shifted black to %f\n", tex::format_info(f).metal, c, dirty[c]);
                ++failures;
            }
        }
        for (float a : {-1.f, 2.f}) {
            const auto code = store(f, float4{0, 0, 0, a}) >> 54;
            if (code != (a < 0 ? 384u : 894u)) {
                printf("MTL %u alpha %g stored as %llu\n", tex::format_info(f).metal, a, code);
                ++failures;
            }
        }
    }
    bool shader;
    using B = rop::BlendFactor;
    const auto f = F::bgr10_xr_srgb;
    const auto hi = draw(f, {{2, 0, 0, .5f}, B::One, B::Zero}, {0, 0, 0, 1}, shader);
    assert(!shader && hi[0] > 1.67f);
    const auto scaled = draw(f, {{2, 0, 0, .5f}, B::SourceAlpha, B::Zero}, hi, shader);
    if (shader || std::abs(scaled[0] - 639.f / 1020) > .001f) {
        printf("MTL 555 source-only blend %.6f, expected %.6f\n", scaled[0], 639.f / 1020);
        ++failures;
    }
    if (!failures) puts("Composed: 4 format routes, 8 padding lanes, 4 alpha extremes, 2 source-only blends");
    return failures;
}

int main(int argc, char**)
{
    scanout();
    for (F f : formats) {
        layout(f);
        ramps(f);
    }
    puts("XR10: 4096 ramp pixels, 4 pitched and tight layouts, 8 short spans, 6 scanout plans");
    clears();
    chains();
    if (argc > 1) return composed();
}
