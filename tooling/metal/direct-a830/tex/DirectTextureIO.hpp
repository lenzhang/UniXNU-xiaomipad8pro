/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectTextureDescriptors.hpp"

namespace piano::a830::tex {
enum class Aspect { all, depth, stencil };

constexpr bool xr_srgb(Format f)
{
    return f == Format::bgr10_xr_srgb || f == Format::bgra10_xr_srgb;
}

// Materialize every mip before the sampler applies spatial or mip filtering.
TextureLayout xr_linear_layout(const TextureLayout& source);
void linearize_xr(const TextureLayout& source, const std::byte* raw,
                  const TextureLayout& destination, std::byte* linear);

// x, y and row counts below are in blocks. Offsets and strides are in bytes.
struct Transfer {
    struct Plane {
        Format format;
        uint64_t offset, stride;
        uint32_t pitch;
        bool tiled;
    };
    Plane main, stencil{};
    Aspect aspect;
    uint32_t x, y, columns, rows, images, row_bytes;
    uint64_t pitch, image_pitch, size;
    uint32_t samples = 1;

    static Transfer region(const TextureLayout&, uint32_t level, uint32_t slice,
                           uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                           uint64_t pitch = 0, uint64_t image_pitch = 0, Aspect = Aspect::all);
    void copy(void* backing, void* linear, bool upload) const;
    bool raw() const { return !main.tiled && !stencil.pitch && aspect == Aspect::all; }
};
} // namespace piano::a830::tex
