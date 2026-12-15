/* SPDX-License-Identifier: MIT
 * A830 format encodings derived from Mesa fd6_format_table.c
 * Copyright © 2016 Rob Clark
 * Copyright © 2018 Google, Inc.
 *
 * Direct name, Metal name and value, PIPE_FORMAT, bytes per block, TEX format,
 * linear swap, numeric class, channels, block width and height. Keep the first
 * thirteen in compute ABI order. Include with DIRECT_FORMAT defined.
 */
#ifndef DIRECT_COLOR
#define DIRECT_COLOR DIRECT_FORMAT
#endif
DIRECT_COLOR(rgba8_unorm, RGBA8Unorm, 70, R8G8B8A8_UNORM, 4, 0x30, 0, Unorm, 4, 1, 1)
DIRECT_COLOR(bgra8_unorm, BGRA8Unorm, 80, B8G8R8A8_UNORM, 4, 0x30, 1, Unorm, 4, 1, 1)
DIRECT_COLOR(r32_float, R32Float, 55, R32_FLOAT, 4, 0x4a, 0, Float, 1, 1, 1)
DIRECT_COLOR(rgba16_float, RGBA16Float, 115, R16G16B16A16_FLOAT, 8, 0x62, 0, Float, 4, 1, 1)
DIRECT_COLOR(rgba32_float, RGBA32Float, 125, R32G32B32A32_FLOAT, 16, 0x82, 0, Float, 4, 1, 1)
DIRECT_COLOR(r32_uint, R32Uint, 53, R32_UINT, 4, 0x4b, 0, Uint, 1, 1, 1)
DIRECT_COLOR(r32_sint, R32Sint, 54, R32_SINT, 4, 0x4c, 0, Sint, 1, 1, 1)
DIRECT_COLOR(r16_float, R16Float, 25, R16_FLOAT, 2, 0x17, 0, Float, 1, 1, 1)
DIRECT_COLOR(r16_uint, R16Uint, 23, R16_UINT, 2, 0x18, 0, Uint, 1, 1, 1)
DIRECT_COLOR(rg16_float, RG16Float, 65, R16G16_FLOAT, 4, 0x45, 0, Float, 2, 1, 1)
DIRECT_COLOR(rgba8_uint, RGBA8Uint, 73, R8G8B8A8_UINT, 4, 0x33, 0, Uint, 4, 1, 1)
DIRECT_FORMAT(bgr10_xr, BGR10_XR, 554, B10G10R10A2_UNORM, 4, 0x36, 1, XR, 3, 1, 1)
DIRECT_FORMAT(bgra10_xr, BGRA10_XR, 552, R16G16B16A16_UNORM, 8, 0x60, 0, XR, 4, 1, 1)

DIRECT_COLOR(a8_unorm, A8Unorm, 1, A8_UNORM, 1, 0x02, 0, Unorm, 1, 1, 1)
DIRECT_COLOR(r8_unorm, R8Unorm, 10, R8_UNORM, 1, 0x03, 0, Unorm, 1, 1, 1)
DIRECT_COLOR(r8_srgb, R8Unorm_sRGB, 11, R8_SRGB, 1, 0x03, 0, Srgb, 1, 1, 1)
DIRECT_COLOR(rg8_unorm, RG8Unorm, 30, R8G8_UNORM, 2, 0x0f, 0, Unorm, 2, 1, 1)
DIRECT_COLOR(rg8_srgb, RG8Unorm_sRGB, 31, R8G8_SRGB, 2, 0x0f, 0, Srgb, 2, 1, 1)
DIRECT_COLOR(rgba8_srgb, RGBA8Unorm_sRGB, 71, R8G8B8A8_SRGB, 4, 0x30, 0, Srgb, 4, 1, 1)
DIRECT_COLOR(bgra8_srgb, BGRA8Unorm_sRGB, 81, B8G8R8A8_SRGB, 4, 0x30, 1, Srgb, 4, 1, 1)
DIRECT_COLOR(r16_unorm, R16Unorm, 20, R16_UNORM, 2, 0x15, 0, Unorm, 1, 1, 1)
DIRECT_COLOR(rg16_unorm, RG16Unorm, 60, R16G16_UNORM, 4, 0x43, 0, Unorm, 2, 1, 1)
DIRECT_COLOR(rgba16_unorm, RGBA16Unorm, 110, R16G16B16A16_UNORM, 8, 0x60, 0, Unorm, 4, 1, 1)
DIRECT_COLOR(rg32_float, RG32Float, 105, R32G32_FLOAT, 8, 0x67, 0, Float, 2, 1, 1)
DIRECT_COLOR(rgb10a2_unorm, RGB10A2Unorm, 90, R10G10B10A2_UNORM, 4, 0x36, 0, Unorm, 4, 1, 1)
DIRECT_COLOR(bgr10a2_unorm, BGR10A2Unorm, 94, B10G10R10A2_UNORM, 4, 0x36, 1, Unorm, 4, 1, 1)
DIRECT_COLOR(rg11b10_float, RG11B10Float, 92, R11G11B10_FLOAT, 4, 0x42, 0, Float, 3, 1, 1)
DIRECT_COLOR(rgb9e5_float, RGB9E5Float, 93, R9G9B9E5_FLOAT, 4, 0x35, 0, Float, 3, 1, 1)
DIRECT_FORMAT(depth32_float, Depth32Float, 252, Z32_FLOAT, 4, 0x4a, 0, Depth, 1, 1, 1)
DIRECT_COLOR(b5g6r5_unorm, B5G6R5Unorm, 40, B5G6R5_UNORM, 2, 0x0e, 1, Unorm, 3, 1, 1)
DIRECT_COLOR(a1bgr5_unorm, A1BGR5Unorm, 41, A1B5G5R5_UNORM, 2, 0x0c, 1, Unorm, 4, 1, 1)
DIRECT_COLOR(abgr4_unorm, ABGR4Unorm, 42, A4B4G4R4_UNORM, 2, 0x08, 3, Unorm, 4, 1, 1)
DIRECT_COLOR(bgr5a1_unorm, BGR5A1Unorm, 43, B5G5R5A1_UNORM, 2, 0x0a, 1, Unorm, 4, 1, 1)
DIRECT_COLOR(rgb10a2_uint, RGB10A2Uint, 91, R10G10B10A2_UINT, 4, 0x3a, 0, Uint, 4, 1, 1)
DIRECT_COLOR(r8_snorm, R8Snorm, 12, R8_SNORM, 1, 0x04, 0, Snorm, 1, 1, 1)
DIRECT_COLOR(r8_uint, R8Uint, 13, R8_UINT, 1, 0x05, 0, Uint, 1, 1, 1)
DIRECT_COLOR(r8_sint, R8Sint, 14, R8_SINT, 1, 0x06, 0, Sint, 1, 1, 1)
DIRECT_COLOR(rg8_snorm, RG8Snorm, 32, R8G8_SNORM, 2, 0x10, 0, Snorm, 2, 1, 1)
DIRECT_COLOR(rg8_uint, RG8Uint, 33, R8G8_UINT, 2, 0x11, 0, Uint, 2, 1, 1)
DIRECT_COLOR(rg8_sint, RG8Sint, 34, R8G8_SINT, 2, 0x12, 0, Sint, 2, 1, 1)
DIRECT_COLOR(rgba8_snorm, RGBA8Snorm, 72, R8G8B8A8_SNORM, 4, 0x32, 0, Snorm, 4, 1, 1)
DIRECT_COLOR(rgba8_sint, RGBA8Sint, 74, R8G8B8A8_SINT, 4, 0x34, 0, Sint, 4, 1, 1)
DIRECT_COLOR(r16_snorm, R16Snorm, 22, R16_SNORM, 2, 0x16, 0, Snorm, 1, 1, 1)
DIRECT_COLOR(r16_sint, R16Sint, 24, R16_SINT, 2, 0x19, 0, Sint, 1, 1, 1)
DIRECT_COLOR(rg16_snorm, RG16Snorm, 62, R16G16_SNORM, 4, 0x44, 0, Snorm, 2, 1, 1)
DIRECT_COLOR(rg16_uint, RG16Uint, 63, R16G16_UINT, 4, 0x46, 0, Uint, 2, 1, 1)
DIRECT_COLOR(rg16_sint, RG16Sint, 64, R16G16_SINT, 4, 0x47, 0, Sint, 2, 1, 1)
DIRECT_COLOR(rgba16_snorm, RGBA16Snorm, 112, R16G16B16A16_SNORM, 8, 0x61, 0, Snorm, 4, 1, 1)
DIRECT_COLOR(rgba16_uint, RGBA16Uint, 113, R16G16B16A16_UINT, 8, 0x63, 0, Uint, 4, 1, 1)
DIRECT_COLOR(rgba16_sint, RGBA16Sint, 114, R16G16B16A16_SINT, 8, 0x64, 0, Sint, 4, 1, 1)
DIRECT_COLOR(rg32_uint, RG32Uint, 103, R32G32_UINT, 8, 0x68, 0, Uint, 2, 1, 1)
DIRECT_COLOR(rg32_sint, RG32Sint, 104, R32G32_SINT, 8, 0x69, 0, Sint, 2, 1, 1)
DIRECT_COLOR(rgba32_uint, RGBA32Uint, 123, R32G32B32A32_UINT, 16, 0x83, 0, Uint, 4, 1, 1)
DIRECT_COLOR(rgba32_sint, RGBA32Sint, 124, R32G32B32A32_SINT, 16, 0x84, 0, Sint, 4, 1, 1)

DIRECT_FORMAT(depth16_unorm, Depth16Unorm, 250, Z16_UNORM, 2, 0x15, 0, Depth, 1, 1, 1)
DIRECT_FORMAT(stencil8, Stencil8, 253, S8_UINT, 1, 0x05, 0, Stencil, 1, 1, 1)
DIRECT_FORMAT(depth24_stencil8, Depth24Unorm_Stencil8, 255, Z24_UNORM_S8_UINT, 4, 0xa0, 0, Depth, 2, 1, 1)
// D32S8 uses separate Z32 and S8 images, with one allocation and lifetime.
DIRECT_FORMAT(depth32_stencil8, Depth32Float_Stencil8, 260, Z32_FLOAT, 4, 0x4a, 0, Depth, 1, 1, 1)
DIRECT_FORMAT(x32_stencil8, X32_Stencil8, 261, S8_UINT, 1, 0x05, 0, Stencil, 1, 1, 1)
DIRECT_FORMAT(x24_stencil8, X24_Stencil8, 262, X24S8_UINT, 4, 0xea, 0, Stencil, 1, 1, 1)
#undef DIRECT_COLOR
