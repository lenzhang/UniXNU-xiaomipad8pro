// SPDX-License-Identifier: BSD-2-Clause-Patent
// The production command, queue, recovery and power paths over the emulated apps SMMU (SmmuModel.h) and coherent memory (UfsModel.h):
// every access of the controller goes through the bank the driver itself programmed, next to another stream's bank that maps the same
// addresses elsewhere, and the CPU and the controller see each other's writes only across ufsDmaWmb and ufsDmaRmb.
// The barrier sequence asserted for issue, requeue and completion is that of
// https://github.com/yzddmr6/onepluspad-2pro-macos @ 21140f70a4fe0f8a0c559c88b2d87a7b43c229b1, drivers/soc/ufs/tests/coherent_dma.cpp,
// Copyright (c) 2026 yzddMr6 and contributors (snwct).
// Piano: the emulated mappings, the medium, reset, sleep and timeout.
#include "UfsModel.h"
#include "../SmmuTakeover.h"
#include "SmmuModel.h"

namespace {
constexpr uint32_t kPage = 4096;
constexpr unsigned kStagePages = 128, kTop = SmmuModel::kTopBank;
constexpr uint64_t kFirst = 5000, kBlocks = 4096, kGiB = 1ULL << 30, kElsewhere = 8 * kGiB;
constexpr uint64_t kTable = 0x8a9f94000ULL, kOtherTable = 0x8aa000000ULL;
constexpr uint16_t kOther = 0x1401;          // another driver's stream, translated by the bank below
constexpr uint8_t kGap = 0x4e;               // between the pages of the stage, which are never physically adjacent
alignas (kPage) uint8_t stage[kStagePages][kPage];
SmmuModel smmu;
std::string order;                           // W release, D doorbell, R acquire
std::map<uint64_t, std::vector<uint8_t>> medium;

uint64_t scatter (const uint8_t *p)
{
  const uint64_t at = uint64_t (p - stage[0]);
  return at < sizeof (stage) && !(at % kPage) ? gHost.phys + kDmaBytes + 2 * at : 0;
}
uint8_t pattern (uint64_t block, unsigned at, unsigned round) { return uint8_t (block * 37 + at * 11 + at / 256 + round * 101 + 1); }
void fill (unsigned page, uint64_t block, unsigned round) { for (unsigned i = 0; i < kPage; ++i) stage[page][i] = pattern (block, i, round); }
bool holds (const uint8_t *p, uint64_t block, unsigned round)
{
  for (unsigned i = 0; i < kPage; ++i) if (p[i] != pattern (block, i, round)) return false;
  return true;
}
void store (uint64_t block, unsigned round)
{
  auto &b = medium[block];
  b.resize (kPage);
  for (unsigned i = 0; i < kPage; ++i) b[i] = pattern (block, i, round);
}

void setup (Fault fault = Fault::None)
{
  reset (fault);
  medium.clear ();
  order.clear ();
  memset (stage, 0, sizeof (stage));
  gTestDmaMap = scatter;
  gTestStages = { { stage[0], sizeof (stage) } };
  m.stageDevice.assign (2 * sizeof (stage), kGap);
  assert (hostStoreOpen (kFirst, kBlocks));
  // The other bank first, as a driver that started earlier; then storage's own, by the driver's sequence.
  smmu = SmmuModel {};
  constexpr unsigned other = kTop - 1;
  for (unsigned g = 0; g < 64; ++g)
    smmu.words[kOtherTable + 8 * g] = pianosmmu::stage1Block (g * kGiB + kElsewhere, pianosmmu::kLeafReadWrite | pianosmmu::kLeafInnerShareable);
  const uint32_t base = SmmuModel::cb (other);
  for (auto &w : std::map<uint32_t, uint32_t> { { 0x1000 + 4 * other, kSmmuCbarS1Coherent }, { 0x1800 + 4 * other, 1 }, { base + 0x10, 0x38001 },
         { base + 0x20, uint32_t (kOtherTable) }, { base + 0x24, pianosmmu::ttbrHigh (kOtherTable, other) }, { base + 0x30, 0x80351c },
         { base + 0x38, 0x0444ff }, { base, kUfsSmmuSctlr }, { 0xc00 + 4 * 9, other }, { 0x800 + 4 * 9, 0x80000000U | kOther } })
    smmu.reg[w.first] = w.second;
  for (unsigned i = 0; i < kUfsIdentityEntries; ++i) smmu.words[kTable + 8 * i] = ufsIdentityEntry (kTable, i);
  const auto plan = planUfsSmmu (kUfsStream, gHost.phys, kDmaBytes, smmu.rd ());
  assert (!plan.error && plan.bank == kTop);
  assert (!attachUfsIdentity (plan, kUfsStream, kTable, smmu.rd (), smmu.wr (), [] { return true; }));
  smmu.order.clear ();
  m.onAccess = [] (uint64_t address, uint64_t bytes, bool write) {
    for (uint64_t at = address & ~uint64_t (kPage - 1); at < address + bytes; at += kPage) {
      // The other stream uses the same address on both sides of ours; now and then the TLB has lost everything, and either stream is
      // the first to load it again.
      static unsigned accesses = 0;
      const unsigned n = ++accesses;
      if (n % 5 == 0) smmu.tlb.clear ();
      const auto theirs = [&] {
        const auto a = smmu.access (kOther, at, write);
        assert (!a.fault && a.bank == kTop - 1 && a.pa == at + kElsewhere);
      };
      if (n & 1) theirs ();
      const auto ours = smmu.access (kUfsStream, at, write);
      assert (!ours.fault && ours.bank == kTop && ours.pa == at && ours.coherent);
      theirs ();
    }
  };
  m.onBarrier = [] (bool release) { order += release ? 'W' : 'R'; };
  m.onDoorbell = [] (unsigned slot, const uint8_t *cmd) {
    assert (!order.empty () && order.back () == 'W');
    order += 'D';
    // Nothing of the command was written after its release: the controller fetches what the CPU has.
    const UfsSlot s = ufsSlot (slot);
    assert (!memcmp (deviceUtrd (slot), s.utrd, 32) && !memcmp (cmd, s.ucd, kUcdStride));
  };
  m.onBlockCommand = [] (uint8_t, const uint8_t *cdb, uint8_t *data) {
    if (cdb[0] != 0x28 && cdb[0] != 0x2a) return;
    const uint64_t lba = loadBe32 (cdb + 2);
    for (unsigned i = 0, n = unsigned (cdb[7]) << 8 | cdb[8]; i < n; ++i) {
      if (cdb[0] == 0x2a) medium[lba + i].assign (data + i * kPage, data + (i + 1) * kPage);
      else if (medium.count (lba + i)) memcpy (data + i * kPage, medium[lba + i].data (), kPage);
    }
  };
}
// The gaps of the stage's memory are nobody's.
void gapsIntact ()
{
  for (unsigned p = 0; p < kStagePages; ++p)
    for (unsigned i = 0; i < kPage; ++i) assert (m.stageDevice[(2 * p + 1) * size_t (kPage) + i] == kGap);
}
void begin (UfsStoreOp &op, uint64_t block, unsigned page, unsigned count, bool write)
{
  assert (hostStoreBegin (op, kFirst + block, count, stage[page], write, false) == kIOReturnSuccess);
}
void end (UfsStoreOp &op) { bool live = true; assert (hostStoreEnd (op, &live) == kIOReturnSuccess && !live); }

// One release before the doorbell, one acquire before the OCS and one before the response and the data; no more, whatever the size.
void barrierOrder ()
{
  setup ();
  assert (hostNop () == 0 && order == "WDRR");
  bool live = true;
  std::vector<uint8_t> out (kPage);
  store (kFirst + 1, 0);
  order.clear ();
  assert (hostRead4k (0, kFirst + 1, 1, out.data (), &live) == 0 && order == "WDRR" && holds (out.data (), kFirst + 1, 0));
  for (unsigned count : { 1U, 32U, kStagePages }) {
    for (unsigned p = 0; p < count; ++p) fill (p, kFirst + p, 1);
    order.clear ();
    assert (hostWrite4k (0, kFirst, count, stage[0], false, &live) == 0 && order == "WDRR" && m.lastPrds.size () == count);
    memset (stage, 0, sizeof (stage));
    order.clear ();
    assert (hostRead4k (0, kFirst, count, stage[0], &live) == 0 && order == "WDRR");
    for (unsigned p = 0; p < count; ++p) assert (holds (stage[p], kFirst + p, 1));
  }
  // The pages of a request themselves, and an answer that asks for another try.
  struct { uint64_t operator() (uint64_t at, uint64_t *length) { *length = kPage; return scatter (stage[at / kPage]); } } pages;
  UfsStoreOp op;
  bool notLendable = true;
  m.fault = Fault::Busy;
  m.busyLeft = 1;
  order.clear ();
  assert (hostStoreBeginPages (op, kFirst, 8, pages, UINT64_MAX, false, false, false, &notLendable) == kIOReturnSuccess && !notLendable);
  end (op);
  assert (order == "WDRRWDRR");
  gapsIntact ();
  puts ("PASS: one release before each doorbell, acquires before the OCS and the response, 4 KiB to 512 KiB, a retry the same");
}

// Fifteen commands on the device at once, reads and writes alternating, collected out of order, the other stream using the same
// addresses between any two accesses.
void interleaved ()
{
  setup ();
  constexpr unsigned lanes = kRegionSlots - 1, count = 8;
  UfsStoreOp op[lanes];
  for (unsigned round = 0; round < 4; ++round) {
    for (unsigned k = 0; k < lanes; ++k) {
      const bool write = (k + round) & 1;
      for (unsigned i = 0; i < count; ++i) {
        const uint64_t block = k * count + i;
        if (write) fill (k * count + i, kFirst + block, round);
        else { store (kFirst + block, round); memset (stage[k * count + i], 0xee, kPage); }
      }
      begin (op[k], k * count, k * count, count, write);
    }
    assert (gSlotsBusy == lanes);
    for (unsigned n = 0; n < lanes; ++n) end (op[(n * 7 + round) % lanes]);
    for (unsigned k = 0; k < lanes; ++k)
      for (unsigned i = 0; i < count; ++i) {
        assert (holds (stage[k * count + i], kFirst + k * count + i, round));
        assert (holds (medium[kFirst + k * count + i].data (), kFirst + k * count + i, round));
      }
  }
  gapsIntact ();
  assert (!gSlotsBusy && smmu.order.empty ());
  puts ("PASS: 15 commands in flight, reads and writes, another bank translating the same addresses in between: no stale translation");
}

// The same slot, the same pages: a shorter table after a longer one, new data each time.
void slotReuse ()
{
  setup ();
  ufs_test_slots (2);
  UfsStoreOp op;
  for (unsigned round = 0; round < 64; ++round) {
    const unsigned count = 1 + (63 - round) % 32;
    for (unsigned i = 0; i < count; ++i) fill (i, kFirst + i, round);
    begin (op, 0, 0, count, true);
    assert (op.slot.index == 0 && m.lastPrds.size () == count);
    end (op);
    for (unsigned i = 0; i < count; ++i) { assert (holds (medium[kFirst + i].data (), kFirst + i, round)); store (kFirst + i, round + 100); }
    begin (op, 0, 0, count, false);
    end (op);
    for (unsigned i = 0; i < count; ++i) assert (holds (stage[i], kFirst + i, round + 100));
  }
  gapsIntact ();
  puts ("PASS: one slot reused 128 times: no stale entry, table, response or data");
}

// Writes that differ only in the bytes around each page boundary, and reads between two pages the CPU keeps writing.
void pageBoundaries ()
{
  setup ();
  bool live = true;
  constexpr unsigned count = 16;
  for (unsigned p = 0; p < count; ++p) fill (p, kFirst + p, 0);
  assert (hostWrite4k (0, kFirst, count, stage[0], false, &live) == 0);
  for (unsigned p = 0; p < count; ++p) { stage[p][0] ^= 0x80; stage[p][kPage - 1] ^= 0x40; }
  assert (hostWrite4k (0, kFirst, count, stage[0], false, &live) == 0);
  for (unsigned p = 0; p < count; ++p) {
    const auto &b = medium[kFirst + p];
    assert (b[0] == uint8_t (pattern (kFirst + p, 0, 0) ^ 0x80) && b[kPage - 1] == uint8_t (pattern (kFirst + p, kPage - 1, 0) ^ 0x40));
    assert (b[1] == pattern (kFirst + p, 1, 0) && b[kPage - 2] == pattern (kFirst + p, kPage - 2, 0));
  }
  store (kFirst + 40, 3); store (kFirst + 41, 3);
  UfsStoreOp op;
  begin (op, 40, 1, 2, false);
  stage[0][kPage - 1] = 0x5a; stage[3][0] = 0xa5;      // while the read owns the pages between them
  end (op);
  assert (holds (stage[1], kFirst + 40, 3) && holds (stage[2], kFirst + 41, 3) && stage[0][kPage - 1] == 0x5a && stage[3][0] == 0xa5);
  gapsIntact ();
  puts ("PASS: page boundary writes reach the medium exactly; neighbours written by the CPU during a read keep their bytes");
}

// The controller wrote but never completed: nothing is acquired, the pages stay its own, and nothing is released again.
void timeout ()
{
  for (Fault fault : { Fault::StuckWithReply, Fault::Timeout, Fault::Fatal }) {
    setup (fault);
    store (kFirst, 1);
    memset (stage, 0xee, sizeof (stage));
    bool live = false;
    assert (hostRead4k (0, kFirst, 1, stage[0], &live) != kIOReturnSuccess && live);
    if (fault != Fault::Timeout) assert (order == "WD");
    else assert (order.substr (0, 2) == "WD" && order.find ('W', 1) == std::string::npos);    // polled the OCS, which stayed invalid
    // With its data written but the doorbell still set, the CPU has not looked.
    if (fault == Fault::StuckWithReply) assert (m.stageDevice[0] == pattern (kFirst, 0, 1));
    assert (std::all_of (stage[0], stage[0] + kPage, [] (uint8_t c) { return c == 0xee; }));
    const std::string before = order;
    assertQuarantined ();
    assert (order == before);
  }
  puts ("PASS: a command that never completes hands nothing back; no barrier or doorbell after the quarantine");
}

// The host reset clears two commands; both are rung again from the descriptors the CPU still owns the only copy of.
void resetAndRequeue ()
{
  setup (Fault::Stuck);
  m.faultLeft = 2;
  gRecover.mode = kRecoverReset;
  assert (hostAhitSet (1000) == 0);
  UfsStoreOp write, read;
  for (unsigned i = 0; i < 4; ++i) { fill (i, kFirst + i, 2); store (kFirst + 8 + i, 2); }
  begin (write, 0, 0, 4, true);
  begin (read, 8, 8, 4, false);
  assert (!medium.count (kFirst));
  end (write);
  end (read);
  assert (m.resets == 1 && gRecover.requeued == 2 && !gHost.poisoned);
  for (unsigned i = 0; i < 4; ++i) assert (holds (medium[kFirst + i].data (), kFirst + i, 2) && holds (stage[8 + i], kFirst + 8 + i, 2));
  // Every doorbell, the recovery's own and the requeues included, behind its own release (onDoorbell); the bank left as it was.
  assert (std::count (order.begin (), order.end (), 'D') == long (m.doorbells) && smmu.order.empty ());
  puts ("PASS: host reset with a write and a read in flight: both rung again behind a release, the stream's bank untouched");
}

void sleep ()
{
  setup ();
  bool live = true;
  for (unsigned round = 0; round < 3; ++round) {
    fill (0, kFirst, round);
    assert (hostWrite4k (0, kFirst, 1, stage[0], false, &live) == 0);
    const unsigned syncs = m.syncs;
    order.clear ();
    assert (hostSuspend () && m.syncs == syncs + 1 && order == "WDRR");
    memset (stage[0], 0, kPage);
    order.clear ();
    assert (hostResume () && order == "WDRR");          // the wake's NOP OUT
    assert (hostRead4k (0, kFirst, 1, stage[0], &live) == 0 && holds (stage[0], kFirst, round));
  }
  assert (smmu.order.empty ());
  puts ("PASS: three sleeps: the cache sync and the wake's NOP through the same bank and barriers, data written before read after");
}
}  // namespace

int main ()
{
  barrierOrder ();
  interleaved ();
  slotReuse ();
  pageBoundaries ();
  timeout ();
  resetAndRequeue ();
  sleep ();
}
