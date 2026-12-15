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
    // Data range end as clamped to the backing. Multi-layer ranges clamp to it
    // so every addressable layer stays inside the DMA bound.
    uint64_t backingEnd;
};

static tex::TextureView directRootView(NAMDirectTexture* texture, const tex::TextureLayout& root)
{
    auto view = texture->_absoluteView;
    const auto& spec = root.spec();
    if (!texture->_rootTexture) {
        view.type = spec.type;
        view.mip_count = spec.mip_levels;
        view.layer_count = spec.layers;
        view.min_lod_clamp = root.min_lod_clamp();
        view.swizzle = root.swizzle();
    }
    // D1 stores the Metal array length for a volume. The 02 view describes
    // the whole Z extent at the base mip and locates Z separately from faces.
    if (view.type == tex::TextureType::d3)
        view.layer_count = root.mips()[view.base_mip].depth;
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
                             NSUInteger z, std::optional<tex::Aspect> requestedAspect = std::nullopt)
{
    auto* owner = texture ? (texture->_rootTexture ?: texture) : nil;
    if (!texture || !texture->layout || !owner->layout) {
        piano::direct::record_failure(piano::direct::FailureReason::texture_span_invalid,
                                     "site=texture_span detail=missing Direct texture layout");
        return {};
    }
    const auto& root = *owner->layout;
    const auto view = directRootView(texture, root);
    const auto viewFormat = texture->layout->spec().format;
    const bool split = root.spec().format == tex::Format::depth32_stencil8;
    const bool packed = viewFormat == tex::Format::depth24_stencil8 || viewFormat == tex::Format::x24_stencil8;
    const auto viewAspect = directViewAspect(viewFormat);
    auto aspect = requestedAspect.value_or(viewAspect);
    if (viewAspect == tex::Aspect::stencil && aspect == tex::Aspect::all)
        aspect = tex::Aspect::stencil;
    if (!((aspect == tex::Aspect::all && !split) ||
          (aspect == tex::Aspect::depth && viewAspect == tex::Aspect::depth) ||
          (aspect == tex::Aspect::stencil && (packed || split || viewAspect == tex::Aspect::stencil)))) {
        piano::direct::record_failure(piano::direct::FailureReason::texture_span_invalid,
                                     "site=texture_span detail=invalid Direct texture aspect");
        return {};
    }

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
    // NAMDirectHeap is an NAMDirectObject, not an NAMDirectResource, and has no
    // allocationID. The heap only supplies allocationOffset, so a view's identity
    // stays the heap-placed resource's own: its buffer or its owner texture.
    const uint64_t identity = surface ? (uint64_t{1} << 63) | IOSurfaceGetID(surface)
                                     : [(NAMDirectResource*)buffer ?: owner allocationID];

    // A D1 alias already stores absolute mip and face ranges. The restricted
    // layout is useful for the effective format only. Locate against the root
    // plane so neither its offset nor the cached view is applied twice.
    auto located = tex::locate(plane, view, u32(level), u32(slice), u32(z), end);
    const auto owned = tex::Bounds{located.start, located.start + std::min(located.bytes, end - located.start)};
    const bool volume = view.type == tex::TextureType::d3;
    const auto remaining = volume ? located.depth - z - 1 : view.layer_count - slice - 1;
    auto flagStride = !located.flagBytes ? 0 : root.spec().type == tex::TextureType::d3
                                             ? located.flagBytes : plane.flag_layer_stride();
    // The attachment can address all remaining layers. Check the last flag
    // slice against the backing without adding unvalidated offsets or strides.
    if (located.flagBytes &&
        (located.flags > end || located.flagBytes > end - located.flags ||
         (flagStride && remaining > (end - located.flags - located.flagBytes) / flagStride))) {
        piano::direct::record_failure(piano::direct::FailureReason::texture_span_invalid,
                                     "site=texture_span detail=Direct UBWC flags exceed their backing");
        located.flags = located.flagBytes = 0;
        located.flagPitch = 0;
        flagStride = 0;
    }
    const auto flags = tex::Bounds{located.flags, located.flags + located.flagBytes};
    const tex::Subresource sub{located.start, located.bytes, plane.layer_stride(located.level),
        located.flags, located.flagBytes, flagStride, located.pitch, located.flagPitch};
    const uint8_t mask = packed ? (aspect == tex::Aspect::depth ? 1 : aspect == tex::Aspect::stencil ? 2 : 3) : 0;
    return {std::move(backing), sub, identity, allocationOffset, owner, &root, view, format, aspect,
            mask, owned, flags, located, end};
}

[[maybe_unused]] static tex::Footprint directFootprint(NAMDirectTexture* texture, const DirectSpan& span,
                                                      uint32_t blockBytes, uint32_t blockRows)
{
    if (!span.rootLayout)
        return {};
    auto* owner = texture ? (texture->_rootTexture ?: texture) : nil;
    if (owner != span.rootOwner) {
        piano::direct::record_failure(piano::direct::FailureReason::texture_span_invalid,
                                     "site=texture_footprint detail=Direct footprint belongs to a different root texture");
        if (!owner)
            return {};
        const auto rootSpan = directSpan(owner, 0, 0, 0);
        return {rootSpan.plane, rootSpan.plane, rootSpan.plane, rootSpan.flags, rootSpan.flags, false};
    }
    const auto& sub = span.located;
    const uint64_t rowBytes = ((uint64_t(sub.width) + sub.blockWidth - 1) / sub.blockWidth) * sub.blockBytes;
    const uint32_t rows = (sub.height + sub.blockHeight - 1) / sub.blockHeight;
    return tex::footprint(sub, span.plane, span.flags, rowBytes, rows, blockBytes, blockRows);
}

[[maybe_unused]] static tex::FootprintRuns directFootprint(const DirectSpan& span, tex::BlockPoint origin,
                                                          tex::BlockExtent extent,
                                                          tex::OperationAlignment operation = {})
{
    if (!span.rootLayout)
        return {};
    return tex::footprint(*span.rootLayout, span.located, origin, extent, span.aspect,
                          span.plane, span.flags, operation);
}
