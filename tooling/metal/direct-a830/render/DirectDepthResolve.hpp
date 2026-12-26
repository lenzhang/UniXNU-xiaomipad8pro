// SPDX-License-Identifier: MIT
#pragma once

#include "../tex/DirectTextureIO.hpp"
#include "../tiler/DirectGmemTiler.hpp"

#include <algorithm>
#include <vector>

namespace piano::a830::render::detail {

// The external surface may be a mip of a much larger array. Its address is
// already at the first selected slice. FDL must use its pitch, not that of
// the compact image the render pass uses. Check the last full tile before
// installing either callback, including the per-mip limit between layers.
inline bool packed_fits(const tex::TextureLayout& compact, uint32_t pitch, uint64_t stride,
                        uint64_t layer_bytes, uint64_t available)
{
    const auto& mip = compact.mips().front();
    const auto layers = compact.spec().layers;
    const uint64_t bytes = uint64_t(pitch) * (mip.slice_bytes / mip.row_pitch);
    return pitch >= mip.row_pitch && pitch % compact.row_alignment() == 0 &&
           bytes <= available && (!layer_bytes || bytes <= layer_bytes) &&
           (layers == 1 || (stride >= bytes && stride <= (available - bytes) / (layers - 1)));
}

// A load brings in both aspects, including any aspect a masked clear needs.
// Publish only the selected bytes on store or resolve. Striping at the Z24S8
// tile height bounds CPU scratch independently of image height and layers.
inline void copy_packed(const tex::TextureLayout& compact, tiler::Rect area, uint32_t pitch,
                        uint64_t stride, std::byte* external, std::byte* staging,
                        tex::Aspect aspect, bool load)
{
    if (!area.width || !area.height) return;
    std::vector<std::byte> bytes;
    for (uint32_t row = 0; row < area.height; row += 16) {
        auto local = tex::Transfer::region(compact, 0, 0, area.x, area.y + row, 0, area.width,
            std::min(16u, area.height - row), 1, 0, 0, load ? tex::Aspect::all : aspect);
        auto view = local;
        view.main.pitch = pitch;
        bytes.resize(local.size);
        for (uint32_t i = 0; i < compact.spec().layers; ++i) {
            auto* p = external + stride * i;
            auto* q = staging + compact.layer_stride(0) * i;
            if (load) {
                view.copy(p, bytes.data(), false);
                local.copy(q, bytes.data(), true);
            } else {
                local.copy(q, bytes.data(), false);
                view.copy(p, bytes.data(), true);
            }
        }
    }
}

} // namespace piano::a830::render::detail
