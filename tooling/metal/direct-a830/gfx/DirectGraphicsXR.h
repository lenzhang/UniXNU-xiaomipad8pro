/* SPDX-License-Identifier: MIT */
#pragma once

// Keep the two original packing bits per slot. Bits 32..47 select
// extended sRGB independently, including mixed views of one allocation.
enum gfx_xr_class { GFX_XR_NONE, GFX_XR_BGR, GFX_XR_BGRA, GFX_XR_SRGB = 4,
                    GFX_XR_BGR_SRGB = 5, GFX_XR_BGRA_SRGB = 6 };

static inline float gfx_xr_scale(enum gfx_xr_class format)
{
    return ((format & 3) == GFX_XR_BGR ? 1023.0f : 65535.0f / 64.0f) / 510.0f;
}

static inline float gfx_xr_bias(void)
{
    return -384.0f / 510.0f;
}
