// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Geometry vectors include padding-heavy small pictures and the cropped 1080
// allocation. Check capacities, the two scratch generations and DMA guard gaps.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. geometry_host.cpp -o /tmp/video_geometry_host && /tmp/video_geometry_host
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "VideoArena.h"
#include "RamModel.h"
#include "Wide8k.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
struct Vector {
  uint32_t w, h, stride, rows, uv, raw, dpb, bin, comv4, comv16, non, line;
};
static constexpr Vector vectors[] = {
  {160,96,256,96,24576,36864,49152,5652480,35328,139776,249856,347904},
  {320,240,384,256,98304,147456,155648,5652480,172544,688640,557056,685824},
  {1280,720,1280,736,942080,1413120,1445888,5652480,1946112,7782912,1217536,2689280},
  {1920,1088,1920,1088,2088960,3133440,3153920,12533760,4311552,17244672,1217536,4054272},
};
// AVC-4K.md: above 1920x1088. Values from the pinned
// reference's decoder size functions compiled on a host (BIN/COMV/NON_COMV/LINE, NV12 RAW, QC08C DPB; COMV at N 4 and N 10).
static constexpr Vector wideVectors[] = {
  {3840,2160,3840,2176,8355840,12533760,12591104,49766400,17236480,43090432,1217536,8234752},
  {3840,2176,3840,2176,8355840,12533760,12591104,50135040,17236480,43090432,1217536,8237824},
  {4096,2160,4096,2176,8912896,13369344,13426688,53084160,18385408,45962752,1217536,8753152},
  {4096,2176,4096,2176,8912896,13369344,13426688,53477376,18385408,45962752,1217536,8756224},
};
static void verifyLayout(const Layout &l) {
  CHECK(l.bytes <= l.arenaBytes());
  uint32_t previousEnd = 0;
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(b.capacity && b.size == b.capacity && !(b.off & 16383));
    CHECK(b.off >= previousEnd);
    CHECK(l.mapped(b.off / 4096));
    CHECK(l.mapped((b.off + b.capacity - 1) / 4096));
    const uint32_t roundedEnd = b.off + ((b.capacity + 16383) & ~16383u);
    CHECK(!l.mapped(roundedEnd / 4096));
    CHECK(!l.mapped((roundedEnd + 16383) / 4096));
    previousEnd = roundedEnd + 16384;
  }
  CHECK(previousEnd == l.bytes);
  CHECK(!l.mapped(l.bytes / 4096));
  CHECK(!l.mapped(l.arenaBytes() / 4096));
  CHECK(!l.mapped(UINT32_MAX));
}
// Independent size vectors from the pinned reference's layout facts, including
// heights that give different NV12 and P010/reference plane padding.
struct HevcVector {
  uint32_t w, h, depth, stride, rows, uv, raw, dpb, bin, motion, non, line;
};
static constexpr HevcVector hevcVectors[] = {
  {2,2,8,128,32,4096,8192,16384,5652480,512,453888,115712},
  {2,2,10,256,32,8192,12288,16384,5652480,512,453888,115712},
  {160,96,8,256,96,24576,36864,49152,5652480,15360,1568256,305152},
  {160,96,10,512,96,49152,73728,45056,5652480,15360,1568256,305152},
  {320,240,8,384,256,98304,147456,155648,5652480,76800,1636864,510976},
  {320,240,10,768,256,196608,294912,196608,5652480,76800,1636864,510976},
  {1920,1088,8,1920,1088,2088960,3133440,3153920,12533760,2088960,1668352,2920448},
  {1920,1088,10,3840,1088,4177920,6266880,4210688,12533760,2088960,1668352,2920448},
  {3840,2160,8,3840,2176,8355840,12533760,12591104,49766400,8294400,1766144,5956096},
  {3840,2160,10,7680,2176,16711680,25067520,16736256,49766400,8294400,1766144,5956096},
  {3840,2174,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2174,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
  {3840,2176,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2176,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
};
// A 4K Main10 session whose SPS asks for eight pictures (twelve DPB, four RAW): two fit in each IOVA range.
static constexpr uint32_t kFourKMib = 608, kFourKBytes = kFourKMib << 20;
static bool initFourK(Layout &l) { l.minDpb = 8; return l.initHevc(3840, 2176, 10); }
static unsigned adoptedArenas = 0;
// The tests' window pages start here: a hole-free stretch of the window (region1 above its three holes).
static constexpr uint64_t kWin = testram::kWindowStretch;
static constexpr uint64_t kXnuDramBase = kWin;   // the old constant's name, kept for the test's page arithmetic
static constexpr uint64_t kXnuDramEnd = testram::kWindowEnd;
static void invalidTableRangeTest() {
  Layout layout;
  CHECK(layout.init());
  const unsigned count = vsmmu::sessionTablePages(layout.arenaBytes());
  std::vector<uint64_t> words(count * 512), pages(layout.arenaBytes() / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = kXnuDramBase + 0x1000000 + i * 4096;
  vsmmu::Tables t{words.data(), kXnuDramEnd - 4096, count};
  const auto untouched = words;
  CHECK(!vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x800000) && words == untouched);
  words = untouched;
  t.cpu = words.data();
  CHECK(!buildArena(t, layout, pages.data()) && words == untouched);
}
static void verifyArena(const Layout &l) {
  const unsigned pageCount = l.arenaBytes() / 4096;
  const unsigned tableCount = vsmmu::sessionTablePages(l.arenaBytes());
  CHECK(tableCount == vsmmu::kArenaTableStart + (l.bytes + 2097151) / 2097152);
  std::vector<uint64_t> words(tableCount * 512), pages(pageCount), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = kXnuDramBase + 0x100000000ull + uint64_t((i * 149u) % pageCount) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + 0x1000000 + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x3000000));
  CHECK(buildArena(t, l, pages.data()));
  unsigned mapped = 0, unmapped = 0;
  for (unsigned i = 0; i < pageCount; ++i) {
    const bool present = l.mapped(i);
    mapped += present; unmapped += !present;
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096) == (present ? pages[i] : 0));
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096 + 4095) == (present ? pages[i] + 4095 : 0));
  }
  CHECK(mapped && unmapped >= l.used * 4);
  CHECK(vsmmu::walk(t, kArenaBase - 1) == kXnuDramBase + 0x3000fff);
  CHECK(!vsmmu::walk(t, kArenaBase + l.arenaBytes()));
  CHECK(!vsmmu::walk(t, 0xc0000000));
  // Every dynamic L3 page is backed by exactly the expected table page.
  for (unsigned i = 0; i < tableCount - vsmmu::kArenaTableStart; ++i)
    CHECK(words[512 + ((kArenaBase >> 21) & 511u) + i] == vsmmu::tableDesc(t.pa + (vsmmu::kArenaTableStart + i) * 4096));
  CHECK(!buildArena(t, l, nullptr));
  const unsigned savedCount = t.pageCount;
  t.pageCount = savedCount - 1;
  CHECK(!buildArena(t, l, pages.data()));
  t.pageCount = savedCount;
  const unsigned last = (l.buf[l.used - 1].off + l.buf[l.used - 1].capacity - 1) / 4096;
  const uint64_t saved = pages[last];
  // The probed PA domain (IMPL-WP3): the WP3 fixture pages are arena pages wherever they lie: an adopted region0 page, a
  // region1 page below the old window base, the 24 GB top's last page.
  for (uint64_t good : std::initializer_list<uint64_t>{testram::kRegion0Page, testram::kRegion0Page + 4096, testram::kRegion1Page, testram::kTopPage, uint64_t(0xdfffff000)}) {
    pages[last] = good;
    CHECK(buildArena(t, l, pages.data()));
    CHECK(vsmmu::walk(t, kArenaBase + last * 4096) == good);
  }
  // Firmware memory is refused wherever a gate looks: the video carve-out, cdsp, the splash, region1's holes, the DDR gap,
  // the top, an unaligned address.
  for (uint64_t bad : std::initializer_list<uint64_t>{saved + 1, testram::kRegion0Page + 1, uint64_t(0x9c300000) /* the video carve-out */, uint64_t(0x9d200000) /* cdsp */,
                       uint64_t(0xfc800000) /* the splash */, uint64_t(0x8af700000), uint64_t(0x8b8000000) /* region1 holes */, uint64_t(0x100000000) /* the DDR gap */,
                       kXnuDramEnd, uint64_t(0xa7600000) /* an EFI runtime slab: held, not adopted */}) {
    pages[last] = bad;
    CHECK(!buildArena(t, l, pages.data()));
  }
  pages[last] = saved;
  CHECK(buildArena(t, l, pages.data()));
  // The whole arena from adopted region0 pages and window pages together (what the VM hands out on the unified plan): the
  // first half from the 402 MiB run, the rest from the window.
  if (uint64_t(pageCount) * 4096 <= 0xa3500000ull - testram::kRegion0Page) {
    const unsigned low = pageCount / 2;
    for (unsigned i = 0; i < pageCount; ++i)
      pages[i] = i < low ? testram::kRegion0Page + i * 4096ull : kWin + 0x10000000ull + (i - low) * 8192ull;
    CHECK(buildArena(t, l, pages.data()));
    for (unsigned i = 0; i < pageCount; ++i)
      CHECK(vsmmu::walk(t, kArenaBase + i * 4096 + 8) == (l.mapped(i) ? pages[i] + 8 : 0));
    ++adoptedArenas;
  }
  CHECK(buildArena(t, l, pages.data()));
  // Rebuilding with fewer allocated slots must not leave an old valid PTE.
  Layout shortened = l;
  shortened.used -= 2;
  CHECK(buildArena(t, shortened, pages.data()));
  CHECK(!vsmmu::walk(t, kArenaBase + last * 4096));
}
static void residentArenaTest() {
  constexpr unsigned tableCount = vsmmu::kMaxSessionTablePages;
  Layout layout;
  CHECK(layout.init(1920,1088));
  const uint32_t avcBytes = layout.arenaBytes();
  CHECK(avcBytes == 146u * 1024 * 1024);
  std::vector<uint64_t> words(tableCount * 512), uc(vsmmu::kUcPages);
  std::vector<uint64_t> pages(202u * 1024 * 1024 / 4096);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = kXnuDramBase + 0x100000000ull + i * 4096ull;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  const uint64_t scratch = kXnuDramBase + 0x3000000;
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), scratch));
  const auto ucOnly = words;
  CHECK(buildArena(t, layout, pages.data()));
  layout.buf[0].queued = layout.buf[0].readonly = layout.buf[0].pendingRelease = true;
  CHECK(unmapArena(t, layout.base, avcBytes) && words == ucOnly);
  CHECK(layout.initHevc(1920,1088,10));
  CHECK(layout.arenaBytes() == 202 * 1024 * 1024);
  CHECK(!layout.buf[0].queued && !layout.buf[0].readonly && !layout.buf[0].pendingRelease);
  CHECK(buildArena(t, layout, pages.data()));
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
  for (unsigned i = 0; i < pages.size(); ++i)
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096) == (layout.mapped(i) ? pages[i] : 0));
  CHECK(unmapArena(t, layout.base, layout.arenaBytes()) && words == ucOnly);
  CHECK(layout.init(1920,1088) && buildArena(t, layout, pages.data()));
  CHECK(!vsmmu::walk(t, kArenaBase + avcBytes));
}
static void main10PageTableTest() {
  Layout layout;
  CHECK(initFourK(layout));
  const uint32_t bytes = layout.arenaBytes();
  CHECK(layout.bytes == 636141568 && bytes == 637534208 && bytes == kFourKBytes);
  std::printf("H5 HEVC Main10 3840x2176 Ncap %u guarded layout %u arena %u\n", layout.maxN(), layout.bytes, bytes);
  const unsigned count = bytes / 4096;
  const unsigned tables = vsmmu::sessionTablePages(bytes);
  std::vector<uint64_t> words(tables * 512), pages(count), uc(vsmmu::kUcPages);
  // Adopted region0 pages, followed by scattered window pages, back the full Main10 layout.
  constexpr unsigned lowPages = unsigned((0xa3500000ull - testram::kRegion0Page) / 4096);
  for (unsigned i = 0; i < count; ++i)
    pages[i] = i < lowPages ? testram::kRegion0Page + i * 4096ull : kWin + 0x10000000ull + 8192ull * (i - lowPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, tables};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
  CHECK(buildArena(t, layout, pages.data()));
  for (unsigned i = 0; i < layout.used; ++i) {
    const Buffer &b = layout.buf[i];
    CHECK(vsmmu::walk(t, b.iova()) == pages[b.off / 4096]);
    CHECK(vsmmu::walk(t, b.iova() + b.size - 1) == pages[(b.off + b.size - 1) / 4096] + (b.size - 1) % 4096);
  }
  for (unsigned i = 0; i < count; ++i)
    CHECK(words[vsmmu::arenaLeaf(kArenaBase) + i] == (layout.mapped(i) ? vsmmu::pageDesc(pages[i]) : 0));
  CHECK(!vsmmu::walk(t, kArenaBase + bytes));
  // One firmware page anywhere in the reservation refuses the whole build.
  const unsigned at = lowPages + 1000;
  const uint64_t saved = pages[at];
  for (uint64_t bad : std::initializer_list<uint64_t>{uint64_t(0x9c300000), uint64_t(0x9d200000), uint64_t(0xfc800000), uint64_t(0x8b8000000), pages[at] + 1})
    { pages[at] = bad; CHECK(!buildArena(t, layout, pages.data())); }
  pages[at] = saved;
  CHECK(buildArena(t, layout, pages.data()));
  // The table storage: the adopted run's pages and the window's top both hold it; firmware memory and the top do not.
  const uint64_t tablePa = t.pa;
  for (uint64_t good : std::initializer_list<uint64_t>{testram::kRegion0Page, kWin + uint64_t(0x40000000), uint64_t(0xe00000000) - uint64_t(tables) * 4096})
    { t.pa = good; CHECK(vsmmu::validTableStorage(t)); }
  for (uint64_t bad : std::initializer_list<uint64_t>{uint64_t(0x9d200000), uint64_t(0xfc800000), uint64_t(0x8b8000000), uint64_t(0xe00000000) - 4096, tablePa + 1})
    { t.pa = bad; CHECK(!buildArena(t, layout, pages.data()) && !vsmmu::validTableStorage(t)); }
  t.pa = tablePa;
  CHECK(vsmmu::validTableStorage(t));

}
static void wideIovaTest() {
  Layout first, second;
  CHECK(initFourK(first) && initFourK(second));
  ArenaIova iova;
  CHECK(first.place(iova.take(first.arenaBytes())) && first.base == kArenaBase);
  CHECK(second.place(iova.take(second.arenaBytes())) && second.base == first.base + first.arenaBytes());
  CHECK(second.base < 0xc0000000 && second.base + second.arenaBytes() > 0xc0000000);
  CHECK(!iova.release(second.base + kArenaGranule, second.arenaBytes() - kArenaGranule));
  CHECK(!second.place(uint32_t(kIovaLimit) - kArenaGranule));
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages);
  std::vector<uint64_t> firstPa(first.arenaBytes() / 4096), secondPa(second.arenaBytes() / 4096);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  for (unsigned i = 0; i < firstPa.size(); ++i) firstPa[i] = kWin + 0x40000000 + 8192ull * i;
  for (unsigned i = 0; i < secondPa.size(); ++i) secondPa[i] = kWin + 0x40001000 + 8192ull * i;
  firstPa[0] = testram::kRegion0Page;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, vsmmu::kMaxSessionTablePages};
  const auto walk = [&](const Layout &layout, const std::vector<uint64_t> &pa) {
    for (unsigned i = 0; i < pa.size(); ++i)
      CHECK(vsmmu::walk(t, layout.base + 4096 * i) == (layout.mapped(i) ? pa[i] : 0));
  };
  static uint64_t top;
  dramTopHook = [] { return top; };
  pageManagedHook = [](uint64_t pa) { return pa < top && testram::pageManaged(pa); };
  for (uint64_t unitTop : {0xa00000000ull, 0xb00000000ull, 0xc00000000ull, 0xe00000000ull}) {
    top = unitTop;
    secondPa[0] = top - 4096;
    CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
    CHECK(buildArena(t, first, firstPa.data()) && buildArena(t, second, secondPa.data()));
    walk(first, firstPa);
    walk(second, secondPa);
    CHECK(!vsmmu::walk(t, second.base + second.arenaBytes()) && !vsmmu::walk(t, kIovaLimit));
    CHECK(unmapArena(t, first.base, first.arenaBytes()));
    for (unsigned i = 0; i < firstPa.size(); ++i)
      CHECK(!vsmmu::walk(t, first.base + i * 4096));
    CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
    walk(second, secondPa);
  }
  testram::bind();
  std::puts("two wide arenas walked across 0xC0000000 at 8/12/16/24 GB");
  CHECK(iova.release(first.base, first.arenaBytes()));
  CHECK(iova.take(first.arenaBytes()) == first.base);
  // The rung: the third wide placement goes to LOW (rungIovaTest places it; fourWideArenasTest walks it).
  const uint32_t third = iova.take(first.arenaBytes());
  CHECK(third == kIovaLowBase && iova.release(third, first.arenaBytes()));
}

// The IOVA rung: HIGH [kArenaBase, kIovaLimit) is searched first, then LOW [kIovaLowBase, kIovaBase); a session is contiguous
// inside one range. Today's table pages stay the prefix of the larger one.
static void rungIovaTest() {
  constexpr uint32_t MiB = 1024 * 1024, g = kArenaGranule;
  CHECK(kIovaLowBase == 0x25a00000u && kIovaLowBase - (kCpStart + kCpSize) == g && kIovaLowBase % g == 0);
  CHECK(kArenaBase == 0x80400000u && kArenaIovaBytes == 1532 * MiB && kLowIovaBytes == 1446 * MiB && kIovaWindowBytes == 2978 * MiB);
  // A range: whole 2 MiB blocks inside HIGH or inside LOW; never the CP range or its guard, never across the UC hole, never the limit.
  CHECK(arenaRange(kIovaLowBase, g) && arenaRange(kIovaLowBase, kLowIovaBytes) && arenaRange(kIovaBase - g, g));
  CHECK(arenaRange(kIovaBase - 684 * MiB, 684 * MiB) && arenaRange(kArenaBase, kArenaIovaBytes) && arenaRange(kIovaLimit - g, g));
  const uint32_t outside[][2] = {{0, g}, {kCpStart + kCpSize - g, g}, {kCpStart + kCpSize, g}, {kIovaLowBase - g, g},
      {kIovaLowBase, 1u << 20}, {kIovaLowBase, 0}, {kIovaLowBase, kLowIovaBytes + g}, {kIovaBase - 684 * MiB + g, 684 * MiB},
      {kIovaBase - g, 2 * g}, {kIovaBase, g}, {kArenaBase - g, g}, {kArenaBase, kArenaIovaBytes + g}, {kIovaLimit - g, 2 * g},
      {kIovaLimit, g}, {0xdff00000u, g}, {UINT32_MAX, g}};
  for (const auto &r : outside) CHECK(!arenaRange(r[0], r[1]));
  // The table: page 4 is L1 entry 3's L2, HIGH's L3 pages follow as today, then L1 entries 0 and 1's L2, then LOW's L3 pages.
  CHECK(vsmmu::kArenaTableStart == 5 && vsmmu::kHighOnlyTablePages == 771 && vsmmu::kLowTableStart == 773);
  CHECK(vsmmu::kL2Page[0] == 771 && vsmmu::kL2Page[1] == 772 && vsmmu::kL2Page[2] == 1 && vsmmu::kL2Page[3] == 4);
  CHECK(vsmmu::kMaxSessionTablePages == 1496);
  CHECK(vsmmu::sessionTablePages(kArenaIovaBytes) == 771 && vsmmu::sessionTablePages(kLowIovaBytes, kIovaLowBase) == 1496);
  CHECK(vsmmu::sessionTablePages(684 * MiB) == 5 + 342 && vsmmu::sessionTablePages(684 * MiB, kIovaLowBase) == 773 + 342);
  CHECK(vsmmu::sessionTablePages(g, kIovaBase - g) == 1496 && vsmmu::sessionTablePages(g, kIovaBase - 2 * g) == 1495);
  CHECK(!vsmmu::sessionTablePages(g, kIovaBase) && !vsmmu::sessionTablePages(684 * MiB, kIovaBase - 684 * MiB + g));
  CHECK(vsmmu::arenaLeaf(kArenaBase) == 5 * 512 && vsmmu::arenaLeaf(0xdffff000u) == 771 * 512 - 1);   // HIGH: as today
  CHECK(vsmmu::arenaLeaf(kIovaLowBase) == 773 * 512 && vsmmu::arenaLeaf(0x7ffff000u) == 1496 * 512 - 1);
  CHECK(vsmmu::arenaL2(kIovaLowBase) == 771 && vsmmu::arenaL2(0x40000000u) == 772 && vsmmu::arenaL2(kIovaBase) == 1 && vsmmu::arenaL2(0xc0000000u) == 4);
  // Every stream: both ranges filled until refusal, each session inside one range.
  Layout h10, h8, avc, avcW, p10, p8, pavc;
  CHECK(initFourK(h10) && h8.initHevc(3840, 2176, 8) && avc.init(3840, 2160) && avcW.init(4096, 2176) &&
        p10.initHevc(1920, 1088, 10) && p8.initHevc(1920, 1088, 8) && pavc.init(1920, 1088));
  struct Stream { const char *name; uint32_t bytes, mib; unsigned high, low; };
  const Stream streams[] = {{"4K HEVC Main10", h10.arenaBytes(), 608, 2, 2}, {"4K HEVC 8-bit", h8.arenaBytes(), 624, 2, 2},
      {"4K AVC 3840x2160", avc.arenaBytes(), 502, 3, 2}, {"4K AVC 4096x2176", avcW.arenaBytes(), 536, 2, 2},
      {"1080p HEVC Main10", p10.arenaBytes(), 202, 7, 7}, {"1080p HEVC 8-bit", p8.arenaBytes(), 174, 8, 8},
      {"1080p AVC", pavc.arenaBytes(), 146, 10, 9}};
  for (const auto &s : streams) {
    CHECK(s.bytes == s.mib * MiB);
    ArenaIova iova;
    std::vector<uint32_t> bases;
    for (uint32_t base; (base = iova.take(s.bytes)) && bases.size() < 64;) {
      CHECK(highRange(base, s.bytes) != lowRange(base, s.bytes));
      bases.push_back(base);
    }
    unsigned high = 0, low = 0;
    for (uint32_t base : bases) (base >= kIovaBase ? high : low)++;
    std::printf("iova window %s %u MiB: %u sessions (%u HIGH, %u LOW)\n", s.name, s.mib, unsigned(bases.size()), high, low);
    CHECK(high == s.high && low == s.low);
    CHECK(iova.usedMib(false) == s.high * s.mib && iova.usedMib(true) == s.low * s.mib);
    // First fit: HIGH from its base, then LOW from its base, each run right after the previous one.
    for (unsigned i = 0; i < bases.size() && i < s.high; ++i) CHECK(bases[i] == kArenaBase + i * s.bytes);
    for (unsigned i = s.high; i < bases.size(); ++i) CHECK(bases[i] == kIovaLowBase + (i - s.high) * s.bytes);
    std::vector<uint32_t> again;
    for (uint32_t base : bases) CHECK(iova.release(base, s.bytes));
    CHECK(iova.usedMib(false) == 0 && iova.usedMib(true) == 0);
    for (uint32_t base; (base = iova.take(s.bytes));) again.push_back(base);
    CHECK(again == bases);
  }
  // The first two 4K Main10 sessions: side by side (the second crosses 0xC0000000); then two in LOW.
  ArenaIova iova;
  const uint32_t bytes = h10.arenaBytes();
  const uint32_t a = iova.take(bytes), b = iova.take(bytes), c = iova.take(bytes), d = iova.take(bytes);
  CHECK(a == 0x80400000u && b == 0xa6400000u && b < 0xc0000000u && b + bytes > 0xc0000000u);
  CHECK(c == kIovaLowBase && d == c + bytes && d + bytes == kIovaBase - 230 * MiB && !iova.take(bytes));
  CHECK(iova.usedMib(false) == 1216 && iova.usedMib(true) == 1216);
  CHECK(!iova.release(c + g, bytes - g) && !iova.release(a, bytes - g) && !iova.release(a, bytes + g));
  CHECK(!iova.release(kIovaLowBase - g, g) && !iova.release(kIovaLimit - g, g) && !iova.release(kIovaBase, g));
  CHECK(iova.release(c, bytes) && iova.release(b, bytes));
  CHECK(iova.take(bytes) == b && iova.take(bytes) == c);   // each range's own hole, the same bases
  CHECK(iova.release(a, bytes) && iova.take(g) == a && iova.release(a, g) && !iova.release(a, g));
  CHECK(iova.take(bytes) == a && iova.usedMib(false) == 1216 && iova.usedMib(true) == 1216);
  // A request that would cross 0x80000000 is never produced: LOW's last block goes alone, a pair there is refused.
  ArenaIova edge;
  CHECK(edge.take(kArenaIovaBytes) == kArenaBase && edge.take(kLowIovaBytes - g) == kIovaLowBase);
  CHECK(!edge.take(2 * g) && edge.take(g) == kIovaBase - g && !edge.take(g) && !edge.take(1534 * MiB));
  CHECK(edge.usedMib(false) == 1532 && edge.usedMib(true) == 1446);
  // The high-only fallback (the larger table allocation refused): today's placements and today's refusal of the third.
  ArenaIova highOnly;
  highOnly.tables(vsmmu::kHighOnlyTablePages);
  CHECK(highOnly.take(bytes) == 0x80400000u && highOnly.take(bytes) == 0xa6400000u);
  CHECK(!highOnly.take(bytes) && highOnly.usedMib(false) == 1216 && highOnly.usedMib(true) == 0);
  CHECK(highOnly.take(148 * MiB) == 0xcc400000u && highOnly.take(168 * MiB) == 0xd5800000u && !highOnly.take(g));   // HIGH's rest
  highOnly.tables(vsmmu::kMaxSessionTablePages);
  CHECK(highOnly.take(148 * MiB) == kIovaLowBase);
  // A layout takes a base in either range, never one that would run it across the hole or below the LOW base.
  Layout l = h10;
  CHECK(l.place(kIovaLowBase) && l.buf[l.used - 1].base == kIovaLowBase && l.buf[0].iova() == kIovaLowBase);
  CHECK(!l.place(kIovaLowBase - g) && !l.place(kIovaBase - bytes + g) && !l.place(kIovaBase));
  CHECK(l.place(kIovaBase - bytes) && l.buf[l.used - 1].iova() + l.buf[l.used - 1].capacity <= kIovaBase);
  CHECK(l.place(kIovaLimit - bytes) && l.base + l.arenaBytes() == kIovaLimit);
}

// The rung's table: four L1 entries, four simultaneous 4K Main10 arenas (two HIGH, two LOW), every page walked to its own backing.
static void fourWideArenasTest() {
  constexpr unsigned pages = kFourKBytes / 4096, count = vsmmu::kMaxSessionTablePages;
  const uint32_t bytes = kFourKBytes;
  const uint32_t bases[4] = {0x80400000u, 0xa6400000u, kIovaLowBase, kIovaLowBase + bytes};
  Layout layout[4];
  ArenaIova iova;
  for (unsigned n = 0; n < 4; ++n)
    CHECK(initFourK(layout[n]) && layout[n].place(iova.take(layout[n].arenaBytes())) && layout[n].base == bases[n]);
  CHECK(layout[1].base < 0xc0000000u && layout[1].base + layout[1].arenaBytes() > 0xc0000000u);   // HIGH crosses 0xC0000000
  // Arena 0 is backed by the adopted region0 run, then window pages (what the VM hands out on the unified plan); the
  // others by window pages of their own.
  constexpr unsigned lowPages = unsigned((0xa3500000ull - testram::kRegion0Page) / 4096);
  std::vector<uint64_t> words(count * 512), uc(vsmmu::kUcPages);
  std::vector<std::vector<uint64_t>> pa(4, std::vector<uint64_t>(pages));
  for (unsigned n = 0; n < 4; ++n)
    for (unsigned i = 0; i < pages; ++i)
      pa[n][i] = n != 0 ? kWin + 0x20000000ull + 0x100000000ull * n + 8192ull * i :
                   i < lowPages ? testram::kRegion0Page + 4096ull * i : kWin + 0x10000000ull + 8192ull * (i - lowPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  const uint64_t scratch = kWin + 0x3000000;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, count};
  // Every page of the arena to its own page (buffers) or to nothing (guards); the last byte of every buffer, none past it.
  const auto walkArena = [&](const vsmmu::Tables &table, const Layout &l, const std::vector<uint64_t> &backing) {
    for (unsigned i = 0; i < pages; ++i)
      CHECK(vsmmu::walk(table, l.base + 4096 * i) == (l.mapped(i) ? backing[i] : 0));
    for (unsigned i = 0; i < l.used; ++i) {
      const auto &b = l.buf[i];
      CHECK(vsmmu::walk(table, b.iova() + b.size - 1) == backing[(b.off + b.size - 1) / 4096] + (b.size - 1) % 4096);
      CHECK(!vsmmu::walk(table, b.iova() + ((b.capacity + 16383) & ~16383u)));   // the invalid guard after it
    }
  };
  const auto outside = [&](const vsmmu::Tables &table) {
    for (uint64_t iova = 0; iova < kIovaLowBase; iova += 4096) CHECK(!vsmmu::walk(table, uint32_t(iova)));   // the CP range, the guard
    for (uint64_t iova = kIovaLimit; iova < 0x100000000ull; iova += 4096) CHECK(!vsmmu::walk(table, uint32_t(iova)));
  };
  CHECK(vsmmu::build(t, uc.data(), uc.size(), scratch));
  for (unsigned n = 0; n < 4; ++n) CHECK(buildArena(t, layout[n], pa[n].data()));
  const auto four = words;
  for (unsigned n = 0; n < 4; ++n) walkArena(t, layout[n], pa[n]);
  // L1 entries 0..3 link their L2 tables; entry 0's links nothing below kIovaLowBase, entry 3's nothing from kIovaLimit.
  for (unsigned l1 = 0; l1 < 4; ++l1) CHECK(words[l1] == vsmmu::tableDesc(t.pa + 4096ull * vsmmu::kL2Page[l1]));
  for (unsigned i = 0; i < (kIovaLowBase >> 21); ++i) CHECK(!words[vsmmu::kL2Page[0] * 512 + i]);
  for (unsigned i = unsigned(kIovaLimit >> 21) & 511u; i < 512; ++i) CHECK(!words[vsmmu::kL2Page[3] * 512 + i]);
  for (unsigned n = 0; n < 4; ++n)
    for (uint32_t off = 0; off < layout[n].arenaBytes(); off += kArenaGranule) {
      const uint32_t iova = layout[n].base + off;
      CHECK(words[vsmmu::arenaL2(iova) * 512 + ((iova >> 21) & 511u)] == vsmmu::tableDesc(t.pa + 4096ull * (vsmmu::arenaLeaf(iova) / 512)));
    }
  // The UC region and its scratch alias are as before; the free LOW blocks behind the last arena fault.
  for (unsigned i = 0; i < vsmmu::kWindowPages; ++i)
    CHECK(vsmmu::walk(t, kIovaBase + 4096 * i + 0x10) == (i < vsmmu::kUcPages ? uc[i] : scratch) + 0x10);
  outside(t);
  for (uint32_t iova = bases[3] + bytes; iova < kIovaBase; iova += 4096) CHECK(!vsmmu::walk(t, iova));
  // Unmapping any one arena leaves exactly the table of the other three and the UC region; rebuilding restores all four.
  std::vector<uint64_t> reference(count * 512);
  vsmmu::Tables r{reference.data(), t.pa, count};
  for (unsigned gone : {1u, 2u, 0u, 3u}) {
    CHECK(vsmmu::build(r, uc.data(), uc.size(), scratch));
    for (unsigned n = 0; n < 4; ++n)
      if (n != gone) CHECK(buildArena(r, layout[n], pa[n].data()));
    CHECK(unmapArena(t, layout[gone].base, layout[gone].arenaBytes()) && words == reference);
    for (unsigned i = 0; i < pages; ++i) CHECK(!vsmmu::walk(t, layout[gone].base + 4096 * i));
    for (unsigned n = 0; n < 4; ++n)
      if (n != gone) walkArena(t, layout[n], pa[n]);
    CHECK(vsmmu::walk(t, kIovaBase) == uc[0] && vsmmu::walk(t, kIovaBase + kUcBytes) == scratch);
    CHECK(buildArena(t, layout[gone], pa[gone].data()) && words == four);
  }
  outside(t);
  // A LOW session may cross 0x40000000, or end at the UC hole: every page walks, and the hole is never reached.
  Layout cross = layout[0], flush = layout[0];
  CHECK(cross.place(0x3f000000u) && cross.mapped(4096) && cross.buf[cross.used - 1].iova() + cross.buf[cross.used - 1].capacity <= kIovaBase);
  CHECK(flush.place(kIovaBase - bytes) && !flush.place(kIovaBase - bytes + kArenaGranule - 1));
  const unsigned lowNeed = vsmmu::sessionTablePages(bytes, kIovaLowBase), flushNeed = vsmmu::sessionTablePages(bytes, flush.base);
  CHECK(lowNeed == vsmmu::kLowTableStart + 304 && flushNeed == count);
  CHECK(vsmmu::build(t, uc.data(), uc.size(), scratch) && buildArena(t, cross, pa[2].data()));
  walkArena(t, cross, pa[2]);
  CHECK(vsmmu::walk(t, 0x3fffffffu) == pa[2][4095] + 4095 && vsmmu::walk(t, 0x40000000u) == pa[2][4096]);
  outside(t);
  // The page count decides what links: LOW's arena needs all of its L3 pages (the two L2 tables come before them).
  const auto withCross = words;
  for (unsigned n : {lowNeed - 1, vsmmu::kLowTableStart, vsmmu::kLowTableStart - 1, vsmmu::kHighOnlyTablePages}) {
    t.pageCount = n;
    CHECK(!buildArena(t, layout[2], pa[2].data()) && !arenaTables(t, kIovaLowBase, bytes) && words == withCross);
  }
  t.pageCount = lowNeed;
  CHECK(vsmmu::build(t, uc.data(), uc.size(), scratch) && t.cpu[0] && t.cpu[1] && buildArena(t, layout[2], pa[2].data()));
  walkArena(t, layout[2], pa[2]);
  CHECK(!buildArena(t, layout[3], pa[3].data()) && !buildArena(t, flush, pa[3].data()));   // their pages lie past this table
  for (unsigned n : {count - 1, flushNeed - 1}) {
    t.pageCount = n;
    CHECK(!buildArena(t, flush, pa[3].data()));
  }
  t.pageCount = count;
  CHECK(buildArena(t, flush, pa[3].data()));
  walkArena(t, flush, pa[3]);
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0] && !vsmmu::walk(t, kIovaBase - 4096));
  outside(t);
  words = four;
  // Table storage: any managed pages, whole; firmware memory, the top's last page alone or a misaligned base refuse.
  const uint64_t tablePa = t.pa;
  const uint64_t whole = uint64_t(count) * 4096;
  for (uint64_t good : std::initializer_list<uint64_t>{testram::kRegion0Page, kWin + uint64_t(0x40000000), testram::kWindowEnd - whole})
    { t.pa = good; CHECK(vsmmu::validTableStorage(t)); }
  for (uint64_t bad : std::initializer_list<uint64_t>{uint64_t(0x9c300000), uint64_t(0x9d200000), uint64_t(0xfc800000), uint64_t(0x8b8000000), testram::kWindowEnd - 4096,
                       testram::kWindowEnd - whole + 4096, tablePa + 1})
    { t.pa = bad; CHECK(!buildArena(t, layout[2], pa[2].data()) && !vsmmu::validTableStorage(t)); }
  t.pa = tablePa;
  t.pageCount = count + 1;
  CHECK(!vsmmu::validTableStorage(t) && !buildArena(t, layout[0], pa[0].data()));
  t.pageCount = count;
  CHECK(vsmmu::validTableStorage(t) && words == four);
  // The high-only table is today's 771 pages: the full one's pages from L1 entry 2's L2 on, bit for bit (a full table links
  // L1 entries 0 and 1 as soon as their pages exist; here they stay empty, so nothing below 0x80000000 translates and a LOW
  // arena is refused untouched). HIGH's two arenas walk as they do today.
  std::vector<uint64_t> high(vsmmu::kHighOnlyTablePages * 512);
  vsmmu::Tables h{high.data(), t.pa, vsmmu::kHighOnlyTablePages};
  CHECK(vsmmu::build(h, uc.data(), uc.size(), scratch) && buildArena(h, layout[0], pa[0].data()) && buildArena(h, layout[1], pa[1].data()));
  CHECK(std::equal(high.begin() + 4, high.end(), four.begin() + 4) && four[0] && four[1]);
  walkArena(h, layout[0], pa[0]);
  walkArena(h, layout[1], pa[1]);
  for (unsigned l1 = 0; l1 < 4; ++l1) CHECK(h.cpu[l1] == (l1 >= 2 ? vsmmu::tableDesc(h.pa + 4096ull * vsmmu::kL2Page[l1]) : 0));
  for (uint32_t iova = kIovaLowBase; iova < kIovaBase; iova += kArenaGranule) CHECK(!vsmmu::walk(h, iova));
  outside(h);
  const auto prefix = high;
  CHECK(!buildArena(h, layout[2], pa[2].data()) && high == prefix);
  CHECK(!unmapArena(h, kIovaLowBase, bytes) && high == prefix);
  std::puts("four 608 MiB arenas walked: two in HIGH (one across 0xC0000000), two in LOW; the 771-page table is today's");
}

// M0: the arena is allocated at the kernel page size (kArenaAllocAlign), so XNU hands the table ordinary pages: on a warm
// system, runs of mixed lengths with other owners' pages between them. Whatever the list's shape, the table gives every arena
// page its own leaf (its backing, or nothing for a guard), the rest of the table does not depend on it, and pa-runs (the
// session arena log line) counts the list's runs: 1 was the contiguous arena XNU made at a 16 KiB alignment.
static void scatteredArenaTest() {
  constexpr unsigned pages = kFourKBytes / 4096, count = vsmmu::kMaxSessionTablePages;
  const uint32_t bytes = kFourKBytes;
  CHECK(kArenaAllocAlign == 4096);
  Layout l;
  CHECK(initFourK(l) && l.place(kArenaBase) && l.base == kArenaBase && l.arenaBytes() == bytes);
  std::vector<uint64_t> contiguous(pages), isolated(pages), warm(pages);
  // A warm system's list: runs of 1 to 16 pages (a buddy allocator's orders), one to three pages apart, above the tables
  // and the UC region. The same list every run.
  uint32_t rng = 0x56340001u;
  unsigned runs = 0;
  for (unsigned i = 0, at = 0x10000000u / 4096u; i < pages; ++runs) {
    rng = rng * 1664525u + 1013904223u;
    unsigned len = 1u << (rng >> 8) % 5u;
    if (len > pages - i) len = pages - i;
    for (unsigned k = 0; k < len; ++k, ++i) warm[i] = kWin + 0x10000000ull + 4096ull * (at + k);
    at += len + 1 + (rng >> 16) % 3u;
  }
  for (unsigned i = 0; i < pages; ++i) {
    contiguous[i] = kWin + 0x40000000ull + 4096ull * i;   // the arena XNU used to make: one physical span
    isolated[i] = kWin + 0x60000000ull + 8192ull * i;      // no two arena pages adjacent
  }
  CHECK(runs > pages / 16 && runs < pages);
  CHECK(paRuns(nullptr, 0) == 0 && paRuns(contiguous.data(), pages) == 1 && paRuns(isolated.data(), pages) == pages);
  CHECK(paRuns(warm.data(), pages) == runs);
  std::vector<uint64_t> words(count * 512), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, count};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
  const unsigned first = vsmmu::arenaLeaf(kArenaBase);
  // Every page of the arena to its own backing or to nothing (guards); the last byte of every buffer; none past it.
  const auto walkAll = [&](const std::vector<uint64_t> &backing) {
    for (unsigned i = 0; i < pages; ++i) CHECK(vsmmu::walk(t, kArenaBase + 4096 * i) == (l.mapped(i) ? backing[i] : 0));
    for (unsigned i = 0; i < l.used; ++i) {
      const auto &b = l.buf[i];
      CHECK(vsmmu::walk(t, b.iova() + b.size - 1) == backing[(b.off + b.size - 1) / 4096] + (b.size - 1) % 4096);
      CHECK(!vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)));
    }
    CHECK(!vsmmu::walk(t, kArenaBase + bytes));
  };
  CHECK(buildArena(t, l, contiguous.data()));
  walkAll(contiguous);
  const auto one = words;
  for (const std::vector<uint64_t> *list : {&isolated, &warm}) {
    CHECK(unmapArena(t, kArenaBase, bytes));
    for (unsigned i = 0; i < pages; ++i) CHECK(!vsmmu::walk(t, kArenaBase + 4096 * i));
    CHECK(buildArena(t, l, list->data()));
    walkAll(*list);
    // The list changes what the mapped leaves name, nothing else: the guards stay unmapped, the L2 links, the core table
    // and the UC region stay as the contiguous build left them.
    for (unsigned i = 0; i < pages; ++i) CHECK(bool(words[first + i]) == bool(one[first + i]));
    for (unsigned i = 0; i < count * 512; ++i)
      if (i < first || i >= first + pages) CHECK(words[i] == one[i]);
  }
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0] && vsmmu::walk(t, kArenaBase - 4096) == kWin + 0x3000000);   // the UC region and its scratch alias
  std::printf("608 MiB arena on scattered pages: contiguous (1 run), isolated (%u runs) and a warm list (%u runs, runs of at most 16 pages) all walked page by page\n",
              pages, runs);
}

static void hevcTests() {
  CHECK(vsmmu::kMaxSessionTablePages == 1496 && vsmmu::kHighOnlyTablePages == 771 && kArenaBase + kArenaIovaBytes == kIovaLimit);
  CHECK(!vsmmu::sessionTablePages(0) && !vsmmu::sessionTablePages(1));
  CHECK(!vsmmu::sessionTablePages(kArenaIovaBytes + kArenaGranule) && !vsmmu::sessionTablePages(UINT32_MAX));
  for (const auto &v : hevcVectors) {
    Layout l;
    CHECK(l.initHevc(v.w, v.h, v.depth));
    const auto &g = l.hevcGeometry;
    CHECK(l.general && l.hevc && !l.geometry.width);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152);
    CHECK(!(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 16 && l.rawCount == 4 && l.scratchCount() == 4 && l.used == 31);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.stride == v.stride && g.scanlines == v.rows && g.comvPerPicture == v.motion);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.motion * 4 + 512);
    CHECK(l.scratchSize(1,10) == v.motion * 10 + 512 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,21) && !l.scratchSize(4,4));
    CHECK(l.find(Persist,0) && l.find(Persist,0)->capacity == 422144);
    CHECK(l.find(Raw,3) && l.find(Dpb,15) && !l.find(Raw,4) && !l.find(Dpb,16) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0), *b = l.find(scratchType[i],1);
      CHECK(a && b && a->capacity == l.scratchSize(i,16) && b->capacity == a->capacity && a->off != b->off);
    }
    verifyLayout(l);
    verifyArena(l);
  }
  // The 1080p budgets of a stream that states no DPB: sixteen DPB, four RAW and their invalid guards.
  for (unsigned depth : {8u,10u}) {
    Layout l;
    CHECK(l.initHevc(1920,1088,depth));
    CHECK(l.bytes == (depth == 8 ? 182042624u : 211337216u));
    CHECK(l.arenaBytes() == (depth == 8 ? 182452224u : 211812352u));
    CHECK(vsmmu::sessionTablePages(l.arenaBytes()) == (depth == 8 ? 92u : 106u));
    const unsigned span = l.arenaBytes();
    // PSC adoption changes geometry/payload sizes, never reserved capacities.
    CHECK(l.hevcGeometry.configure(1920,1080,depth));
    l.find(Dpb,0)->size = l.hevcGeometry.dpb;
    CHECK(l.arenaBytes() == span);
    CHECK(l.init(1920,1088) && l.arenaBytes() == 146u * 1024 * 1024);
    CHECK(l.initHevc(1920,1088,depth) && l.arenaBytes() == span);
  }
  // Literal budgets independently calculated for the two scratch generations,
  // both inputs and N split DPB/RAW pairs. Each capacity has its own 16 KiB guard.
  static constexpr uint32_t bytes[2][7] = {
    {298041344,339918848,381796352,423673856,465551360,507428864,549306368},
    {365084672,423723008,482361344,540999680,599638016,658276352,716914688},
  };
  for (unsigned depth = 8; depth <= 10; depth += 2) {
    Layout full;
    CHECK(full.initHevc(3840,2176,depth));
    CHECK(full.bytes == (depth == 8 ? 652591104u : 770359296u));
    for (unsigned n = 4; n <= 10; ++n) {
      Layout l = full;
      l.used = l.bytes = 0;
      CHECK(l.add(Bitstream,0,kInputBytes,1) && l.add(Bitstream,1,kInputBytes,1) && l.add(Persist,0,422144,0));
      for (unsigned set = 0; set < 2; ++set)
        for (unsigned i = 0; i < 4; ++i) CHECK(l.add(scratchType[i],set,l.scratchSize(i,n),1));
      for (unsigned i = 0; i < n; ++i) CHECK(l.add(Dpb,i,l.dpbBytes(),2) && l.add(Raw,i,l.rawBytes(),2));
      CHECK(l.used == 11 + 2 * n && l.bytes == bytes[(depth - 8) / 2][n - 4]);
      verifyLayout(l);
      verifyArena(l);
    }
    CHECK(full.init(1920,1088) && !full.hevc && !full.hevcGeometry.width && full.arenaBytes() == 146u * 1024 * 1024);
    CHECK(full.initHevc(3840,2176,depth) && full.init() && !full.hevc && !full.hevcGeometry.width);
  }
  const uint32_t invalid[][3] = {
    {0,96,8},{160,0,8},{161,96,8},{160,95,10},{8194,4352,10},{8192,8194,10},
    {160,96,0},{160,96,9},{160,96,12},{UINT32_MAX,UINT32_MAX,10},{3840,2176,UINT32_MAX},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initHevc(3840,2176,10));
    CHECK(!l.initHevc(v[0],v[1],v[2]));
    CHECK(!l.hevc && !l.general && !l.used && !l.bytes && !l.hevcGeometry.width && !l.geometry.width);
  }
  for (bool hevc : {false,true}) {
    Layout l;
    l.hevc = hevc;
    const uint32_t limit = kArenaIovaBytes;
    CHECK(!l.arenaBytes());
    CHECK(!l.add(Raw,0,0,2) && !l.add(Raw,0,UINT32_MAX,2));
    CHECK(!l.used && !l.bytes);
    CHECK(l.add(Raw,0,limit - 16384,2));
    CHECK(l.bytes == limit && l.arenaBytes() == limit && !l.add(Raw,1,1,2) && l.used == 1);
    CHECK(!l.mapped((l.arenaBytes() - 16384) / 4096));
    l.bytes = UINT32_MAX;
    CHECK(!l.arenaBytes());
    CHECK(!l.add(Raw,1,4096,2) && l.used == 1 && l.bytes == UINT32_MAX);
    l.bytes = 0; l.used = kSlots;
    CHECK(!l.add(Raw,1,4096,2) && l.used == kSlots && !l.bytes);
  }
}
// VP9 (VP9-NATIVE-DESIGN.md section 3): the sizes re-expressed from the pinned iris_vpu_buffer.c formulas, verified
// against an independent transcription of the same source. The scratch generations hold BIN and LINE only, the inputs
// are the doubled 14,155,776, PERSIST is the fixed 9,268,992, and there is no COMV/NON_COMV/PARTIAL. References and the
// linear output reuse the verified HevcGeometry QC08C/QC10C/RAW formulas verbatim (the design's 3,215,360 DPB figure
// is superseded by the pinned-source formula the HEVC vectors already verify: 3,153,920 at 1080p8).
static void vp9Tests() {
  struct Vector { uint32_t w, h, depth, bin, line; };
  static constexpr Vector vectors[] = {
    {1280, 720, 8, 5652480, 259328},
    {1280, 736, 8, 5652480, 262400},
    {1600, 896, 8, 8601600, 327936},
    {1920, 1088, 8, 12533760, 406784},
    {1920, 1088, 10, 12533760, 406784},
    {3840, 2160, 8, 49766400, 935168},
    {3840, 2176, 8, 50135040, 938240},
  };
  CHECK(Vp9Geometry::PersistBytes == 9268992 && Vp9Geometry::InputBytes == 14155776);
  CHECK(Vp9Geometry::MaxN == 16 && Vp9Geometry::ScratchCount == 2);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initVp9(v.w, v.h, v.depth));
    const auto &g = l.vp9Geometry;
    CHECK(l.general && l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 16 && l.rawCount == 4 && l.scratchCount() == 2 && l.used == 27);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.bin == v.bin && g.line == v.line);
    CHECK(l.persistBytes() == 9268992);
    CHECK(l.find(Bitstream, 0) && l.find(Bitstream, 0)->capacity == 14155776 &&
          l.find(Bitstream, 1) && l.find(Bitstream, 1)->capacity == 14155776);
    CHECK(l.find(Persist, 0) && l.find(Persist, 0)->capacity == 9268992);
    CHECK(l.scratchSize(0, 9) == v.bin && l.scratchSize(1, 9) == v.line);
    CHECK(!l.scratchSize(2, 9) && !l.scratchSize(4, 9));
    CHECK(l.scratchBufType(0) == Bin && l.scratchBufType(1) == Line);
    // The two scratch generations are disjoint and complete; no COMV/NON_COMV/PARTIAL exists.
    for (unsigned i = 0; i < 2; ++i) {
      const Buffer *a = l.find(l.scratchBufType(i), 0), *b = l.find(l.scratchBufType(i), 1);
      CHECK(a && b && a->capacity == l.scratchSize(i, 9) && b->capacity == a->capacity && a->off != b->off);
    }
    CHECK(!l.find(Comv, 0) && !l.find(NonComv, 0) && !l.find(Partial, 0));
    CHECK(l.find(Raw, 3) && l.find(Dpb, 15) && !l.find(Raw, 4) && !l.find(Dpb, 16));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, v.depth));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088 && v.depth == 8)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the design's pinned 1080p8 output pair
    verifyLayout(l);
    CHECK(arenaRange(kArenaBase, l.arenaBytes()));
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.vp9Geometry.configure(v.w, v.h - 16, v.depth) && l.arenaBytes() == span && l.maxN() == 16);
    CHECK(l.init(1920, 1088) && !l.vp9 && l.general && !l.vp9Geometry.width);
    CHECK(l.initVp9(v.w, v.h, v.depth) && l.vp9 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.vp9 && !l.general && l.arenaBytes() == 54u * 1024 * 1024);
    CHECK(l.initHevc(1920, 1088, 10) && !l.vp9);
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {160, 95, 10}, {8194, 4352, 10}, {8192, 8194, 10},
    {160, 96, 0}, {160, 96, 9}, {160, 96, 12},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initVp9(1920, 1088, 8));
    CHECK(!l.initVp9(v[0], v[1], v[2]));
    CHECK(!l.vp9 && !l.general && !l.used && !l.bytes && !l.vp9Geometry.width);
  }
}

// AV1 (AV1-RESEARCH.md section 3): two 8 MiB inputs (no VP9 doubling), the fixed 1865728
// persist, the four-scratch generations BIN/COMV/LINE/PARTIAL (no NON_COMV), eleven DPB from
// the firmware minimum, four linear RAW, and HEVC's verified DPB/RAW formulas verbatim.
static void av1Tests() {
  struct Vector { uint32_t w, h, bin, comv, line, partial, partialCapacity, arena; };
  static constexpr Vector vectors[] = {
    {1280, 736, 5652480, 337920, 1773568, 1998848, 1998848, 69206016},
    {1920, 1088, 12533760, 760320, 2678272, 4628480, 4628480, 123731968},
    {3840, 2176, 50135040, 2872320, 5380608, 16818176, 17653760, 419430400},
  };
  CHECK(Av1Geometry::PersistBytes == 1865728 && Av1Geometry::InputBytes == 7077888);
  CHECK(Av1Geometry::MaxN == 11 && Av1Geometry::ScratchCount == 4);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initAv1(v.w, v.h, 8));
    const auto &g = l.av1Geometry;
    CHECK(l.general && l.av1 && !l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width && !l.vp9Geometry.width);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 11 && l.rawCount == 4 && l.scratchCount() == 4 && l.used == 26);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == 8);
    CHECK(g.bin == v.bin && g.line == v.line && g.partial == v.partial);
    CHECK(g.comvPerUnit == v.comv && l.scratchSize(1, 11) == v.comv * 11);
    CHECK(l.persistBytes() == 1865728);
    CHECK(l.find(Bitstream, 0) && l.find(Bitstream, 0)->capacity == kStreamInputBytes &&
          l.find(Bitstream, 1) && l.find(Bitstream, 1)->capacity == kStreamInputBytes);
    CHECK(l.find(Persist, 0) && l.find(Persist, 0)->capacity == 1865728);
    CHECK(l.scratchSize(0, 11) == v.bin && l.scratchSize(2, 11) == v.line && l.scratchSize(3, 11) == v.partial);
    CHECK(!l.scratchSize(4, 11));
    CHECK(l.scratchBufType(0) == Bin && l.scratchBufType(1) == Comv && l.scratchBufType(2) == Line && l.scratchBufType(3) == Partial);
    // The two scratch generations are disjoint and complete; no NON_COMV exists.
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(l.scratchBufType(i), 0), *b = l.find(l.scratchBufType(i), 1);
      const uint32_t size = l.scratchSize(i, 11);
      const uint32_t capacity = i == 3 ? v.partialCapacity : size;
      CHECK(a && b && a->capacity == capacity && b->capacity == capacity && a->off != b->off);
    }
    CHECK(!l.find(NonComv, 0));
    CHECK(l.find(Raw, 3) && l.find(Dpb, 10) && !l.find(Raw, 4) && !l.find(Dpb, 11));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, 8));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the pinned 1080p8 output pair, VP9 parity
    CHECK(l.arenaBytes() == v.arena);
    verifyLayout(l);
    CHECK(arenaRange(kArenaBase, l.arenaBytes()));
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.av1Geometry.configure(v.w, v.h - 16, 8) && l.arenaBytes() == span && l.maxN() == 11);
    CHECK(l.init(1920, 1088) && !l.av1 && l.general && !l.av1Geometry.width);
    CHECK(l.initAv1(v.w, v.h, 8) && l.av1 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.av1 && !l.general && l.arenaBytes() == 54u * 1024 * 1024);
    CHECK(l.initHevc(1920, 1088, 10) && !l.av1);
    CHECK(l.initVp9(1920, 1088, 8) && !l.av1);
  }
  // Depth 10 AV1 (P010 linear output, TP10-UBWC DPB): narrow (640x360, 640x384, 1920x1088), 4K (3840x2176),
  // and wide envelope edge (7680x4352, 8192x4352). Verify DPB covers the independently computed TP10-UBWC
  // footprint and its per-slot backing.
  struct TenCase { uint32_t w, h; bool singleRun; };
  for (const TenCase &c : {TenCase{160, 96, true}, TenCase{640, 360, true}, TenCase{640, 384, true},
                           TenCase{1920, 1088, true}, TenCase{3840, 2176, true},
                           TenCase{7680, 4352, false}, TenCase{8192, 4352, false}}) {
    Layout l;
    CHECK(l.initAv1(c.w, c.h, 10));
    const auto &g = l.av1Geometry;
    CHECK(l.general && l.av1 && !l.vp9 && !l.hevc && g.width == c.w && g.height == c.h && g.bitDepth == 10);
    HevcGeometry h10;
    CHECK(h10.configure(c.w, c.h, 10));
    CHECK(g.raw == h10.raw && g.dpb == h10.dpb && g.stride == h10.stride && g.scanlines == h10.scanlines && g.uvOffset == h10.uvOffset);
    // Independently compute the 4 KiB-aligned TP10-UBWC footprint.
    const uint32_t yStride = uint32_t(Av1Geometry::align(uint64_t(c.w) * 4 / 3, 256));
    const uint32_t yScanlines = uint32_t(Av1Geometry::align(c.h, 16));
    const uint32_t uvScanlines = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(c.h, 2), 16));
    const uint32_t metaY0 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(c.w, 48), 64));
    const uint32_t metaY1 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(c.h, 4), 16));
    const uint32_t metaUv0 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(c.w / 2, 24), 64));
    const uint32_t metaUv1 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(c.h / 2, 4), 16));
    const uint64_t tp10Bytes = Av1Geometry::align(uint64_t(metaY0) * metaY1, 4096) +
      Av1Geometry::align(uint64_t(yStride) * yScanlines, 4096) +
      Av1Geometry::align(uint64_t(metaUv0) * metaUv1, 4096) +
      Av1Geometry::align(uint64_t(yStride) * uvScanlines, 4096);
    CHECK(g.dpb == tp10Bytes);
    if (c.w == 3840 && c.h == 2176) {
      // Independent AV1 Main 10 vector: P010 linear capture and QC10C/TP10
      // reference strides, scanlines, metadata and total allocation.
      const auto s = Av1Geometry::tp10UbwcShape(c.w, c.h);
      Vp9Geometry vp9;
      CHECK(g.stride == 7680 && g.raw == 25067520 && g.dpb == 16818176);
      CHECK(s.yStride == 5120 && s.yScanlines == 2176 && s.uvStride == 5120 && s.uvScanlines == 1088);
      CHECK(s.metaYStride == 128 && s.metaYScanlines == 544 && s.metaUvStride == 128 && s.metaUvScanlines == 272);
      CHECK(s.bytes() == 16818176 && vp9.configure(c.w, c.h, 10) && vp9.dpb == g.dpb);
    }
    for (unsigned i = 0; i < l.maxN(); ++i)
      CHECK(l.find(Dpb, i) && l.find(Dpb, i)->capacity == tp10Bytes);
    if (c.singleRun) {
      CHECK(!l.split);
      verifyLayout(l);
      CHECK(arenaRange(kArenaBase, l.arenaBytes()));
    } else {
      CHECK(l.wide() && l.split != 0);
      ArenaIova banks;
      CHECK(banks.placeLayout(l) && banks.releaseLayout(l));
      CHECK(l.splitBanks(true) && banks.placeLayout(l) && banks.releaseLayout(l));
      Layout copyBank;
      CHECK(copyBank.initAv1(c.w, c.h, 10) && copyBank.splitBanks(false) && banks.placeLayout(copyBank) && banks.releaseLayout(copyBank));
    }
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {8194, 4352, 8}, {8192, 8194, 8},
    {0, 96, 10}, {160, 0, 10}, {161, 96, 10}, {8194, 4352, 10}, {8192, 8194, 10},
    {160, 96, 9}, {160, 96, 12}, {160, 96, 0},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initAv1(1920, 1088, 8));
    CHECK(!l.initAv1(v[0], v[1], v[2]));
    CHECK(!l.av1 && !l.general && !l.used && !l.bytes && !l.av1Geometry.width);
  }
}


// ------------------------------------------------------------------------------------------------------------------ 8K: two runs
// E4 + E6. A layout wider than 4096 takes Linux's bitstream slot; one too large for a range is two runs (non-pixel, pixel), each
// inside ONE range. 4K layouts stay one run, byte for byte. The 8K layouts are built directly (tests/Wide8k.h).
static void wideRunsTest() {
  using namespace wide8k;
  testram::bind();
  const uint32_t g = kArenaGranule;
  for (unsigned k = 0; k < kKinds; ++k) CHECK(agrees(Kind(k)));   // the table is the formulas', once configure() takes 8K
  // The run sizes (MiB) of a stream that states no DPB, with the above-4K bitstream slot.
  struct Row { Kind k; unsigned runs, run0, run1, n; };
  const Row rows[] = {
    {kAvc, 2, 964, 956, 16}, {kHevc8, 2, 1448, 956, 16}, {kHevc10, 2, 1448, 1398, 16},
    {kVp9p0, 1, 1376, 0, 16}, {kVp9p2, 2, 422, 1398, 16}, {kAv1, 1, 1518, 0, 11}};
  for (const Row &r : rows) {
    Layout l;
    CHECK(build(l, r.k) && l.maxN() == r.n && l.rawCount == 4 && l.wide());
    std::printf("8K %-15s N %2u: ", name(r.k), r.n);
    const Parts p = parts(l);
    CHECK(l.runs() == r.runs && l.runBytes(0) == r.run0 * kMiB);
    // The bitstream slot: Linux's 12.75 MiB above 4K (VP9 keeps its larger own slot), the AU cap does not move.
    const uint32_t slot = r.k == kVp9p0 || r.k == kVp9p2 ? 14155776u : 13369344u;
    CHECK(l.find(Bitstream, 0)->capacity == slot && l.find(Bitstream, 1)->capacity == slot);
    CHECK(l.arenaBytes() >= roundMiB2(p.nonPixel + p.pixel) && l.arenaBytes() <= roundMiB2(p.nonPixel + p.pixel) + 2 * g);
    if (r.runs == 1) {
      CHECK(!l.split && !l.base2 && l.arenaBytes() == r.run0 * kMiB && l.arenaBytes() <= kArenaIovaBytes);
      std::printf("one run %u MiB\n", r.run0);
      continue;
    }
    std::printf("two runs: non-pixel %u MiB + pixel %u MiB\n", r.run0, r.run1);
    CHECK(l.split == r.run0 * kMiB && !(l.split % g) && l.runBytes(1) == r.run1 * kMiB && l.arenaBytes() == l.runBytes(0) + l.runBytes(1));
    CHECK(roundMiB2(p.nonPixel) == l.runBytes(0) && roundMiB2(p.pixel) == l.runBytes(1));   // the independent sums
    CHECK(l.runBytes(0) <= kArenaIovaBytes && l.runBytes(1) <= kArenaIovaBytes && l.arenaBytes() <= kIovaWindowBytes);
    for (unsigned i = 0; i < l.used; ++i) {
      const Buffer &b = l.buf[i];
      const bool pixel = b.type == Dpb || b.type == Raw;
      const uint64_t end = b.off + ((uint64_t(b.capacity) + 16383) & ~16383ull) + 16384;
      CHECK(pixel ? b.off >= l.split : end <= l.split);   // a buffer and its guard stay in their own run
      CHECK(l.runOf(b.off) == (pixel ? 1u : 0u) && b.runOff == (pixel ? l.split : 0u));
    }
    CHECK(l.buf[0].off == 0 && l.find(Dpb, 0)->off == l.split);   // the first DPB opens the second run
    // The split is the first 2 MiB block after the last non-pixel buffer's guard.
    uint64_t last = 0;
    for (unsigned i = 0; i < l.used; ++i) if (l.buf[i].type != Dpb && l.buf[i].type != Raw) last = l.buf[i].off + ((uint64_t(l.buf[i].capacity) + 16383) & ~16383ull) + 16384;
    CHECK(l.split >= last && l.split - last < g);
  }
  // 4K and below: one run (the existing tests pin the sizes; here the E6 fields).
  {
    Layout l;
    CHECK(l.initHevc(3840, 2176, 10) && !l.wide() && !l.split && !l.base2 && l.runs() == 1 && l.arenaBytes() == 736 * kMiB);
    CHECK(l.find(Bitstream, 0)->capacity == kStreamInputBytes && l.runBytes(0) == 736 * kMiB && l.iovaAt(4096) == kArenaBase + 4096);
    CHECK(l.init(4096, 2176) && !l.wide() && !l.split && l.find(Bitstream, 1)->capacity == kStreamInputBytes && l.arenaBytes() == 536 * kMiB);
    CHECK(l.initVp9(4096, 2176, 8) && !l.wide() && !l.split && l.find(Bitstream, 0)->capacity == kInputBytesVp9);
    CHECK(l.initAv1(3840, 2176, 8) && !l.wide() && !l.split && l.find(Bitstream, 0)->capacity == kStreamInputBytes && l.arenaBytes() == 400 * kMiB);
    CHECK(l.init() && !l.wide() && !l.split && l.used == 141);
    CHECK(!l.splitRuns());   // a 4K layout never splits: its refusal is today's
  }
  // Placement alone on the window: the non-pixel run first in HIGH, the pixel run in LOW (HIGH's rest is too small); a layout that
  // fits one range stays one run.
  struct Alone { Kind k; uint32_t high, low; };
  for (const Alone &a : {Alone{kAvc, 964, 956}, Alone{kHevc8, 1448, 956}, Alone{kHevc10, 1448, 1398}, Alone{kVp9p2, 422, 1398},
                         Alone{kAv1, 1518, 0}, Alone{kVp9p0, 1376, 0}}) {
    Layout l;
    ArenaIova iova;
    CHECK(build(l, a.k) && iova.placeLayout(l));
    CHECK(l.base == kArenaBase && (a.low ? l.base2 == kIovaLowBase && l.split : !l.base2 && !l.split));
    CHECK(iova.usedMib(false) == a.high && iova.usedMib(true) == a.low);
    for (unsigned i = 0; i < l.used; ++i) {
      const Buffer &b = l.buf[i];
      CHECK(b.iova() == l.iovaAt(b.off) && (highRange(b.iova(), b.capacity) || lowRange(b.iova(), b.capacity)));
      CHECK(b.base == (b.off >= l.split && l.split ? l.base2 : l.base));
    }
    CHECK(iova.releaseLayout(l) && iova.usedMib(false) == 0 && iova.usedMib(true) == 0);
    CHECK(!iova.releaseLayout(l));   // nothing left to release
  }
  // Every page walked in its own run and absent from the other: the whole window is walked and holds exactly the layout's pages.
  for (Kind k : {kAvc, kVp9p2, kAv1}) {
    Layout l;
    ArenaIova iova;
    CHECK(build(l, k) && iova.placeLayout(l));
    const unsigned pages = l.arenaBytes() / 4096;
    std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages), pa(pages);
    for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
    for (unsigned i = 0; i < pages; ++i) pa[i] = kWin + 0x40000000ull + 4096ull * i;
    vsmmu::Tables t{words.data(), kWin + 0x2000000, vsmmu::kMaxSessionTablePages};
    CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
    const std::vector<uint64_t> clean = words;
    unsigned mapped = 0;
    CHECK(buildArena(t, l, pa.data(), &mapped));
    unsigned expected = 0;
    for (unsigned i = 0; i < pages; ++i) {
      const bool live = l.mapped(i);
      expected += live;
      CHECK(vsmmu::walk(t, l.iovaAt(i * 4096)) == (live ? pa[i] : 0));
    }
    CHECK(mapped == expected);
    unsigned walked = 0;   // the arena ranges of the window: nothing is mapped but the layout's own pages
    for (uint64_t iova = kArenaBase; iova < kIovaLimit; iova += 4096) walked += vsmmu::walk(t, uint32_t(iova)) != 0;
    for (uint64_t iova = kIovaLowBase; iova < kIovaBase; iova += 4096) walked += vsmmu::walk(t, uint32_t(iova)) != 0;
    CHECK(walked == expected);
    if (l.split) {   // a non-pixel page is not at the pixel run's IOVA and the reverse: the two runs name disjoint IOVA
      for (unsigned i = 0; i < l.used; ++i) {
        const Buffer &b = l.buf[i];
        const bool pixel = b.type == Dpb || b.type == Raw;
        const uint32_t otherBase = pixel ? l.base : l.base2, otherSpan = pixel ? l.runBytes(0) : l.runBytes(1);
        const uint32_t own = pixel ? l.base2 : l.base, ownOff = pixel ? b.off - l.split : b.off;
        CHECK(b.iova() == own + ownOff && !(b.iova() >= otherBase && b.iova() - otherBase < otherSpan));
        CHECK(vsmmu::walk(t, b.iova()) == pa[b.off / 4096] && vsmmu::walk(t, b.iova() + b.capacity - 1) == pa[(b.off + b.capacity - 1) / 4096] + (b.capacity - 1) % 4096);
        CHECK(!vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)));   // the invalid guard
      }
      for (unsigned r = 0; r < 2; ++r)   // each run's L2 entries link its own L3 pages, nothing past the run
        for (uint32_t off = 0; off < l.runBytes(r); off += g) {
          const uint32_t iova = l.runBase(r) + off;
          CHECK(words[vsmmu::arenaL2(iova) * 512 + ((iova >> 21) & 511u)] == vsmmu::tableDesc(t.pa + 4096ull * (vsmmu::arenaLeaf(iova) / 512)));
        }
    }
    CHECK(vsmmu::walk(t, kIovaBase) == uc[0] && vsmmu::walk(t, kIovaBase + kUcBytes) == kWin + 0x3000000);   // the UC hole is as before
    // A table too small for LOW cannot map a LOW run, and writes nothing.
    if (l.split) {
      vsmmu::Tables small{words.data(), t.pa, vsmmu::kHighOnlyTablePages};
      const auto before = words;
      CHECK(!buildArena(small, l, pa.data()) && words == before);
      CHECK(!unmapLayout(small, l) && words == before);
    }
    CHECK(unmapLayout(t, l) && words == clean);   // unmapping both runs restores the table, bit for bit
    for (unsigned i = 0; i < pages; ++i) CHECK(!vsmmu::walk(t, l.iovaAt(i * 4096)));
  }
  // Beside the live aerial 4K Main10 (736 MiB in HIGH, 796 MiB left there and all 1446 MiB of LOW): which 8K layouts place, and
  // that a half-placed one holds nothing. An 8K AVC or HEVC stream places there when its SPS states few pictures (here four).
  Layout aerial;
  CHECK(aerial.initHevc(3840, 2176, 10));
  struct Beside { Kind k; unsigned minDpb; bool places; uint32_t high, low; };
  for (const Beside &b : {Beside{kAvc, 0, false, 0, 0}, Beside{kHevc8, 0, false, 0, 0}, Beside{kAvc, 4, true, 0, 1274},
                          Beside{kHevc8, 4, true, 574, 940}, Beside{kAv1, 0, true, 716, 802}, Beside{kVp9p0, 0, true, 0, 1376}}) {
    ArenaIova iova;
    CHECK(iova.placeLayout(aerial) && aerial.base == kArenaBase);
    Layout l;
    CHECK(build(l, b.k, b.minDpb));
    const bool ok = iova.placeLayout(l);
    CHECK(ok == b.places);
    if (!b.places) {   // the non-pixel run took LOW, the pixel run found nothing: run 1 is released, the aerial is as it was
      CHECK(iova.usedMib(false) == 736 && iova.usedMib(true) == 0);
      continue;
    }
    CHECK(iova.usedMib(false) == 736 + b.high && iova.usedMib(true) == b.low);
    CHECK(l.base == kIovaLowBase && (b.high ? l.split && l.base2 == kArenaBase + 736 * kMiB : !l.split));
    // A third 4K Main10 places only when the 8K layout left HIGH alone; refused, it holds nothing.
    Layout third;
    CHECK(third.initHevc(3840, 2176, 10) && iova.placeLayout(third) == !b.high);
    if (!b.high) CHECK(third.base == kArenaBase + 736 * kMiB && iova.releaseLayout(third));
    CHECK(iova.usedMib(false) == 736 + b.high && iova.usedMib(true) == b.low);
    CHECK(iova.releaseLayout(l) && iova.usedMib(false) == 736 && iova.usedMib(true) == 0);
    CHECK(iova.releaseLayout(aerial) && iova.usedMib(false) == 0);
  }
  // A pixel run that finds no room releases the non-pixel run: LOW taken, HIGH free, the layout refused with nothing held.
  {
    ArenaIova iova;
    CHECK(iova.take(kArenaIovaBytes) == kArenaBase && iova.take(kLowIovaBytes) == kIovaLowBase && iova.release(kArenaBase, kArenaIovaBytes));
    Layout l;
    CHECK(build(l, kAvc) && !iova.placeLayout(l));
    CHECK(iova.usedMib(false) == 0 && iova.usedMib(true) == 1446);
    CHECK(build(l, kAvc) && !iova.placeLayout(l) && iova.take(kArenaIovaBytes) == kArenaBase);   // the whole of HIGH is still free
  }
  // The high-only table (a refused larger allocation): the 8K two-run layout is refused and nothing is held; a one-run layout
  // that fits HIGH is placed as ever.
  {
    ArenaIova iova;
    iova.tables(vsmmu::kHighOnlyTablePages);
    Layout l;
    CHECK(build(l, kAvc) && !iova.placeLayout(l) && iova.usedMib(false) == 0 && iova.usedMib(true) == 0);
    CHECK(build(l, kVp9p0) && iova.placeLayout(l) && l.base == kArenaBase && !l.split && iova.usedMib(false) == 1376);
    Layout again;
    CHECK(build(again, kVp9p0) && !iova.placeLayout(again) && iova.usedMib(false) == 1376 && iova.usedMib(true) == 0);
  }
  // placeRuns() refuses what no range holds: overlap, a run across the hole, a single-run layout.
  {
    Layout l;
    CHECK(build(l, kAvc));
    const uint32_t n1 = l.runBytes(0), n2 = l.runBytes(1);
    CHECK(!l.place(kArenaBase) && !l.placeRuns(kArenaBase, kArenaBase + g) && !l.placeRuns(kIovaBase - g, kArenaBase));
    CHECK(!l.placeRuns(kArenaBase, kIovaBase - 3 * g) && !l.placeRuns(kIovaLowBase - g, kIovaBase - n2) && !l.placeRuns(kArenaBase, kIovaLowBase + n2 - g));
    CHECK(l.placeRuns(kIovaBase - n1, kArenaBase) && l.base == kIovaBase - n1 && l.base2 == kArenaBase);   // either order, either range
    CHECK(l.buf[0].iova() == kIovaBase - n1 && l.find(Dpb, 0)->iova() == kArenaBase);
    Layout one;
    CHECK(build(one, kVp9p0) && !one.split && !one.placeRuns(kArenaBase, kIovaLowBase));   // a one-run layout is not placed as two
    CHECK(one.splitRuns() && one.split == 422 * kMiB && one.placeRuns(kArenaBase, kArenaBase + 422 * kMiB));   // both in HIGH, adjacent
    CHECK(one.find(Dpb, 0)->iova() == kArenaBase + 422 * kMiB && one.buf[0].iova() == kArenaBase);
    CHECK(!one.placeRuns(kArenaBase, kArenaBase + 421 * kMiB));   // overlapping by a block
  }
}

int main() {
  testram::bind();
  // The PA domain as VideoHw.h sees it: the three fixture pages accepted, every firmware address refused, unaligned refused.
  CHECK(arenaPagePa(testram::kRegion0Page) && arenaPagePa(testram::kRegion1Page) && arenaPagePa(testram::kTopPage));
  for (uint64_t pa : testram::kFirmwarePages) CHECK(!arenaPagePa(pa));
  CHECK(!arenaPagePa(testram::kRegion0Page + 1) && !arenaPagePa(testram::kRegion0Page + 4095));
  CHECK(dramTop() == 0xe00000000ull);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.init(v.w, v.h));
    CHECK(l.general && l.maxN() == 16 && l.rawCount == 4 && l.scratchCount() == 4 && l.used == 31);
    CHECK(l.geometry.width == v.w && l.geometry.height == v.h);
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4);
    CHECK(l.scratchSize(1,16) == v.comv16 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,21) && !l.scratchSize(4,4));
    CHECK(l.find(Raw,3) && l.find(Dpb,15) && !l.find(Raw,4) && !l.find(Dpb,16) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0), *b = l.find(scratchType[i],1);
      CHECK(a && b && a->capacity == l.scratchSize(i,16) && b->capacity == a->capacity);
      CHECK(a && b && a->off != b->off);
    }
    verifyLayout(l);
    CHECK(!l.hevc && arenaRange(kArenaBase, l.arenaBytes()));
    if (v.w == 1920) CHECK(l.bytes == 151126016); // every guard included
  }
  for (const auto &v : wideVectors) {
    Layout l;
    CHECK(l.init(v.w, v.h));
    CHECK(l.general && !l.hevc && l.avcWide && l.maxN() == 16 && l.rawCount == 4 && l.scratchCount() == 4 && l.used == 31);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 && !(l.arenaBytes() & 2097151));
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4 && l.scratchSize(1,10) == v.comv16);
    CHECK(l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(l.find(Raw,3) && l.find(Dpb,15) && !l.find(Raw,4) && !l.find(Dpb,16) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0);
      CHECK(a && a->capacity == l.scratchSize(i,16));
    }
    verifyLayout(l);
    verifyArena(l);
    CHECK(arenaRange(kArenaBase, l.arenaBytes()));
    // A PSC that adopts a smaller coded size keeps the wide aperture and cap of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.geometry.configure(v.w, 2160) && l.arenaBytes() == span && l.maxN() == 16);
  }
  {
    Layout l;
    CHECK(l.init(4096, 2176) && l.bytes == 560267264u && l.arenaBytes() == 562036736u);
    CHECK(l.init(3840, 2160) && l.bytes == 525926400u && l.arenaBytes() == 526385152u);
    CHECK(l.init(1920, 1088) && !l.avcWide && l.maxN() == 16 && l.arenaBytes() == 146u * 1024 * 1024);
    CHECK(l.init(1920, 1104) && l.avcWide && l.maxN() == 16);
    CHECK(l.initHevc(3840, 2176, 10) && !l.avcWide && l.init() && !l.avcWide);
  }
  // The SPS's DPB sizes the pool: four pictures more, between eight and twenty.
  for (const auto &[stated, held] : {std::pair{0u,16u},{1u,8u},{4u,8u},{5u,9u},{8u,12u},{16u,20u},{17u,20u}}) {
    Layout l;
    l.minDpb = stated;
    CHECK(l.initHevc(1920, 1088, 8) && l.dpbCount == held && l.rawCount == 4);
    CHECK(l.init(1920, 1088) && l.dpbCount == held && l.rawCount == 4);
    CHECK(l.initAv1(1920, 1088, 8) && l.dpbCount == 11);
  }
  Layout legacy;
  CHECK(legacy.init() && !legacy.general && legacy.used == 141 && legacy.bytes == 56623104);
  CHECK(legacy.maxN() == 64 && legacy.scratchCount() == 5 && legacy.find(Partial,1));
  CHECK(legacy.rawBytes() == 147456 && legacy.dpbBytes() == 155648 && legacy.uvOffset() == 98304);
  verifyLayout(legacy);
  verifyArena(legacy);
  const uint32_t invalid[][2] = {{0,96},{160,0},{161,96},{160,95},{8194,4352},{8192,8194},{UINT32_MAX,UINT32_MAX}};
  for (const auto &v : invalid) {
    CHECK(!legacy.init(v[0],v[1]));
    CHECK(!legacy.general && !legacy.used && !legacy.bytes && !legacy.geometry.width);
  }
  CHECK(legacy.init(1920,1088) && legacy.init() && !legacy.general && legacy.bytes == 56623104);
  hevcTests();
  vp9Tests();
  av1Tests();
  residentArenaTest();
  invalidTableRangeTest();
  main10PageTableTest();
  wideIovaTest();
  rungIovaTest();
  fourWideArenasTest();
  scatteredArenaTest();
  wideRunsTest();
  CHECK(adoptedArenas > 0);   // the adopted low bank backed at least one arena
  std::printf("geometry: %s (%u failures, %u arenas also covered adopted region0 pages)\n", failures ? "FAIL" : "PASS", failures, adoptedArenas);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
