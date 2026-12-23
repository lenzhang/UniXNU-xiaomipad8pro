/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectTextureDescriptors.hpp"

namespace piano::a830::tex {

constexpr bool xr_srgb(Format f)
{
    return f == Format::bgr10_xr_srgb || f == Format::bgra10_xr_srgb;
}

// The 2D copy path transfers these formats without numeric conversion.
// In particular, an sRGB view copies using the same physical UNORM format.
constexpr bool ubwc_transfer_format(const FormatInfo& info)
{
    return info.color() && ((info.bytes == 4 && info.channels == 4 && info.hw_format == 0x30) ||
           (info.bytes >= 4 && info.integer() && info.format != Format::rgb10a2_uint));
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
        uint64_t flag_offset = 0, flag_bytes = 0, flag_stride = 0;
        uint32_t flag_pitch = 0;
        uint32_t width = 0, height = 0;
    };
    Plane main, stencil{};
    Aspect aspect;
    uint32_t x, y, columns, rows, images, row_bytes;
    uint64_t pitch, image_pitch, size;
    uint32_t samples = 1;
    PlaneEncoding encoding;

    static Transfer region(const TextureLayout&, uint32_t level, uint32_t slice,
                           uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                           uint64_t pitch = 0, uint64_t image_pitch = 0, Aspect = Aspect::all);
    void copy(void* backing, void* linear, bool upload) const;
    // Exclusive end of the backing bytes copy() may touch: callers compare it
    // with the real allocation, which can be shorter than the layout.
    uint64_t backing_end() const;
    bool raw() const { return !main.tiled && !stencil.pitch && aspect == Aspect::all; }
};
} // namespace piano::a830::tex
