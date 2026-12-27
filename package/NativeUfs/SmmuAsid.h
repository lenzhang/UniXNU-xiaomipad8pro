// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos @ a1ee0762eba612e5efb32af146b3ac67b8b68ba9, drivers/common/smmu/SmmuAsid.h
// Copyright (c) 2026 yzddMr6 and contributors (snwct). Piano: the scan alone; the ownership fingerprint and the EDK2 form have no
// caller here.
// Active stage-1 context bank ASID conflict check for ARM SMMUv2.
#pragma once
#include <stdint.h>

namespace sm8750smmu {

// Scan all active stage-1 context banks (SCTLR.M=1 and CBAR.TYPE!=0) other than skipBank for a matching ASID
// in TTBR0_HI (cb + 0x24) or TTBR1_HI (cb + 0x2c).
template <class Read>
bool smmuAsidInUse(unsigned pages, unsigned banks, unsigned skipBank, unsigned asid, Read rd)
{
  for (unsigned b = 0; b < banks; ++b) {
    if (b == skipBank) continue;
    const uint32_t cb = (pages + b) * 4096U, sctlr = rd(cb), cbar = rd(0x1000U + 4U * b);
    if (!(sctlr & 1U) || !((cbar >> 16) & 3U)) continue;
    const uint32_t a = rd(cb + 0x24U), z = rd(cb + 0x2cU);
    if ((a >> 16) == asid || (z >> 16) == asid) return true;
  }
  return false;
}

}  // namespace sm8750smmu
