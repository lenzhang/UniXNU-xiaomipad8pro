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
// First fit in 2 MiB blocks. A run can use consecutive blocks from both L2s.
// Only the exact reservation can be released, after its DMA fence.
class ArenaIova {
  uint16_t runs[kArenaIovaBytes / kArenaGranule] = {};
public:
  uint32_t take(uint32_t bytes)
  {
    if (!arenaRange(kArenaBase, bytes)) return 0;
    const unsigned need = bytes / kArenaGranule;
    unsigned start = 0, free = 0;
    for (unsigned i = 0; i < sizeof runs / sizeof *runs;) {
      if (runs[i]) {
        i += runs[i];
        start = i;
        free = 0;
      } else {
        ++i;
        if (++free == need) {
          runs[start] = uint16_t(need);
          return kArenaBase + start * kArenaGranule;
        }
      }
    }
    return 0;
  }
  bool release(uint32_t base, uint32_t bytes)
  {
    if (!arenaRange(base, bytes)) return false;
    auto &run = runs[(base - kArenaBase) / kArenaGranule];
    if (run != bytes / kArenaGranule) return false;
    run = 0;
    return true;
  }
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

inline bool arenaTables(const vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  const unsigned needed = vsmmu::sessionTablePages(bytes, base);
  const unsigned firstL1 = kIovaBase >> 30;
  return needed && t.pageCount >= needed && vsmmu::validTableStorage(t) &&
         t.cpu[firstL1] == vsmmu::tableDesc(t.pa + 4096) &&
         t.cpu[firstL1 + 1] == vsmmu::tableDesc(t.pa + vsmmu::kTablePages * 4096);
}

inline uint64_t &arenaLink(vsmmu::Tables &t, uint32_t iova)
{
  return t.cpu[vsmmu::arenaL2(iova) * 512 + ((iova >> 21) & 511u)];
}

inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages, unsigned *mappedPages = nullptr)
{
  const uint32_t arenaBytes = layout.arenaBytes();
  const uint32_t base = layout.base;
  if (!arenaTables(t, base, arenaBytes) || !pages || !layout.used || layout.used > kSlots)
    return false;
  const unsigned arenaPages = arenaBytes / 4096;
  unsigned mapped = 0;
  uint64_t guardEnd = 0;
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    if (!b.capacity || b.base != base || (b.off & 16383) || b.off < guardEnd) return false;
    guardEnd = b.off + ((uint64_t(b.capacity) + 16383) & ~16383ull) + 16384;
    if (guardEnd > layout.bytes) return false;
    const unsigned count = (b.capacity + 4095) / 4096;
    for (unsigned i = 0; i < count; ++i)
      if (!arenaPagePa(pages[b.off / 4096 + i])) return false;
    mapped += count;
  }
  const unsigned first = vsmmu::arenaLeaf(base);
  for (unsigned i = 0; i < arenaPages; ++i) t.cpu[first + i] = 0;
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    const unsigned start = b.off / 4096, count = (b.capacity + 4095) / 4096;
    for (unsigned i = start; i < start + count; ++i) t.cpu[first + i] = vsmmu::pageDesc(pages[i]);
  }
  for (uint32_t off = 0; off < arenaBytes; off += kArenaGranule)
    arenaLink(t, base + off) = vsmmu::tableDesc(t.pa + uint64_t(vsmmu::arenaLeaf(base + off)) * 8);
  for (unsigned i = 0; i < arenaPages; ++i)
    if (vsmmu::walk(t, base + 4096 * i) != (t.cpu[first + i] ? pages[i] : 0))
      return false;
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
} // namespace session
} // namespace pianovideo
