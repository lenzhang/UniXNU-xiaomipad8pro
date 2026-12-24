/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>

// The packing in the low two bits, the extended sRGB transfer in the third.
enum gfx_xr_class { GFX_XR_NONE, GFX_XR_BGR, GFX_XR_BGRA, GFX_XR_SRGB = 4,
                    GFX_XR_BGR_SRGB = 5, GFX_XR_BGRA_SRGB = 6 };

// What a stage's texture slots hold: a gfx_xr_class, a gfx_video_class byte (DirectVideoConversion.h) or 0
// for texels the texture unit returns finished. A pipeline has one native variant per set of classes.
struct gfx_texture_classes {
    unsigned char slot[32];
#ifdef __cplusplus
    bool operator==(const gfx_texture_classes&) const = default;
#endif
};

static inline float gfx_xr_scale(enum gfx_xr_class format)
{
    return ((format & 3) == GFX_XR_BGR ? 1023.0f : 65535.0f / 64.0f) / 510.0f;
}

static inline float gfx_xr_bias(void)
{
    return -384.0f / 510.0f;
}

// The range of a colour in linear light: codes 0 and 1023, decoded for the sRGB formats.
static inline float gfx_xr_minimum(bool srgb)
{
    return srgb ? -0.527115f : -384.0f / 510.0f; // -((384/510 + 0.055) / 1.055) ^ 2.4
}

static inline float gfx_xr_maximum(bool srgb)
{
    return srgb ? 1.674965f : 639.0f / 510.0f; // ((639/510 + 0.055) / 1.055) ^ 2.4
}
