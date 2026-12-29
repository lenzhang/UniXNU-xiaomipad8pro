// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// JianYing's H.264 avcC admission matrix, through the same VT format parser
// and Iris geometry/allocation checks used by a real dsta request.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "AvcFixture.h"
#include "../vt/PianoVideoVTContract.h"

using namespace pianovideo;
using avcfixture::Bytes;
using avcfixture::Stream;

static unsigned checks;
static std::string current;

static void check(bool condition, const char* what)
{
    ++checks;
    if (condition) return;
    std::fprintf(stderr, "FAIL %s: %s\n", current.c_str(), what);
    std::exit(1);
}

static Bytes atom(const Bytes& body)
{
    Bytes out(8);
    vtwire::put32(out.data(), uint32_t(out.size() + body.size()));
    vtwire::put32(out.data() + 4, vtwire::cc("avcC"));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

static void admit(uint32_t width, uint32_t height, uint32_t profile, uint32_t level,
                  uint32_t references, int dpb, bool fullRange, unsigned reorder)
{
    char label[192];
    std::snprintf(label, sizeof label, "%ux%u profile=%u refs=%u dpb=%d range=%s reorder=%u",
                  width, height, profile, references, dpb, fullRange ? "full" : "video", reorder);
    current = label;
    Stream stream(width, height, level, references, dpb, profile, 0, 60000, 1001, true, fullRange, reorder);
    // ISO 14496-15's High-profile extension is also emitted by some muxers for
    // Main and Baseline. chroma_format_idc=1 and both bit depths are eight.
    const Bytes extension{0xfd, 0xf8, 0xf8, 0};
    if (profile != 100) stream.avcc.insert(stream.avcc.end(), extension.begin(), extension.end());
    check(stream.avcc.size() >= 4 && std::equal(extension.begin(), extension.end(), stream.avcc.end() - 4),
          "test fixture extension");

    const Bytes extensions = atom(stream.avcc);
    vtwire::ImageDescription description{vtwire::cc("avc1"), width, height, extensions.data(), uint32_t(extensions.size())};
    vtcontract::FormatReport report;
    codec::Config config;
    check(vtcontract::format(description, &report, &config, true, true), report.decision);
    check(config.valid() && codec::nativeAdmitted(config), "active AVC config and native envelope");
    check(config.s.width == width && config.s.height == height, "display geometry");
    check(config.s.codedWidth == stream.codedWidth && config.s.codedHeight == stream.codedHeight, "coded geometry");
    check(config.s.profile == profile && config.s.refs == references, "profile and reference count");
    check(config.s.maxDpb >= references && config.s.maxDpb <= 16, "DPB allocation is not below references");
    check(config.s.maxReorder == reorder, "B-frame reorder depth survives admission");
    check(config.pixelFormat() == vtwire::cc(fullRange ? "420f" : "420v"), "VUI range reaches the pixel format");

    session::Layout layout;
    layout.minDpb = config.dpbFrames();
    check(layout.init(config.s.codedWidth, config.s.codedHeight), "Iris arena layout");
    check(layout.maxN() >= config.dpbFrames() + 2, "firmware DPB plus two pictures fits");
}

int main()
{
    struct Geometry { uint32_t width, height, level; };
    for (const auto& geometry : {Geometry{640, 360, 30}, Geometry{1920, 1080, 40}, Geometry{1080, 1920, 50}})
        for (uint32_t profile : {66u, 77u, 100u})
            for (bool fullRange : {false, true})
                for (uint32_t references = 5; references <= 16; ++references)
                    admit(geometry.width, geometry.height, profile, geometry.level,
                          references, int(references), fullRange, 2);

    // B-frame reorder is stream syntax, not an additional hardware envelope.
    // Include zero, the H.264 maximum, and a value above max_dec_frame_buffering.
    for (const auto& geometry : {Geometry{640, 360, 30}, Geometry{1920, 1080, 40}, Geometry{1080, 1920, 50}})
        for (unsigned reorder : {0u, 1u, 2u, 4u, 8u, 15u, 16u})
            admit(geometry.width, geometry.height, 100, geometry.level, 5, 1, true, reorder);

    std::printf("JIANYING_AVC_PASS cases=%u checks=%u (3 sizes x 3 profiles x 2 ranges x refs 5..16; reorder 0..16 above DPB)\n",
                3 * 3 * 2 * 12 + 3 * 7, checks);
    return 0;
}
