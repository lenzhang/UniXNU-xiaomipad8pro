/* SPDX-License-Identifier: MIT */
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
