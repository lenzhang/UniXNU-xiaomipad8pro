/* SPDX-License-Identifier: MIT */
#pragma once

// Each stage has two bits per Metal texture slot, independent of heap layout.
enum gfx_xr_class { GFX_XR_NONE, GFX_XR_BGR, GFX_XR_BGRA };

static inline float gfx_xr_scale(enum gfx_xr_class format)
{
    return (format == GFX_XR_BGR ? 1023.0f : 65535.0f / 64.0f) / 510.0f;
}

static inline float gfx_xr_bias(void)
{
    return -384.0f / 510.0f;
}
