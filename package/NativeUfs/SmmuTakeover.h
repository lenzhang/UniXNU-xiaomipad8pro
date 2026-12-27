// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/SmmuTakeover.h
// qian, 2026-10-23: NativeUfs: erhai UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
// Through https://github.com/yzddmr6/onepluspad-2pro-macos, drivers/soc/ufs/SmmuTakeover.h and the bank programming of
// drivers/soc/ufs/NativeUfs.cpp: a1ee0762eba612e5efb32af146b3ac67b8b68ba9 (an ASID per bank, the active bank check) and
// 21140f70a4fe0f8a0c559c88b2d87a7b43c229b1 (the coherent CBAR). Copyright (c) 2026 yzddMr6 and contributors.
// Piano: leaves and TTBR words come from PianoSmmuLeaf.h (every leaf not global: this SMMU's banks share one ASID space and VMID 0),
// and the register sequence of configureStorageStream is a template here, so the host tests run the driver's own.
// The storage stream's bank: stage 1 on, input address = output address, Normal write-back inner shareable. Bypass cannot say
// "cacheable", so with it the controller's accesses miss the CPU caches although the device tree calls the link coherent.
// Plan before any SMMU write. Interface register facts: ARM SMMUv2.
#pragma once
#include <stdint.h>
#include "../include/PianoSmmuLeaf.h"
#include "SmmuAsid.h"
static constexpr uint64_t kUfsSmmuBase = 0x15000000ULL;    // sm8750.dtsi apps_smmu: reg 0x15000000 0x100000
static constexpr unsigned kUfsSmmuMapBytes = 0x100000;
static constexpr uint16_t kUfsStream = 0x60;               // sm8750.dtsi ufs_mem_hc: iommus = <&apps_smmu 0x60 0>, dma-coherent
struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  uint32_t smr = 0, s2cr = 0;
  bool reuse = false; // The existing stream already selects the candidate bank.
  const char *error = nullptr;
};
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above
// 32 bits with SCTLR.M=0. With VA64=1 the bypass range is bounded by all
// three hardware widths, not TCR2.PASize (which only limits translation).
static unsigned ufsSmmuAddressBits(unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one is held by another stream.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned bankFromTop)
{
  UfsSmmuPlan p;
  uint32_t idr0 = read(0x20), idr2 = read(0x28);
  unsigned count = idr0 & 255;
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  uint32_t idr1 = read(0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 ||
      (p.pages + banks) * 4096 > kUfsSmmuMapBytes) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  if (count > 128) count = 128; // Firmware's reliably accessible groups only.
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  unsigned matches = 0;
  for (unsigned i = 0; i < count; ++i) {
    uint32_t smr = read(0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!matches) p.slot = i;
      continue;
    }
    uint32_t s2cr = read(0xc00 + 4 * i);
    uint32_t mask = (smr >> 16) & 0x7fff;
    bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    bool ourBank = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == p.bank;
    if (match) {
      ++matches;
      // A unique exact translating route belongs to this UFS host. Preserve its
      // match slot and old bank while preparing an exclusive successor bank.
      const bool transferable = s2cr < banks;
      if (matches > 1 || mask || !transferable) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = ourBank; p.slot = i; p.smr = smr; p.s2cr = s2cr;
    } else if (ourBank) {
      p.slot = i; p.smr = smr; p.s2cr = s2cr;
      p.error = "reserved context bank already used"; return p;
    }
  }
  uint32_t sctlr = read((p.pages + p.bank) * 4096);
  if ((sctlr & 1) || (p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 ||
                                (read(0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) { p.error = "no free stream-match group"; return p; }
  if (sm8750smmu::smmuAsidInUse(p.pages, banks, p.bank, pianosmmu::bankAsid(p.bank), read)) {
    p.error = "ASID held by active S1 bank"; return p;
  }
  return p;
}

// The UFS stream's context bank: the top bank first. A stream mapping left behind by an earlier run (or by another OS that used the SMMU before a
// warm reset) can still point another stream at that bank; rather than refuse to boot, the next banks down are tried, each held to the same checks
// (no other valid stream maps it, translation off). Any other refusal (a conflicting mapping of our own stream, no free group, unsupported geometry)
// is final and is reported as the first attempt saw it.
template <class Read>
static UfsSmmuPlan planUfsSmmu(uint16_t stream, uint64_t dma, uint64_t bytes, Read read)
{
  enum {kBankAttempts = 8};
  UfsSmmuPlan first = planUfsSmmuBank(stream, dma, bytes, read, 0);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on a lower bank from an earlier run that had to fall back.
  auto retryable = [](const char *e) {
    return !__builtin_strcmp(e, "reserved context bank already used") || !__builtin_strcmp(e, "reserved context bank not bypass") ||
           !__builtin_strcmp(e, "conflicting UFS stream mapping") || !__builtin_strcmp(e, "ASID held by active S1 bank");
  };
  if (!retryable(first.error)) return first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, attempt);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  return first;
}

// The identity table, 8 KiB. Hardware 2026-10-23 (UniXNU-erhai): a single level-1 page with T0SZ for the 36-bit IDR2.IAS faulted
// (FSR TF, FSYNR0.PLVL=0): the walk really starts at level 0. Page 0 therefore works as either: entry 0 is a table pointing at page 1
// (level 0 reading: 0..512 GiB), entries 1.. are 1 GiB blocks (level 1 reading; DMA never sits in the first GiB). Page 1 holds the
// 512 level-1 blocks.
static constexpr unsigned kUfsIdentityEntries = 1024;
static constexpr uint64_t ufsIdentityEntry(uint64_t tablePhys, unsigned index)
{
  return index ? pianosmmu::stage1Block(uint64_t(index & 511) << 30, pianosmmu::kLeafReadWrite | pianosmmu::kLeafInnerShareable)
               : (tablePhys + 4096) | 3;
}

// ARM SMMUv2 / Linux drivers/iommu/arm/arm-smmu/arm-smmu.c (arm_smmu_write_context_bank):
// Stage 1 with stage-2 bypass MemAttr=0xf (Normal WB) and BPSHCFG=3 (NSH) so stage-1
// Normal WB-RWA ISH PTEs are not overridden to Device-nGnRnE (bypass default MemAttr=0).
static constexpr uint32_t kSmmuCbarS1Coherent = (1U << 16) | (0xfU << 12) | (3U << 8);
static constexpr uint32_t kUfsSmmuSctlr = 0x67;   // M | TRE | AFE | CFRE | CFIE, faults terminate

// Program the planned bank, then point the stream at it. The caller must first quiesce the UFS queue. The planner refuses other
// streams sharing this bank and enabled translation; no live context is disabled here, and the stream keeps its old bank until the new
// one translates. Write callbacks must complete an MMIO barrier before return and must not store from the zero register (Qualcomm's
// trapped MMIO). expired() bounds the waits for the TLB. nullptr: the stream translates through the bank.
template <class Read, class Write, class Expired>
static const char *attachUfsIdentity(const UfsSmmuPlan &p, uint16_t stream, uint64_t tablePhys, Read read, Write write, Expired expired)
{
  if (p.error) return p.error;
  const unsigned cb = (p.pages + p.bank) * 4096, cbar = 0x1000 + 4 * p.bank, cba2r = 0x1800 + 4 * p.bank;
  const uint32_t idr2 = read(0x28);
  const unsigned ias = ufsSmmuAddressBits(idr2 & 15);
  if (ias < 32 || ias > 39) return "SMMU identity map needs 32..39-bit input";
  write(cb, 0);
  if (read(cb) != 0) return "SMMU bank disable readback";
  write(cba2r, 1);                                               // VA64
  write(cbar, kSmmuCbarS1Coherent);
  if (read(cba2r) != 1 || read(cbar) != kSmmuCbarS1Coherent) return "SMMU coherent CBAR readback";
  // TCR2: PASize = IDR2.OAS, SEP = upstream (7). Hardware 2026-10-23 (UniXNU-erhai): with SEP=0 (sign bit 31)
  // the DMA address 0x8c806a000 was taken as a TTBR1 address and faulted at level 0 (EPD1).
  write(cb + 0x10, ((idr2 >> 4) & 7) | (7U << 15));
  const uint32_t ttbr0Lo = static_cast<uint32_t>(tablePhys);
  const uint32_t ttbr0Hi = pianosmmu::ttbrHigh(tablePhys, p.bank), ttbr1Hi = pianosmmu::ttbrHigh(0, p.bank);
  write(cb + 0x20, ttbr0Lo);                                     // TTBR0, 8-bit ASID = bank (TCR2.AS=0)
  write(cb + 0x24, ttbr0Hi);
  write(cb + 0x28, 0);
  write(cb + 0x2c, ttbr1Hi);
  const uint32_t tcr = (64 - ias) | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);   // T0SZ, WB walks, IS, 4K, EPD1
  write(cb + 0x30, tcr);
  write(cb + 0x34, 0);
  write(cb + 0x38, 0x0444ff);                                    // MAIR0: attr0 WB, attr1 NC, attr2 device
  write(cb + 0x3c, 0);
  write(cb + 0x58, read(cb + 0x58));                             // clear stale FSR
  write(cb + 0x618, ~0U);                                        // TLBIALL
  write(cb + 0x7f0, ~0U);                                        // TLBSYNC
  while (read(cb + 0x7f4) & 1) if (expired()) return "SMMU context TLB sync timeout";
  write(cb, kUfsSmmuSctlr);
  if (read(cb) != kUfsSmmuSctlr || read(cb + 0x30) != tcr || read(cb + 0x20) != ttbr0Lo || read(cb + 0x24) != ttbr0Hi ||
      read(cb + 0x2c) != ttbr1Hi)
    return "SMMU identity context readback";
  write(0xc00 + 4 * p.slot, p.bank);
  if (read(0xc00 + 4 * p.slot) != p.bank) return "SMMU stream context readback";
  if (!p.smr) write(0x800 + 4 * p.slot, 0x80000000U | stream);
  if (read(0x800 + 4 * p.slot) != (0x80000000U | stream)) return "SMMU stream mapping readback";
  // Complete the firmware-to-driver translation handoff before restarting UFS.
  write(0x68, ~0U);                                              // TLBIALLNSNH
  write(0x70, ~0U);                                              // sTLBGSYNC (Qualcomm requires a non-WZR write)
  while (read(0x74) & 1) if (expired()) return "SMMU TLB sync timeout";
  return nullptr;
}
