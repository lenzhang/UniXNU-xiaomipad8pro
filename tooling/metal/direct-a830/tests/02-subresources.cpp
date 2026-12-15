/* SPDX-License-Identifier: MIT */
#include "tex/Subresource.hpp"

#include <array>
#include <iostream>
#include <string_view>

using namespace piano::a830::tex;

namespace {

void check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void check_bounds(Bounds actual, uint64_t begin, uint64_t end, const char* message)
{
    check(actual.begin == begin && actual.end == end, message);
}

template<class Func>
void rejects(Func func, const char* message)
{
    try {
        func();
    } catch (const std::out_of_range&) {
        return;
    }
    throw std::runtime_error(message);
}

void nested()
{
    const auto root = TextureLayout::create({.format = Format::bgra8_unorm, .type = TextureType::d2_array,
        .width = 64, .height = 32, .layers = 3, .mip_levels = 4});
    const TextureView parent{.base_mip = 1, .base_layer = 1, .min_lod_clamp = 1.5f,
        .swizzle = {Swizzle::one, Swizzle::blue, Swizzle::zero, Swizzle::red}};
    const TextureView child{.type = TextureType::d2_array, .base_mip = 1, .base_layer = 1,
        .min_lod_clamp = 1.25f, .swizzle = {Swizzle::green, Swizzle::zero, Swizzle::alpha, Swizzle::one}};
    const auto absolute = compose(root, parent, child);
    const ComponentMapping channels{Swizzle::blue, Swizzle::zero, Swizzle::red, Swizzle::one};
    check(absolute.base_mip == 2 && absolute.mip_count == 2 && absolute.base_layer == 2 &&
          absolute.layer_count == 1 && absolute.swizzle == channels && absolute.min_lod_clamp == 2.25f,
          "nested view resolves counts, constants, and root LOD");
    const auto sub = locate(root, absolute, 0, 0, 0, root.size_bytes());
    check(sub.level == 2 && sub.layer == 2 && sub.z == 0 && sub.width == 16 && sub.height == 8 &&
          sub.depth == 1 && sub.start == 45056 && sub.start == root.mips()[2].offset + 2 * root.layer_stride(2),
          "nested array slice matches root geometry");

    const auto restricted = root.subview(root.spec().format, parent);
    const auto cached = locate(restricted, {}, 1, 1, 0, root.size_bytes());
    const auto canonical = locate(root, compose(root, parent, child), 0, 0, 0, root.size_bytes());
    check(restricted.spec().mip_levels == 3 && restricted.mips()[0].offset != root.mips()[0].offset &&
          cached.start == canonical.start && cached.pitch == canonical.pitch &&
          canonical.level == 2 && canonical.layer == 2,
          "D1 cache and original root agree when the parent origin is applied once");

    const auto grandchild = compose(root, absolute, {.min_lod_clamp = 0.125f});
    check(grandchild.base_mip == 2 && grandchild.base_layer == 2 &&
          grandchild.min_lod_clamp == 2.25f && grandchild.swizzle == channels,
          "an absolute parent is used directly");
    rejects([&] { compose(root, parent, {.base_mip = 3}); }, "relative mip exceeds parent");
    rejects([&] { compose(root, parent, {.base_layer = 1, .layer_count = 2}); }, "child layer count exceeds parent");
    rejects([&] { locate(root, absolute, UINT32_MAX, 0, 0, root.size_bytes()); }, "maximum mip index");
    rejects([&] { locate(root, absolute, 0, UINT32_MAX, 0, root.size_bytes()); }, "maximum layer index");
    rejects([&] { locate(root, absolute, 0, 0, UINT32_MAX, root.size_bytes()); }, "array Z index");
    rejects([&] { locate(root, {.base_layer = UINT32_MAX}, 0, 0, 0, root.size_bytes()); }, "maximum view base");
}

void linear_tail()
{
    const auto root = TextureLayout::create({.format = Format::bgra8_unorm, .width = 17,
        .linear_import = LinearImport{128, 4096}});
    const auto sub = locate(root, {}, 0, 0, 0, 4096 + 68);
    check(sub.start == 4096 && sub.pitch == 128 && sub.bytes == 512, "import offset and padded geometry");
    rejects([&] { locate(root, {}, 0, 0, 0, 4096 + 67); }, "short logical allocation");
    const auto bounded = footprint(sub, {4096, 4164}, {}, 68, 1, 1, 1);
    check(!bounded.needsStage, "bounded copy fits the logical tail");
    check_bounds(bounded.logical, 4096, 4164, "bounded copy logical range");
    check_bounds(bounded.padded, 4096, 4164, "bounded copy physical range");
    const auto descriptor = footprint(sub, {4096, 4164}, {}, 68, 1, 128, 4);
    check(descriptor.needsStage, "descriptor padding requires staging");
    check_bounds(descriptor.padded, 4096, 4608, "descriptor reports its entire padded range");
    rejects([&] { footprint(sub, {4096, 4163}, {}, 68, 1, 1, 1); }, "short logical plane");
}

void store_and_crop()
{
    const auto root = TextureLayout::create({.format = Format::bgra8_unorm, .width = 16, .height = 5,
        .linear_import = LinearImport{64}});
    const auto sub = locate(root, {}, 0, 0, 0, 320);
    const auto store = footprint(sub, {0, 320}, {}, 64, 5, 64, 4);
    check(store.needsStage, "five rows need eight rows for a 16x4 store");
    check_bounds(store.logical, 0, 320, "store logical range");
    check_bounds(store.padded, 0, 512, "store padding includes the adjacent plane");
    check(!footprint(sub, {0, 512}, {}, 64, 5, 64, 4).needsStage, "owned padding permits the store");
    const auto runs = footprint(root, sub, {}, {16, 5}, Aspect::all, {0, 320}, {}, {64, 4});
    check(runs.needsStage && runs.logicalRuns.size() == 1 && runs.dataRuns.size() == 1, "full-width store runs");
    check_bounds(runs.dataRuns[0], 0, 512, "required store overrun is retained");
    std::array<uint8_t, 512> sharedPlane;
    sharedPlane.fill(0xc9);
    for (const auto run : runs.logicalRuns)
        std::fill(sharedPlane.begin() + run.begin, sharedPlane.begin() + run.end, 0x5a);
    check(std::ranges::all_of(std::span(sharedPlane).first(320), [](auto byte) { return byte == 0x5a; }) &&
          std::ranges::all_of(std::span(sharedPlane).subspan(320), [](auto byte) { return byte == 0xc9; }),
          "bounded CPU copy leaves the neighbor sentinel intact");

    const auto imported = TextureLayout::create({.format = Format::bgra8_unorm, .width = 16, .height = 7,
        .linear_import = LinearImport{64, 4096}});
    const auto plane = locate(imported, {}, 0, 0, 0, imported.size_bytes());
    const auto crop = footprint(imported, plane, {3, 3}, {2, 2}, Aspect::all, {4096, 4544}, {}, {16, 4});
    check(crop.needsStage && crop.logicalRuns.size() == 2 && crop.dataRuns.size() == 8,
          "crop aligns both ends and preserves row gaps");
    check_bounds(crop.logicalRuns[0], 4300, 4308, "crop first logical row");
    check_bounds(crop.logicalRuns[1], 4364, 4372, "crop second logical row");
    check_bounds(crop.dataRuns[0], 4096, 4128, "crop grows left and up");
    check_bounds(crop.dataRuns[7], 4544, 4576, "crop grows right and down");
    check_bounds(crop.padded, 4096, 4576, "crop bounds enclose all padded runs");
    const auto empty = footprint(imported, plane, {UINT32_MAX, UINT32_MAX}, {0, 2},
                                 Aspect::all, {}, {}, {});
    check(empty.logicalRuns.empty() && empty.dataRuns.empty() && empty.flagRuns.empty() && !empty.needsStage,
          "empty box touches no storage");
    rejects([&] { footprint(imported, plane, {UINT32_MAX, 0}, {1, 1}, Aspect::all, {0, UINT64_MAX}, {}); },
            "crop cannot wrap the extent");
    auto overflow = sub;
    overflow.start = UINT64_MAX - 3;
    rejects([&] { footprint(overflow, {0, UINT64_MAX}, {}, 4, 1, 1, 1); }, "byte end cannot wrap");
}

void array_modes()
{
    // FDL expectations use 256-byte pitch, 16-row tiles and independent 4 KiB flag slices.
    for (const auto mode : {LayoutMode::tiled, LayoutMode::ubwc}) {
        const auto root = TextureLayout::create({.format = Format::bgra8_unorm, .type = TextureType::d2_array,
            .mode = mode, .width = 64, .height = 32, .layers = 3, .mip_levels = 4});
        const auto sub = locate(root, {}, 2, 2, 0, root.size_bytes());
        const bool compressed = mode == LayoutMode::ubwc;
        check(sub.start == (compressed ? 90112u : 53248u) && sub.pitch == 256 &&
              sub.bytes == 4096 && sub.mode == mode &&
              sub.start == root.mips()[2].offset + 2 * root.layer_stride(2), "tiled data stride");
        check(sub.flags == (compressed ? 32768u : 0u) && sub.flagPitch == (compressed ? 64u : 0u) &&
              sub.flagBytes == (compressed ? 4096u : 0u), "mip flag address and pitch");
        if (compressed)
            check(root.flag_layer_stride() == 12288 && sub.flags == root.mips()[2].flag_offset +
                  2 * root.flag_layer_stride(), "flag layer stride spans all three compressed mips");
    }
}

void one_dimension_and_samples()
{
    const auto line = TextureLayout::create({.type = TextureType::d1, .width = 133, .mip_levels = 8});
    const auto one = locate(line, {}, 2, 0, 0, line.size_bytes());
    check(one.width == 33 && one.height == 1 && one.pitch == 256 && one.start == 1280, "FDL 1D mip layout");

    const auto ms = TextureLayout::create({.format = Format::rg8_unorm, .type = TextureType::d2_array,
        .mode = LayoutMode::ubwc, .width = 175, .height = 61, .layers = 3, .samples = 4});
    const auto face = locate(ms, {}, 0, 2, 0, ms.size_bytes());
    check(face.start == 208896 && face.pitch == 1536 && face.flagPitch == 64 && face.flags == 8192 &&
          face.blockBytes == 8 && face.flagBlockWidth == 4 && face.flagBlockHeight == 4,
          "FDL MS array uses the per-sample color size and the MS flag block");
    const auto box = footprint(ms, face, {4, 4}, {1, 1}, Aspect::all,
                               {face.start, face.start + face.bytes}, {face.flags, face.flags + face.flagBytes});
    check(box.flagRuns.size() == 1 && !box.needsStage, "MS crop selects one metadata byte");
    check_bounds(box.flagRuns[0], 8257, 8258, "4x RG8 flag row and column");
    const auto squareMS = TextureLayout::create({.type = TextureType::d2_array, .width = 32, .height = 32,
                                                 .layers = 6, .samples = 4});
    rejects([&] { compose(squareMS, {}, {.type = TextureType::cube}); }, "multisampling requires a 2D view type");
}

void cube_face()
{
    const auto root = TextureLayout::create({.format = Format::bgra8_srgb, .type = TextureType::cube_array,
        .mode = LayoutMode::ubwc, .width = 128, .height = 128, .layers = 12, .mip_levels = 8});
    const auto cube = compose(root, {}, {.type = TextureType::cube, .base_layer = 6, .layer_count = 6});
    const auto child = compose(root, cube, {.type = TextureType::d2_array, .base_mip = 3, .mip_count = 2,
                                          .base_layer = 5, .layer_count = 1});
    const auto tiled = locate(root, child, 0, 0, 0, root.size_bytes());
    const auto linear = locate(root, child, 1, 0, 0, root.size_bytes());
    check(tiled.level == 3 && tiled.layer == 11 && tiled.width == 16 && tiled.start == 1413120 &&
          tiled.flags == 192512 && tiled.mode == LayoutMode::ubwc, "FDL second cube's final compressed face");
    check(linear.level == 4 && linear.layer == 11 && linear.width == 8 && linear.start == 1417216 &&
          linear.flags == 0 && linear.flagPitch == 0 && linear.mode == LayoutMode::linear,
          "same cube face in first linear mip has no flags");
}

void volume()
{
    const auto root = TextureLayout::create({.type = TextureType::d3,
        .width = 32, .height = 32, .depth = 8, .mip_levels = 4});
    const auto sub = locate(root, {}, 2, 0, 1, root.size_bytes());
    check(sub.start == 86016 && sub.depth == 2 && sub.bytes == 4096 && sub.layer == 0 && sub.z == 1,
          "FDL volume uses the minified Z and per-mip slice stride");
    rejects([&] { locate(root, {}, 2, 0, 2, root.size_bytes()); }, "minified volume Z bound");
    rejects([&] { locate(root, {}, 2, 1, 0, root.size_bytes()); }, "volume has one face");
    const auto volumeView = compose(root, {}, {.base_mip = 1});
    const auto plane = compose(root, volumeView, {.type = TextureType::d2, .base_mip = 1, .mip_count = 1,
                                                 .base_layer = 1});
    const auto flat = locate(root, plane, 0, 0, 0, root.size_bytes());
    check(flat.start == sub.start && flat.level == 2 && flat.layer == 0 && flat.z == 1 && flat.depth == 1,
          "projected 2D plane resolves Z once");
    rejects([&] { locate(root, plane, 0, 0, 1, root.size_bytes()); }, "projected slice cannot also add a Z offset");
    rejects([&] { compose(root, volumeView, {.type = TextureType::d2_array}); }, "volume projection must be one mip");
    const auto allSlices = compose(root, {}, {.type = TextureType::d2_array, .mip_count = 1});
    rejects([&] { compose(root, allSlices, {.type = TextureType::d3}); }, "projected layers cannot recover volume semantics");

    const auto compressed = TextureLayout::create({.type = TextureType::d3, .mode = LayoutMode::ubwc,
        .width = 32, .height = 9, .depth = 8});
    const auto last = locate(compressed, {}, 0, 0, 7, compressed.size_bytes());
    check(last.start == 61440 && last.flags == 28672 && last.flagBytes == 4096,
          "UBWC volume uses separate color and metadata slice offsets");
}

void tiled_crop_and_flags()
{
    const auto raw = TextureLayout::create({.mode = LayoutMode::tiled, .width = 16});
    const auto edge = locate(raw, {}, 0, 0, 0, 216);
    check(edge.bytes == 4096, "tiled location preserves its full geometry with a short backing");
    rejects([&] { locate(raw, {}, 0, 0, 0, 215); }, "last swizzled texel needs its final byte");
    const auto rawStore = footprint(edge, {0, 216}, {}, 64, 1, 64, 4);
    check(rawStore.needsStage && rawStore.padded.end >= 256, "tiled store needs padding beyond its logical bytes");

    const auto root = TextureLayout::create({.mode = LayoutMode::ubwc, .width = 64, .height = 8});
    const auto sub = locate(root, {}, 0, 0, 0, root.size_bytes());
    const Bounds data{sub.start, sub.start + sub.bytes};
    const auto crop = footprint(root, sub, {15, 3}, {2, 2}, Aspect::all, data, {0, 66}, {64, 4, 4, 4});
    check(crop.needsStage && crop.flagRuns.size() == 4 && crop.dataRuns.size() == 2,
          "short flag padding stages independently of data");
    check_bounds(crop.flagRuns[0], 0, 4, "first padded flag row");
    check_bounds(crop.flagRuns[3], 192, 196, "last padded flag row");
    check_bounds(crop.flagPadded, 0, 196, "required metadata overrun is retained");
    // Four intersected BGRA sectors in A830's first eight-channel tile group.
    check_bounds(crop.dataRuns[0], sub.start, sub.start + 512, "tiled crop sectors zero and one");
    check_bounds(crop.dataRuns[1], sub.start + 1536, sub.start + 2048, "tiled crop sectors six and seven");

    const auto safe = footprint(root, sub, {15, 3}, {2, 2}, Aspect::all, data, {0, 196}, {64, 4, 4, 4});
    check(!safe.needsStage, "both independent ownership spans cover the operation");
    rejects([&] { footprint(root, sub, {15, 3}, {2, 2}, Aspect::all, data, {0, 65}); },
            "logical metadata must belong to its plane");

    const auto simple = footprint(sub, data, {0, 66}, 64, 4, 128, 8);
    check(!simple.needsStage, "simple operation derives metadata rows from block dimensions");
    check_bounds(simple.flagPadded, 0, 66, "simple flag padding is independent of color padding");
    check(footprint(sub, data, {0, 65}, 64, 4, 128, 8).needsStage, "simple short flag padding stages");
}

void typed_buffer()
{
    const TypedBufferView view{.format = Format::r32_uint, .offset = 4096, .element_count = 17};
    const auto element = locate(view, 16, 1, 4164);
    check(element.view.format == Format::r32_uint && element.view.element_count == 1 &&
          element.view.offset == 4160, "typed buffer retains format, element count and byte offset");
    check_bounds(element.bytes, 4160, 4164, "typed buffer's last element");
    const auto descriptor = pack_typed_buffer(element.view, {65536, 4164});
    check(descriptor[0] == 65536 + 4160 && descriptor[2] == 1, "typed descriptor keeps independent byte address and count");
    rejects([&] { locate(view, 16, 1, 4163); }, "one byte short of the typed buffer's last element");
    rejects([&] { locate(view, 17, 1, 4164); }, "past the typed buffer's last element");
    rejects([&] { locate(view, UINT32_MAX, 1, 4164); }, "typed buffer maximum element index");
}

#if __has_include("tex/DirectFormats.inc")
void aspects()
{
    const auto root = TextureLayout::create({.format = Format::depth32_stencil8,
        .type = TextureType::d2_array, .width = 64, .height = 16, .layers = 2});
    const auto depth = locate(root, {}, 0, 1, 0, root.size_bytes());
    const auto stencil = root.stencil_plane();
    const auto selected = locate(stencil, {}, 0, 1, 0, root.size_bytes());
    check(selected.start == root.stencil_offset() + stencil.layer_stride(0), "selected stencil adds its base once");
    const Bounds owned{selected.start, selected.start + selected.bytes};
    const auto run = footprint(root, depth, {}, {1, 1}, Aspect::stencil, owned, {});
    const auto projected = footprint(stencil, selected, {}, {1, 1}, Aspect::stencil, owned, {});
    check_bounds(run.logical, selected.start, selected.start + 1, "split stencil uses a single stencil byte");
    check_bounds(projected.logical, run.logical.begin, run.logical.end, "aspect-specific layout preserves its base");
    const auto packed = TextureLayout::create({.format = Format::depth24_stencil8, .width = 32, .height = 16});
    const auto both = locate(packed, {}, 0, 0, 0, packed.size_bytes());
    for (const auto aspect : {Aspect::depth, Aspect::stencil}) {
        const auto span = footprint(packed, both, {}, {1, 1}, aspect, {0, packed.size_bytes()}, {});
        check_bounds(span.logical, both.start, both.start + 4, "packed aspect shares the complete storage element");
    }
}
#endif

} // namespace

int main()
{
    struct Test { std::string_view name; void (*run)(); };
    constexpr Test tests[] = {
        {"nested views", nested},
        {"linear tail", linear_tail},
        {"store and crop", store_and_crop},
        {"tiled and UBWC arrays", array_modes},
        {"1D and multisample array", one_dimension_and_samples},
        {"cube face", cube_face},
        {"3D volume", volume},
        {"physical tile and flag runs", tiled_crop_and_flags},
        {"typed buffer", typed_buffer},
#if __has_include("tex/DirectFormats.inc")
        {"packed and separate stencil", aspects},
#endif
    };
    size_t passed = 0;
    for (auto test : tests) {
        try {
            test.run();
            ++passed;
            std::cout << "PASS " << test.name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "FAIL " << test.name << " - " << error.what() << '\n';
        }
    }
    std::cout << passed << '/' << std::size(tests) << " cases passed\n";
    return passed != std::size(tests);
}
