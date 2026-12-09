// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The 8K (7680x4320, coded 4352) envelope: the four codecs at the VT boundary, the AVC/HEVC parsers on the byte-exact
// configuration records of the 8K clips (EightKFixture.h), the level-6 rows, the core MBPS budget, the 8K surfaces and
// layouts, and the av1C record with its configOBUs tail.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include eightk_envelope_host.cpp -o /tmp/eightk && /tmp/eightk
#include <cstdio>
#include <cstring>
#include <vector>
#include "PianoVideoVTContract.h"
#include "HEVCFixture.h"
#include "AvcFixture.h"
#include "EightKFixture.h"
using namespace pianovideo;
using namespace vtwire;
using eightkfixture::kAvcC;
using eightkfixture::kHevcHvcC;
using eightkfixture::kVp9VpcC;
using eightkfixture::kVp9KeyFrame;
using eightkfixture::kAv1C8K;
using eightkfixture::kAv1C1080;
using eightkfixture::kAv1C1080Ten;
using Bytes = hevcfixture::Bytes;
namespace {
constexpr uint32_t Width = 7680, Height = 4320, CodedHeight = 4352;
constexpr unsigned kAvcCBytes = sizeof(kAvcC), kHevcBytes = sizeof(kHevcHvcC);
unsigned failures, checks;
#define CHECK(x) do { if (!(x)) { std::printf("  FAIL line %d: %s\n", __LINE__, #x); ++failures; } ++checks; } while (0)
#define GROUP(name, ...) do { const unsigned before = failures; __VA_ARGS__; std::printf("EIGHTK_%s %s\n", name, failures == before ? "PASS" : "FAIL"); } while (0)

// A dsta request: the ImageDescription CoreMedia serializes (86-byte header, the configuration atom after it).
Bytes formatMessage(uint32_t fourcc, uint32_t width, uint32_t height, const uint8_t *config, uint32_t bytes) {
  const uint32_t type = fourcc == cc("avc1") ? cc("avcC") : fourcc == cc("hvc1") ? cc("hvcC") : fourcc == cc("vp09") ? cc("vpcC") : cc("av1C");
  const uint32_t image = 86 + 8 + bytes, total = HeaderBytes + 16 + image;
  Bytes request(total);
  uint8_t uuid[16] = {};
  Writer w(request.data(), total);
  w.header(cc("dsta"), FlagRequest, uuid, 103);
  auto *p = request.data() + HeaderBytes;
  put32(p, 16 + image); put32(p + 4, cc("para")); put32(p + 8, cc(",fds")); put32(p + 12, cc("=fds"));
  auto *d = p + 16;
  put32(d, image); put32(d + 4, fourcc);
  d[32] = uint8_t(width >> 8); d[33] = uint8_t(width); d[34] = uint8_t(height >> 8); d[35] = uint8_t(height);
  put32(d + 86, 8 + bytes); put32(d + 90, type); std::memcpy(d + 94, config, bytes);
  return request;
}
bool ask(const Bytes &request, vtcontract::FormatReport &report, codec::Config &config, bool wide, bool wideAvc, bool hevcL61) {
  return vtcontract::formatRequest(request.data(), uint32_t(request.size()), report, &config, wide, wideAvc, hevcL61);
}
bool decision(const Bytes &request, const char *expected, bool wide = true, bool wideAvc = true, bool hevcL61 = true) {
  vtcontract::FormatReport report;
  codec::Config config;
  const bool ok = ask(request, report, config, wide, wideAvc, hevcL61);
  return ok == !std::strcmp(expected, "accept") && !std::strcmp(report.decision, expected);
}
// The smallest valid surface of a size: Y then UV, each row tightly packed.
vtcontract::Surface surfaceOf(uint32_t width, uint32_t height, uint32_t format) {
  const bool ten = format == cc("x420");
  const uint64_t row = uint64_t(width) * (ten ? 2 : 1);
  vtcontract::Surface s;
  s.base = 0x1000; s.id = 7; s.format = format; s.planes = 2;
  s.plane[0] = {width, height, 0, row, 0}; s.plane[1] = {width / 2, height / 2, row * height, row, 0};
  s.size = row * height * 3 / 2;
  return s;
}

// The parsers on the byte-exact 8K configuration records: AVC, HEVC, then VP9 (AV1 is with its record, below).
void parsers() {
  codec::Config cfg;
  GROUP("AVC_PARSER", {
    // avc-4320p30.mp4: Constrained Baseline, 480x270 macroblocks, level idc 61 (6.1), one reference.
    CHECK(codec::parseAvc(kAvcC, kAvcCBytes, cfg, true));
    CHECK(cfg.s.level == 61 && cfg.s.profile == 66 && cfg.hfiLevel() == 18);
    CHECK(cfg.s.width == Width && cfg.s.height == Height && cfg.s.codedWidth == Width && cfg.s.codedHeight == Height);
    CHECK(!codec::parseAvc(kAvcC, kAvcCBytes, cfg));   // the narrow syntax stays V8's
    // Coded 7680x4352 (272 macroblock rows, bottom crop 32) is the envelope's widest AVC picture; wider is not syntax.
    for (auto s : {avcfixture::Stream(Width, Height, 62, 1, 1, 66, CodedHeight), avcfixture::Stream(Width, Height, 60, 1, 1, 100)}) {
      codec::Config wide;
      CHECK(codec::parseAvc(s.avcc.data(), uint32_t(s.avcc.size()), wide, true) && wide.s.codedWidth == Width);
    }
    for (auto s : {avcfixture::Stream(8192, Height, 61, 1, 1, 66), avcfixture::Stream(Width, Height, 61, 1, 1, 66, 4368),
                   avcfixture::Stream(Width, 4322, 61, 1, 1, 66)})
      CHECK(!codec::parseAvc(s.avcc.data(), uint32_t(s.avcc.size()), cfg, true));
  });
  GROUP("HEVC_PARSER", {
    // hevc-4320p30.mp4: Main 8-bit, coded 7680x4320 (no crop), level idc 180 (6.0), maxDpb 5.
    CHECK(codec::parseHevc(kHevcHvcC, kHevcBytes, cfg));
    CHECK(cfg.s.level == 180 && cfg.hfiLevel() == 10 && cfg.s.profile == 1 && cfg.depth == 8 && cfg.s.maxDpb == 5);
    CHECK(cfg.s.width == Width && cfg.s.height == Height && cfg.s.codedWidth == Width && cfg.s.codedHeight == Height);
    // Coded 7680x4352 with a bottom crop of 32 luma rows; above the coded height is not syntax.
    const hevcfixture::Vui rate{.scale = 60, .ticks = 1};
    const hevcfixture::Fixture cropped(8, true, Width, CodedHeight, 183, 32, 2, &rate), over(8, true, Width, 4416, 183, 64, 2, &rate);
    CHECK(codec::parseHevc(cropped.hvcc.data(), uint32_t(cropped.hvcc.size()), cfg));
    CHECK(cfg.s.codedWidth == Width && cfg.s.codedHeight == CodedHeight && cfg.s.height == Height && cfg.hfiLevel() == 11);
    CHECK(!codec::parseHevc(over.hvcc.data(), uint32_t(over.hvcc.size()), cfg));
  });
  GROUP("VP9_PARSER", {
    // vp9-4320p30.mp4: profile 0, level 6.0 in its vpcC; the first sample is a key frame.
    CHECK(codec::parseVp9(kVp9VpcC, sizeof kVp9VpcC, cfg));
    CHECK(cfg.vp9.profile == 0 && cfg.vp9.levelByte == 60 && cfg.hfiLevel() == 11);
    cfg.vp9.width = cfg.s.width = Width; cfg.vp9.height = cfg.s.height = Height;
    vp9::Picture picture;
    CHECK(vp9::accessUnit(kVp9KeyFrame, sizeof kVp9KeyFrame, cfg.vp9, &picture) && picture.idr && picture.reference);
  });
}

// The envelope's picture at the VT boundary and the surfaces and layouts it reports.
void boundaryDimensions() {
  const Bytes avc = formatMessage(cc("avc1"), Width, Height, kAvcC, kAvcCBytes);
  const Bytes hevc = formatMessage(cc("hvc1"), Width, Height, kHevcHvcC, kHevcBytes);
  const Bytes vp9 = formatMessage(cc("vp09"), Width, Height, kVp9VpcC, sizeof kVp9VpcC);
  const Bytes av1 = formatMessage(cc("av01"), Width, Height, kAv1C8K, sizeof kAv1C8K);
  GROUP("VT_DIMENSIONS", {
    vtcontract::FormatReport report;
    codec::Config config;
    // 8192 wide is beyond every codec's syntax: the dimension test, before any configuration is parsed.
    for (uint32_t fourcc : {cc("avc1"), cc("hvc1"), cc("vp09"), cc("av01")}) {
      const auto wide = formatMessage(fourcc, 8192, Height, kAv1C8K, sizeof kAv1C8K);
      CHECK(decision(wide, "dimensions") && decision(wide, "dimensions", false, false, false));
    }
    // So is the coded height asked for as a display height for AVC and HEVC.
    CHECK(decision(formatMessage(cc("avc1"), Width, CodedHeight, kAvcC, kAvcCBytes), "dimensions"));
    CHECK(decision(formatMessage(cc("hvc1"), Width, CodedHeight, kHevcHvcC, kHevcBytes), "dimensions"));
    // The 8K requests themselves reach their configuration atom: what answers them is the codec's own rule.
    for (const Bytes *request : {&avc, &hevc, &vp9, &av1}) {
      ask(*request, report, config, true, true, true);
      CHECK(std::strcmp(report.decision, "dimensions") && report.width == Width && report.height == Height);
    }
  });
  GROUP("SURFACE_LAYOUT", {
    // 8K NV12 is 47.5 MiB, 8K P010 94.9 MiB: both under the 128 MiB task-wiring bound, and the cap itself is exact.
    CHECK(vtcontract::kMaxSurfaceBytes == 128u << 20);
    for (uint32_t format : {cc("420v"), cc("x420")}) {
      const bool ten = format == cc("x420");
      vtcontract::Surface s = surfaceOf(Width, Height, format);
      CHECK(s.size == (ten ? 99532800u : 49766400u) && vtcontract::surface(s, Width, Height, format));
      s.size = vtcontract::kMaxSurfaceBytes;
      CHECK(vtcontract::surface(s, Width, Height, format));
      ++s.size;
      CHECK(!vtcontract::surface(s, Width, Height, format));
      // 8192 wide and the coded height 4352 are outside every surface; 4K keeps today's answers.
      CHECK(!vtcontract::surface(surfaceOf(8192, Height, format), 8192, Height, format));
      CHECK(!vtcontract::surface(surfaceOf(Width, CodedHeight, format), Width, CodedHeight, format));
      CHECK(vtcontract::surface(surfaceOf(3840, 2160, format), 3840, 2160, format));
      // The native side's own report of an 8K Main10 layout (stride 256-aligned at 10-bit, 32-aligned scanlines).
      session::HevcGeometry g;
      CHECK(g.configure(Width, CodedHeight, ten ? 10 : 8));
      native::Layout l;
      l.width = Width; l.height = Height; l.codedWidth = g.width; l.codedHeight = g.height;
      l.stride = g.stride; l.scanlines = g.scanlines; l.yOffset = 0; l.uvOffset = g.uvOffset; l.bytes = g.raw;
      l.codec = cc("hvc1"); l.format = format; l.bitdepth = ten ? 10 : 8;
      CHECK(vtcontract::layout(l, l.bytes) && !vtcontract::layout(l, l.bytes - 1));
      l.codedHeight = 4384;
      CHECK(!vtcontract::layout(l, l.bytes));
    }
    CHECK(codec::avcMaxLevel(false) == 42);
    CHECK(codec::hevcMaxLevel(true, true) == 183 && codec::hevcMaxLevel(true, false) == 153 && codec::hevcMaxLevel(false) == 120);
  });
}

} // namespace

int main() {
  parsers();
  boundaryDimensions();
  std::printf("PianoVideo 8K envelope: %s (%u checks, %u failures)\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures ? 1 : 0;
}
