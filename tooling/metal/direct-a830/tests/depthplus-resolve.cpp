// SPDX-License-Identifier: MIT
// Built by depthplus.py. A row-addressed host stand-in at the FDL boundary
// exercises Transfer's actual aspect and wide-sample code, not GPU swizzling.
#include "../render/DirectAttachment.hpp"
#include "../render/DirectDepthResolve.hpp"
#include "../tex/FormatCaps.hpp"
#include "../MappedCopy.hpp"
#include <bit>
#include <cassert>
#include <cstdio>
#include <cmath>

using namespace piano::a830;
using namespace piano::a830::render;
using F = tex::Format;
using P = rop::PixelFormat;
using T = tiler::Format;
using A = tex::Aspect;
using std::min, std::max;
namespace native = piano::a830;
using MTLSamplePosition = SamplePosition;
constexpr unsigned MTLPixelFormatInvalid = 0;
struct MTLRenderPipelineDescriptor { unsigned depthAttachmentPixelFormat, stencilAttachmentPixelFormat; };
static unsigned u32(unsigned x) { return x; }

struct fdl_layout { unsigned format, cpp, pitch0, nr_samples; };
constexpr unsigned FDL_MACROTILE_8_CHANNEL = 8;
struct fdl_ubwc_config { unsigned a, b, c; };
namespace piano::a830::detail {
unsigned mesa_format(PixelFormat f) { return unsigned(f); }
}
void fdl6_memcpy_linear_to_tiled(unsigned x, unsigned y, unsigned w, unsigned h,
    char* dst, char* src, const fdl_layout* l, int, unsigned bytes, const fdl_ubwc_config*)
{
    assert(h == 1 && w * l->cpp == bytes && (x + w) * l->cpp <= l->pitch0);
    std::memcpy(dst + y * l->pitch0 + x * l->cpp, src, bytes);
}
void fdl6_memcpy_tiled_to_linear(unsigned x, unsigned y, unsigned w, unsigned h,
    char* dst, char* src, const fdl_layout* l, int, unsigned bytes, const fdl_ubwc_config*)
{
    assert(h == 1 && w * l->cpp == bytes && (x + w) * l->cpp <= l->pitch0);
    std::memcpy(dst, src + y * l->pitch0 + x * l->cpp, bytes);
}

struct uint2 { unsigned x, y; };
struct float4 { uint2 xy; };
struct piano_video_codec { unsigned plane; };
template<class V> struct depth2d_ms {
    std::span<V> values;
    unsigned get_num_samples() const { return unsigned(values.size()); }
    V read(uint2 p, unsigned i) const {
        assert(p.x == 13 && p.y == 9 && i < values.size());
        return values[i];
    }
};
template<class V> struct depth2d {
    V value;
    V read(uint2 p) const { assert(p.x == 13 && p.y == 9); return value; }
};
#include "depthplus-inline.hpp"

// Adjacent desk3 smoke rows 13 and 14. Host proxies only: check the
// widened pair, a sample at every standard position and the two copy draws.
static void beside_stencil(unsigned n, const MTLSamplePosition* pos)
{
    MTLRenderPipelineDescriptor smoke{250, 253};
    const auto format = directPipelineDepthFormat(&smoke);
    assert(format == 252);
    tiler::Pass pass{.width = 32, .height = 32, .samples = n};
    pass.depth.emplace().format = native_format(attachment_format(format, A::depth));
    pass.stencil.emplace().format = native_format(stencil_format(smoke.stencilAttachmentPixelFormat));
    assert(pass.depth->format == T::Depth32Float && pass.stencil->format == T::Stencil8);
    const auto plan = tiler::plan(pass);
    assert(plan && !plan->use_sysmem);
    const auto& depth = plan->planes[8];
    const auto& stencil = plan->planes[9];
    assert(depth.bytes_per_pixel == 4 * n && stencil.bytes_per_pixel == n);
    assert(depth.offset + depth.bytes <= stencil.offset);
    assert(stencil.offset + stencil.bytes <= tiler::carve().depth);
    smoke.stencilAttachmentPixelFormat = 0;
    assert(directPipelineDepthFormat(&smoke) == 250);

    rop::RopState state{};
    state.rasterizer.sample_count = rop::SampleCount(n);
    state.depth_stencil_format = P::Depth32Float_Stencil8;
    state.depth_stencil.depth_compare_function = rop::CompareFunction::Less;
    state.depth_stencil.has_front_face_stencil = true;
    rop::RopRegisters wide{}, narrow{};
    assert(rop::decode_rop_stream(rop::emit_rop_state(state), wide));
    state.depth_stencil_format = P::Depth16Unorm;
    state.depth_stencil = {};
    assert(rop::decode_rop_stream(rop::emit_rop_state(state), narrow));
    std::array<float, 8> values{};
    for (unsigned i = 0; i < n; ++i)
        values[i] = (32768 + i * 997) / 65535.f;
    const auto transfer = [&](unsigned i) {
        constexpr float4 pixel{{13, 9}};
        return n == 1 ? depth_texel_fs(pixel, {values[0]}).value :
            depth_samples_fs(pixel, i, {std::span(values).first(n)}).value;
    };
    for (unsigned i = 0; i < n; ++i) {
        const float old = transfer(i);
        const float z = pos[i].x;
        const auto ref = uint8_t(70 + i);
        const auto result = rop::simulate_rop_pixel(wide, {.depth_stencil_format = P::Depth32Float_Stencil8},
            0, {.position = {2 * z - 1, 1 - 2 * pos[i].y, z}, .sample = i}, {.depth = old, .stencil = ref});
        assert(result.pixel.stencil == ref && result.depth_written == (z < old));
        values[i] = result.pixel.depth;
        const auto stored = rop::simulate_rop_pixel(narrow, {.depth_stencil_format = P::Depth16Unorm},
            0, {.position = {0, 0, transfer(i)}, .sample = i}, {});
        assert(stored.depth_written && stored.pixel.depth == std::round(min(z, old) * 65535.f) / 65535.f);
    }
    if (n == 4 || n == 1)
        std::printf("host proxy cap.family.zs.d16.s8.%ux OK\n", n);
}

static void patterns(unsigned n)
{
    // Standard offsets in sixteenths, y in the high nibble.
    constexpr uint64_t patterns[] = {0x88, 0x44cc, 0xeaA26e26, 0x1ffb71d3359db759ull};
    MTLSamplePosition pos[9]{};
    pos[n] = {-1, -1};
    positions(pos, n);
    const auto packed = patterns[std::countr_zero(n)];
    for (unsigned i = 0; i < n; ++i) {
        const auto xy = packed >> (8 * i);
        assert(pos[i].x * 16 == (xy & 15) && pos[i].y * 16 == ((xy >> 4) & 15));
    }
    assert(pos[n].x == -1 && pos[n].y == -1);
    beside_stencil(n, pos);
    for (unsigned f : {255, 262}) {
        MTLRenderPipelineDescriptor stencil{0, f};
        assert(directPipelineDepthFormat(&stencil) == 255 && stencil_format(f) == P::Depth24Unorm_Stencil8);
    }

    // Samples deliberately differ. The first is interior for 4x/8x.
    std::array<float, 8> z{.5f, .25f, .875f, .375f, .0625f, .75f, .9375f, .125f};
    depth2d_ms<float> src{std::span(z).first(n)};
    constexpr float4 pixel{{13, 9}};
    for (unsigned i = 0; i < n; ++i) {
        const auto value = n == 1 ? depth_texel_fs(pixel, {z[i]}) : depth_samples_fs(pixel, i, src);
        assert(value.value == z[i]);
    }
    if (n > 1) {
        assert(depth_resolve_fs(pixel, {0}, src).value == z[0]);
        assert(depth_resolve_fs(pixel, {1}, src).value == *std::min_element(z.begin(), z.begin() + n));
        assert(depth_resolve_fs(pixel, {2}, src).value == *std::max_element(z.begin(), z.begin() + n));
    }
}

static void copy_back(unsigned n)
{
    using namespace piano::a830::render::detail;
    const auto orig = tex::TextureLayout::create({.format = F::depth24_stencil8,
        .type = tex::TextureType::d2_array, .width = 131, .height = 51, .layers = 4, .samples = n});
    const auto local = tex::TextureLayout::create({.format = F::depth24_stencil8,
        .type = tex::TextureType::d2_array, .width = 57, .height = 41, .layers = 2, .samples = n});
    const auto sub = orig.subresource(0, 1);
    const auto pitch = sub.row_pitch;
    const auto stride = sub.stride;
    const uint64_t bytes = uint64_t(pitch) * 48;
    assert(packed_fits(local, pitch, stride, bytes, stride + bytes));
    assert(!packed_fits(local, pitch, stride, bytes, stride + bytes - 1));
    assert(!packed_fits(local, pitch, stride, bytes - 1, stride + bytes));
    assert(!packed_fits(local, pitch, bytes - 1, bytes, stride + bytes));
    assert(!packed_fits(local, pitch - 4, stride, bytes, stride + bytes));
    const tiler::Rect area{5, 3, 51, 37};
    const auto region = [&](const auto& layout, unsigned layer) {
        return tex::Transfer::region(layout, 0, layer, area.x, area.y, 0, area.width, area.height, 1);
    };
    std::vector<std::byte> target(orig.size_bytes(), std::byte{0x5a}), scratch(local.size_bytes());
    const size_t lanes = n * area.width * area.height;
    std::vector<uint32_t> values(lanes), row(lanes);
    for (unsigned layer : {0, 1}) {
        for (unsigned j = 0; j < lanes; ++j)
            values[j] = (j + 1 + layer * 100000) | ((j + 7 + layer) << 24);
        region(orig, layer + 1).copy(target.data(), values.data(), true);
    }
    const auto before = target;
    auto move = [&](A aspect, bool load) {
        copy_packed(local, area, pitch, stride, target.data() + sub.offset, scratch.data(), aspect, load);
    };
    move(A::depth, true);
    for (unsigned layer : {0, 1}) {
        region(local, layer).copy(scratch.data(), row.data(), false);
        region(orig, layer + 1).copy(target.data(), values.data(), false);
        assert(row == values);
        for (auto& word : row) word ^= 0xffffffff;
        region(local, layer).copy(scratch.data(), row.data(), true);
    }
    for (auto aspect : {A::depth, A::stencil}) {
        auto expected = before;
        target = before;
        move(aspect, false);
        for (unsigned layer : {1, 2}) {
            const auto v = region(orig, layer);
            v.copy(expected.data(), row.data(), false);
            for (auto& word : row) word ^= aspect == A::depth ? 0x00ffffff : 0xff000000;
            v.copy(expected.data(), row.data(), true);
        }
        assert(target == expected); // includes border, padding, other aspect and adjacent layers
    }
}

// A2D is not present on the host. Model its average / sample-zero flag
// over the stored samples, including low bits which a half path would lose.
static void colors(const tex::TextureLayout& layout, P pixel, const rop::RopRegisters& regs)
{
    const auto& f = tex::format_info(layout.spec().format);
    const unsigned n = layout.spec().samples;
    std::vector<uint32_t> words(n * f.channels);
    for (unsigned i = 0; i < n; ++i) {
        if (f.integer()) {
            for (unsigned c = 0; c < f.channels; ++c)
                words[i * f.channels + c] = 0x8000abcd + 256 * c + i;
        } else {
            rop::SimFragment frag{.sample = i};
            for (unsigned c = 0; c < f.channels; ++c)
                frag.source[c] = 4.f + c + (i + 1) / 8192.f;
            const auto out = rop::simulate_rop_pixel(regs, {.color_format = pixel}, 0, frag, {});
            assert(out.color_written);
            for (unsigned c = 0; c < f.channels; ++c)
                words[i * f.channels + c] = std::bit_cast<uint32_t>(out.pixel.color[c]);
        }
    }
    const auto xfer = tex::Transfer::region(layout, 0, 2, 6, 18, 0, 1, 1, 1);
    std::vector<std::byte> storage(layout.size_bytes(), std::byte{0xda});
    auto got = words;
    std::fill(got.begin(), got.end(), 0);
    xfer.copy(storage.data(), words.data(), true);
    xfer.copy(storage.data(), got.data(), false);
    assert(got == words);
    for (unsigned c = 0; c < f.channels; ++c) {
        if (average_samples(f, false)) {
            double sum = 0;
            for (unsigned i = 0; i < n; ++i)
                sum += std::bit_cast<float>(got[i * f.channels + c]);
            assert(sum / n == 4. + c + (n + 1) / 16384.);
        } else {
            assert(got[c] == 0x8000abcd + 256 * c);
        }
    }
}

// A packed sample-zero resolve staged once, published into two different
// mips, then into the same destination through two aspect views.
static void destinations(unsigned n)
{
    const auto local = tex::TextureLayout::create({.format = F::depth24_stencil8, .width = 17, .height = 5});
    const auto output = tex::TextureLayout::create({.format = F::depth24_stencil8,
        .type = tex::TextureType::d2_array, .width = 144, .height = 40, .layers = 3, .mip_levels = 3});
    const auto from = tex::Transfer::region(local, 0, 0, 0, 0, 0, 17, 5, 1);
    std::vector<uint32_t> samples(85 * n), resolved(85);
    for (unsigned j = 0; j < samples.size(); ++j)
        samples[j] = (j * 137 + 1025) | ((j + 7) << 24);
    for (unsigned j = 0; j < resolved.size(); ++j)
        resolved[j] = samples[j * n];
    std::vector<std::byte> staging(local.size_bytes());
    from.copy(staging.data(), resolved.data(), true);
    for (bool shared : {false, true}) {
        std::vector<std::byte> dst(output.size_bytes(), std::byte{0x47});
        auto expected = dst;
        for (A aspect : {A::depth, A::stencil}) {
            const unsigned mip = shared || aspect == A::depth ? 1 : 2;
            const auto sub = output.subresource(mip, 1);
            render::detail::copy_packed(local, {0, 0, 17, 5}, sub.row_pitch, sub.stride,
                dst.data() + sub.offset, staging.data(), aspect, false);
            auto to = tex::Transfer::region(output, mip, 1, 0, 0, 0, 17, 5, 1);
            auto values = resolved;
            for (auto& v : values)
                if (!shared) v = aspect == A::depth ? (v & 0xffffff) | 0x47000000 : (v & 0xff000000) | 0x474747;
            to.copy(expected.data(), values.data(), true);
        }
        assert(dst == expected);
    }
}

static unsigned formats(unsigned n)
{
    unsigned cases = 0;
    for (F format : {F::r32_float, F::rg32_float, F::rgba32_float, F::r32_sint, F::rg32_sint,
                     F::rgba32_sint, F::r32_uint, F::rg32_uint, F::rgba32_uint}) {
        const auto& info = tex::format_info(format);
        const auto pixel = attachment_format(info.metal, A::all);
        const auto fmt = native_format(pixel);
        const auto& f = resolve_format(fmt);
        assert(f.format == format && tiler::pass_detail::resolve_2d(fmt) == &f);
        assert(average_samples(f, false) == (info.numeric == tex::Numeric::Float));
        const char* error = nullptr;
        auto layout = tex::TextureLayout::try_create({.format = format, .type = tex::TextureType::d2_array,
            .mode = tex::LayoutMode::tiled, .width = 7, .height = 19, .layers = 3, .samples = n}, error);
        if (n == 8 && info.bytes == 16) {
            assert(!layout && error);
            continue;
        }
        assert(layout && (n == 1 || layout->tiled_storage()));
        auto sub = layout->subresource(0, 2);
        const uint64_t iova = 0x1234000000ull;
        auto view = tex::TextureView{.base_layer = 2, .layer_count = 1};
        auto d = tex::pack_texture(*layout, view, {iova, layout->size_bytes()}).sampled;
        assert((d[2] >> 30) == unsigned(std::countr_zero(n)));
        assert((d[3] & 255) == f.hw_format && (d[6] & 0xffffff) == sub.row_pitch * 8);
        assert((d[0] | (uint64_t(d[1] & 0x1ffff) << 32)) == iova + sub.offset);
        assert(sub.row_pitch >= 7 * n * f.bytes && sub.offset + sub.bytes <= layout->size_bytes());
        bool caught = false;
        try { (void)tex::pack_texture(*layout, view, {iova, layout->size_bytes() - 1}); }
        catch (const std::invalid_argument&) { caught = true; }
        assert(caught);
        rop::RopState state{};
        state.rasterizer.sample_count = rop::SampleCount(n);
        state.color_formats[0] = pixel;
        state.color_attachment_count = 1;
        rop::RopRegisters regs{};
        assert(rop::decode_rop_stream(rop::emit_rop_state(state), regs));
        assert((1u << unsigned(regs.samples)) == n);
        colors(*layout, pixel, regs);
        for (unsigned layers : {1, 16}) {
            tiler::Pass p{.width = 131, .height = 43, .layers = layers, .samples = n};
            auto& c = p.colors[0].emplace();
            c.format = fmt;
            c.store = n > 1 ? tiler::StoreAction::StoreAndMultisampleResolve : tiler::StoreAction::Store;
            c.resolve.row_pitch = 4096;
            p.depth.emplace().format = T::Depth24Stencil8;
            const auto plan = tiler::plan(p);
            assert(plan);
            if (plan->use_sysmem) {
                assert(layers > 1 && plan->fallback == tiler::Fallback::Capacity);
            } else {
                for (unsigned slot : {0, 8}) {
                    auto& plane = plan->planes[slot];
                    assert(plane.bytes_per_pixel == n * (slot ? 4 : f.bytes));
                    assert(plane.layer_stride * layers <= plane.bytes);
                    assert(plane.offset + plane.bytes <= tiler::carve().depth);
                }
                assert(plan->planes[0].offset + plan->planes[0].bytes <= plan->planes[8].offset);
            }
        }
        ++cases;
    }
    return cases;
}

static void aliases(unsigned n)
{
    const uint32_t level = n == 1 ? 1 : 0;
    const auto layout = tex::TextureLayout::create({.format = F::depth24_stencil8,
        .type = tex::TextureType::d2_array, .width = 131, .height = 65, .layers = 5,
        .mip_levels = 1 + level, .samples = n});
    const auto view = layout.subview(F::x24_stencil8, {.base_mip = level, .mip_count = 1,
        .base_layer = 1, .layer_count = 3});
    uint64_t level_tag{};
    auto* id = reinterpret_cast<piano_render_buffer*>(&level_tag);
    auto a = plane_surface(layout, id, level, 2);
    auto b = plane_surface(view, id, 0, 1);
    assert(aliases_packed_surface(a, b, 2));
    assert(!aliases_packed_surface(a, plane_surface(view, id, 0, 0), 2));
    assert(b.memory.length == b.layer_stride + b.layer_bytes);
    assert(a.memory.offset == layout.mips()[level].offset + 2 * layout.layer_stride(level));
    const auto d = tex::pack_texture(view, {.base_layer = 1, .layer_count = 2},
                                      {0x100000, layout.size_bytes()}).sampled;
    assert(d[0] == 0x100000 + a.memory.offset && (d[3] & 255) == 0xea && ((d[3] >> 10) & 7) == 4);
    assert(!average_samples(resolve_format(T::Depth24Stencil8), true));
    assert(!average_samples(resolve_format(T::Depth32Float), false));
}

int main()
{
    unsigned count = 0;
    for (unsigned n : {1, 2, 4, 8}) {
        patterns(n);
        copy_back(n);
        aliases(n);
        if (n > 1) destinations(n);
        count += formats(n);
    }
    assert(count == 33);
    std::printf("depthplus: %u format/count pairs, %u tile plans, 4 alias and 4 two-layer copy matrices, 6 resolve destinations, 15 positions, 9 depth filters\n",
                count, 2 * count);
}
