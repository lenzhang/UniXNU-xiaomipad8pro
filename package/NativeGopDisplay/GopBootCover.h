// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace gopbootcover {

enum class Picture { dark, artwork, scene };

// The boot artwork has a bright centre and a thin progress meter near an edge.
// Look outside both areas before treating a dim frame as part of the boot fade.
// Sample RGB only. The alpha byte of both GOP and WindowServer buffers varies.
template <class ReadRow>
Picture picture(uint32_t width, uint32_t height, ReadRow row)
{
    constexpr unsigned grid = 32;
    bool logo = false;
    for (unsigned y = 0; y < grid; ++y) {
        const auto *pixels = row((2 * y + 1) * height / (2 * grid));
        const bool centreY = y >= 12 && y < 20;
        const bool edgeY = y < 4 || y >= 28;
        for (unsigned x = 0; x < grid; ++x) {
            const auto *rgb = pixels + 4 * ((2 * x + 1) * width / (2 * grid));
            if (rgb[0] <= 12 && rgb[1] <= 12 && rgb[2] <= 12)
                continue;
            const bool centreX = x >= 12 && x < 20;
            const bool edgeX = x < 4 || x >= 28;
            if (centreX && centreY) {
                logo |= rgb[0] >= 96 && rgb[1] >= 96 && rgb[2] >= 96;
            } else if (!(centreX && edgeY) && !(centreY && edgeX)) {
                return Picture::scene;
            }
        }
    }
    return logo ? Picture::artwork : Picture::dark;
}

struct State {
    static constexpr uint64_t kBootWindowUs = 12000000;
    static constexpr uint64_t kCoverWindowUs = 2500000;
    bool enabled = false;
    bool sawArtwork = false;
    uint64_t beganUs = 0;
    uint64_t coveredUs = 0;

    bool withinWindow(uint64_t nowUs)
    {
        if (!beganUs)
            beganUs = nowUs;
        return nowUs - beganUs < kBootWindowUs &&
               (!coveredUs || nowUs - coveredUs < kCoverWindowUs);
    }

    void finish()
    {
        enabled = false;
        coveredUs = 0;
    }
};

} // namespace gopbootcover
