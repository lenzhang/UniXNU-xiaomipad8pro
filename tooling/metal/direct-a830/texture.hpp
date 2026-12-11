/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

#include "freedreno_dev_info.h"
#include "fdl/freedreno_layout.h"

namespace piano::a830::detail {

using ImageDescriptor = std::array<uint32_t, FDL6_TEX_CONST_DWORDS>;

struct ImageLayout {
    fdl_layout layout{};
    PixelFormat format;
    std::optional<std::array<ImageDescriptor, 2>> borrowed_descriptors;
};

std::shared_ptr<const ImageLayout> image_layout(uint32_t chip, PixelFormat format,
                                                uint32_t width, uint32_t height, uint32_t row_bytes);
ImageDescriptor image_descriptor(const ImageLayout& layout, uint64_t address, bool storage);
ImageDescriptor sampler_descriptor(uint32_t state, bool integer);
uint32_t sampler_state(const Sampler& sampler);
uint32_t texture_sample_type(PixelFormat format);
bool texture_has_alpha(PixelFormat format);
uint32_t texture_integer_channels(PixelFormat format);

} // namespace piano::a830::detail
