/* SPDX-License-Identifier: MIT
 * The texture layout follows Mesa fd6_layout.c.
 * Copyright © 2018 Rob Clark <robclark@freedesktop.org> — privacy-scan: ok (published Mesa copyright attribution)
 * Copyright © 2018-2019 Google, Inc.
 */
#include "DirectTextureDescriptors.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace piano::a830::tex {
namespace {

constexpr uint32_t page = 4096;
constexpr uint64_t address_limit = uint64_t{1} << 49; // BASE_HI has 17 bits.
constexpr uint32_t max_image_dimension = 16384;
constexpr uint32_t max_volume_dimension = 2048;
constexpr uint32_t linear_mip_threshold = 16;
constexpr float max_lod = 4095.0f / 256;

constexpr uint64_t align_up(uint64_t value, uint32_t alignment)
{
    return (value + alignment - 1) & ~(uint64_t(alignment) - 1);
}

constexpr uint32_t minify(uint32_t value, uint32_t level)
{
    return std::max(1u, value >> level);
}

constexpr uint32_t round_up_blocks(uint32_t extent, uint32_t block)
{
    return (extent + block - 1) / block;
}

constexpr bool is_cube(TextureType type)
{
    return type == TextureType::cube || type == TextureType::cube_array;
}

constexpr bool is_1d(TextureType type)
{
    return type == TextureType::d1 || type == TextureType::d1_array;
}

struct Block {
    uint32_t width, height;
};

constexpr Block flag_block(const TextureSpec& spec, uint32_t cpp)
{
    if (format_info(spec.format).rg8() && spec.samples == 1 && !spec.mutable_format)
        return {16, 8};
    if (spec.samples > 1 && cpp / spec.samples <= 2)
        return {16 / spec.samples, 4};
    if (cpp == 32)
        return {4, 2};
    return {cpp > 4 ? 64 / cpp : 16, 4};
}

void validate_spec(const TextureSpec& spec)
{
    if (static_cast<unsigned>(spec.type) > static_cast<unsigned>(TextureType::d1_array) ||
        static_cast<unsigned>(spec.mode) > static_cast<unsigned>(LayoutMode::ubwc))
        throw std::invalid_argument("unknown texture type or layout mode");

    const bool volume = spec.type == TextureType::d3;
    const auto max_extent = volume ? max_volume_dimension : max_image_dimension;
    if (!spec.width || !spec.height || !spec.depth || !spec.layers ||
        spec.width > max_extent || spec.height > max_extent || spec.depth > max_extent ||
        !spec.mip_levels || spec.mip_levels > uint32_t(std::bit_width(std::max({spec.width, spec.height, spec.depth}))))
        throw std::invalid_argument("texture dimensions or mip count are out of range");

    if (spec.samples != 1 && ((spec.samples != 2 && spec.samples != 4) ||
        (spec.type != TextureType::d2 && spec.type != TextureType::d2_array) ||
        spec.mip_levels != 1 || spec.linear_import))
        throw std::invalid_argument("texture type or layout does not support this sample count");

    if ((!volume && spec.depth != 1) ||
        ((volume || spec.type == TextureType::d1 || spec.type == TextureType::d2) && spec.layers != 1) ||
        (is_1d(spec.type) && (spec.height != 1 || format_info(spec.format).depth_stencil())) ||
        (is_cube(spec.type) && (spec.width != spec.height || spec.layers % 6)) ||
        (spec.type == TextureType::cube && spec.layers != 6))
        throw std::invalid_argument("texture extents do not match the texture type");
}

uint32_t format_word(const FormatInfo& format, bool swap_rb, const ComponentMapping& components)
{
    // Gen8 uses X/Y/Z/W = 3/4/5/6 and ZERO/ONE = 1/2.
    constexpr std::array encodings{3u, 4u, 5u, 6u, 1u, 2u};
    // Linear 1555 has its own sampler code. Tiled reads use canonical 5551.
    uint32_t word = (!swap_rb && format.format == Format::a1bgr5_unorm ? 0x0a : format.hw_format) |
                    ((swap_rb ? format.swap : 0u) << 8);
    for (unsigned i = 0; i < components.size(); ++i) {
        auto component = static_cast<unsigned>(components[i]);
        // A wide XR plane is RGBA16_UNORM with B and R interchanged.
        // Compose that mapping with the caller's view, including gathers.
        if (format.numeric == Numeric::XR && format.bytes == 8 && (component == 0 || component == 2))
            component = 2 - component;
        if (format.channels == 3 && !format.blocked() && format.numeric != Numeric::XR && component == 3)
            component = unsigned(Swizzle::one);
        if (format.block_width == 2 && component < 3)
            component = (component + 2) % 3; // packed 4:2:2 Cr, Y, Cb
        if (format.format == Format::x24_stencil8 && component < 2)
            component = component ? unsigned(Swizzle::zero) : unsigned(Swizzle::green);
        if (component >= encodings.size())
            throw std::invalid_argument("unknown texture swizzle");
        word |= encodings[component] << (10 + i * 3);
    }
    return word;
}

uint32_t range_count(uint32_t base, uint32_t requested, uint32_t total)
{
    if (base >= total || !requested || (requested != remaining && requested > total - base))
        throw std::invalid_argument("texture view range is out of bounds");
    return requested == remaining ? total - base : requested;
}

void validate_span(GpuAllocation allocation, uint64_t offset, uint64_t bytes, uint32_t alignment)
{
    if (!allocation.iova || allocation.iova >= address_limit ||
        offset > allocation.size_bytes || bytes > allocation.size_bytes - offset ||
        offset >= address_limit - allocation.iova || bytes > address_limit - allocation.iova - offset ||
        (allocation.iova + offset) % alignment)
        throw std::invalid_argument("GPU allocation is too small, outside the descriptor address space or misaligned");
}

uint32_t lod_fixed(float lod)
{
    return static_cast<uint32_t>(std::clamp(lod, 0.0f, max_lod) * 256);
}

uint32_t texture_type(TextureType type)
{
    switch (type) {
    case TextureType::d1:
    case TextureType::d1_array: return 0; // A6XX_TEX_1D
    case TextureType::d2:
    case TextureType::d2_array: return 1;
    case TextureType::cube:
    case TextureType::cube_array: return 2;
    case TextureType::d3: return 3;
    case TextureType::buffer: return 4;
    }
    throw std::invalid_argument("unknown texture view type");
}

} // namespace

TextureLayout TextureLayout::create(const TextureSpec& spec)
{
    const auto& info = format_info(spec.format);
    if (spec.type == TextureType::buffer) {
        const auto base = spec.linear_import.value_or(LinearImport{0});
        const uint64_t bytes = uint64_t(spec.width) * info.bytes;
        const unsigned alignment = std::min(4u, info.bytes & -info.bytes);
        if (!spec.width || spec.width > max_typed_buffer_elements || spec.height != 1 || spec.depth != 1 ||
            spec.mip_levels != 1 || spec.samples != 1 || spec.layers != 1 || info.blocked() ||
            info.depth_stencil() || base.offset % alignment || base.offset > address_limit - bytes)
            throw std::invalid_argument("invalid typed buffer geometry");
        TextureLayout layout;
        layout.spec_ = spec;
        layout.base_alignment_ = layout.row_alignment_ = alignment;
        layout.layer_stride_ = bytes;
        layout.size_ = base.offset + bytes;
        layout.mips_[0] = {.width = spec.width, .height = 1, .depth = 1,
            .row_pitch = base.row_pitch ? base.row_pitch : uint32_t(std::min<uint64_t>(bytes, UINT32_MAX)),
            .offset = base.offset, .slice_bytes = bytes, .mode = LayoutMode::linear};
        return layout;
    }
    validate_spec(spec);
    if (info.buffer_only())
        throw std::invalid_argument("three-component format requires a typed buffer");
    if (info.blocked() && spec.samples != 1)
        throw std::invalid_argument("block formats cannot be multisampled");
    const auto format_bytes = info.bytes;
    const auto threshold = linear_mip_threshold * info.block_width;
    const auto cpp = format_bytes * spec.samples;
    const bool volume = spec.type == TextureType::d3;
    const bool depth = format_info(spec.format).depth_stencil();
    const bool rg8 = format_info(spec.format).rg8() && spec.samples == 1 && !spec.mutable_format;
    const bool tiled = depth || (spec.mode != LayoutMode::linear && !is_1d(spec.type) &&
                                 spec.width >= threshold);
    // A830 lacks 8-bpp UBWC. FDL also disables UBWC for mipmapped volumes with Z > 1.
    const bool ubwc = tiled && spec.mode == LayoutMode::ubwc && format_info(spec.format).ubwc() && cpp <= 32 &&
                      spec.width >= threshold && (spec.depth == 1 || spec.mip_levels == 1);

    TextureLayout layout;
    layout.spec_ = spec;
    layout.base_alignment_ = tiled ? page : 64;
    layout.tile_all_ = depth;
    const uint32_t pitch_per_tile = rg8 || cpp == 1 ? 128 : 64 * std::max(cpp, 4u);
    const uint32_t tile_height = rg8 || cpp == 1 ? 32 : 16;
    layout.row_alignment_ = tiled ? pitch_per_tile : 64 * cpp;

    // IOSurface luma/chroma planes can end immediately after their last row.
    // GMEM validates its own store padding before using such an import.
    const bool exact_rows = spec.linear_import && (info.numeric == Numeric::XR || info.channels <= 2);
    uint64_t import_offset = 0;
    const uint32_t row_bytes = round_up_blocks(spec.width, info.block_width) * cpp;
    uint32_t pitch0 = uint32_t(align_up(row_bytes, layout.row_alignment_));
    if (spec.linear_import) {
        const auto& imported = *spec.linear_import;
        layout.row_alignment_ = exact_rows ? 64 : std::max(64u, 16 * cpp);
        if (tiled || spec.mode != LayoutMode::linear || spec.type != TextureType::d2 || spec.mip_levels != 1 ||
            imported.row_pitch < row_bytes || imported.row_pitch % layout.row_alignment_ ||
            imported.row_pitch >= (1u << 21) || imported.offset % layout.base_alignment_ ||
            imported.offset >= address_limit)
            throw std::invalid_argument("invalid linear texture import pitch, offset or geometry");
        import_offset = imported.offset;
        pitch0 = imported.row_pitch;
    }

    const auto [block_width, block_height] = flag_block(spec, cpp);
    const bool mipmapped = spec.mip_levels > 1;
    const uint32_t flag_height_alignment = mipmapped ? 64 : 16;
    const auto flag_width = mipmapped ? std::bit_ceil(spec.width) : spec.width;
    const auto flag_height = mipmapped ? std::bit_ceil(spec.height) : spec.height;
    const auto flag_width0 = uint32_t(align_up(round_up_blocks(flag_width, block_width), 64));
    const auto flag_height0 = uint32_t(align_up(round_up_blocks(flag_height, block_height), flag_height_alignment));

    uint64_t color_bytes = 0;
    uint64_t min_volume_stride = 0;
    for (uint32_t level = 0; level < spec.mip_levels; ++level) {
        auto& mip = layout.mips_[level];
        mip.width = minify(spec.width, level);
        mip.height = minify(spec.height, level);
        mip.depth = minify(spec.depth, level);
        mip.row_pitch = uint32_t(align_up(minify(pitch0, level), layout.row_alignment_));
        const bool tiled_level = tiled && (depth || mip.width >= threshold);
        mip.mode = tiled_level ? LayoutMode::tiled : LayoutMode::linear;

        // GMEM stores can overfetch the last level in 16x4 tiles.
        const uint32_t height_alignment = tiled_level ? tile_height :
            (!exact_rows && level + 1 == spec.mip_levels ? 4 : 1);
        const uint64_t rows_bytes = align_up(round_up_blocks(mip.height, info.block_height), height_alignment) * mip.row_pitch;
        mip.offset = import_offset + color_bytes;
        if (!volume) {
            mip.slice_bytes = rows_bytes;
        } else if (level == 0) {
            mip.slice_bytes = align_up(rows_bytes, page);
        } else if (min_volume_stride) {
            mip.slice_bytes = min_volume_stride;
        } else {
            const uint64_t quartered = std::max(uint64_t{1}, layout.mips_[0].slice_bytes >> (2 * level));
            const auto previous_pitch = layout.mips_[level - 1].row_pitch;
            const auto stride = mip.row_pitch == previous_pitch / 2 ? std::max(quartered, rows_bytes) : rows_bytes;
            mip.slice_bytes = align_up(stride, page);
            if (mip.row_pitch != previous_pitch / 2 || stride != quartered || mip.slice_bytes != stride)
                min_volume_stride = mip.slice_bytes;
        }
        color_bytes += mip.slice_bytes * mip.depth;

        if (ubwc && tiled_level) {
            mip.mode = LayoutMode::ubwc;
            color_bytes = align_up(color_bytes, page);
            mip.flag_pitch = uint32_t(align_up(minify(flag_width0, level), 64));
            const auto flag_rows = align_up(minify(flag_height0, level), flag_height_alignment);
            mip.flag_slice_bytes = align_up(mip.flag_pitch * flag_rows, page);
            mip.flag_offset = layout.flag_layer_stride_;
            layout.flag_layer_stride_ += mip.flag_slice_bytes;
        }
    }

    layout.layer_stride_ = volume ? 0 : align_up(color_bytes, page);
    const auto slice_count = volume ? spec.depth : spec.layers;
    const uint64_t fixed_color = volume || spec.linear_import ? color_bytes : 0;
    const uint64_t color_stride = fixed_color ? 0 : layout.layer_stride_;
    const uint64_t flag_stride = layout.flag_layer_stride_;
    const uint64_t space = address_limit - import_offset;
    if (fixed_color > space || color_stride + flag_stride > (space - fixed_color) / slice_count)
        throw std::invalid_argument("texture allocation exceeds the descriptor address space");
    const uint64_t flags_bytes = flag_stride * slice_count;
    for (uint32_t level = 0; level < spec.mip_levels; ++level)
        layout.mips_[level].offset += flags_bytes;

    const uint64_t total_color = fixed_color + color_stride * slice_count;
    layout.size_ = import_offset + flags_bytes + total_color;
    if (spec.format == Format::depth32_stencil8) {
        layout.stencil_offset_ = layout.size_;
        layout.size_ = layout.stencil_plane().size_bytes();
    }
    return layout;
}

TextureLayout TextureLayout::stencil_plane() const
{
    if (spec_.format != Format::depth32_stencil8)
        throw std::invalid_argument("no separate stencil plane");
    auto plane = spec_;
    plane.format = Format::stencil8;
    plane.mode = LayoutMode::tiled;
    auto result = create(plane);
    if (result.size_ > address_limit - stencil_offset_)
        throw std::invalid_argument("stencil plane exceeds the texture address space");
    for (uint32_t i = 0; i < plane.mip_levels; ++i)
        result.mips_[i].offset += stencil_offset_;
    result.size_ += stencil_offset_;
    return result;
}

uint64_t TextureLayout::layer_stride(uint32_t level) const
{
    if (level >= spec_.mip_levels)
        throw std::invalid_argument("texture mip level is out of bounds");
    return spec_.type == TextureType::d3 ? mips_[level].slice_bytes : layer_stride_;
}

TextureDescriptors pack_texture(const TextureLayout& layout, const TextureView& view, GpuAllocation allocation)
{
    const auto& spec = layout.spec();
    const auto type = view.type.value_or(spec.type);
    if (spec.type == TextureType::buffer || type == TextureType::buffer) {
        if (type != spec.type || view.base_layer || view.base_mip ||
            range_count(0, view.layer_count, 1) != 1 || range_count(0, view.mip_count, 1) != 1)
            throw std::invalid_argument("invalid typed buffer view");
        const auto words = pack_typed_buffer({.format = spec.format, .offset = layout.mips()[0].offset,
            .element_count = spec.width, .swizzle = view.swizzle}, allocation);
        return {words, words};
    }
    const auto hw_type = texture_type(type);
    const auto levels = range_count(view.base_mip, view.mip_count, spec.mip_levels);
    const auto& mip = layout.mips()[view.base_mip];
    const bool volume = spec.type == TextureType::d3;
    const auto layers = range_count(view.base_layer, view.layer_count, volume ? mip.depth : spec.layers);
    const bool cube = is_cube(type);
    if (is_1d(type) != is_1d(spec.type) ||
        ((type == TextureType::d1 || type == TextureType::d2) && layers != 1)
        || (spec.samples > 1 && type != TextureType::d2 && type != TextureType::d2_array) ||
        (type == TextureType::d3 && (!volume || view.base_layer || layers != mip.depth)) ||
        (volume && type != TextureType::d3 && (levels != 1 || cube)) ||
        (cube && (spec.width != spec.height || layers % 6)) ||
        (type == TextureType::cube && layers != 6) || layers >= (1u << 12) ||
        !std::isfinite(view.min_lod_clamp))
        throw std::invalid_argument("texture view type, layer count or minimum LOD is out of range");

    validate_span(allocation, 0, layout.size_bytes(), layout.base_alignment());
    const uint64_t stride = layout.layer_stride(view.base_mip);
    if (stride / page >= (1u << 23))
        throw std::invalid_argument("texture layer stride exceeds ARRAY_SLICE_OFFSET");
    const uint64_t base = allocation.iova + mip.offset + stride * view.base_layer;
    const auto& format = format_info(spec.format);
    const bool tiled_layout = layout.mips()[0].mode != LayoutMode::linear;
    const bool tiled_mip = mip.mode != LayoutMode::linear;

    TextureDescriptors result{};
    auto& d = result.sampled;
    d[0] = uint32_t(base);
    d[1] = uint32_t(base >> 32) | (hw_type << 17) | ((cube ? layers / 6 : layers) << 20);
    d[2] = mip.width | (mip.height << 15) | (uint32_t(std::countr_zero(spec.samples)) << 30);
    d[3] = format_word(format, !tiled_layout || spec.mutable_format, view.swizzle);
    d[4] = (tiled_mip ? 3u : 0u) | (uint32_t(layout.tile_all()) << 4) | (uint32_t(format.numeric == Numeric::Srgb) << 5);
    d[5] = uint32_t(spec.mutable_format && tiled_mip) << 31;
    d[6] = (mip.row_pitch * 8) | ((uint32_t(std::countr_zero(layout.row_alignment())) - 6u) << 24) | ((levels - 1) << 28);
    d[7] = uint32_t(stride / page);
    d[9] = lod_fixed(view.min_lod_clamp - float(view.base_mip)) << 19;

    if (type == TextureType::d3) {
        const auto terminal_pages = layout.mips().back().slice_bytes / page;
        // A single-level view uses only ARRAY_SLICE_OFFSET. For multiple levels,
        // a large terminal stride is safe only while the hardware can quarter it.
        if (terminal_pages >= 16) {
            for (uint32_t i = 1; i < levels; ++i) {
                if (layout.mips()[view.base_mip + i].slice_bytes != (stride >> (2 * i)))
                    throw std::invalid_argument("3D minimum layer stride exceeds MIN_ARRAY_SLIZE_OFFSET");
            }
        }
        d[7] |= uint32_t(terminal_pages & 15) << 24;
    }

    if (mip.mode == LayoutMode::ubwc) {
        const uint64_t flag_stride = layout.flag_layer_stride();
        if (mip.flag_pitch / 64 >= (1u << 8) || flag_stride / page >= (1u << 15))
            throw std::invalid_argument("UBWC metadata pitch exceeds its descriptor field");
        const auto [block_width, block_height] = flag_block(spec, format.bytes * spec.samples);
        const uint64_t flag = allocation.iova + mip.flag_offset + flag_stride * view.base_layer;
        const auto log_w = uint32_t(std::bit_width(round_up_blocks(mip.width, block_width) - 1));
        const auto log_h = uint32_t(std::bit_width(round_up_blocks(mip.height, block_height) - 1));
        d[4] |= uint32_t(flag) | (1u << 2);
        d[5] |= uint32_t(flag >> 32) | ((mip.flag_pitch / 64) << 17);
        d[8] = uint32_t(flag_stride / page) | (log_w << 24) | (log_h << 28);
    }

    result.storage = d;
    if (spec.format == Format::depth24_stencil8 || spec.format == Format::x24_stencil8)
        result.storage[3] = (d[3] & ~255u) | (mip.mode == LayoutMode::ubwc ? 0x91 : 0x30);
    if (cube)
        result.storage[1] = uint32_t(base >> 32) | (1u << 17) | (layers << 20);
    return result;
}

TextureDescriptor pack_typed_buffer(const TypedBufferView& view, GpuAllocation allocation)
{
    const auto& format = format_info(view.format);
    if (format.blocked() || !view.element_count || view.element_count > max_typed_buffer_elements ||
        !view.structure_texels || view.structure_texels >= (1u << 12))
        throw std::invalid_argument("typed buffer element count or structure size is out of range");
    validate_span(allocation, view.offset, uint64_t(view.element_count) * format.bytes, std::min(format.bytes & -format.bytes, 4u));
    const auto base = allocation.iova + view.offset;
    TextureDescriptor words{};
    words[0] = uint32_t(base); // INSTANCE_DESC_BASE_LO keeps the intra-cache-line bits.
    words[1] = uint32_t(base >> 32) | (4u << 17) | (view.structure_texels << 20);
    words[2] = view.element_count;
    words[3] = format_word(format, true, view.swizzle);
    words[4] = uint32_t(format.numeric == Numeric::Srgb) << 5;
    return words;
}

SamplerDescriptor pack_sampler(const SamplerSpec& sampler)
{
    const auto min = static_cast<uint32_t>(sampler.min_filter);
    const auto mag = static_cast<uint32_t>(sampler.mag_filter);
    const auto mip = static_cast<uint32_t>(sampler.mip_filter);
    const auto s = static_cast<uint32_t>(sampler.s);
    const auto t = static_cast<uint32_t>(sampler.t);
    const auto r = static_cast<uint32_t>(sampler.r);
    const auto compare = static_cast<uint32_t>(sampler.depth_compare);
    const auto border = static_cast<uint32_t>(sampler.border_color);
    const auto table = sampler.border_table_index.value_or(0);
    if (min > 1 || mag > 1 || mip > 2 || s > 3 || t > 3 || r > 3 || compare > 7 || border > 3 ||
        table >= (1u << 25) || !sampler.max_anisotropy || sampler.max_anisotropy > 16 ||
        !std::isfinite(sampler.min_lod) || !std::isfinite(sampler.max_lod) || !std::isfinite(sampler.lod_bias) ||
        sampler.min_lod > sampler.max_lod)
        throw std::invalid_argument("sampler state is out of range");

    const auto aniso = uint32_t(std::bit_width(sampler.max_anisotropy >> 1));
    const uint32_t bias = uint32_t(int32_t(std::clamp(sampler.lod_bias, -16.0f, 4095.0f / 256) * 256)) & 0x1fff;
    const bool fast_border = (s == 3 || t == 3 || r == 3) && !sampler.border_table_index;
    return {
        uint32_t(sampler.mip_filter == MipFilter::linear) | (uint32_t(sampler.mip_filter == MipFilter::none) << 1) |
            ((mag && aniso ? 2u : mag) << 2) | ((min && aniso ? 2u : min) << 4) |
            (s << 6) | (t << 9) | (r << 12) | (bias << 16) | (aniso << 29),
        lod_fixed(sampler.max_lod) | (lod_fixed(sampler.min_lod) << 12) | (compare << 26) |
            (uint32_t(!sampler.seamless_cube) << 30) | (uint32_t(!sampler.normalized_coordinates) << 31),
        fast_border ? (1u | (border << 1)) : (table << 7),
        0,
    };
}

TextureDescriptor sampler_slot(const SamplerDescriptor& sampler)
{
    TextureDescriptor slot{};
    std::ranges::copy(sampler, slot.begin());
    return slot;
}

void DescriptorTable::set(uint32_t index, const TextureDescriptor& descriptor)
{
    if (index >= slots_.size())
        throw std::invalid_argument("descriptor index exceeds table capacity");
    slots_[index] = descriptor;
}

void DescriptorTable::set(uint32_t index, const SamplerDescriptor& sampler)
{
    set(index, sampler_slot(sampler));
}

} // namespace piano::a830::tex
