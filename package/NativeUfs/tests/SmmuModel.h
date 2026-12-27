// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The apps SMMU of the host tests: stream match, context banks, VMSAv8-64 4 KiB stage-1 walks and one TLB for all banks.
// ARM IHI 0062D.c table 2-5: a not-global entry matches on ASID and VMID, a global one on the VMID alone; the bank is not in the tag.
// An invalidation takes effect at the sync that follows it, as late as the architecture allows.
#pragma once
#include <cassert>
#include <cstdint>
#include <map>
#include <vector>

struct SmmuModel {
  static constexpr unsigned kPages = 128, kBanks = 83, kTopBank = kBanks - 1, kGroups = 127;   // piano: IDR1 0x60000053
  struct Access { bool fault; unsigned bank; uint64_t pa; bool coherent; };
  struct Entry { uint64_t first, bytes, pa; uint16_t asid; bool global, writable, coherent; };
  std::map<uint32_t, uint32_t> reg;
  std::map<uint64_t, uint64_t> words;                   // translation tables, by physical address
  std::vector<Entry> tlb;
  std::vector<uint32_t> order;                          // the registers written, in order
  std::vector<uint32_t> ignored;                        // registers that keep their value whatever is written
  unsigned startLevel = 1;                              // 0: the walk SM8750 was seen to do (UniXNU-erhai, 2026-10-23)
  unsigned walks = 0;
  bool contextInvalid = false, globalInvalid = false, syncStuck = false;

  static constexpr uint32_t cb (unsigned bank) { return (kPages + bank) * 4096U; }
  SmmuModel ()
  {
    reg[0x20] = 0x4c017e7fU;   // IDR0: S1TS, 127 stream match groups
    reg[0x24] = 0x60000053U;   // IDR1: 4 KiB pages, 128 global pages, 83 banks
    reg[0x28] = 0x5111U;       // IDR2: 4 KiB granule, IAS = OAS = UBS = 36 bits
  }
  uint32_t get (uint32_t offset) const { auto it = reg.find (offset); return it == reg.end () ? 0 : it->second; }
  auto rd () { return [this] (unsigned offset) -> uint32_t {
    if (offset == 0x74 || (offset >= cb (0) && (offset & 0xfff) == 0x7f4)) return syncStuck;
    return get (offset); }; }
  auto wr () { return [this] (unsigned offset, uint32_t value) { write (offset, value); }; }

  void write (uint32_t offset, uint32_t value)
  {
    order.push_back (offset);
    for (uint32_t r : ignored) if (r == offset) return;
    // A live bank's attributes and tables do not change under its stream.
    if (offset >= 0x1000 && offset < 0x1000 + 4 * kBanks) assert (!(get (cb ((offset - 0x1000) / 4)) & 1));
    if (offset >= cb (0)) {
      const uint32_t bank = offset & ~0xfffU, r = offset & 0xfff;
      if (r >= 0x10 && r <= 0x3c) assert (!(get (bank) & 1));
      if (r == 0x58) { reg[offset] &= ~value; return; }
      if (r == 0x618) { contextInvalid = true; return; }
      if (r == 0x7f0) { if (contextInvalid && !syncStuck) drop (get (bank + 0x24) >> 16); contextInvalid = false; return; }
      if (r == 0) value &= ~(1U << 12);                  // ASIDPNE reads back 0 on piano
    }
    if (offset == 0x68) { globalInvalid = true; return; }
    if (offset == 0x70) { if (globalInvalid && !syncStuck) tlb.clear (); globalInvalid = false; return; }
    reg[offset] = value;
  }
  void drop (unsigned asid)                             // MMU-500 erratum 752357: a global entry survives
  {
    for (size_t i = 0; i < tlb.size ();) { if (!tlb[i].global && tlb[i].asid == asid) tlb.erase (tlb.begin () + i); else ++i; }
  }

  // One access of a stream. No match faults (sCR0.USFCFG = 1).
  Access access (uint16_t stream, uint64_t iova, bool write)
  {
    unsigned bank = ~0U;
    for (unsigned i = 0; i < kGroups; ++i) {
      const uint32_t smr = get (0x800 + 4 * i);
      if (!(smr >> 31) || ((smr ^ stream) & 0x7fff & ~(smr >> 16))) continue;
      assert (bank == ~0U && "one stream, two groups");
      const uint32_t s2cr = get (0xc00 + 4 * i);
      if ((s2cr >> 16) & 3) return { true, bank, 0, false };
      bank = s2cr & 255;
    }
    if (bank >= kBanks || ((get (0x1000 + 4 * bank) >> 16) & 3) != 1 || !(get (0x1800 + 4 * bank) & 1)) return { true, bank, 0, false };
    const uint32_t cbar = get (0x1000 + 4 * bank), base = cb (bank);
    const bool stage2Wb = ((cbar >> 12) & 15) == 15;
    if (!(get (base) & 1)) return { false, bank, iova, false };   // bypass: no attribute says cacheable
    const uint16_t asid = uint16_t (get (base + 0x24) >> 16);
    for (const Entry &e : tlb)
      if (iova >= e.first && iova - e.first < e.bytes && (e.global || e.asid == asid))
        return { write && !e.writable, bank, e.pa + (iova - e.first), e.coherent && stage2Wb };
    Entry e {};
    if (!walk (base, iova, &e)) return { true, bank, 0, false };
    e.asid = asid;
    tlb.push_back (e);
    return { write && !e.writable, bank, e.pa + (iova - e.first), e.coherent && stage2Wb };
  }
  bool walk (uint32_t base, uint64_t iova, Entry *e)
  {
    ++walks;
    const uint32_t tcr = get (base + 0x30), tcr2 = get (base + 0x10);
    const unsigned bits = 64 - (tcr & 63);
    const unsigned sign = ((tcr2 >> 15) & 7) == 7 ? 64 : 31;    // SEP: 7 the upstream address, 0 bit 31
    if (iova >> bits || (sign < 64 && (iova >> sign & 1))) return false;
    uint64_t table = (uint64_t (get (base + 0x24) & 0xffff) << 32) | (get (base + 0x20) & ~0xfffU);
    for (unsigned level = startLevel; level < 4; ++level) {
      const unsigned shift = 39 - 9 * level;
      const auto at = words.find (table + 8 * ((iova >> shift) & 511));
      if (at == words.end () || !(at->second & 1)) return false;
      const uint64_t d = at->second;
      if (level < 3 && (d & 2)) { table = d & 0x0000fffffffff000ULL; continue; }
      if ((level == 3) != bool (d & 2) || level == 0 || !(d >> 10 & 1)) return false;
      const uint32_t mair = get (base + 0x38) >> (8 * (d >> 2 & 3)) & 0xff;
      e->bytes = 1ULL << shift;
      e->first = iova & ~(e->bytes - 1);
      e->pa = (d & 0x0000fffffffff000ULL) & ~(e->bytes - 1);
      e->global = !(d >> 11 & 1);
      e->writable = (d >> 6 & 3) == 1;
      e->coherent = mair == 0xff && (d >> 8 & 3) == 3;
      return true;
    }
    return false;
  }
};
