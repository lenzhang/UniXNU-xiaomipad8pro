// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from the upstream scale-policy cursor cases. See NOTICE.display-1228.md.
#include "GopScale.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace gopcompose;

int main()
{
    constexpr Rect box{12, 8, 21, 30};
    std::vector<uint32_t> image(64 * 48, 0x000000ffu);
    for (int32_t y = box.y; y < box.bottom(); ++y)
        for (int32_t x = box.x; x < box.right(); ++x)
            image[size_t(y * 64 + x)] = y == box.y ? 0x80ffffffu : 0xffffffffu;
    const RowSource s{reinterpret_cast<const uint8_t *>(image.data()), 256, 64, 48, kFormatBGRA};
    const auto natural = cursorGeometry({-1, 0, 64, 48}, {3, -1, 65537, 10}, 64, 48);
    assert(natural.source == panelRect(64, 48) && natural.width == 64 && natural.height == 48);
    Overlay hidden{true, 0, 0, box};
    placeCursor(hidden, {{0, 0, 1, 1}, 12, 9});
    assert(overlayOnPanel(hidden, 100, 100).empty());
    assert(!gopscale::cursorFits(s, {{2, 1, 63, 47}, 32, 24}));
    unsigned samples = 0;
    for (Rect size : {Rect{0, 0, 85, 64}, {0, 0, 57, 43}, {0, 0, 128, 96}, {0, 0, 318, 193}}) {
        const auto g = cursorGeometry({}, size, 64, 48);
        Overlay o{true, -17, -9, box};
        placeCursor(o, g);
        assert(gopscale::cursorFits(s, o.geometry));
        const auto panel = overlayOnPanel(o, 320, 220);
        uint32_t row[320], scratch[320], line[320];
        double coverage = 0;
        for (int32_t y = 0; y < size.h; ++y) {
            gopscale::cursorRow(row, s, g, 0, uint32_t(y), uint32_t(size.w));
            for (auto &p : line) p = kBlack;
            gopscale::blendCursorRow(line, scratch, y + o.y, 5, 300, &s, o, panel);
            for (int32_t x = 0; x < size.w; ++x) {
                const uint32_t p = row[x], a = p >> 24;
                const bool inside = x >= o.glyph.x && x < o.glyph.right() && y >= o.glyph.y && y < o.glyph.bottom();
                assert(!p || (inside && (p & 0xffffffu) == 0xffffffu));
                const int32_t dx = x + o.x;
                if (dx >= 0)
                    assert(line[dx] == ((dx >= 5 && dx < 300 && y + o.y >= 0) ? blendOver(kBlack, p) : kBlack));
                coverage += a / 255.0;
                ++samples;
            }
        }
        const double area = box.w * (box.h - 1 + 128 / 255.0) * size.w * size.h / (64 * 48);
        assert(coverage > 0.98 * area && coverage < 1.02 * area);
    }
    std::printf("Scaled cursor coverage, clipped spans and transparent edges passed for %u pixels\n", samples);
}
