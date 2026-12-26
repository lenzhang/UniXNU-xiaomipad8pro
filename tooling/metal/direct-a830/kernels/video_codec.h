/* SPDX-License-Identifier: MIT */
#pragma once

// The uniforms of video_codec.metal, shared with tex/VideoFormats.hpp.
enum piano_video_kind {
    PIANO_VIDEO_PLANAR,      // Y or G in plane 0, a chroma pair in plane 1
    PIANO_VIDEO_PACKED,      // the same, three ten-bit samples per 32-bit word
    PIANO_VIDEO_INTERLEAVED, // Y0 Cb Y1 Cr in one plane, reversed: Cb Y0 Cr Y1
    PIANO_VIDEO_WORD,        // Y, Cb, Cr from the low bits of one 32-bit word
    PIANO_VIDEO_PVRTC,       // PowerVR blocks, 64 bits each, in rows; decoded by pvrtc_decode_fs
    PIANO_VIDEO_XR,          // BGR ten-bit extended range, alpha alone in plane 1 where there is one
    PIANO_VIDEO_XR_WIDE,     // BGRA extended range, ten bits at the top of sixteen
};

enum piano_video_flag {
    PIANO_VIDEO_SRGB = 1,
    PIANO_VIDEO_REVERSED = 2,
    PIANO_VIDEO_TEN_IN_16 = 4, // samples in the high ten bits of sixteen
    PIANO_VIDEO_HOLD = 8,      // decode: repeat a chroma sample that sits between pixels, so that an encode returns it unchanged
    PIANO_VIDEO_ALPHA = 16,    // plane 1, or the PVRTC block, holds alpha
    PIANO_VIDEO_TWO_BITS = 32, // PVRTC: 8x4 texels per block instead of 4x4
};

struct piano_video_codec {
    float decode[12]; // rows: (Y, Cb, Cr, 1) unit values to RGB
    float encode[12]; // rows: (R, G, B, 1) to (Y, Cb, Cr) unit values
    unsigned kind, flags;
    unsigned shift_x, shift_y; // log2 of the chroma subsampling
    unsigned width, height;    // of the image, in pixels
    unsigned plane;            // the plane an encode writes
    unsigned slice;            // of a 3D source (volume_decode_fs, volume_encode_fs)
    float site_x, site_y;      // where a chroma sample sits between the two pixels it covers on a subsampled axis: 0 to 1
};
