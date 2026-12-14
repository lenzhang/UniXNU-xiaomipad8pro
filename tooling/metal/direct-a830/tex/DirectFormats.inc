/* SPDX-License-Identifier: MIT
 * A830 format encodings derived from Mesa fd6_format_table.c
 * Copyright © 2016 Rob Clark
 * Copyright © 2018 Google, Inc.
 *
 * Direct name, Metal name and value, PIPE_FORMAT, bytes per block, TEX format,
 * linear swap, numeric class, channels, block width and height. Keep the first
 * thirteen in compute ABI order. Include with DIRECT_FORMAT defined.
 */
DIRECT_FORMAT(rgba8_unorm, RGBA8Unorm, 70, R8G8B8A8_UNORM, 4, 0x30, 0, Unorm, 4, 1, 1)
DIRECT_FORMAT(bgra8_unorm, BGRA8Unorm, 80, B8G8R8A8_UNORM, 4, 0x30, 1, Unorm, 4, 1, 1)
DIRECT_FORMAT(r32_float, R32Float, 55, R32_FLOAT, 4, 0x4a, 0, Float, 1, 1, 1)
DIRECT_FORMAT(rgba16_float, RGBA16Float, 115, R16G16B16A16_FLOAT, 8, 0x62, 0, Float, 4, 1, 1)
DIRECT_FORMAT(rgba32_float, RGBA32Float, 125, R32G32B32A32_FLOAT, 16, 0x82, 0, Float, 4, 1, 1)
DIRECT_FORMAT(r32_uint, R32Uint, 53, R32_UINT, 4, 0x4b, 0, Uint, 1, 1, 1)
DIRECT_FORMAT(r32_sint, R32Sint, 54, R32_SINT, 4, 0x4c, 0, Sint, 1, 1, 1)
DIRECT_FORMAT(r16_float, R16Float, 25, R16_FLOAT, 2, 0x17, 0, Float, 1, 1, 1)
DIRECT_FORMAT(r16_uint, R16Uint, 23, R16_UINT, 2, 0x18, 0, Uint, 1, 1, 1)
DIRECT_FORMAT(rg16_float, RG16Float, 65, R16G16_FLOAT, 4, 0x45, 0, Float, 2, 1, 1)
DIRECT_FORMAT(rgba8_uint, RGBA8Uint, 73, R8G8B8A8_UINT, 4, 0x33, 0, Uint, 4, 1, 1)
DIRECT_FORMAT(bgr10_xr, BGR10_XR, 554, B10G10R10A2_UNORM, 4, 0x36, 1, XR, 3, 1, 1)
DIRECT_FORMAT(bgra10_xr, BGRA10_XR, 552, R16G16B16A16_UNORM, 8, 0x60, 0, XR, 4, 1, 1)

DIRECT_FORMAT(a8_unorm, A8Unorm, 1, A8_UNORM, 1, 0x02, 0, Unorm, 1, 1, 1)
DIRECT_FORMAT(r8_unorm, R8Unorm, 10, R8_UNORM, 1, 0x03, 0, Unorm, 1, 1, 1)
DIRECT_FORMAT(r8_srgb, R8Unorm_sRGB, 11, R8_SRGB, 1, 0x03, 0, Srgb, 1, 1, 1)
DIRECT_FORMAT(rg8_unorm, RG8Unorm, 30, R8G8_UNORM, 2, 0x0f, 0, Unorm, 2, 1, 1)
DIRECT_FORMAT(rg8_srgb, RG8Unorm_sRGB, 31, R8G8_SRGB, 2, 0x0f, 0, Srgb, 2, 1, 1)
DIRECT_FORMAT(rgba8_srgb, RGBA8Unorm_sRGB, 71, R8G8B8A8_SRGB, 4, 0x30, 0, Srgb, 4, 1, 1)
DIRECT_FORMAT(bgra8_srgb, BGRA8Unorm_sRGB, 81, B8G8R8A8_SRGB, 4, 0x30, 1, Srgb, 4, 1, 1)
DIRECT_FORMAT(r16_unorm, R16Unorm, 20, R16_UNORM, 2, 0x15, 0, Unorm, 1, 1, 1)
DIRECT_FORMAT(rg16_unorm, RG16Unorm, 60, R16G16_UNORM, 4, 0x43, 0, Unorm, 2, 1, 1)
DIRECT_FORMAT(rgba16_unorm, RGBA16Unorm, 110, R16G16B16A16_UNORM, 8, 0x60, 0, Unorm, 4, 1, 1)
DIRECT_FORMAT(rg32_float, RG32Float, 105, R32G32_FLOAT, 8, 0x67, 0, Float, 2, 1, 1)
DIRECT_FORMAT(rgb10a2_unorm, RGB10A2Unorm, 90, R10G10B10A2_UNORM, 4, 0x36, 0, Unorm, 4, 1, 1)
DIRECT_FORMAT(bgr10a2_unorm, BGR10A2Unorm, 94, B10G10R10A2_UNORM, 4, 0x36, 1, Unorm, 4, 1, 1)
DIRECT_FORMAT(rg11b10_float, RG11B10Float, 92, R11G11B10_FLOAT, 4, 0x42, 0, Float, 3, 1, 1)
DIRECT_FORMAT(rgb9e5_float, RGB9E5Float, 93, R9G9B9E5_FLOAT, 4, 0x35, 0, Float, 3, 1, 1)
DIRECT_FORMAT(depth32_float, Depth32Float, 252, Z32_FLOAT, 4, 0x4a, 0, Depth, 1, 1, 1)
