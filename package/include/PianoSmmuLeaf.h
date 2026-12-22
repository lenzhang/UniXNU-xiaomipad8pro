// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The two words that decide whose TLB entry an apps-SMMU translation becomes: a stage-1 leaf and a context bank's TTBR high word.
// Every driver of this repository that translates through a stage-1 bank builds both here, so no driver can leave the tag out.
//
// ARM IHI 0062D.c section 2.5: a TLB entry need not name its context bank. Table 2-5: a not-global stage-1 entry matches on ASID and
// VMID, a global one on the VMID alone. All our banks share VMID 0 (CBAR bits 7:0) and one ASID space (SCTLR.ASIDPNE reads back 0,
// and is only a hint for broadcast maintenance). So a global leaf of one driver may answer another driver's access to the same input
// address with the wrong page and no fault. MMU-500 erratum 752357 (all revisions): TLBIVA and TLBIVAL leave global entries alive.
// Linux sets nG on every stage-1 leaf (io-pgtable-arm.c) and uses the bank's number as its ASID (arm-smmu.c): so do we.
//
// The format is VMSAv8-64 with a 4 KiB granule. Portable; the host test is tests/smmu_leaf_host.cpp.
#pragma once
#include <stdint.h>

namespace pianosmmu {

constexpr uint64_t kLeafOut = 0x0000fffffffff000ull;
constexpr uint64_t kLeafNotGlobal = 1ull << 11, kLeafAccessed = 1ull << 10;
// What a driver chooses. The attribute index stays 0: each bank's MAIR0 says what that is. Shareability 0 is non-shareable.
constexpr uint64_t kLeafReadWrite = 1ull << 6, kLeafReadOnly = 3ull << 6;   // AP[2:1], at any privilege level
constexpr uint64_t kLeafOuterShareable = 2ull << 8, kLeafInnerShareable = 3ull << 8;
constexpr uint64_t kLeafNoExecute = 1ull << 54 | 1ull << 53;                // UXN, PXN

constexpr uint64_t stage1Page(uint64_t pa, uint64_t attributes)
{
  return (pa & kLeafOut) | attributes | kLeafNotGlobal | kLeafAccessed | 3;
}
constexpr uint64_t stage1Block(uint64_t pa, uint64_t attributes)
{
  return (pa & kLeafOut) | attributes | kLeafNotGlobal | kLeafAccessed | 1;
}

// A bank's ASID is its number: distinct while the bank is owned. TCR2.AS stays 0, so it is 8 bits, and IDR1 allows 128 banks.
constexpr uint16_t bankAsid(unsigned bank) { return uint16_t(bank & 0xffu); }
constexpr uint32_t ttbrHigh(uint64_t tablePa, unsigned bank) { return uint32_t(tablePa >> 32) | uint32_t(bankAsid(bank)) << 16; }
// The operand of TLBIVA and TLBIVAL in a bank with 64-bit descriptors.
constexpr uint64_t tlbiVa(uint64_t iova, unsigned bank) { return uint64_t(bankAsid(bank)) << 48 | iova >> 12; }

}  // namespace pianosmmu
