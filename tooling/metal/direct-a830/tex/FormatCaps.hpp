/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectTextureIO.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>

namespace piano::a830::tex {

// Operation projection of the canonical format rows. CX2's DirectFormats.inc
// and tex::format_table stay the only format list; everything here derives
// per-operation facts from those rows. FormatCaps carries no encoding of its
// own beyond sp, rb and r2d, and 0xffff marks an absent hardware encoding
// that permits lowering. The aspect mask is distinct from CX2's tex::Aspect
// selector in DirectTextureIO.hpp and never redeclares it.

enum class AspectMask : uint8_t { color = 1, depth = 2, stencil = 4 };

enum class Path : uint8_t { none, native, shader, staged };

struct FormatCaps {
    Format key;
    uint16_t viewClass, copyClass;
    uint8_t bw, bh, bytes, aspects;
    bool srgb, integer, swapRB, swizzleRB;
    uint16_t sp, rb, r2d;
    Path sample, filter, store, render, blend, blit;
    Numeric numeric;
    uint8_t spSwap, rbSwap;
};

// Aspect projection over the depth/stencil family. CX2's rows carry no aspect
// column, so the split and packed depth/stencil formats are the only rows
// whose mask differs from the color default. This classifies existing rows;
// it is not a second format list.
constexpr uint8_t aspect_of(Format format)
{
    switch (format) {
    case Format::depth24_stencil8:
    case Format::depth32_stencil8:
        return uint8_t(AspectMask::depth) | uint8_t(AspectMask::stencil);
    case Format::depth32_float:
    case Format::depth16_unorm:
        return uint8_t(AspectMask::depth);
    case Format::stencil8:
    case Format::x32_stencil8:
    case Format::x24_stencil8:
        return uint8_t(AspectMask::stencil);
    default:
        return uint8_t(AspectMask::color);
    }
}

// Transfer-function projection over the XR family. CX2's rows carry the XR
// numeric class on both the linear and the sRGB variant, so the sRGB rows
// are the only rows whose transfer function differs from what the numeric
// ordinal says. This classifies existing rows; it is not a second format
// list and keeps the numeric class and the transfer function separate.
constexpr bool srgb_transfer_of(Format format)
{
    switch (format) {
    case Format::bgr10_xr_srgb:
    case Format::bgra10_xr_srgb:
    case Format::rgb10a8_2p_xr10_srgb:
        return true;
    default: {
        const auto metal = format_info(format).metal;
        return metal >= 520 && metal <= 530;
    }
    }
}

// The single derivation of operation facts from row facts. Genuine limits:
// bytes fits uint8_t, block dimensions fit the 4-bit class fields (at most
// 15; the largest blocked format is 12x12) and the view class carries at
// most 31 bytes per block and 7 channels. swap is the CX2 linear swap code:
// 0 none, 1 an R/B channel swap, 3 a full swizzle. Numeric class and transfer
// function stay separate: srgb is the transfer function, integer the numeric
// class. shader and staged are reserved for a defined conversion and are
// never advertised for a missing fast path.
constexpr FormatCaps project_caps(Format key, uint8_t bytes, uint16_t sp, uint16_t rb, uint16_t r2d,
                                  uint8_t channels, uint8_t bw, uint8_t bh, Numeric numeric,
                                  uint8_t swap, uint8_t rbSwap = UINT8_MAX) noexcept
{
    const bool integer = numeric == Numeric::Uint || numeric == Numeric::Sint || numeric == Numeric::Stencil;
    // The CX2 buffer-only rule (FormatInfo::buffer_only): three-byte texel
    // formats have no image layout, so no image sample, store or render path.
    const bool buffer_only = bytes % 3 == 0;
    const bool blocked = bw > 1 || bh > 1;
    FormatCaps caps{};
    caps.key = key;
    caps.bw = bw;
    caps.bh = bh;
    caps.bytes = bytes;
    caps.aspects = aspect_of(key);
    caps.srgb = numeric == Numeric::Srgb || srgb_transfer_of(key);
    caps.integer = integer;
    caps.swapRB = swap == 1;
    caps.swizzleRB = swap == 3;
    caps.sp = sp;
    caps.numeric = numeric;
    caps.spSwap = swap;
    // The Mesa color table (fd6_format_table.c at dbfb907dbf0) gives every
    // blocked row - all compressed formats and both 4:2:2 formats - a NONE
    // rb field. The RB encoding is therefore absent (0xffff); the SP
    // encoding stays because the texture table does carry it.
    caps.rb = blocked ? uint16_t(0xffff) : rb;
    caps.rbSwap = rbSwap == UINT8_MAX ? swap : rbSwap;
    caps.r2d = r2d;
    // Raw copies move encoded bytes, so sRGB and XR pairs share the copy
    // class. A view additionally depends on the channel count; the R/B swap
    // stays in swapRB/swizzleRB because a raw reinterpretation preserves
    // every original byte.
    caps.copyClass = uint16_t(bytes) | uint16_t(bw) << 8 | uint16_t(bh) << 12;
    caps.viewClass = uint16_t(bytes) | uint16_t(channels) << 5 | uint16_t(bw) << 8 | uint16_t(bh) << 12;
    const bool sampleable = sp != 0xffff && !buffer_only;
    caps.sample = sampleable ? Path::native : Path::none;
    // Linear filtering is native for every non-integer format; integer
    // formats have no native filter and no native blend.
    caps.filter = sampleable && !integer ? Path::native : Path::none;
    caps.store = caps.rb != 0xffff && !buffer_only ? Path::native : Path::none;
    caps.render = caps.rb != 0xffff && !buffer_only &&
                  (caps.aspects & (uint8_t(AspectMask::color) | uint8_t(AspectMask::depth)))
                    ? Path::native
                    : Path::none;
    caps.blend = !integer && !buffer_only && (caps.aspects & uint8_t(AspectMask::color)) && !blocked &&
                 caps.rb != 0xffff
                    ? Path::native
                    : Path::none;
    // Video formats keep YCbCr or split planes in memory: a draw or a pass uses the converted companion
    // texture (VideoFormats.hpp), and no shader stores to them, as on Apple's device.
    if (numeric == Numeric::Video) {
        caps.rb = 0xffff;
        caps.sample = caps.filter = Path::shader;
        caps.store = Path::none;
        caps.render = caps.blend = Path::staged;
    }
    if (blocked && sp == 0xffff) // PVRTC: FormatInfo::texture_unit()
        caps.sample = caps.filter = Path::shader;
    // The render backend would blend and clear XR rows as biased codes: they render through the companion too.
    if (numeric == Numeric::XR)
        caps.render = caps.blend = Path::staged;
    // Blocked formats route through the retained-shadow staging path; native
    // block blits are added where the R2D support is proven.
    caps.blit = blocked ? Path::staged : (buffer_only ? Path::none : Path::native);
    return caps;
}

namespace caps_detail {

enum class Row : std::size_t {
#define DIRECT_FORMAT(name, ...) name,
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
};

template<std::size_t... Index>
constexpr std::array<FormatCaps, sizeof...(Index)> build(std::index_sequence<Index...>)
{
    return {project_caps(format_table[Index].format,
                         static_cast<uint8_t>(format_table[Index].bytes),
                         static_cast<uint16_t>(format_table[Index].hw_format),
                         static_cast<uint16_t>(format_table[Index].rb()),
                         0xffff,
                         static_cast<uint8_t>(format_table[Index].channels),
                         static_cast<uint8_t>(format_table[Index].block_width),
                         static_cast<uint8_t>(format_table[Index].block_height),
                         format_table[Index].numeric,
                         static_cast<uint8_t>(format_table[Index].swap),
                         static_cast<uint8_t>(format_table[Index].rb_swap()))...};
}

} // namespace caps_detail

// A derived projection of the canonical rows, not a second format list: every
// entry comes from tex::format_table through project_caps. CX2's rows carry
// no R2D encoding, so r2d stays 0xffff until a follow-up binds it.
inline constexpr auto caps_table =
    caps_detail::build(std::make_index_sequence<std::size(format_table)>{});

constexpr const FormatCaps* caps(Format format) noexcept
{
    switch (format) {
#define DIRECT_FORMAT(name, ...) case Format::name: return &caps_table[std::size_t(caps_detail::Row::name)];
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
    }
    return nullptr;
}

constexpr const FormatCaps& requireCaps(Format format)
{
    if (const auto* row = caps(format))
        return *row;
    throw std::invalid_argument("unknown texture format");
}

constexpr std::optional<Format> metalKey(uint32_t code) noexcept
{
    switch (code) {
#define DIRECT_FORMAT(name, metal, id, ...) case id: return Format::name;
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
    default: return std::nullopt;
    }
}

template<uint32_t MetalCode>
inline constexpr const FormatCaps& metalCaps = requireCaps(metalKey(MetalCode).value());

template<class NativeFormat>
constexpr bool nativeFormatsMatchCatalog() noexcept
{
#define DIRECT_FORMAT(name, ...) \
    if (std::size_t(NativeFormat::name) != std::size_t(caps_detail::Row::name)) return false;
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
    return true;
}

template<class NativeFormat>
constexpr NativeFormat nativeFormat(Format format)
{
    static_assert(nativeFormatsMatchCatalog<NativeFormat>());
    const auto index = &requireCaps(format) - caps_table.data();
    return static_cast<NativeFormat>(index);
}

template<class NativeFormat>
constexpr Format nativeKey(NativeFormat format)
{
    static_assert(nativeFormatsMatchCatalog<NativeFormat>());
    const auto index = std::size_t(format);
    if (index >= caps_table.size())
        throw std::invalid_argument("unsupported compute texture format");
    return caps_table[index].key;
}

template<class PipeFormat>
constexpr PipeFormat pipeFormat(Format format)
{
    switch (format) {
#define DIRECT_FORMAT(name, metal, id, pipe, ...) case Format::name: return PipeFormat::PIPE_FORMAT_##pipe;
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
    }
    throw std::invalid_argument("unknown texture format");
}

template<class RopFormat>
constexpr std::optional<RopFormat> ropFormat(Format format) noexcept
{
    switch (format) {
#define DIRECT_FORMAT(...)
#define DIRECT_COLOR(name, metal, ...) case Format::name: return RopFormat::metal;
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
    case Format::depth16_unorm: return RopFormat::Depth16Unorm;
    case Format::depth24_stencil8: return RopFormat::Depth24Unorm_Stencil8;
    case Format::depth32_float: return RopFormat::Depth32Float;
    case Format::depth32_stencil8: return RopFormat::Depth32Float_Stencil8;
    case Format::stencil8: return RopFormat::Stencil8;
    // Turnip renders the extended-range rows as plain UNORM color with the
    // bias applied in the value, not as a special ROP format: the 8-byte
    // pair maps to R16G16B16A16_UNORM (PixelFormat::RGBA16Unorm, hw 0x60)
    // and the packed pair to the B10G10R10A2_UNORM carrier
    // (PixelFormat::BGR10A2Unorm, hw 0x36, rb 0x37, swap 1) - the very
    // encodings the XR rows use, so the RB and blend tables resolve.
    case Format::bgra10_xr: case Format::bgra10_xr_srgb:
        return RopFormat::RGBA16Unorm;
    case Format::bgr10_xr: case Format::bgr10_xr_srgb:
        return RopFormat::BGR10A2Unorm;
    default: return std::nullopt;
    }
}

// Bytes one row covers at a width, in 64-bit ceil division over blocks.
constexpr uint64_t rowBytes(const FormatCaps& row, uint32_t width)
{
    const uint64_t blocks = (uint64_t(width) + row.bw - 1) / row.bw;
    return blocks * row.bytes;
}

struct PlaneKey {
    uint32_t surfaceCode;
    uint8_t plane, aspect;
};

// physical carries the row's format; bits, lsb, xShift, yShift, channels,
// numeric and map carry the caller's physical facts. numeric is the
// tex::Numeric ordinal and map the tex::Swizzle ordinals of the component
// order from the canonical surface mapping.
struct Projection {
    Format physical;
    uint8_t bits, lsb, xShift, yShift, channels, numeric, map[4];
    PlaneKey selection{};
};

// Number of physical planes a surface code carries. The chroma codes keep one
// luma and one chroma plane; every other code is single-plane.
constexpr uint8_t plane_count(uint32_t surface_code)
{
    return plane_encoding(surface_code, 0).valid_bits ||
           surface_code == format_info(Format::depth32_stencil8).metal ? 2 : 1;
}

// Validate caller-supplied physical facts against the row's block geometry
// and the selected aspect, and return the retained projection. bits and lsb
// describe the component's valid bits and shift inside the plane container:
// for a single-component plane the container is the whole block, and for
// packed formats the bound is the block's total bits, because per-component
// widths are inherent to the physical format and the plane facts are the
// trailing optional ones. YUV range and matrix stay runtime arguments.
constexpr std::optional<Projection> project(PlaneKey key, const FormatCaps& row, Projection facts) noexcept
{
    if (!key.aspect || (key.aspect & (key.aspect - 1)) || !(key.aspect & row.aspects))
        return std::nullopt;
    if (key.plane >= plane_count(key.surfaceCode))
        return std::nullopt;
    if (!facts.channels || facts.channels > 4)
        return std::nullopt;
    if (uint32_t(facts.bits) + facts.lsb > uint32_t(row.bytes) * 8)
        return std::nullopt;
    if (facts.numeric > uint8_t(Numeric::Video))
        return std::nullopt;
    for (std::size_t index = 0; index < 4; ++index)
        if (facts.map[index] > uint8_t(Swizzle::one))
            return std::nullopt;
    facts.selection = key;
    return facts;
}

// Map the descriptor's logical component selectors onto the hardware lanes.
// The linear/tiled color swap remains a separate register field.
constexpr ComponentMapping formatComponents(const FormatInfo& row)
{
    using enum Swizzle;
    if (row.format == Format::a8_unorm)
        return {zero, zero, zero, alpha};
    if (row.numeric == Numeric::XR && row.bytes == 8)
        return {blue, green, red, alpha};
    // (Cr, Y, Cb, one), the order the shader conversion takes (gfx_convert_video_texture).
    if (row.numeric == Numeric::Video && row.two_plane())
        return {blue, red, green, one};
    if (row.block_width == 2)
        return {blue, red, green, alpha};
    if (row.format == Format::x24_stencil8)
        return {green, zero, blue, alpha};
    if (row.channels == 3 && !row.blocked() && row.numeric != Numeric::XR)
        return {red, green, blue, one};
    return identity_swizzle;
}

// Aspect::all selects the ordinary color, depth or stencil interpretation.
// For a combined format it keeps the primary depth representation, and a
// stencil operation names the stencil aspect explicitly.
constexpr std::optional<Projection> formatProjection(Format format, Aspect aspect,
                                                      PlaneEncoding encoding = {}) noexcept
{
    const auto* logical = caps(format);
    if (!logical)
        return std::nullopt;
    if (!encoding.code) {
        encoding.code = format_info(format).metal;
        if (format == Format::depth32_stencil8 && aspect == Aspect::stencil)
            encoding.plane = 1;
    }
    uint8_t mask;
    switch (aspect) {
    case Aspect::all:
        mask = logical->aspects & (uint8_t(AspectMask::depth) | uint8_t(AspectMask::color));
        if (!mask)
            mask = uint8_t(AspectMask::stencil);
        break;
    case Aspect::depth: mask = uint8_t(AspectMask::depth); break;
    case Aspect::stencil: mask = uint8_t(AspectMask::stencil); break;
    default: return std::nullopt;
    }
    if (!(mask & logical->aspects))
        return std::nullopt;

    auto physical = format;
    if (format == Format::depth32_stencil8)
        physical = mask == uint8_t(AspectMask::stencil) ? Format::stencil8 : Format::depth32_float;
    if (format == Format::x32_stencil8)
        physical = Format::stencil8;
    if (format == Format::depth24_stencil8 && aspect == Aspect::stencil)
        physical = Format::x24_stencil8;

    const auto& row = format_info(physical);
    auto map = formatComponents(row);
    if (encoding.valid_bits) {
        if (row.blocked() || encoding.valid_bits + encoding.lsb > row.bytes * 8 / row.channels)
            return std::nullopt;
        if (row.channels == 1)
            map[1] = Swizzle::zero;
        map[2] = Swizzle::zero;
        map[3] = Swizzle::one;
    }
    auto bits = encoding.valid_bits;
    auto lsb = encoding.lsb;
    if (physical == Format::stencil8)
        bits = 8;
    else if (physical == Format::x24_stencil8) {
        bits = 8;
        lsb = 24;
    } else if (row.numeric == Numeric::XR) {
        bits = 10;
        lsb = row.bytes == 8 ? 6 : 0;
    } else if (row.numeric == Numeric::Depth)
        bits = physical == Format::depth24_stencil8 ? 24 : uint8_t(row.bytes * 8);
    else if (!bits && row.channels == 1)
        bits = uint8_t(row.bytes * 8);

    return project({encoding.code, uint8_t(encoding.plane), mask}, requireCaps(physical),
                   {physical, bits, lsb, encoding.x_shift, encoding.y_shift, uint8_t(row.channels),
                    uint8_t(row.numeric), {uint8_t(map[0]), uint8_t(map[1]), uint8_t(map[2]), uint8_t(map[3])}});
}

constexpr std::optional<Format> surfaceKey(uint32_t code) noexcept
{
    switch (code) {
    case 'BGRA': return Format::bgra8_unorm;
    case 'RGBA': return Format::rgba8_unorm;
    case 'RGhA': return Format::rgba16_float;
    case 'l10r': return Format::bgr10a2_unorm;
    case 'l64r': return Format::rgba16_unorm;
    case 'w30r': case '&w3r': return Format::bgr10_xr;
    case 'w40a': case '&w4a': return Format::bgra10_xr;
    default: return metalKey(code);
    }
}

constexpr std::optional<Projection> planeProjection(uint32_t surfaceCode, uint32_t plane,
                                                    Aspect aspect) noexcept
{
    if (plane >= plane_count(surfaceCode))
        return std::nullopt;
    const auto encoding = plane_encoding(surfaceCode, plane);
    if (encoding.valid_bits) {
        const bool wide = encoding.valid_bits > 8;
        const auto format = plane ? (wide ? Format::rg16_unorm : Format::rg8_unorm)
                                  : (wide ? Format::r16_unorm : Format::r8_unorm);
        return formatProjection(format, aspect, encoding);
    }
    if (const auto format = surfaceKey(surfaceCode)) {
        if (*format == Format::depth32_stencil8) {
            const auto selected = plane ? Aspect::stencil : Aspect::depth;
            if (aspect != Aspect::all && aspect != selected)
                return std::nullopt;
            aspect = selected;
        }
        return formatProjection(*format, aspect, encoding);
    }
    return std::nullopt;
}

// R2D uses the color encoding of the physical destination. The scaled
// path may read MSAA, but its destination has exactly one sample.
constexpr bool r2dDestination(const Projection& plane, uint32_t samples)
{
    const auto& row = requireCaps(plane.physical);
    return samples == 1 && plane.selection.aspect == uint8_t(AspectMask::color) &&
           row.render == Path::native && format_info(row.key).color();
}

} // namespace piano::a830::tex
