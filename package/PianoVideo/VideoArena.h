// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. The same V3 bank, with independent backed session pages and invalid guards.
#pragma once
#include "VideoOps.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
namespace pianovideo
{
namespace session
{
// First fit in 2 MiB blocks over two ranges: HIGH [kArenaBase, kIovaLimit), then LOW [kIovaLowBase, kIovaBase). HIGH is searched
// first, so one and two sessions place exactly where they did before the rung. A run may use consecutive blocks across an L1
// boundary inside its range (0xC0000000 in HIGH, 0x40000000 in LOW), never across the UC hole at kIovaBase.
// Only the exact reservation can be released, after its DMA fence.
class ArenaIova {
  uint16_t highRuns[kArenaIovaBytes / kArenaGranule] = {}, lowRuns[kLowIovaBytes / kArenaGranule] = {};
  uint32_t usedHigh = 0, usedLow = 0;   // reserved bytes per range: relaxed snapshots for the native state text
  unsigned tablePages = vsmmu::kMaxSessionTablePages;
  static uint32_t take(uint16_t *runs, unsigned count, uint32_t rangeBase, unsigned need)
  {
    unsigned start = 0, free = 0;
    for (unsigned i = 0; i < count;) {
      if (runs[i]) {
        i += runs[i];
        start = i;
        free = 0;
      } else {
        ++i;
        if (++free == need) {
          runs[start] = uint16_t(need);
          return rangeBase + start * kArenaGranule;
        }
      }
    }
    return 0;
  }
public:
  // The pages of the core's table (VideoBringup.h). LOW is searched only when they cover all of it: the high-only fallback
  // after a refused table allocation (PianoVideo.cpp dmaAlloc) never places a session there.
  void tables(unsigned pages) { tablePages = pages; }
  uint32_t take(uint32_t bytes)
  {
    if (!arenaRange(kArenaBase, bytes)) return 0;   // whole blocks, and no larger than the larger range
    if (uint32_t base = take(highRuns, sizeof highRuns / sizeof *highRuns, kArenaBase, bytes / kArenaGranule)) {
      __atomic_fetch_add(&usedHigh, bytes, __ATOMIC_RELAXED);
      return base;
    }
    if (tablePages < vsmmu::kMaxSessionTablePages) return 0;
    const uint32_t base = take(lowRuns, sizeof lowRuns / sizeof *lowRuns, kIovaLowBase, bytes / kArenaGranule);
    if (base) __atomic_fetch_add(&usedLow, bytes, __ATOMIC_RELAXED);
    return base;
  }
  bool release(uint32_t base, uint32_t bytes)
  {
    if (!arenaRange(base, bytes)) return false;
    const bool inHigh = base >= kIovaBase;
    uint16_t *runs = inHigh ? highRuns : lowRuns;
    auto &run = runs[(base - (inHigh ? kArenaBase : kIovaLowBase)) / kArenaGranule];
    if (run != bytes / kArenaGranule) return false;
    run = 0;
    __atomic_fetch_sub(inHigh ? &usedHigh : &usedLow, bytes, __ATOMIC_RELAXED);
    return true;
  }
  // E6: place a layout. One run first, exactly as before (every 4K layout, and an 8K one that fits a range and finds a hole). A
  // layout that is too large for one range, or found no hole, and is wider than 4096 is split into two runs: the non-pixel run is
  // taken first, then the pixel run, each HIGH then LOW and each inside ONE range. The first run is released if the second finds no
  // room (a half-placed layout holds nothing). Two runs need the whole table (LOW's pages): after a refused larger table
  // (tables() below the full count) a two-run layout is refused outright and nothing is placed.
  bool placeLayout(Layout &l)
  {
    if (!l.split) {
      const uint32_t bytes = l.arenaBytes();
      if (const uint32_t base = take(bytes)) {
        if (l.place(base)) return true;
        release(base, bytes);
        return false;
      }
      if (!l.splitRuns()) return false;
    }
    const uint32_t total = l.arenaBytes(), first = l.split, second = total - l.split;
    if (!total || tablePages < vsmmu::kMaxSessionTablePages) return false;
    const uint32_t b1 = take(first);
    if (!b1) return false;
    const uint32_t b2 = take(second);
    if (!b2) {
      release(b1, first);
      return false;
    }
    if (l.placeRuns(b1, b2)) return true;
    release(b1, first);
    release(b2, second);
    return false;
  }
  // Every run of a placed layout, after its DMA fence. False when any run was not the exact reservation.
  bool releaseLayout(const Layout &l)
  {
    bool ok = true;
    for (unsigned r = 0; r < l.runs(); ++r) ok = release(l.runBase(r), l.runBytes(r)) && ok;
    return ok;
  }
  // The reserved MiB of a range, for the native state text.
  uint32_t usedMib(bool low) const { return __atomic_load_n(low ? &usedLow : &usedHigh, __ATOMIC_RELAXED) >> 20; }
};

// Callers serialize these pointer transfers. Wiring, unwiring and hardware
// operations take place outside the cache lock.
constexpr unsigned kArenaDecayMs = 5000;
template <class Backing>
struct ArenaCache {
  Backing *idle = nullptr;
  uint64_t deadline = 0;
  bool pressured = false;
  Backing *detach()
  {
    auto *backing = idle;
    idle = nullptr;
    deadline = 0;
    return backing;
  }
  Backing *expire(uint64_t now)
  {
    return idle && now >= deadline ? detach() : nullptr;
  }
  Backing *pressure(uint32_t reasons, uint32_t level)
  {
    pressured = level != PIANO_VM_PRESSURE_NORMAL;
    return pressured || (reasons & PIANO_VM_PRESSURE_WIRED_SHORTAGE) ? detach() : nullptr;
  }
  bool park(Backing *backing, uint64_t until)
  {
    if (idle || pressured) return false;
    idle = backing;
    deadline = until;
    return true;
  }
};

// M0: a session arena is allocated at the kernel page size. IOBufferMemoryDescriptor makes any larger alignment physically
// contiguous (alignment > page_size sets kIOMemoryPhysicallyContiguous, then IOKernelAllocateWithPhysicalRestrict calls
// kmem_alloc_contig); at the page size the arena is ordinary wired pages and the SMMU gives each its own 4 KiB leaf. The
// buffer guards and the 2 MiB IOVA rounding are unchanged: every buffer sits at a 16 KiB offset of a page-aligned base.
constexpr uint32_t kArenaAllocAlign = 4096;
static_assert(kArenaAllocAlign == 4096 && !(16384 % kArenaAllocAlign), "a page-sized allocation keeps every buffer on its pages");
// The physically contiguous runs of a page list, in page order: 1 for the contiguous arena XNU used to make, the page count
// when no two pages are adjacent. The session arena log line reports it (pa-runs).
inline unsigned paRuns(const uint64_t *pages, unsigned count)
{
  unsigned runs = 0;
  for (unsigned i = 0; i < count; ++i) runs += !i || pages[i] != pages[i - 1] + 4096;
  return runs;
}

// The arena's table: its L3 pages are allocated and both L1 entries of its range (HIGH: 2 and 3, LOW: 0 and 1) link their
// L2 tables, so a session may cross the L1 boundary inside its range. The page count is what decides: today's table
// (kHighOnlyTablePages) takes HIGH arenas only.
inline bool arenaTables(const vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  const unsigned needed = vsmmu::sessionTablePages(bytes, base);
  const unsigned firstL1 = (base >= kIovaBase ? kIovaBase : kIovaLowBase) >> 30;
  return needed && t.pageCount >= needed && vsmmu::validTableStorage(t) &&
         t.cpu[firstL1] == vsmmu::tableDesc(t.pa + vsmmu::kL2Page[firstL1] * 4096) &&
         t.cpu[firstL1 + 1] == vsmmu::tableDesc(t.pa + vsmmu::kL2Page[firstL1 + 1] * 4096);
}

inline uint64_t &arenaLink(vsmmu::Tables &t, uint32_t iova)
{
  return t.cpu[vsmmu::arenaL2(iova) * 512 + ((iova >> 21) & 511u)];
}

// Every run's own tables (E6). retargetRaw needs only the run of its RAW slot.
inline bool layoutTables(const vsmmu::Tables &t, const Layout &layout)
{
  if (!layout.arenaBytes()) return false;
  for (unsigned r = 0; r < layout.runs(); ++r)
    if (!arenaTables(t, layout.runBase(r), layout.runBytes(r))) return false;
  return true;
}

// Map a placed layout: page i of the backing is leaf i of its run (layout offset order), so each run links its own L2 entries to
// its own logical L3 pages and a RAW slot stays one contiguous leaf range. A layout with one run is exactly today's mapping.
inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages, unsigned *mappedPages = nullptr)
{
  const uint32_t arenaBytes = layout.arenaBytes();
  if (!layoutTables(t, layout) || !pages || !layout.used || layout.used > kSlots)
    return false;
  const unsigned arenaPages = arenaBytes / 4096;
  unsigned mapped = 0;
  uint64_t guardEnd = 0;
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    const unsigned r = layout.runOf(b.off);
    if (!b.capacity || b.base != layout.runBase(r) || b.runOff != (r ? layout.split : 0) || (b.off & 16383) || b.off < guardEnd) return false;
    guardEnd = b.off + ((uint64_t(b.capacity) + 16383) & ~16383ull) + 16384;
    if (guardEnd > layout.bytes) return false;
    if (layout.runOf(uint32_t(guardEnd - 1)) != r) return false;   // a buffer and its guard stay inside one run
    const unsigned count = (b.capacity + 4095) / 4096;
    for (unsigned i = 0; i < count; ++i)
      if (!arenaPagePa(pages[b.off / 4096 + i])) return false;
    mapped += count;
  }
  for (unsigned r = 0; r < layout.runs(); ++r) {
    const unsigned first = vsmmu::arenaLeaf(layout.runBase(r)), count = layout.runBytes(r) / 4096;
    for (unsigned i = 0; i < count; ++i) t.cpu[first + i] = 0;
  }
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    const unsigned leaf = vsmmu::arenaLeaf(b.iova()), start = b.off / 4096, count = (b.capacity + 4095) / 4096;
    for (unsigned i = 0; i < count; ++i) t.cpu[leaf + i] = vsmmu::pageDesc(pages[start + i]);
  }
  for (unsigned r = 0; r < layout.runs(); ++r)
    for (uint32_t off = 0; off < layout.runBytes(r); off += kArenaGranule)
      arenaLink(t, layout.runBase(r) + off) = vsmmu::tableDesc(t.pa + uint64_t(vsmmu::arenaLeaf(layout.runBase(r) + off)) * 8);
  for (unsigned i = 0; i < arenaPages; ++i) {
    const uint32_t iova = layout.iovaAt(i * 4096);
    if (vsmmu::walk(t, iova) != (t.cpu[vsmmu::arenaLeaf(iova)] ? pages[i] : 0))
      return false;
  }
  if (mappedPages) *mappedPages = mapped;
  return true;
}

inline bool unmapArena(vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  if (!arenaTables(t, base, bytes)) return false;
  for (uint32_t off = 0; off < bytes; off += kArenaGranule)
    arenaLink(t, base + off) = 0;
  const unsigned first = vsmmu::arenaLeaf(base);
  for (unsigned i = 0; i < bytes / 4096; ++i)
    t.cpu[first + i] = 0;
  return true;
}
// Unmap every run of a layout; nothing is written unless all of its runs' tables are present.
inline bool unmapLayout(vsmmu::Tables &t, const Layout &layout)
{
  if (!layoutTables(t, layout)) return false;
  for (unsigned r = 0; r < layout.runs(); ++r)
    if (!unmapArena(t, layout.runBase(r), layout.runBytes(r))) return false;
  return true;
}
} // namespace session
} // namespace pianovideo
