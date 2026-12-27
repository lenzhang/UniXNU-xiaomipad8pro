// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// In-memory descriptor and allocator. UfsModel runs the production PRDT,
// cache/barrier, doorbell, retry, response and quarantine paths.
#include "../../NativeUfs/tests/UfsModel.h"

namespace {
using UInt64 = uint64_t;
constexpr size_t page = 4096;
constexpr uint64_t first = 700;
constexpr unsigned kIODirectionOut = 1, kIODirectionIn = 2;
constexpr IOReturn kIOReturnNoMemory = 0xe00002bd;
using Bytes = std::vector<uint8_t>;

uint64_t hashBytes (const uint8_t *p, size_t length)
{
  uint64_t hash = 14695981039346656037ULL;
  while (length--) hash = (hash ^ *p++) * 1099511628211ULL;
  return hash;
}

struct Stage {
  alignas (16384) uint8_t storage[kDataMax + page];
  uint8_t *base;
  size_t capacity, hole;
  bool noAligned, noData, unaligned, aligned, owned;
  unsigned frees;
} stage;

void *allocate (size_t n, bool aligned)
{
  assert (!stage.owned && n && n <= kDataMax);
  if (aligned ? stage.noAligned : stage.noData) return nullptr;
  stage.capacity = n;
  stage.aligned = aligned;
  stage.owned = true;
  stage.base = stage.storage + (!aligned && stage.unaligned ? 1 : 0);
  gTestStages = { { stage.base, n } };
  return stage.base;
}

void release (void *p, size_t n, bool aligned)
{
  assert (stage.owned && stage.aligned == aligned && stage.base == p && stage.capacity == n);
  assert (!gSlotsBusy);
  memset (p, 0xcc, n);
  stage.owned = false;
  gTestStages.clear ();
  ++stage.frees;
}

void *IOMallocAligned (size_t bytes, size_t alignment) { assert (alignment == page); return allocate (bytes, true); }
void *IOMallocData (size_t bytes) { return allocate (bytes, false); }
void IOFreeAligned (void *p, size_t bytes) { release (p, bytes, true); }
void IOFreeData (void *p, size_t bytes) { release (p, bytes, false); }

uint64_t mapStage (const uint8_t *p)
{
  const auto offset = uintptr_t (p) - uintptr_t (stage.base);
  if (offset >= stage.capacity || offset == stage.hole) return 0;
  assert (stage.owned && offset % page == 0);
  return gHost.phys + m.device.size () + 2 * offset; // force one PRD per page
}

struct IOMemoryDescriptor {
  unsigned direction = kIODirectionOut;
  Bytes client, stale;
  size_t start = 0, copied = 0, shortAt = SIZE_MAX;
  unsigned calls = 0;
  uint64_t getLength () const { return client.size () - start; }
  unsigned getDirection () const { return direction; }
  size_t readBytes (uint64_t at, void *dst, size_t n)
  {
    assert (stage.owned && dst == stage.base && n <= stage.capacity && !gSlotsBusy);
    assert (at == copied && at + n <= getLength ());
    ++calls;
    if (at == shortAt) --n;
    auto *src = client.data () + start + at;
    // The client's WC view has the current bytes. Its simulated WB alias is
    // stale. Mutate each returned range before the controller sees the PRDT.
    assert (memcmp (stale.data () + start + at, src, n));
    memcpy (dst, src, n);
    memset (src, 0x77, n);
    copied += n;
    return n;
  }
  size_t writeBytes (uint64_t at, const void *src, size_t n)
  {
    assert (at + n <= getLength ());
    if (at == shortAt) --n;
    memcpy (client.data () + start + at, src, n);
    return n;
  }
} md;

struct IOStorageAttributes {};
struct IOStorageCompletion {
  void *target, *parameter;
  void (*action) (void *, void *, IOReturn, uint64_t);
};
struct NativeUfsSharedBlock {
  StoreWindow window;
  bool isInactive () const { return false; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *);
};
#include "../SharedWrite.h"
#include "SharedCall.inc"

struct Result {
  unsigned calls;
  IOReturn status;
  uint64_t done;
  size_t slotBytes, directBytes;
  Bytes payload;
} result;

void complete (void *target, void *parameter, IOReturn status, uint64_t done)
{
  assert (target == &md && parameter == &result && !result.calls && !gSlotsBusy);
  assert (stage.frees == 1 || (stage.owned && gHost.poisoned && status != kIOReturnSuccess));
  ++result.calls;
  result.status = status;
  result.done = done;
  std::fill (md.client.begin (), md.client.end (), 0x99);
}
IOStorageCompletion completion { &md, &result, complete };

Bytes expected;
unsigned cases;
void setup (size_t pages, size_t start = 0)
{
  ++cases;
  reset ();
  assert (hostSharedOpen ({ first - 2, pages + 2 }));
  stage = {};
  stage.hole = SIZE_MAX;
  gTestDmaMap = mapStage;
  m.stageDevice.resize (2 * kDataMax, 0xa5);
  md = {};
  md.start = start;
  md.client.resize (start + pages * page);
  for (size_t i = 0; i < md.client.size (); ++i) md.client[i] = uint8_t (13 * i + 31 * (i / page));
  md.stale.resize (md.client.size (), 0x11);
  expected.assign (md.client.begin () + start, md.client.end ());
  result = {};
  m.onBlockCommand = [] (uint8_t lun, const uint8_t *cdb, uint8_t *data) {
    assert (!lun && cdb[0] == 0x2a && cdb[1] == 8);
    assert (loadBe32 (cdb + 2) == first + result.payload.size () / page);
    const size_t n = (unsigned (cdb[7]) * 256 + cdb[8]) * page;
    assert (n && n <= kDataMax && n + result.payload.size () <= expected.size ());
    if (m.lastPrds[0].addr == ufsSlot (m.lastSlot).dataPhys) {
      assert (m.lastPrds.size () == 1 && m.lastPrds[0].bytes == n);
      result.slotBytes += n;
    } else {
      assert (stage.owned && m.lastPrds.size () == n / page);
      for (size_t i = 0; i < n / page; ++i)
        assert (m.lastPrds[i].addr == mapStage (stage.base + i * page) && m.lastPrds[i].bytes == page);
      result.directBytes += n;
    }
    assert (!memcmp (data, expected.data () + result.payload.size (), n));
    result.payload.insert (result.payload.end (), data, data + n);
  };
}

IOReturn submit ()
{
#ifdef COMPOSED_CALL
  return NativeUfsSharedBlock { gSharedWindow }.doAsyncReadWrite (&md, 2, expected.size () / page, nullptr, &completion);
#else
  return ufsWriteShared (&md, first, expected.size () / page, &completion);
#endif
}

void check (size_t slotBytes, unsigned commands = 1)
{
  assert (submit () == kIOReturnSuccess);
  assert (result.calls == 1 && result.status == kIOReturnSuccess && result.done == expected.size ());
  assert (md.copied == expected.size () && m.doorbells == commands && stage.frees == 1);
  assert (result.slotBytes == slotBytes && result.directBytes == expected.size () - slotBytes);
  const auto hash = hashBytes (result.payload.data (), result.payload.size ());
  assert (hash == hashBytes (expected.data (), expected.size ()) && result.payload == expected);
  std::printf ("snapshot=%zu slot=%zu direct=%zu hash=%016llx\n", md.copied, slotBytes, result.directBytes,
               static_cast<unsigned long long> (hash));
}

void entryPoint ()
{
  setup (kDataMax / page + 1);
  NativeUfsSharedBlock shared { gSharedWindow };
  assert (shared.doAsyncReadWrite (&md, 2, expected.size () / page, nullptr, &completion) == kIOReturnSuccess);
  assert (result.calls == 1 && !result.status && result.done == expected.size () && result.payload == expected);
#ifdef COMPOSED_CALL
  assert (result.directBytes == md.copied && !result.slotBytes);
#else
  assert (!result.directBytes && result.slotBytes == md.copied);
#endif
  std::printf ("entry snapshot=%zu slot=%zu direct=%zu hash=%016llx\n", md.copied, result.slotBytes, result.directBytes,
               static_cast<unsigned long long> (hashBytes (result.payload.data (), result.payload.size ())));

  setup (1);
  shared.window = gSharedWindow;
  assert (shared.doAsyncReadWrite (&md, 3, 1, nullptr, &completion) == kIOReturnBadArgument);
  assert (shared.doAsyncReadWrite (&md, 2, 0, nullptr, &completion) == kIOReturnBadArgument);
  md.client.pop_back ();
  assert (shared.doAsyncReadWrite (&md, 2, 1, nullptr, &completion) == kIOReturnBadArgument);
  assert (!result.calls && !m.doorbells && !stage.owned);

  for (bool shortRead : { false, true }) {
    setup (1);
    md.direction = kIODirectionIn;
    if (shortRead) md.shortAt = 0;
    m.onBlockCommand = [] (uint8_t, const uint8_t *cdb, uint8_t *) { assert (cdb[0] == 0x28); };
    assert (shared.doAsyncReadWrite (&md, 2, 1, nullptr, &completion) == kIOReturnSuccess);
    assert (result.calls == 1 && result.status == (shortRead ? kIOReturnIOError : kIOReturnSuccess));
    assert (result.done == (shortRead ? 0 : page) && m.doorbells == 1 && stage.frees == 1);
  }
}

void failures ()
{
  setup (1);
  stage.noAligned = stage.noData = true;
  assert (submit () == kIOReturnNoMemory && !md.calls && !result.calls && !m.doorbells);

  for (size_t at : { size_t (0), size_t (kDataMax) }) {
    setup (kDataMax / page + 1);
    md.shortAt = at;
    assert (submit () == kIOReturnSuccess && result.calls == 1 && result.status == kIOReturnIOError);
    assert (result.done == at && result.payload.size () == at && m.doorbells == at / kDataMax && stage.frees == 1);
  }

  for (auto fault : { Fault::Residual, Fault::Underflow, Fault::CheckCondition, Fault::Ocs }) {
    setup (2);
    m.fault = fault;
    assert (submit () == kIOReturnSuccess && result.calls == 1 && result.status != kIOReturnSuccess);
    assert (!result.done && m.doorbells == 1 && stage.frees == 1);
  }

  setup (1);
  gSharedOpen = false;
  assert (hostStoreOpen (first, 1)); // an ordinary store window does not authorize this write
  assert (submit () == kIOReturnSuccess && result.calls == 1 && result.status == kIOReturnBadArgument);
  assert (!result.done && !m.doorbells && stage.frees == 1);
}

// Leave command two posted, then let the controller fetch its PRDs and data
// only after timeout, client completion and client reuse.
uint32_t pending;
uint64_t deferSecond (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (op == 1 && address == 0x58 && m.doorbells == 1) {
    assert (!pending && m.released);
    reg (0x58) |= pending = static_cast<uint32_t> (value);
    m.now += 3000000;
    return 0;
  }
  return io (op, address, value, bytes);
}

void late (bool bounce)
{
  setup (2 * kDataMax / page + 1);
  if (bounce) stage.hole = page;
  pending = 0;
  callback = deferSecond;
  assert (submit () == kIOReturnSuccess && result.calls == 1 && result.status == kIOReturnTimeout);
  assert (result.done == kDataMax && md.calls == 2 && result.payload.size () == kDataMax);
  assert (pending && gHost.poisoned && stage.owned == !bounce && stage.frees == unsigned (bounce));
  doorbell (pending);
  assert (m.doorbells == 2 && result.calls == 1 && result.done == kDataMax);
  assert (result.payload.size () == 2 * kDataMax && result.payload == Bytes (expected.begin (), expected.end () - page));
  assert (result.directBytes == (bounce ? 0 : 2 * kDataMax));
  assert (stage.owned == !bounce);
}
}

int main ()
{
  entryPoint ();
  for (size_t start : { 0, 1, 4095, 4096, 4097 }) { setup (1, start); check (0); }
  setup (kDataMax / page); check (0);
  setup (kDataMax / page + 1, page - 1); check (0, 2);
  setup (2 * kDataMax / page + 1); stage.hole = page; check (2 * kDataMax, 3);
  setup (3); stage.hole = 2 * page; check (3 * page);
  setup (2); gSlotPrds = nullptr; check (2 * page);
  setup (1); stage.noAligned = stage.unaligned = true; check (page);
  setup (1); stage.noAligned = true; check (0);
  setup (2); m.fault = Fault::Busy; m.busyLeft = 2; check (0, 3); assert (md.calls == 1);
  failures ();
  late (false);
  late (true);
  std::printf ("SharedWrite: %u cases passed\n", cases);
}
