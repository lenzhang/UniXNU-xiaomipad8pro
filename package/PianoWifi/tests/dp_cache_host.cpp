// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all dp_cache_host.cpp -o /tmp/dp_cache_host && /tmp/dp_cache_host
#include "wifi_rx_model.h"
#include "../WifiBa.h"
#include "../WifiDp.h"
#include "../WifiNet.h"
#include "../WifiSmmuWindow.h"
#include "../WifiRxPool.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pianowifi;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

// The device and the WC alias use memory directly. The cached alias changes only on a simulated invalidate; the device
// sees CPU writes to that alias only on a simulated clean. The same line walker runs in the arm64e maintenance routines.
struct Model {
  static constexpr uint32_t bytes = 8u << 20;   // the rings and the pools at the HE160 depths (WifiDp.h, WifiHw.h)
  static constexpr uint32_t bus = 0x20000000;
  static Model *active;
  uint8_t *memory = static_cast<uint8_t *>(std::aligned_alloc(64, bytes));
  uint8_t *cached = static_cast<uint8_t *>(std::aligned_alloc(64, bytes));
  std::vector<uint32_t> cleaned, invalidated;
  const uint8_t *pendingTxEntry = nullptr;
  uint32_t pendingTxWord = 0, tclDoorbells = 0;
  Arena arena;
  HttRx rx;
  Dp dp;
  ChipIo io{this, read, write};

  Model(bool useCache, uintptr_t line = 64)
  {
    CHECK(memory && cached);
    std::memset(memory, 0xa5, bytes);
    std::memset(cached, 0x6b, bytes);
    active = this;
    arenaInit(arena, memory, bus, bytes, useCache ? cached : nullptr, {line, clean, invalidate});
    CHECK(arenaAlloc(arena, 33, nullptr));
    CHECK(httPlan(rx, arena, true));
    CHECK(dpPlan(dp, arena, &rx));
    CHECK(arenaAlloc(arena, 33, nullptr));
    CHECK(wifi_test::allocateRefill(rx, arena));
    httFill(rx);
    rx.ring[kHttRefill].announced = true;
    dpProgram(dp, io);
    dp.txReady = true;
  }

  ~Model()
  {
    active = nullptr;
    std::free(cached);
    std::free(memory);
  }

  static void sync(const void *start, size_t length, uintptr_t line, bool clean)
  {
    Model &m = *active;
    forEachDmaCacheLine(start, length, line, [&](uintptr_t at) {
      CHECK(at >= uintptr_t(m.cached) && at + line <= uintptr_t(m.cached) + bytes);
      const uint32_t offset = uint32_t(at - uintptr_t(m.cached));
      (clean ? m.cleaned : m.invalidated).push_back(offset);
      uint8_t *cpu = m.cached + offset;
      uint8_t *device = m.memory + offset;
      if (clean) std::memcpy(device, cpu, line);
      else std::memcpy(cpu, device, line);
    });
  }

  static void clean(const void *start, size_t length, uintptr_t line)
  {
    Model &m = *active;
    if (m.pendingTxEntry) CHECK(dpdetail::get32(m.pendingTxEntry) == m.pendingTxWord);
    sync(start, length, line, true);
  }

  static void invalidate(const void *start, size_t length, uintptr_t line) { sync(start, length, line, false); }
  static uint32_t read(void *, uint32_t) { return 0; }
  static void write(void *context, uint32_t address, uint32_t)
  {
    auto &m = *static_cast<Model *>(context);
    if (address == m.dp.tcl.r2) ++m.tclDoorbells;
  }

  static uint8_t *nextEntry(CeRing &r) { return r.va + r.ours * r.words * 4; }
  static void complete(CeRing &r) { *r.theirs = ((r.ours + 1) % r.entries) * r.words; }
};
Model *Model::active = nullptr;

static void checkLines(const std::vector<uint32_t> &lines, uint32_t offset, uint32_t length, uint32_t line)
{
  CHECK(lines.size() == (length + line - 1) / line);
  for (uint32_t i = 0; i < lines.size(); ++i) CHECK(lines[i] == offset + i * line);
}

static void testIsolation(Model &m, bool cached)
{
  struct Range { uint32_t start, end; };
  std::vector<Range> payloads, rings;
  auto payload = [&](uint8_t *va, uint64_t bus, uint32_t bytes) {
    const uint32_t offset = uint32_t(bus - Model::bus);
    CHECK((offset | bytes) % 64 == 0 && uintptr_t(va) % 64 == 0);
    CHECK(va == (cached ? m.cached : m.memory) + offset);
    CHECK(std::all_of(m.memory + offset, m.memory + offset + bytes,
                      [&](uint8_t b) { return b == (cached ? 0xa5 : 0); }));
    payloads.push_back({offset, offset + bytes});
  };
  auto ring = [&](const uint8_t *va, uint64_t bus, uint32_t bytes) {
    const uint32_t offset = uint32_t(bus - Model::bus);
    CHECK(va == m.memory + offset);
    CHECK(std::all_of(m.cached + offset, m.cached + offset + bytes, [](uint8_t b) { return b == 0x6b; }));
    rings.push_back({offset & ~63u, (offset + bytes + 63) & ~63u});
  };
  for (uint32_t i = 0; i < kRxRefillEntries - 1; ++i) payload(m.rx.refillVa[i], m.rx.refillBus[i], kRxBufferBytes);
  for (const DpTxBuf &tx : m.dp.tx) payload(tx.va, tx.bus, kDpTxBufferBytes);
  for (const HttRing &r : m.rx.ring) {
    ring(r.va, r.bus, r.entries * r.entryWords * 4);
    ring(reinterpret_cast<const uint8_t *>(const_cast<uint32_t *>(r.head)), r.headBus, 4);
    ring(reinterpret_cast<const uint8_t *>(const_cast<uint32_t *>(r.tail)), r.tailBus, 4);
  }
  for (const CeRing *r : {&m.dp.tcl, &m.dp.txComp, &m.dp.reo, &m.dp.reoExc, &m.dp.rel3, &m.dp.idle,
                         &m.dp.reoCmd, &m.dp.reoStatus, &m.dp.linkReturn}) {
    ring(r->va, r->bus, r->entries * r->words * 4);
    ring(reinterpret_cast<const uint8_t *>(const_cast<uint32_t *>(r->theirs)), r->theirsBus, 4);
  }
  ring(m.dp.linkVa, m.dp.linkBus, m.dp.linkDescs * kDpLinkDescBytes);
  for (const auto &radios : m.rx.statusBus)
    for (uint32_t i = 0; i < kRxMonStatusEntries - 1; ++i) {
      const uint64_t bus = radios[i];
      ring(m.memory + (bus - Model::bus), bus, kRxBufferBytes);
    }
  std::sort(payloads.begin(), payloads.end(), [](Range a, Range b) { return a.start < b.start; });
  for (size_t i = 0; i < payloads.size(); ++i) {
    const Range p = payloads[i];
    if (i) CHECK(payloads[i - 1].end <= p.start);
    for (Range r : rings) CHECK(p.end <= r.start || r.end <= p.start);
  }
  if (cached) checkLines(m.invalidated, uint32_t(m.rx.refillBus[0] - Model::bus),
                         (kRxRefillEntries - 1) * kRxBufferBytes, 64);
  else CHECK(m.invalidated.empty());
  CHECK(m.cleaned.empty());
  m.invalidated.clear();
}

static void testTx(Model &m, bool cached)
{
  std::array<uint8_t, 1514> frame;
  for (uint32_t i = 0; i < frame.size(); ++i) frame[i] = uint8_t(i * 37);
  for (uint32_t length = 1; length <= frame.size(); ++length) {
    const DpTxBuf &tx = m.dp.tx[m.dp.txFree[m.dp.txFreeHead]];
    const uint32_t offset = uint32_t(tx.bus - Model::bus);
    m.cleaned.clear();
    const uint32_t doorbells = m.tclDoorbells;
    if (length < 14) {
      CHECK(!dpSend(m.dp, m.io, frame.data(), length));
      CHECK(dpCopyTxBounce(m.dp.txCache, tx, frame.data(), length) == tx.bus);
      CHECK(m.tclDoorbells == doorbells);
    } else {
      m.pendingTxEntry = Model::nextEntry(m.dp.tcl);
      m.pendingTxWord = dpdetail::get32(m.pendingTxEntry);
      CHECK(dpSend(m.dp, m.io, frame.data(), length));
      CHECK(m.tclDoorbells == doorbells + 1);
      CHECK(dpdetail::addrOf(m.pendingTxEntry) == tx.bus);
      CHECK(dpdetail::get32(m.pendingTxEntry + 16) == length);
      const uint32_t cookie = dpdetail::cookieOf(m.pendingTxEntry);
      m.pendingTxEntry = nullptr;
      *m.dp.tcl.theirs = m.dp.tcl.ours * m.dp.tcl.words;
      uint8_t *completion = Model::nextEntry(m.dp.txComp);
      httdetail::putBuffer(completion, tx.bus, kDpRbmSw0, cookie);
      dpdetail::put32(completion + 8, kDpRelSrcTqm);
      Model::complete(m.dp.txComp);
      CHECK(dpPoll(m.dp, m.io, [](auto...) { CHECK(false); }) == 1);
      CHECK(!tx.busy);
    }
    CHECK(std::memcmp(m.memory + offset, frame.data(), length) == 0);
    if (cached) checkLines(m.cleaned, offset, length, 64);
    else CHECK(m.cleaned.empty());
    CHECK(m.invalidated.empty());
  }
}

static void testRx(Model &m, bool cached)
{
  HttRing &refill = m.rx.ring[kHttRefill];
  const uint32_t offset = uint32_t(m.rx.refillBus[0] - Model::bus);
  uint8_t *device = m.memory + offset;
  unsigned delivered = 0, observed = 0;
  for (bool release : {false, true}) {
    for (uint32_t pad = 0; pad <= kRxDescL3PadMask; ++pad) {
      for (uint32_t length = 14; length <= 1600; ++length) {
        m.invalidated.clear();
        if (cached) std::memset(m.cached + offset, 0xee, kRxBufferBytes);
        std::memset(device, 0, kRxBufferBytes);
        dpdetail::put32(device + kRxDescInfo14, kRxDescMsduDone);
        dpdetail::put32(device + kRxDescInfo10, length);
        dpdetail::put32(device + kRxDescInfo11, kRxDecapEthernet << kRxDescDecapShift);
        dpdetail::put32(device + kRxDescMpduInfo4, kRxDescAddr2Valid);
        badetail::put16(device + kRxDescInfo5, pad << kRxDescL3PadShift | kRxDescFirstMsdu | kRxDescLastMsdu);
        badetail::put16(device + kRxDescPeerId, 23);
        std::memset(device + kRxDescAddr2, 0x8c, 6);
        uint8_t *frame = device + kRxDescBytes + pad;
        for (uint32_t i = 0; i < length; ++i) frame[i] = uint8_t(length + i * 31);
        const bool eapol = length % 2 != 0;
        frame[12] = eapol ? 0x88 : 8;
        frame[13] = eapol ? 0x8e : 0;
        CeRing &r = release ? m.dp.rel3 : m.dp.reo;
        uint8_t *entry = Model::nextEntry(r);
        httdetail::putBuffer(entry, m.rx.refillBus[0], kDpRbmSw1, httRefillCookie(m.rx, 0));
        dpdetail::put32(entry + 8, kDpRelSrcReo);
        dpdetail::put32(entry + 16, kDpMsduFirst | kDpMsduLast);
        Model::complete(r);
        *refill.tail = refill.ours * refill.entryWords;
        const uint32_t posted = m.rx.refillPosted;
        auto checkFrame = [&](const uint8_t *va, uint32_t size) {
          CHECK(va == m.rx.refillVa[0] + kRxDescBytes + pad && size == length);
          CHECK(std::memcmp(va, frame, length) == 0);
          CHECK(m.rx.refillPosted == posted);  // no repost until the CPU finishes reading
          if (cached) checkLines(m.invalidated, offset, kRxDescBytes + pad + length, 64);
          else CHECK(m.invalidated.empty());
        };
        CHECK(dpPoll(m.dp, m.io, [&](uint32_t kind, const uint8_t *va, uint32_t size) {
          CHECK(kind == (eapol ? kDpRxEapol : kDpRxEthernet));
          checkFrame(va, size);
          ++delivered;
        }, [&](const uint8_t *tx, uint16_t peer, const uint8_t *va, uint32_t size) {
          CHECK(peer == 23 && tx && std::memcmp(tx, device + kRxDescAddr2, 6) == 0);
          checkFrame(va, size);
          ++observed;
        }) == 1);
        CHECK(m.rx.refillPosted == posted + 1);
      }
    }
  }
  const uint32_t frames = (1600 - 14 + 1) * (kRxDescL3PadMask + 1);
  CHECK(delivered == 2 * frames && observed == delivered && m.dp.st.relDelivered == frames);

  // A corrupt length can invalidate the descriptor, but cannot invalidate or deliver out-of-buffer payload.
  m.invalidated.clear();
  dpdetail::put32(device + kRxDescInfo10, kRxDescMsduLenMask);
  httdetail::putBuffer(Model::nextEntry(m.dp.reo), m.rx.refillBus[0], kDpRbmSw1, httRefillCookie(m.rx, 0));
  dpdetail::put32(Model::nextEntry(m.dp.reo) + 16, kDpMsduFirst | kDpMsduLast);
  Model::complete(m.dp.reo);
  *refill.tail = refill.ours * refill.entryWords;
  CHECK(dpPoll(m.dp, m.io, [](auto...) { CHECK(false); }) == 1 && m.dp.st.rxTooLong == 1);
  if (cached) checkLines(m.invalidated, offset, kRxDescBytes, 64);
  else CHECK(m.invalidated.empty());
}

static void testPoolAndDrain()
{
  Model m(false);
  Dp &dp = m.dp;
  const uint8_t frame[64] = {};
  CHECK(dp.tcl.entries == kDpTclEntries && kDpTxBuffers == 1024 && dp.txComp.entries == kDpTxCompEntries &&
        dp.rel3.entries == kDpRelEntries);
  for (unsigned round = 0; round != 3; ++round) {
    const uint32_t initialComp = dp.txComp.ours;
    for (uint32_t i = 0; i < kDpTxBuffers; ++i) {
      if (i == kDpTxBuffers - 1) {
        CHECK(!dpSend(dp, m.io, frame, sizeof frame));  // TCL keeps an empty slot
        *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;
      }
      const uint8_t *entry = Model::nextEntry(dp.tcl);
      CHECK(dpSend(dp, m.io, frame, sizeof frame) && dp.tx[i].busy);
      CHECK(dpdetail::cookieOf(entry) == (round << kDpTxIndexBits | i) && dpdetail::addrOf(entry) == dp.tx[i].bus);
      const uint32_t comp = (initialComp + i) % dp.txComp.entries;
      uint8_t *e = dp.txComp.va + comp * dp.txComp.words * 4;
      httdetail::putBuffer(e, dp.tx[i].bus, kDpRbmSw0, dpdetail::cookieOf(entry));
      dpdetail::put32(e + 8, kDpRelSrcTqm);
    }
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;
    CHECK(!dpSend(dp, m.io, frame, sizeof frame) && dp.st.txNoBuffer == round + 1);
    *dp.txComp.theirs = ((initialComp + kDpTxBuffers) % dp.txComp.entries) * dp.txComp.words;
    unsigned passes = 0;
    CHECK(!dpDrain([&] {
      ++passes;
      return dpPoll(dp, m.io, [](auto...) { CHECK(false); });
    }, [] { return false; }));
    CHECK(passes == 2 && dp.st.txCompletions == (round + 1) * kDpTxBuffers && dp.st.txBadCookie == 0 && dp.txFreeCount == kDpTxBuffers);
    CHECK(dp.activity(DpMsiRing::tcl).entries == (round + 1) * kDpTxBuffers);
    CHECK(std::none_of(std::begin(dp.tx), std::end(dp.tx), [](DpTxBuf b) { return b.busy; }));
  }

  unsigned passes = 0;
  auto poll = [&] {
    CeRing &r = dp.reoStatus;
    dpdetail::put32(Model::nextEntry(r), kReoUpdateRxQueueStatusTag << kReoTlvTagShift);
    Model::complete(r);  // a fresh completion arrives between passes
    ++passes;
    return dpPoll(dp, m.io, [](auto...) { CHECK(false); });
  };
  CHECK(dpDrain(poll, [] { return false; }) && passes == 8);
  CHECK(!dpDrain(poll, [&] { return passes == 10; }) && passes == 10);
  CHECK(!dpDrain([&] { ++passes; return 0; }, [] { return false; }) && passes == 11);
  CHECK(dp.st.reoUpdateStatuses == 10);
  for (uint32_t window = 64; window <= 256; ++window) {
    const uint8_t *entry = Model::nextEntry(dp.reoCmd);
    CHECK(dpReoUpdateQueue(dp, m.io, Model::bus, window, 4095) > 0);
    CHECK(dpdetail::get32(entry + 20) == ((4095u << kReoUpdateSsnShift) | (window - 1)));
    *dp.reoCmd.theirs = dp.reoCmd.ours * dp.reoCmd.words;
  }
}

static void testTxPublish()
{
  Model m(false);
  Dp &dp = m.dp;
  const uint8_t frame[64] = {};
  const uint32_t initial = dp.writes;
  CHECK(dpStageTx(dp, frame, sizeof frame));
  CHECK(dp.writes == initial && !dpTxPublishDue(dp, 0));
  CHECK(dpPublishTx(dp, m.io) == 1 && dp.writes == initial + 1);
  CHECK(dpPublishTx(dp, m.io) == 0 && dp.writes == initial + 1);
  for (uint32_t i = 0; i < kNetTxTurnBudget; ++i) {
    CHECK(!dpTxPublishDue(dp, kDpTxPublishUs - 1));
    CHECK(dpStageTx(dp, frame, sizeof frame));
  }
  CHECK(!dpTxPublishDue(dp, 0) && dp.writes == initial + 1);
  CHECK(dpPublishTx(dp, m.io) == kNetTxTurnBudget && dp.writes == initial + 2);
  CHECK(dpStageTx(dp, frame, sizeof frame));
  CHECK(dpTxPublishDue(dp, kDpTxPublishUs) && !dpTxPublishDue(dp, kDpTxPublishUs - 1));
  CHECK(dpPublishTx(dp, m.io) == 1 && dp.writes == initial + 3);
}

static void testTxOwnership()
{
  Model m(false);
  Dp &dp = m.dp;
  unsigned returned[4] = {};
  dp.txFreePacket = [](void *owner) { ++*static_cast<unsigned *>(owner); };
  CHECK(dpTxRoom(dp) >= 4);
  for (unsigned i = 0; i < 4; ++i)
    CHECK(dpStageTxPacket(dp, 64, false, true, &returned[i], [](const DpTxBuf &b, uint32_t) { return b.bus; }));
  CHECK(dpPublishTx(dp, m.io) == 4);
  auto complete = [&](unsigned index) {
    uint8_t *entry = Model::nextEntry(dp.txComp);
    httdetail::putBuffer(entry, dp.tx[index].bus, kDpRbmSw0, index);
    dpdetail::put32(entry + 8, kDpRelSrcTqm);
    Model::complete(dp.txComp);
    CHECK(dpPoll(dp, m.io, [](auto...) { CHECK(false); }) == 1);
  };
  complete(2);
  complete(0);
  complete(2);
  CHECK(dp.st.txBadCookie == 1 && returned[0] == 1 && returned[2] == 1);
  dpTxStop(dp);
  CHECK(!dpTxRoom(dp) && returned[1] == 0 && returned[3] == 0);
  complete(3);
  CHECK(returned[3] == 1 && returned[1] == 0);
  dpReleaseTxAfterFence(dp);
  dpReleaseTxAfterFence(dp);
  for (unsigned times : returned) CHECK(times == 1);
  CHECK(dp.txFreeCount == kDpTxBuffers);
}

static void testMappedTx()
{
  constexpr uint64_t limit = 1ull << 36;
  iova::PacketRun single;
  CHECK(single.append(0x120082, 1514, limit));
  CHECK(single.page[0] == 0x120000 && single.offset == 0x82 && single.bytes == 1514 && single.physicallyContiguous());
  iova::PacketRun chain;
  CHECK(chain.append(0x123fc0, 14, limit) && chain.append(0x123fce, 50, limit));
  CHECK(chain.append(0x923000, 1450, limit));
  CHECK(chain.page[0] == 0x123000 && chain.page[1] == 0x923000 && chain.bytes == 1514 && !chain.physicallyContiguous());
  iova::PacketRun bounce;
  CHECK(bounce.append(0x120080, 14, limit) && !bounce.append(0x250080, 1500, limit));
  CHECK(!bounce.append(limit + 0x8e, 1, limit));
  CHECK((iova::readOnlyPageDesc(chain.page[0]) & (1ull << 7)) != 0);

  Model m(false);
  Dp &dp = m.dp;
  DpPacketCounters counters;
  dp.packetCounters = &counters;
  static unsigned unmapped = 0, calls = 0;
  unsigned returned[2] = {};
  dp.txFreePacket = [](void *owner) { ++*static_cast<unsigned *>(owner); };
  dp.txUnmap = [](uint32_t index) { CHECK(index == 0); ++unmapped; };
  dp.txSync = [] { ++calls; return false; };
  auto stage = [&](unsigned i, bool direct) {
    CHECK(dpStageTxPacket(dp, 1514, false, true, &returned[i], [&](DpTxBuf &b, uint32_t) {
      b.mapped = direct;
      return direct ? b.bus + (8u << 20) : b.bus;
    }));
  };
  CHECK(dpTxRoom(dp) >= 2);
  stage(0, true);
  stage(1, false);
  CHECK(dpPublishTx(dp, m.io) == 2 && counters.txDoorbells == 1 && counters.txDescriptors == 2);
  CHECK(counters.txDirect == 1 && counters.txCopies == 1 && counters.txBounceBytes == 1514);
  unsigned slot = 0;
  for (unsigned i : {1u, 0u, 0u}) {
    uint8_t *entry = dp.txComp.va + slot++ * dp.txComp.words * 4;
    httdetail::putBuffer(entry, dp.tx[i].submittedBus, kDpRbmSw0, i);
    dpdetail::put32(entry + 8, kDpRelSrcTqm);
  }
  *dp.txComp.theirs = slot * dp.txComp.words;
  CHECK(dpPoll(dp, m.io, [](auto...) { CHECK(false); }) == 3);
  CHECK(dp.st.txBadCookie == 1 && unmapped == 1 && calls == 1 && returned[1] == 1 && returned[0] == 0);
  dpTxStop(dp);
  CHECK(dp.txFreeCount == kDpTxBuffers - 1);
  dpReleaseTxAfterFence(dp);
  CHECK(returned[0] == 1 && returned[1] == 1 && dp.txFreeCount == kDpTxBuffers);
}

static void testRxLoans()
{
  Model m(true);
  HttRx &rx = m.rx;
  HttRing &refill = rx.ring[kHttRefill];
  RxPacketPool pool;
  unsigned owners[kRxSpareHigh + 1] = {};
  unsigned allocations = 0, available = 1, unmaps = 0, loans = 0, copies = 0;
  auto allocate = [&]() -> RxPacketPage {
    if (allocations >= available) return {};
    const unsigned index = allocations++;
    return {&owners[index], m.cached + (index + 1) * iova::kPageBytes, 0x100000 + index * iova::kPageBytes};
  };
  auto install = [&](const RxPacketPage &page) {
    pool.bank[0] = !pool.bank[0];
    pool.posted[0] = page;
    rx.refillVa[0] = page.data;
    rx.refillBus[0] = page.pa;
  };
  auto unmap = [&](bool oldBank) { CHECK(oldBank != pool.bank[0]); ++unmaps; };
  CHECK(pool.needsRefill() && pool.refill(allocate) && pool.spareCount == 1);
  install(pool.takeSpare());
  // Without a replacement, the posted page is still available for copy and recycle.
  CHECK(pool.posted[0].packet == &owners[0] && pool.spareCount == 0 && unmaps == 0);
  CHECK(!pool.replaceForLoan(0, 64, 1, [](auto &) { return true; }, install, unmap));
  CHECK(pool.posted[0].packet == &owners[0] && pool.retiredCount == 0);
  ++copies;
  available = kRxSpareHigh + 1;
  CHECK(pool.refill(allocate) && pool.spareCount == kRxSpareHigh && !pool.needsRefill());
  CHECK(!pool.replaceForLoan(0, 64, 9, [](auto &) { return false; }, install, unmap));
  CHECK(pool.spareCount == kRxSpareHigh && unmaps == 0);
  const auto oldBus = rx.refillBus[0];
  const auto oldCookie = httRefillCookie(rx, 0);
  CHECK(pool.replaceForLoan(0, 64, 9, [](auto &) { return true; }, install, unmap));
  CHECK(pool.posted[0].packet == &owners[kRxSpareHigh] && pool.retiredCount == 1 && unmaps == 1 && owners[0] == 0);
  *refill.tail = refill.ours * refill.entryWords;
  const auto before = *refill.head;
  CHECK(httRefillPost(rx, 0) && *refill.head == before);
  httRefillFlush(rx);
  CHECK(*refill.head != before && !httRefillOwns(rx, oldCookie, oldBus));
  CHECK(httRefillOwns(rx, httRefillCookie(rx, 0), rx.refillBus[0]));
  pool.drainRetired([&](const RxPacketLoan &loan) {
    CHECK(loan.packet == &owners[0] && loan.length == 64 && loan.attachment == 9);
    ++loans;
  });
  for (uint32_t i = 0; i < kRxSpareHigh - kRxSpareLow - 1; ++i)
    CHECK(pool.replaceForLoan(0, 64, 9, [](auto &) { return true; }, install, unmap));
  CHECK(pool.needsRefill() && pool.spareCount == kRxSpareLow);
  CHECK(pool.refill(allocate) && pool.spareCount == kRxSpareLow);  // allocator exhausted
  CHECK(pool.retiredCount == kRxSpareHigh - kRxSpareLow - 1 && loans == 1 && copies == 1);
  // A failed TLB sync leaves retired pages on the driver side of the fence.
  pool.releaseAfterFence([](void *owner) { ++*static_cast<unsigned *>(owner); });
  pool.releaseAfterFence([](void *owner) { ++*static_cast<unsigned *>(owner); });
  CHECK(owners[0] == 0);
  ++owners[0];  // the stack may return its mbuf after the old DMA window is gone
  for (unsigned returned : owners) CHECK(returned == 1);

  // A postponed refill survives a full ring, with just one pending owner.
  constexpr uint32_t buffer = 3;
  rx.refillSlot[buffer] = uint16_t(refill.ours);
  *refill.tail = ((refill.ours + 1) % refill.entries) * refill.entryWords;
  CHECK(!httRefillPost(rx, buffer) && rx.refillWaitCount == 1);
  CHECK(!httRefillPost(rx, buffer) && rx.refillWaitCount == 1);
  const uint32_t tail = (refill.ours + 2) % refill.entries;
  *refill.tail = tail * refill.entryWords;
  httRefillRetry(rx, tail);
  CHECK(rx.refillWaitCount == 0 && !rx.refillWaiting[buffer]);
}

static void testRefillBatch()
{
  Model m(false);
  HttRx &rx = m.rx;
  HttRing &r = rx.ring[kHttRefill];
  const auto posted = rx.refillPosted, head = *r.head;
  // One slot available when the loan check runs. Firmware advances the
  // tail while the batch is open. Do not spend the extra slot yet.
  *r.tail = r.entryWords;
  CHECK(httRefillBatchTail(rx) == 1);
  *r.tail = 2 * r.entryWords;
  CHECK(httRefillPost(rx, 0, true) && httRefillBatchTail(rx) == 1);
  CHECK(!httRefillPost(rx, 1, true) && !httRefillPost(rx, 1, true));
  CHECK(*r.head == head && rx.refillWaitCount == 1 && !httRefillOwns(rx, 1, rx.refillBus[1]));
  httRefillFlush(rx);
  CHECK(!rx.refillSampled && *r.head == 0 && rx.refillPosted == posted + 1);
  httTurn(rx);
  CHECK(!rx.refillWaitCount && *r.head == r.entryWords && rx.refillPosted == posted + 2);
  CHECK(!httRefillOwns(rx, 1, rx.refillBus[1]));

  // The same completion twice before the corresponding tail DMA. Neither
  // idle polling nor an unrelated advance can reissue that page early.
  CeRing &exc = m.dp.reoExc;
  for (unsigned i = 0; i < 2; ++i)
    httdetail::putBuffer(exc.va + i * exc.words * 4, rx.refillBus[3], rx.rbm, httRefillCookie(rx, 3));
  *exc.theirs = 2 * exc.words;
  const auto writes = m.dp.writes;
  auto poll = [&] { return dpPoll(m.dp, m.io, [](auto...) { CHECK(false); }); };
  CHECK(poll() == 2 && rx.refillWaitCount == 1 && dpWaitsForRoom(m.dp));
  CHECK(!poll() && m.dp.writes == writes + 1 && !rx.refillSampled);
  *r.tail = 3 * r.entryWords;
  httTurn(rx);
  CHECK(rx.refillWaitCount == 1 && rx.refillPosted == posted + 2);
  *r.tail = 4 * r.entryWords;
  httTurn(rx);
  CHECK(!dpWaitsForRoom(m.dp) && rx.refillPosted == posted + 3 && rx.refillGeneration[3] == 1);
  CHECK(!httRefillPost(rx, 3) && !rx.refillWaitCount);
  httRefillFlush(rx);
  CHECK(!rx.refillSampled && *r.head == 2 * r.entryWords);
}

static void testShortRefill()
{
  std::vector<uint8_t> memory(1u << 20);
  Arena arena;
  arenaInit(arena, memory.data(), Model::bus, uint32_t(memory.size()));
  HttRx rx;
  CHECK(httPlan(rx, arena, true));
  const uint32_t ringBytes = arena.used;
  CHECK(ringBytes < (kRxRefillEntries - 1) * kRxBufferBytes);
  CHECK(wifi_test::allocateRefill(rx, arena, 1));
  httFill(rx);
  auto &refill = rx.ring[kHttRefill];
  CHECK(refill.ours == 1 && *refill.head == refill.entryWords);
  CHECK(!httRefillPost(rx, 1) && !httRefillOwns(rx, 1, 0));
  rx.refillVa[1] = arenaAllocDpPayload(arena, kRxBufferBytes, &rx.refillBus[1]);
  CHECK(rx.refillVa[1] && httRefillPost(rx, 1));
  CHECK(*refill.head == refill.entryWords);
  httRefillFlush(rx);
  CHECK(*refill.head == 2 * refill.entryWords);
  CHECK(httRefillOwns(rx, httRefillCookie(rx, 1), rx.refillBus[1]));
}

int main()
{
  for (bool cached : {false, true}) {
    Model model(cached);
    testIsolation(model, cached);
    testTx(model, cached);
    testRx(model, cached);
  }
  testPoolAndDrain();
  testTxPublish();
  testTxOwnership();
  testMappedTx();
  testRxLoans();
  testRefillBatch();
  testShortRefill();
  Model widerLine(true, 128);
  CHECK(!widerLine.arena.cached && !widerLine.dp.txCache.line && !widerLine.rx.refillCache.line);
  Arena badPayload;
  arenaInit(badPayload, widerLine.memory, Model::bus, Model::bytes, widerLine.cached, {64, Model::clean, Model::invalidate});
  uint64_t untouched = 42;
  CHECK(!arenaAllocDpPayload(badPayload, 2047, &untouched) && badPayload.used == 0 && untouched == 42);
  arenaInit(badPayload, widerLine.memory, Model::bus + 1, Model::bytes);
  CHECK(!arenaAllocDpPayload(badPayload, 2048, &untouched) && badPayload.used == 0 && untouched == 42);
  std::vector<uintptr_t> edge;
  forEachDmaCacheLine(widerLine.cached + 63, 0, 64, [&](uintptr_t at) { edge.push_back(at); });
  CHECK(edge.empty());
  forEachDmaCacheLine(widerLine.cached + 63, 2, 64, [&](uintptr_t at) { edge.push_back(at); });
  CHECK(edge.size() == 2 && edge[0] == uintptr_t(widerLine.cached) && edge[1] == edge[0] + 64);
  std::printf("dp_cache_host: TX 1..1514, RX 14..1600 with every pad on REO and WBM, dual aliases and WC, 3 full pool laps, NAPI and BA passed\n");
}
