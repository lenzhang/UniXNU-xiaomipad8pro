/* SPDX-License-Identifier: MIT */
#include "texture.hpp"

#include "compiler.h"

#include "fd6_hw.h"
#include "a8xx_descriptors.xml.h"

#include <algorithm>
#include <stdexcept>

namespace piano::a830::detail {
namespace {

pipe_format mesa_format(PixelFormat format)
{
    switch (format) {
#define DIRECT_FORMAT(name, metal, id, pipe, ...) case PixelFormat::name: return PIPE_FORMAT_##pipe;
#include "tex/DirectFormats.inc"
#undef DIRECT_FORMAT
    }
    throw std::invalid_argument("unsupported compute texture format");
}

uint32_t address_word(SamplerAddress mode)
{
    // MTLSamplerAddressMode values packed in the translator's SamplerWord.
    switch (mode) {
    case SamplerAddress::clamp_to_edge: return 0;
    case SamplerAddress::repeat: return 2;
    case SamplerAddress::mirror_repeat: return 3;
    case SamplerAddress::clamp_to_zero: return 4;
    }
    throw std::invalid_argument("unsupported compute sampler address mode");
}

tex::AddressMode hardware_address(uint32_t state)
{
    switch (state & 7) {
    case 0: return tex::AddressMode::clamp_to_edge;
    case 2: return tex::AddressMode::repeat;
    case 3: return tex::AddressMode::mirror_repeat;
    case 4: return tex::AddressMode::clamp_to_border;
    }
    throw std::invalid_argument("unsupported compute sampler address mode");
}

} // namespace

std::shared_ptr<const ImageLayout> image_layout(uint32_t chip, PixelFormat format,
                                                uint32_t width, uint32_t height, uint32_t row_bytes,
                                                uint64_t max_bo_bytes)
{
    const auto fmt = mesa_format(format);
    const uint64_t minimum = uint64_t(util_format_get_nblocksx(fmt, width)) * util_format_get_blocksize(fmt);
    if (!width || !height || width > 16384 || height > 16384 ||
        (row_bytes && row_bytes < minimum) ||
        std::max<uint64_t>(minimum, row_bytes) * util_format_get_nblocksy(fmt, height) > max_bo_bytes)
        throw std::invalid_argument("compute texture dimensions or pitch are out of range");

    const fd_dev_id id{.chip_id = chip};
    const auto info = fd_dev_info(&id);
    const fdl_image_params params{.format = fmt, .nr_samples = 1, .width0 = width, .height0 = height,
                                  .depth0 = 1, .mip_levels = 1, .array_size = 1};
    const fdl_explicit_layout pitch{.offset = 0, .pitch = row_bytes};
    auto image = std::make_shared<ImageLayout>();
    image->format = format;
    if (!fdl6_layout_image(&image->layout, &info, &params, row_bytes ? &pitch : nullptr) ||
        !image->layout.size || image->layout.size > max_bo_bytes ||
        uint64_t(image->layout.pitch0) * 8 > A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET__MASK)
        throw std::invalid_argument("compute texture layout exceeds the A830 pitch or BO limit");
    return image;
}

ImageDescriptor image_descriptor(const ImageLayout& image, uint64_t address, bool storage)
{
    if (image.borrowed_descriptors)
        return (*image.borrowed_descriptors)[storage];
    const auto* layout = &image.layout;
    fdl_view_args args{.iova = address, .level_count = 1, .layer_count = 1,
                             .swiz = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
                             .format = layout->format, .type = FDL_VIEW_TYPE_2D};
    if (image.format == PixelFormat::bgra10_xr || image.format == PixelFormat::bgra10_xr_srgb)
        std::swap(args.swiz[0], args.swiz[2]);
    fdl6_view view{};
    fdl6_view_init<A8XX>(&view, &layout, &args, true);
    ImageDescriptor result;
    std::ranges::copy(storage ? std::span(view.storage_descriptor) : std::span(view.descriptor),
                      result.begin());
    return result;
}

tex::SamplerDescriptor sampler_descriptor(uint32_t state, bool integer, const Sampler* sampler)
{
    // AIR converts Metal pixel coordinates before sampling.
    return tex::pack_sampler({
        .min_filter = !integer && (state & 2) ? tex::Filter::linear : tex::Filter::nearest,
        .mag_filter = !integer && (state & 4) ? tex::Filter::linear : tex::Filter::nearest,
        .mip_filter = tex::MipFilter((state >> 3) & 3),
        .s = hardware_address(state >> 5),
        .t = hardware_address(state >> 8),
        .r = hardware_address(state >> 11),
        .max_anisotropy = sampler ? sampler->max_anisotropy : 1,
        .min_lod = sampler ? sampler->min_lod : 0,
        .max_lod = !(state & 24) ? 0 : sampler ? sampler->max_lod : 4095.0f / 256,
    });
}

uint32_t sampler_state(const Sampler& sampler)
{
    return uint32_t(!sampler.normalized_coordinates) |
           (uint32_t(sampler.min_filter == SamplerFilter::linear) << 1) |
           (uint32_t(sampler.mag_filter == SamplerFilter::linear) << 2) |
           (address_word(sampler.address_s) << 5) |
           (address_word(sampler.address_t) << 8) |
           (address_word(sampler.address_r) << 11) | (sampler.mip_filter << 3);
}

uint32_t texture_sample_type(PixelFormat format)
{
    const auto fmt = mesa_format(format);
    if (util_format_is_pure_uint(fmt)) return PIANO_DIRECT_TEX_UINT;
    if (util_format_is_pure_sint(fmt)) return PIANO_DIRECT_TEX_SINT;
    return PIANO_DIRECT_TEX_FLOAT;
}

bool texture_has_alpha(PixelFormat format)
{
    return util_format_has_alpha(mesa_format(format));
}

uint32_t texture_integer_channels(PixelFormat format)
{
    if (texture_sample_type(format) == PIANO_DIRECT_TEX_FLOAT)
        return 0;
    const auto* desc = util_format_description(mesa_format(format));
    uint32_t result = 0;
    for (unsigned c = 0; c < 4; ++c)
        result |= (32u - desc->channel[c % desc->nr_channels].size) << (8 * c);
    return result;
}

} // namespace piano::a830::detail

#include "tex/DirectTextureIO.hpp"
#include <bit>
#include <cstring>
#include <vector>

namespace piano::a830::tex {
namespace {
uint64_t span_bytes(uint64_t row, uint64_t pitch, uint32_t count)
{
    if (pitch < row || (count > 1 && pitch > (UINT64_MAX - row) / (count - 1)))
        throw std::out_of_range("invalid texture transfer pitch");
    return row + (count - 1) * pitch;
}
} // namespace

Transfer Transfer::region(const TextureLayout& layout, uint32_t level, uint32_t slice,
                          uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d,
                          uint64_t pitch, uint64_t image, Aspect aspect)
{
    const auto& spec = layout.spec();
    const auto& info = format_info(spec.format);
    const bool split = spec.format == Format::depth32_stencil8;
    if (!w || !h || !d || level >= spec.mip_levels || slice >= spec.layers || spec.samples != 1 ||
        (aspect != Aspect::all && !split && spec.format != Format::depth24_stencil8))
        throw std::invalid_argument("invalid texture subresource or aspect");
    const auto& mip = layout.mips()[level];
    const auto bw = info.block_width, bh = info.block_height;
    if (x >= mip.width || y >= mip.height || z >= mip.depth || w > mip.width - x ||
        h > mip.height - y || d > mip.depth - z || x % bw || y % bh ||
        (w % bw && w != mip.width - x) || (h % bh && h != mip.height - y))
        throw std::out_of_range("texture transfer outside mip or partial interior block");
    const uint32_t cols = (w + bw - 1) / bw, rows = (h + bh - 1) / bh;
    const uint32_t bytes = aspect == Aspect::stencil ? 1 : split && aspect == Aspect::all ? 8 : info.bytes;
    if (cols > UINT32_MAX / bytes)
        throw std::out_of_range("texture transfer row too wide");
    const auto row = cols * bytes;
    if (!pitch) pitch = row;
    const auto span = span_bytes(row, pitch, rows);
    if (d == 1) image = span;
    if (!image) image = span_bytes(pitch, pitch, rows);
    auto plane = [&](const TextureLayout& l) {
        const auto& m = l.mips()[level];
        if (m.flag_slice_bytes)
            throw std::invalid_argument("CPU transfer requires uncompressed tile metadata");
        auto offset = m.offset + l.layer_stride(level) * (slice + z);
        if (m.mode == LayoutMode::linear)
            offset += uint64_t(y / bh) * m.row_pitch + uint64_t(x / bw) * format_info(l.spec().format).bytes;
        return Plane{l.spec().format, offset, l.layer_stride(level), m.row_pitch, m.mode != LayoutMode::linear};
    };
    return {plane(layout), split ? plane(layout.stencil_plane()) : Plane{}, aspect,
            x / bw, y / bh, cols, rows, d, row, pitch, image, span_bytes(span, image, d)};
}

void Transfer::copy(void* backing, void* linear, bool upload) const
{
    if (!backing || !linear)
        throw std::invalid_argument("missing texture transfer storage");
    // Same bank swizzle as PianoA830's RB_NC_MODE_CNTL. FDL consumes a
    // pointer to the selected mip, so use its actual pitch at level zero.
    constexpr fdl_ubwc_config banks{16, 6, FDL_MACROTILE_8_CHANNEL};
    auto transfer = [&](const Plane& p, uint32_t image, uint32_t line, char* data, bool write) {
        auto* gpu = static_cast<char*>(backing) + p.offset + p.stride * image;
        const auto& info = format_info(p.format);
        if (!p.tiled) {
            gpu += uint64_t(line) * p.pitch;
            if (write) std::memcpy(gpu, data, columns * info.bytes);
            else std::memcpy(data, gpu, columns * info.bytes);
            return;
        }
        fdl_layout l{};
        l.format = detail::mesa_format(PixelFormat(&info - format_table));
        l.cpp = info.bytes;
        l.pitch0 = p.pitch;
        l.nr_samples = 1;
        if (write)
            fdl6_memcpy_linear_to_tiled(x, y + line, columns, 1, gpu, data, &l, 0, columns * l.cpp, &banks);
        else
            fdl6_memcpy_tiled_to_linear(x, y + line, columns, 1, data, gpu, &l, 0, columns * l.cpp, &banks);
    };
    const bool split = stencil.pitch != 0;
    std::vector<char> scratch(split || aspect != Aspect::all ? columns * 5 : 0);
    for (uint32_t i = 0; i < images; ++i) {
        for (uint32_t j = 0; j < rows; ++j) {
            auto* cpu = static_cast<char*>(linear) + image_pitch * i + pitch * j;
            if (scratch.empty() || (split && aspect != Aspect::all)) {
                transfer(aspect == Aspect::stencil ? stencil : main, i, j, cpu, upload);
                continue;
            }
            char* z = scratch.data();
            char* s = z + 4 * columns;
            // Preserve the other aspect of packed Z24S8 on partial uploads.
            if (!upload || !split) transfer(main, i, j, z, false);
            if (!upload && split) transfer(stencil, i, j, s, false);
            for (unsigned k = 0; k < columns; ++k) {
                auto* pixel = cpu + k * (row_bytes / columns);
                auto* depth = z + k * 4;
                auto* ref = split ? s + k : depth + 3;
                if (aspect != Aspect::stencil) {
                    if (upload) std::memcpy(depth, pixel, split ? 4 : 3);
                    else {
                        std::memset(pixel, 0, split ? 8 : 4);
                        std::memcpy(pixel, depth, split ? 4 : 3);
                    }
                }
                if (aspect != Aspect::depth) {
                    if (upload) *ref = pixel[split ? 4 : 0];
                    else pixel[split ? 4 : 0] = *ref;
                }
            }
            if (upload) {
                transfer(main, i, j, z, true);
                if (split) transfer(stencil, i, j, s, true);
            }
        }
    }
}
} // namespace piano::a830::tex
