/* SPDX-License-Identifier: MIT */
#pragma once

#include "air.h"
#include <stdbool.h>

// The packing in the low two bits, the extended sRGB transfer in the third.
enum gfx_xr_class { GFX_XR_NONE, GFX_XR_BGR, GFX_XR_BGRA, GFX_XR_SRGB = 4,
                    GFX_XR_BGR_SRGB = 5, GFX_XR_BGRA_SRGB = 6 };

// What a stage's texture slots hold: a gfx_xr_class, or 0
// for texels the texture unit returns finished. A pipeline has one native variant per set of classes.
struct gfx_texture_classes {
    unsigned char slot[32];
#ifdef __cplusplus
    bool operator==(const gfx_texture_classes&) const = default;
#endif
};

// UNORM carrier to (possibly fractional) ten-bit code.
static inline float gfx_xr_codes(enum gfx_xr_class format)
{
    return (format & 3) == GFX_XR_BGR ? 1023.0f : 65535.0f / 64.0f;
}

// The range of a colour in linear light: codes 0 and 1023, decoded for the sRGB formats.
static inline float gfx_xr_minimum(bool srgb)
{
    return srgb ? -0.52711513f : -384.0f / 510.0f; // -((384/510 + 0.055) / 1.055) ^ 2.4
}

static inline float gfx_xr_maximum(bool srgb)
{
    return srgb ? 1.67496527f : 639.0f / 510.0f; // ((639/510 + 0.055) / 1.055) ^ 2.4
}

// MTL 555 can store brighter highlights than its blender can consume.
// Clears and unblended exports use the same limits in the float companion.
struct gfx_xr_bounds { float low, high; };

static inline struct gfx_xr_bounds gfx_xr_limits(enum gfx_extended_range range, bool written)
{
    const bool linear = range == GFX_RANGE_LINEAR;
    const struct gfx_xr_bounds bounds = {
        gfx_xr_minimum(linear),
        gfx_xr_maximum(linear || (range == GFX_RANGE_SPLIT && written)),
    };
    return bounds;
}
