/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectRenderC.h"
#include "DirectRenderEngine.hpp"
#include "../tex/DirectTextureDescriptors.hpp"

namespace piano::a830::render {

inline piano_render_surface plane_surface(const tex::TextureLayout& layout, piano_render_buffer* buffer,
                                                uint32_t level, uint32_t slice)
{
    const auto& mip = layout.mips()[level];
    const auto stride = layout.layer_stride(level);
    const auto layers = layout.spec().type == tex::TextureType::d3 ? mip.depth : layout.spec().layers;
    const auto length = (layers - slice - 1) * stride + mip.slice_bytes;
    piano_render_surface surface{{buffer, buffer ? mip.offset + stride * slice : 0, buffer ? length : 0},
        stride, mip.row_pitch, mip.mode != tex::LayoutMode::linear, {}, 0, 0, mip.slice_bytes};
    if (buffer && mip.flag_slice_bytes) {
        surface.flag_layer_stride = layout.flag_layer_stride();
        surface.flag_row_pitch = mip.flag_pitch;
        surface.flags = {buffer, mip.flag_offset + slice * surface.flag_layer_stride,
                         (layers - slice - 1) * surface.flag_layer_stride + mip.flag_slice_bytes};
    }
    return surface;
}

struct StencilSlice {
    const tex::TextureLayout* layout;
    piano_render_buffer* buffer;
    uint32_t level, slice;

    piano_render_surface surface() const
    {
        return plane_surface(layout->stencil_plane(), buffer, level, slice);
    }
};

inline void stencil_surfaces(piano_render_attachment& attachment, StencilSlice src, StencilSlice dst)
{
    attachment.backing = src.surface();
    if (dst.layout) attachment.resolve = dst.surface();
}

inline void merge_packed_actions(RenderPass& pass)
{
    using S = tiler::StoreAction;
    constexpr auto packed = rop::PixelFormat::Depth24Unorm_Stencil8;
    if ((!pass.depth || pass.depth->format != packed) && (!pass.stencil || pass.stencil->format != packed))
        return;
    if (pass.stencil && pass.stencil->format != packed) return;
    const auto z = pass.depth ? unsigned(pass.depth->store) : 0u;
    const auto s = pass.stencil ? unsigned(pass.stencil->store) : 0u;
    if (!pass.depth) pass.depth = pass.stencil;
    auto& depth = *pass.depth;
    depth.store = S(z | s);
    depth.store_mask = (z & 1) | ((s & 1) << 1);
    depth.resolve_mask = ((z & 2) >> 1) | (s & 2);
    if (depth.resolve_mask == 2) depth.resolve = pass.stencil->resolve;
    if (depth.resolve_mask == 3) {
        const auto& other = pass.stencil->resolve;
        const auto& first = depth.resolve;
        if (!other.storage.buffer) throw std::invalid_argument("missing packed stencil resolve destination");
        if (first.storage.buffer.gpu_address() != other.storage.buffer.gpu_address() ||
            first.storage.offset != other.storage.offset || first.layer_stride != other.layer_stride ||
            first.row_pitch != other.row_pitch) {
            depth.resolve_mask = 1;
            depth.stencil_resolve = other;
        }
    }
    pass.stencil.reset();
}

} // namespace piano::a830::render
