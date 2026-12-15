/* SPDX-License-Identifier: MIT */

#include "tex/DirectTextureIO.hpp"
#include "tex/Subresource.hpp"

struct DirectSpan {
    BufferHandle backing;
    tex::Subresource sub;
    uint64_t root;
    // Offsets in sub and the bounds below are relative to backing. Add this
    // placement offset when comparing spans with the same allocation identity.
    uint64_t allocationOffset;
    NAMDirectTexture* rootOwner;
    const tex::TextureLayout* rootLayout;
    tex::TextureView view;
    tex::Format format;
    tex::Aspect aspect;
    uint8_t aspectMask; // Packed D24S8 only: depth is bit 0, stencil is bit 1.
    tex::Bounds plane, flags;
    tex::LocatedSubresource located;
};

static tex::TextureView directRootView(NAMDirectTexture* texture)
{
    if (!texture || !texture->layout)
        throw std::invalid_argument("missing Direct texture layout");
    auto view = texture->_absoluteView;
    const auto* root = texture->_rootTexture ?: texture;
    const auto& spec = root->layout->spec();
    if (!texture->_rootTexture) {
        view.type = spec.type;
        view.mip_count = spec.mip_levels;
        view.layer_count = spec.layers;
        view.min_lod_clamp = root->layout->min_lod_clamp();
        view.swizzle = root->layout->swizzle();
    }
    // D1 stores the Metal array length for a volume. The 02 view describes
    // the whole Z extent at the base mip and locates Z separately from faces.
    if (view.type == tex::TextureType::d3)
        view.layer_count = root->layout->mips()[view.base_mip].depth;
    return view;
}

static tex::Aspect directViewAspect(tex::Format format)
{
    switch (tex::format_info(format).numeric) {
    case tex::Numeric::Depth: return tex::Aspect::depth;
    case tex::Numeric::Stencil: return tex::Aspect::stencil;
    default: return tex::Aspect::all;
    }
}

static DirectSpan directSpan(NAMDirectTexture* texture, NSUInteger level, NSUInteger slice,
                             NSUInteger z, tex::Aspect aspect)
{
    const auto view = directRootView(texture);
    auto* owner = texture->_rootTexture ?: texture;
    const auto& root = *owner->layout;
    const auto viewFormat = texture->layout->spec().format;
    const bool split = root.spec().format == tex::Format::depth32_stencil8;
    const bool packed = viewFormat == tex::Format::depth24_stencil8 || viewFormat == tex::Format::x24_stencil8;
    const auto viewAspect = directViewAspect(viewFormat);
    if (viewAspect == tex::Aspect::stencil && aspect == tex::Aspect::all)
        aspect = tex::Aspect::stencil;
    if (!((aspect == tex::Aspect::all && !split) ||
          (aspect == tex::Aspect::depth && viewAspect == tex::Aspect::depth) ||
          (aspect == tex::Aspect::stencil && (packed || split || viewAspect == tex::Aspect::stencil))))
        throw std::invalid_argument("invalid Direct texture aspect");

    std::optional<tex::TextureLayout> stencil;
    auto format = viewFormat;
    if (split && aspect == tex::Aspect::stencil) {
        stencil = root.stencil_plane();
        if (viewAspect != tex::Aspect::stencil)
            format = tex::Format::stencil8;
    } else if (split) {
        format = tex::Format::depth32_float;
    }
    const auto& plane = stencil ? *stencil : root;

    auto backing = owner->backing;
    auto* buffer = owner.buffer;
    uint64_t end = plane.size_bytes();
    uint64_t allocationOffset = 0;
    auto* heap = backing ? (NAMDirectResource*)owner.heap : nil;
    if (backing) {
        const auto& memory = render::unwrap(backing.get());
        end = std::min(end, memory.size());
        if (buffer)
            end = std::min<uint64_t>(end, buffer.length);
        if (heap)
            allocationOffset = memory.gpu_address() - [heap directRange].gpu;
    }
    const auto surface = owner.iosurface ?: [buffer _aneIOSurface];
    const uint64_t identity = surface ? (uint64_t{1} << 63) | IOSurfaceGetID(surface)
                                     : [heap ?: (NAMDirectResource*)buffer ?: owner allocationID];

    // A D1 alias already stores absolute mip and face ranges. The restricted
    // layout is useful for the effective format only. Locate against the root
    // plane so neither its offset nor the cached view is applied twice.
    const auto located = tex::locate(plane, view, u32(level), u32(slice), u32(z), end);
    const auto owned = tex::Bounds{located.start, located.start + std::min(located.bytes, end - located.start)};
    const auto flags = tex::Bounds{located.flags, located.flags + located.flagBytes};
    if (flags.end > end)
        throw std::out_of_range("Direct UBWC flags exceed their backing");
    const auto flagStride = !located.flagBytes ? 0 : root.spec().type == tex::TextureType::d3
                                                   ? located.flagBytes : plane.flag_layer_stride();
    const tex::Subresource sub{located.start, located.bytes, plane.layer_stride(located.level),
        located.flags, located.flagBytes, flagStride, located.pitch, located.flagPitch};
    const uint8_t mask = packed ? (aspect == tex::Aspect::depth ? 1 : aspect == tex::Aspect::stencil ? 2 : 3) : 0;
    return {std::move(backing), sub, identity, allocationOffset, owner, &root, view, format, aspect,
            mask, owned, flags, located};
}

[[maybe_unused]] static tex::Footprint directFootprint(NAMDirectTexture* texture, const DirectSpan& span,
                                                      uint32_t blockBytes, uint32_t blockRows)
{
    if (!texture || (texture->_rootTexture ?: texture) != span.rootOwner)
        throw std::invalid_argument("Direct footprint belongs to a different root texture");
    const auto& sub = span.located;
    const uint64_t rowBytes = ((uint64_t(sub.width) + sub.blockWidth - 1) / sub.blockWidth) * sub.blockBytes;
    const uint32_t rows = (sub.height + sub.blockHeight - 1) / sub.blockHeight;
    return tex::footprint(sub, span.plane, span.flags, rowBytes, rows, blockBytes, blockRows);
}

[[maybe_unused]] static tex::FootprintRuns directFootprint(const DirectSpan& span, tex::BlockPoint origin,
                                                          tex::BlockExtent extent,
                                                          tex::OperationAlignment operation = {})
{
    return tex::footprint(*span.rootLayout, span.located, origin, extent, span.aspect,
                          span.plane, span.flags, operation);
}
