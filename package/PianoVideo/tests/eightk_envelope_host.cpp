// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The 8K (7680x4320, coded 4352) envelope: the four codecs at the VT boundary, the AVC/HEVC parsers on the byte-exact
// configuration records of the 8K clips (EightKFixture.h), the level-6 rows, the core MBPS budget, the 8K surfaces and
// layouts, and the av1C record with its configOBUs tail (a sequence header carrying timing info and the decoder model
// among them, written bit by bit).
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include eightk_envelope_host.cpp -o /tmp/eightk && /tmp/eightk
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "PianoVideoVTContract.h"
#include "VideoArena.h"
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
    for (auto s : {avcfixture::Stream(8208, Height, 61, 1, 1, 66), avcfixture::Stream(Width, Height, 61, 1, 1, 66, 4368),
                   avcfixture::Stream(Width, 4354, 61, 1, 1, 66)})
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
    // Reject a dimension beyond the hardware limit before parsing the configuration.
    for (uint32_t fourcc : {cc("avc1"), cc("hvc1"), cc("vp09"), cc("av01")}) {
      const auto wide = formatMessage(fourcc, 8194, Height, kAv1C8K, sizeof kAv1C8K);
      CHECK(decision(wide, "dimensions") && decision(wide, "dimensions", false, false, false));
    }
    CHECK(decision(formatMessage(cc("avc1"), Width, CodedHeight + 2, kAvcC, kAvcCBytes), "dimensions"));
    CHECK(decision(formatMessage(cc("hvc1"), Width, CodedHeight + 2, kHevcHvcC, kHevcBytes), "dimensions"));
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
      CHECK(vtcontract::surface(surfaceOf(8192, CodedHeight, format), 8192, CodedHeight, format));
      CHECK(!vtcontract::surface(surfaceOf(8194, CodedHeight, format), 8194, CodedHeight, format));
      CHECK(!vtcontract::surface(surfaceOf(8192, CodedHeight + 2, format), 8192, CodedHeight + 2, format));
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
    CHECK(codec::hevcMaxLevel(true, true) == 186 && codec::hevcMaxLevel(true, false) == 153 && codec::hevcMaxLevel(false) == 120);
  });
}

// The 8K streams admitted at the VT boundary, and the level rows that admit them.
void boundaryAdmit() {
  const Bytes avc = formatMessage(cc("avc1"), Width, Height, kAvcC, kAvcCBytes);
  const Bytes hevc = formatMessage(cc("hvc1"), Width, Height, kHevcHvcC, kHevcBytes);
  const Bytes vp9 = formatMessage(cc("vp09"), Width, Height, kVp9VpcC, sizeof kVp9VpcC);
  GROUP("VT_ADMIT", {
    vtcontract::FormatReport report;
    codec::Config config;
    // 8K AVC 6.1, HEVC 6.0 (the L61 switch on) and VP9 6.0 are admitted with their wide envelopes and declined without.
    CHECK(ask(avc, report, config, false, true, false) && !std::strcmp(report.decision, "accept"));
    CHECK(report.admission == codec::Admission::Wide && codec::nativeAdmitted(config, true) && config.s.level == 61);
    CHECK(decision(avc, "avc-native-envelope", false, false, false));
    CHECK(ask(hevc, report, config, true, false, true) && !std::strcmp(report.decision, "accept") && config.hevcHighLevel);
    CHECK(decision(hevc, "level-high", true, false, false) && decision(hevc, "hevc-native-envelope", false, false, true));
    CHECK(ask(vp9, report, config, true, false, false) && !std::strcmp(report.decision, "accept") && config.s.level == 11);
    CHECK(decision(vp9, "vp9-native-envelope", false, false, false));
    // VP9 carries its display dimensions in the image description.
    CHECK(decision(formatMessage(cc("vp09"), Width, CodedHeight, kVp9VpcC, sizeof kVp9VpcC), "accept"));
  });
  GROUP("ADVERTISED", {
    // What VT is told (VTMaxDecodeLevel / VTMaxPlaybackLevel, the level times ten; the wire pins are vt_contract_host and
    // vt_cancel_host) is the admission table's own ceiling, one constant for both: AVC 6.2, HEVC keeps its two levels.
    CHECK(codec::avcMaxLevel(true) == 62 && codec::avcMaxLevel(false) == 42);
    CHECK(codec::avcMaxLevel(true) == session::kWideAvcLevel && codec::avcMaxLevel(false) == session::kAvcLevel);
    // The highest level row the admission table admits is the advertised one, and the table has no row above it.
    uint32_t top = 0;
    for (uint32_t level = 255; level && !top; --level) if (codec::avcMaxFs(level) || codec::avcMaxDpbMbs(level)) top = level;
    CHECK(top == codec::avcMaxLevel(true));
    CHECK(codec::avcMaxFs(top) == 139264 && codec::avcMaxDpbMbs(top) == 696320);
    CHECK(!codec::avcMaxFs(top + 1) && !codec::avcMaxDpbMbs(top + 1));
    // A stream at the advertised level is admitted through dsta; one above it is not even AVC syntax (avc::kEightK).
    const avcfixture::Stream atTop(Width, Height, 62, 1, 1, 66, 0, 60, 1), over(Width, Height, 63, 1, 1, 66, 0, 60, 1);
    codec::Config cfg;
    CHECK(codec::parseAvc(atTop.avcc.data(), uint32_t(atTop.avcc.size()), cfg, true) && cfg.s.level == top);
    CHECK(codec::avcWide(cfg.s) && codec::nativeAdmitted(cfg, true));
    CHECK(decision(formatMessage(cc("avc1"), Width, Height, atTop.avcc.data(), uint32_t(atTop.avcc.size())), "accept"));
    CHECK(!codec::parseAvc(over.avcc.data(), uint32_t(over.avcc.size()), cfg, true));
    // The 8K clip is level 6.1: not above what VT is told, so it reaches this driver, and its SPS is admitted.
    codec::Config clip;
    CHECK(codec::parseAvc(kAvcC, kAvcCBytes, clip, true) && clip.s.level == 61);
    CHECK(clip.s.level <= codec::avcMaxLevel(true) && codec::nativeAdmitted(clip, true));
  });
}

void levels() {
  const hevcfixture::Vui rate60{.scale = 60, .ticks = 1}, rate30{.scale = 30, .ticks = 1};
  GROUP("AVC_LEVELS", {
    // H.264 Table A-1: levels 6.0, 6.1 and 6.2 share MaxFS 139,264 macroblocks and MaxDpbMbs 696,320.
    for (uint32_t level : {60u, 61u, 62u}) CHECK(codec::avcMaxFs(level) == 139264 && codec::avcMaxDpbMbs(level) == 696320);
    CHECK(codec::avcMaxFs(52) == 36864 && codec::avcMaxDpbMbs(52) == 184320 && !codec::avcMaxFs(63));
    codec::Config eightK, cfg;
    CHECK(codec::parseAvc(kAvcC, kAvcCBytes, eightK, true) && codec::avcLevelDpb(eightK.s) == 5 && codec::avcWide(eightK.s));
    // 8K60 reaches the shared core MBPS budget exactly.
    const avcfixture::Stream k30(Width, Height, 61, 1, 1, 66, 0, 60, 1), k60(Width, Height, 61, 1, 1, 66, 0, 120, 1);
    CHECK(codec::parseAvc(k30.avcc.data(), uint32_t(k30.avcc.size()), cfg, true) && codec::nativeAdmitted(cfg, true));
    CHECK(codec::parseAvc(k60.avcc.data(), uint32_t(k60.avcc.size()), cfg, true) && codec::nativeAdmitted(cfg, true));
    CHECK(decision(formatMessage(cc("avc1"), Width, Height, k30.avcc.data(), uint32_t(k30.avcc.size())), "accept"));
    CHECK(decision(formatMessage(cc("avc1"), Width, Height, k60.avcc.data(), uint32_t(k60.avcc.size())), "accept"));
    // A level whose MaxFS cannot hold an 8K picture is declined by the level rule, not as bad syntax.
    const avcfixture::Stream l52(Width, Height, 52, 1, 1, 66);
    CHECK(decision(formatMessage(cc("avc1"), Width, Height, l52.avcc.data(), uint32_t(l52.avcc.size())), "avc-native-envelope"));
  });
  GROUP("HEVC_LEVELS", {
    // H.265 Annex A Table A.1, the rows for HFI levels 9-11 (5.2, 6.0, 6.1). 5.2 cannot hold an 8K picture;
    // 6.0 and 6.1 hold it with a DPB of 6.
    codec::Config cfg;
    for (unsigned level : {180u, 183u}) {
      const hevcfixture::Fixture f(8, true, Width, Height, level, 0, 2, &rate60);
      CHECK(codec::parseHevc(f.hvcc.data(), uint32_t(f.hvcc.size()), cfg) && codec::hevcPicture(cfg));
      CHECK(codec::sessionMbps(cfg) == codec::kCoreMbps);
      CHECK(decision(formatMessage(cc("hvc1"), Width, Height, f.hvcc.data(), uint32_t(f.hvcc.size())), "accept"));
    }
    const hevcfixture::Fixture l52(8, true, Width, Height, 156, 0, 2, &rate60), dpb8(8, true, Width, Height, 180, 0, 2, &rate60, nullptr, 0, false, 8);
    CHECK(codec::parseHevc(l52.hvcc.data(), uint32_t(l52.hvcc.size()), cfg) && !codec::hevcPicture(cfg));
    CHECK(decision(formatMessage(cc("hvc1"), Width, Height, l52.hvcc.data(), uint32_t(l52.hvcc.size())), "level-workload"));
    CHECK(decision(formatMessage(cc("hvc1"), Width, Height, dpb8.hvcc.data(), uint32_t(dpb8.hvcc.size())), "level-workload"));
    // Level 6.1 can describe seven retained UHD pictures within the native capacity.
    const hevcfixture::Fixture dpb7(10, true, 3840, 2160, 183, 0, 2, &rate60, nullptr, 0, false, 7);
    CHECK(decision(formatMessage(cc("hvc1"), 3840, 2160, dpb7.hvcc.data(), uint32_t(dpb7.hvcc.size())), "accept"));
  });
  GROUP("VP9_LEVELS", {
    // The VP9 level table (WebM Project, VP9 Levels): 5.2 and 6 share the 1,176,502,272 luma samples/s;
    // level 6 holds 35,651,584 luma samples a picture. Rate comes from the shared core budget.
    CHECK(vp9::kMaxLevelByte == 60);
    uint8_t v52[12], v61[12], unspecified[12];
    std::memcpy(v52, kVp9VpcC, 12); v52[5] = 52;
    std::memcpy(v61, kVp9VpcC, 12); v61[5] = 61;
    std::memcpy(unspecified, kVp9VpcC, 12); unspecified[5] = 0;
    codec::Config cfg;
    CHECK(codec::parseVp9(v52, 12, cfg) && cfg.hfiLevel() == 10);
    CHECK(codec::vp9MaxSamples(cfg.vp9) == 8912896);
    CHECK(codec::parseVp9(kVp9VpcC, 12, cfg) && cfg.hfiLevel() == 11);
    CHECK(codec::vp9MaxSamples(cfg.vp9) == 35651584);
    // An unspecified or placeholder level above 4096 wide is admitted against the 6.0 row and sends level 11;
    // at 4K and below it still configures the tested 5.1 envelope (the dimensions come from the ImageDescription).
    CHECK(codec::parseVp9(unspecified, 12, cfg));
    cfg.vp9.width = Width; cfg.vp9.height = Height;
    CHECK(cfg.hfiLevel() == 11 && cfg.vp9.hfiLevel() == 11 && codec::vp9MaxSamples(cfg.vp9) == 35651584);
    cfg.vp9.width = 4096; cfg.vp9.height = 2160;
    CHECK(cfg.vp9.hfiLevel() == 9 && codec::vp9MaxSamples(cfg.vp9) == 8912896);
    cfg.vp9.width = 8192;
    CHECK(cfg.vp9.hfiLevel() == 11);
    CHECK(decision(formatMessage(cc("vp09"), Width, Height, unspecified, 12), "accept"));
    CHECK(decision(formatMessage(cc("vp09"), Width, Height, v52, 12), "level-workload"));   // 5.2 cannot hold an 8K picture
    CHECK(decision(formatMessage(cc("vp09"), Width, Height, v61, 12), "accept"));       // the firmware level is clamped to 6.0
    // The HFI level holds the picture and 8K60 fits the shared core budget.
    codec::Rate sixty, thirty;
    CHECK(sixty.add(60, 1, "test") && thirty.add(30, 1, "test"));
    CHECK(codec::parseVp9(kVp9VpcC, 12, cfg));
    cfg.vp9.width = Width; cfg.vp9.height = Height;
    CHECK(codec::allowed(codec::vp9Admission(cfg.vp9, true, thirty)));
    CHECK(codec::vp9Admission(cfg.vp9, true, sixty) == codec::Admission::Wide);
  });
  GROUP("CORE_BUDGET", {
    // piano_video_native_prepare sums every session's frame macroblocks and rate share against 278,528 and 7,776,000.
    const auto fits = [](std::initializer_list<const codec::Config *> sessions) {
      uint64_t mbpf = 0, mbps = 0;
      for (const auto *c : sessions) { mbpf += codec::sessionMbpf(*c); mbps += codec::sessionMbps(*c); }
      return mbpf <= codec::kCoreMbpf && mbps <= codec::kCoreMbps;
    };
    const hevcfixture::Fixture f60(8, true, Width, Height, 183, 0, 2, &rate60), f30(8, true, Width, Height, 180, 0, 2, &rate30);
    const hevcfixture::Fixture fUhd(8, true, 3840, 2160, 153, 0, 2, &rate60), fAerial(8, true, 3840, 2176, 150, 16, 2, &rate30);
    codec::Config k60, k30, uhd60, aerial;
    CHECK(codec::parseHevc(f60.hvcc.data(), uint32_t(f60.hvcc.size()), k60) && k60.s.level == 183);
    CHECK(codec::parseHevc(f30.hvcc.data(), uint32_t(f30.hvcc.size()), k30) && codec::parseHevc(fUhd.hvcc.data(), uint32_t(fUhd.hvcc.size()), uhd60));
    k60.hevcHighLevel = k30.hevcHighLevel = true;   // what the VT boundary sets for a stream above 5.1
    CHECK(codec::parseHevc(fAerial.hvcc.data(), uint32_t(fAerial.hvcc.size()), aerial));
    CHECK(codec::sessionMbpf(k60) == 129600 && codec::sessionMbps(k60) == 7776000 && codec::sessionMbps(k30) == 3888000);
    CHECK(codec::sessionMbps(uhd60) == 1944000 && codec::sessionMbps(aerial) == 972000);
    CHECK(codec::nativeAdmitted(k60, true) && codec::nativeAdmitted(k30, true) && codec::nativeAdmitted(uhd60, true));
    // Use the production allocator and four-input layout at both 8K sizes.
    for (const auto &[w, h] : {std::pair{Width, CodedHeight}, std::pair{8192u, 4352u}}) {
      session::Layout layout;
      layout.decoderInputs = stream::Inputs;
      session::ArenaIova iova;
      CHECK(layout.initHevc(w, h, 10) && layout.find(session::Bitstream, 3));
      CHECK(!iova.placeLayout(layout));
      CHECK(layout.splitBanks(true) && iova.placeLayout(layout));
      CHECK(iova.pixelUsedMib() > 1532 && layout.backedBytes() < layout.arenaBytes());
      CHECK(iova.releaseLayout(layout) && !iova.pixelUsedMib() && !iova.usedMib(false));
    }
    const hevcfixture::Fixture f10(10, true, Width, Height, 183, 0, 2, &rate60);
    codec::Config k10;
    CHECK(codec::parseHevc(f10.hvcc.data(), uint32_t(f10.hvcc.size()), k10) && k10.depth == 10);
    k10.hevcHighLevel = true;
    CHECK(codec::nativeAdmitted(k10, true) && codec::sessionMbps(k10) == codec::kCoreMbps);
    const hevcfixture::Vui rate55{.scale = 55, .ticks = 1}, rate56{.scale = 56, .ticks = 1};
    for (const auto *rate : {&rate55, &rate56}) {
      const hevcfixture::Fixture coded(10, true, 8192, 4352, 183, 0, 2, rate);
      codec::Config config;
      CHECK(codec::parseHevc(coded.hvcc.data(), uint32_t(coded.hvcc.size()), config));
      config.hevcHighLevel = true;
      CHECK(codec::sessionMbpf(config) == 139264);
      CHECK(codec::nativeAdmitted(config, true) == (rate == &rate55));
    }
    CHECK(fits({&k60}) && !fits({&k60, &uhd60}));   // 8K60 takes the whole budget: any co-session is refused
    CHECK(fits({&k30, &aerial}));                   // 8K30 takes half of it
    CHECK(!fits({&k60, &k30}) && fits({&k30, &k30}) && fits({&k30, &aerial, &aerial}));
  });
}

// A sequence-header bit writer (MSB first) for the av1C records below: bytes() appends the trailing one bit and the
// zero padding; text keeps the bits written, to compare against a literal and to splice into a real header.
struct Bits {
  std::vector<uint8_t> out;
  std::string text;
  unsigned used = 0;                      // bits written to the last byte
  void bit(unsigned value) {
    if (!used) out.push_back(0);
    out.back() = uint8_t(out.back() | ((value & 1) << (7 - used)));
    used = (used + 1) & 7;
    text.push_back((value & 1) ? '1' : '0');
  }
  void f(unsigned count, uint32_t value) { for (unsigned i = count; i--;) bit(value >> i); }
  // AV1 4.10.3 uvlc(): leadingZeros zeros, stop bit 1, then leadingZeros value bits (none when leadingZeros == 32).
  void uvlc(uint32_t value) {
    uint64_t x = uint64_t(value) + 1;
    unsigned zeros = 0;
    while (x >> 1) { ++zeros; x >>= 1; }
    f(zeros, 0); bit(1);
    if (zeros && zeros < 32) f(zeros, uint32_t((uint64_t(value) + 1) - (uint64_t(1) << zeros)));
  }
  void copy(const Bits &from, size_t at, size_t count) {
    for (size_t i = at; i < at + count; ++i) bit(from.text[i] == '1');
  }
  void align() { while (used) bit(0); }   // zero padding up to the byte
  std::vector<uint8_t> bytes() { bit(1); align(); return out; }   // the trailing one bit, then the padding
};
inline Bits bitsOf(const uint8_t *p, uint32_t n) {
  Bits b;
  for (uint32_t i = 0; i < n; ++i) b.f(8, p[i]);
  return b;
}
// Which optional parts a written sequence header carries: reduced_still_picture_header, timing_info() with its
// equal_picture_interval and num_ticks_per_picture_minus_1 (AV1 5.5.3), decoder_model_info() (5.5.4, 47 bits),
// operating_parameters_info() (5.5.5), operating points 0..ops, screen-content tools (f(1) when forced, 5.5.1),
// and bit depth (high_bitdepth).
struct Model {
  bool reduced = false, timing = true, equal = true, model = true, forThisOp = true;
  bool chooseSc = false, forceSc = true, chooseImv = false, forceImv = true;
  bool high = false;
  uint32_t offset = 1;                    // num_ticks_per_picture_minus_1 (uvlc)
  uint32_t ops = 0;                       // operating_points_cnt_minus_1 (0..31)
  uint32_t opLevel = 8;                   // seq_level_idx[1..ops]
};
// timing_info() (5.5.3), then decoder_model_info_present_flag and decoder_model_info() (5.5.4, 47 bits:
// 32-bit buffer delays, a 1000-tick decoding clock, 32-bit removal and presentation times).
inline void timingInfo(Bits &b, const Model &m) {
  if (!m.timing) return;
  b.f(32, 1); b.f(32, 60);                // num_units_in_display_tick, time_scale
  b.f(1, m.equal);                        // equal_picture_interval
  if (m.equal) b.uvlc(m.offset);          // num_ticks_per_picture_minus_1
  b.f(1, m.model);                        // decoder_model_info_present_flag
  if (!m.model) return;
  b.f(5, 31);                             // buffer_delay_length_minus_1: the buffer delays take 32 bits
  b.f(32, 1000);                          // num_units_in_decoding_tick
  b.f(5, 31); b.f(5, 31);                 // buffer_removal_time_length_minus_1, frame_presentation_time_length_minus_1
}
// decoder_model_present_for_this_op[i] and, when set, operating_parameters_info(i) (5.5.5).
inline void operatingParameters(Bits &b, const Model &m) {
  b.f(1, m.forThisOp);
  if (!m.forThisOp) return;
  b.f(32, 0xdeadbeef); b.f(32, 0x01234567);   // decoder_buffer_delay, encoder_buffer_delay
  b.f(1, 1);                              // low_delay_mode_flag
}
// A whole sequence_header_obu() (AV1 5.5.1-5.5.5) for a Main 8/10-bit stream of the given level: 1920x1080 declared
// on 16-bit fields, color described, film grain allowed; Model picks the optional parts.
inline Bits sequenceHeader(const Model &m, uint32_t level) {
  Bits b;
  b.f(3, 0); b.f(1, m.reduced ? 1 : 0); b.f(1, m.reduced);   // seq_profile, still_picture, reduced_still_picture_header
  if (m.reduced) {
    b.f(5, level);                        // seq_level_idx[0]
  } else {
    b.f(1, m.timing);                     // timing_info_present_flag
    timingInfo(b, m);
    b.f(1, 1);                            // initial_display_delay_present_flag
    b.f(5, m.ops);                        // operating_points_cnt_minus_1
    for (uint32_t i = 0; i <= m.ops; ++i) {
      const uint32_t opLvl = i ? m.opLevel : level;
      b.f(12, 0);                         // operating_point_idc[i]
      b.f(5, opLvl);                      // seq_level_idx[i]
      if (opLvl > 7) b.f(1, 0);           // seq_tier[i], present above seq_level_idx 7
      if (m.timing && m.model) operatingParameters(b, m);
      b.f(1, 1); b.f(4, 3);               // initial_display_delay_present_for_this_op[i], _minus_1[i]
    }
  }
  b.f(4, 15); b.f(4, 15);                 // frame_width_bits_minus_1, frame_height_bits_minus_1
  b.f(16, 1919); b.f(16, 1079);           // max_frame_width_minus_1, max_frame_height_minus_1
  if (!m.reduced) b.f(1, 0);              // frame_id_numbers_present_flag
  b.f(3, 7);                              // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
  if (!m.reduced) {
    b.f(4, 15);                           // enable_interintra_compound, enable_masked_compound, enable_warped_motion, enable_dual_filter
    b.f(1, 1); b.f(2, 3);                 // enable_order_hint, then enable_jnt_comp and enable_ref_frame_mvs
    b.f(1, m.chooseSc);                   // seq_choose_screen_content_tools
    if (!m.chooseSc) b.f(1, m.forceSc);   // seq_force_screen_content_tools: f(1) (AV1 5.5.1)
    if (m.chooseSc || m.forceSc) {
      b.f(1, m.chooseImv);                // seq_choose_integer_mv
      if (!m.chooseImv) b.f(1, m.forceImv);   // seq_force_integer_mv
    }
    b.f(3, 7);                            // order_hint_bits_minus_1
  }
  b.f(3, 3);                              // enable_superres, enable_cdef, enable_restoration
  b.f(1, m.high); b.f(1, 0);              // color_config(): high_bitdepth, mono_chrome
  b.f(1, 1); b.f(8, 1); b.f(8, 13); b.f(8, 6);   // color_description_present_flag: primaries, transfer, matrix
  b.f(1, 1); b.f(2, 0); b.f(1, 0);        // color_range, chroma_sample_position, separate_uv_delta_q
  b.f(1, 1);                              // film_grain_params_present
  b.bytes();
  return b;
}
// The av1C for a sequence header payload: the record's four bytes (Main 8/10-bit 4:2:0), then the OBU and its leb128 size.
inline std::vector<uint8_t> av1RecordOf(uint32_t level, const std::vector<uint8_t> &payload, uint8_t byte2 = 0x0c) {
  std::vector<uint8_t> r = {0x81, uint8_t(level), byte2, 0x00, 0x0a};
  uint32_t size = uint32_t(payload.size());
  for (; size >= 128; size >>= 7) r.push_back(uint8_t((size & 0x7f) | 0x80));
  r.push_back(uint8_t(size));
  r.insert(r.end(), payload.begin(), payload.end());
  return r;
}
// sequenceHeader(Model{}, 8) from seq_profile to the operating point's initial display delay: 217 bits set down by
// hand in the specification's order (AV1 5.5.1, 5.5.3-5.5.5; 8-bit groups are hex), so the writer - and so the parse -
// is checked against the text and not against itself.
const char *const kDecoderModelBits =
    "000" "0" "0"                                  // seq_profile 0, still_picture 0, reduced_still_picture_header 0
    "1"                                            // timing_info_present_flag
    "00000000" "00000000" "00000000" "00000001"    // num_units_in_display_tick 1
    "00000000" "00000000" "00000000" "00111100"    // time_scale 60
    "1" "0" "1" "0"                                // equal_picture_interval 1; uvlc(1): zero, stop, value 0
    "1"                                            // decoder_model_info_present_flag
    "11111"                                        // buffer_delay_length_minus_1 31
    "00000000" "00000000" "00000011" "11101000"    // num_units_in_decoding_tick 1000
    "11111" "11111"                                // buffer_removal_time_length_minus_1, frame_presentation_time_length_minus_1
    "1"                                            // initial_display_delay_present_flag
    "00000"                                        // operating_points_cnt_minus_1
    "00000000" "0000"                              // operating_point_idc[0]
    "01000" "0"                                    // seq_level_idx[0] 8, seq_tier[0]
    "1"                                            // decoder_model_present_for_this_op[0]
    "11011110" "10101101" "10111110" "11101111"    // decoder_buffer_delay 0xdeadbeef
    "00000001" "00100011" "01000101" "01100111"    // encoder_buffer_delay 0x01234567
    "1"                                            // low_delay_mode_flag
    "1" "0011";                                    // initial_display_delay_present_for_this_op[0], _minus_1[0] 3
// AV1: the parser, then the av1C itself - the four header bytes plus the configOBUs every real MP4 carries (a
// SEQUENCE_HEADER OBU, with or without a temporal delimiter or a metadata OBU). The record's profile, seq_level_idx and
// bit depth must agree with that sequence header; frame/tile data and malformed OBUs in the tail are refused.
void av1Record() {
  using Record = std::vector<uint8_t>;
  const auto record = [](const uint8_t *bytes, uint32_t n) { return Record(bytes, bytes + n); };
  const auto tail = [](const Record &r) { return Record(r.begin() + 4, r.end()); };
  const auto parses = [](const Record &r) { codec::Config c; return codec::parseAv1(r.data(), uint32_t(r.size()), c); };
  GROUP("AV1_PARSER", {
    codec::Config cfg;
    // av1-4320p30.mp4: Main 8-bit, seq_level_idx 16 (6.0), a 19-byte av1C carrying its sequence header.
    CHECK(codec::parseAv1(kAv1C8K, sizeof kAv1C8K, cfg));
    CHECK(cfg.av1.profile == 0 && cfg.av1.level == 16 && cfg.av1.bitDepth == 8 && cfg.hfiLevel() == 16);
  });
  GROUP("AV1C_RECORD", {
    codec::Config cfg;
    // The 1080p 8-bit and 10-bit records (18 bytes) are both admitted; twelve_bit stays refused.
    CHECK(codec::parseAv1(kAv1C1080, sizeof kAv1C1080, cfg) && cfg.av1.level == 8 && cfg.av1.bitDepth == 8 && cfg.pixelFormat() == cc("420v"));
    CHECK(codec::parseAv1(kAv1C1080Ten, sizeof kAv1C1080Ten, cfg) && cfg.av1.level == 8 && cfg.av1.bitDepth == 10 &&
          cfg.depth == 10 && cfg.av1.pixelFormat() == cc("x420") && cfg.pixelFormat() == cc("x420"));
    // The four header bytes alone stay admitted, and the 18-byte records start 1080p sessions (8-bit NV12 and 10-bit P010).
    CHECK(codec::parseAv1(kAv1C1080, 4, cfg) && cfg.av1.level == 8 && codec::parseAv1(kAv1C8K, 4, cfg) && cfg.av1.level == 16);
    CHECK(decision(formatMessage(cc("av01"), 1920, 1080, kAv1C1080, sizeof kAv1C1080), "accept", false, false, false));
    CHECK(decision(formatMessage(cc("av01"), 1920, 1080, kAv1C1080Ten, sizeof kAv1C1080Ten), "accept", false, false, false));
    Record twelve = record(kAv1C1080Ten, sizeof kAv1C1080Ten);
    twelve[2] = 0x6c;
    CHECK(!parses(twelve) && decision(formatMessage(cc("av01"), 1920, 1080, twelve.data(), uint32_t(twelve.size())), "av1C-configuration", false, false, false));
    // A record whose header disagrees with its sequence header: bit depth (both ways), profile, seq_level_idx, monochrome.
    Record lie = record(kAv1C1080Ten, sizeof kAv1C1080Ten);
    lie[2] = 0x0c;
    CHECK(!parses(lie));
    lie = record(kAv1C1080, sizeof kAv1C1080);
    lie[2] = 0x4c;
    CHECK(!parses(lie));
    lie = record(kAv1C1080, sizeof kAv1C1080); lie[6] |= 0x20;
    CHECK(!parses(lie));
    lie = record(kAv1C1080, sizeof kAv1C1080); lie[9] |= 0x08;   // seq_level_idx 9 against the record's 8
    CHECK(!parses(lie));
    lie = record(kAv1C1080, sizeof kAv1C1080); lie[16] |= 0x04;  // a monochrome sequence header
    CHECK(!parses(lie));
    // A temporal delimiter and a metadata OBU may accompany the sequence header or appear alone in configOBUs
    // (AV1-ISOBMFF 2.3.3: zero or more OBUs, zero or one sequence header); tile data alone, an empty sequence header,
    // or a truncated metadata OBU stay refused.
    Record withTd = record(kAv1C1080, 4), withMeta = record(kAv1C1080, 4), meta = record(kAv1C1080, 4);
    Record tileOnly = record(kAv1C1080, 4), emptySeq = record(kAv1C1080, 4), shortMeta = record(kAv1C1080, 4);
    const Record seq = tail(record(kAv1C1080, sizeof kAv1C1080));
    const uint8_t td[] = {0x12, 0x00}, metadata[] = {0x2a, 0x01, 0x00}, frame[] = {0x32, 0x02, 0x00, 0x00};
    const uint8_t tile[] = {0x22, 0x01, 0x00}, noSeqBody[] = {0x0a, 0x00}, truncMeta[] = {0x2a, 0x02, 0x00};
    withTd.insert(withTd.end(), std::begin(td), std::end(td)); withTd.insert(withTd.end(), seq.begin(), seq.end());
    withMeta.insert(withMeta.end(), seq.begin(), seq.end()); withMeta.insert(withMeta.end(), std::begin(metadata), std::end(metadata));
    meta.insert(meta.end(), std::begin(metadata), std::end(metadata));
    tileOnly.insert(tileOnly.end(), std::begin(tile), std::end(tile));
    emptySeq.insert(emptySeq.end(), std::begin(noSeqBody), std::end(noSeqBody));
    shortMeta.insert(shortMeta.end(), std::begin(truncMeta), std::end(truncMeta));
    CHECK(parses(withTd) && parses(withMeta) && parses(meta));
    CHECK(!parses(tileOnly) && !parses(emptySeq) && !parses(shortMeta));
    // obu_reserved_1bit is ignored by a decoder (AV1 6.2.2). Frame data, a trailing garbage byte, a dirty padding bit,
    // a short or oversize leb128 size, a shifted sizeless header, the forbidden OBU bit, a truncated extension header,
    // and an unsized reserved tail byte: all refused.
    Record reservedBit = record(kAv1C1080, sizeof kAv1C1080); reservedBit[4] = 0x0b;
    CHECK(parses(reservedBit));                            // obu_reserved_1bit ignored (AV1 6.2.2)
    Record bad = record(kAv1C1080, sizeof kAv1C1080);
    bad.insert(bad.end(), std::begin(frame), std::end(frame));
    CHECK(!parses(bad));                                   // frame data
    bad = record(kAv1C1080, sizeof kAv1C1080); bad.push_back(0);
    CHECK(!parses(bad));                                   // a trailing byte
    bad = record(kAv1C1080, sizeof kAv1C1080); bad[17] |= 0x04;
    CHECK(!parses(bad));                                   // a dirty padding bit
    bad = record(kAv1C1080, sizeof kAv1C1080); bad[5] = 4;
    CHECK(!parses(bad));                                   // obu_size short of its payload
    bad = record(kAv1C1080, sizeof kAv1C1080); bad[4] = 0x08;
    CHECK(!parses(bad));                                   // sizeless flag with the size byte still present
    bad = record(kAv1C1080, sizeof kAv1C1080); bad[4] = 0x8a;
    CHECK(!parses(bad));                                   // obu_forbidden_bit set (AV1 5.3.2)
    const uint8_t overLeb[] = {0x81, 0x08, 0x0c, 0x00, 0x0a, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00};
    CHECK(!parses(record(overLeb, sizeof overLeb)));       // oversize leb128 (> 8 bytes)
    const uint8_t truncExt[] = {0x81, 0x08, 0x0c, 0x00, 0x0e};
    CHECK(!parses(record(truncExt, sizeof truncExt)));     // extension flag set without extension byte
    const uint8_t five[] = {0x81, 0x08, 0x0c, 0x00, 0x00};
    CHECK(!parses(record(five, sizeof five)));             // unsized reserved type 0 (trailing garbage byte)
    // The 8K record through dsta: the av1C is accepted, and the layout is placed as two runs (VideoArena.h placeLayout):
    // it exceeds one IOVA range, its pixel run fits one, its span fits the window.
    const uint64_t span = session::Av1Geometry::arenaBytes(Width, CodedHeight, session::Av1Geometry::MaxN);
    session::Av1Geometry g;
    CHECK(g.configure(Width, CodedHeight, 8));
    CHECK(session::roundedArenaBytes(span) == 0 && session::roundedSpanBytes(span) != 0);
    // 8K 10-bit AV1 layout and VT layout contract: DPB covers the TP10-UBWC footprint and x420 layout passes.
    session::Av1Geometry g10;
    CHECK(g10.configure(Width, CodedHeight, 10) && g10.dpb >= g10.tp10UbwcShape(Width, CodedHeight).bytes());
    {
      native::Layout l10;
      l10.width = Width; l10.height = Height; l10.codedWidth = g10.width; l10.codedHeight = g10.height;
      l10.stride = g10.stride; l10.scanlines = g10.scanlines; l10.yOffset = 0; l10.uvOffset = g10.uvOffset;
      l10.bytes = g10.raw; l10.codec = cc("av01"); l10.bitdepth = 10; l10.format = cc("x420");
      CHECK(vtcontract::layout(l10, l10.bytes) && !vtcontract::layout(l10, l10.bytes - 1));
    }
    vtcontract::FormatReport report;
    codec::Config config;
    const auto av1 = formatMessage(cc("av01"), Width, Height, kAv1C8K, sizeof kAv1C8K);
    CHECK(ask(av1, report, config, true, false, false));
    CHECK(!std::strcmp(report.decision, "accept") && config.av1.level == 16);
  });
  GROUP("AV1C_DECODER_MODEL", {
    codec::Config cfg;
    // The writer against the literal: 217 bits from seq_profile to the operating point's display delay (AV1 5.5.1-5.5.5).
    const Bits header = sequenceHeader(Model{}, 8);
    CHECK(std::strlen(kDecoderModelBits) == 217 && header.text.compare(0, 217, kDecoderModelBits) == 0);
    CHECK(header.out.size() == 39);
    // The av1C is 45 bytes: the record, the OBU header and size, a 39-byte sequence header carrying timing info and
    // the 47-bit decoder model. Both are read in the specification's order and skipped; the config carries the
    // record's profile, level, tier and depth as for any other record.
    const Record full = av1RecordOf(8, header.out);
    CHECK(full.size() == 45 && parses(full));
    CHECK(codec::parseAv1(full.data(), uint32_t(full.size()), cfg) && cfg.av1.level == 8 && cfg.av1.profile == 0 &&
          cfg.av1.bitDepth == 8 && !cfg.av1.tier && cfg.av1.chromaSamplePosition == 0);
    // Each optional part left out, uvlc offsets (0, wide, 32-zero all-ones), screen-content tools chosen or disabled
    // (f(1) forced 0), reduced still-picture header, and levels without and with seq_tier: each is a valid header.
    for (const Model &m : {Model{.timing = false}, Model{.equal = false}, Model{.offset = 0}, Model{.offset = 1080},
                           Model{.offset = 0xffffffffu}, Model{.model = false}, Model{.forThisOp = false},
                           Model{.chooseSc = true}, Model{.chooseSc = false, .forceSc = false},
                           Model{.reduced = true}})
      CHECK(parses(av1RecordOf(8, sequenceHeader(m, 8).out)));
    CHECK(!parses(av1RecordOf(9, sequenceHeader(Model{.reduced = true}, 8).out)));
    CHECK(parses(av1RecordOf(5, sequenceHeader(Model{}, 5).out)) && parses(av1RecordOf(17, sequenceHeader(Model{}, 17).out)));
    // Full-range Main 10-bit 4:2:0 decoder-model record enters the P010 (xf20) lane; a depth lie in either direction stays refused.
    const Bits header10 = sequenceHeader(Model{.high = true}, 8);
    const Record full10 = av1RecordOf(8, header10.out, 0x4c);
    codec::Config cfg10;
    CHECK(codec::parseAv1(full10.data(), uint32_t(full10.size()), cfg10) && cfg10.av1.level == 8 &&
          cfg10.av1.bitDepth == 10 && cfg10.depth == 10 && cfg10.pixelFormat() == cc("xf20"));
    CHECK(decision(formatMessage(cc("av01"), 1920, 1080, full10.data(), uint32_t(full10.size())), "accept", false, false, false));
    CHECK(!parses(av1RecordOf(8, header10.out, 0x0c)) && !parses(av1RecordOf(8, header.out, 0x4c)));
    // The config admits 1080p, walks a key frame temporal unit, and starts a session through dsta.
    cfg.av1.width = 1920; cfg.av1.height = 1080; cfg.s.width = 1920; cfg.s.height = 1080;
    cfg.s.codedWidth = 1920; cfg.s.codedHeight = 1080;
    codec::Picture pic;
    const uint8_t keyTu[] = {0x12, 0x00, 0x0a, 0x04, 0x00, 0x01, 0x02, 0x03, 0x32, 0x03, 0x00, 0x09, 0x09};
    CHECK(codec::accessUnit(keyTu, sizeof keyTu, cfg, &pic) && pic.idr && codec::nativeAdmitted(cfg));
    CHECK(decision(formatMessage(cc("av01"), 1920, 1080, full.data(), uint32_t(full.size())), "accept", false, false, false));
    // The record's own checks, with the model present: its seq_level_idx_0 is still the sequence header's, and the
    // padding after the trailing one bit is still zero (311 bits for full: 1 padding bit; 308 bits for equal=false: 4).
    CHECK(!parses(av1RecordOf(9, header.out)));
    Record dirtyFull = full;
    dirtyFull.back() |= 1;
    CHECK(!parses(dirtyFull));
    Record dirty = av1RecordOf(8, sequenceHeader(Model{.equal = false}, 8).out);
    dirty.back() |= 1;
    CHECK(!parses(dirty));
    // Every cut of a record from its first tail byte on (the four header bytes alone are a record of their own), on
    // exact-size buffers: how many parse. None may, and nothing may be read past the cut.
    const auto cutsParsed = [](const Record &r) {
      codec::Config c;
      unsigned parsed = 0;
      for (uint32_t n = 5; n < r.size(); ++n) {
        const std::unique_ptr<uint8_t[]> cut(new uint8_t[n]);
        std::memcpy(cut.get(), r.data(), n);
        if (codec::parseAv1(cut.get(), n, c)) ++parsed;
      }
      return parsed;
    };
    CHECK(cutsParsed(full) == 0);
    // The staging clips' real sequence headers with timing info and the decoder model spliced in where the
    // specification puts them: after reduced_still_picture_header, and after seq_tier[0] the operating point's
    // decoder operands. Every other bit is the clip's own, its padding bits included.
    struct ClipSplice { const uint8_t *clip; uint32_t level; uint8_t byte2; };
    for (const ClipSplice &s : {ClipSplice{kAv1C1080, 8, 0x0c}, ClipSplice{kAv1C1080Ten, 8, 0x4c},
                                ClipSplice{kAv1C8K, 16, 0x0c}}) {
      const uint8_t *clip = s.clip;
      const uint32_t level = s.level;
      const Bits real = bitsOf(clip + 6, clip[5]);   // the clip's OBU: 0x0a, its one-byte size, the payload
      std::string idx;
      for (int i = 4; i >= 0; --i) idx.push_back((level >> i) & 1 ? '1' : '0');
      CHECK(clip[4] == 0x0a && clip[1] == level && clip[2] == s.byte2 && real.text.compare(0, 6, "000000") == 0 &&
            real.text.compare(24, 5, idx) == 0 && real.text[29] == '0');   // no timing info; seq_level_idx[0], main tier
      Bits b;
      b.copy(real, 0, 5);                  // seq_profile, still_picture, reduced_still_picture_header
      b.bit(1);                            // timing_info_present_flag: the clip wrote 0
      timingInfo(b, Model{});
      b.copy(real, 6, 24);                 // initial_display_delay_present_flag through seq_tier[0]
      operatingParameters(b, Model{});
      b.copy(real, 30, real.text.size() - 30);   // the operating point's display delay through the padding bits
      b.align();
      const Record spliced = av1RecordOf(level, b.out, s.byte2);
      CHECK(parses(spliced) && !parses(av1RecordOf(level + 1, b.out, s.byte2)) &&
            !parses(av1RecordOf(level, b.out, uint8_t(s.byte2 ^ 0x40))) && cutsParsed(spliced) == 0);
      if (level == 8)
        CHECK(decision(formatMessage(cc("av01"), 1920, 1080, spliced.data(), uint32_t(spliced.size())), "accept", false, false, false));
      else
        CHECK(decision(formatMessage(cc("av01"), Width, Height, spliced.data(), uint32_t(spliced.size())), "accept", true, false, false));
    }
    // 32 operating points (operating_points_cnt_minus_1 = 31) with decoder-model operands exceed the old 128-byte cap
    // and use a 2-byte leb128 obu_size: admitted inside kMaxConfigObus, refused on op-0 level mismatch, and refused on
    // every cut with nothing read past the cut. A record past 4 + kMaxConfigObus stays refused.
    const Bits multiOp = sequenceHeader(Model{.ops = 31, .opLevel = 8}, 8);
    const Record multiRec = av1RecordOf(8, multiOp.out);
    CHECK(multiOp.out.size() == 384 && multiRec.size() == 391 && parses(multiRec) &&
          !parses(av1RecordOf(9, multiOp.out)) && cutsParsed(multiRec) == 0);
    const Bits mixedOp = sequenceHeader(Model{.ops = 31, .opLevel = 5}, 8);   // ops 1..31 carry no seq_tier bit
    CHECK(mixedOp.out.size() == 380 && parses(av1RecordOf(8, mixedOp.out)));
    Record atBound = full;
    atBound.resize(4 + av1::kMaxConfigObus, 0x78);         // trailing open padding OBU right at the 4096-byte cap
    Record overBound = atBound;
    overBound.push_back(0x78);
    CHECK(parses(atBound) && !parses(overBound));
  });
}
} // namespace

int main() {
  parsers();
  boundaryDimensions();
  boundaryAdmit();
  levels();
  av1Record();
  std::printf("PianoVideo 8K envelope: %s (%u checks, %u failures)\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures ? 1 : 0;
}
