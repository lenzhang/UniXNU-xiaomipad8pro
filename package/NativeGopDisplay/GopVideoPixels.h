// SPDX-License-Identifier: GPL-2.0-or-later
// Two-plane video in the composed scanout. Capture sees these same rows.
#pragma once
#include "GopCompose.h"

namespace gopvideo {
using gopcompose::Rect;
struct Plane {
    uint64_t offset, pitch, width, height, element;
};

struct Image {
    Plane y, uv;
    uint64_t width, height, allocation;
    bool linear, fullRange, bt709;
    Rect source, destination;

    bool valid() const
    {
        if (!linear || !width || !height || width > UINT32_MAX || height > UINT32_MAX ||
            source.empty() || destination.empty() || source.x < 0 || source.y < 0 ||
            uint64_t(source.right()) > width || uint64_t(source.bottom()) > height)
            return false;
        const uint64_t cw = (width + 1) / 2, ch = (height + 1) / 2;
        if (y.width < width || y.height < height || y.element != 1 || uv.height < ch ||
            !((uv.element == 2 && uv.width >= cw) || (uv.element == 1 && uv.width >= cw * 2)))
            return false;
        if (!gopcompose::surfaceRowsFit(allocation, y.offset, y.pitch, width, height) ||
            !gopcompose::surfaceRowsFit(allocation, uv.offset, uv.pitch, cw * 2, ch))
            return false;
        return y.offset + (height - 1) * y.pitch + width <= uv.offset ||
               uv.offset + (ch - 1) * uv.pitch + cw * 2 <= y.offset;
    }

    // Limited range uses the same Q9 coefficients as DpuScaler::cscTable.
    uint32_t pixel(int luma, int u, int v) const
    {
        const auto clamp = [](int n, int lo, int hi) { return n < lo ? lo : n > hi ? hi : n; };
        const auto channel = [&](int n) { return uint32_t(clamp((n + 256) >> 9, 0, 255)); };
        const int l = fullRange ? luma * 512 : (clamp(luma, 16, 235) - 16) * 596;
        u = (fullRange ? u : clamp(u, 16, 240)) - 128;
        v = (fullRange ? v : clamp(v, 16, 240)) - 128;
        const int rv = fullRange ? (bt709 ? 806 : 718) : (bt709 ? 918 : 817);
        const int gu = fullRange ? (bt709 ? 96 : 176) : (bt709 ? 109 : 201);
        const int gv = fullRange ? (bt709 ? 240 : 366) : (bt709 ? 273 : 416);
        const int bu = fullRange ? (bt709 ? 950 : 907) : (bt709 ? 1082 : 1033);
        return 0xff000000u | channel(l + rv * v) << 16 | channel(l - gu * u - gv * v) << 8 | channel(l + bu * u);
    }

    // Clip in panel space, sample in the original crop. The compositor
    // punches a transparent hole in its premultiplied desktop for the movie.
    void row(const uint8_t *bytes, uint32_t *line, int32_t panelY, int32_t left, int32_t right, bool desktop) const
    {
        if (panelY < destination.y || panelY >= destination.bottom()) return;
        const auto sample = [](int64_t p, int32_t d, int32_t n, int32_t start, int32_t extent) {
            return uint64_t(start) + uint64_t(p - d) * uint32_t(extent) / uint32_t(n);
        };
        const auto sy = sample(panelY, destination.y, destination.h, source.y, source.h);
        const auto *luma = bytes + y.offset + sy * y.pitch;
        const auto *chroma = bytes + uv.offset + (sy / 2) * uv.pitch;
        for (int32_t x = left > destination.x ? left : destination.x; x < right && x < destination.right(); ++x) {
            const auto sx = sample(x, destination.x, destination.w, source.x, source.w);
            const auto at = sx & ~1ull;
            const auto color = pixel(luma[sx], chroma[at], chroma[at + 1]);
            line[x] = desktop ? gopcompose::blendDesktopOver(color, line[x]) : color;
        }
    }
};
} // namespace gopvideo
