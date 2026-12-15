/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>

namespace piano::a830::tex {

enum class Format : uint32_t {
#define DIRECT_FORMAT(name, metal, id, ...) name = id,
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
};

enum class Numeric { Unorm, Srgb, Snorm, Uint, Sint, Float, XR, Depth, Stencil };

struct FormatInfo {
    Format format;
    uint32_t bytes, hw_format, swap;
    Numeric numeric;
    uint32_t channels, block_width, block_height;

    constexpr bool integer() const { return numeric == Numeric::Uint || numeric == Numeric::Sint ||
                                           numeric == Numeric::Stencil; }
    constexpr bool blocked() const { return block_width > 1; }
    constexpr bool depth_stencil() const { return numeric == Numeric::Depth || numeric == Numeric::Stencil; }
    constexpr bool buffer_only() const { return bytes % 3 == 0; }
    constexpr bool color() const { return !blocked() && !buffer_only() && !depth_stencil() && numeric != Numeric::XR; }
    constexpr bool blend() const { return color() && !integer(); }
    constexpr bool storage() const { return color() && !(bytes == 2 && channels > 2); }
    constexpr bool ubwc() const { return !blocked() && !buffer_only() && bytes > 1 && format != Format::rgb9e5_float; }
    constexpr uint32_t rb() const
    {
        if (format == Format::a1bgr5_unorm) return 0x0a;
        return hw_format == 0x36 ? 0x37 : hw_format;
    }
    constexpr uint32_t rb_swap() const { return format == Format::a1bgr5_unorm ? 3 : swap; }
    constexpr bool rg8() const { return bytes == 2 && channels == 2; }
};

inline constexpr FormatInfo format_table[] = {
#define DIRECT_FORMAT(name, metal, id, pipe, bytes, hw, swap, kind, n, w, h) \
    {Format::name, bytes, hw, swap, Numeric::kind, n, w, h},
#include "DirectFormats.inc"
#undef DIRECT_FORMAT
};

constexpr const FormatInfo& format_info(Format format)
{
    for (const auto& row : format_table)
        if (row.format == format)
            return row;
    throw std::invalid_argument("unknown texture format");
}

enum class TextureType { d1, d2, d2_array, d3, cube, cube_array, d1_array, buffer };
enum class LayoutMode { linear, tiled, ubwc };
enum class Swizzle { red, green, blue, alpha, zero, one };
using ComponentMapping = std::array<Swizzle, 4>;
inline constexpr ComponentMapping identity_swizzle{
    Swizzle::red, Swizzle::green, Swizzle::blue, Swizzle::alpha,
};

struct LinearImport {
    uint32_t row_pitch;
    uint64_t offset = 0;
};

struct TextureSpec {
    Format format = Format::rgba8_unorm;
    TextureType type = TextureType::d2;
    LayoutMode mode = LayoutMode::linear; // Preferred. Inspect the generated mip layouts.
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;  // Z extent of a 3D texture.
    uint32_t layers = 1; // Face count for cubes, 1 for a 3D texture.
    uint32_t mip_levels = 1;
    bool mutable_format = false;
    std::optional<LinearImport> linear_import; // Single-sample, single-level 2D IOSurface plane.
    uint32_t samples = 1; // A830 supports 2x and 4x for 2D and 2D-array textures.
};

struct MipLayout {
    uint32_t width, height, depth;
    uint32_t row_pitch;
    uint64_t offset;      // Color offset for layer/Z slice zero, in allocation bytes.
    uint64_t slice_bytes; // Color bytes per layer/Z slice at this mip.
    LayoutMode mode;
    uint32_t flag_pitch;
    uint64_t flag_offset;
    uint64_t flag_slice_bytes; // Zero when this mip has no UBWC metadata.
};

class TextureLayout {
public:
    static TextureLayout create(const TextureSpec& spec);

    const TextureSpec& spec() const { return spec_; }
    std::span<const MipLayout> mips() const { return {mips_.data(), spec_.mip_levels}; }
    uint64_t size_bytes() const { return size_; }
    uint32_t base_alignment() const { return base_alignment_; }
    uint32_t row_alignment() const { return row_alignment_; }
    bool tile_all() const { return tile_all_; }
    uint64_t layer_stride(uint32_t level) const;
    TextureLayout stencil_plane() const;
    uint64_t stencil_offset() const { return stencil_offset_; }
    uint64_t flag_layer_stride() const { return flag_layer_stride_; }

private:
    static constexpr uint32_t max_mips = 15;
    TextureLayout() = default;
    TextureSpec spec_;
    std::array<MipLayout, max_mips> mips_{};
    uint64_t size_ = 0, stencil_offset_ = 0;
    uint64_t layer_stride_ = 0;
    uint64_t flag_layer_stride_ = 0;
    uint32_t base_alignment_ = 0;
    uint32_t row_alignment_ = 0;
    bool tile_all_ = false;
};

struct GpuAllocation {
    uint64_t iova;
    uint64_t size_bytes;
};

inline constexpr uint32_t remaining = std::numeric_limits<uint32_t>::max();

struct TextureView {
    std::optional<TextureType> type; // Defaults to the texture's type.
    uint32_t base_mip = 0;
    uint32_t mip_count = remaining;
    // For cubes use face indices/counts. For 3D, use a one-mip d2/d2_array
    // view to select Z slices. A d3 view uses the mip's whole Z extent.
    uint32_t base_layer = 0;
    uint32_t layer_count = remaining;
    float min_lod_clamp = 0; // In the parent texture's mip coordinates.
    ComponentMapping swizzle = identity_swizzle;
};

using TextureDescriptor = std::array<uint32_t, 16>;

struct TextureDescriptors {
    TextureDescriptor sampled;
    TextureDescriptor storage;
};

struct TypedBufferView {
    Format format = Format::r32_uint;
    uint64_t offset = 0;
    uint32_t element_count = 0; // Texels in the buffer span, including any structure padding.
    uint32_t structure_texels = 1;
    ComponentMapping swizzle = identity_swizzle;
};

inline constexpr uint32_t max_typed_buffer_elements = (1u << 29) - 1;

enum class Filter { nearest, linear };
enum class MipFilter { none, nearest, linear };
enum class AddressMode { repeat, clamp_to_edge, mirror_repeat, clamp_to_border };
enum class Compare { never, less, equal, less_equal, greater, not_equal, greater_equal, always };
enum class BorderColor { transparent_black, opaque_black, transparent_white, opaque_white };

struct SamplerSpec {
    Filter min_filter = Filter::nearest;
    Filter mag_filter = Filter::nearest;
    MipFilter mip_filter = MipFilter::none;
    AddressMode s = AddressMode::clamp_to_edge;
    AddressMode t = AddressMode::clamp_to_edge;
    AddressMode r = AddressMode::clamp_to_edge;
    uint32_t max_anisotropy = 1;
    Compare depth_compare = Compare::never; // The shader selects comparison sampling.
    float min_lod = 0;
    float max_lod = 4095.0f / 256;
    float lod_bias = 0;
    bool normalized_coordinates = true;
    bool seamless_cube = true;
    BorderColor border_color = BorderColor::transparent_black;
    std::optional<uint32_t> border_table_index; // Index into a caller-managed border table.
};

using SamplerDescriptor = std::array<uint32_t, 4>;

// Invalid dimensions, views, state, or GPU spans throw std::invalid_argument.
TextureDescriptors pack_texture(const TextureLayout& layout, const TextureView& view,
                                GpuAllocation allocation);
TextureDescriptor pack_typed_buffer(const TypedBufferView& view, GpuAllocation allocation);
SamplerDescriptor pack_sampler(const SamplerSpec& sampler);
TextureDescriptor sampler_slot(const SamplerDescriptor& sampler);

enum class BindPoint { Compute, Graphics };

// Index the same 64-byte heap from texture, sampler and image instructions.
// Keep buffer residency and cache synchronization with the caller.
class DescriptorTable {
public:
    explicit DescriptorTable(std::span<TextureDescriptor> slots) : slots_(slots) {}
    void set(uint32_t index, const TextureDescriptor& descriptor);
    void set(uint32_t index, const SamplerDescriptor& sampler);
private:
    std::span<TextureDescriptor> slots_;
};

} // namespace piano::a830::tex
