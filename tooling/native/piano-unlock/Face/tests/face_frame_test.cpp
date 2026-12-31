// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// FaceFrame.h: the camera's two picture formats, made here from a known picture, and descriptions that are not true.
#include <stdio.h>
#include <stdlib.h>
#include <chrono>

#include "../FaceFrame.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

// Left half red, right half blue, over a grey band at the top: enough to see a swapped channel, a flipped picture or a wrong stride.
static void colour(uint32_t x, uint32_t y, uint32_t w, uint32_t h, float c[3]) {
    const bool top = y < h / 4, left = x < w / 2;
    c[0] = top ? .5f : left ? .7f : .1f, c[1] = top ? .5f : .2f, c[2] = top ? .5f : left ? .1f : .7f;
}

static int looks(const piano_face::Picture &p) {
    auto at = [&](int x, int y) { return &p.rgb[size_t(y * p.width + x) * 3]; };
    const uint8_t *grey = at(p.width / 4, p.height / 10), *red = at(p.width / 4, p.height * 3 / 4), *blue = at(p.width * 3 / 4, p.height * 3 / 4);
    CHECK(grey[1] > 40 && red[0] > 60 && blue[2] > 60);
    CHECK(red[0] > red[2] * 2 && red[0] > red[1] && blue[2] > blue[0] * 2 && blue[2] > blue[1]);
    return 0;
}

int main() {
    const size_t bytes = kPianoCameraSlotBytes;
    uint8_t *slot = static_cast<uint8_t *>(calloc(1, bytes));
    piano_face::FrameReader reader;
    piano_face::Picture p;

    PianoCameraLiveFrame nv = {};
    nv.version = kPianoCameraLiveVersion, nv.sensor = kPianoCameraFront, nv.width = 1920, nv.height = 1080, nv.stride = 1984, nv.bayer = kPianoCameraNV12;
    for (uint32_t y = 0; y < nv.height; ++y)
        for (uint32_t x = 0; x < nv.width; ++x) {
            float c[3];
            colour(x, y, nv.width, nv.height, c);
            const float l = .299f * c[0] + .587f * c[1] + .114f * c[2];
            slot[y * nv.stride + x] = uint8_t(l * 255);
            if (!(y & 1) && !(x & 1)) {
                slot[nv.stride * (nv.height + y / 2) + x] = uint8_t(128 + 255 * (c[2] - l) / 1.772f);
                slot[nv.stride * (nv.height + y / 2) + x + 1] = uint8_t(128 + 255 * (c[0] - l) / 1.402f);
            }
        }
    CHECK(reader.read(nv, slot, bytes, p) && p.width == 960 && p.height == 540 && !looks(p));
    const uint8_t *red = &p.rgb[size_t(400 * p.width + 200) * 3];
    CHECK(abs(red[0] - 178) < 5 && abs(red[1] - 51) < 5 && abs(red[2] - 25) < 5);

    PianoCameraLiveFrame raw = {};
    raw.version = kPianoCameraLiveVersion, raw.sensor = kPianoCameraFront, raw.width = 3264, raw.height = 1836, raw.stride = 4080;
    raw.bayer = kPianoCameraBGGR, raw.black = 64, raw.gain = raw.gainUnit = 16;
    for (uint32_t y = 0; y < raw.height; ++y)
        for (uint32_t x = 0; x < raw.width; ++x) {
            float c[3];
            colour(x, y, raw.width, raw.height, c);
            const uint32_t v = 64 + uint32_t(600 * c[(y & 1) ? ((x & 1) ? 0 : 1) : ((x & 1) ? 1 : 2)]);
            uint8_t *group = slot + size_t(y) * raw.stride + x / 4 * 5;
            group[x & 3] = uint8_t(v >> 2);
            if (!(x & 3)) group[4] = 0;
            group[4] |= uint8_t((v & 3) << (2 * (x & 3)));
        }
    double best = 1e9;
    for (int i = 0; i < 5; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(reader.read(raw, slot, bytes, p));
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    CHECK(p.width == 816 && p.height == 459 && !looks(p));

    // What a frame says about itself is checked before a byte of it is read.
    for (int i = 0; i < 9; ++i) {
        PianoCameraLiveFrame bad = i & 1 ? raw : nv;
        switch (i / 2) {
        case 0: bad.stride = 16384; bad.height = 3072; break;   // more than the slot
        case 1: bad.width += 2; break;
        case 2: bad.stride = 100; break;
        case 3: bad.sensor = kPianoCameraRear; break;
        default: bad.width = 0;
        }
        CHECK(!reader.read(bad, slot, bytes, p));
    }
    PianoCameraLiveFrame odd = raw;
    odd.bayer = 7;
    CHECK(!reader.read(odd, slot, bytes, p));
    CHECK(!reader.read(raw, slot, size_t(raw.stride) * raw.height - 1, p));
    free(slot);
    printf("PASS: face_frame_test (NV12 and RAW10; one RAW10 picture takes %.1f ms here)\n", best);
}
