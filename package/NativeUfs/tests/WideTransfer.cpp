// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wide PRDT commands through the production slot, command and completion code.
#include "UfsModel.h"
#include "../../NativeRamBlock/SplitDirect.h"

namespace {
constexpr uint32_t kPage = 4096;
constexpr unsigned kPages = kXferMax / kPage;
constexpr uint64_t kFirst = 100;
static_assert (kPages == kMaxPrds && kPages == DirectSplit::kUfsMaxLendablePages);
static_assert (kPrdMax == DirectSplit::kUfsMaxSegmentBytes);

alignas (16384) uint8_t stage[kXferMax];
alignas (4096) uint8_t regionB[kRegionBBytes], list[4096];
uint64_t stageBase;
constexpr uint8_t kGuard = 0x4e;

uint64_t scatter (const uint8_t *p)
{
  const auto at = reinterpret_cast<uintptr_t> (p) - reinterpret_cast<uintptr_t> (stage);
  return at < sizeof (stage) && !(at % kPage) ? stageBase + 2 * at : 0;
}

void setup (unsigned slots)
{
  reset ();
  const unsigned a = std::min (slots, unsigned (kRegionSlots));
  const uint32_t bytesA = a == 1 ? kDmaBytesOneSlot : a == 8 ? kDmaBytesEightSlots : kDmaBytes;
  m.device.resize (bytesA + (slots == kSlots ? kRegionBBytes : 0));
  if (slots == kSlots) {
    memset (list, kGuard, sizeof (list));
    memset (regionB, kGuard, sizeof (regionB));
    gTestRegionB = regionB;
    hostSlotGeometryRegionA (a, list);
    hostSlotGeometryRegionB (list, regionB, gHost.phys + bytesA);
    hostSlotsInit (kSlots, nullptr);
  } else {
    ufs_test_slots (slots);
  }
  for (unsigned s = 0; s < slots; ++s) {
    const auto slot = ufsSlot (s);
    const uint64_t base = gHost.phys + (s >= kRegionSlots ? bytesA : 0);
    const uint64_t end = base + (s >= kRegionSlots ? kRegionBBytes : bytesA);
    assert (slot.ucdPhys >= base && slot.ucdPhys % 128 == 0 && slot.ucdPhys + kUcdStride <= end);
    assert (slot.dataPhys >= base && slot.dataPhys % kPage == 0 && slot.dataPhys + kDataMax <= end);
    for (unsigned t = 0; t < slots; ++t) {
      const auto other = ufsSlot (t);
      assert (slot.ucdPhys + kUcdStride <= other.dataPhys || other.dataPhys + kDataMax <= slot.ucdPhys);
      if (s == t) continue;
      assert (slot.ucdPhys + kUcdStride <= other.ucdPhys || other.ucdPhys + kUcdStride <= slot.ucdPhys);
      assert (slot.dataPhys + kDataMax <= other.dataPhys || other.dataPhys + kDataMax <= slot.dataPhys);
    }
  }
  stageBase = gHost.phys + m.device.size ();
  m.stageDevice.resize (2 * kXferMax, kGuard);
  gTestDmaMap = scatter;
  assert (hostStoreOpen (kFirst, kPages));
}

void checkWidePrdt (const UfsSlot &slot)
{
  const auto *entry = reinterpret_cast<const uint32_t *> (slot.utrd);
  const auto *prd = reinterpret_cast<const uint32_t *> (slot.ucd + kPrdtOffset);
  assert (entry[7] == 0x01000400U);   // PRDTO 1024 bytes / 4, PRDTL 1024 entries.
  assert (m.lastPrds.size () == kPages);
  for (unsigned i = 0; i < kPages; ++i, prd += 4) {
    const auto expected = scatter (stage + i * kPage);
    assert ((uint64_t (prd[1]) << 32 | prd[0]) == expected && !prd[2] && prd[3] == kPage - 1);
    assert (m.lastPrds[i].addr == expected && m.lastPrds[i].bytes == kPage);
  }
  assert (std::all_of (slot.data, slot.data + kDataMax, [] (uint8_t c) { return c == kGuard; }));
}

void roundTrip (unsigned slots)
{
  setup (slots);
  const unsigned lastDataSlot = slots == 1 ? 0 : slots - 2;
  for (unsigned k = 0; k < lastDataSlot; ++k) assert (ufs_test_slot_take () == static_cast<int> (k));
  const auto slot = ufsSlot (lastDataSlot);
  memset (slot.data, kGuard, kDataMax);
  const auto next = ufsSlot (lastDataSlot + 1);
  if (slots > 1) memset (next.ucd, kGuard, kUcdStride);
  std::vector<uint8_t> expected (kXferMax);
  for (size_t i = 0; i < expected.size (); ++i) expected[i] = uint8_t (i / kPage + 13 * i);
  memcpy (stage, expected.data (), expected.size ());
  bool live = true;
  assert (hostWrite4k (0, kFirst, kPages, stage, true, &live) == kIOReturnSuccess && !live && m.doorbells == 1);
  assert (m.written == expected && m.lastSlot == lastDataSlot);
  checkWidePrdt (slot);
  memset (stage, 0, sizeof (stage));
  m.onBlockCommand = [&] (uint8_t, const uint8_t *cdb, uint8_t *payload) {
    assert (cdb[0] == 0x28);
    memcpy (payload, expected.data (), expected.size ());
  };
  assert (hostRead4k (0, kFirst, kPages, stage, &live) == kIOReturnSuccess && !live && m.doorbells == 2);
  assert (!memcmp (stage, expected.data (), expected.size ()));
  checkWidePrdt (slot);
  if (slots > 1) assert (std::all_of (next.ucd, next.ucd + kUcdStride, [] (uint8_t c) { return c == kGuard; }));
  for (unsigned k = 0; k < lastDataSlot; ++k) ufs_test_slot_give (k);
  assert (!gSlotsBusy);
}

void timeout (bool write, bool detached)
{
  setup (kSlots);
  memset (stage, kGuard, sizeof (stage));
  m.fault = Fault::Timeout;
  bool live = false;
  unsigned cacheOps = 0;
  m.onCache = [&] (bool clean, uint64_t, uint64_t bytes) {
    if (bytes == kXferMax) { assert (clean); ++cacheOps; }
  };
  if (detached) {
    UfsStoreOp op;
    assert (hostStoreBegin (op, kFirst, kPages, stage, write, false, false, true) == kIOReturnSuccess);
    assert (op.slot.index != 0 && gDetached == op.slot.bit);
    assert (hostStoreEnd (op, &live) == kIOReturnTimeout && !gDetached);
  } else {
    const auto status = write ? hostWrite4k (0, kFirst, kPages, stage, false, &live) : hostRead4k (0, kFirst, kPages, stage, &live);
    assert (status == kIOReturnTimeout);
  }
  assert (live && m.doorbells == 1 && cacheOps == 1 && !gSlotsBusy);
  assert (std::all_of (stage, stage + sizeof (stage), [] (uint8_t c) { return c == kGuard; }));
  const std::vector<uint8_t> oldB (regionB, regionB + sizeof (regionB));
  const std::vector<uint8_t> oldList (list, list + sizeof (list));
  assertQuarantined ();
  assert (hostRead4k (0, kFirst, 1, stage, &live) != kIOReturnSuccess && !live);
  assert (std::equal (oldB.begin (), oldB.end (), regionB) && std::equal (oldList.begin (), oldList.end (), list));
}

void noWorkspace ()
{
  setup (kRegionSlots);
  gSlotPrds = nullptr;
  constexpr uint32_t blocks = 2 * kDataMax / kPage;
  memset (stage, 0x41, blocks * kPage);
  UfsStoreOp op;
  assert (hostStoreBegin (op, kFirst, blocks, stage, true, false) == kIOReturnBusy && !m.doorbells);
  bool live = true;
  assert (hostWrite4k (0, kFirst, blocks, stage, false, &live) == kIOReturnSuccess && !live && m.doorbells == 2);
  assert (m.lastPrds.size () == 1 && m.lastPrds[0].addr == ufsSlot (0).dataPhys);
  assert (hostRead4k (0, kFirst, blocks, stage, &live) == kIOReturnSuccess && !live && m.doorbells == 4);
  assert (!gSlotsBusy && std::all_of (stage, stage + blocks * kPage, [] (uint8_t c) { return c == 0x7b; }));
}

void mix (unsigned reserve)
{
  setup (kSlots);
  gSlotReserve = reserve;
  constexpr unsigned detached = 12, split = 8;
  std::vector<UfsStoreOp> ops (detached + 2 * split);
  const uint32_t n = 4;
  memset (stage, kGuard, sizeof (stage));
  const unsigned earlyRead = detached + 1;
  bool retireEarly = false, live = false;
  for (unsigned i = 0; i < ops.size (); ++i) {
    const bool pipe = i < detached, write = pipe || i >= detached + split;
    const bool spare = !pipe && i != detached && i != detached + split;
    uint8_t *buffer = stage + i * n * kPage;
    const uint64_t lba = kFirst + i * n;
    const auto status = hostStoreBegin (ops[i], lba, n, buffer, write, false, spare, pipe);
    if (status == kIOReturnBusy) {
      assert (reserve == 4 && i + 1 == ops.size () && !retireEarly);
      assert (hostStoreEnd (ops[earlyRead], &live) == kIOReturnSuccess && !live);
      retireEarly = true;
      assert (hostStoreBegin (ops[i], lba, n, buffer, write, false, spare, pipe) == kIOReturnSuccess);
    } else {
      assert (status == kIOReturnSuccess);
    }
    assert (!pipe || ops[i].slot.index > 0);
    assert (m.lastPrds.size () == n);
    for (unsigned j = 0; j < i; ++j)
      if (!retireEarly || j != earlyRead) assert (ops[j].slot.index != ops[i].slot.index);
  }
  assert (retireEarly == (reserve == 4));
  assert (gSlotsPeak == ops.size () - retireEarly && __builtin_popcount (gDetached) == detached);
  const unsigned doors = m.doorbells;
  std::vector<uint8_t> ordinary (kPage);
  assert (hostRead4k (0, kFirst + 200, 1, ordinary.data ()) == kIOReturnSuccess && m.doorbells == doors + 1);
  assert (ops[detached].slot.index == 0 && hostStoreEnd (ops[detached], &live) == kIOReturnSuccess && !live);
  assert (hostSlotLimitSet (1) == 1);
  assert (hostRead4k (0, kFirst + 201, 1, ordinary.data ()) == kIOReturnSuccess && m.lastSlot == 0);
  UfsStoreOp blocked;
  assert (hostStoreBegin (blocked, kFirst + 202, 1, stage, true, false, false, true) == kIOReturnBusy);
  for (unsigned i = ops.size (); i-- > 0;) {
    if (i != detached && (!retireEarly || i != earlyRead)) assert (hostStoreEnd (ops[i], &live) == kIOReturnSuccess && !live);
    const bool read = i >= detached && i < detached + split;
    const uint8_t byte = read ? 0x7b + ops[i].slot.index : kGuard;
    const uint8_t *start = stage + i * n * kPage;
    assert (std::all_of (start, start + n * kPage, [byte] (uint8_t c) { return c == byte; }));
  }
  assert (!gSlotsBusy && !gOutstanding && !gDetached && gSlotFree == 1);
  assert (hostSlotLimitSet (31) == 31 && gSlotFree == 0x7fffffffU);
}
}

int main ()
{
  for (unsigned slots : {1U, 8U, 16U, 32U}) roundTrip (slots);
  for (bool write : {false, true}) for (bool detached : {false, true}) timeout (write, detached);
  noWorkspace ();
  mix (2);
  mix (4);
  puts ("PASS: 4 MiB read/write, 1024 scattered PRDs, exact UTRD fields, 1/8/16/32-slot DMA bounds, four wide timeout cases and workspace-allocation fallback");
  puts ("PASS: 12 detached writes, 8 staged read lanes, 8 staged write lanes and ordinary I/O on the 32-slot transport with reserves of 2 and 4");
}
