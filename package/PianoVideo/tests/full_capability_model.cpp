// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Design model for DESIGN-full-capability (video lane): per-stream arena classes from the driver's own layout code
// (VideoBuffers.h / VideoGeometry.h / VideoEncode.h), and what each address-space option admits. Prints a table; the
// CHECKs pin the numbers the design quotes. Host only: no kernel, no hardware.
//
// Classes (the vendor's two context banks, vendor DT qcom,vidc cb-ns / cb-ns-pxl):
//   pixel      = DPB + RAW                    (stream 0x1947 in the two-bank layout)
//   non-pixel  = bitstream, PERSIST, scratch  (stream 0x1940)
// Options:
//   W1  one bank, HIGH window only [kArenaBase, kIovaLimit)            (WP4)
//   W2  one bank, HIGH then LOW (the rung; Linux's own [0x25800000, 0xE0000000) minus our UC hole and guard)
//   W3  two banks: non-pixel in W2's ranges, pixel in its own space [kPixelBase, kIovaLimit)
// Table RAM: eager = every level-3 page of the reachable window built at boot; lazy = a session carries its own level-3 pages.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include "VideoBuffers.h"
#include "VideoSmmu.h"
#include "VideoEncode.h"
#include "VideoArena.h"
#include "VideoSurvey.h"
#include "vt/PianoVideoCodec.h"

using namespace pianovideo;
using namespace pianovideo::session;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {
constexpr uint64_t MiB = 1024 * 1024;
constexpr uint32_t kPixelBase = 0x00200000u;                 // first 2 MiB block above the vendor's [0, 1 MiB) pixel reservation
constexpr uint64_t kPixelSpace = uint64_t(kIovaLimit) - kPixelBase;
constexpr uint32_t g2(uint64_t b) { return uint32_t((b + kArenaGranule - 1) & ~(uint64_t(kArenaGranule) - 1)); }
constexpr uint64_t slot(uint64_t capacity) { return ((capacity + 16383) & ~16383ull) + 16384; }   // Layout::add's footprint

struct Classes {
  const char *name;
  uint64_t arena, nonPixel, pixel, dpb, raw, scratchSet, direct;   // bytes; direct = RAW capacity the direct path leaves unused
  unsigned n;
  uint32_t mbpf;
};

Classes classify(const char *name, const Layout &l, unsigned w, unsigned h)
{
  Classes c{};
  c.name = name;
  c.arena = l.arenaBytes();
  c.n = 0;
  for (unsigned i = 0; i < l.used; ++i) {
    const Buffer &b = l.buf[i];
    const uint64_t s = slot(b.capacity);
    if (b.type == Dpb) { c.dpb += s; c.pixel += s; ++c.n; }
    else if (b.type == Raw) { c.raw += s; c.pixel += s; }
    else {
      c.nonPixel += s;
      if (b.type != Bitstream && b.type != Persist && b.index == 1) c.scratchSet += s;
    }
  }
  c.direct = c.n > 1 ? uint64_t(l.rawBytes() & ~4095u) * (c.n - 1) : 0;
  c.mbpf = ((w + 15) / 16) * ((h + 15) / 16);   // the SPS picture, not the CTB-aligned coded size (vt/PianoVideoCodec.h frameMacroblocks)
  CHECK(c.nonPixel + c.pixel == l.bytes);
  return c;
}

// First fit of whole 2 MiB runs, a session contiguous in one range (ArenaIova's rule).
unsigned fit(uint64_t each, const uint64_t *ranges, unsigned count)
{
  unsigned n = 0;
  if (!each) return 0;
  for (unsigned i = 0; i < count; ++i) n += unsigned(ranges[i] / each);
  return n;
}
unsigned min3(unsigned a, unsigned b, unsigned c) { return a < b ? (a < c ? a : c) : (b < c ? b : c); }

void checkPixelCapacity(const char *name, const Layout *const *source, unsigned types, bool direct)
{
  ArenaIova iova;
  Layout sessions[8];
  codec::Config config;
  config.s.width = config.s.codedWidth = 3840;
  config.s.height = config.s.codedHeight = 2160;
  const uint64_t mbpf = codec::sessionMbpf(config), mbps = codec::sessionMbps(config);
  uint64_t reserved = 0, backed = 0, hz = 0;
  const unsigned count = (!strcmp(name, "Main10") || !strcmp(name, "HEVC8")) ? 6u : 8u;
  for (unsigned i = 0; i < count; ++i) {
    auto &l = sessions[i];
    l = *source[i % types];
    l.decoderInputs = stream::Inputs;
    CHECK(l.populate() && l.find(Bitstream, 3));
    CHECK(l.splitBanks(direct) && iova.placeLayout(l));
    CHECK(l.runBytes(0) + l.runBytes(1) == l.arenaBytes());
    CHECK((direct && l.backedBytes() < l.arenaBytes()) || (!direct && l.backedBytes() == l.arenaBytes()));
    reserved += l.arenaBytes();
    backed += l.backedBytes();
    LoadStream load;
    load.codec = l.hevc ? LoadCodec::Hevc : l.vp9 ? LoadCodec::Vp9 : l.av1 ? LoadCodec::Av1 : LoadCodec::Avc;
    load.mbColumns = 240;
    load.mbRows = 135;
    load.fps = 30;
    load.stage2 = true;
    hz += loadStreamHz(load);
    if (i == 5) CHECK(oppForLoad(hz) == 2);
  }
  CHECK(8 * mbpf <= codec::kCoreMbpf && 8 * mbps == codec::kCoreMbps && 9 * mbps > codec::kCoreMbps);
  if (count == 8) CHECK(oppForLoad(hz) == 4);
  std::printf("pixel capacity %s %s: 8x 4K30 HIGH %u LOW %u pixel %u MiB, reserved %.1f MiB backed %.1f MiB\n",
              name, direct ? "direct" : "copy", iova.usedMib(false), iova.usedMib(true), iova.pixelUsedMib(),
              reserved / double(MiB), backed / double(MiB));
  const unsigned pixelUsed = iova.pixelUsedMib();
  auto &reusable = sessions[4];
  const uint32_t b1 = reusable.base, b2 = reusable.base2;
  CHECK(iova.releaseLayout(reusable) && iova.placeLayout(reusable));
  CHECK(reusable.base == b1 && reusable.base2 == b2 && iova.pixelUsedMib() == pixelUsed);
  for (unsigned i = 0; i < count; ++i) CHECK(iova.releaseLayout(sessions[i]));
  CHECK(!iova.usedMib(true) && !iova.usedMib(false) && !iova.pixelUsedMib());
}
void check1080pSlots(const Layout &source)
{
  ArenaIova iova;
  Layout layouts[stream::kMaxNativeSessions];
  for (auto &layout : layouts) {
    layout = source;
    layout.decoderInputs = stream::Inputs;
    CHECK(layout.populate() && layout.splitBanks(false) && iova.placeLayout(layout));
  }
  for (const auto &layout : layouts) CHECK(iova.releaseLayout(layout));
  CHECK(!iova.usedMib(false) && !iova.usedMib(true) && !iova.pixelUsedMib());
}
} // namespace

int main()
{
  static Layout h10, h8, avc, avcw, h10hd, h8hd, avchd, vp9, vp9hd, av1, av1hd;
  CHECK(h10.initHevc(3840, 2176, 10) && h8.initHevc(3840, 2176, 8) && avc.init(3840, 2160) && avcw.init(4096, 2176));
  CHECK(h10hd.initHevc(1920, 1088, 10) && h8hd.initHevc(1920, 1088, 8) && avchd.init(1920, 1088));
  const bool vp9Wide = vp9.initVp9(3840, 2160, 8), av1Wide = av1.initAv1(3840, 2160, 8);
  CHECK(vp9hd.initVp9(1920, 1088, 8) && av1hd.initAv1(1920, 1088, 8));

  const uint64_t high = kArenaIovaBytes, low = kLowIovaBytes;
  const uint64_t w1[] = {high}, w2[] = {high, low}, px[] = {kPixelSpace};
  CHECK(high == 1532 * MiB && low == 1446 * MiB && kPixelSpace == 3582 * MiB);

  struct Row { Classes c; bool ok; };
  Row rows[] = {
    {classify("4K HEVC Main10 3840x2176", h10, 3840, 2160), true},
    {classify("4K HEVC 8-bit  3840x2176", h8, 3840, 2160), true},
    {classify("4K AVC         3840x2160", avc, 3840, 2160), true},
    {classify("4K AVC         4096x2176", avcw, 4096, 2160), true},
    {vp9Wide ? classify("4K VP9 8-bit   3840x2160", vp9, 3840, 2160) : Classes{}, vp9Wide},
    {av1Wide ? classify("4K AV1 Main8   3840x2160", av1, 3840, 2160) : Classes{}, av1Wide},
    {classify("1080p HEVC Main10", h10hd, 1920, 1080), true},
    {classify("1080p HEVC 8-bit", h8hd, 1920, 1080), true},
    {classify("1080p AVC", avchd, 1920, 1080), true},
    {classify("1080p VP9 8-bit", vp9hd, 1920, 1080), true},
    {classify("1080p AV1 Main8", av1hd, 1920, 1080), true},
  };

  constexpr uint32_t kCoreMbpf = 2 * (8192 * 4352 / 256), kCoreMbps = (7680 * 4320 / 256) * 60, kSlotsFw = 16;
  std::printf("decode: arena classes (MiB) and sessions each window admits\n");
  std::printf("%-26s %3s %6s %7s %6s %6s %6s %7s | %3s %3s %3s | %5s %5s %5s | %6s\n", "stream", "n", "arena", "nonpix", "pixel",
              "dpb", "raw", "direct-", "W1", "W2", "W3", "mbpf", "@30", "@60", "L3 KiB");
  for (const Row &r : rows) {
    if (!r.ok) continue;
    const Classes &c = r.c;
    const uint64_t np = g2(c.nonPixel), pxl = g2(c.pixel);
    const unsigned a = fit(c.arena, w1, 1), b = fit(c.arena, w2, 2);
    const unsigned s3 = fit(np, w2, 2), p3 = fit(pxl, px, 1), split = s3 < p3 ? s3 : p3;
    const unsigned byMbpf = kCoreMbpf / c.mbpf, at30 = kCoreMbps / (c.mbpf * 30), at60 = kCoreMbps / (c.mbpf * 60);
    std::printf("%-26s %3u %6.0f %7.1f %6.1f %6.1f %6.1f %7.1f | %3u %3u %3u | %5u %5u %5u | %6.0f\n", c.name, c.n, c.arena / double(MiB),
                c.nonPixel / double(MiB), c.pixel / double(MiB), c.dpb / double(MiB), c.raw / double(MiB), c.direct / double(MiB),
                a, b, split, byMbpf, at30, at60, c.arena / double(kArenaGranule) * 4);
    std::printf("%-26s     chip-bound sessions: W1 %u  W2 %u  W3 %u (min of window, mbpf, 16 slots)\n", "", min3(a, byMbpf, kSlotsFw),
                min3(b, byMbpf, kSlotsFw), min3(split, byMbpf, kSlotsFw));
  }

  // The numbers the design quotes.
  const Classes &m10 = rows[0].c;
  CHECK(m10.arena == 736 * MiB && m10.n == 16);
  CHECK(fit(m10.arena, w1, 1) == 2 && fit(m10.arena, w2, 2) == 3);
  CHECK(m10.mbpf == 32400 && kCoreMbpf / m10.mbpf == 8 && kCoreMbps / (m10.mbpf * 60) == 4 && kCoreMbps / (m10.mbpf * 30) == 8);
  CHECK(fit(g2(m10.nonPixel), w2, 2) == 7 && fit(g2(m10.pixel), px, 1) == 10);   // W3 holds seven 4-input/16-DPB 4K Main10 sessions

  CHECK(vp9Wide && av1Wide);
  const Layout *decode[] = {&h10, &h8, &avc, &vp9, &av1};
  const char *codecs[] = {"Main10", "HEVC8", "AVC", "VP9", "AV1"};
  for (bool direct : {false, true}) {
    for (unsigned i = 0; i < 5; ++i) checkPixelCapacity(codecs[i], &decode[i], 1, direct);
    checkPixelCapacity("mixed", decode, 5, direct);
  }

  for (const auto *layout : {&h10hd, &h8hd, &avchd, &vp9hd, &av1hd}) check1080pSlots(*layout);
  std::puts("pixel capacity 16x1080p30: all five codec/depth rows fit with four inputs each");
  // Table RAM, eager (as built at boot today) against lazy (a session carries its own level-3 pages).
  const unsigned eagerHigh = vsmmu::kHighOnlyTablePages, eagerRung = vsmmu::kMaxSessionTablePages;
  const unsigned eagerPixel = 1 + 4 + unsigned(kPixelSpace / kArenaGranule);
  const unsigned lazyCore = 1 + 4 + 2;   // L1, four L2, the UC window's two L3
  const unsigned lazyPixelCore = 1 + 4;
  std::printf("\nSMMU table RAM with no session (KiB): eager W1 %u  eager W2 %u  eager W3 %u  lazy W2 %u  lazy W3 %u\n", eagerHigh * 4,
              eagerRung * 4, (eagerRung + eagerPixel) * 4, lazyCore * 4, (lazyCore + lazyPixelCore) * 4);
  std::printf("lazy level-3 cost per live session: arena MiB / 2 pages = %.2f %% of the arena (4K Main10: %u pages, %.2f MiB)\n",
              100.0 * 4096 / kArenaGranule, unsigned(m10.arena / kArenaGranule), m10.arena / double(kArenaGranule) * 4096 / MiB);
  CHECK(eagerHigh == 771 && eagerRung == 1496 && eagerPixel == 1796);
  std::printf("UC region backed: %u bytes (%.2f MiB), declared %u\n", kUcBytes, kUcBytes / double(MiB), kUcRegionBytes);

  // Encoder session layouts (E1/E2 envelope): they are admitted from the same windows and the same core budget.
  std::printf("\nencode: session arena (MiB)\n");
  struct E { const char *name; uint32_t w, h, codec; bool ten; } encs[] = {
    {"AVC 1080p", 1920, 1080, enc::CodecEncodeAvc, false}, {"HEVC 1080p", 1920, 1080, enc::CodecEncodeHevc, false},
    {"HEVC Main10 1080p", 1920, 1080, enc::CodecEncodeHevc, true}, {"AVC 4K 3840x2160", 3840, 2160, enc::CodecEncodeAvc, false},
    {"HEVC 4K 3840x2160", 3840, 2160, enc::CodecEncodeHevc, false}, {"HEVC Main10 4K", 3840, 2160, enc::CodecEncodeHevc, true},
  };
  for (const E &e : encs) {
    enc::Geometry g;
    static Layout l;
    l = Layout{};
    if (!g.configure(e.w, e.h, e.codec, enc::RcVbrCfr, e.ten) || !enc::buildLayout(l, g)) {
      std::printf("%-20s not admitted by the envelope\n", e.name);
      continue;
    }
    const uint32_t mbpf = ((e.w + 15) / 16) * ((e.h + 15) / 16);
    std::printf("%-20s %7.1f  (W1 %u, W2 %u; mbpf %u)\n", e.name, l.arenaBytes() / double(MiB), fit(l.arenaBytes(), w1, 1),
                fit(l.arenaBytes(), w2, 2), mbpf);
    ArenaIova iova;
    CHECK(l.splitBanks(false) && iova.placeLayout(l));
    for (unsigned n = 0; n < l.used; ++n) {
      const auto &b = l.buf[n];
      const bool pixel = b.type == enc::BufRaw || b.type == enc::BufVpss || b.type == enc::BufDpb;
      CHECK(pixel == (l.runOf(b.off) == 1) && !b.surfaceOnly);
      CHECK(b.port == (b.type == enc::BufArp ? enc::PortNone :
                       pixel && b.type != enc::BufDpb ? enc::PortRaw : enc::PortBitstream));
    }
    CHECK(iova.releaseLayout(l));
  }
  std::puts("\nfull capability model PASS");
  return 0;
}
