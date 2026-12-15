// SPDX-License-Identifier: MIT
#pragma once

#include "DirectGmemTiler.hpp"
#include "../tex/DirectTextureDescriptors.hpp"

namespace piano::a830::tiler::pass_detail {

inline constexpr uint32_t depth_id = 8, stencil_id = 9;

struct FormatInfo {
    uint32_t cpp, rb, swap;
    tex::Numeric numeric = tex::Numeric::Unorm;
};

constexpr FormatInfo format_info(Format format)
{
    // fd6_format_table.c, a6xx_enums.xml.
    switch (format) {
    case Format::RGBA8:       return {4, 0x30, 0};
    case Format::BGRA8:       return {4, 0x30, 1};
    case Format::BGR10A2:     return {4, 0x37, 1};
    case Format::RGBA16Float: return {8, 0x62, 0};
    case Format::RGBA32Float: return {16, 0x82, 0};
    case Format::Depth16: return {2, 0x15, 0};
    case Format::Depth24Stencil8: return {4, 0xa0, 0};
    case Format::Depth32Float: return {4, 0x4a, 0};
    case Format::Stencil8:    return {1, 0x05, 0};
    }
    for (const auto& info : tex::format_table)
        if (uint32_t(info.format) == metal_color(format) && info.color())
            return {info.bytes, info.rb(), info.rb_swap(), info.numeric};
    return {0, 0xff, 0};
}

// CCU averages unsigned codes. Wide channels, floating point, SNORM and
// the special RG8 tile layout need the format conversion in the 2D unit.
constexpr const tex::FormatInfo* resolve_2d(Format format)
{
    if (format == Format::RGBA16Float) return &tex::format_info(tex::Format::rgba16_float);
    if (format == Format::RGBA32Float) return &tex::format_info(tex::Format::rgba32_float);
    if (uint32_t(format) < 0x400) return nullptr;
    const auto& info = tex::format_info(tex::Format(metal_color(format)));
    return info.numeric == tex::Numeric::Snorm || info.numeric == tex::Numeric::Float || info.rg8() ||
           info.bytes >= 2 * info.channels ? &info : nullptr;
}

inline const std::optional<Attachment>& attachment(const Pass& pass, uint32_t id)
{
    if (id < depth_id)
        return pass.colors[id];
    return id == depth_id ? pass.depth : pass.stencil;
}

constexpr bool resolves(StoreAction action)
{
    return action == StoreAction::MultisampleResolve || action == StoreAction::StoreAndMultisampleResolve;
}

constexpr bool stores(StoreAction action)
{
    return action == StoreAction::Store || action == StoreAction::StoreAndMultisampleResolve;
}

// tu_clear_blit.cc aspect_write_mask_generic_clear selects the two
// components of Z24S8, even though the payload occupies four bytes.
constexpr bool preserve_aspect(const Attachment& att)
{
    return att.format == Format::Depth24Stencil8 && att.load == LoadAction::Clear &&
           att.backing.range.iova && (att.clear_mask & 3) != 3;
}

constexpr bool uses_backing(const Attachment& att)
{
    return att.load == LoadAction::Load || preserve_aspect(att) || stores(att.store);
}

inline Rect area(const Pass& pass)
{
    return pass.render_area.value_or(Rect{0, 0, pass.width, pass.height});
}

} // namespace piano::a830::tiler::pass_detail
