// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Direct output (VideoDirect.h): the layout predicate against CoreVideo's measured layouts, the leaf retargeting walked as
// the SMMU would, and the slot choice.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include direct_host.cpp -o /tmp/direct_host && /tmp/direct_host
#include <cstdio>
#include <cstring>
#include <vector>
#include "VideoDirect.h"
#include "vt/PianoVideoVTContract.h"
#include "RamModel.h"
#include "VideoDecodeControls.h"
#include "Wide8k.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures = 0;
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)

static DirectSurface surface(uint64_t size, uint64_t p0, uint64_t s0, uint64_t p1, uint64_t s1)
{
  DirectSurface s;
  s.size = size; s.offset[0] = p0; s.stride[0] = s0; s.offset[1] = p1; s.stride[1] = s1;
  return s;
}

static void attributeTests()
{
  // The VPU's stride alignment and scanline count (VideoGeometry.h) as CoreVideo attributes.
  for (uint32_t depth : {8u, 10u})
    for (uint32_t h : {240u, 256u, 720u, 1080u, 1088u, 2160u}) {
      const uint32_t w = 3840 >= h * 16 / 9 ? ((h * 16 / 9 + 1) & ~1u) : 3840;
      const DirectAttributes a = directAttributes(w, h, w, h, depth);
      HevcGeometry g;
      CHECK(g.configure(w, h, depth));
      CHECK(a.planeAlignment == 4096 && a.bytesPerRowAlignment == (depth == 10 ? 256u : 128u));
      CHECK(h + a.extendedPixelsBottom == g.scanlines && g.stride % a.bytesPerRowAlignment == 0);
      // Plane 0 of height + extension rows is a 4 KiB multiple, so PlaneAlignment 4096 adds nothing between the planes.
      CHECK((uint64_t(g.stride) * g.scanlines) % 4096 == 0 && g.uvOffset == g.stride * g.scanlines);
    }
  AvcGeometry avc;
  CHECK(avc.configure(1920, 1080) && 1080 + directAttributes(1920, 1080, 1920, 1088, 8).extendedPixelsBottom == avc.scanlines && avc.stride % 128 == 0);

  // The size cases of onepluspad-2pro-macos c5dee36f drivers/soc/video/tests/direct_host.cpp (BSD-2-Clause-Patent; UPSTREAM),
  // with our allocation: 0 for whole pages, else plane 0's 4096 bytes and the RAW buffer the VPU is given.
  const struct { uint32_t w, h, codedW, codedH, depth, bottom, right, allocation; } cases[] = {
    {320, 240, 320, 240, 8, 16, 0, 0},
    {640, 480, 640, 480, 8, 0, 0, 466944},
    {854, 480, 864, 480, 8, 0, 0, 651264},
    {1600, 900, 1600, 912, 8, 28, 0, 2322432},
    {3440, 1440, 3456, 1440, 8, 0, 0, 7471104},
    {1280, 720, 1280, 720, 8, 16, 0, 0},
    {1920, 1080, 1920, 1088, 8, 8, 0, 0},
    {1920, 1080, 1920, 1088, 10, 8, 0, 0},
    {2560, 1440, 2560, 1440, 10, 0, 0, 0},
    {3840, 2160, 3840, 2160, 8, 16, 0, 0},
    {3840, 2160, 3840, 2160, 10, 16, 0, 0},
    {7680, 4320, 7680, 4320, 10, 0, 0, 0},
    {1280, 720, 1344, 768, 8, 48, 64, 0},
    {1920, 1080, 1920, 1120, 10, 40, 0, 0},
  };
  for (const auto &c : cases) {
    const DirectAttributes a = directAttributes(c.w, c.h, c.codedW, c.codedH, c.depth);
    HevcGeometry g;
    CHECK(g.pictureLayout(c.codedW, c.codedH, c.depth));
    CHECK(a.extendedPixelsBottom == c.bottom && a.extendedPixelsRight == c.right && a.allocationBytes == c.allocation);
    CHECK(!a.allocationBytes || a.allocationBytes == 4096 + g.raw);
  }

  // Every coded size: CoreVideo's stride for width + right is the VPU's, height + bottom its scanlines, and a surface of the
  // size asked for plans in place with plane 0 at 4096 (or at 0), the whole RAW buffer and nothing past it.
  unsigned partial = 0;
  for (uint32_t depth : {8u, 10u})
    for (uint32_t codedW = 96; codedW <= 8192; codedW += 16)
      for (uint32_t codedH = 96; codedH <= 4352; codedH += 16)
        for (uint32_t crop : {0u, 10u, 64u}) {
          if (codedW < 96 + crop || codedH < 96 + crop) continue;
          const uint32_t w = codedW - crop, h = codedH - crop, sample = depth == 10 ? 2 : 1;
          const DirectAttributes a = directAttributes(w, h, codedW, codedH, depth);
          HevcGeometry g, native;
          bool ok = g.pictureLayout(codedW, codedH, depth);
          // PianoVideo.cpp rounds the coded size of HEVC, VP9 and AV1 up to 32 before the layout: the same picture.
          ok = ok && native.pictureLayout((codedW + 31) & ~31u, (codedH + 31) & ~31u, depth) && native.stride == g.stride &&
            native.scanlines == g.scanlines && native.raw == g.raw;
          const uint32_t row = a.bytesPerRowAlignment, picture = g.stride * g.scanlines * 3 / 2;
          ok = ok && (((w + a.extendedPixelsRight) * sample + row - 1) & ~(row - 1)) == g.stride && h + a.extendedPixelsBottom == g.scanlines;
          ok = ok && (a.allocationBytes ? a.allocationBytes == 4096 + g.raw && picture < g.raw : picture == g.raw);
          for (uint64_t p0 : {uint64_t(0), uint64_t(4096)}) {
            const uint64_t size = a.allocationBytes ? a.allocationBytes : p0 + picture;
            const DirectPlan p = directPlan(surface(size, p0, g.stride, p0 + g.uvOffset, g.stride), g.stride, g.scanlines, g.raw);
            ok = ok && p.reason == CopyReason::None && p.offset == p0 && uint64_t(p.pages) * 4096 == g.raw && p0 + g.raw <= size;
          }
          if (a.allocationBytes) {
            ++partial;
            // One byte less, or the RAW size without plane 0's offset, is still refused: no short mapping.
            for (uint64_t size : {uint64_t(a.allocationBytes) - 1, uint64_t(g.raw)})
              ok = ok && directPlan(surface(size, 4096, g.stride, 4096 + g.uvOffset, g.stride), g.stride, g.scanlines, g.raw).refused;
          }
          if (!ok) { CHECK(!"attributes for a coded size"); std::printf("  coded %ux%u crop %u depth %u\n", codedW, codedH, crop, depth); return; }
        }
  CHECK(partial);
  std::printf("direct_host: %u coded size and crop pairs end inside a page\n", partial);
}

// The dictionary itself (Dpba): what it carries in each mode, and that the widest one fits the endpoint's 640-byte message.
static void dictionaryTests()
{
  const auto has = [](const uint8_t *b, uint32_t n, const char *name) {
    const size_t length = std::strlen(name);
    for (uint32_t i = 0; i + length <= n; ++i) if (!std::memcmp(b + i, name, length)) return true;
    return false;
  };
  const auto write = [](uint32_t w, uint32_t h, uint32_t codedW, uint32_t codedH, uint32_t depth, bool direct, uint8_t *out) {
    codec::Config c;
    c.depth = depth;
    c.s.width = w; c.s.height = h; c.s.codedWidth = codedW; c.s.codedHeight = codedH;
    vtwire::Plist p;
    const uint8_t uuid[16] = {};
    const int top = vtcontract::pixelBufferAttributes(p, c, direct);
    vtwire::Writer message(out, 640);
    message.header(vtwire::cc("Dpba"), 0, uuid, 0);
    message.plist(vtwire::cc(",pba"), p, top);
    return message.ok() ? message.size() : 0;
  };
  uint8_t b[640];
  uint32_t n = write(1280, 720, 1280, 720, 8, true, b);
  CHECK(n && !has(b, n, "IOSurfaceAllocSize") && has(b, n, "ExtendedPixelsBottom") && !has(b, n, "ExtendedPixelsRight"));
  n = write(854, 480, 864, 480, 8, true, b);
  CHECK(n && has(b, n, "IOSurfaceAllocSize") && !has(b, n, "ExtendedPixels"));
  // Cropped on both sides and ending inside a page: all nine keys.
  n = write(1200, 700, 1408, 736, 8, true, b);
  CHECK(n && has(b, n, "IOSurfaceAllocSize") && has(b, n, "ExtendedPixelsBottom") && has(b, n, "ExtendedPixelsRight"));
  std::printf("direct_host: the widest Dpba message is %u of 640 bytes\n", n);
  // The explicit copy mode asks for nothing of the VPU's layout.
  n = write(1200, 700, 1408, 736, 8, false, b);
  CHECK(n && !has(b, n, "IOSurfaceAllocSize") && !has(b, n, "ExtendedPixels"));
}

static void planTests()
{
  // Layouts printed by CoreVideo (a CVPixelBufferPool with these attributes on a Mac) for the sizes below.
  HevcGeometry k4;
  CHECK(k4.configure(3840, 2160, 10) && k4.stride == 7680 && k4.scanlines == 2176 && k4.raw == 25067520);
  // 3840x2160 x420, row alignment 256, plane alignment 4096, 16 extended rows: the VPU's layout.
  DirectPlan p = directPlan(surface(25073536, 4096, 7680, 16715776, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(!p.refused && p.offset == 4096 && p.pages == 6120 && uint64_t(p.pages) * 4096 == k4.raw);
  // The same with plane alignment 16384: one more whole frame in the allocation, still only the slot's 6120.
  p = directPlan(surface(25090816, 16384, 7680, 16728064, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(!p.refused && p.offset == 16384 && p.pages == 6120);
  // Today's attributes (64 / 256, no extension): plane 0 at 512.
  p = directPlan(surface(24891904, 512, 7680, 16589312, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "plane-0-not-on-4KiB") && !p.pages);
  // Page-aligned but without the extended rows: UV 16 rows early.
  p = directPlan(surface(24909376, 16384, 7680, 16613376, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "uv-offset"));
  // A different row length, a short allocation, a partial last frame.
  CHECK(directPlan(surface(25073536, 4096, 7744, 16715776, 7744), k4.stride, k4.scanlines, k4.raw).refused);
  CHECK(directPlan(surface(25073536, 4096, 7680, 16715776, 7744), k4.stride, k4.scanlines, k4.raw).refused);
  p = directPlan(surface(4096 + 25067520 - 1, 4096, 7680, 16715776, 7680), k4.stride, k4.scanlines, k4.raw);
  CHECK(p.refused && !std::strcmp(p.refused, "short"));
  // 3840x2160 420v (row alignment 128): plane 1 at 3840 x 2176 after plane 0.
  HevcGeometry k4n;
  CHECK(k4n.configure(3840, 2160, 8) && k4n.stride == 3840 && k4n.raw == 12533760);
  p = directPlan(surface(4096 + 12533760 + 2048, 4096, 3840, 4096 + 8355840, 3840), k4n.stride, k4n.scanlines, k4n.raw);
  CHECK(!p.refused && p.pages == 3060);
  // 1920x1080: P010 and NV12, AVC NV12.
  HevcGeometry hd;
  CHECK(hd.configure(1920, 1080, 10) && hd.stride == 3840 && hd.scanlines == 1088);
  p = directPlan(surface(4096 + 6266880, 4096, 3840, 4096 + 4177920, 3840), hd.stride, hd.scanlines, hd.raw);
  CHECK(!p.refused && p.pages == hd.raw / 4096);
  AvcGeometry avc;
  CHECK(avc.configure(1920, 1080) && avc.stride == 1920 && avc.scanlines == 1088 && avc.raw == 3133440);
  p = directPlan(surface(4096 + 3133440, 4096, 1920, 4096 + 2088960, 1920), avc.stride, avc.scanlines, avc.raw);
  CHECK(!p.refused && p.pages == 765);
  // The tablet's known 1080p 420v layout of today (plane 0 at 512): copied.
  CHECK(directPlan(surface(3114784, 512, 1920, 2074112, 1920), avc.stride, avc.scanlines, avc.raw).refused);
  // Nonsense geometry never plans.
  CHECK(directPlan(surface(1 << 26, 4096, 7680, 4096 + 7680 * 2160, 7680), 7680, 2160, 24883200).refused);   // scanlines not 32
  CHECK(directPlan(surface(1 << 26, 4096, 0, 4096, 0), 0, 2176, 25067520).refused);
}

static void segmentTests()
{
  constexpr unsigned pages = 6120; // one 4K P010 frame
  std::vector<uint64_t> frames(pages);
  unsigned calls = 0;
  CHECK(framePages(8192, pages, frames.data(), [&](uint64_t at, uint64_t &bytes) {
    ++calls;
    const unsigned i = unsigned((at - 8192) / 4096);
    bytes = i == 0 ? 4096 : i == 1 ? 4096 * 1024 : UINT64_MAX;
    return 0x900000000ull + 8192ull * i;
  }));
  CHECK(calls == 3);
  for (unsigned i = 0; i < pages; ++i)
    CHECK(frames[i] == 0x900000000ull + uint64_t(i + (i >= 1025 ? 1025 : i >= 1 ? 1 : 0)) * 4096);
  CHECK(!framePages(0, 2, frames.data(), [](uint64_t, uint64_t &n) { n = 8192; return vsmmu::kOutMask; }));
  CHECK(!framePages(0, 2, frames.data(), [](uint64_t at, uint64_t &n) { n = at ? 4095 : 4096; return 4096; }));
}

static void retargetTests()
{
  Layout layout;
  CHECK(layout.initHevc(3840, 2176, 10));
  const Buffer &slot = *layout.find(Raw, 3), &dpb = *layout.find(Dpb, 4), &next = *layout.find(Raw, 2);
  constexpr uint32_t l1Boundary = 0xc0000000;
  const uint32_t base = ((l1Boundary - slot.off) & ~(kArenaGranule - 1)) - kArenaGranule;
  CHECK(layout.place(base) && slot.iova() < l1Boundary && slot.iova() + slot.capacity > l1Boundary);
  const uint32_t arenaBytes = layout.arenaBytes();
  const unsigned tablePages = vsmmu::sessionTablePages(arenaBytes, base);
  CHECK(tablePages);
  std::vector<uint64_t> words(tablePages * 512), pages(arenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0x900000000ull + 4096ull * i;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + 4096ull * i;
  vsmmu::Tables tables{words.data(), 0x8e0000000ull, tablePages};
  CHECK(vsmmu::build(tables, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(tables, layout, pages.data()));
  const std::vector<uint64_t> pristine = words;
  const unsigned slotPages = (slot.capacity + 4095) / 4096;
  CHECK(slotPages == 6120);
  // Replaying just the cleaned ranges must reproduce all parent links
  // and leaves across the 1 GiB boundary, on install and removal.
  struct Cache {
    uint64_t *cpu;
    std::vector<uint64_t> device;
    unsigned calls = 0;
    void cleanToPoc(const uint64_t *start, size_t bytes) {
      ++calls;
      std::memcpy(device.data() + (start - cpu), start, bytes);
    }
  } cache{tables.cpu, words};
  CHECK(unmapLayout(tables, layout));
  cleanArenaTables(cache, tables, base, arenaBytes);
  CHECK(cache.calls == 3 && cache.device == words);
  CHECK(buildArena(tables, layout, pages.data()));
  cleanArenaTables(cache, tables, base, arenaBytes);
  CHECK(cache.calls == 6 && cache.device == pristine);
  auto &link = arenaLink(tables, l1Boundary);
  const auto saved = link;
  link = 0;
  unsigned touched = 0;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), nullptr, 0, nullptr, &touched) && touched == slotPages);
  link = saved;
  // A destination: scattered XNU frames (a surface is not contiguous), shorter than the slot by two frames.
  std::vector<uint64_t> foreign(slotPages - 2);
  for (unsigned i = 0; i < foreign.size(); ++i) foreign[i] = 0xc00000000ull + 4096ull * ((i * 7919u) % 100003u);
  foreign[0] = testram::kRegion0Page;
  foreign[1] = testram::kRegion1Page;
  foreign[2] = testram::kTopPage;
  foreign.back() = 0xe00000000ull - 4096;
  unsigned first = 0, leaves = 0;
  CHECK(retargetRaw(tables, layout, slot, pages.data(), foreign.data(), unsigned(foreign.size()), &first, &leaves));
  CHECK(leaves == slotPages && first == vsmmu::arenaLeaf(slot.iova()));
  for (unsigned i = 0; i < slotPages; ++i)
    CHECK(vsmmu::walk(tables, slot.iova() + 4096 * i) == (i < foreign.size() ? foreign[i] : pages[slot.off / 4096 + i]));
  // Only this slot's leaves changed: its guard is still invalid, the neighbours still name the arena.
  CHECK(!vsmmu::walk(tables, slot.iova() + ((slot.capacity + 16383) & ~16383u)));
  CHECK(vsmmu::walk(tables, dpb.iova()) == pages[dpb.off / 4096] && vsmmu::walk(tables, next.iova()) == pages[next.off / 4096]);
  unsigned changed = 0;
  for (unsigned i = 0; i < words.size(); ++i) changed += words[i] != pristine[i];
  CHECK(changed == foreign.size());
  // Restore: the table is the session's own again, bit for bit.
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0));
  CHECK(words == pristine);
  // Refusals change nothing: a firmware page (the video carve-out), an unaligned one, too many, not a RAW slot, no list.
  std::vector<uint64_t> bad = foreign;
  bad[100] = 0x9c300000ull;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  bad = foreign; bad[5] |= 0x800;
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  bad = foreign; bad[0] = 0x9d200000ull;   // cdsp
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), bad.data(), unsigned(bad.size())) && words == pristine);
  std::vector<uint64_t> many(slotPages + 1, 0xa00000000ull);
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), many.data(), unsigned(many.size())) && words == pristine);
  CHECK(!retargetRaw(tables, layout, dpb, pages.data(), foreign.data(), 16) && words == pristine);
  CHECK(!retargetRaw(tables, layout, slot, pages.data(), nullptr, 16) && words == pristine);
  CHECK(!retargetRaw(tables, layout, slot, nullptr, foreign.data(), 16) && words == pristine);
  // A whole slot, then another destination over it, then the arena slot's neighbour: independent.
  std::vector<uint64_t> full(slotPages), other(slotPages);
  for (unsigned i = 0; i < slotPages; ++i) { full[i] = 0xb00000000ull + 4096ull * i; other[i] = 0xb80000000ull + 4096ull * (slotPages - i); }
  CHECK(retargetRaw(tables, layout, slot, pages.data(), full.data(), slotPages));
  CHECK(retargetRaw(tables, layout, next, pages.data(), other.data(), slotPages));
  CHECK(vsmmu::walk(tables, slot.iova() + slot.capacity - 1) == full[slotPages - 1] + 4095);
  CHECK(vsmmu::walk(tables, next.iova()) == other[0]);
  CHECK(retargetRaw(tables, layout, slot, pages.data(), other.data(), slotPages) && vsmmu::walk(tables, slot.iova()) == other[0]);
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0) && retargetRaw(tables, layout, next, pages.data(), nullptr, 0));
  CHECK(words == pristine);
}


// E6: an 8K layout is two runs (non-pixel in HIGH, pixel in LOW). A RAW slot lies inside the pixel run, so it is retargeted by one
// contiguous write of that run's leaves, exactly as in a one-run layout; the other run is never touched.
static void retarget8kTests()
{
  using namespace wide8k;
  Layout layout;
  ArenaIova iova;
  CHECK(build(layout, kAvc) && iova.placeLayout(layout) && layout.split && layout.base == kArenaBase && layout.base2 == kIovaLowBase);
  const Buffer &slot = *layout.find(Raw, 3), &dpb = *layout.find(Dpb, 4), &next = *layout.find(Raw, 2), &input = *layout.find(Bitstream, 0);
  CHECK(slot.off >= layout.split && slot.base == layout.base2 && slot.iova() >= kIovaLowBase && slot.iova() + slot.capacity <= kIovaBase);
  const uint32_t arenaBytes = layout.arenaBytes();
  std::vector<uint64_t> words(vsmmu::kMaxSessionTablePages * 512), pages(arenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0x900000000ull + 4096ull * i;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = 0x8d0000000ull + 4096ull * i;
  vsmmu::Tables tables{words.data(), 0x8e0000000ull, vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(tables, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(tables, layout, pages.data()));
  const std::vector<uint64_t> pristine = words;
  const unsigned slotPages = (slot.capacity + 4095) / 4096;
  CHECK(slotPages == 12150);
  std::vector<uint64_t> foreign(slotPages - 2);
  for (unsigned i = 0; i < foreign.size(); ++i) foreign[i] = 0xc00000000ull + 4096ull * ((i * 7919u) % 100003u);
  foreign[0] = testram::kRegion0Page;
  foreign[1] = testram::kRegion1Page;
  unsigned first = 0, leaves = 0;
  CHECK(retargetRaw(tables, layout, slot, pages.data(), foreign.data(), unsigned(foreign.size()), &first, &leaves));
  CHECK(leaves == slotPages && first == vsmmu::arenaLeaf(slot.iova()) && first >= vsmmu::kLowTableStart * 512);   // LOW's leaves
  for (unsigned i = 0; i < slotPages; ++i)
    CHECK(vsmmu::walk(tables, slot.iova() + 4096 * i) == (i < foreign.size() ? foreign[i] : pages[slot.off / 4096 + i]));
  // One contiguous write: every changed leaf is one of the slot's, in the pixel run's leaf range, and only the foreign ones differ.
  unsigned changed = 0, outside = 0;
  for (unsigned i = 0; i < words.size(); ++i)
    if (words[i] != pristine[i]) { ++changed; outside += i < first || i >= first + slotPages; }
  CHECK(changed == foreign.size() && !outside);
  CHECK(!vsmmu::walk(tables, slot.iova() + ((slot.capacity + 16383) & ~16383u)));   // the guard stays invalid
  CHECK(vsmmu::walk(tables, dpb.iova()) == pages[dpb.off / 4096] && vsmmu::walk(tables, next.iova()) == pages[next.off / 4096]);
  CHECK(vsmmu::walk(tables, input.iova()) == pages[input.off / 4096] && vsmmu::walk(tables, layout.base) == pages[0]);   // the non-pixel run
  // Restore: bit for bit.
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0) && words == pristine);
  // Refusals change nothing: a Buffer that names the other run, a non-RAW buffer, a table without LOW's pages.
  Buffer wrongRun = slot;
  wrongRun.base = layout.base;
  CHECK(!retargetRaw(tables, layout, wrongRun, pages.data(), foreign.data(), 16) && words == pristine);
  wrongRun = slot;
  wrongRun.runOff = 0;
  CHECK(!retargetRaw(tables, layout, wrongRun, pages.data(), foreign.data(), 16) && words == pristine);
  CHECK(!retargetRaw(tables, layout, input, pages.data(), foreign.data(), 16) && !retargetRaw(tables, layout, dpb, pages.data(), foreign.data(), 16) && words == pristine);
  vsmmu::Tables small{words.data(), tables.pa, vsmmu::kHighOnlyTablePages};
  CHECK(!retargetRaw(small, layout, slot, pages.data(), foreign.data(), 16) && words == pristine);
  // Another slot of the pixel run, then the first again: independent, restored bit for bit.
  std::vector<uint64_t> full(slotPages), other(slotPages);
  for (unsigned i = 0; i < slotPages; ++i) { full[i] = 0xb00000000ull + 4096ull * i; other[i] = 0xb80000000ull + 4096ull * (slotPages - i); }
  CHECK(retargetRaw(tables, layout, slot, pages.data(), full.data(), slotPages) && retargetRaw(tables, layout, next, pages.data(), other.data(), slotPages));
  CHECK(vsmmu::walk(tables, slot.iova() + slot.capacity - 1) == full[slotPages - 1] + 4095 && vsmmu::walk(tables, next.iova()) == other[0]);
  CHECK(retargetRaw(tables, layout, slot, pages.data(), nullptr, 0) && retargetRaw(tables, layout, next, pages.data(), nullptr, 0) && words == pristine);
  // A one-run 8K layout (VP9 profile 0 alone in HIGH) retargets through its single run as before.
  Layout one;
  ArenaIova alone;
  CHECK(build(one, kVp9p0) && alone.placeLayout(one) && !one.split);
  const Buffer &raw = *one.find(Raw, 1);
  std::vector<uint64_t> pagesOne(one.arenaBytes() / 4096);
  for (unsigned i = 0; i < pagesOne.size(); ++i) pagesOne[i] = 0x900000000ull + 4096ull * i;
  CHECK(vsmmu::build(tables, uc.data(), unsigned(uc.size()), 0x8e1000000ull) && buildArena(tables, one, pagesOne.data()));
  CHECK(retargetRaw(tables, one, raw, pagesOne.data(), full.data(), slotPages, &first, &leaves) && first == vsmmu::arenaLeaf(raw.iova()));
  CHECK(vsmmu::walk(tables, raw.iova()) == full[0] && vsmmu::walk(tables, raw.iova() + 4096 * (slotPages - 1)) == full[slotPages - 1]);
}

static void slotTests()
{
  DirectSlots s;
  bool busy[DirectSlots::Max] = {};
  // Slot 0 is the arena's: with two slots the only destination slot is 1.
  CHECK(s.choose(0x11, 2, busy) == 1);
  s.identity[1] = 0x11;
  CHECK(s.choose(0x11, 2, busy) == 1 && s.choose(0x22, 2, busy) == 1);   // one slot: the newcomer replaces
  CHECK(s.choose(0, 8, busy) == -1 && s.choose(0x11, DirectSlots::Max + 1, busy) == -1);
  // Eight slots (the Aerial's N): unused slots first, then the destination that is already installed.
  s = DirectSlots{};
  for (uint64_t key = 1; key <= 7; ++key) {
    const int slot = s.choose(key, 8, busy);
    CHECK(slot >= 1 && slot <= 7 && !s.identity[slot]);
    s.identity[slot] = key;
  }
  for (uint64_t key = 1; key <= 7; ++key) {
    const int slot = s.choose(key, 8, busy);
    CHECK(slot >= 1 && s.identity[slot] == key);
  }
  // An eighth destination takes the least recently used one (key 1 was touched first in the second round).
  int victim = s.choose(99, 8, busy);
  CHECK(victim >= 1 && s.identity[victim] == 1);
  s.identity[victim] = 99;
  // A busy slot (queued or lent) is never chosen, even for its own destination; with all busy there is none.
  int home = -1;
  for (int i = 1; i < 8; ++i) if (s.identity[i] == 5) home = i;
  busy[home] = true;
  const int moved = s.choose(5, 8, busy);
  CHECK(moved >= 1 && moved != home);
  for (bool &b : busy) b = true;
  CHECK(s.choose(5, 8, busy) == -1);
}

static void syncTraceTests()
{
  struct Hardware {
    uint64_t addresses[2] = {};
    unsigned writes=0, logs=0;
    uint32_t status=0;
    void wr(uint64_t addr,uint32_t value){CHECK(writes<2 && value==0xffffffffu);addresses[writes++]=addr;}
    uint32_t rd(uint64_t){return status;}
    void delayUs(unsigned){}
    void note(const char *,...){++logs;}
  };
  for(bool quiet:{true,false}) for(bool fail:{false,true}){
    Hardware hw;
    WriteLog log{};
    Ops<Hardware> ops(hw,log);
    hw.status=fail;
    decodeQuiet=quiet;
    const uint32_t bank=0x10000;
    CHECK(vsmmu::tlbSync(ops,bank,frameLogging())==!fail);
    CHECK(hw.writes==2 && hw.addresses[0]==kSmmu+bank+vsmmu::kTlbiAll && hw.addresses[1]==kSmmu+bank+vsmmu::kTlbSync);
    CHECK(log.logged==2 && ops.polls==1 && ops.timeouts==unsigned(fail));
    CHECK(hw.logs==(quiet ? 0u : 2u) + unsigned(fail));
  }
  decodeQuiet=1;
}
int main()
{
  testram::bind();
  syncTraceTests();
  attributeTests();
  dictionaryTests();
  planTests();
  segmentTests();
  retargetTests();
  retarget8kTests();
  slotTests();
  if (failures) {
    std::printf("direct_host: %u check(s) failed\n", failures);
    return 1;
  }
  std::printf("direct_host: attributes, plan, retarget and slots ok\n");
  return 0;
}
