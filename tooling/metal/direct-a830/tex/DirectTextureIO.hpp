/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectTextureDescriptors.hpp"

#include <optional>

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

// The 2D engine moves these formats' bits unchanged: unorm8 and integer channels have exact
// intermediate formats (R2D_UNORM8 / R2D_INT*). Float formats do not: the 2D path canonicalizes
// FP16 NaNs (fd6_blitter.cc can_do_blit), so float data is copied through copy_format below.
constexpr bool lossless_2d_format(const FormatInfo& info)
{
    return ubwc_transfer_format(info) ||
           (info.color() && info.integer() && info.format != Format::rgb10a2_uint);
}

// The unsigned format that copies a pixel of `bytes` (a whole sample block for MSAA) bit for bit
// without UBWC, as tu_clear_blit.cc copy_format and fd6_blitter.cc handle_zs_blit do (Z32 as
// R32_UINT, S8 as R8_UINT). A single-sample two-channel 8-bit image has its own tile layout
// (fdl6_is_r8g8_layout), which only an R8G8 format addresses. None: no 2D format is that wide
// (FMT6_32_32_32_32_UINT is the widest).
constexpr std::optional<Format> copy_format(uint32_t bytes, bool rg8_layout)
{
    switch (bytes) {
    case 1: return Format::r8_uint;
    case 2: return rg8_layout ? Format::rg8_uint : Format::r16_uint;
    case 4: return Format::r32_uint;
    case 8: return Format::rg32_uint;
    case 16: return Format::rgba32_uint;
    default: return std::nullopt;
    }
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
        uint64_t base = 0; // The subresource start; a linear plane's offset also includes the region's x and y.
    };
    Plane main, stencil{};
    Aspect aspect;
    uint32_t x, y, columns, rows, images, row_bytes;
    uint64_t pitch, image_pitch, size;
    uint32_t samples = 1;
    PlaneEncoding encoding;
    // The backing is memory the CPU can observe without the engine (a buffer or IOSurface import):
    // an upload must land in it before the call returns.
    bool aliased = false;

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
