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
    const auto sub = layout.subresource(level, slice);
    const auto stride = sub.stride;
    const auto layers = layout.spec().type == tex::TextureType::d3 ? mip.depth : layout.spec().layers;
    const auto length = (layers - slice - 1) * stride + mip.slice_bytes;
    piano_render_surface surface{{buffer, buffer ? sub.offset : 0, buffer ? length : 0},
        stride, mip.row_pitch, mip.mode != tex::LayoutMode::linear, {}, 0, 0, mip.slice_bytes};
    if (buffer && mip.flag_slice_bytes) {
        surface.flag_layer_stride = layout.flag_layer_stride();
        surface.flag_row_pitch = mip.flag_pitch;
        surface.flags = {buffer, sub.flag_offset,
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

// Different Metal views can identify the same packed mip and face. Their
// offsets already include the view base. Compare only the addressed layers.
inline bool aliases_packed_surface(const piano_render_surface& a, const piano_render_surface& b,
                                   uint32_t layers)
{
    return a.memory.buffer && a.memory.buffer == b.memory.buffer &&
           a.memory.offset == b.memory.offset && a.row_pitch == b.row_pitch && a.tiled == b.tiled &&
           (layers == 1 || a.layer_stride == b.layer_stride);
}

inline void merge_packed_actions(RenderPass& pass)
{
    using L = tiler::LoadAction;
    using S = tiler::StoreAction;
    constexpr auto packed = rop::PixelFormat::Depth24Unorm_Stencil8;
    if ((!pass.depth || pass.depth->format != packed) && (!pass.stencil || pass.stencil->format != packed))
        return;
    if (pass.stencil && pass.stencil->format != packed) return;
    const uint8_t aspects = (pass.depth ? 1 : 0) | (pass.stencil ? 2 : 0);
    const auto z = pass.depth ? unsigned(pass.depth->store) : 0u;
    const auto s = pass.stencil ? unsigned(pass.stencil->store) : 0u;
    if (!pass.depth) {
        pass.depth = pass.stencil;
        pass.depth->clear_mask = 2;
    } else {
        auto& d = *pass.depth;
        // A masked clear first loads the untouched aspect. The Metal frontend
        // can already have packed both actions into an explicit mask and word.
        const bool combined = d.load == L::Clear && (d.clear_mask == 2 || d.clear_mask == 3);
        if (!combined && pass.stencil && pass.stencil->load == L::Clear) {
            d.clear_mask = d.load == L::Clear ? 3 : 2;
            d.clear[0] = (d.clear[0] & 0x00ffffffu) | (pass.stencil->clear[0] & 0xff000000u);
            d.load = L::Clear;
        } else if (!combined && d.load == L::Clear) {
            d.clear_mask = 1;
        } else if (d.load == L::DontCare && pass.stencil && pass.stencil->load == L::Load) {
            d.load = L::Load;
        }
    }
    auto& depth = *pass.depth;
    depth.packed_aspects = aspects;
    depth.store = S(z | s);
    depth.store_mask = (z & 1) | ((s & 1) << 1);
    depth.resolve_mask = ((z & 2) >> 1) | (s & 2);
    if (depth.resolve_mask == 2) depth.resolve = pass.stencil->resolve;
    if (depth.resolve_mask == 3) {
        const auto& other = pass.stencil->resolve;
        const auto& first = depth.resolve;
        if (!other.storage.buffer) throw std::invalid_argument("missing packed stencil resolve destination");
        // Only collapse identical destination views. Equal addresses alone
        // don't establish the same extent or retain both owners. Otherwise
        // stage_packed publishes each aspect through its own bounded view.
        if (first != other) {
            depth.resolve_mask = 1;
            depth.stencil_resolve = other;
        }
    }
    pass.stencil.reset();
}

// Packing the two slots into one RB target must not enable a test for the
// missing slot. Apply this to the draw snapshot so LRZ and the ROP agree.
inline void mask_packed_tests(rop::DepthStencilState& state, uint8_t aspects)
{
    if (!(aspects & 1)) {
        state.depth_write_enabled = false;
        state.depth_compare_function = rop::CompareFunction::Always;
    }
    if (!(aspects & 2))
        state.has_front_face_stencil = state.has_back_face_stencil = false;
}

} // namespace piano::a830::render
