/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectRenderC.h"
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

} // namespace piano::a830::render
