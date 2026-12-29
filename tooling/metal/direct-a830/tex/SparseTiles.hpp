/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Textures and buffers that get their memory tile by tile while they are in use: which tiles a region names, which pages of the
// address range a tile is, and where each tile's memory is.
//
// Adapted from https://github.com/yzddmr6/onepluspad-2pro-macos b0ce91f9 and 5d6a7e1a (userland/metal/adreno/sparse.cc,
// userland/metal/driver/Sparse.{h,mm}; notice in ../air/slim-matrix/LICENSE.onepluspad-2pro-macos, record in tooling/metal/UPSTREAM).
// Changed: Direct's own TextureLayout in place of Mesa's fdl, four-sample 128-bit texels, and no Objective-C.
#pragma once

#include "DirectTextureDescriptors.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace piano::a830::tex {

inline constexpr uint32_t sparse_page = 4096;

struct TileShape {
    uint32_t width, height;
    bool operator==(const TileShape&) const = default;
};

// One 4 KiB macrotile in format blocks, matching Transfer::copy.
constexpr TileShape sparse_page_shape(const FormatInfo& format, uint32_t samples, bool mutable_format)
{
    const uint32_t bytes = format.bytes * samples;
    const bool narrow = bytes == 1 || (format.rg8() && samples == 1 && !mutable_format);
    const uint32_t height = (narrow ? 8 : bytes == 32 ? 2 : 4) * 4;
    return {sparse_page / (bytes * height), height};
}

// In format blocks. Only formats whose texels the GPU keeps tiled, in one plane, can be sparse. The XR formats are left out: the
// frontend converts them on the CPU, which has no view of a sparse texture.
constexpr std::optional<TileShape> sparse_tile_shape(const FormatInfo& format, TextureType type, uint32_t samples, uint32_t tile_bytes,
                                                     bool mutable_format = false)
{
    const bool one_row = type == TextureType::d1 || type == TextureType::d1_array || type == TextureType::buffer;
    const bool two_planes = format.format == Format::depth32_stencil8 || format.format == Format::x32_stencil8 ||
                            format.format == Format::depth24_stencil8 || format.format == Format::x24_stencil8;
    const bool shared_chroma = format.block_width == 2 && format.block_height == 1;
    if (one_row || two_planes || shared_chroma || format.buffer_only() || !format.texture_unit() || !std::has_single_bit(samples) ||
        samples > 8 || format.numeric == Numeric::Video || format.numeric == Numeric::XR ||
        (tile_bytes != 16384 && tile_bytes != 65536 && tile_bytes != 262144))
        return std::nullopt;
    // Below 16 bytes, Mesa's block_x/y_xormask swaps 1 KiB halves inside each page
    // according to its column and row. A copied mapping must alias the original
    // bytes, so every tile must start in an even column AND row. The larger
    // sizes already do. For four pages use 2x2 instead of a possible 1x4.
    if (tile_bytes == 4 * sparse_page && format.bytes * samples < 16) {
        const auto page = sparse_page_shape(format, samples, mutable_format);
        return TileShape{2 * page.width, 2 * page.height};
    }
    const uint32_t doublings = uint32_t(std::countr_zero(tile_bytes / (format.bytes * samples)));
    return TileShape{1u << (doublings + 1) / 2, 1u << doublings / 2};
}

struct SparseTile {
    uint32_t level, slice, x, y; // A layer, or a plane of a volume. The tail is a row of tiles at its first level.
    constexpr uint64_t key() const { return uint64_t(level) << 56 | uint64_t(slice) << 40 | uint64_t(y) << 20 | x; }
};

struct TileRegion {
    uint64_t x, y, z, width, height, depth; // In tiles.
};

// Tile `tile` of some memory, which `memory` keeps alive. A tile without memory has no place.
template <typename Memory>
struct TilePlace {
    std::shared_ptr<Memory> memory;
    uint32_t tile = 0;
};

struct PagePair {
    uint32_t page, memory_page;
};

// The page of a level's macrotile (x, y), 16 sectors of 256 bytes. Rows of them follow each other but for the bank swizzle, after
// Mesa's fdl6_get_bank_mask and fdl6_get_bank_shift with the banks {16, 6, FDL_MACROTILE_8_CHANNEL} of this GPU.
struct PageGrid {
    uint32_t block_width, block_height; // Of a page, in format blocks.
    uint32_t pitch, rows;               // Of the level, in pages.
    uint32_t bank_mask;

    static PageGrid of(const TextureLayout& layout, uint32_t level)
    {
        const auto& spec = layout.spec();
        const auto& format = format_info(spec.format);
        const auto& mip = layout.mips()[level];
        const uint32_t bytes = format.bytes * spec.samples;
        const auto page = sparse_page_shape(format, spec.samples, spec.mutable_format);
        PageGrid grid{page.width, page.height, 0, 0, 0};
        grid.pitch = mip.row_pitch / (grid.block_width * bytes);
        grid.rows = uint32_t(mip.slice_bytes / (uint64_t(grid.pitch) * sparse_page));
        const uint32_t banks = page.height == 32 ? 32 : 16;
        grid.bank_mask = (grid.pitch % banks ? 0 : 1) | (grid.pitch % (2 * banks) ? 0 : 2);
        return grid;
    }
    uint32_t page(uint32_t x, uint32_t y) const { return y * pitch + (x ^ (y & bank_mask) << 3); }
};

template <typename Memory>
class SparseTiles {
public:
    using Place = TilePlace<Memory>;

    SparseTiles(uint64_t buffer_bytes, uint32_t tile_bytes)
        : tile_bytes(tile_bytes), tail_level(1), tail_tiles(0), buffer_tiles_(buffer_bytes / tile_bytes) {}

    SparseTiles(const TextureLayout& layout, uint32_t tile_bytes) : tile_bytes(tile_bytes), layout_(layout)
    {
        const auto& spec = layout.spec();
        const auto shape = sparse_tile_shape(format_info(spec.format), spec.type, spec.samples, tile_bytes, spec.mutable_format);
        if (!shape || layout.mips()[0].mode != LayoutMode::tiled || !layout.tile_all())
            throw std::invalid_argument("a texture of this format, type or layout cannot be sparse");
        shape_ = *shape;
        while (tail_level < spec.mip_levels && blocks(tail_level).width >= shape_.width && blocks(tail_level).height >= shape_.height)
            ++tail_level;
        if (tail_level < spec.mip_levels)
            tail_tiles = uint32_t((tail_bytes() + tile_bytes - 1) / tile_bytes);
    }

    // The tiles in the order in which Metal gives them memory. None if some of them are beyond the level.
    std::optional<std::vector<SparseTile>> within(const TileRegion& region, uint32_t level, uint32_t slice) const
    {
        const auto whole = size_in_tiles(level);
        const auto fits = [](uint64_t from, uint64_t count, uint64_t all) { return from <= all && count <= all - from; };
        if (!fits(region.x, region.width, whole[0]) || !fits(region.y, region.height, whole[1]) ||
            !fits(region.z, region.depth, whole[2]) || slice >= (layout_ ? layout_->spec().layers : 1))
            return std::nullopt;
        std::vector<SparseTile> tiles;
        tiles.reserve(size_t(region.width * region.height * region.depth));
        for (uint64_t z = region.z; z < region.z + region.depth; ++z)
            for (uint64_t y = region.y; y < region.y + region.height; ++y)
                for (uint64_t x = region.x; x < region.x + region.width; ++x)
                    tiles.push_back({level, uint32_t(slice + z), uint32_t(x), uint32_t(y)}); // One of the two is zero.
        return tiles;
    }

    Place place_of(const SparseTile& tile) const
    {
        const auto found = places_.find(tile.key());
        return found == places_.end() ? Place{} : found->second;
    }

    // For the next changes().
    void put(const SparseTile& tile, Place place)
    {
        changed_.push_back(tile);
        if (place.memory)
            places_[tile.key()] = std::move(place);
        else
            places_.erase(tile.key());
    }

    struct Change {
        std::shared_ptr<Memory> memory; // None: the pages lose what they have.
        std::vector<PagePair> pages;    // Ascending, each page once.
    };

    // A snapshot, one change per memory. A bind can fail partway through a
    // batch. Keep every dirty tile so retrying publishes the latest desired
    // mapping even for pages that a previous request already changed.
    std::vector<Change> changes()
    {
        std::ranges::sort(changed_, {}, &SparseTile::key);
        changed_.erase(std::ranges::unique(changed_, {}, &SparseTile::key).begin(), changed_.end());
        std::vector<Change> result;
        for (const auto& tile : changed_) {
            const auto place = place_of(tile);
            auto change = std::ranges::find(result, place.memory, &Change::memory);
            if (change == result.end())
                change = result.insert(result.end(), Change{place.memory, {}});
            add_pages(tile, place.tile * (tile_bytes / sparse_page), change->pages);
        }
        for (auto& change : result)
            std::ranges::sort(change.pages, {}, &PagePair::page);
        return result;
    }

    // Only after the last BoBind of the snapshot has succeeded.
    void acknowledge() { changed_.clear(); }

    // Leaves no tile in place, and changes no page.
    template <typename Function>
    void take_all(Function&& each)
    {
        for (const auto& [key, place] : places_)
            each(place);
        places_.clear();
        changed_.clear();
    }

    uint64_t placed_bytes() const { return places_.size() * tile_bytes; }

    void add_pages(const SparseTile& tile, uint32_t memory, std::vector<PagePair>& out) const
    {
        const uint32_t pages = tile_bytes / sparse_page;
        if (!layout_) {
            for (uint32_t i = 0; i < pages; ++i)
                out.push_back({tile.x * pages + i, memory + i});
            return;
        }
        const auto& mip = layout_->mips()[tile.level];
        const auto start = uint32_t((mip.offset + tile.slice * layout_->layer_stride(tile.level)) / sparse_page);
        if (tile.level >= tail_level) {
            const auto end = uint32_t((tail_bytes() + sparse_page - 1) / sparse_page); // The next slice is right behind it.
            for (uint32_t i = 0, page = tile.x * pages; i < pages && page + i < end; ++i)
                out.push_back({start + page + i, memory + i});
            return;
        }
        const auto grid = PageGrid::of(*layout_, tile.level);
        const uint32_t across = shape_.width / grid.block_width, down = shape_.height / grid.block_height;
        for (uint32_t i = 0; i < pages; ++i) {
            const uint32_t x = tile.x * across + i % across, y = tile.y * down + i / across;
            if (x < grid.pitch && y < grid.rows) // A tile at an edge may be larger than the texture is there.
                out.push_back({start + grid.page(x, y), memory + i});
        }
    }

    // Metal 4 copies mappings, including holes. Snapshot the places before
    // changing any of them because source and destination can overlap.
    bool copy_mappings(const SparseTiles& source, std::span<const SparseTile> from, std::span<const SparseTile> to)
    {
        if (from.size() != to.size() || source.tile_bytes != tile_bytes)
            return false;
        std::vector<Place> places;
        places.reserve(from.size());
        for (const auto& tile : from)
            places.push_back(source.place_of(tile));
        for (size_t i = 0; i < to.size(); ++i)
            put(to[i], std::move(places[i]));
        return true;
    }

    const uint32_t tile_bytes;
    uint32_t tail_level = 0, tail_tiles = 0; // The tail: levels smaller than a tile, which share theirs. Per slice; of a volume, all planes.

private:
    TileShape blocks(uint32_t level) const
    {
        const auto& mip = layout_->mips()[level];
        const auto& format = format_info(layout_->spec().format);
        return {(mip.width + format.block_width - 1) / format.block_width, (mip.height + format.block_height - 1) / format.block_height};
    }

    uint64_t tail_bytes() const
    {
        const auto levels = layout_->mips();
        const auto& last = levels.back();
        return last.offset + last.slice_bytes * last.depth - levels[tail_level].offset;
    }

    std::array<uint64_t, 3> size_in_tiles(uint32_t level) const
    {
        if (!layout_)
            return {level ? 0 : buffer_tiles_, 1, 1};
        if (level > tail_level || level >= layout_->spec().mip_levels)
            return {};
        if (level == tail_level)
            return {tail_tiles, 1, 1};
        const auto size = blocks(level);
        return {(size.width + shape_.width - 1) / shape_.width, (size.height + shape_.height - 1) / shape_.height,
                layout_->mips()[level].depth};
    }

    std::optional<TextureLayout> layout_;
    uint64_t buffer_tiles_ = 0;
    TileShape shape_{};
    std::unordered_map<uint64_t, Place> places_;
    std::vector<SparseTile> changed_;
};

} // namespace piano::a830::tex
