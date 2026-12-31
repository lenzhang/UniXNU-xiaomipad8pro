// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// One picture of the front camera as PianoCamera's live ring has it, checked against its slot and made into the RGB picture the
// networks take: RAW10 through the camera extension's own renderer (tooling/camera/CameraLiveIsp.h), or the hardware's NV12.
#pragma once

#include <vector>

#include "../../../../package/PianoCamera/PianoCameraABI.h"
#include "FaceIsp.h"
#include "FaceNet.h"

namespace piano_face {

class FrameReader {
public:
    // SLOT has SLOTBYTES bytes. False for a picture that does not describe itself correctly.
    bool read(const PianoCameraLiveFrame &f, const uint8_t *slot, size_t slotBytes, Picture &out) {
        if (f.version != kPianoCameraLiveVersion || f.sensor != kPianoCameraFront || !f.width || !f.height || f.width > 4096 ||
            f.height > 3072 || (f.width & 3u) || (f.height & 3u) || f.stride > 16384) return false;
        return f.bayer == kPianoCameraNV12 ? nv12(f, slot, slotBytes, out) : raw(f, slot, slotBytes, out);
    }

private:
    static uint8_t clip(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

    // Full range BT.601 (PianoCameraABI.h), two by two pixels into one.
    static bool nv12(const PianoCameraLiveFrame &f, const uint8_t *slot, size_t slotBytes, Picture &out) {
        if (f.stride < f.width || size_t(f.stride) * f.height * 3 / 2 > slotBytes) return false;
        out.width = int(f.width / 2), out.height = int(f.height / 2);
        out.rgb.resize(size_t(out.width) * out.height * 3);
        const uint8_t *chroma = slot + size_t(f.stride) * f.height;
        uint8_t *d = out.rgb.data();
        for (int y = 0; y < out.height; ++y) {
            const uint8_t *a = slot + size_t(f.stride) * (2 * y), *b = a + f.stride, *uv = chroma + size_t(f.stride) * y;
            for (int x = 0; x < out.width; ++x, d += 3) {
                const int l = (a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) / 4, u = uv[2 * x] - 128, v = uv[2 * x + 1] - 128;
                d[0] = clip(l + ((359 * v + 128) >> 8));
                d[1] = clip(l - ((88 * u + 183 * v + 128) >> 8));
                d[2] = clip(l + ((454 * u + 128) >> 8));
            }
        }
        return true;
    }

    // Bayer quads (half size) as applications see them, then two by two of those into one.
    bool raw(const PianoCameraLiveFrame &f, const uint8_t *slot, size_t slotBytes, Picture &out) {
        const uint32_t w = f.width / 2, h = f.height / 2;
        bgra_.resize(size_t(w) * h * 4);
        const float gain = f.gainUnit ? float(f.gain) / float(f.gainUnit) : 1.f;
        if (f.bayer > 3 || !pianoFaceRaw(slot, slotBytes, f.width, f.height, f.stride, f.bayer, gain, bgra_.data())) return false;
        out.width = int(w / 2), out.height = int(h / 2);
        out.rgb.resize(size_t(out.width) * out.height * 3);
        uint8_t *d = out.rgb.data();
        for (int y = 0; y < out.height; ++y) {
            const uint8_t *a = bgra_.data() + size_t(w) * 4 * (2 * y), *b = a + size_t(w) * 4;
            for (int x = 0; x < out.width; ++x, a += 8, b += 8, d += 3)
                for (int c = 0; c < 3; ++c) d[c] = uint8_t((a[2 - c] + a[6 - c] + b[2 - c] + b[6 - c] + 2) / 4);
        }
        return true;
    }

    std::vector<uint8_t> bgra_;
};

} // namespace piano_face
