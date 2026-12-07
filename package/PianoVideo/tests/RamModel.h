// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The host model of the probed PA domain for PianoVideo's tests (IMPL-WP3): the 24 GB unit of package/include/tests/
// piano_ram_host.cpp, bound to VideoHw.h's hooks. The window is region1 from 0x880000000 with its three firmware holes excluded,
// the adopted runs are the granted RAM of region0 less what is held, and the DRAM top is 0xe00000000. A page at 0x9ee00000
// (adopted region0), 0x880000000 (region1 below the old window base) and 0xdff000000 (the top) is managed; a firmware address
// (the video load area, the cdsp carve-out, a region1 hole, the splash) is not.
#pragma once
#include "../VideoHw.h"

namespace pianovideo::testram {

struct Range {uint64_t base, end;};

inline constexpr Range kWindow{0x880000000ull, 0xe00000000ull};
inline constexpr Range kHoles[] = {{0x8af6fd000ull, 0x8b0000000ull}, {0x8b5500000ull, 0x8b5700000ull}, {0x8b7500000ull, 0x8c0000000ull}};
// The adopted runs of region0 as the loader lists them: the modem run's RAM around the disabled mpss reservation, the 402 MiB
// run, the DXE heap's free RAM, the CMA block's RAM, the two RAM rows at the top of the low bank.
inline constexpr Range kAdopted[] = {
    {0x89d80000ull, 0x8ba00000ull}, {0x8b0000000ull, 0x9b000000ull}, {0x9ee00000ull, 0xa3500000ull}, {0xa3900000ull, 0xa7600000ull},
    {0xa8000000ull, 0xb8000000ull},  {0xbd980000ull, 0xd3c00000ull}, {0xd4000000ull, 0xd4e23000ull}, {0xd5100000ull, 0xd8000000ull},
    {0xe3720000ull, 0xf3800000ull},  {0xfc400000ull, 0xfc800000ull}, {0xff300000ull, 0xff800000ull}};
// The fixture pages of the WP3 host-test row.
inline constexpr uint64_t kRegion0Page = 0x9ee00000ull, kRegion1Page = 0x880000000ull, kTopPage = 0xdff000000ull;
// The tests' page arithmetic: a hole-free stretch of the window and its end. These are the MODEL's (test-only: a driver never
// names a window base any more; VideoHw.h's constants are gone).
inline constexpr uint64_t kWindowStretch = 0x8c0000000ull, kWindowEnd = 0xe00000000ull;
// Firmware addresses a test offers where a managed page is required, and expects refused.
inline constexpr uint64_t kFirmwarePages[] = {0x9c300000ull /* video */, 0x9d200000ull /* cdsp */, 0xfc800000ull /* splash */,
                                             0x8af700000ull, 0x8b8000000ull, 0x8bffffff000ull /* region1 holes */, 0x100000000ull,
                                             0x8c0000000ull - 4096, 0xe00000000ull, 0x880000000ull - 4096};

inline bool inRanges(uint64_t pa, const Range *ranges, size_t count)
{
  for (size_t i = 0; i < count; ++i)
    if (pa >= ranges[i].base && pa < ranges[i].end) return true;
  return false;
}

// What piano_ram_page_managed answers on this unit.
inline bool pageManaged(uint64_t pa)
{
  if (pa >= kWindow.base && pa < kWindow.end) return !inRanges(pa, kHoles, 3);
  return inRanges(pa, kAdopted, sizeof kAdopted / sizeof kAdopted[0]);
}

inline uint64_t dramTop() { return kWindow.end; }

// Binds the model to VideoHw.h; every test's main calls it first. Until it is bound no page is accepted (the kext binds the
// kernel's answers at start the same way).
inline void bind()
{
  pageManagedHook = [](uint64_t pa) { return pageManaged(pa); };
  dramTopHook = []() { return dramTop(); };
}

}  // namespace pianovideo::testram
