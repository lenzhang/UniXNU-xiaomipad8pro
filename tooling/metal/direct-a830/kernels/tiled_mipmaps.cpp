/* SPDX-License-Identifier: MIT */
#include "tiled_mipmaps.hpp"
#include "NativeAdrenoDirectShared.h"

#include <algorithm>

namespace piano::a830 {

Pipeline compile_tiled_mipmaps(Engine& engine)
{
    alignas(4) static constexpr unsigned char library[] = {
#include "tiled_mipmaps_metallib.h"
    };
    return engine.compile_air(std::as_bytes(std::span(library)), "tiled_mipmaps", {8, 8, 1});
}

Engine::Batch tiled_mipmaps(Engine& engine, const Pipeline& pipeline,
                            const tex::TextureLayout& layout, const Buffer& backing)
{
    using F = tex::Format;
    auto spec = layout.spec();
    uint32_t encoding = 0;
    switch (spec.format) {
    case F::rgba8_srgb: spec.format = F::rgba8_unorm; encoding = 1; break;
    case F::bgra8_srgb: spec.format = F::bgra8_unorm; encoding = 1; break;
    case F::bgra10_xr: encoding = 2; break;
    case F::bgr10_xr: encoding = 3; break;
    default: break;
    }
    const auto destination = encoding == 1 ?
        layout.subview(spec.format, {.type = spec.type, .swizzle = layout.swizzle()}) : layout;
    const tex::GpuAllocation allocation{backing.gpu_address(), backing.size()};
    auto image = [&](uint32_t level, uint32_t slice, bool write) {
        const auto& mip = layout.mips()[level];
        tex::TextureView view{.type = tex::TextureType::d2, .base_mip = level, .mip_count = 1,
                              .base_layer = slice, .layer_count = 1};
        // Use physical channel order for wide XR. Its sampling swizzle
        // would otherwise exchange red and blue on each generation.
        if (encoding == 2)
            std::swap(view.swizzle[0], view.swizzle[2]);
        const auto descriptors = tex::pack_texture(write ? destination : layout, view, allocation);
        NativeAdrenoDirectImage desc{allocation.iova, allocation.size_bytes, mip.width, mip.height,
                                     mip.row_pitch, 0, write};
        std::ranges::copy(descriptors.sampled, desc.sampled);
        std::ranges::copy(descriptors.storage, desc.storage);
        // For borrowed descriptors PixelFormat selects the AIR sample type
        // and alpha specialization. The descriptors supply the exact format.
        return engine.borrow_texture_2d(PixelFormat::rgba8_unorm, desc, backing);
    };

    Engine::Batch batch;
    batch.dispatches.reserve(size_t(spec.mip_levels - 1) * spec.layers);
    for (uint32_t level = 1; level < spec.mip_levels; ++level) {
        const auto& src = layout.mips()[level - 1];
        const auto& dst = layout.mips()[level];
        const std::array params{src.width, src.height, encoding};
        // params is on our stack and the engine slice is driver memory: both ordinary.
        const auto uniform = engine.copy_inline_ordinary(std::as_bytes(std::span(params)));
        for (uint32_t slice = 0; slice < spec.layers; ++slice) {
            auto& dispatch = batch.dispatches.emplace_back();
            dispatch.pipeline = pipeline;
            dispatch.groups = {(dst.width + 7) / 8, (dst.height + 7) / 8, 1};
            dispatch.barrier_before = level > 1 && !slice;
            dispatch.bindings = {{0, {}, 0, sizeof(params), {}, uniform}};
            dispatch.textures = {{0, image(level - 1, slice, false)}, {1, image(level, slice, true)}};
        }
    }
    return batch;
}

} // namespace piano::a830
