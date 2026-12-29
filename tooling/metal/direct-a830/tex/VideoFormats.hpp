/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectTextureDescriptors.hpp"
#include "../gfx/DirectVideoConversion.h"
#include "../kernels/video_codec.h"

#include <algorithm>
#include <iterator>
#include <string_view>

namespace piano::a830::tex {

// A format whose memory the render backend or the texture unit cannot use directly: video, extended range and
// PVRTC. Its texture has a companion image; video_codec.metal converts between the two (DirectCompanion.inc).
struct VideoCodec {
    uint8_t kind = 0, flags = 0, shift_x = 0, shift_y = 0;
    uint8_t planes = 1;
    bool ten_bit = false;
    bool rgb = false;   // the planes hold G and the pair (B, R): no matrix
    bool alpha = false; // the format stores alpha; it reads as one otherwise
    Format raw[2]{};    // the UNORM format each plane is read and written through
    Format image{};     // of the companion
    Format sampled{};   // the view of it a shader samples

    constexpr bool extended() const { return kind >= PIANO_VIDEO_XR; }
    // Pixels one element of plane 0 covers, and the elements per row of either plane.
    constexpr uint32_t elements(unsigned plane, uint32_t width) const
    {
        const uint32_t chroma = (width + (1u << shift_x) - 1) >> shift_x;
        switch (kind) {
        case PIANO_VIDEO_PACKED: return ((plane ? 2 * chroma : width) + 2) / 3;
        case PIANO_VIDEO_INTERLEAVED: return chroma;
        case PIANO_VIDEO_PLANAR: return plane ? chroma : width;
        case PIANO_VIDEO_PVRTC: return flags & PIANO_VIDEO_TWO_BITS ? (width + 7) / 8 : (width + 3) / 4;
        default: return width;
        }
    }
    constexpr uint32_t rows(unsigned plane, uint32_t height) const
    {
        return kind == PIANO_VIDEO_PVRTC ? (height + 3) / 4 : plane ? (height + (1u << shift_y) - 1) >> shift_y : height;
    }
};

constexpr std::optional<VideoCodec> video_codec(Format format)
{
    const auto metal = format_info(format).metal;
    VideoCodec codec{.image = Format::rgba16_unorm, .sampled = Format::rgba16_unorm};
    auto planar = [&](unsigned layout, bool ten) { // 0: 4:2:0, 1: 4:2:2, 2: 4:4:4
        codec.kind = PIANO_VIDEO_PLANAR;
        codec.planes = 2;
        codec.shift_x = layout < 2;
        codec.shift_y = layout < 1;
        codec.ten_bit = ten;
        codec.flags |= ten ? PIANO_VIDEO_TEN_IN_16 : 0;
        codec.raw[0] = ten ? Format::r16_unorm : Format::r8_unorm;
        codec.raw[1] = ten ? Format::rg16_unorm : Format::rg8_unorm;
    };
    if (metal >= 552 && metal <= 555) {
        codec.kind = metal < 554 ? PIANO_VIDEO_XR_WIDE : PIANO_VIDEO_XR;
        codec.raw[0] = metal < 554 ? Format::rgba16_unorm : Format::bgr10a2_unorm;
        codec.alpha = metal < 554;
        codec.flags = metal & 1 ? PIANO_VIDEO_SRGB : 0;
        codec.image = codec.sampled = Format::rgba16_float;
        return codec;
    }
    if (metal >= 160 && metal <= 167) { // the companion holds the decoded codes, sRGB only when sampled
        codec.kind = PIANO_VIDEO_PVRTC;
        codec.flags = (metal & 2 ? 0 : PIANO_VIDEO_TWO_BITS) | (metal & 4 ? PIANO_VIDEO_ALPHA : 0);
        codec.alpha = metal & 4;
        codec.raw[0] = Format::rg32_uint;
        codec.image = Format::rgba8_unorm;
        codec.sampled = metal & 1 ? Format::rgba8_srgb : Format::rgba8_unorm;
        return codec;
    }
    if (metal == 550 || metal == 551) {
        codec = {.kind = PIANO_VIDEO_XR, .flags = uint8_t(PIANO_VIDEO_ALPHA | (metal & 1 ? PIANO_VIDEO_SRGB : 0)), .planes = 2,
                 .alpha = true, .raw = {Format::bgr10a2_unorm, Format::r8_unorm}, .image = Format::rgba16_float,
                 .sampled = Format::rgba16_float};
        return codec;
    }
    if (metal >= 540 && metal <= 545) {
        planar((metal - 540) % 3, metal >= 543);
        codec.rgb = true;
        return codec;
    }
    auto base = metal;
    if (metal >= 520 && metal <= 530) {
        base -= 20;
        codec.flags = PIANO_VIDEO_SRGB;
    }
    if (base == 501 || base == 562) {
        codec.kind = PIANO_VIDEO_INTERLEAVED;
        codec.flags |= base == 562 ? PIANO_VIDEO_REVERSED : 0;
        codec.shift_x = 1;
        codec.raw[0] = Format::rgba8_unorm;
    } else if (base == 504) {
        codec.kind = PIANO_VIDEO_WORD;
        codec.ten_bit = true;
        codec.raw[0] = Format::rgb10a2_unorm;
    } else if (base == 500 || base == 502 || base == 503) {
        planar(base == 500 ? 0 : base - 501, false);
    } else if (base >= 505 && base <= 507) {
        planar(base - 505, true);
    } else if (base >= 508 && base <= 510) {
        planar(base - 508, true);
        codec.kind = PIANO_VIDEO_PACKED;
        codec.flags &= ~PIANO_VIDEO_TEN_IN_16;
        codec.raw[0] = codec.raw[1] = Format::rgb10a2_unorm;
    } else {
        return std::nullopt;
    }
    return codec;
}

// The index of a PVRTC block in the file, and in Metal's replaceRegion / getBytes data: Morton order, y first.
constexpr size_t pvrtc_block_order(uint32_t x, uint32_t y)
{
    size_t index = 0;
    for (unsigned bit = 0; bit < 16; ++bit)
        index |= size_t(y >> bit & 1) << (2 * bit) | size_t(x >> bit & 1) << (2 * bit + 1);
    return index;
}

// Metal's colorSpaceConversionMatrix of a texture whose descriptor leaves it 0: over an IOSurface the
// fourcc names the range and the surface's IOSurfaceYCbCrMatrix value the standard (none is BT.601).
enum class VideoStandard { bt601, bt709, bt2020 };
constexpr unsigned video_matrix(VideoStandard standard, bool full_range)
{
    return 5 + 2 * unsigned(standard) + full_range;
}

// The surface of two planes RenderBox makes for an opaque layer: green in one, blue and red in the other. It draws there as
// 542, or as 523 where it blends linear colours, and QuartzCore reads both as 542: no matrix belongs to it.
constexpr uint32_t render_box_planes = 0x5f524234; // '_RB4'

// Full-range IOSurface codes: '420f', '422f', '444f', the ten-bit 'xf..' and 'pf..' and 'yuvf'.
constexpr bool video_full_range(uint32_t code)
{
    const auto lead = code >> 16;
    return code == '420f' || code == '422f' || code == '444f' || code == 'yuvf' || lead == 0x7866 || lead == 0x7066;
}

// Where a chroma sample sits between the two pixels it covers on each subsampled axis.
struct ChromaSite {
    float x = .5f, y = .5f;
};

// The place an IOSurface names in IOSurfaceChromaLocationTopField; the bottom field's value does not count. Video decoders write
// it ("Left" for H.264), and a surface without it, or with another value, has its chroma in the middle. Measured on an M5 Pro.
constexpr ChromaSite chroma_site(std::string_view location)
{
    ChromaSite site;
    if (location == "Left" || location == "TopLeft" || location == "BottomLeft") site.x = 0;
    if (location == "Top" || location == "TopLeft") site.y = 0;
    if (location == "Bottom" || location == "BottomLeft") site.y = 1;
    return site;
}

inline piano_video_codec video_uniforms(const VideoCodec& codec, unsigned matrix, ChromaSite site, uint32_t width, uint32_t height)
{
    piano_video_codec out{};
    out.kind = codec.kind;
    out.flags = codec.flags;
    out.shift_x = codec.shift_x;
    out.shift_y = codec.shift_y;
    out.width = width;
    out.height = height;
    out.site_x = site.x;
    out.site_y = site.y;
    float rows[3][4]{};
    bool converts = true;
    if (codec.rgb || (codec.planes == 2 && !matrix)) {
        rows[0][2] = rows[1][0] = rows[2][1] = 1; // R from the pair's second sample, G from plane 0, B from its first
    } else {
        converts = gfx_video_rows(matrix, codec.ten_bit, rows);
    }
    double m[3][3]{}, inverse[3][3]{};
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 4; ++j) {
            out.decode[4 * i + j] = rows[i][j];
            if (j < 3) m[i][j] = rows[i][j];
        }
    const auto cofactor = [&](unsigned i, unsigned j) {
        const unsigned a = (i + 1) % 3, b = (i + 2) % 3, c = (j + 1) % 3, d = (j + 2) % 3;
        return m[a][c] * m[b][d] - m[a][d] * m[b][c];
    };
    const double determinant = m[0][0] * cofactor(0, 0) + m[0][1] * cofactor(0, 1) + m[0][2] * cofactor(0, 2);
    for (unsigned i = 0; i < 3; ++i) {
        double offset = 0;
        for (unsigned j = 0; j < 3; ++j) {
            inverse[i][j] = cofactor(j, i) / determinant;
            offset -= inverse[i][j] * rows[j][3];
            out.encode[4 * i + j] = float(inverse[i][j]);
        }
        out.encode[4 * i + 3] = float(offset);
    }
    if (!converts) {
        // A texture without a matrix (a one-plane format in a heap or alone) reads as (Y, Cb, Cr), but a render pass stores
        // Y from green, Cb from blue and Cr from red, blended or not, as measured on an M5 Pro.
        std::fill(std::begin(out.encode), std::end(out.encode), 0.0f);
        out.encode[1] = out.encode[6] = out.encode[8] = 1;
    }
    return out;
}

} // namespace piano::a830::tex
