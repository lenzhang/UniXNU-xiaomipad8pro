/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

// How a sampled two-plane 8-bit 4:2:0 texture becomes RGB: one byte per texture slot. The low four bits are
// Metal's colorSpaceConversionMatrix value of the texture (1 and 5 to 10; 0 returns the components as they
// are); the sRGB twins decode their transfer function after the matrix.
enum gfx_video_class { GFX_VIDEO = 0x80, GFX_VIDEO_SRGB = 0x40, GFX_VIDEO_MATRIX = 0x0f };

// The affine map from (Y, Cb, Cr) texture unit values to RGB: rgb[i] = rows[i][0..2] . (Y, Cb, Cr) + rows[i][3].
// Values of matrix: 1 BT.601 full range with the luma code over 256; 5 / 6 BT.601, 7 / 8 BT.709, 9 / 10
// BT.2020, video / full range. The coefficients and scales are the ones Apple's device applies (affine fit of
// 4096 random codes per matrix on an M5 Pro, macOS 27.2, residual 0.00025 = its half float rounding):
// inverses of the three-digit RGB to YCbCr matrices. Video range: (Y - 16) / 219 and (C - 128) / 224 of the
// code, a ten-bit code read as code / 4. Full range: the unit luma, and chroma over 2^bits less one half.
static inline int
gfx_video_rows(unsigned matrix, int ten_bit, float rows[3][4])
{
    static const float chroma[3][3][2] = {
        {{-0.00098f, 1.40174f}, {-0.34376f, -0.71411f}, {1.77223f, 0.00097f}},
        {{-0.00010f, 1.57469f}, {-0.18724f, -0.46814f}, {1.85562f, 0.00000f}},
        {{0.00000f, 1.47463f}, {-0.16456f, -0.57130f}, {1.88130f, 0.00000f}},
    };
    const int known = matrix == 1 || (matrix >= 5 && matrix <= 10);
    const unsigned standard = matrix < 5 ? 0 : (matrix - 5) / 2;
    const int video = matrix >= 5 && (matrix & 1);
    const float code = ten_bit ? 1023.0f / 4.0f : 255.0f;
    const float full = ten_bit ? 1023.0f / 1024.0f : 255.0f / 256.0f;
    const float luma = video ? code / 219.0f : matrix == 1 ? full : 1.0f;
    const float range = video ? code / 224.0f : full;
    for (unsigned i = 0; i < 3; ++i) {
        if (!known) {
            for (unsigned c = 0; c < 4; ++c)
                rows[i][c] = c == i ? 1.0f : 0.0f;
            continue;
        }
        const float cb = chroma[standard][i][0], cr = chroma[standard][i][1];
        rows[i][0] = luma;
        rows[i][1] = cb * range;
        rows[i][2] = cr * range;
        rows[i][3] = (video ? -16.0f / 219.0f : 0.0f) - (cb + cr) * (video ? 128.0f / 224.0f : 0.5f);
    }
    return known;
}
