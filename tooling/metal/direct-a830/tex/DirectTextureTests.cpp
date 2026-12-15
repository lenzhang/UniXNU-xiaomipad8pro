// SPDX-License-Identifier: MIT
#include "DirectTextureDescriptors.hpp"
#include "../pm4.hpp"

#include "fd6_hw.h"
#include "fdl/freedreno_layout.h"
#include "a8xx_descriptors.xml.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace piano::a830;
using namespace piano::a830::tex;

namespace {

constexpr uint64_t iova = 0x1234004000;
unsigned checks = 0;

void check(bool condition, std::string_view message)
{
    ++checks;
    if (!condition)
        throw std::runtime_error(std::string(message));
}

template <typename Function>
void rejects(Function&& function)
{
    try {
        function();
    } catch (const std::invalid_argument&) {
        ++checks;
        return;
    }
    throw std::runtime_error("invalid descriptor input was accepted");
}

void check_words(std::span<const uint32_t> actual, std::span<const uint32_t> expected,
                 std::string_view name)
{
    check(actual.size() == expected.size(), name);
    for (size_t i = 0; i < expected.size(); ++i) {
        if (actual[i] != expected[i]) {
            std::cerr << name << " dword " << i << ": actual=0x" << std::hex << actual[i]
                      << " expected=0x" << expected[i] << std::dec << '\n';
        }
        check(actual[i] == expected[i], name);
    }
}

struct FormatPair {
    Format direct;
    pipe_format mesa;
};

constexpr FormatPair formats[] = {
    {Format::r8_unorm, PIPE_FORMAT_R8_UNORM},
    {Format::rg8_unorm, PIPE_FORMAT_R8G8_UNORM},
    {Format::rgba8_unorm, PIPE_FORMAT_R8G8B8A8_UNORM},
    {Format::rgba8_srgb, PIPE_FORMAT_R8G8B8A8_SRGB},
    {Format::bgra8_unorm, PIPE_FORMAT_B8G8R8A8_UNORM},
    {Format::bgra8_srgb, PIPE_FORMAT_B8G8R8A8_SRGB},
    {Format::r16_float, PIPE_FORMAT_R16_FLOAT},
    {Format::rg16_float, PIPE_FORMAT_R16G16_FLOAT},
    {Format::rgba16_float, PIPE_FORMAT_R16G16B16A16_FLOAT},
    {Format::r32_float, PIPE_FORMAT_R32_FLOAT},
    {Format::rg32_float, PIPE_FORMAT_R32G32_FLOAT},
    {Format::rgba32_float, PIPE_FORMAT_R32G32B32A32_FLOAT},
    {Format::r32_uint, PIPE_FORMAT_R32_UINT},
    {Format::r32_sint, PIPE_FORMAT_R32_SINT},
    {Format::depth32_float, PIPE_FORMAT_Z32_FLOAT},
    {Format::bgr10a2_unorm, PIPE_FORMAT_B10G10R10A2_UNORM},
    {Format::r16_uint, PIPE_FORMAT_R16_UINT},
    {Format::rgba8_uint, PIPE_FORMAT_R8G8B8A8_UINT},
};

fdl_view_type mesa_type(TextureType type)
{
    switch (type) {
    case TextureType::d1:
    case TextureType::d1_array: return FDL_VIEW_TYPE_1D;
    case TextureType::d2:
    case TextureType::d2_array: return FDL_VIEW_TYPE_2D;
    case TextureType::d3: return FDL_VIEW_TYPE_3D;
    case TextureType::buffer: return FDL_VIEW_TYPE_BUFFER;
    case TextureType::cube:
    case TextureType::cube_array: return FDL_VIEW_TYPE_CUBE;
    }
    throw std::runtime_error("unhandled texture type in FDL comparison");
}

void against_fdl(TextureSpec spec, pipe_format format, TextureView view = {})
{
    const auto direct = TextureLayout::create(spec);
    const fd_dev_id id{.chip_id = 0x44050001};
    const auto device = fd_dev_info(&id);
    const bool depth = format == PIPE_FORMAT_Z32_FLOAT;
    const bool tiled = depth || (spec.mode != LayoutMode::linear &&
                                 spec.type != TextureType::d1 && spec.type != TextureType::d1_array);
    const bool ubwc = tiled && spec.mode == LayoutMode::ubwc &&
                      (format != PIPE_FORMAT_R8_UNORM || device.props.has_8bpp_ubwc);
    const fdl_image_params params{
        .format = format, .nr_samples = spec.samples, .width0 = spec.width, .height0 = spec.height,
        .depth0 = spec.depth, .mip_levels = spec.mip_levels, .array_size = spec.layers,
        .tile_mode = tiled ? TILE6_3 : TILE6_LINEAR, .ubwc = ubwc,
        .is_3d = spec.type == TextureType::d3, .is_mutable = spec.mutable_format,
    };
    fdl_explicit_layout explicit_layout{};
    if (spec.linear_import) {
        explicit_layout.offset = uint32_t(spec.linear_import->offset);
        explicit_layout.pitch = spec.linear_import->row_pitch;
    }
    fdl_layout layout{};
    check(fdl6_layout_image(&layout, &device, &params, spec.linear_import ? &explicit_layout : nullptr),
          "Mesa FDL layout succeeded");
    check(direct.size_bytes() == layout.size, "allocation size");
    check(direct.base_alignment() == layout.base_align, "base alignment");
    check(direct.row_alignment() == (1u << layout.pitchalign), "pitch alignment");
    check(direct.tile_all() == layout.tile_all, "small mip tiling rule");
    check(direct.flag_layer_stride() == layout.ubwc_layer_size, "UBWC layer stride");
    for (uint32_t level = 0; level < spec.mip_levels; ++level) {
        const auto& mip = direct.mips()[level];
        check(mip.offset == fdl_surface_offset(&layout, level, 0), "color offset");
        check(mip.row_pitch == fdl_pitch(&layout, level), "mip pitch");
        check(mip.slice_bytes == layout.slices[level].size0, "color slice size");
        check(direct.layer_stride(level) == fdl_layer_stride(&layout, level), "color layer stride");
        const auto mode = fdl_tile_mode(&layout, level) == TILE6_LINEAR ? LayoutMode::linear :
                          fdl_ubwc_enabled(&layout, level) ? LayoutMode::ubwc : LayoutMode::tiled;
        check(mip.mode == mode, "mip layout mode");
        if (mode == LayoutMode::ubwc) {
            check(mip.flag_offset == fdl_ubwc_offset(&layout, level, 0), "UBWC metadata offset");
            check(mip.flag_pitch == fdl_ubwc_pitch(&layout, level), "UBWC metadata pitch");
            check(mip.flag_slice_bytes == layout.ubwc_slices[level].size0, "UBWC slice size");
            check(mip.flag_offset < direct.mips()[0].offset, "UBWC metadata precedes color");
        }
    }

    const auto mip_layers = spec.type == TextureType::d3 ? direct.mips()[view.base_mip].depth : spec.layers;
    const auto layers = view.layer_count == remaining ? mip_layers - view.base_layer : view.layer_count;
    const auto levels = view.mip_count == remaining ? spec.mip_levels - view.base_mip : view.mip_count;
    fdl_view_args args{
        .iova = iova, .base_miplevel = view.base_mip, .level_count = levels,
        .base_array_layer = view.base_layer, .layer_count = layers,
        .min_lod_clamp = std::clamp(view.min_lod_clamp, float(view.base_mip), float(view.base_mip) + 4095.0f / 256),
        .format = format, .type = mesa_type(view.type.value_or(spec.type)),
    };
    std::ranges::transform(view.swizzle, args.swiz, [](Swizzle swizzle) { return uint8_t(swizzle); });
    if (spec.format == Format::bgra10_xr)
        std::swap(args.swiz[0], args.swiz[2]);
    fdl6_view view_oracle{};
    const fdl_layout* layout_ptr = &layout;
    fdl6_view_init<A8XX>(&view_oracle, &layout_ptr, &args, true);
    const auto desc = pack_texture(direct, view, {iova, direct.size_bytes()});
    check_words(desc.sampled, view_oracle.descriptor, "sampled texture");
    check_words(desc.storage, view_oracle.storage_descriptor, "storage IBO");
}

void format_vectors()
{
    // fd6_layout.c fdl6_layout_image: 65x17, linear. Round 65 columns
    // to 128, the final 17 rows to 20 and the layer to 4096 bytes.
    struct Vector {
        Format format;
        pipe_format mesa;
        uint32_t code, pitch, bytes;
        bool srgb = false;
        bool blend = true, storage = true;
    };
    constexpr Vector vectors[] = {
        {Format::a8_unorm, PIPE_FORMAT_A8_UNORM, 0x02, 128, 4096},
        {Format::r8_srgb, PIPE_FORMAT_R8_SRGB, 0x03, 128, 4096, true},
        {Format::rg8_srgb, PIPE_FORMAT_R8G8_SRGB, 0x0f, 256, 8192, true},
        {Format::r16_unorm, PIPE_FORMAT_R16_UNORM, 0x15, 256, 8192},
        {Format::rg16_unorm, PIPE_FORMAT_R16G16_UNORM, 0x43, 512, 12288},
        {Format::rgba16_unorm, PIPE_FORMAT_R16G16B16A16_UNORM, 0x60, 1024, 20480},
        {Format::rgb10a2_unorm, PIPE_FORMAT_R10G10B10A2_UNORM, 0x36, 512, 12288},
        {Format::rg11b10_float, PIPE_FORMAT_R11G11B10_FLOAT, 0x42, 512, 12288},
        {Format::rgb9e5_float, PIPE_FORMAT_R9G9B9E5_FLOAT, 0x35, 512, 12288},
    };
    constexpr Vector additional[] = {
        {Format::b5g6r5_unorm, PIPE_FORMAT_B5G6R5_UNORM, 0x10e, 256, 8192, false, true, false},
        {Format::a1bgr5_unorm, PIPE_FORMAT_A1B5G5R5_UNORM, 0x10c, 256, 8192, false, true, false},
        {Format::abgr4_unorm, PIPE_FORMAT_A4B4G4R4_UNORM, 0x308, 256, 8192, false, true, false},
        {Format::bgr5a1_unorm, PIPE_FORMAT_B5G5R5A1_UNORM, 0x10a, 256, 8192, false, true, false},
        {Format::rgb10a2_uint, PIPE_FORMAT_R10G10B10A2_UINT, 0x3a, 512, 12288, false, false, true},
        {Format::r8_snorm, PIPE_FORMAT_R8_SNORM, 0x04, 128, 4096, false, true, true},
        {Format::r8_uint, PIPE_FORMAT_R8_UINT, 0x05, 128, 4096, false, false, true},
        {Format::r8_sint, PIPE_FORMAT_R8_SINT, 0x06, 128, 4096, false, false, true},
        {Format::rg8_snorm, PIPE_FORMAT_R8G8_SNORM, 0x10, 256, 8192, false, true, true},
        {Format::rg8_uint, PIPE_FORMAT_R8G8_UINT, 0x11, 256, 8192, false, false, true},
        {Format::rg8_sint, PIPE_FORMAT_R8G8_SINT, 0x12, 256, 8192, false, false, true},
        {Format::rgba8_snorm, PIPE_FORMAT_R8G8B8A8_SNORM, 0x32, 512, 12288, false, true, true},
        {Format::rgba8_sint, PIPE_FORMAT_R8G8B8A8_SINT, 0x34, 512, 12288, false, false, true},
        {Format::r16_snorm, PIPE_FORMAT_R16_SNORM, 0x16, 256, 8192, false, true, true},
        {Format::r16_sint, PIPE_FORMAT_R16_SINT, 0x19, 256, 8192, false, false, true},
        {Format::rg16_snorm, PIPE_FORMAT_R16G16_SNORM, 0x44, 512, 12288, false, true, true},
        {Format::rg16_uint, PIPE_FORMAT_R16G16_UINT, 0x46, 512, 12288, false, false, true},
        {Format::rg16_sint, PIPE_FORMAT_R16G16_SINT, 0x47, 512, 12288, false, false, true},
        {Format::rgba16_snorm, PIPE_FORMAT_R16G16B16A16_SNORM, 0x61, 1024, 20480, false, true, true},
        {Format::rgba16_uint, PIPE_FORMAT_R16G16B16A16_UINT, 0x63, 1024, 20480, false, false, true},
        {Format::rgba16_sint, PIPE_FORMAT_R16G16B16A16_SINT, 0x64, 1024, 20480, false, false, true},
        {Format::rg32_uint, PIPE_FORMAT_R32G32_UINT, 0x68, 1024, 20480, false, false, true},
        {Format::rg32_sint, PIPE_FORMAT_R32G32_SINT, 0x69, 1024, 20480, false, false, true},
        {Format::rgba32_uint, PIPE_FORMAT_R32G32B32A32_UINT, 0x83, 2048, 40960, false, false, true},
        {Format::rgba32_sint, PIPE_FORMAT_R32G32B32A32_SINT, 0x84, 2048, 40960, false, false, true},
    };
    for (auto v : vectors) {
        const auto& info = format_info(v.format);
        check(info.color() && info.blend() && info.storage(), "normalized and float capabilities");
    }
    const auto test = [](Vector v) {
        const TextureSpec spec{.format = v.format, .width = 65, .height = 17};
        against_fdl(spec, v.mesa);
        const auto layout = TextureLayout::create(spec);
        check(layout.size_bytes() == v.bytes && layout.mips()[0].row_pitch == v.pitch, "linear geometry");
        const auto words = pack_texture(layout, {}, {iova, v.bytes}).sampled;
        check((words[3] & 1023) == v.code && words[4] == uint32_t(v.srgb) * 32 &&
              (words[6] & 0xffffff) == v.pitch * 8, "format, swap, sRGB and pitch");
        const auto& info = format_info(v.format);
        check(info.color() && info.blend() == v.blend && info.storage() == v.storage, "color capabilities");
    };
    for (auto v : vectors) test(v);
    for (auto v : additional) test(v);
}

void block_vectors()
{
    // fd6_layout.c: 47x29 texels. Round up to blocks before aligning
    // the pitch to 64 blocks, last height to four rows and size to 4 KiB.
    struct BlockCase { Format format; pipe_format pipe; uint32_t code, pitch, size, flags; };
    constexpr BlockCase cases[] = {
        {Format::astc_4x4_srgb, PIPE_FORMAT_ASTC_4x4_SRGB, 0xc1, 1024, 8192, 32},
        {Format::astc_4x4_ldr, PIPE_FORMAT_ASTC_4x4, 0xc1, 1024, 8192, 0},
        {Format::astc_4x4_hdr, PIPE_FORMAT_ASTC_4x4_FLOAT, 0xc1, 1024, 8192, 0},
        {Format::astc_5x4_srgb, PIPE_FORMAT_ASTC_5x4_SRGB, 0xc2, 1024, 8192, 32},
        {Format::astc_5x4_ldr, PIPE_FORMAT_ASTC_5x4, 0xc2, 1024, 8192, 0},
        {Format::astc_5x4_hdr, PIPE_FORMAT_ASTC_5x4_FLOAT, 0xc2, 1024, 8192, 0},
        {Format::astc_5x5_srgb, PIPE_FORMAT_ASTC_5x5_SRGB, 0xc3, 1024, 8192, 32},
        {Format::astc_5x5_ldr, PIPE_FORMAT_ASTC_5x5, 0xc3, 1024, 8192, 0},
        {Format::astc_5x5_hdr, PIPE_FORMAT_ASTC_5x5_FLOAT, 0xc3, 1024, 8192, 0},
        {Format::astc_6x5_srgb, PIPE_FORMAT_ASTC_6x5_SRGB, 0xc4, 1024, 8192, 32},
        {Format::astc_6x5_ldr, PIPE_FORMAT_ASTC_6x5, 0xc4, 1024, 8192, 0},
        {Format::astc_6x5_hdr, PIPE_FORMAT_ASTC_6x5_FLOAT, 0xc4, 1024, 8192, 0},
        {Format::astc_6x6_srgb, PIPE_FORMAT_ASTC_6x6_SRGB, 0xc5, 1024, 8192, 32},
        {Format::astc_6x6_ldr, PIPE_FORMAT_ASTC_6x6, 0xc5, 1024, 8192, 0},
        {Format::astc_6x6_hdr, PIPE_FORMAT_ASTC_6x6_FLOAT, 0xc5, 1024, 8192, 0},
        {Format::astc_8x5_srgb, PIPE_FORMAT_ASTC_8x5_SRGB, 0xc6, 1024, 8192, 32},
        {Format::astc_8x5_ldr, PIPE_FORMAT_ASTC_8x5, 0xc6, 1024, 8192, 0},
        {Format::astc_8x5_hdr, PIPE_FORMAT_ASTC_8x5_FLOAT, 0xc6, 1024, 8192, 0},
        {Format::astc_8x6_srgb, PIPE_FORMAT_ASTC_8x6_SRGB, 0xc7, 1024, 8192, 32},
        {Format::astc_8x6_ldr, PIPE_FORMAT_ASTC_8x6, 0xc7, 1024, 8192, 0},
        {Format::astc_8x6_hdr, PIPE_FORMAT_ASTC_8x6_FLOAT, 0xc7, 1024, 8192, 0},
        {Format::astc_8x8_srgb, PIPE_FORMAT_ASTC_8x8_SRGB, 0xc8, 1024, 4096, 32},
        {Format::astc_8x8_ldr, PIPE_FORMAT_ASTC_8x8, 0xc8, 1024, 4096, 0},
        {Format::astc_8x8_hdr, PIPE_FORMAT_ASTC_8x8_FLOAT, 0xc8, 1024, 4096, 0},
        {Format::astc_10x5_srgb, PIPE_FORMAT_ASTC_10x5_SRGB, 0xc9, 1024, 8192, 32},
        {Format::astc_10x5_ldr, PIPE_FORMAT_ASTC_10x5, 0xc9, 1024, 8192, 0},
        {Format::astc_10x5_hdr, PIPE_FORMAT_ASTC_10x5_FLOAT, 0xc9, 1024, 8192, 0},
        {Format::astc_10x6_srgb, PIPE_FORMAT_ASTC_10x6_SRGB, 0xca, 1024, 8192, 32},
        {Format::astc_10x6_ldr, PIPE_FORMAT_ASTC_10x6, 0xca, 1024, 8192, 0},
        {Format::astc_10x6_hdr, PIPE_FORMAT_ASTC_10x6_FLOAT, 0xca, 1024, 8192, 0},
        {Format::astc_10x8_srgb, PIPE_FORMAT_ASTC_10x8_SRGB, 0xcb, 1024, 4096, 32},
        {Format::astc_10x8_ldr, PIPE_FORMAT_ASTC_10x8, 0xcb, 1024, 4096, 0},
        {Format::astc_10x8_hdr, PIPE_FORMAT_ASTC_10x8_FLOAT, 0xcb, 1024, 4096, 0},
        {Format::astc_10x10_srgb, PIPE_FORMAT_ASTC_10x10_SRGB, 0xcc, 1024, 4096, 32},
        {Format::astc_10x10_ldr, PIPE_FORMAT_ASTC_10x10, 0xcc, 1024, 4096, 0},
        {Format::astc_10x10_hdr, PIPE_FORMAT_ASTC_10x10_FLOAT, 0xcc, 1024, 4096, 0},
        {Format::astc_12x10_srgb, PIPE_FORMAT_ASTC_12x10_SRGB, 0xcd, 1024, 4096, 32},
        {Format::astc_12x10_ldr, PIPE_FORMAT_ASTC_12x10, 0xcd, 1024, 4096, 0},
        {Format::astc_12x10_hdr, PIPE_FORMAT_ASTC_12x10_FLOAT, 0xcd, 1024, 4096, 0},
        {Format::astc_12x12_srgb, PIPE_FORMAT_ASTC_12x12_SRGB, 0xce, 1024, 4096, 32},
        {Format::astc_12x12_ldr, PIPE_FORMAT_ASTC_12x12, 0xce, 1024, 4096, 0},
        {Format::astc_12x12_hdr, PIPE_FORMAT_ASTC_12x12_FLOAT, 0xce, 1024, 4096, 0},
        {Format::eac_r11unorm, PIPE_FORMAT_ETC2_R11_UNORM, 0xad, 512, 4096, 0},
        {Format::eac_r11snorm, PIPE_FORMAT_ETC2_R11_SNORM, 0xae, 512, 4096, 0},
        {Format::eac_rg11unorm, PIPE_FORMAT_ETC2_RG11_UNORM, 0xab, 1024, 8192, 0},
        {Format::eac_rg11snorm, PIPE_FORMAT_ETC2_RG11_SNORM, 0xac, 1024, 8192, 0},
        {Format::eac_rgba8, PIPE_FORMAT_ETC2_RGBA8, 0xb1, 1024, 8192, 0},
        {Format::eac_rgba8_srgb, PIPE_FORMAT_ETC2_SRGBA8, 0xb1, 1024, 8192, 32},
        {Format::etc2_rgb8, PIPE_FORMAT_ETC2_RGB8, 0xb0, 512, 4096, 0},
        {Format::etc2_rgb8_srgb, PIPE_FORMAT_ETC2_SRGB8, 0xb0, 512, 4096, 32},
        {Format::etc2_rgb8a1, PIPE_FORMAT_ETC2_RGB8A1, 0xb2, 512, 4096, 0},
        {Format::etc2_rgb8a1_srgb, PIPE_FORMAT_ETC2_SRGB8A1, 0xb2, 512, 4096, 32},
        {Format::bc1_rgba, PIPE_FORMAT_DXT1_RGBA, 0xb3, 512, 4096, 0},
        {Format::bc1_rgba_srgb, PIPE_FORMAT_DXT1_SRGBA, 0xb3, 512, 4096, 32},
        {Format::bc2_rgba, PIPE_FORMAT_DXT3_RGBA, 0xb4, 1024, 8192, 0},
        {Format::bc2_rgba_srgb, PIPE_FORMAT_DXT3_SRGBA, 0xb4, 1024, 8192, 32},
        {Format::bc3_rgba, PIPE_FORMAT_DXT5_RGBA, 0xb5, 1024, 8192, 0},
        {Format::bc3_rgba_srgb, PIPE_FORMAT_DXT5_SRGBA, 0xb5, 1024, 8192, 32},
        {Format::bc7_rgbaunorm, PIPE_FORMAT_BPTC_RGBA_UNORM, 0xc0, 1024, 8192, 0},
        {Format::bc7_rgbaunorm_srgb, PIPE_FORMAT_BPTC_SRGBA, 0xc0, 1024, 8192, 32},
        {Format::bc4_runorm, PIPE_FORMAT_RGTC1_UNORM, 0xb7, 512, 4096, 0},
        {Format::bc4_rsnorm, PIPE_FORMAT_RGTC1_SNORM, 0xb9, 512, 4096, 0},
        {Format::bc5_rgunorm, PIPE_FORMAT_RGTC2_UNORM, 0xbb, 1024, 8192, 0},
        {Format::bc5_rgsnorm, PIPE_FORMAT_RGTC2_SNORM, 0xbd, 1024, 8192, 0},
        {Format::bc6h_rgbfloat, PIPE_FORMAT_BPTC_RGB_FLOAT, 0xbf, 1024, 8192, 0},
        {Format::bc6h_rgbufloat, PIPE_FORMAT_BPTC_RGB_UFLOAT, 0xbe, 1024, 8192, 0},
        {Format::gbgr422, PIPE_FORMAT_G8B8_G8R8_UNORM, 0x8d, 256, 8192, 0},
        {Format::bgrg422, PIPE_FORMAT_B8G8_R8G8_UNORM, 0x8c, 256, 8192, 0},
    };
    for (auto v : cases) {
        const TextureSpec spec{.format = v.format, .width = 47, .height = 29};
        against_fdl(spec, v.pipe);
        const auto layout = TextureLayout::create(spec);
        const auto words = pack_texture(layout, {}, {iova, v.size}).sampled;
        check((words[3] & 0x3ff) == v.code && words[4] == v.flags, "block encoding");
        check(layout.size_bytes() == v.size && layout.mips()[0].row_pitch == v.pitch, "block pitch/size");
        const auto& caps = format_info(v.format);
        check(!caps.storage() && !caps.blend() && !caps.color() && !caps.ubwc(), "sample-only block");
        against_fdl({.format = v.format, .mode = LayoutMode::tiled, .width = 257, .height = 129,
                     .mip_levels = 8}, v.pipe);
    }
}

void layouts()
{
    // FDL TILE6_3, 65x17: D16 and D24 align to 256-byte multiples
    // and 16 rows. Separate S8 aligns to 128 bytes and 32 rows.
    struct DepthCase { Format format; pipe_format pipe; uint32_t code, pitch, size; };
    for (const auto v : {
            DepthCase{Format::depth16_unorm, PIPE_FORMAT_Z16_UNORM, 0x15, 256, 8192},
            DepthCase{Format::depth24_stencil8, PIPE_FORMAT_Z24_UNORM_S8_UINT, 0xa0, 512, 16384},
            DepthCase{Format::stencil8, PIPE_FORMAT_S8_UINT, 5, 128, 4096},
            DepthCase{Format::x32_stencil8, PIPE_FORMAT_S8_UINT, 5, 128, 4096},
            DepthCase{Format::x24_stencil8, PIPE_FORMAT_X24S8_UINT, 0xea, 512, 16384}}) {
        TextureSpec spec{.format = v.format, .mode = LayoutMode::tiled, .width = 65, .height = 17};
        against_fdl(spec, v.pipe);
        const auto layout = TextureLayout::create(spec);
        const auto desc = pack_texture(layout, {}, {iova, v.size});
        check((desc.sampled[3] & 255) == v.code && layout.mips()[0].row_pitch == v.pitch &&
              layout.size_bytes() == v.size && layout.tile_all(), "depth or stencil pitch and extent");
        check(!format_info(v.format).blend() && !format_info(v.format).storage(), "depth capabilities");
    }
    const auto ds = TextureLayout::create({.format = Format::depth32_stencil8, .type = TextureType::d2_array,
        .width = 65, .height = 17, .layers = 2});
    check(ds.size_bytes() == 40960 && ds.stencil_plane().mips()[0].offset == 32768 &&
          ds.stencil_plane().layer_stride(0) == 4096, "D32 and S8 disjoint complete arrays");
    check((pack_texture(ds, {}, {iova, 40960}).sampled[3] & 255) == 0x4a, "D32S8 depth sample");
    against_fdl({.format = Format::bgr10_xr, .width = 32, .height = 32}, PIPE_FORMAT_B10G10R10A2_UNORM);
    against_fdl({.format = Format::bgra10_xr, .width = 32, .height = 32}, PIPE_FORMAT_R16G16B16A16_UNORM);
    for (const auto format : {Format::bgr10_xr, Format::bgra10_xr}) {
        const auto layout = TextureLayout::create({.format = format, .width = 17, .height = 5,
                                                    .linear_import = LinearImport{192, 64}});
        check(layout.size_bytes() == 64 + 5 * 192, "sampled XR import has no GMEM store padding");
        const auto desc = pack_texture(layout, {}, {iova, layout.size_bytes()}).sampled;
        check(desc[0] == uint32_t(iova + 64) && desc[6] == 192 * 8, "XR plane pitch and offset");
        rejects([&] { pack_texture(layout, {}, {iova, layout.size_bytes() - 1}); });
    }
    for (auto [format, mesa] : formats) {
        for (auto mode : {LayoutMode::linear, LayoutMode::tiled, LayoutMode::ubwc}) {
            try {
                against_fdl({.format = format, .type = TextureType::d2_array, .mode = mode,
                             .width = 157, .height = 93, .layers = 5, .mip_levels = 8}, mesa);
            } catch (...) {
                std::cerr << "format " << int(format) << ", layout " << int(mode) << '\n';
                throw;
            }
        }
    }
    against_fdl({.format = Format::depth32_float, .width = 9, .height = 7, .mip_levels = 4},
                PIPE_FORMAT_Z32_FLOAT);
    against_fdl({.format = Format::rgba8_unorm, .type = TextureType::d1, .width = 133, .mip_levels = 8},
                PIPE_FORMAT_R8G8B8A8_UNORM);
    against_fdl({.type = TextureType::d1_array, .width = 93, .layers = 4, .mip_levels = 7},
                PIPE_FORMAT_R8G8B8A8_UNORM,
                {.type = TextureType::d1, .base_mip = 1, .base_layer = 3, .layer_count = 1});
    for (const auto [format, mesa] : formats) {
        for (uint32_t samples : {2u, 4u}) {
            against_fdl({.format = format, .type = TextureType::d2_array, .mode = LayoutMode::ubwc,
                         .width = 175, .height = 61, .layers = 3, .samples = samples},
                        mesa, {.base_layer = 1});
        }
    }
    against_fdl({.format = Format::rg8_unorm, .mode = LayoutMode::ubwc, .width = 200, .height = 97,
                 .mip_levels = 8, .mutable_format = true}, PIPE_FORMAT_R8G8_UNORM);
    against_fdl({.format = Format::bgra8_unorm, .width = 77, .height = 61,
                 .linear_import = LinearImport{384, 4096}}, PIPE_FORMAT_B8G8R8A8_UNORM);
}

void views()
{
    // fd6_layout.c: RGBA8 8x8, linear pitch 256. Array levels
    // share a 4 KiB stride, volumes use independent 4 KiB Z planes.
    struct Shape { TextureType type; unsigned h, depth, layers, hw, sampled, bytes, level1; };
    for (const auto v : {
            Shape{TextureType::d1, 1, 1, 1, 0, 1, 4096, 256},
            Shape{TextureType::d1_array, 1, 1, 3, 0, 3, 12288, 256},
            Shape{TextureType::d2, 8, 1, 1, 1, 1, 4096, 2048},
            Shape{TextureType::d2_array, 8, 1, 2, 1, 2, 8192, 2048},
            Shape{TextureType::cube, 8, 1, 6, 2, 1, 24576, 2048},
            Shape{TextureType::cube_array, 8, 1, 12, 2, 2, 49152, 2048},
            Shape{TextureType::d3, 8, 4, 1, 3, 4, 24576, 16384}}) {
        const TextureSpec spec{.type = v.type, .width = 8, .height = v.h, .depth = v.depth,
                               .layers = v.layers, .mip_levels = 2};
        against_fdl(spec, PIPE_FORMAT_R8G8B8A8_UNORM);
        const auto layout = TextureLayout::create(spec);
        const auto words = pack_texture(layout, {}, {iova, v.bytes});
        check(layout.size_bytes() == v.bytes && layout.mips()[1].offset == v.level1 &&
              layout.layer_stride(1) == 4096, "layer and volume offsets");
        check(((words.sampled[1] >> 17) & 7) == v.hw && (words.sampled[1] >> 20) == v.sampled &&
              (words.storage[1] >> 20) == std::max(v.depth, v.layers), "sample and store extent");
    }
    TextureSpec cube{.format = Format::bgra8_srgb, .type = TextureType::cube_array,
                     .mode = LayoutMode::ubwc, .width = 128, .height = 128,
                     .layers = 18, .mip_levels = 8, .mutable_format = true};
    against_fdl(cube, PIPE_FORMAT_B8G8R8A8_SRGB);
    const ComponentMapping swizzle{Swizzle::blue, Swizzle::red, Swizzle::one, Swizzle::zero};
    against_fdl(cube, PIPE_FORMAT_B8G8R8A8_SRGB,
                {.type = TextureType::cube, .base_mip = 2, .mip_count = 3, .base_layer = 6,
                 .layer_count = 6, .min_lod_clamp = 3.25f, .swizzle = swizzle});
    against_fdl(cube, PIPE_FORMAT_B8G8R8A8_SRGB,
                {.type = TextureType::d2, .base_mip = 5, .mip_count = 1, .base_layer = 17,
                 .layer_count = 1, .swizzle = swizzle});

    TextureSpec volume{.type = TextureType::d3, .mode = LayoutMode::ubwc, .width = 100,
                       .height = 100, .depth = 8, .mip_levels = 7};
    against_fdl(volume, PIPE_FORMAT_R8G8B8A8_UNORM);
    against_fdl(volume, PIPE_FORMAT_R8G8B8A8_UNORM,
                {.type = TextureType::d2_array, .base_mip = 1, .mip_count = 1,
                 .base_layer = 1, .layer_count = 3});
    volume.mip_levels = 1;
    against_fdl(volume, PIPE_FORMAT_R8G8B8A8_UNORM);
}

void typed_buffer()
{
    // fd6_view.cc fdl6_buffer_view_init: exact base, type 4, one
    // texel per structure, 29-bit element count and no line pitch.
    constexpr uint8_t identity[4]{0, 1, 2, 3};
    struct Triple { Format format; pipe_format pipe; unsigned code, bytes; };
    for (const auto v : {
            Triple{Format::rgb8_unorm, PIPE_FORMAT_R8G8B8_UNORM, 0x21, 3},
            Triple{Format::rgb8_snorm, PIPE_FORMAT_R8G8B8_SNORM, 0x22, 3},
            Triple{Format::rgb8_uint, PIPE_FORMAT_R8G8B8_UINT, 0x23, 3},
            Triple{Format::rgb8_sint, PIPE_FORMAT_R8G8B8_SINT, 0x24, 3},
            Triple{Format::rgb16_unorm, PIPE_FORMAT_R16G16B16_UNORM, 0x58, 6},
            Triple{Format::rgb16_snorm, PIPE_FORMAT_R16G16B16_SNORM, 0x59, 6},
            Triple{Format::rgb16_uint, PIPE_FORMAT_R16G16B16_UINT, 0x5b, 6},
            Triple{Format::rgb16_sint, PIPE_FORMAT_R16G16B16_SINT, 0x5c, 6},
            Triple{Format::rgb16_float, PIPE_FORMAT_R16G16B16_FLOAT, 0x5a, 6},
            Triple{Format::rgb32_uint, PIPE_FORMAT_R32G32B32_UINT, 0x72, 12},
            Triple{Format::rgb32_sint, PIPE_FORMAT_R32G32B32_SINT, 0x73, 12},
            Triple{Format::rgb32_float, PIPE_FORMAT_R32G32B32_FLOAT, 0x74, 12}}) {
        const auto layout = TextureLayout::create({.format = v.format, .type = TextureType::buffer,
            .width = 65537, .linear_import = LinearImport{0, 64}});
        TextureDescriptor oracle;
        fdl6_buffer_view_init<A8XX>(oracle.data(), v.pipe, identity, iova + 64, 65537 * v.bytes, 1,
                                    FDL_SSBO_EMULATION_DISABLED);
        const auto packed = pack_texture(layout, {}, {iova, layout.size_bytes()});
        check_words(packed.sampled, oracle, "RGB buffer view");
        check(layout.size_bytes() == 64 + 65537 * v.bytes && packed.sampled[2] == 65537 &&
              (packed.sampled[3] & 255) == v.code && !packed.sampled[6], "RGB buffer extent");
        check(!format_info(v.format).storage() && !format_info(v.format).color(), "RGB buffer usage");
    }
    constexpr uint8_t swiz[4]{PIPE_SWIZZLE_Z, PIPE_SWIZZLE_0, PIPE_SWIZZLE_X, PIPE_SWIZZLE_1};
    for (const auto [format, mesa] : formats) {
        for (uint32_t count : {1u, (1u << 15) + 9, (1u << 24) + 7}) {
            TextureDescriptor oracle;
            const uint32_t size = util_format_get_blocksize(mesa) * count;
            fdl6_buffer_view_init<A8XX>(oracle.data(), mesa, swiz, iova + 12, size, 8,
                                        FDL_SSBO_EMULATION_DISABLED);
            const auto actual = pack_typed_buffer({
                .format = format, .offset = 12, .element_count = count, .structure_texels = 8,
                .swizzle = {Swizzle::blue, Swizzle::zero, Swizzle::red, Swizzle::one}}, {iova, size + 12});
            check_words(actual, oracle, "typed buffer descriptor");
        }
    }
}

void samplers()
{
    const auto default_sampler = pack_sampler({});
    check(default_sampler == SamplerDescriptor{
              A8XX_TEX_SAMP_0_MIPMAPING_DIS | A8XX_TEX_SAMP_0_WRAP_S(A6XX_TEX_CLAMP_TO_EDGE) |
              A8XX_TEX_SAMP_0_WRAP_T(A6XX_TEX_CLAMP_TO_EDGE) | A8XX_TEX_SAMP_0_WRAP_R(A6XX_TEX_CLAMP_TO_EDGE),
              A8XX_TEX_SAMP_1_MAX_LOD(4095.0f / 256), 0, 0}, "default sampler");

    SamplerSpec state{
        .min_filter = Filter::linear, .mag_filter = Filter::linear, .mip_filter = MipFilter::linear,
        .s = AddressMode::clamp_to_border, .t = AddressMode::mirror_repeat, .r = AddressMode::repeat,
        .max_anisotropy = 16, .depth_compare = Compare::greater_equal,
        .min_lod = 2.5f, .max_lod = 9.125f, .lod_bias = -2.25f,
        .normalized_coordinates = false, .seamless_cube = false, .border_color = BorderColor::opaque_white,
    };
    const auto full = pack_sampler(state);
    check(full == SamplerDescriptor{
        A8XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR | A8XX_TEX_SAMP_0_XY_MIN(A6XX_TEX_ANISO) |
        A8XX_TEX_SAMP_0_XY_MAG(A6XX_TEX_ANISO) | A8XX_TEX_SAMP_0_WRAP_S(A6XX_TEX_CLAMP_TO_BORDER) |
        A8XX_TEX_SAMP_0_WRAP_T(A6XX_TEX_MIRROR_REPEAT) | A8XX_TEX_SAMP_0_WRAP_R(A6XX_TEX_REPEAT) |
        A8XX_TEX_SAMP_0_LOD_BIAS(-2.25f) | A8XX_TEX_SAMP_0_ANISO(a6xx_tex_aniso(4)),
        A8XX_TEX_SAMP_1_MIN_LOD(2.5f) | A8XX_TEX_SAMP_1_MAX_LOD(9.125f) |
        A8XX_TEX_SAMP_1_COMPARE_FUNC(FUNC_GEQUAL) | A8XX_TEX_SAMP_1_UNNORM_COORDS |
        A8XX_TEX_SAMP_1_CUBEMAPSEAMLESSFILTOFF,
        A8XX_TEX_SAMP_2_FASTBORDERCOLOREN | A8XX_TEX_SAMP_2_FASTBORDERCOLOR(A6XX_BORDER_COLOR_1_1_1_1),
        0}, "complete Gen8 sampler state");
    state.border_table_index = 0x12345;
    state.mip_filter = MipFilter::nearest;
    state.max_anisotropy = 1;
    const auto indexed = pack_sampler(state);
    check(indexed[2] == A8XX_TEX_SAMP_2_BCOLOR(*state.border_table_index), "border table index");
    check(!(indexed[0] & (A8XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR | A8XX_TEX_SAMP_0_MIPMAPING_DIS)),
          "nearest mip filtering");
}

void bindless(BindPoint point)
{
    std::array<TextureDescriptor, 8> slots{};
    DescriptorTable table(slots);
    const auto layout = TextureLayout::create({.width = 32, .height = 32});
    const auto tex = pack_texture(layout, {}, {iova + 0x10000, layout.size_bytes()});
    const auto samp = pack_sampler({.s = AddressMode::repeat});
    const auto ibo = pack_typed_buffer({.element_count = 4}, {iova + 0x20000, 16});
    table.set(1, tex.sampled);
    table.set(2, samp);
    table.set(5, tex.storage);
    table.set(7, ibo);

    const uint32_t set = point == BindPoint::Compute ? 0 : 7;
    std::vector<uint32_t> words;
    detail::append_bindless_root(words, point, set, {iova, sizeof slots});
    std::span<const uint32_t> stream(words);
    detail::Packet packet;
    check(detail::read_packet(stream, packet) && stream.empty(), "bindless root packet");
    const uint32_t first = point == BindPoint::Compute ? 0xa9e8 : 0xab0a;
    check(packet.register_write && packet.id == first + 2 * set && packet.payload.size() == 2,
          "compute or graphics SP bindless root register");
    const uint64_t root = uint64_t(packet.payload[0]) | (uint64_t(packet.payload[1]) << 32);
    check((root & 3) == 3 && (root & ~uint64_t{3}) == iova, "64-byte descriptor root encoding");
    const auto words_in_heap = std::as_bytes(std::span(slots));
    check_words(slots[1], tex.sampled, "sampled slot");
    check_words(std::span(slots[2]).first<4>(), samp, "sampler slot");
    check(std::ranges::all_of(std::span(slots[2]).subspan<4>(), [](auto word) { return word == 0; }),
          "sampler padding");
    check_words(slots[5], tex.storage, "storage image slot");
    check_words(slots[7], ibo, "typed buffer slot");
    check(words_in_heap.size() == 8 * 64 && slots[0] == TextureDescriptor{} &&
          slots[6] == TextureDescriptor{}, "64-byte slot stride and untouched slots");
}

void invalid()
{
    rejects([] { TextureLayout::create({.width = 0}); });
    rejects([] { TextureLayout::create({.width = 16385}); });
    rejects([] { TextureLayout::create({.width = 1, .mip_levels = 2}); });
    rejects([] { TextureLayout::create({.width = 16, .samples = 8}); });
    rejects([] { TextureLayout::create({.width = 16, .mip_levels = 2, .samples = 4}); });
    rejects([] { TextureLayout::create({.type = TextureType::cube, .width = 32, .height = 32}); });
    rejects([] { TextureLayout::create({.width = 64, .linear_import = LinearImport{192, 0}}); });
    rejects([] { TextureLayout::create({.linear_import = LinearImport{64, 4}}); });
    const auto layout = TextureLayout::create({.type = TextureType::d2_array,
                                                .width = 32, .height = 16, .layers = 2, .mip_levels = 3});
    const GpuAllocation allocation{iova, layout.size_bytes()};
    rejects([&] { pack_texture(layout, {.base_mip = 3}, allocation); });
    rejects([&] { pack_texture(layout, {.base_layer = 1, .layer_count = 2}, allocation); });
    rejects([&] { pack_texture(layout, {.type = TextureType::d3}, allocation); });
    rejects([&] { pack_texture(layout, {}, {iova + 4, layout.size_bytes()}); });
    rejects([&] { pack_texture(layout, {}, {iova, layout.size_bytes() - 1}); });
    rejects([&] { pack_texture(layout, {}, {(uint64_t{1} << 49) - 64, layout.size_bytes()}); });
    rejects([] { pack_typed_buffer({.offset = 12, .element_count = 4}, {iova, 27}); });
    rejects([] { pack_typed_buffer({.element_count = max_typed_buffer_elements + 1}, {iova, UINT64_MAX}); });
    rejects([] { pack_sampler({.max_anisotropy = 32}); });
    rejects([] { pack_sampler({.min_lod = 8, .max_lod = 2}); });
    rejects([] { pack_sampler({.lod_bias = std::numeric_limits<float>::quiet_NaN()}); });
    rejects([] { pack_sampler({.border_table_index = 1u << 25}); });
    std::array<TextureDescriptor, 1> slots{};
    DescriptorTable table(slots);
    rejects([&] { table.set(1, TextureDescriptor{}); });
    std::vector<uint32_t> words;
    rejects([&] { detail::append_bindless_root(words, BindPoint::Graphics, 8, {iova, 64}); });
    rejects([&] { detail::append_bindless_root(words, BindPoint::Compute, 0, {iova + 16, 64}); });
    check(words.empty() && slots[0] == TextureDescriptor{}, "failures leave tables and streams untouched");
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 2)
            throw std::runtime_error("expected a texture test scenario");
        const std::string_view name = argv[1];
        if (name == "layouts") layouts();
        else if (name == "formats") format_vectors();
        else if (name == "blocks") block_vectors();
        else if (name == "views") views();
        else if (name == "typed-buffer") typed_buffer();
        else if (name == "samplers") samplers();
        else if (name == "compute-bindless") bindless(BindPoint::Compute);
        else if (name == "graphics-bindless") bindless(BindPoint::Graphics);
        else if (name == "invalid") invalid();
        else throw std::runtime_error("unknown texture test scenario");
        std::cout << name << ": " << checks << " checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
