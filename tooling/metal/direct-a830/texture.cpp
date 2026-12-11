/* SPDX-License-Identifier: MIT */
#include "texture.hpp"

#include "compiler.h"
#include "NativeAdrenoABI.h"

#include "fd6_hw.h"
#include "a8xx_descriptors.xml.h"

#include <algorithm>
#include <stdexcept>

namespace piano::a830::detail {
namespace {

pipe_format mesa_format(PixelFormat format)
{
    switch (format) {
    case PixelFormat::rgba8_unorm: return PIPE_FORMAT_R8G8B8A8_UNORM;
    case PixelFormat::bgra8_unorm: return PIPE_FORMAT_B8G8R8A8_UNORM;
    case PixelFormat::r32_float: return PIPE_FORMAT_R32_FLOAT;
    case PixelFormat::rgba16_float: return PIPE_FORMAT_R16G16B16A16_FLOAT;
    case PixelFormat::rgba32_float: return PIPE_FORMAT_R32G32B32A32_FLOAT;
    case PixelFormat::r32_uint: return PIPE_FORMAT_R32_UINT;
    case PixelFormat::r32_sint: return PIPE_FORMAT_R32_SINT;
    case PixelFormat::r16_float: return PIPE_FORMAT_R16_FLOAT;
    case PixelFormat::r16_uint: return PIPE_FORMAT_R16_UINT;
    case PixelFormat::rg16_float: return PIPE_FORMAT_R16G16_FLOAT;
    case PixelFormat::rgba8_uint: return PIPE_FORMAT_R8G8B8A8_UINT;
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

a6xx_tex_clamp hardware_address(uint32_t state)
{
    switch (state & 7) {
    case 0: return A6XX_TEX_CLAMP_TO_EDGE;
    case 2: return A6XX_TEX_REPEAT;
    case 3: return A6XX_TEX_MIRROR_REPEAT;
    case 4: return A6XX_TEX_CLAMP_TO_BORDER;
    }
    throw std::invalid_argument("unsupported compute sampler address mode");
}

} // namespace

std::shared_ptr<const ImageLayout> image_layout(uint32_t chip, PixelFormat format,
                                                uint32_t width, uint32_t height, uint32_t row_bytes)
{
    const auto fmt = mesa_format(format);
    const uint64_t minimum = uint64_t(width) * util_format_get_blocksize(fmt);
    constexpr uint64_t limit = UINT64_C(1) << NativeAdrenoAbiMaxBoBytesShift;
    if (!width || !height || width > 16384 || height > 16384 ||
        (row_bytes && row_bytes < minimum) ||
        std::max<uint64_t>(minimum, row_bytes) * height > limit)
        throw std::invalid_argument("compute texture dimensions or pitch are out of range");

    const fd_dev_id id{.chip_id = chip};
    const auto info = fd_dev_info(&id);
    const fdl_image_params params{.format = fmt, .nr_samples = 1, .width0 = width, .height0 = height,
                                  .depth0 = 1, .mip_levels = 1, .array_size = 1};
    const fdl_explicit_layout pitch{.offset = 0, .pitch = row_bytes};
    auto image = std::make_shared<ImageLayout>();
    image->format = format;
    if (!fdl6_layout_image(&image->layout, &info, &params, row_bytes ? &pitch : nullptr) ||
        !image->layout.size || image->layout.size > limit ||
        uint64_t(image->layout.pitch0) * 8 > A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET__MASK)
        throw std::invalid_argument("compute texture layout exceeds the A830 pitch or BO limit");
    return image;
}

ImageDescriptor image_descriptor(const ImageLayout& image, uint64_t address, bool storage)
{
    if (image.borrowed_descriptors)
        return (*image.borrowed_descriptors)[storage];
    const auto* layout = &image.layout;
    const fdl_view_args args{.iova = address, .level_count = 1, .layer_count = 1,
                             .swiz = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
                             .format = layout->format, .type = FDL_VIEW_TYPE_2D};
    fdl6_view view{};
    fdl6_view_init<A8XX>(&view, &layout, &args, true);
    ImageDescriptor result;
    std::ranges::copy(storage ? std::span(view.storage_descriptor) : std::span(view.descriptor),
                      result.begin());
    return result;
}

ImageDescriptor sampler_descriptor(uint32_t state, bool integer)
{
    const auto address_s = hardware_address(state >> 5);
    const auto address_t = hardware_address(state >> 8);
    ImageDescriptor descriptor{};
    descriptor[0] = A8XX_TEX_SAMP_0_MIPMAPING_DIS |
                    A8XX_TEX_SAMP_0_XY_MIN(!integer && (state & 2) ? A6XX_TEX_LINEAR : A6XX_TEX_NEAREST) |
                    A8XX_TEX_SAMP_0_XY_MAG(!integer && (state & 4) ? A6XX_TEX_LINEAR : A6XX_TEX_NEAREST) |
                    A8XX_TEX_SAMP_0_WRAP_S(address_s) |
                    A8XX_TEX_SAMP_0_WRAP_T(address_t) |
                    A8XX_TEX_SAMP_0_WRAP_R(A6XX_TEX_CLAMP_TO_EDGE);
    if (address_s == A6XX_TEX_CLAMP_TO_BORDER || address_t == A6XX_TEX_CLAMP_TO_BORDER)
        descriptor[2] = A8XX_TEX_SAMP_2_FASTBORDERCOLOREN |
                        A8XX_TEX_SAMP_2_FASTBORDERCOLOR(A6XX_BORDER_COLOR_0_0_0_0);
    // AIR lowering converts Metal pixel coordinates before sampling, so the
    // hardware descriptor always receives normalized coordinates.
    return descriptor;
}

uint32_t sampler_state(const Sampler& sampler)
{
    return uint32_t(!sampler.normalized_coordinates) |
           (uint32_t(sampler.min_filter == SamplerFilter::linear) << 1) |
           (uint32_t(sampler.mag_filter == SamplerFilter::linear) << 2) |
           (address_word(sampler.address_s) << 5) |
           (address_word(sampler.address_t) << 8);
}

uint32_t texture_sample_type(PixelFormat format)
{
    if (format == PixelFormat::r32_uint || format == PixelFormat::r16_uint ||
        format == PixelFormat::rgba8_uint)
        return PIANO_DIRECT_TEX_UINT;
    if (format == PixelFormat::r32_sint)
        return PIANO_DIRECT_TEX_SINT;
    return PIANO_DIRECT_TEX_FLOAT;
}

bool texture_has_alpha(PixelFormat format)
{
    return util_format_get_nr_components(mesa_format(format)) == 4;
}

uint32_t texture_integer_channels(PixelFormat format)
{
    // AIR packs (32 - channel width) into each byte for integer saturation.
    switch (format) {
    case PixelFormat::r16_uint: return 0x10101010;
    case PixelFormat::rgba8_uint: return 0x18181818;
    default: return 0;
    }
}

} // namespace piano::a830::detail
