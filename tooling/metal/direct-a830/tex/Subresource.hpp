/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectTextureDescriptors.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace piano::a830::tex {

#if !__has_include("DirectFormats.inc")
enum class Aspect { all, depth, stencil };
#endif

// A location describes one slice. For a whole-volume view, depth also reports
// the minified Z extent from which that slice was selected.
namespace subresource_geometry {
struct Subresource {
    uint64_t start, bytes, flags, flagBytes;
    uint32_t pitch, flagPitch, width, height, depth, level, layer, z;
    LayoutMode mode;
    uint32_t blockBytes = 0, blockWidth = 1, blockHeight = 1;
    uint32_t flagBlockWidth = 0, flagBlockHeight = 0;
    bool splitChannels = false;
};
} // namespace subresource_geometry

// CX2 already uses Subresource for its layout-local stride record.
using LocatedSubresource = subresource_geometry::Subresource;
#if !__has_include("DirectFormats.inc")
using subresource_geometry::Subresource;
#endif

struct Bounds { uint64_t begin, end; };
struct Footprint {
    Bounds logical, owned, padded, flagOwned, flagPadded;
    bool needsStage;
};

struct BlockPoint { uint32_t x, y; };
struct BlockExtent { uint32_t width, height; };

struct OperationAlignment {
    uint32_t widthBytes = 1, height = 1;
    uint32_t flagWidthBytes = 1, flagHeight = 1;
};

struct FootprintRuns : Footprint {
    std::vector<Bounds> logicalRuns, dataRuns, flagRuns;
};

struct TypedBufferSpan {
    TypedBufferView view;
    Bounds bytes;
};

namespace subresource_detail {

inline uint64_t add(uint64_t a, uint64_t b)
{
    if (b > UINT64_MAX - a)
        throw std::out_of_range("subresource offset overflows");
    return a + b;
}

inline uint64_t multiply(uint64_t a, uint64_t b)
{
    if (a && b > UINT64_MAX / a)
        throw std::out_of_range("subresource size overflows");
    return a * b;
}

inline uint64_t ceil_divide(uint64_t n, uint64_t d)
{
    return n / d + (n % d != 0);
}

inline uint32_t count(uint32_t base, uint32_t requested, uint32_t total)
{
    if (base >= total || !requested || (requested != remaining && requested > total - base))
        throw std::out_of_range("texture view range is out of bounds");
    return requested == remaining ? total - base : requested;
}

inline bool is_1d(TextureType type)
{
    return type == TextureType::d1 || type == TextureType::d1_array;
}

inline bool is_cube(TextureType type)
{
    return type == TextureType::cube || type == TextureType::cube_array;
}

inline bool is_buffer(TextureType type)
{
#if __has_include("DirectFormats.inc")
    return type == TextureType::buffer;
#else
    (void)type;
    return false;
#endif
}

inline void check_type(const TextureLayout& root, TextureType type, uint32_t levels, uint32_t layers)
{
    const auto& spec = root.spec();
    const bool volume = spec.type == TextureType::d3;
    const bool planar = type == TextureType::d2 || type == TextureType::d2_array;
    if (!(planar || is_1d(type) || is_cube(type) || type == TextureType::d3 || is_buffer(type)) ||
        is_buffer(type) != is_buffer(spec.type) || is_1d(type) != is_1d(spec.type) ||
        (type == TextureType::d3 && !volume) || (volume && type != TextureType::d3 && (!planar || levels != 1)) ||
        (spec.samples > 1 && !planar) ||
        ((type == TextureType::d1 || type == TextureType::d2) && layers != 1) ||
        (is_cube(type) && (spec.width != spec.height || layers % 6)) ||
        (type == TextureType::cube && layers != 6))
        throw std::out_of_range("texture view type is incompatible with its range");
}

inline ComponentMapping substitute(const ComponentMapping& parent, ComponentMapping child)
{
    for (auto& channel : child) {
        const auto index = static_cast<unsigned>(channel);
        if (index < parent.size())
            channel = parent[index];
        if (static_cast<unsigned>(channel) > static_cast<unsigned>(Swizzle::one))
            throw std::out_of_range("unknown texture swizzle");
    }
    return child;
}

inline TextureView root_view(const TextureLayout& root, TextureView view)
{
    const auto& spec = root.spec();
    view.type = view.type.value_or(spec.type);
    view.mip_count = count(view.base_mip, view.mip_count, spec.mip_levels);
    const auto layers = spec.type == TextureType::d3 ? root.mips()[view.base_mip].depth : spec.layers;
    view.layer_count = count(view.base_layer, view.layer_count, layers);
    if (*view.type == TextureType::d3 && (view.base_layer || view.layer_count != layers))
        throw std::out_of_range("a volume view uses the whole Z extent");
    check_type(root, *view.type, view.mip_count, view.layer_count);
    if (!std::isfinite(view.min_lod_clamp))
        throw std::out_of_range("texture view LOD must be finite");
    view.swizzle = substitute(identity_swizzle, view.swizzle);
    return view;
}

struct FormatGeometry { uint32_t bytes, width, height; bool rg8; };

inline FormatGeometry format_geometry(Format format)
{
#if __has_include("DirectFormats.inc")
    const auto& info = format_info(format);
    return {info.bytes, info.block_width, info.block_height, info.rg8()};
#else
    // The legacy layout exposes unimported one-sample pitch alignment in
    // units of 64 texels, including forced-tiled depth32. No backing is created.
    return {TextureLayout::create({.format = format}).row_alignment() / 64,
            1, 1, format == Format::rg8_unorm};
#endif
}

inline BlockExtent flag_block(const TextureSpec& spec, FormatGeometry format)
{
    const uint32_t bytes = format.bytes * spec.samples;
    if (format.rg8 && spec.samples == 1 && !spec.mutable_format)
        return {16, 8};
    if (spec.samples > 1 && format.bytes <= 2)
        return {16 / spec.samples, 4};
    if (bytes == 32)
        return {4, 2};
    return {bytes > 4 ? 64 / bytes : 16, 4};
}

inline LocatedSubresource slice(const TextureLayout& root, uint32_t level, uint32_t layer, uint32_t z)
{
    const auto& spec = root.spec();
    const bool volume = spec.type == TextureType::d3;
    if (level >= spec.mip_levels)
        throw std::out_of_range("texture mip is out of bounds");
    const auto& mip = root.mips()[level];
    if (layer >= spec.layers || z >= (volume ? mip.depth : 1))
        throw std::out_of_range("texture slice is out of bounds");

    const auto format = format_geometry(spec.format);
    const uint64_t index = volume ? z : layer;
    const auto start = add(mip.offset, multiply(index, root.layer_stride(level)));
    const auto flagStride = volume ? mip.flag_slice_bytes : root.flag_layer_stride();
    const auto flags = mip.flag_slice_bytes ? add(mip.flag_offset, multiply(index, flagStride)) : 0;
    const auto flagBlock = mip.flag_slice_bytes ? flag_block(spec, format) : BlockExtent{};
    return {start, mip.slice_bytes, flags, mip.flag_slice_bytes, mip.row_pitch, mip.flag_pitch,
            mip.width, mip.height, mip.depth, level, layer, z, mip.mode, format.bytes * spec.samples,
            format.width, format.height, flagBlock.width, flagBlock.height,
            format.rg8 && spec.samples == 1 && !spec.mutable_format};
}

inline bool contains(Bounds owned, Bounds span)
{
    return span.begin == span.end || (span.begin >= owned.begin && span.end <= owned.end);
}

inline void validate_ownership(Bounds owned, Bounds flags)
{
    if (owned.begin > owned.end || flags.begin > flags.end)
        throw std::out_of_range("invalid plane ownership");
}

struct Rect { uint64_t x0, y0, x1, y1; };

inline Rect align(Rect rect, uint32_t width, uint32_t height)
{
    if (!width || !height)
        throw std::out_of_range("operation alignment must be nonzero");
    return {rect.x0 - rect.x0 % width, rect.y0 - rect.y0 % height,
            multiply(ceil_divide(rect.x1, width), width),
            multiply(ceil_divide(rect.y1, height), height)};
}

inline Bounds rows_bounds(uint64_t start, uint32_t pitch, Rect rect)
{
    return {add(add(start, multiply(rect.y0, pitch)), rect.x0),
            add(add(start, multiply(rect.y1 - 1, pitch)), rect.x1)};
}

inline Rect flag_rect(const LocatedSubresource& sub, Rect data)
{
    if (!sub.blockBytes || !sub.flagBlockWidth || !sub.flagBlockHeight || !sub.flagPitch)
        throw std::out_of_range("missing UBWC flag geometry");
    const auto flagBlockBytes = uint64_t(sub.flagBlockWidth) * sub.blockBytes;
    return {data.x0 / flagBlockBytes, data.y0 / sub.flagBlockHeight,
            ceil_divide(data.x1, flagBlockBytes), ceil_divide(data.y1, sub.flagBlockHeight)};
}

inline void append(std::vector<Bounds>& runs, Bounds run)
{
    if (!runs.empty() && run.begin >= runs.back().begin && run.begin <= runs.back().end)
        runs.back().end = std::max(runs.back().end, run.end);
    else
        runs.push_back(run);
}

inline void canonicalize(std::vector<Bounds>& runs)
{
    std::ranges::sort(runs, {}, &Bounds::begin);
    size_t size = 0;
    for (const auto run : runs) {
        if (size && run.begin <= runs[size - 1].end)
            runs[size - 1].end = std::max(runs[size - 1].end, run.end);
        else
            runs[size++] = run;
    }
    runs.resize(size);
}

template<class Emit>
void rows(uint64_t start, uint32_t pitch, Rect rect, Emit emit)
{
    if (rect.x1 - rect.x0 >= pitch) {
        emit(rows_bounds(start, pitch, rect));
        return;
    }
    for (auto y = rect.y0; y < rect.y1; ++y)
        emit(rows_bounds(start, pitch, {rect.x0, y, rect.x1, y + 1}));
}

// A830 tile groups contain sixteen 256-byte sectors. The low address bits
// select a sector and the high bits select the group within a pitch band.
inline BlockExtent tile_geometry(const LocatedSubresource& sub)
{
    const auto bytes = sub.blockBytes;
    if (!std::has_single_bit(bytes) || bytes > 64)
        throw std::out_of_range("tiled format block size is out of range");
    const uint32_t height = sub.splitChannels || bytes == 1 ? 8 : bytes >= 32 ? 2 : 4;
    return {256 / (bytes * height), height};
}

inline uint64_t sector_offset(uint64_t x, uint64_t y, uint64_t bandPitch, uint32_t blockBytes)
{
    const auto x0 = x % 2;
    const auto y0 = y % 2;
    const auto y1 = (y / 2) % 2;
    const auto bank = x0 ^ y1;
    const auto low = bank + 2 * (bank ^ y0) + 4 * (x0 ^ y0);
    // On the eight-channel A830, narrow formats also mix the sector's
    // neighboring columns and pitch band into the low three bits.
    const auto sector = low ^ (blockBytes < 16 ? ((x & 6) ^ (y & 4)) : 0);
    const auto band = y / 4;
    auto column = add(multiply(x / 2, 2048), sector * 256);
    if (bandPitch % 65536 == 0)
        column ^= (band % 2) * 32768;
    if (bandPitch % 131072 == 0)
        column ^= (band & 2) * 32768;
    return add(multiply(band, bandPitch), column);
}

inline uint32_t sector_element(uint32_t x, uint32_t y)
{
    // Coordinate bits in ascending address order within a sector.
    const uint32_t bits[] = {x & 1, y & 1, (x >> 1) & 1, (y >> 1) & 1,
                             (x >> 2) & 1, (x >> 3) & 1, (x >> 4) & 1, (y >> 2) & 1};
    uint32_t element = 0;
    for (uint32_t bit = 0; bit < std::size(bits); ++bit)
        element |= bits[bit] << bit;
    return element;
}

template<class Emit>
void tiled_runs(const LocatedSubresource& sub, Rect rect, Emit emit)
{
    if (sub.mode == LayoutMode::ubwc)
        rect = align(rect, sub.blockBytes * sub.flagBlockWidth, sub.flagBlockHeight);
    if (!sub.blockBytes || rect.x0 % sub.blockBytes || rect.x1 % sub.blockBytes)
        throw std::out_of_range("tiled operation must address whole format blocks");

    const auto tile = tile_geometry(sub);
    const uint64_t bandPitch = uint64_t(sub.pitch) * tile.height * 4;
    const uint64_t x0 = rect.x0 / sub.blockBytes, x1 = rect.x1 / sub.blockBytes;
    for (auto ty = rect.y0 / tile.height; ty < ceil_divide(rect.y1, tile.height); ++ty) {
        for (auto tx = x0 / tile.width; tx < ceil_divide(x1, tile.width); ++tx) {
            const auto x = tx * tile.width, y = ty * tile.height;
            const auto start = add(sub.start, sector_offset(tx, ty, bandPitch, sub.blockBytes));
            const auto left = std::max(x0, x) - x, right = std::min(x1, x + tile.width) - x;
            const auto top = std::max(rect.y0, y) - y, bottom = std::min(rect.y1, y + tile.height) - y;
            if (!left && !top && right == tile.width && bottom == tile.height) {
                emit(Bounds{start, add(start, 256)});
                continue;
            }
            const auto laneBytes = sub.splitChannels ? 1u : sub.blockBytes;
            for (auto row = top; row < bottom; ++row) {
                for (auto col = left; col < right; ++col) {
                    const auto byte = add(start, sector_element(uint32_t(col), uint32_t(row)) * laneBytes);
                    emit(Bounds{byte, add(byte, laneBytes)});
                    if (sub.splitChannels) {
                        const auto second = add(start, sector_element(uint32_t(col) + tile.width, uint32_t(row)));
                        emit(Bounds{second, add(second, 1)});
                    }
                }
            }
        }
    }
}

template<class Emit>
void data_runs(const LocatedSubresource& sub, Rect rect, Emit emit)
{
    if (sub.mode == LayoutMode::linear)
        rows(sub.start, sub.pitch, rect, emit);
    else
        tiled_runs(sub, rect, emit);
}

inline void check_logical(Bounds owned, Bounds logical)
{
    if (!contains(owned, logical))
        throw std::out_of_range("logical texture data exceeds its plane ownership");
}

inline Bounds enclosing(const std::vector<Bounds>& runs)
{
    return {runs.front().begin, runs.back().end};
}

} // namespace subresource_detail

// Both the root layout and parent's absolute view come from the root resource.
// A D1 restricted layout is a relative cache. Pass the retained original root
// and absolute parent view even when that cache is present.
inline TextureView compose(const TextureLayout& root, const TextureView& parent, const TextureView& child)
{
    using namespace subresource_detail;
    const auto p = root_view(root, parent);
    TextureView result = child;
    result.type = child.type.value_or(*p.type);
    result.mip_count = count(child.base_mip, child.mip_count, p.mip_count);
    result.base_mip = p.base_mip + child.base_mip;
    const bool wholeVolume = *p.type == TextureType::d3;
    if (*result.type == TextureType::d3 && !wholeVolume)
        throw std::out_of_range("a projected volume slice cannot select the whole volume");
    const auto available = wholeVolume ? root.mips()[result.base_mip].depth : p.layer_count;
    result.layer_count = count(child.base_layer, child.layer_count, available);
    result.base_layer = p.base_layer + child.base_layer;
    result.swizzle = substitute(p.swizzle, child.swizzle);
    if (!std::isfinite(child.min_lod_clamp))
        throw std::out_of_range("texture view LOD must be finite");
    result.min_lod_clamp = std::max({float(result.base_mip), p.min_lod_clamp,
                                    float(p.base_mip) + child.min_lod_clamp});
    return root_view(root, result);
}

inline LocatedSubresource locate(const TextureLayout& root, const TextureView& view, uint32_t level,
                                 uint32_t layer, uint32_t z, uint64_t allocationBytes)
{
    using namespace subresource_detail;
    const auto v = root_view(root, view);
    if (level >= v.mip_count)
        throw std::out_of_range("relative texture mip is out of bounds");
    const auto absoluteLevel = v.base_mip + level;
    const bool volume = root.spec().type == TextureType::d3;
    const bool wholeVolume = *v.type == TextureType::d3;
    if (layer >= (wholeVolume ? 1 : v.layer_count) || (!wholeVolume && z))
        throw std::out_of_range("relative texture slice is out of bounds");
    const auto face = volume ? 0u : v.base_layer + layer;
    const auto sliceZ = wholeVolume ? z : volume ? v.base_layer + layer : 0u;
    auto sub = slice(root, absoluteLevel, face, sliceZ);
    if (!wholeVolume)
        sub.depth = 1;

    // A short backing can still contain every logical texel of this slice.
    if (sub.start > allocationBytes || sub.bytes > allocationBytes - sub.start) {
        const auto rowBytes = ceil_divide(sub.width, sub.blockWidth) * sub.blockBytes;
        const auto rowCount = ceil_divide(sub.height, sub.blockHeight);
        const Rect rect{0, 0, rowBytes, rowCount};
        if (sub.mode == LayoutMode::linear)
            check_logical({0, allocationBytes}, rows_bounds(sub.start, sub.pitch, rect));
        else
            data_runs(sub, rect, [&](Bounds run) { check_logical({0, allocationBytes}, run); });
    }
    return sub;
}

// The origin-zero overload exposes a pitched logical envelope. The padded
// envelope also includes the physically addressed bytes for a tiled slice.
inline Footprint footprint(const LocatedSubresource& sub, Bounds owned, Bounds flags,
                           uint64_t rowBytes, uint32_t rows,
                           uint32_t storeBlockWidthBytes, uint32_t storeBlockHeight)
{
    using namespace subresource_detail;
    validate_ownership(owned, flags);
    Footprint result{{sub.start, sub.start}, owned, {sub.start, sub.start}, flags,
                     {sub.flags, sub.flags}, false};
    if (!rowBytes || !rows)
        return result;
    if (!sub.pitch || !sub.blockWidth || !sub.blockHeight || rowBytes > sub.pitch ||
        (sub.blockBytes && (rowBytes > ceil_divide(sub.width, sub.blockWidth) * sub.blockBytes ||
                            rows > ceil_divide(sub.height, sub.blockHeight))))
        throw std::out_of_range("logical texture rectangle exceeds its slice");
    const Rect rect{0, 0, rowBytes, rows};
    auto padded = align(rect, storeBlockWidthBytes, storeBlockHeight);
    result.logical = rows_bounds(sub.start, sub.pitch, rect);
    check_logical(owned, result.logical);
    if (sub.mode != LayoutMode::linear)
        padded = align(padded, sub.blockBytes, 1);
    result.padded = rows_bounds(sub.start, sub.pitch, padded);
    if (sub.mode != LayoutMode::linear) {
        tiled_runs(sub, rect, [&](Bounds run) { check_logical(owned, run); });
        tiled_runs(sub, padded, [&](Bounds run) {
            result.padded.begin = std::min(result.padded.begin, run.begin);
            result.padded.end = std::max(result.padded.end, run.end);
        });
    }
    result.needsStage = !contains(owned, result.padded);
    if (sub.flagBytes) {
        check_logical(flags, rows_bounds(sub.flags, sub.flagPitch, flag_rect(sub, rect)));
        result.flagPadded = rows_bounds(sub.flags, sub.flagPitch, flag_rect(sub, padded));
        result.needsStage |= !contains(flags, result.flagPadded);
    }
    return result;
}

// Coordinates are in format blocks within one absolute mip/face/Z. Alignment
// is measured from the selected plane's origin, and includes every sample.
inline FootprintRuns footprint(const TextureLayout& root, const LocatedSubresource& absolute,
                               BlockPoint origin, BlockExtent extent, Aspect aspect,
                               Bounds owned, Bounds flags, OperationAlignment operation = {})
{
    using namespace subresource_detail;
    validate_ownership(owned, flags);
    const auto format = root.spec().format;
    const TextureLayout* plane = &root;
#if __has_include("DirectFormats.inc")
    std::optional<TextureLayout> stencil;
    if (format == Format::depth32_stencil8) {
        if (aspect == Aspect::stencil) {
            stencil = root.stencil_plane();
            plane = &*stencil;
        } else if (aspect != Aspect::depth) {
            throw std::out_of_range("split depth/stencil storage requires a selected plane");
        }
    } else if (aspect != Aspect::all &&
               !((aspect == Aspect::depth && format_info(format).numeric == Numeric::Depth) ||
                 (aspect == Aspect::stencil && (format == Format::depth24_stencil8 ||
                                                format_info(format).numeric == Numeric::Stencil)))) {
        throw std::out_of_range("aspect is absent from the texture layout");
    }
#else
    if (aspect != Aspect::all && !(aspect == Aspect::depth && format == Format::depth32_float))
        throw std::out_of_range("aspect is absent from the texture layout");
#endif
    const auto sub = slice(*plane, absolute.level, absolute.layer, absolute.z);
    FootprintRuns result;
    static_cast<Footprint&>(result) = {{sub.start, sub.start}, owned, {sub.start, sub.start}, flags,
                                      {sub.flags, sub.flags}, false};
    if (!extent.width || !extent.height)
        return result;
    const auto width = ceil_divide(sub.width, sub.blockWidth);
    const auto height = ceil_divide(sub.height, sub.blockHeight);
    if (origin.x > width || extent.width > width - origin.x ||
        origin.y > height || extent.height > height - origin.y)
        throw std::out_of_range("texture box exceeds the selected mip");

    const Rect logical{uint64_t(origin.x) * sub.blockBytes, origin.y,
                       (uint64_t(origin.x) + extent.width) * sub.blockBytes, uint64_t(origin.y) + extent.height};
    // A byte alignment smaller than an element is useful for linear transfers.
    // A tiled transfer can touch only whole elements.
    auto padded = align(logical, operation.widthBytes, operation.height);
    if (sub.mode != LayoutMode::linear)
        padded = align(padded, sub.blockBytes, 1);
    data_runs(sub, logical, [&](Bounds run) { append(result.logicalRuns, run); });
    data_runs(sub, padded, [&](Bounds run) { append(result.dataRuns, run); });
    canonicalize(result.logicalRuns);
    canonicalize(result.dataRuns);
    result.logical = enclosing(result.logicalRuns);
    result.padded = enclosing(result.dataRuns);
    check_logical(owned, result.logical);
    result.needsStage = !contains(owned, result.padded);

    if (sub.flagBytes) {
        check_logical(flags, rows_bounds(sub.flags, sub.flagPitch, flag_rect(sub, logical)));
        const auto meta = align(flag_rect(sub, padded), operation.flagWidthBytes, operation.flagHeight);
        rows(sub.flags, sub.flagPitch, meta, [&](Bounds run) { append(result.flagRuns, run); });
        result.flagPadded = enclosing(result.flagRuns);
        result.needsStage |= !contains(flags, result.flagPadded);
    }
    return result;
}

inline TypedBufferSpan locate(const TypedBufferView& view, uint32_t first, uint32_t elements,
                              uint64_t allocationBytes)
{
    using namespace subresource_detail;
    if (!view.element_count || view.element_count > max_typed_buffer_elements ||
        !view.structure_texels || view.structure_texels >= (1u << 12) ||
        first > view.element_count || elements > view.element_count - first)
        throw std::out_of_range("typed buffer elements are out of bounds");
    const auto format = format_geometry(view.format);
    const auto bytes = multiply(view.element_count, format.bytes);
    if (format.width != 1 || format.height != 1 ||
        view.offset > allocationBytes || bytes > allocationBytes - view.offset)
        throw std::out_of_range("typed buffer span exceeds its backing");
    auto selected = view;
    selected.offset += multiply(first, format.bytes);
    selected.element_count = elements;
    return {selected, {selected.offset, add(selected.offset, multiply(elements, format.bytes))}};
}

} // namespace piano::a830::tex
