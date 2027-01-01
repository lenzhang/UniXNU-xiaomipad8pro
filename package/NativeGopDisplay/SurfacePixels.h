/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. Licence: full-cursor-1227/LICENSE.
// Origin: onepluspad-2pro-macos drivers/common/include/SurfacePixels.h at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// (dd442b98, 215528b8). Changed for Piano: the desktop alone is compressed. See UPSTREAM.
#pragma once
#include <stdint.h>

/* Where the pixels of a one-plane '&BGA' IOSurface lie, for everyone who touches them: the Metal driver in each process and the
 * display. Its creator only provides the room (Core Animation: compression type 2, rows of 12800 bytes, 27983872 bytes in all).
 * What goes in there is decided here from what IOSurface says of it, so both ends reach the same answer without a message.
 *
 * UBWC 5.0: a byte of flags for each block of 16 x 4 pixels, then the pixels in tiles, as Mesa lays them out (fdl6_layout_image,
 * DRM_FORMAT_MOD_QCOM_COMPRESSED) and the display controller reads them (Linux dpu_formats.c). The pixels are R, G, B, A in this
 * order whatever the surface's format says.
 *
 * Only a desktop is compressed: a frame of the panel's size, or of one of the sizes its VIG pair scales to the panel while it decodes
 * them. The cursor plane and the packed copy of a scaled desktop are rows. */
enum : uint32_t { SurfacePanelWidth = 3200, SurfacePanelHeight = 2136 };
enum : uint32_t { SurfaceLosslessBgra = 0x26424741u };   /* '&BGA' */
/* IOSurface value the Direct plugin sets when it binds a compressed desktop surface as UBWC tiles. Core Animation's
 * lossless tag and cache mode describe the room, not what was drawn: Boot 1's pre-UBWC plugin drew rows in the same
 * tagged surface, so the display accepts tiles only when this marker is present (and the cache mode is write-combined). */
#define SurfaceUbwcValueKeyLiteral "piano.ubwc5"
static constexpr const char *SurfaceUbwcValueKey = SurfaceUbwcValueKeyLiteral;

struct SurfacePlane {                                   /* as IOSurface describes it */
    uint32_t pixelFormat, planes, compressionType;
    uint64_t offset, width, height, bytesPerElement;
    uint64_t surfaceBytes;                              /* IOSurface's allocation size, the same number in every process */
};
struct SurfacePixels {
    uint64_t flagsOffset, flagsBytesPerRow, flagsBytes; /* flagsBytesPerRow zero: plain rows, as IOSurface describes them */
    uint64_t offset, bytesPerRow, bytes;
    constexpr bool compressed() const { return flagsBytesPerRow != 0; }
};

static constexpr uint64_t surfaceAlign(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }
/* The desktops of the display's modes: 5 to 9 eighths of the panel, an eighth being 400 x 267 (GopModes.h kPanelEighths). */
static constexpr bool surfaceDesktopSize(uint64_t width, uint64_t height, bool scaled)
{
    const uint64_t eighths = width / (SurfacePanelWidth / 8);
    return width == eighths * (SurfacePanelWidth / 8) && height == eighths * (SurfacePanelHeight / 8) &&
           (eighths == 8 || (scaled && eighths >= 5 && eighths <= 9));
}
/* tiles: whether this WindowServer's desktop is compressed at all, one value for both ends (GopDesktopTiles.h). scaled: whether the
 * display decodes the scaled sizes too: always true in the display; the driver knows it from the kernel (NativeAdrenoDeviceScaledTiles).
 * Core Animation's room is made for Apple's blocks, not for these: at some sizes the tiles do not fit in it, and both ends see rows. */
static constexpr SurfacePixels surfacePixels(const SurfacePlane &plane, bool tiles, bool scaled)
{
    /* Offset zero: the shader binding of an optimally laid out texture starts at its allocation. */
    if (!tiles || plane.pixelFormat != SurfaceLosslessBgra || plane.planes != 1 || !plane.compressionType || plane.bytesPerElement != 4 ||
        !surfaceDesktopSize(plane.width, plane.height, scaled) || plane.offset)
        return {};
    const uint64_t flagsRow = surfaceAlign(surfaceAlign(plane.width, 16) / 16, 64);
    const uint64_t flags = surfaceAlign(flagsRow * surfaceAlign(surfaceAlign(plane.height, 4) / 4, 16), 4096);
    const uint64_t row = surfaceAlign(plane.width * 4, 256), data = surfaceAlign(row * surfaceAlign(plane.height, 16), 4096);
    if (flags + data > plane.surfaceBytes)
        return {};
    return {0, flagsRow, flags, flags, row, data};
}
