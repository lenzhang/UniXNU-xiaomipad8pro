/* SPDX-License-Identifier: MIT */
#include "generate_mipmaps_spv.h"
#include "mipmap_host.hpp"
#include "tiled_mipmaps.hpp"
#include "../transport.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace piano::a830;

static void check(bool ok, const char* message)
{
    if (!ok)
        throw std::runtime_error(message);
}

// Independent reference of Apple generateMipmapsForTexture: for RGBA8, as measured on
// an Apple M5 Pro (2026-12-15):
// a bilinear tap at the child centre with 1/256 weights, a 12-bit filtered value
// (UNORM scale 4080, sRGB linear scale 4095) and the store's rounding.
static void appleTap(uint32_t i, uint32_t parent, uint32_t child, uint32_t& x0, uint32_t& x1, uint32_t& w)
{
    const float uv = (float(i) + 0.5f) * (1.0f / float(child));
    const float u = uv * float(parent);
    const auto fixed = int64_t(std::floor(double(u) * 256.0 - 127.5));
    x0 = uint32_t(fixed >> 8);
    w = uint32_t(fixed & 255);
    x1 = std::min(x0 + 1, parent - 1);
}

static double srgbToLinear(double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
static double linearToSrgb(double x) { return x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1.0 / 2.4) - 0.055; }

static std::vector<uint8_t> appleDownsample(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh,
                                            uint32_t dw, uint32_t dh, bool srgb)
{
    std::vector<uint8_t> dst(size_t(dw) * dh * 4);
    for (uint32_t y = 0; y < dh; ++y) {
        uint32_t y0, y1, wy;
        appleTap(y, sh, dh, y0, y1, wy);
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t x0, x1, wx;
            appleTap(x, sw, dw, x0, x1, wx);
            for (int c = 0; c < 4; ++c) {
                const bool linear = srgb && c < 3;
                auto texel = [&](uint32_t tx, uint32_t ty) -> uint64_t {
                    const uint8_t v = src[(size_t(ty) * sw + tx) * 4 + c];
                    return linear ? uint64_t(std::lround(srgbToLinear(v / 255.0) * 4095.0)) : v;
                };
                const uint64_t sum = (texel(x0, y0) * (256 - wx) + texel(x1, y0) * wx) * (256 - wy) +
                                     (texel(x0, y1) * (256 - wx) + texel(x1, y1) * wx) * wy;
                uint8_t out;
                if (linear) {
                    const uint64_t q = (sum + 32768) >> 16;
                    const bool up = q == 804 || q == 1371 || q == 2121 || q == 2569; // Apple's encoder table
                    out = uint8_t(std::floor(linearToSrgb(q / 4095.0) * 255.0 + 0.5) + (up ? 1 : 0));
                } else {
                    const float filtered = float((sum + 2048) >> 12) / 4080.0f;
                    out = uint8_t(std::floor(double(filtered) * 255.0 + 0.5));
                }
                dst[(size_t(y) * dw + x) * 4 + c] = out;
            }
        }
    }
    return dst;
}

// Apple M5 Pro generateMipmapsForTexture: output of levels 2..5 for the pattern below.
static const std::vector<std::vector<uint8_t>> kAppleUnorm{
        {141,159,12,141,170,159,12,170,198,159,12,198,226,159,12,226,248,159,12,248,226,159,12,226,198,159,12,198,170,159,12,170,201,182,70,201,141,223,12,141,170,223,12,170,198,223,12,198,226,223,12,226,248,223,12,248,226,223,12,226,198,223,12,198,170,223,12,170,201,231,70,201,141,223,12,141,170,223,12,170,198,223,12,198,226,223,12,226,248,223,12,248,226,223,12,226,198,223,12,198,170,223,12,170,201,231,70,201,160,202,53,160,184,202,53,184,208,202,53,208,231,202,53,231,249,202,53,249,231,202,53,231,208,202,53,208,184,202,53,184,210,214,100,210},
        {159,191,12,159,222,191,12,222,222,191,12,222,182,197,34,182,167,212,33,167,225,212,33,225,225,212,33,225,188,216,52,188},
        {193,201,23,193,204,204,33,204},
        {198,202,28,198}};
static const std::vector<std::vector<uint8_t>> kAppleSrgb{
        {197,207,12,141,213,207,12,170,229,207,12,198,243,207,12,226,252,207,12,248,243,207,12,226,229,207,12,198,213,207,12,170,230,220,134,201,197,240,12,141,213,240,12,170,229,240,12,198,243,240,12,226,252,240,12,248,243,240,12,226,229,240,12,198,213,240,12,170,230,244,134,201,197,240,12,141,213,240,12,170,229,240,12,198,243,240,12,226,252,240,12,248,243,240,12,226,229,240,12,198,213,240,12,170,230,244,134,201,208,230,114,160,221,230,114,184,233,230,114,208,245,230,114,231,252,230,114,249,245,230,114,231,233,230,114,208,221,230,114,184,234,236,163,210},
        {207,224,12,159,241,224,12,222,241,224,12,222,220,227,85,182,212,235,83,167,242,235,83,225,242,235,83,225,223,237,114,188},
        {226,230,60,193,232,231,83,204},
        {229,230,73,198}};

static void oddLinearMipmaps()
{
    auto engine = detail::make_mock_engine({.complete = [](void*, const auto& d) {
        const auto src = d.arguments[0].bytes;
        const auto dst = d.arguments[1].bytes;
        mipmap_host::MipmapParams params{};
        check(d.arguments[2].bytes.size() == sizeof(params), "missing mipmap params");
        std::memcpy(&params, d.arguments[2].bytes.data(), sizeof(params));
        std::vector<uint32_t> input(src.size() / 4), output(dst.size() / 4);
        std::memcpy(input.data(), src.data(), src.size());
        std::memcpy(output.data(), dst.data(), dst.size());
        for (uint32_t y = 0; y < d.groups[1] * d.local[1]; ++y)
            for (uint32_t x = 0; x < d.groups[0] * d.local[0]; ++x)
                mipmap_host::generate_mipmaps(input.data(), output.data(), params, {x, y});
        std::memcpy(dst.data(), output.data(), dst.size());
    }});
    const auto pipeline = engine->compile(kGenerateMipmapsSpirv);
    for (bool srgb : {false, true}) {
        const auto layout = tex::TextureLayout::create({
            .format = srgb ? tex::Format::rgba8_srgb : tex::Format::rgba8_unorm,
            .mode = tex::LayoutMode::linear, .width = 37, .height = 19, .mip_levels = 6});
        const auto mips = layout.mips();
        auto backing = engine->allocate(layout.size_bytes());
        auto bytes = backing.contents();
        std::ranges::fill(bytes, std::byte{0x5a});
        const auto& base = mips.front();
        for (uint32_t y = 0; y < base.height; ++y) {
            for (uint32_t x = 0; x < base.width; ++x) {
                const auto r = uint8_t((x % 2) * 255), g = uint8_t((y % 2) * 255);
                const std::array<uint8_t, 4> pixel = x == 36 || y == 18 ?
                    std::array<uint8_t, 4>{255, 255, 255, 255} : std::array<uint8_t, 4>{r, g, 12, r};
                std::memcpy(bytes.data() + base.offset + y * base.row_pitch + x * 4, pixel.data(), pixel.size());
            }
        }

        Engine::Batch batch;
        for (size_t level = 1; level < mips.size(); ++level) {
            const auto& src = mips[level - 1];
            const auto& dst = mips[level];
            const mipmap_host::MipmapParams params{src.width, src.height, dst.width, dst.height,
                src.row_pitch / 4, dst.row_pitch / 4,
                srgb ? mipmap_host::FMT_RGBA8_SRGB : mipmap_host::FMT_RGBA8_UNORM, 0};
            const auto uniform = engine->copy_inline(std::as_bytes(std::span(&params, 1)));
            auto& d = batch.dispatches.emplace_back();
            d.pipeline = pipeline;
            d.groups = {(dst.width + 7) / 8, (dst.height + 7) / 8, 1};
            d.barrier_before = level > 1;
            d.bindings = {{0, backing, size_t(src.offset), size_t(src.slice_bytes)},
                          {1, backing, size_t(dst.offset), size_t(dst.slice_bytes)},
                          {2, {}, 0, sizeof(params), {}, uniform}};
        }
        check(engine->wait(engine->submit(batch)), "odd linear mipmap fence");

        // Every level must equal the independent Apple-filter reference exactly, run on the
        // reference's own previous level, and levels 2..5 must equal Apple's recorded output.
        std::vector<uint8_t> prev(size_t(base.width) * base.height * 4);
        for (uint32_t y = 0; y < base.height; ++y)
            std::memcpy(prev.data() + size_t(y) * base.width * 4, bytes.data() + base.offset + y * base.row_pitch,
                        size_t(base.width) * 4);
        const auto& apple = srgb ? kAppleSrgb : kAppleUnorm;
        for (size_t level = 1; level < mips.size(); ++level) {
            const auto& parent = mips[level - 1];
            const auto& mip = mips[level];
            const auto ref = appleDownsample(prev, parent.width, parent.height, mip.width, mip.height, srgb);
            check(level < 2 || apple[level - 2] == ref, "Apple-filter reference disagrees with recorded Apple output");
            for (uint32_t y = 0; y < mip.height; ++y) {
                const auto* row = bytes.data() + mip.offset + y * mip.row_pitch;
                check(std::memcmp(row, ref.data() + size_t(y) * mip.width * 4, size_t(mip.width) * 4) == 0,
                      "odd linear mipmap does not match Apple generateMipmapsForTexture:");
                check(row[mip.width * 4] == std::byte{0x5a}, "odd linear mipmap overwrote row padding");
            }
            prev = ref;
        }
        check(mips.back().width == 1 && mips.back().height == 1, "missing 1x1 mip tail");
    }
    puts("PASS odd linear mipmaps match Apple, RGBA8 UNORM and sRGB through 1x1");
}

struct Trace {
    const tex::TextureLayout* layout;
    const std::byte* base;
    unsigned count;

    void observe(const detail::MockDispatch& d)
    {
        const auto layers = layout->spec().layers;
        const auto level = count / layers + 1;
        const auto slice = count % layers;
        const auto mips = layout->mips();
        check(level < mips.size() && d.images.size() == 2, "missing single-level views");
        check(d.local == Size{8, 8, 1} &&
              d.groups == Size{(mips[level].width + 7) / 8, (mips[level].height + 7) / 8, 1},
              "wrong dispatch geometry");
        check(level == 1 || slice || d.dependency_barrier, "missing level dependency");
        const auto params = d.arguments[0].bytes;
        const std::array parentExtent{mips[level - 1].width, mips[level - 1].height};
        check(params.size() == sizeof(parentExtent) + sizeof(uint32_t) &&
              std::memcmp(params.data(), parentExtent.data(), sizeof(parentExtent)) == 0,
              "wrong parent extent uniform");
        for (unsigned i : {level - 1, level}) {
            const auto& mip = mips[i];
            const auto address = base + mip.offset + slice * layout->layer_stride(i);
            check(std::ranges::any_of(d.images, [&](const auto& image) {
                return image.bytes.data() == address && image.width == mip.width &&
                       image.height == mip.height && image.row_bytes == mip.row_pitch;
            }), "wrong mip or slice descriptor");
        }
        ++count;
    }
};

int main()
{
    try {
        oddLinearMipmaps();
        Trace trace{};
        auto engine = detail::make_mock_engine({.context = &trace, .complete = [](void* ctx, const auto& d) {
            static_cast<Trace*>(ctx)->observe(d);
        }});
        const auto pipeline = compile_tiled_mipmaps(*engine);
        for (auto format : {tex::Format::rgba8_unorm, tex::Format::bgra8_srgb, tex::Format::rgba16_float,
                            tex::Format::rgba32_float, tex::Format::bgra10_xr}) {
            const auto layout = tex::TextureLayout::create({.format = format, .type = tex::TextureType::d2_array,
                .mode = tex::LayoutMode::tiled, .width = 73, .height = 39, .layers = 3, .mip_levels = 7});
            check(layout.mips()[2].mode == tex::LayoutMode::tiled && layout.mips()[3].mode == tex::LayoutMode::linear,
                  "fixture must cross the tile boundary");
            auto heap = engine->allocate_heap(layout.size_bytes() + 4096);
            auto backing = heap.new_buffer(4096, layout.size_bytes());
            trace = {&layout, backing.contents().data(), 0};
            const auto batch = tiled_mipmaps(*engine, pipeline, layout, backing);
            check(engine->wait(engine->submit(batch)), "tiled fence");
            check(trace.count == 18, "incomplete tiled chain");
        }
        puts("PASS tiled mipmaps, 5 formats x 6 transitions x 3 slices");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
