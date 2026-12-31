// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// FaceNet.h on RGB pictures from stdin ("P6" PPMs, one after the other): one line each, for face_net_test.py and for measurements.
// --find: the way up is looked for, and is the line's first number (quarter turns). --aligned: the pictures are 112 x 112 faces already, so the 128 numbers are the network's alone.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include "../FaceNet.h"

int main(int argc, char **argv) {
    const bool aligned = argc == 3 && !strcmp(argv[2], "--aligned"), find = argc == 3 && !strcmp(argv[2], "--find");
    if (argc != 2 && !aligned && !find) return 2;
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<uint8_t> model((std::istreambuf_iterator<char>(file)), {});
    piano_face::FaceNets nets;
    if (!nets.load(model.data(), model.size())) return fprintf(stderr, "the model does not load\n"), 1;
    piano_face::Picture p;
    while (scanf("P6 %d %d 255", &p.width, &p.height) == 2 && getchar() == '\n') {
        p.rgb.resize(size_t(p.width) * p.height * 3);
        if (fread(p.rgb.data(), 1, p.rgb.size(), stdin) != p.rgb.size()) return 1;
        piano_face::FaceObservation f;
        const auto t0 = std::chrono::steady_clock::now();
        if (aligned) f.points = {38.2946f, 51.6963f, 73.5318f, 51.5014f, 56.0252f, 71.7366f, 41.5493f, 92.3655f, 70.7299f, 92.2041f};
        int quarters = 0;
        piano_face::Picture upright;
        const bool found = aligned || (find ? nets.find(p, quarters, upright, f) : nets.detect(p, f));
        if (find) p = std::move(upright), printf("%d ", quarters);
        const auto t1 = std::chrono::steady_clock::now();
        const bool described = found && nets.describe(p, f);
        const auto t2 = std::chrono::steady_clock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        printf("%d %d %.2f %.2f %.5f %.4f %.2f %.2f %.2f %.2f", int(described), int(piano_face::judge(f, described, uint32_t(std::max(p.width, p.height)))),
               ms(t1 - t0), ms(t2 - t1), f.score, f.brightness, f.x, f.y, f.width, f.height);
        for (float v : f.points) printf(" %.3f", v);
        for (float v : f.embedding) printf(" %.6f", v);
        puts("");
    }
    return 0;
}
