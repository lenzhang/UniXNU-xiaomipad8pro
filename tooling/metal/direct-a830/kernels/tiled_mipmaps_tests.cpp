/* SPDX-License-Identifier: MIT */
#include "generate_mipmaps_spv.h"
#include "mipmap_host.hpp"
#include "tiled_mipmaps.hpp"
#include "../transport.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace piano::a830;

static void check(bool ok, const char* message)
{
    if (!ok)
        throw std::runtime_error(message);
}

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

        const uint8_t midpoint = srgb ? 188 : 128;
        const std::array<uint8_t, 4> expected{midpoint, midpoint, 12, 128};
        for (const auto& mip : mips.subspan(1)) {
            for (uint32_t y = 0; y < mip.height; ++y) {
                const auto* row = bytes.data() + mip.offset + y * mip.row_pitch;
                for (uint32_t x = 0; x < mip.width; ++x)
                    check(std::memcmp(row + x * 4, expected.data(), expected.size()) == 0,
                          "odd linear mipmap must average the fixed 2x2 footprint");
                check(row[mip.width * 4] == std::byte{0x5a}, "odd linear mipmap overwrote row padding");
            }
        }
        check(mips.back().width == 1 && mips.back().height == 1, "missing 1x1 mip tail");
    }
    puts("PASS odd linear mipmaps, RGBA8 UNORM and sRGB through 1x1");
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
