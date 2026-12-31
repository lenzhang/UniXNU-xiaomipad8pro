// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted portions (the pools and their slots: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/display/Sm8750Dpu/DpuSmmu.h)
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The external output's windows in the display's translation: its surfaces and its cursors, read only, each followed by the guard
// pages. Their tables are linked into the panel's root before it is published and stay linked for the boot.
#pragma once
#include "DpuSmmu.h"

namespace pianodpu::external {

constexpr unsigned kDmaPage = 4096;
struct Pool {
  uint32_t base, slotBytes;
  unsigned slots, firstTable;
  constexpr unsigned slotPages() const { return slotBytes / kDmaPage; }
  constexpr unsigned tables() const { return slots * (slotBytes >> 21); }
  constexpr uint32_t iova(unsigned slot) const { return base + slot * slotBytes; }
  constexpr uint32_t end() const { return iova(slots); }
};
// 64 MiB hold a 3840x2160 frame with its flags and guard.
constexpr unsigned kSurfaceSlots = smmu::kSlots, kCursorSlots = smmu::kCursorSlots;
constexpr Pool kSurfaces{0x20000000u, 64u << 20, kSurfaceSlots, 0};
constexpr Pool kCursors{0x30000000u, 2u << 20, kCursorSlots, kSurfaces.tables()};
constexpr Pool kPools[] = {kSurfaces, kCursors};
constexpr unsigned kDmaTables = kSurfaces.tables() + kCursors.tables();
constexpr uint32_t kDmaTableBytes = kDmaTables * kDmaPage;
constexpr bool externalIova(uint64_t va) { return va >= kSurfaces.base && va < kCursors.end(); }
static_assert(smmu::windowIova(smmu::kSlots + smmu::kCursorSlots) <= kSurfaces.base && kSurfaces.end() <= kCursors.base &&
              kCursors.end() <= smmu::kWideBase);
static_assert(((kCursors.end() - 1) >> 30) == 0, "every window under L1[0]");

class Windows {
 public:
  bool ready() const { return leaves != nullptr; }
  uint64_t *l3(const Pool &pool, unsigned slot) const
  {
    return leaves + (size_t(pool.firstTable) + slot * (pool.slotBytes >> 21)) * 512;
  }

  // While the panel's tables are built, before their root is published.
  template <class Clean>
  bool reserve(const smmu::Tables &primary, uint64_t *cpu, uint64_t pa, Clean clean)
  {
    // The walker needs a contiguous run of managed pages within the probed DRAM.
    const uint64_t top = dramTop();
    if (ready() || !primary.cpu || !cpu || (pa & (kDmaPage - 1)) || pa >= top || kDmaTableBytes > top - pa ||
        (pa < primary.pa + smmu::kTableBytes && primary.pa < pa + kDmaTableBytes))
      return false;
    for (uint64_t offset = 0; offset < kDmaTableBytes; offset += kDmaPage)
      if (!pageManaged(pa + offset)) return false;
    uint64_t *l2 = primary.page(smmu::kL2Page);
    const auto each = [](auto entry) {
      for (const Pool &pool : kPools)
        for (unsigned i = 0; i < pool.tables(); ++i)
          if (!entry((pool.base >> 21) + i, pool.firstTable + i)) return false;
      return true;
    };
    if (!each([&](unsigned at, unsigned) { return !l2[at]; })) return false;
    for (size_t i = 0; i < size_t(kDmaTables) * 512; ++i) cpu[i] = 0;
    clean(cpu, kDmaTableBytes);
    each([&](unsigned at, unsigned table) {
      l2[at] = smmu::tableDesc(pa + uint64_t(table) * kDmaPage);
      return true;
    });
    clean(l2, kDmaPage);
    leaves = cpu;
    return true;
  }

  // count pages and the guard behind them, then the addresses' old translations out of the TLB. False: the pages may be released only
  // after an acknowledged unmap.
  template <class Io>
  bool map(const Pool &pool, unsigned slot, const uint64_t *pages, unsigned count, uint64_t guardPa, const smmu::BankPlan &bank, Io &io,
           const char **why)
  {
    if (!ready() || slot >= pool.slots || !count || count > pool.slotPages() - smmu::kGuardPages) {
      *why = "does not fit its window";
      return false;
    }
    for (unsigned i = 0; i < count; ++i)
      if ((pages[i] & (kDmaPage - 1)) || !pageManaged(pages[i])) {
        *why = "a page the kernel does not manage or not 4 KiB aligned";
        return false;
      }
    uint64_t *pte = l3(pool, slot);
    for (unsigned i = 0; i < count; ++i) pte[i] = smmu::pageDesc(bank.stage, pages[i], false);
    for (unsigned i = 0; i < smmu::kGuardPages; ++i) pte[count + i] = smmu::pageDesc(bank.stage, guardPa + uint64_t(i) * kDmaPage, false);
    io.clean(pte, (count + smmu::kGuardPages) * sizeof *pte);
    if (smmu::invalidateLeaves(io, bank, pool.iova(slot), count + smmu::kGuardPages)) return true;
    *why = "TLB sync timeout";
    return false;
  }

  // False: the TLB did not acknowledge that the window's translations are gone, so the display may still read the pages.
  template <class Io>
  [[nodiscard]] bool unmap(const Pool &pool, unsigned slot, unsigned count, const smmu::BankPlan &bank, Io &io)
  {
    uint64_t *pte = l3(pool, slot);
    for (unsigned i = 0; i < count + smmu::kGuardPages; ++i) pte[i] = 0;
    io.clean(pte, (count + smmu::kGuardPages) * sizeof *pte);
    return smmu::invalidateLeaves(io, bank, pool.iova(slot), count + smmu::kGuardPages);
  }

 private:
  uint64_t *leaves = nullptr;
};

}  // namespace pianodpu::external
