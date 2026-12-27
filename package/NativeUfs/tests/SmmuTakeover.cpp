// SPDX-License-Identifier: BSD-2-Clause-Patent
// The storage stream's bank on the emulated apps SMMU (SmmuModel.h): the planner's checks, then the register sequence the driver runs,
// judged by what the stream's own accesses get.
// The planner's cases are from https://github.com/yzddmr6/onepluspad-2pro-macos @ a1ee0762eba612e5efb32af146b3ac67b8b68ba9 and
// 21140f70a4fe0f8a0c559c88b2d87a7b43c229b1, drivers/soc/ufs/tests/{smmu_takeover,coherent_dma}.cpp, Copyright (c) 2026 yzddMr6 and
// contributors (snwct). Piano: the emulated mappings and the hand-off of piano's firmware.
#include "../SmmuTakeover.h"
#include "SmmuModel.h"
#include <cstdio>
#include <cstring>

namespace {
constexpr uint64_t kDma = 0x880000000ULL, kBytes = 0x100000, kTable = 0x8a9f94000ULL, kGiB = 1ULL << 30;
constexpr unsigned kTop = SmmuModel::kTopBank;
constexpr uint16_t kOther = 0x1401;                      // another driver's stream

void activeBank (SmmuModel &m, unsigned bank, uint32_t ttbr0Hi, uint32_t ttbr1Hi)
{
  m.reg[0x1000 + 4 * bank] = 0x1f300;
  m.reg[0x1800 + 4 * bank] = 1;
  m.reg[SmmuModel::cb (bank) + 0x24] = ttbr0Hi;
  m.reg[SmmuModel::cb (bank) + 0x2c] = ttbr1Hi;
  m.reg[SmmuModel::cb (bank)] = 0x27;
}
// Piano's hand-off (2026-11-11): SID 0x60's exact entry on bank 1, whose translation is off.
void firmwareRoute (SmmuModel &m)
{
  m.reg[0x800 + 4 * 4] = 0x80000060;
  m.reg[0xc00 + 4 * 4] = 1;
  m.reg[0x1000 + 4] = 0x1f300;
  m.reg[0x1800 + 4] = 1;
  m.reg[SmmuModel::cb (1)] = 0x0a9f00e0;
}
UfsSmmuPlan plan (SmmuModel &m) { return planUfsSmmu (kUfsStream, kDma, kBytes, m.rd ()); }
const char *bringUp (SmmuModel &m, uint64_t table = kTable, UfsSmmuPlan *out = nullptr)
{
  for (unsigned i = 0; i < kUfsIdentityEntries; ++i) m.words[table + 8 * i] = ufsIdentityEntry (table, i);
  const UfsSmmuPlan p = plan (m);
  if (out) *out = p;
  unsigned polls = 0;
  return attachUfsIdentity (p, kUfsStream, table, m.rd (), m.wr (), [&] { return ++polls > 100; });
}
bool named (const char *error, const char *text) { return error && !strcmp (error, text); }

void testPlanner ()
{
  { SmmuModel m; const auto p = plan (m); assert (!p.error && p.bank == kTop && !p.smr); }
  // The active-bank scan: both TTBRs count; a bank that is off, a stage-2 bank and the bank itself do not.
  {
    SmmuModel m;
    const auto inUse = [&m] (unsigned skip, unsigned asid) { return sm8750smmu::smmuAsidInUse (SmmuModel::kPages, SmmuModel::kBanks, skip, asid, m.rd ()); };
    assert (!inUse (82, 82));
    activeBank (m, 7, 82U << 16 | 8, 0);
    assert (inUse (82, 82) && !inUse (82, 81) && !inUse (7, 82));
    m.reg[SmmuModel::cb (7)] = 0;
    assert (!inUse (82, 82));
    m.reg[SmmuModel::cb (7)] = 0x27; m.reg[0x1000 + 4 * 7] = 0;
    assert (!inUse (82, 82));
    activeBank (m, 9, 9U << 16, 80U << 16);
    assert (inUse (80, 80));
  }
  { SmmuModel m; activeBank (m, 7, 82U << 16 | 8, 0);
    assert (named (planUfsSmmuBank (kUfsStream, kDma, kBytes, m.rd (), 0).error, "ASID held by active S1 bank") && plan (m).bank == kTop - 1); }
  { SmmuModel m; activeBank (m, 10, 10U << 16, 82U << 16); activeBank (m, 11, 81U << 16 | 8, 11U << 16);
    assert (!plan (m).error && plan (m).bank == kTop - 2); }
  { SmmuModel m; for (unsigned i = 0; i < 8; ++i) activeBank (m, i, (kTop - i) << 16 | 8, 0);
    assert (named (plan (m).error, "ASID held by active S1 bank")); }
  { SmmuModel m; for (unsigned i = 0; i < SmmuModel::kGroups; ++i) m.reg[0x800 + 4 * i] = 0x80000100U + i;
    assert (named (plan (m).error, "no free stream-match group")); }
  // Refused: a masked entry, two entries, addresses beyond the SMMU's width.
  { SmmuModel m; firmwareRoute (m); m.reg[0x800 + 4 * 4] = 0x80030060; assert (named (plan (m).error, "conflicting UFS stream mapping")); }
  { SmmuModel m; firmwareRoute (m); m.reg[0x800 + 4 * 9] = 0x80000060; assert (named (plan (m).error, "conflicting UFS stream mapping")); }
  { SmmuModel m; assert (planUfsSmmu (kUfsStream, (1ULL << 36) - 4096, 8192, m.rd ()).error); }
  puts ("PASS: planner: top bank first, the ASID of an active bank avoided, conflicts and widths refused");
}

void testIdentity ()
{
  for (unsigned level : { 0U, 1U }) {
    SmmuModel m;
    m.startLevel = level;
    firmwareRoute (m);
    UfsSmmuPlan p;
    assert (!bringUp (m, kTable, &p) && p.slot == 4 && p.bank == kTop && !p.reuse);
    // The stream moved only once its new bank translated, and the firmware's bank was left as found.
    size_t enable = 0, route = 0;
    for (size_t i = 0; i < m.order.size (); ++i) {
      if (m.order[i] == SmmuModel::cb (kTop)) enable = i;
      if (m.order[i] == 0xc00 + 4 * 4) route = i;
      assert (m.order[i] != SmmuModel::cb (1) && m.order[i] != 0x800 + 4 * 4);
    }
    assert (enable && route > enable);
    // The words of the bank that carries piano's USB controller (SM8750, 36 bits), but for ASIDPNE and the second attribute.
    const uint32_t cb = SmmuModel::cb (kTop);
    assert (m.reg[0x1000 + 4 * kTop] == 0x1f300 && m.reg[0x1800 + 4 * kTop] == 1 && m.reg[cb] == 0x67 && m.reg[cb + 0x30] == 0x80351c &&
            m.reg[cb + 0x10] == 0x38001 && m.reg[cb + 0x24] == (kTop << 16 | 8) && m.reg[cb + 0x2c] == kTop << 16);
    // Every address is itself, coherent and writable: both DRAM banks, bit 31, GiB and page borders and what straddles them.
    for (uint64_t gib : { 2ULL, 3ULL, 34ULL, 35ULL, 63ULL })
      for (uint64_t at : { gib * kGiB, gib * kGiB + 4095, gib * kGiB + 4096, (gib + 1) * kGiB - 4096, (gib + 1) * kGiB - 1 })
        for (bool write : { false, true }) {
          const auto a = m.access (kUfsStream, at, write);
          assert (!a.fault && a.bank == kTop && a.pa == at && a.coherent);
        }
    assert (m.access (kUfsStream, 1ULL << 36, false).fault && m.access (kOther, kDma, false).fault);
  }
  puts ("PASS: identity bank: coherent, writable, address for address, at either first level; the stream moves after its bank is on");
}

// Two banks take turns at the same input addresses, as Wi-Fi's or the camera's window beside storage.
void testInterleavedBanks ()
{
  SmmuModel m;
  firmwareRoute (m);
  assert (!bringUp (m));
  constexpr unsigned other = kTop - 1;
  constexpr uint64_t otherTable = 0x8b0000000ULL, target = 0x9c0000000ULL;
  // One level-1 page: input GiB 34 goes to another GiB.
  m.words[otherTable + 8 * 34] = pianosmmu::stage1Block (target, pianosmmu::kLeafReadWrite);
  m.reg[0x800 + 4 * 20] = 0x80000000U | kOther;
  m.reg[0xc00 + 4 * 20] = other;
  activeBank (m, other, pianosmmu::ttbrHigh (otherTable, other), pianosmmu::ttbrHigh (0, other));
  const uint32_t cb = SmmuModel::cb (other);
  m.reg[cb + 0x20] = uint32_t (otherTable); m.reg[cb + 0x30] = 0x80351c; m.reg[cb + 0x10] = 0x38001; m.reg[cb + 0x38] = 0xff;
  for (unsigned round = 0; round < 3; ++round)
    for (uint64_t off : { 0ULL, 4095ULL, 4096ULL, 0x3fffffffULL }) {
      const auto theirs = m.access (kOther, 34 * kGiB + off, true), ours = m.access (kUfsStream, 34 * kGiB + off, true);
      assert (!theirs.fault && theirs.pa == target + off);
      assert (!ours.fault && ours.pa == 34 * kGiB + off && ours.coherent);
      if (round) m.write (cb + 0x618, 1), m.write (cb + 0x7f0, 1);   // their invalidation is theirs alone
    }
  assert (m.walks > 2);
  puts ("PASS: interleaved banks: one input address, two streams, each its own page, across the other bank's invalidations");
}

// What the firmware's bank left in the TLB (a global entry matches every bank) must be gone before the first DMA.
void testStaleTranslation ()
{
  SmmuModel m;
  firmwareRoute (m);
  m.tlb.push_back ({ 34 * kGiB, kGiB, 40 * kGiB, 0, true, true, false });
  m.tlb.push_back ({ 34 * kGiB, 4096, 41 * kGiB, uint16_t (kTop), false, true, false });
  assert (!bringUp (m));
  const auto a = m.access (kUfsStream, kDma, true);
  assert (!a.fault && a.pa == kDma && a.coherent);
  puts ("PASS: no translation of the firmware's answers the stream");
}

// The transport is brought up again (its first attempt failed later on): the live bank is not reprogrammed, the stream keeps its slot.
void testAgain ()
{
  SmmuModel m;
  firmwareRoute (m);
  assert (!bringUp (m));
  assert (m.access (kUfsStream, kDma, true).pa == kDma);
  UfsSmmuPlan p;
  assert (!bringUp (m, kTable, &p) && p.slot == 4 && p.bank == kTop - 1);
  const auto a = m.access (kUfsStream, kDma, true);
  assert (!a.fault && a.bank == kTop - 1 && a.pa == kDma && a.coherent);
  assert (m.reg[SmmuModel::cb (kTop - 1) + 0x24] >> 16 == kTop - 1);
  // A bypass bank of an older image that a warm start left on the stream is taken over in place.
  SmmuModel old;
  firmwareRoute (old);
  old.reg[0xc00 + 4 * 4] = kTop; old.reg[0x1000 + 4 * kTop] = 0x10000; old.reg[0x1800 + 4 * kTop] = 1;
  assert (!old.access (kUfsStream, kDma, true).coherent);
  assert (!bringUp (old, kTable, &p) && p.reuse && p.bank == kTop && old.access (kUfsStream, kDma, true).coherent);
  puts ("PASS: a second bring-up takes the next bank and its own ASID; an old bypass bank becomes coherent in place");
}

// A register that does not take its value, or a TLB that never answers, is reported, and the stream is not left on a half-made bank.
void testRefusals ()
{
  const uint32_t cb = SmmuModel::cb (kTop);
  for (uint32_t r : { 0x1000U + 4 * kTop, 0x1800U + 4 * kTop, cb, cb + 0x20, cb + 0x24, cb + 0x2c, cb + 0x30 }) {
    SmmuModel m;
    firmwareRoute (m);
    m.ignored = { r };
    assert (bringUp (m) && m.reg[0xc00 + 4 * 4] == 1);
  }
  { SmmuModel m; firmwareRoute (m); m.ignored = { 0xc00 + 4 * 4 }; assert (named (bringUp (m), "SMMU stream context readback")); }
  { SmmuModel m; m.ignored = { 0x800 + 4 * (SmmuModel::kGroups - 1) }; assert (named (bringUp (m), "SMMU stream mapping readback")); }
  { SmmuModel m; firmwareRoute (m); m.syncStuck = true; assert (named (bringUp (m), "SMMU context TLB sync timeout") && m.reg[0xc00 + 4 * 4] == 1); }
  { SmmuModel m; m.reg[0x28] = 0x5222; assert (named (bringUp (m), "SMMU identity map needs 32..39-bit input")); }
  puts ("PASS: refusals: each register's readback, the TLB sync, a width the table does not cover");
}
}  // namespace

int main ()
{
  testPlanner ();
  testIdentity ();
  testInterleavedBanks ();
  testStaleTranslation ();
  testAgain ();
  testRefusals ();
}
