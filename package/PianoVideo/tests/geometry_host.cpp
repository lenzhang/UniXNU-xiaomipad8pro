// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Geometry vectors include padding-heavy small pictures and the cropped 1080
// allocation. Check capacities, the two scratch generations and DMA guard gaps.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. geometry_host.cpp -o /tmp/video_geometry_host && /tmp/video_geometry_host
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "VideoMixedArena.h"
#include "RamModel.h"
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
// AVC-4K.md: above 1920x1088 the layout holds kWideAvcMaxN (10) pictures in the 768 MiB aperture. Values from the pinned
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
  CHECK(tableCount == vsmmu::kArenaTableStart + (l.hevc || l.avcWide ? (l.bytes + 2097151) / 2097152 : 128));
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
  for (uint64_t good : {testram::kRegion0Page, testram::kRegion0Page + 4096, testram::kRegion1Page, testram::kTopPage, 0xdfffff000ull}) {
    pages[last] = good;
    CHECK(buildArena(t, l, pages.data()));
    CHECK(vsmmu::walk(t, kArenaBase + last * 4096) == good);
  }
  // Firmware memory is refused wherever a gate looks: the video carve-out, cdsp, the splash, region1's holes, the DDR gap,
  // the top, an unaligned address.
  for (uint64_t bad : {saved + 1, testram::kRegion0Page + 1, 0x9c300000ull /* the video carve-out */, 0x9d200000ull /* cdsp */,
                       0xfc800000ull /* the splash */, 0x8af700000ull, 0x8b8000000ull /* region1 holes */, 0x100000000ull /* the DDR gap */,
                       kXnuDramEnd, 0xa7600000ull /* an EFI runtime slab: held, not adopted */}) {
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
  constexpr unsigned tableCount = vsmmu::kSessionTablePages;
  std::vector<uint64_t> words(tableCount * 512), pages(kAvcArenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = kXnuDramBase + 0x100000000ull + i * 4096ull;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  const uint64_t scratch = kXnuDramBase + 0x3000000;
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), scratch));
  Layout layout;
  CHECK(layout.init(1920,1088));
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
  layout.buf[0].queued = layout.buf[0].readonly = layout.buf[0].pendingRelease = true;
  const uint64_t queuePage = vsmmu::walk(t,kIovaBase);
  const std::vector<uint64_t> links(words.begin(),words.begin()+vsmmu::kTablePages*512);
  CHECK(layout.initHevc(1920,1088,10));
  CHECK(layout.arenaBytes() == 188 * 1024 * 1024);
  CHECK(!layout.buf[0].queued && !layout.buf[0].readonly && !layout.buf[0].pendingRelease);
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
  CHECK(std::equal(links.begin(),links.end(),words.begin()));
  CHECK(vsmmu::walk(t,kIovaBase) == queuePage);
  for (unsigned i = 0; i < pages.size(); ++i)
    CHECK(vsmmu::walk(t,kArenaBase+i*4096) == (layout.mapped(i) ? pages[i] : 0));
  CHECK(layout.init(1920,1088));
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
}
static void wideReservationTest() {
  Layout layout;
  const uint32_t bytes = mixedArenaLayout(layout);
  CHECK(bytes == 684 * 1024 * 1024 && bytes == layout.arenaBytes() && bytes == kWideReservationBytes);
  CHECK(wideReservationHeld(bytes) && wideReservationHeld(bytes + (2u << 20)) && !wideReservationHeld(kAvcArenaBytes) && !wideReservationHeld(0));
}
static void mixedPageTableTest() {
  Layout layout;
  const uint32_t bytes = mixedArenaLayout(layout);
  CHECK(bytes == 684 * 1024 * 1024 && bytes == layout.arenaBytes() && bytes == kWideReservationBytes);
  const unsigned count = bytes / 4096;
  const unsigned tables = vsmmu::sessionTablePages(bytes);
  std::vector<uint64_t> words(tables * 512), pages(count), uc(vsmmu::kUcPages);
  // The reservation's pages as the VM hands them out on the unified plan: adopted region0 pages (the 402 MiB run holds 100 MiB
  // at most), then window pages two at a time (scattered). One whole reservation built through the same guarded page-table
  // build as the boot check.
  constexpr unsigned lowPages = unsigned((0xa3500000ull - testram::kRegion0Page) / 4096);
  for (unsigned i = 0; i < count; ++i)
    pages[i] = i < lowPages ? testram::kRegion0Page + i * 4096ull : kWin + 0x10000000ull + 8192ull * (i - lowPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, tables};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
  std::vector<uint64_t> golden(pages);
  CHECK(buildArena(t, layout, golden.data(), bytes));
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
  for (uint64_t bad : {0x9c300000ull, 0x9d200000ull, 0xfc800000ull, 0x8b8000000ull, pages[at] + 1})
    { pages[at] = bad; CHECK(!buildArena(t, layout, pages.data(), bytes)); }
  pages[at] = saved;
  CHECK(buildArena(t, layout, pages.data(), bytes));
  const uint64_t across[] = {pages[at - 1], pages[at]};   // an adopted page and a window page
  // The table storage: the adopted run's pages and the window's top both hold it; firmware memory and the top do not.
  const uint64_t tablePa = t.pa;
  for (uint64_t good : {testram::kRegion0Page, kWin + 0x40000000ull, 0xe00000000ull - uint64_t(tables) * 4096})
    { t.pa = good; CHECK(vsmmu::validTableStorage(t)); }
  for (uint64_t bad : {0x9d200000ull, 0xfc800000ull, 0x8b8000000ull, 0xe00000000ull - 4096, tablePa + 1})
    { t.pa = bad; CHECK(!buildArena(t, layout, pages.data(), bytes) && !vsmmu::validTableStorage(t)); }
  t.pa = tablePa;
  CHECK(vsmmu::validTableStorage(t));

  uint64_t alias[1024] = {};
  const auto physical = [&](const volatile uint64_t *address) { return across[(address - alias) / 512]; };
  int failedPage;
  uint64_t resolved;
  CHECK(!mixedAliasFailure(alias, across, 2, physical, [] {}, failedPage, resolved) && failedPage == -1 && !resolved);
  alias[0] = 0;
  const char *translation = mixedAliasFailure(alias, across, 2, [&](const volatile uint64_t *) { return across[0]; }, [] {}, failedPage, resolved);
  CHECK(translation && !strcmp(translation, "alias-translation") && failedPage == 1 && resolved == across[0]);
  CHECK(alias[0] == 0); // failed translation check did not touch the alias
  // Replay every golden page through an independent copyback-alias VA model: the reservation spans the adopted run and the window.
  std::vector<uint64_t> view(bytes / sizeof(uint64_t));
  const auto mapped = [&](const volatile uint64_t *va) {
    return pages[unsigned((va - view.data()) / 512)];
  };
  CHECK(!mixedAliasFailure(view.data(), golden.data(), count, mapped, [] {}, failedPage, resolved));
  CHECK(failedPage == -1 && resolved == 0);
  const auto partial = [&](const volatile uint64_t *va) { return va == view.data() ? golden[0] : uint64_t(0); };
  translation = mixedAliasFailure(view.data(), golden.data(), count, partial, [] { CHECK(false); }, failedPage, resolved);
  CHECK(translation && !strcmp(translation, "alias-translation") && failedPage == 1 && resolved == 0);
  unsigned syncs = 0;
  const char *pattern = mixedAliasFailure(alias, across, 2, physical, [&] { if (++syncs == 1) alias[512] ^= 1; }, failedPage, resolved);
  CHECK(pattern && !strcmp(pattern, "alias-pattern") && failedPage == 1);
  CHECK(syncs == 2 && alias[0] == 0 && alias[512] == 0);
}
static void wideIovaTest() {
  Layout first, second;
  CHECK(first.initHevc(3840, 2176, 10) && second.initHevc(3840, 2176, 10));
  ArenaIova iova;
  CHECK(first.place(iova.take(first.arenaBytes())) && first.base == kArenaBase);
  CHECK(second.place(iova.take(second.arenaBytes())) && second.base == first.base + first.arenaBytes());
  CHECK(second.base < 0xc0000000 && second.base + second.arenaBytes() > 0xc0000000);
  CHECK(iova.take(first.arenaBytes()) == 0);
  CHECK(!iova.release(second.base + kArenaGranule, second.arenaBytes() - kArenaGranule));
  CHECK(!second.place(uint32_t(kIovaLimit) - kArenaGranule));
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages);
  std::vector<uint64_t> firstPa(first.arenaBytes() / 4096), secondPa(second.arenaBytes() / 4096);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + i * 4096ull;
  for (unsigned i = 0; i < firstPa.size(); ++i) firstPa[i] = kWin + 0x40000000 + 8192ull * i;
  for (unsigned i = 0; i < secondPa.size(); ++i) secondPa[i] = kWin + 0x40001000 + 8192ull * i;
  vsmmu::Tables t{words.data(), kWin + 0x2000000, vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kWin + 0x3000000));
  CHECK(buildArena(t, first, firstPa.data()) && buildArena(t, second, secondPa.data()));
  const auto walk = [&](const Layout &layout, const std::vector<uint64_t> &pa) {
    for (unsigned i = 0; i < pa.size(); ++i)
      CHECK(vsmmu::walk(t, layout.base + 4096 * i) == (layout.mapped(i) ? pa[i] : 0));
  };
  walk(first, firstPa);
  walk(second, secondPa);
  CHECK(!vsmmu::walk(t, second.base + second.arenaBytes()) && !vsmmu::walk(t, kIovaLimit));
  CHECK(unmapArena(t, first.base, first.arenaBytes()) && iova.release(first.base, first.arenaBytes()));
  for (unsigned i = 0; i < firstPa.size(); ++i)
    CHECK(!vsmmu::walk(t, first.base + i * 4096));
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
  walk(second, secondPa);
  CHECK(iova.take(first.arenaBytes()) == first.base);
}

static void hevcTests() {
  CHECK(kAvcArenaBytes == 256 * 1024 * 1024 && kArenaBytes == 768 * 1024 * 1024);
  CHECK(kArenaPages == 196608 && vsmmu::kSessionTablePages == 133 && vsmmu::kMaxSessionTablePages == 771);
  CHECK(vsmmu::sessionTablePages(kAvcArenaBytes) == 133 && vsmmu::sessionTablePages(kArenaBytes) == 389);
  CHECK(!vsmmu::sessionTablePages(0) && !vsmmu::sessionTablePages(1));
  CHECK(!vsmmu::sessionTablePages(kArenaIovaBytes + kArenaGranule) && !vsmmu::sessionTablePages(UINT32_MAX));
  CHECK(kArenaBase + kArenaBytes == 0xb0400000);
  for (const auto &v : hevcVectors) {
    Layout l;
    CHECK(l.initHevc(v.w, v.h, v.depth));
    const auto &g = l.hevcGeometry;
    CHECK(l.general && l.hevc && !l.geometry.width && l.arenaLimit() == kArenaBytes);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152);
    CHECK(!(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 10 && l.scratchCount() == 4 && l.used == 31);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.stride == v.stride && g.scanlines == v.rows && g.comvPerPicture == v.motion);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.motion * 4 + 512);
    CHECK(l.scratchSize(1,10) == v.motion * 10 + 512 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,11) && !l.scratchSize(4,4));
    CHECK(l.find(Persist,0) && l.find(Persist,0)->capacity == 422144);
    CHECK(l.find(Raw,9) && l.find(Dpb,9) && !l.find(Raw,10) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0), *b = l.find(scratchType[i],1);
      CHECK(a && b && a->capacity == l.scratchSize(i,10) && b->capacity == a->capacity && a->off != b->off);
    }
    verifyLayout(l);
    verifyArena(l);
  }
  // The admitted 1080p budgets include all Ncap10 buffers and invalid guards,
  // not the stream's SPS minimum or the first PSC's possibly smaller N.
  for (unsigned depth : {8u,10u}) {
    Layout l;
    CHECK(l.initHevc(1920,1088,depth));
    CHECK(l.bytes == (depth == 8 ? 154255360u : 196034560u));
    CHECK(l.arenaBytes() == (depth == 8 ? 155189248u : 197132288u));
    CHECK(vsmmu::sessionTablePages(l.arenaBytes()) == (depth == 8 ? 79u : 99u));
    const unsigned span = l.arenaBytes();
    // PSC adoption changes geometry/payload sizes, never reserved capacities.
    CHECK(l.hevcGeometry.configure(1920,1080,depth));
    l.find(Dpb,0)->size = l.hevcGeometry.dpb;
    CHECK(l.arenaBytes() == span);
    CHECK(l.init(1920,1088) && l.arenaBytes() == kAvcArenaBytes);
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
    CHECK(full.bytes == bytes[(depth - 8) / 2][6]);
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
    CHECK(full.init(1920,1088) && !full.hevc && !full.hevcGeometry.width && full.arenaBytes() == kAvcArenaBytes);
    CHECK(full.initHevc(3840,2176,depth) && full.init() && !full.hevc && !full.hevcGeometry.width);
  }
  const uint32_t invalid[][3] = {
    {0,96,8},{160,0,8},{161,96,8},{160,95,10},{3842,2176,10},{3840,2178,10},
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
    const uint32_t limit = l.arenaLimit();
    if(hevc) CHECK(!l.arenaBytes());
    CHECK(!l.add(Raw,0,0,2) && !l.add(Raw,0,UINT32_MAX,2));
    CHECK(!l.used && !l.bytes);
    CHECK(l.add(Raw,0,limit - 16384,2));
    CHECK(l.bytes == limit && l.arenaBytes() == limit && !l.add(Raw,1,1,2) && l.used == 1);
    CHECK(!l.mapped((l.arenaBytes() - 16384) / 4096));
    l.bytes = UINT32_MAX;
    if(hevc) CHECK(!l.arenaBytes());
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
  CHECK(Vp9Geometry::MaxN == 9 && Vp9Geometry::ScratchCount == 2);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initVp9(v.w, v.h, v.depth));
    const auto &g = l.vp9Geometry;
    CHECK(l.general && l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 9 && l.scratchCount() == 2 && l.used == 25);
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
    CHECK(l.find(Raw, 8) && l.find(Dpb, 8) && !l.find(Raw, 9) && !l.find(Dpb, 9));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, v.depth));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088 && v.depth == 8)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the design's pinned 1080p8 output pair
    verifyLayout(l);
    // The whole VP9 layout, guards included, sits inside the 684 MiB region0 reservation.
    Layout r;
    const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 684u * 1024 * 1024 && l.arenaBytes() <= reserved);
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.vp9Geometry.configure(v.w, v.h - 16, v.depth) && l.arenaBytes() == span && l.maxN() == 9);
    CHECK(l.init(1920, 1088) && !l.vp9 && l.general && !l.vp9Geometry.width);
    CHECK(l.initVp9(v.w, v.h, v.depth) && l.vp9 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.vp9 && !l.general && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.initHevc(1920, 1088, 10) && !l.vp9);
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {160, 95, 10}, {4098, 2176, 10}, {4096, 2178, 10},
    {160, 96, 0}, {160, 96, 9}, {160, 96, 12},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initVp9(1920, 1088, 8));
    CHECK(!l.initVp9(v[0], v[1], v[2]));
    CHECK(!l.vp9 && !l.general && !l.used && !l.bytes && !l.vp9Geometry.width);
  }
}

// AV1 (AV1-RESEARCH.md section 3): two 7077888-byte inputs (no VP9 doubling), the fixed
// 1865728 persist, the four-scratch generations BIN/COMV/LINE/PARTIAL (no NON_COMV), eleven
// DPB/RAW pairs from the firmware minimum, HEVC's verified DPB/RAW formulas verbatim, and
// the whole reserved layout inside the 684 MiB region0 reservation - the wide 4K span
// computed from Av1Geometry::arenaBytes is the same budget the admission gate checks.
static void av1Tests() {
  struct Vector { uint32_t w, h, bin, comv, line, partial, partialCapacity; };
  static constexpr Vector vectors[] = {
    {1280, 736, 5652480, 337920, 1773568, 1998848, 1998848},
    {1920, 1088, 12533760, 760320, 2678272, 4628480, 4628480},
    {3840, 2176, 50135040, 2872320, 5380608, 16818176, 17653760},
  };
  CHECK(Av1Geometry::PersistBytes == 1865728 && Av1Geometry::InputBytes == 7077888);
  CHECK(Av1Geometry::MaxN == 11 && Av1Geometry::ScratchCount == 4);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initAv1(v.w, v.h, 8));
    const auto &g = l.av1Geometry;
    CHECK(l.general && l.av1 && !l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width && !l.vp9Geometry.width);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 11 && l.scratchCount() == 4 && l.used == 33);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == 8);
    CHECK(g.bin == v.bin && g.line == v.line && g.partial == v.partial);
    CHECK(g.comvPerUnit == v.comv && l.scratchSize(1, 11) == v.comv * 11);
    CHECK(l.persistBytes() == 1865728);
    CHECK(l.find(Bitstream, 0) && l.find(Bitstream, 0)->capacity == 7077888 &&
          l.find(Bitstream, 1) && l.find(Bitstream, 1)->capacity == 7077888);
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
    CHECK(l.find(Raw, 10) && l.find(Dpb, 10) && !l.find(Raw, 11) && !l.find(Dpb, 11));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, 8));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the pinned 1080p8 output pair, VP9 parity
    // The computed span the admission gate checks is exactly this layout's reservation.
    CHECK(Av1Geometry::arenaBytes(v.w, v.h, 11) == l.arenaBytes());
    verifyLayout(l);
    // The whole AV1 layout, guards included, sits inside the 684 MiB region0 reservation.
    Layout r;
    const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 684u * 1024 * 1024 && l.arenaBytes() <= reserved);
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.av1Geometry.configure(v.w, v.h - 16, 8) && l.arenaBytes() == span && l.maxN() == 11);
    CHECK(l.init(1920, 1088) && !l.av1 && l.general && !l.av1Geometry.width);
    CHECK(l.initAv1(v.w, v.h, 8) && l.av1 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.av1 && !l.general && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.initHevc(1920, 1088, 10) && !l.av1);
    CHECK(l.initVp9(1920, 1088, 8) && !l.av1);
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {4098, 2176, 8}, {4096, 2178, 8},
    {160, 96, 10}, {160, 96, 9}, {160, 96, 12}, {160, 96, 0},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initAv1(1920, 1088, 8));
    CHECK(!l.initAv1(v[0], v[1], v[2]));
    CHECK(!l.av1 && !l.general && !l.used && !l.bytes && !l.av1Geometry.width);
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
    CHECK(l.general && l.maxN() == 16 && l.scratchCount() == 4 && l.used == 43);
    CHECK(l.geometry.width == v.w && l.geometry.height == v.h);
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4);
    CHECK(l.scratchSize(1,16) == v.comv16 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,17) && !l.scratchSize(4,4));
    CHECK(l.find(Raw,15) && l.find(Dpb,15) && !l.find(Raw,16) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0), *b = l.find(scratchType[i],1);
      CHECK(a && b && a->capacity == l.scratchSize(i,16) && b->capacity == a->capacity);
      CHECK(a && b && a->off != b->off);
    }
    verifyLayout(l);
    CHECK(!l.hevc && l.arenaBytes() == kAvcArenaBytes);
    if (v.w == 1920) CHECK(l.bytes == 186449920); // 177.8125 MiB, including every guard
  }
  for (const auto &v : wideVectors) {
    Layout l;
    CHECK(l.init(v.w, v.h));
    CHECK(l.general && !l.hevc && l.avcWide && l.maxN() == kWideAvcMaxN && l.scratchCount() == 4 && l.used == 31);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 && !(l.arenaBytes() & 2097151));
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4 && l.scratchSize(1,10) == v.comv16);
    CHECK(l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(l.find(Raw,9) && l.find(Dpb,9) && !l.find(Raw,10) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0);
      CHECK(a && a->capacity == l.scratchSize(i,10));
    }
    verifyLayout(l);
    verifyArena(l);
    // One session at a time: the widest AVC layout fits the reservation that the Main10 one sizes.
    Layout r; const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 684u * 1024 * 1024 && l.arenaBytes() <= reserved);
    // A PSC that adopts a smaller coded size keeps the wide aperture and cap of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.geometry.configure(v.w, 2160) && l.arenaBytes() == span && l.maxN() == kWideAvcMaxN);
  }
  {
    Layout l;
    CHECK(l.init(4096, 2176) && l.bytes == 502104064u && l.arenaBytes() == 503316480u);   // N 16 would be 718274560: over 684 MiB
    CHECK(l.init(3840, 2160) && l.bytes == 471203840u && l.arenaBytes() == 471859200u);
    CHECK(l.init(1920, 1088) && !l.avcWide && l.maxN() == 16 && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.init(1920, 1104) && l.avcWide && l.maxN() == kWideAvcMaxN);
    CHECK(l.initHevc(3840, 2176, 10) && !l.avcWide && l.init() && !l.avcWide);
  }
  Layout legacy;
  CHECK(legacy.init() && !legacy.general && legacy.used == 141 && legacy.bytes == 56623104);
  CHECK(legacy.maxN() == 64 && legacy.scratchCount() == 5 && legacy.find(Partial,1));
  CHECK(legacy.rawBytes() == 147456 && legacy.dpbBytes() == 155648 && legacy.uvOffset() == 98304);
  verifyLayout(legacy);
  verifyArena(legacy);
  const uint32_t invalid[][2] = {{0,96},{160,0},{161,96},{160,95},{4098,2176},{4096,2178},{UINT32_MAX,UINT32_MAX}};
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
  wideReservationTest();
  mixedPageTableTest();
  wideIovaTest();
  CHECK(adoptedArenas > 0);   // the adopted low bank backed at least one arena
  std::printf("geometry: %s (%u failures, %u arenas also covered adopted region0 pages)\n", failures ? "FAIL" : "PASS", failures, adoptedArenas);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
