// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi level 8, the data path (WifiDp.h, the level 8 parts of WifiHtt.h): the rings' registers as the chip
// reads them, the idle link list, the reorder unit's set-up, the receive ring selection message, a received MSDU read out of
// its buffer (an EAPOL frame and an Ethernet one, each delivered and its buffer posted again), the frames that must not be
// delivered (not done, errors, null data, a bad cookie, a link descriptor), the subframes of an A-MSDU each delivered, an MSDU
// over more than one buffer dropped whole (its last buffer included, each ring's chains apart, the entries the ring cannot
// read included), the release rings' buffers given back, a frame sent (every field of its descriptor) and its completion, and
// the transmit side's limits.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. dp_host.cpp -o /tmp/dp_host && /tmp/dp_host
#include "wifi_rx_model.h"
#include "WifiDp.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}

// The chip's registers: every write kept, a read gives the last value written (or what the test put there).
struct Chip {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
};
static uint32_t chipRead(void *ctx, uint32_t address)
{
  auto &c = *static_cast<Chip *>(ctx);
  auto it = c.regs.find(address);
  return it == c.regs.end() ? 0 : it->second;
}
static void chipWrite(void *ctx, uint32_t address, uint32_t value)
{
  auto &c = *static_cast<Chip *>(ctx);
  c.regs[address] = value;
  c.writes.push_back({address, value});
}
static bool written(const Chip &c, uint32_t address) { return c.regs.count(address) != 0; }

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};

// A received MSDU as the hardware leaves it: the descriptor's fields in the buffer, the frame after it and its padding. `place`
// is the MSDU's place in its MPDU as the descriptor's msdu_end TLV gives it (a lone MSDU: first and last).
static void fillRx(HttRx &rx, uint32_t cookie, const std::vector<uint8_t> &frame, uint32_t pad, uint32_t info13 = 0,
                   bool done = true, uint32_t decap = kRxDecapEthernet, uint32_t place = kRxDescFirstMsdu | kRxDescLastMsdu)
{
  uint8_t *va = rx.refillVa[cookie];
  std::memset(va, 0, kRxBufferBytes);
  put32(va + kRxDescInfo14, done ? kRxDescMsduDone : 0);
  put32(va + kRxDescInfo13, info13);
  const uint32_t info5 = (pad & kRxDescL3PadMask) << kRxDescL3PadShift | place;
  va[kRxDescInfo5] = uint8_t(info5);
  va[kRxDescInfo5 + 1] = uint8_t(info5 >> 8);
  put32(va + kRxDescInfo10, uint32_t(frame.size()) & kRxDescMsduLenMask);
  put32(va + kRxDescInfo11, decap << kRxDescDecapShift);
  std::memcpy(va + kRxDescBytes + pad, frame.data(), frame.size());
}

// One REO destination entry naming refill buffer `cookie` (its address as the refill ring gave it, or a wrong one).
static void reoEntry(Dp &dp, uint32_t slot, uint64_t bus, uint32_t cookie, uint32_t length, uint32_t msdu = kDpMsduFirst | kDpMsduLast,
                     uint32_t info0 = 0)
{
  uint8_t *e = dp.reo.va + slot * dp.reo.words * 4;
  std::memset(e, 0, dp.reo.words * 4);
  put32(e, uint32_t(bus));
  put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
  put32(e + 16, msdu | (length & kDpMsduLenMask) << kDpMsduLenShift);
  put32(e + 28, info0);
}

static std::vector<uint8_t> ethFrame(uint16_t type, uint32_t payload, uint8_t fill)
{
  std::vector<uint8_t> f(14 + payload, fill);
  std::memcpy(f.data(), kOwn, 6);
  std::memcpy(f.data() + 6, kAp, 6);
  f[12] = uint8_t(type >> 8);
  f[13] = uint8_t(type);
  return f;
}

static void testTxOutcomes()
{
  constexpr uint32_t bytes = 4u << 20;   // the data path's rings and pools at the HE160 depths (WifiDp.h)
  auto *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x2000'0000ull, bytes);
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  const auto frame = ethFrame(0x0800, 32, 0xa5);
  Dp dp;
  DpTxOutcomes outcomes;
  auto prepare = [&](DpTxOutcomes *stats) {
    arenaInit(arena, window, 0x2000'0000ull, bytes);
    CHECK(dpPlan(dp, arena, nullptr, stats));
    dpProgram(dp, io);
    dp.txReady = true;
  };
  auto submit = [&] { return dpSend(dp, io, frame.data(), uint32_t(frame.size())); };
  auto finish = [&](unsigned slot, unsigned cookie, uint32_t info, uint64_t bus) {
    uint8_t *entry = dp.txComp.va + slot * dp.txComp.words * 4;
    httdetail::putBuffer(entry, bus, kDpRbmSw0, cookie);
    put32(entry + 8, info);
    *dp.txComp.theirs = (slot + 1) * dp.txComp.words;
    CHECK(dpPoll(dp, io, [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); }) == 1);
  };
  prepare(nullptr);
  CHECK(submit());
  finish(0, 0, 0, dp.tx[0].bus);
  CHECK(outcomes.snapshot().submitted == 0 && dp.st.txAcked == 1);

  prepare(&outcomes);
  for (unsigned i = 0; i < 4; ++i) CHECK(submit());
  CHECK(!dpSend(dp, io, frame.data(), 13));
  finish(0, 0, 0, dp.tx[0].bus);
  finish(1, 1, 2u << 13, dp.tx[1].bus);
  finish(2, 2, 3u | 5u << 13, dp.tx[2].bus);
  finish(3, 3, 7u, dp.tx[3].bus + 128);
  CHECK(dp.tx[3].busy);
  finish(4, 3, 7u, dp.tx[3].bus);
  finish(5, 0, 0, dp.tx[0].bus);
  const auto stats = outcomes.snapshot();
  CHECK(stats.submitted == 4 && stats.invalid == 2);
  CHECK(stats.source[0] == 2 && stats.source[3] == 1 && stats.source[7] == 1);
  CHECK(stats.tqm[0] == 1 && stats.tqm[2] == 1 && stats.fw[5] == 1);
  CHECK(stats.fw[0] == 0 && stats.tqm[5] == 0);
  prepare(&outcomes);   // radio restart does not rewind the boot-wide counters
  CHECK(outcomes.snapshot().submitted == 4);
  free(window);
}

static void testAttribution()
{
  const uint32_t bytes = 4u << 20;   // the data path's rings and pools at the HE160 depths (WifiDp.h)
  auto *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x2000'0000ull, bytes);
  Dp dp;
  CHECK(dpPlan(dp, arena, nullptr));
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  constexpr uint32_t agingBits = kDpReoGenAgingList | kDpReoGenAgingFlush;
  chip.regs[kDpReoGenEnable] = 0x501;
  dpProgram(dp, io);
  const auto on = chip.regs;
  CHECK(dp.reoAging == 1 && chip.regs[kDpReoGenEnable] == (0x501 | agingBits));
  chip.writes.clear();
  dpSetReoAging(dp, io, false);
  CHECK(dp.reoAging == 0 && chip.writes.size() == 1 && chip.writes.front() == std::make_pair(kDpReoGenEnable, 0x501u));
  auto off = on;
  off[kDpReoGenEnable] &= ~agingBits;
  CHECK(chip.regs == off);
  chip.writes.clear();
  dpSetReoAging(dp, io, true);
  CHECK(dp.reoAging == 1 && chip.writes.size() == 1 && chip.writes.front() == std::make_pair(kDpReoGenEnable, 0x501 | agingBits));
  CHECK(chip.regs == on);

  Msix msix;
  auto interrupt = [&](uint32_t status) { msix.delivered(status); };
  auto poll = [&] {
    return dpPoll(dp, io, [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); }, DpIgnoreRx{}, &msix);
  };
  const uint32_t dpBit = 1u << kMsixVecDp, ceBit = 1u << kMsixVecCe;
  interrupt(ceBit);
  CHECK(poll() == 0 && dp.emptyInterruptTurns == 0 && msix.dpIrqCount() == 0);
  interrupt(dpBit);
  interrupt(dpBit | ceBit);
  CHECK(poll() == 0 && dp.emptyInterruptTurns == 1 && msix.dpIrqCount() == 2);
  CHECK(poll() == 0 && dp.emptyInterruptTurns == 1);

  // Hardware advances TCL's tail before a completion is visible. Count that work once, including across a wrap.
  dp.tcl.taken = dp.tcl.entries - 1;
  dp.tcl.ours = 3;
  *dp.tcl.theirs = 2 * dp.tcl.words;
  interrupt(dpBit);
  CHECK(poll() == 0 && dp.emptyInterruptTurns == 1);
  const DpRingActivity &tcl = dp.activity(DpMsiRing::tcl);
  CHECK(tcl.entries == 3 && tcl.workTurns == 1 && tcl.head == 3 && tcl.tail == 2);

  auto reap = [&](CeRing &ring, const DpRingActivity &activity) {
    ring.ours = ring.entries - 1;
    *ring.theirs = ring.words;
    interrupt(dpBit);
    CHECK(poll() == 2 && dp.emptyInterruptTurns == 1);
    CHECK(activity.entries == 2 && activity.workTurns == 1 && activity.head == 1 && activity.tail == ring.entries - 1);
    CHECK(poll() == 0 && activity.entries == 2 && activity.workTurns == 1 && activity.head == 1 && activity.tail == 1);
  };
  reap(dp.txComp, dp.activity(DpMsiRing::txComp));
  reap(dp.reo, dp.activity(DpMsiRing::reo));
  reap(dp.reoExc, dp.activity(DpMsiRing::reoExc));
  reap(dp.rel3, dp.activity(DpMsiRing::rel3));
  CHECK(msix.dpIrqCount() == 7 && msix.ceIrqs == 2);
  CHECK(tcl.entries == 3 && tcl.workTurns == 1);
  for (unsigned i = 0; i < kDpMsiRingCount; ++i) {
    CHECK(msix.dpRingIrqCount(DpMsiRing(i)) == 0 && dp.ringActivity[i].emptyIrqTurns == 0);
  }
  free(window);
}

static void testSplitRingMsi()
{
  const uint32_t bytes = 4u << 20;   // the data path's rings and pools at the HE160 depths (WifiDp.h)
  auto *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x2000'0000ull, bytes);
  Dp dp;
  CHECK(dpPlan(dp, arena, nullptr));
  const CeRing *const rings[] = {&dp.tcl, &dp.txComp, &dp.reo, &dp.reoExc, &dp.rel3};
  const uint32_t setups[] = {0, 0x007d0800, 0x00190400, 0x00200008, 0x00190400};
  Chip shared;
  dpProgram(dp, ChipIo{&shared, chipRead, chipWrite});
  auto expectedWrites = shared.writes;
  // TCL, the host's transmit source ring, has no consumer interrupt and no MSI words (ath12k: HAL_TCL_DATA is in no
  // interrupt group). pad2 Step 82: with them, an empty TCL raised ~120 MSIs a second while Wi-Fi was powered and not
  // associated, every one a ladder wake-up with no work (tcl0 irqs 483790, empty turns 483491).
  CHECK(shared.regs.at(dp.tcl.r0 + kSrcRingConsumerInt0) == 0 && shared.regs.at(dp.tcl.r0 + kSrcRingConsumerInt1) == 0);
  CHECK(!written(shared, dp.tcl.r0 + kRingMsiBaseLo) && !written(shared, dp.tcl.r0 + kRingMsiBaseHi) &&
        !written(shared, dp.tcl.r0 + kRingMsiData));
  for (unsigned i = 1; i < kDpMsiRingCount; ++i) {
    const uint32_t r0 = rings[i]->r0;
    CHECK(shared.regs.at(r0 + (i == 0 ? kSrcRingConsumerInt0 : kDstRingProducerInt)) == setups[i]);
    CHECK(shared.regs.at(r0 + kRingMsiBaseLo) == 0x40100000u);
    CHECK(shared.regs.at(r0 + kRingMsiBaseHi) == 0x100u);
    CHECK(shared.regs.at(r0 + kRingMsiData) == 4);
    unsigned writes = 0;
    for (auto &write : expectedWrites) {
      if (write.first != r0 + kRingMsiData) continue;
      write.second = 5 + i;
      ++writes;
    }
    CHECK(writes == 1);
  }
  Chip split;
  ChipIo io{&split, chipRead, chipWrite};
  Msix msix;
  msix.setSplitDp(true);
  auto interrupt = [&](uint32_t status) { msix.delivered(status); };
  interrupt(1u << 9);    // carried over from an earlier plan
  dpStartIrqSample(dp, msix);
  dpProgram(dp, io, true);
  CHECK(split.writes == expectedWrites);
  CHECK(dp.ringActivity[0].msiData == -1 && dp.ringActivity[0].intSetup == 0);
  for (unsigned i = 1; i < kDpMsiRingCount; ++i) {
    CHECK(dp.ringActivity[i].msiData == int(5 + i) && dp.ringActivity[i].intSetup == setups[i]);
  }
  split.writes.clear();
  auto poll = [&] { return dpPoll(dp, io, [](uint32_t, const uint8_t *, uint32_t) {}, DpIgnoreRx{}, &msix); };
  CHECK(poll() == 0 && dp.activity(DpMsiRing::rel3).emptyIrqTurns == 0);
  interrupt((1u << 5) | (1u << 9));
  interrupt(1u << 9);
  CHECK(poll() == 0 && split.writes.empty());
  CHECK(dp.emptyInterruptTurns == 1 && dp.activity(DpMsiRing::tcl).emptyIrqTurns == 1);
  CHECK(dp.activity(DpMsiRing::rel3).emptyIrqTurns == 1);
  CHECK(poll() == 0 && dp.activity(DpMsiRing::rel3).emptyIrqTurns == 1);

  // Work on REO2SW1 and a simultaneous empty WBM2SW3 interrupt remain distinguishable.
  *dp.reo.theirs = dp.reo.words;
  interrupt((1u << 7) | (1u << 9));
  CHECK(poll() == 1 && dp.emptyInterruptTurns == 1);
  CHECK(dp.activity(DpMsiRing::reo).entries == 1 && dp.activity(DpMsiRing::reo).emptyIrqTurns == 0);
  CHECK(dp.activity(DpMsiRing::rel3).emptyIrqTurns == 2);
  free(window);
}

// The sleep's look at the rings: what the next dpPoll takes and an interrupt announced, and what waits for the chip without one.
static void testSleepPredicates()
{
  const uint32_t bytes = 4u << 20;
  auto *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x2000'0000ull, bytes);
  Dp dp;
  CHECK(!dpTrafficPending(dp) && !dpWaitsForRoom(dp));   // nothing planned: nothing read
  CHECK(dpPlan(dp, arena, nullptr));
  CHECK(!dpTrafficPending(dp) && !dpWaitsForRoom(dp));
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  dpProgram(dp, io);
  CHECK(!dpTrafficPending(dp) && !dpWaitsForRoom(dp));
  auto poll = [&] { return dpPoll(dp, io, [](uint32_t, const uint8_t *, uint32_t) {}); };
  for (CeRing *r : {&dp.txComp, &dp.reo, &dp.reoExc, &dp.rel3}) {
    *r->theirs = (*r->theirs + r->words) % (r->entries * r->words);
    CHECK(dpTrafficPending(dp));
    CHECK(poll() == 1 && !dpTrafficPending(dp) && !dpWaitsForRoom(dp));
  }
  // rings without an interrupt: an entry in them is no lost one, and nobody waits for it
  *dp.reoStatus.theirs = dp.reoStatus.words;
  *dp.tcl.theirs = 0;
  dp.tcl.ours = 1;
  CHECK(!dpTrafficPending(dp) && !dpWaitsForRoom(dp));
  CHECK(poll() == 1);
  // an exception that has to wait for room in the link return ring is looked at in steps, not taken for a missing interrupt
  CeRing &back = dp.linkReturn;
  *back.theirs = 0;
  back.ours = back.entries - 1;
  *dp.reoExc.theirs = (*dp.reoExc.theirs + dp.reoExc.words) % (dp.reoExc.entries * dp.reoExc.words);
  CHECK(!dpTrafficPending(dp) && dpWaitsForRoom(dp));
  *back.theirs = back.words;   // the chip took one
  CHECK(dpTrafficPending(dp));
  CHECK(poll() == 1 && !dpTrafficPending(dp) && !dpWaitsForRoom(dp));
  dp.txRetired = 3;            // a sent packet whose translation is not invalidated yet
  CHECK(!dpTrafficPending(dp) && dpWaitsForRoom(dp));
  free(window);
}

static void testRxReportCadence()
{
  DpRxReport report;
  CHECK(!report.sample(1000, false, 50000));
  CHECK(!report.sample(2000, true, 50000));
  CHECK(!report.sample(31999, true, 70000));
  CHECK(report.sample(32000, true, 70000) == 20000);
  CHECK(report.firmwareDue(32000, 20000) && !report.firmwareDue(32000, 19999));
  report.firmwareAttempt(32000);
  CHECK(!report.sample(62000, true, 70000));   // no RX since the previous sample
  CHECK(report.sample(92000, true, 90000) == 20000);
  CHECK(!report.firmwareDue(92000, 20000));
  CHECK(!report.sample(93000, false, 0));       // disconnect or live disable
  CHECK(!report.sample(122000, true, UINT32_MAX - 1));
  CHECK(!report.firmwareDue(151999, 20000));
  CHECK(report.sample(152000, true, 2) == 4);  // wrapping RX counter
  CHECK(report.firmwareDue(152000, 20000));    // toggling never resets the firmware cooldown
}

int main()
{
  testTxOutcomes();
  testAttribution();
  testSplitRingMsi();
  testSleepPredicates();
  testRxReportCadence();
  // ---- the window: one arena, as the kext's (bus addresses above 4 GiB, to see the high bits carried)
  const uint32_t bytes = 16u << 20;   // the receive buffers and the data path's pools at the HE160 depths (WifiHw.h, WifiDp.h)
  uint8_t *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x1'2340'0000ull, bytes);
  HttRx rx;
  CHECK(httPlan(rx, arena, true));
  CHECK(wifi_test::allocateRefill(rx, arena));
  httFill(rx);
  CHECK(rx.rbm == kRxBufRbmSw1);
  for (uint32_t i = 0; i + 1 < kRxRefillEntries; ++i) CHECK(rx.refillVa[i] && rx.refillVa[i] == window + (rx.refillBus[i] - arena.bus));
  Dp dp;
  CHECK(dpPlan(dp, arena, &rx));
  CHECK(dp.planned && dp.linkDescs == kDpIdleEntries - 1);
  CHECK((dp.linkBus & 127) == 0);
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  chip.regs[kDpReoMiscCtrl] = 0xffffffffu;   // what is there already: only the fragment and BAR fields change
  chip.regs[kDpReoGenEnable] = 0x1;
  dpProgram(dp, io);
  CHECK(dp.programmed);

  // ---- the rings' registers
  // the transmit ring (host -> TCL): base, size in words, entry size, no ring identifier, the tail pointer's address
  CHECK(chip.regs[kDpTcl1R0] == uint32_t(dp.tcl.bus));
  CHECK(chip.regs[kDpTcl1R0 + kRingBaseMsb] == (uint32_t(dp.tcl.bus >> 32) | (kDpTclEntries * 8) << kRingBaseMsbSizeShift));
  CHECK(chip.regs[kDpTcl1R0 + kRingId] == 8);
  CHECK(chip.regs[kDpTcl1R0 + kSrcRingTpAddrLo] == uint32_t(dp.tcl.theirsBus));
  CHECK(chip.regs[kDpTcl1R0 + kSrcRingTpAddrHi] == uint32_t(dp.tcl.theirsBus >> 32));
  CHECK(chip.regs[kDpTcl1R0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));
  // its completions (WBM2SW0, ring 128), the received MSDUs (REO2SW1, ring 1), the exceptions (REO2SW0, ring 0)
  CHECK(chip.regs[kDpWbm2Sw0R0 + kRingId] == (8u | 128u << kRingIdRingIdShift));
  CHECK(chip.regs[kDpWbm2Sw0R0 + kDstRingHpAddrLo] == uint32_t(dp.txComp.theirsBus));
  CHECK(chip.regs[kDpWbm2Sw0R0 + kRingMisc] == kRingMiscEnable);
  CHECK(chip.regs[kDpReo2Sw1R0] == uint32_t(dp.reo.bus));
  CHECK(chip.regs[kDpReo2Sw1R0 + kRingId] == (8u | 1u << kRingIdRingIdShift));
  CHECK(chip.regs[kDpReo2Sw1R0 + kRingBaseMsb] == (uint32_t(dp.reo.bus >> 32) | (kDpReoEntries * 8) << kRingBaseMsbSizeShift));
  CHECK(chip.regs[kDpReo2Sw0R0 + kRingId] == 8u);
  CHECK(chip.regs[kDpReo2Sw0R0 + kDstRingHpAddrLo] == uint32_t(dp.reoExc.theirsBus));
  // the receive error release ring at its stride (WBM2SW3 at +3 * 0x78, ring 131); WBM2SW1 is never touched
  CHECK(chip.regs[kDpWbm2Sw0R0 + 3 * 0x78 + kRingId] == (8u | 131u << kRingIdRingIdShift));
  for (uint32_t off = 0; off < 0x78; off += 4) CHECK(!written(chip, kDpWbm2Sw0R0 + 0x78 + off));
  CHECK(!written(chip, kDpWbm2Sw0R2 + 8) && !written(chip, kDpWbm2Sw0R2 + 12));
  CHECK(written(chip, kDpWbm2Sw0R2 + 3 * 8) && written(chip, kDpWbm2Sw0R2 + 3 * 8 + 4));
  // every ring's pointers in host memory are distinct
  const volatile uint32_t *ptrs[] = {dp.tcl.theirs, dp.txComp.theirs, dp.reo.theirs, dp.reoExc.theirs, dp.rel3.theirs,
                                     dp.idle.theirs};
  for (unsigned i = 0; i < 6; ++i)
    for (unsigned k = i + 1; k < 6; ++k) CHECK(ptrs[i] != ptrs[k]);
  // the idle link ring: no ring identifier check, no tail address, every link descriptor in it, its head after the last one
  CHECK(chip.regs[kDpIdleLinkR0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable | kRingMiscNoRingId));
  CHECK(!written(chip, kDpIdleLinkR0 + kSrcRingTpAddrLo) && !written(chip, kDpIdleLinkR0 + kSrcRingTpAddrHi));
  CHECK(chip.regs[kDpIdleLinkR0 + kRingId] == 2);
  CHECK(chip.regs[kDpIdleLinkR2] == dp.linkDescs * 2);
  for (uint32_t i : {0u, 1u, 500u, dp.linkDescs - 1}) {
    const uint8_t *e = dp.idle.va + i * 8;
    const uint64_t bus = dp.linkBus + uint64_t(i) * kDpLinkDescBytes;
    CHECK(get32(e) == uint32_t(bus));
    CHECK(get32(e + 4) == ((uint32_t(bus >> 32) & 0xffu) | 1u << 8 | i << 12));
  }
  // the reorder unit: aging on (and what was set kept), fragments and BARs to REO2SW0, the thresholds, the hash all to SW1
  CHECK(chip.regs[kDpReoGenEnable] == (0x1u | kDpReoGenAgingList | kDpReoGenAgingFlush));
  CHECK(chip.regs[kDpReoMiscCtrl] == (0xffffffffu & ~(kDpReoMiscFragMask | kDpReoMiscBarMask)));
  CHECK(chip.regs[kDpReoAgingIx0] == 100000 && chip.regs[kDpReoAgingIx0 + 12] == 40000);
  CHECK(chip.regs[kDpReoDestIx2] == 0x11111111u && chip.regs[kDpReoDestIx3] == 0x11111111u);
  CHECK(!dpCookieConversionOn(dp));
  // the idle ring's head is written after its entries: the last write to it
  {
    size_t lastEntryWrite = 0, headWrite = 0;
    for (size_t i = 0; i < chip.writes.size(); ++i) {
      if (chip.writes[i].first == kDpIdleLinkR0 + kRingMisc) lastEntryWrite = i;
      if (chip.writes[i].first == kDpIdleLinkR2 && chip.writes[i].second) headWrite = i;
    }
    CHECK(headWrite > lastEntryWrite);
  }

  // ---- the receive ring selection for radio buffer ring 1 (the radio field 2)
  {
    uint8_t m[128] = {};
    CHECK(httBuildRxSelection(m, 8, 0) == 0);
    CHECK(httBuildRxSelection(m, sizeof m, 1) == 72);
    CHECK(get32(m) == (0x0cu | 2u << 8 | 0u << 16 | 1u << 26 | 1u << 28));
    CHECK(get32(m + 4) == 2048);
    CHECK(get32(m + 8) == 0 && get32(m + 12) == 0);
    CHECK(get32(m + 16) == 1u << 24);
    CHECK(get32(m + 20) == (1u << 18 | 1u << 21 | 1u << 24));
    CHECK(get32(m + 24) == 0xdu);
    CHECK(get32(m + 28) == (392u | 264u << 16));
    CHECK(get32(m + 32) == 140u << 16);
    CHECK(get32(m + 36) == 0);
    for (unsigned i = 10; i < 18; ++i) CHECK(get32(m + 4 * i) == 0);
  }

  // ---- the receive side: the firmware has taken 20 buffers out of the refill ring (its tail), so 20 slots are free again
  HttRing &refill = rx.ring[kHttRefill];
  refill.announced = true;
  *refill.tail = 20 * refill.entryWords;
  CHECK(httRefillFree(rx) == 20);
  const uint32_t refillBefore = refill.ours;
  std::vector<uint8_t> eapol = ethFrame(kEtherTypeEapol, 99 - 14, 0x5a);
  eapol[14] = 2;   // EAPOL version 2, type 3 (Key)
  eapol[15] = 3;
  std::vector<uint8_t> ip = ethFrame(0x0800, 300, 0x11);
  fillRx(rx, 5, eapol, 2);
  fillRx(rx, 6, ip, 0);
  reoEntry(dp, 0, rx.refillBus[5], 5, uint32_t(eapol.size()));
  reoEntry(dp, 1, rx.refillBus[6], 6, uint32_t(ip.size()));
  *dp.reo.theirs = 2 * dp.reo.words;
  struct Got {
    uint32_t kind, length;
    std::vector<uint8_t> bytes;
  };
  std::vector<Got> got;
  auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    got.push_back({kind, length, std::vector<uint8_t>(frame, frame + length)});
  };
  CHECK(dpPoll(dp, io, deliver) == 2);
  CHECK(got.size() == 2);
  CHECK(got[0].kind == kDpRxEapol && got[0].length == 99 && got[0].bytes == eapol);
  CHECK(got[1].kind == kDpRxEthernet && got[1].length == ip.size() && got[1].bytes == ip);
  CHECK(dp.st.rxEapol == 1 && dp.st.rxFrames == 2 && dp.st.lastEapolLength == 99 && dp.st.rxRecycled == 2);
  CHECK(chip.regs[kDpReo2Sw1R2 + 4] == 2 * 8);          // our tail, in words
  CHECK(refill.ours == (refillBefore + 2) % refill.entries);
  CHECK(*refill.head == refill.ours * refill.entryWords);
  // the posted entries name the same buffers with a new generation and software ring 1
  {
    const uint8_t *e = refill.va + refillBefore * refill.entryWords * 4;
    CHECK(get32(e) == uint32_t(rx.refillBus[5]));
    CHECK(((get32(e + 4) >> kRxBufRbmShift) & 0xf) == kDpRbmSw1);
    CHECK(((get32(e + 4) >> kRxBufCookieShift) & kRxBufCookieMask) == httRefillCookie(rx, 5));
  }
  // the frames that are not delivered, each counted, each buffer (but the unknown one) posted again; and none of them is a frame
  // to the observer either (null data and a frame of another decapsulation carry bytes after the descriptor, not a frame)
  got.clear();
  unsigned observed = 0, observedFrames = 0;
  auto countFrames = [&](const uint8_t *, uint16_t, const uint8_t *frame, uint32_t) {
    ++observed;
    observedFrames += frame != nullptr;
  };
  fillRx(rx, 7, ip, 0, 0, false);                       // not done
  fillRx(rx, 8, ip, 0, 1u << 31);                       // an FCS error
  fillRx(rx, 9, ip, 0, kRxDescNullData);                // null data
  fillRx(rx, 10, ip, 0, 0, true, kRxDecapNativeWifi);   // not Ethernet
  reoEntry(dp, 2, rx.refillBus[7], 7, 300);
  reoEntry(dp, 3, rx.refillBus[8], 8, 300);
  reoEntry(dp, 4, rx.refillBus[9], 9, 300);
  reoEntry(dp, 5, rx.refillBus[10], 10, 300);
  reoEntry(dp, 6, rx.refillBus[11] + 4096, 11, 300);    // an address that is not the cookie's
  reoEntry(dp, 7, rx.refillBus[12], 12, 300, kDpMsduFirst | kDpMsduContinuation);   // an MSDU over two buffers: its first
  reoEntry(dp, 8, rx.refillBus[17], 17, 300, kDpMsduLast);                          // and its last (no frame of its own)
  reoEntry(dp, 9, dp.linkBus, 0, 0, 0, kDpReoBufTypeLinkDesc);
  reoEntry(dp, 10, rx.refillBus[18], 18, kRxBufferBytes - kRxDescBytes + 1);        // longer than the room past the descriptor
  *dp.reo.theirs = 11 * dp.reo.words;
  fillRx(rx, 12, ip, 0);
  fillRx(rx, 17, ip, 0, 0, true, kRxDecapEthernet, kRxDescLastMsdu);   // a whole frame's bytes: not one
  fillRx(rx, 18, ip, 0);
  put32(rx.refillVa[18] + kRxDescInfo10, kRxBufferBytes - kRxDescBytes + 1);
  CHECK(dpPoll(dp, io, deliver, countFrames) == 9);
  CHECK(got.empty());
  CHECK(observed == 5 && observedFrames == 0);   // null data, the other decapsulation, the chain's two, the long one
  CHECK(dp.st.rxNotDone == 1 && dp.st.rxErrors == 1 && dp.st.lastErrors == 1u << 31 && dp.st.rxNullData == 1);
  CHECK(dp.st.rxNotEthernet == 1 && dp.st.rxBadCookie == 1 && dp.st.rxMulti == 2 && dp.st.rxTooLong == 1 && dp.st.rxLinkDesc == 1);
  CHECK(dp.st.rxRecycled == 2 + 7);
  // the refill ring full: a buffer that comes back while there is no room is counted
  *refill.tail = refill.ours * refill.entryWords;       // the firmware has taken everything up to our head: all free
  CHECK(httRefillFree(rx) == refill.entries - 1);
  // the reorder ring wraps: entries 255 and 0 read in one turn
  {
    got.clear();
    dp.reo.ours = kDpReoEntries - 1;
    fillRx(rx, 14, ip, 0);
    fillRx(rx, 15, eapol, 0);
    reoEntry(dp, kDpReoEntries - 1, rx.refillBus[14], 14, uint32_t(ip.size()));
    reoEntry(dp, 0, rx.refillBus[15], 15, uint32_t(eapol.size()));
    *dp.reo.theirs = 1 * dp.reo.words;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == 2 && got[0].kind == kDpRxEthernet && got[1].kind == kDpRxEapol && dp.st.rxEapol == 2);
    CHECK(dp.reo.ours == 1 && chip.regs[kDpReo2Sw1R2 + 4] == 8);
  }
  // no room in the refill ring: the buffer is counted, not posted
  {
    *refill.tail = ((refill.ours + 1) % refill.entries) * refill.entryWords;   // the firmware has taken nothing new
    CHECK(httRefillFree(rx) == 0);
    fillRx(rx, 16, ip, 0);
    reoEntry(dp, 1, rx.refillBus[16], 16, uint32_t(ip.size()));
    *dp.reo.theirs = 2 * dp.reo.words;
    const uint32_t full = dp.st.rxRecycleFull;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.rxRecycleFull == full + 1);
    *refill.tail = refill.ours * refill.entryWords;
  }

  // ---- an A-MSDU as the chip hands it over under Ethernet decapsulation (piano-wifi-rxba=3, 2026-12-12): the subframes of one MPDU,
  // each decapsulated into an MSDU of its own receive buffer with a descriptor of its own, and the entry's first/last bits giving
  // its place in the MPDU (the first 1/0, one in between 0/0, the last 0/1; a lone MSDU is 1/1). Each subframe is a whole Ethernet
  // II frame and is delivered as a lone MSDU is: nothing is counted multi-buffer. A subframe the chip flags (its A-MSDU error
  // bit) is dropped as every errored frame is, and as the first one of its MPDU it takes the rest with it (tests/datapath_host.cpp).
  uint32_t at = dp.reo.ours;   // where the receive ring's hardware head writes the next entry (the ring may wrap)
  auto push = [&](uint32_t cookie, const std::vector<uint8_t> &frame, uint32_t pad, uint32_t msdu, uint32_t place,
                  uint32_t info13 = 0, bool done = true) {
    fillRx(rx, cookie, frame, pad, info13, done, kRxDecapEthernet, place);
    reoEntry(dp, at % kDpReoEntries, rx.refillBus[cookie], cookie, uint32_t(frame.size()), msdu);
    ++at;
  };
  auto flush = [&] { *dp.reo.theirs = at * dp.reo.words; };
  auto release = [&](uint32_t cookie, uint32_t info0) {   // one buffer of ours back on WBM2SW3, the receive error ring
    uint8_t *f = dp.rel3.va + dp.rel3.ours * dp.rel3.words * 4;
    put32(f, uint32_t(rx.refillBus[cookie]));
    put32(f + 4, (uint32_t(rx.refillBus[cookie] >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    put32(f + 8, info0);
    *dp.rel3.theirs = (dp.rel3.ours + 1) * dp.rel3.words;
  };
  {
    got.clear();
    const uint32_t multi = dp.st.rxMulti, frames = dp.st.rxFrames, errors = dp.st.rxErrors;
    const std::vector<uint8_t> head = ethFrame(0x0800, 300, 0x44), middle = ethFrame(0x0800, 500, 0x55),
                               last = ethFrame(0x0806, 46, 0x66), lone = ethFrame(0x0800, 200, 0x77);
    push(40, head, 0, kDpMsduFirst, kRxDescFirstMsdu);
    push(41, middle, 2, 0, 0);
    push(42, last, 0, kDpMsduLast, kRxDescLastMsdu);
    for (uint32_t k = 0; k < 3; ++k)   // word 2, the MPDU's MSDU count, of each of the MPDU's three entries (not read here)
      put32(dp.reo.va + (at - 3 + k) % kDpReoEntries * dp.reo.words * 4 + 8, 3);
    push(43, lone, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);   // the next MPDU's one MSDU
    push(44, ip, 0, kDpMsduFirst, kRxDescFirstMsdu, 1u << 12);                          // the A-MSDU error bit
    push(45, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver) == 6);
    CHECK(got.size() == 4);
    for (const Got &g : got) CHECK(g.kind == kDpRxEthernet);
    CHECK(got[0].bytes == head && got[0].length == head.size() && got[1].bytes == middle && got[2].bytes == last);
    CHECK(got[3].bytes == lone && dp.st.rxAmsdu == 3 && dp.st.rxAmsduDropped == 1);
    CHECK(dp.st.rxMulti == multi && dp.st.rxFrames == frames + 4 && dp.st.rxErrors == errors + 1);
    CHECK(dp.st.lastErrors == 1u << 12 && !dp.rxContinuationReo);
  }
  // ---- an MSDU over more than one buffer (one over the 1656 bytes a buffer holds: the chip chains its buffers, every entry but the
  // last with the continuation bit) is not put together here: every buffer of it is dropped, the last one included, though that
  // one passes each check of the descriptor a frame passes. The chain is known by the entries alone: a first buffer whose
  // descriptor is not done still begins it, and the buffer after it never passes for a frame. What comes after a chain is
  // delivered at once, in the same poll or a later one.
  {
    got.clear();
    unsigned observed = 0, observedFrames = 0;
    auto observe = [&](const uint8_t *, uint16_t, const uint8_t *frame, uint32_t length) {
      ++observed;
      observedFrames += frame != nullptr;
      CHECK((frame == nullptr) == (length == 0));
    };
    uint32_t multi = dp.st.rxMulti, frames = dp.st.rxFrames;
    const uint32_t notDone = dp.st.rxNotDone, errors = dp.st.rxErrors;
    // two buffers, then another MPDU's one MSDU: one poll
    push(46, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    push(47, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    push(48, eapol, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver, observe) == 3);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEapol && got[0].bytes == eapol);
    CHECK(dp.st.rxMulti == multi + 2 && dp.st.rxFrames == frames + 1);
    CHECK(observed == 3 && observedFrames == 1);   // a dropped buffer is still data from the access point
    CHECK(!dp.rxContinuationReo);
    // three buffers over two polls: the chain is the ring's, not one poll's
    multi = dp.st.rxMulti;
    frames = dp.st.rxFrames;
    push(49, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu, 0, false);   // not done: it begins the chain all the same
    push(50, ip, 0, kDpMsduContinuation, 0);
    flush();
    got.clear();
    CHECK(dpPoll(dp, io, deliver, observe) == 2 && got.empty());
    CHECK(dp.st.rxMulti == multi + 2 && dp.st.rxFrames == frames && dp.rxContinuationReo);
    push(51, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    push(52, ip, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver, observe) == 2);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEthernet && got[0].bytes == ip);
    CHECK(dp.st.rxMulti == multi + 3 && dp.st.rxFrames == frames + 1);
    CHECK(dp.st.rxNotDone == notDone && dp.st.rxErrors == errors && !dp.rxContinuationReo);
    // what that order of the checks is for: a first buffer the descriptor's checks would turn away (an error bit here), and at
    // once a last buffer that is a whole frame to every one of them. Both are dropped; the second is never delivered.
    multi = dp.st.rxMulti;
    frames = dp.st.rxFrames;
    got.clear();
    push(60, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu, 1u << 31);
    push(61, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver, observe) == 2 && got.empty());
    CHECK(dp.st.rxMulti == multi + 2 && dp.st.rxFrames == frames && dp.st.rxErrors == errors);
    CHECK(dp.st.rxNotDone == notDone && !dp.rxContinuationReo);
    // a chain whose last buffer never comes to this ring (an error takes it another way): the next buffer is taken for it,
    // once, and the frame after that is delivered — nothing stays set behind it
    multi = dp.st.rxMulti;
    frames = dp.st.rxFrames;
    got.clear();
    push(53, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver, observe) == 1 && got.empty() && dp.rxContinuationReo);
    push(54, ip, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    push(55, eapol, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver, observe) == 2);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEapol && got[0].bytes == eapol);
    CHECK(dp.st.rxMulti == multi + 2 && dp.st.rxFrames == frames + 1 && !dp.rxContinuationReo);
  }
  // ---- an entry the receive ring cannot read still has its place in a chain: a first buffer whose entry names an address that is
  // not its cookie's, or one without a mapping, began its MSDU all the same, and the buffer after it (its last one, a whole frame
  // to the descriptor) is not delivered; a last buffer that cannot be read ends its chain all the same
  auto wrongAddress = [&](uint32_t cookie) {   // the entry just pushed names an address that is not its cookie's
    put32(dp.reo.va + (at - 1) % kDpReoEntries * dp.reo.words * 4, uint32_t(rx.refillBus[cookie] + 4096));
  };
  {
    got.clear();
    uint32_t multi = dp.st.rxMulti, frames = dp.st.rxFrames, bad = dp.st.rxBadCookie;
    push(62, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    wrongAddress(62);
    push(63, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    push(64, ip, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver) == 3);
    CHECK(got.size() == 1 && got[0].bytes == ip);
    CHECK(dp.st.rxBadCookie == bad + 1 && dp.st.rxMulti == multi + 1 && dp.st.rxFrames == frames + 1 && !dp.rxContinuationReo);
    multi = dp.st.rxMulti;
    frames = dp.st.rxFrames;
    push(65, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    uint8_t *const va65 = rx.refillVa[65];
    rx.refillVa[65] = nullptr;   // the first buffer's mapping is gone: its entry is passed over, its chain remembered
    push(66, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    push(67, eapol, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    got.clear();
    const uint32_t unmapped = dpPoll(dp, io, deliver);
    rx.refillVa[65] = va65;
    CHECK(unmapped == 3 && got.size() == 1 && got[0].kind == kDpRxEapol && got[0].bytes == eapol);
    CHECK(dp.st.rxMulti == multi + 1 && dp.st.rxFrames == frames + 1 && dp.st.rxBadCookie == bad + 1 && !dp.rxContinuationReo);
    multi = dp.st.rxMulti;
    frames = dp.st.rxFrames;
    got.clear();
    push(68, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    push(69, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    wrongAddress(69);
    push(70, ip, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver) == 3);
    CHECK(got.size() == 1 && got[0].bytes == ip && dp.st.rxMulti == multi + 1 && dp.st.rxFrames == frames + 1);
    CHECK(dp.st.rxBadCookie == bad + 2 && !dp.rxContinuationReo);
  }
  // ---- the release rings: a receive buffer back on WBM2SW3 is posted again; an unknown one is only counted
  {
    uint8_t *e = dp.rel3.va;
    put32(e, uint32_t(rx.refillBus[13]));
    put32(e + 4, (uint32_t(rx.refillBus[13] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 13u << 12);
    put32(e + 8, kDpRelSrcRxdma | 4u << 19);   // released by the receive DMA, its error 4
    std::vector<uint8_t> group = ethFrame(0x0806, 50, 0x22);
    group[0] = 0xff;                          // a broadcast
    fillRx(rx, 13, group, 0, 1u << 28 | kRxDescMcbc);
    put32(e + 32, 0x12345678);   // the next entry: not a buffer of ours
    put32(e + 36, 0xffu << 12);
    put32(e + 40, kDpRelSrcReo | 1u << 24 | 7u << 26);
    *dp.rel3.theirs = 2 * dp.rel3.words;
    const uint32_t before = dp.st.rxRecycled;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(dp.st.relEntries == 2 && dp.st.relRecycled == 1 && dp.st.relOther == 1 && dp.st.rxRecycled == before);
    // why: by source and code, and the first one read out of its buffer
    CHECK(dp.st.relBySource[kDpRelSrcRxdma] == 1 && dp.st.relRxdmaError[4] == 1 && dp.st.relBySource[kDpRelSrcReo] == 1 &&
          dp.st.relReoError[7] == 1 && dp.st.relGroup == 1 && dp.st.relUnicast == 0 && dp.st.relRecorded == 2);
    CHECK(dp.st.rel[0].descRead && dp.st.rel[0].groupAddressed && dp.st.rel[0].etherType == 0x0806 &&
          (dp.st.rel[0].info13 & (1u << 28)) && dp.st.rel[0].length == group.size());
    CHECK(!dp.st.rel[1].descRead && dp.st.rel[1].reoPush == 1 && dp.st.rel[1].reoError == 7);
    // boot 10g: a group frame the reorder unit released for want of a queue (push 0, error 0), decrypted and whole, is
    // delivered; one with a descriptor error is not
    got.clear();
    std::vector<uint8_t> arp = ethFrame(0x0806, 46, 0x33);
    arp[0] = 0xff;
    fillRx(rx, 20, arp, 2, kRxDescMcbc);
    fillRx(rx, 21, arp, 0, kRxDescMcbc | 1u << 29);
    uint8_t *f = dp.rel3.va + 2 * 32;
    put32(f, uint32_t(rx.refillBus[20]));
    put32(f + 4, (uint32_t(rx.refillBus[20] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 20u << 12);
    put32(f + 8, kDpRelSrcReo);
    put32(f + 32, uint32_t(rx.refillBus[21]));
    put32(f + 36, (uint32_t(rx.refillBus[21] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 21u << 12);
    put32(f + 40, kDpRelSrcReo);
    *dp.rel3.theirs = 4 * dp.rel3.words;
    const uint32_t frames = dp.st.rxFrames;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEthernet && got[0].bytes == arp);
    CHECK(dp.st.relDelivered == 1 && dp.st.rxFrames == frames + 1 && dp.st.relRecycled == 3);
    CHECK(chip.regs[kDpWbm2Sw0R2 + 3 * 8 + 4] == 4 * 8);
  }
  // ---- the two rings that deliver keep their chains apart: a buffer the reorder unit released for want of a queue (WBM2SW3)
  // between the first buffer of a chain on REO2SW1 and its last one is delivered as the frame it is (a group frame is a lone MSDU:
  // 802.11 has no group addressed A-MSDU); it neither ends that chain nor is taken for it
  {
    got.clear();
    uint32_t multi = dp.st.rxMulti, frames = dp.st.rxFrames, delivered = dp.st.relDelivered;
    push(56, ip, 0, kDpMsduFirst | kDpMsduContinuation, kRxDescFirstMsdu);
    flush();
    CHECK(dpPoll(dp, io, deliver) == 1 && got.empty() && dp.rxContinuationReo);
    const std::vector<uint8_t> arp = ethFrame(0x0806, 46, 0x88);
    fillRx(rx, 57, arp, 0, kRxDescMcbc);
    release(57, kDpRelSrcReo);
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEthernet && got[0].bytes == arp);
    CHECK(dp.st.relDelivered == delivered + 1 && dp.st.rxFrames == frames + 1 && dp.st.rxMulti == multi + 1);
    CHECK(dp.rxContinuationReo && !dp.rxContinuationRel);
    push(58, ip, 0, kDpMsduLast, kRxDescLastMsdu);
    push(59, ip, 0, kDpMsduFirst | kDpMsduLast, kRxDescFirstMsdu | kRxDescLastMsdu);
    flush();
    got.clear();
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == 1 && got[0].bytes == ip && dp.st.rxMulti == multi + 2 && dp.st.rxFrames == frames + 2);
    CHECK(!dp.rxContinuationReo && !dp.rxContinuationRel);
  }

  // ---- the exception ring: counted, its push reason and error kept, passed over
  {
    uint8_t *e = dp.reoExc.va;
    put32(e + 28, 1u << kDpReoPushShift | 5u << kDpReoErrShift);
    *dp.reoExc.theirs = dp.reoExc.words;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.excEntries == 1 && dp.st.lastPushReason == 1 && dp.st.lastErrorCode == 5);
    CHECK(chip.regs[kDpReo2Sw0R2 + 4] == 8);
  }
  // An owned exception link gives both its receive buffers and the descriptor back.
  {
    const uint32_t index = 7;
    uint8_t *link = dp.linkVa + index * kDpLinkDescBytes;
    std::memset(link, 0, kDpLinkDescBytes);
    for (uint32_t m = 0; m < 2; ++m) {
      const uint32_t cookie = 30 + m;
      uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
      put32(info, uint32_t(rx.refillBus[cookie]));
      put32(info + 4, (uint32_t(rx.refillBus[cookie] >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    }
    uint8_t *e = dp.reoExc.va + 1 * dp.reoExc.words * 4;
    const uint64_t bus = dp.linkBus + index * kDpLinkDescBytes;
    put32(e, uint32_t(bus));
    put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | index << 12);
    put32(e + 28, kDpReoBufTypeLinkDesc | 2u << kDpReoPushShift);
    uint8_t *f = dp.reoExc.va + 2 * dp.reoExc.words * 4;   // a foreign link descriptor: counted, nothing taken back
    put32(f, 0x1000);
    put32(f + 4, 900u << 12);
    put32(f + 28, kDpReoBufTypeLinkDesc);
    uint8_t *g = dp.reoExc.va + 3 * dp.reoExc.words * 4;   // an MSDU buffer itself
    put32(g, uint32_t(rx.refillBus[33]));
    put32(g + 4, (uint32_t(rx.refillBus[33] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 33u << 12);
    put32(g + 28, 31u << kDpReoErrShift);
    *dp.reoExc.theirs = 4 * dp.reoExc.words;
    const uint32_t posted = rx.refillPosted;
    CeRing &release = dp.linkReturn;
    CHECK(release.r0 == 0xa3437cu && release.r2 == 0xa37010u && release.words == 8 && release.entries == 64);
    CHECK(chip.regs[release.r0 + kSrcRingTpAddrLo] == uint32_t(release.theirsBus));
    CHECK(chip.regs[release.r0 + kRingMsiBaseHi] == 0);
    release.ours = release.entries - 1;
    *release.theirs = 0;
    const uint32_t tpReg = dp.reoExc.r2 + 4;
    DpRxExceptions rxExceptions;
    const auto poll = [&] { return dpPoll(dp, io, deliver, DpIgnoreRx{}, nullptr, &rxExceptions); };
    CHECK(poll() == 0 && rxExceptions.push[2] == 0);
    CHECK(dp.reoExc.ours == 1 && chip.regs[tpReg] == dp.reoExc.words && rx.refillPosted == posted);
    CHECK(dp.exceptionLinksReturned == 0 && dp.exceptionReturnFull == 1);
    uint8_t *cmd = release.va + release.ours * release.words * 4;
    std::memset(cmd, 0xff, release.words * 4);
    *release.theirs = release.words;
    const size_t firstWrite = chip.writes.size();
    CHECK(poll() == 3);
    CHECK(rxExceptions.push[0] == 2 && rxExceptions.push[1] == 0 && rxExceptions.push[2] == 1);
    CHECK(rxExceptions.error[0] == 1 && rxExceptions.error[31] == 1);
    CHECK(dp.st.excEntries == 4 && dp.st.excLinks == 1 && dp.st.excLinkForeign == 1);
    CHECK(dp.st.excBufRecycled == 3 && rx.refillPosted == posted + 3);
    CHECK(release.ours == 0 && dp.exceptionLinksReturned == 1 && dp.exceptionReturnFull == 1);
    CHECK(get32(cmd) == get32(e) && get32(cmd + 4) == get32(e + 4) && get32(cmd + 8) == 0x44u);
    for (uint32_t word = 3; word < release.words; ++word) CHECK(get32(cmd + word * 4) == 0);
    CHECK(chip.writes.size() == firstWrite + 2);
    CHECK(chip.writes[firstWrite] == std::make_pair(release.r2, 0u));
    CHECK(chip.writes[firstWrite + 1] == std::make_pair(tpReg, 4 * dp.reoExc.words));
    CHECK(poll() == 0 && dp.exceptionLinksReturned == 1 && dp.exceptionLinksConsumed == 1);
    CHECK(rxExceptions.push[0] == 2 && rxExceptions.push[2] == 1);
    *release.theirs = 0;   // WBM consumed the rest of the entries, through wrap.
    CHECK(dpPoll(dp, io, deliver) == 0 && dp.exceptionLinksConsumed == release.entries);
    CHECK(dpPoll(dp, io, deliver) == 0 && dp.exceptionLinksConsumed == release.entries);
  }
  {
    // Duplicate completions across the exception ring wrap may name a buffer
    // that is already waiting on the refill ring.
    CeRing &exc = dp.reoExc;
    exc.ours = exc.entries - 1;
    const uint32_t posted = rx.refillPosted, recycled = dp.st.excBufRecycled, other = dp.st.excBufOther;
    const size_t delivered = got.size();
    for (uint32_t slot : {exc.entries - 1, 0u, 1u}) {
      uint8_t *e = exc.va + slot * exc.words * 4;
      const uint32_t cookie = slot == 1 ? 35 : 34;
      httdetail::putBuffer(e, rx.refillBus[cookie], kDpRbmSw1, cookie);
      put32(e + 28, 0);
    }
    *exc.theirs = 2 * exc.words;
    CHECK(dpPoll(dp, io, deliver) == 3);
    CHECK(exc.ours == 2 && chip.regs[kDpReo2Sw0R2 + 4] == 2 * exc.words);
    CHECK(dp.st.excBufRecycled == recycled + 2 && dp.st.excBufOther == other + 1 && rx.refillPosted == posted + 2);
    CHECK(dpPoll(dp, io, deliver) == 0 && got.size() == delivered);
    CHECK(!httRefillPost(rx, UINT32_MAX));
    // Once firmware takes the refill entries, a later completion can return
    // the same buffer again. A valid cookie with a foreign address cannot.
    *refill.tail = refill.ours * refill.entryWords;
    uint8_t *e = exc.va + 2 * exc.words * 4;
    httdetail::putBuffer(e, rx.refillBus[35], kDpRbmSw1, httRefillCookie(rx, 34));
    put32(e + 28, 0);
    e += exc.words * 4;
    httdetail::putBuffer(e, rx.refillBus[34], kDpRbmSw1, httRefillCookie(rx, 34));
    put32(e + 28, 0);
    *exc.theirs = 4 * exc.words;
    CHECK(dpPoll(dp, io, deliver) == 2 && got.size() == delivered);
    CHECK(dp.st.excBufRecycled == recycled + 3 && dp.st.excBufOther == other + 2 && rx.refillPosted == posted + 3);
  }

  // ---- the peer map's search entry (the second and third forms) and the first form's none
  {
    HttRx h;
    uint8_t m[16] = {};
    put32(m, kHttT2hPeerMap2 | 1u << 8 | 2u << 16);
    put32(m + 4, uint32_t(kAp[0] | kAp[1] << 8 | kAp[2] << 16 | uint32_t(kAp[3]) << 24));
    put32(m + 8, uint32_t(kAp[4] | kAp[5] << 8) | 58u << 16);
    put32(m + 12, 0x0123);
    httReceive(h, m, 16);
    const HttPeerMap *p = httPeerMapOf(h, 1, kAp);
    CHECK(p && p->hasSearch && p->hwPeerId == 58 && p->astHash == 0x123 && p->peerId == 2);
    put32(m, kHttT2hPeerMap3 | 1u << 8 | 3u << 16);
    put32(m + 12, 61u | 0x0456u << 16);
    httReceive(h, m, 16);
    p = httPeerMapOf(h, 1, kAp);
    CHECK(p && p->hasSearch && p->hwPeerId == 61 && p->astHash == 0x456 && p->peerId == 3);
    put32(m, kHttT2hPeerMap | 1u << 8 | 4u << 16);
    httReceive(h, m, 12);
    p = httPeerMapOf(h, 1, kAp);
    CHECK(p && !p->hasSearch && p->peerId == 4);
  }

  // ---- the transmit side
  std::vector<uint8_t> out = ethFrame(kEtherTypeEapol, 121 - 14, 0x77);
  CHECK(!dpSend(dp, io, out.data(), uint32_t(out.size())) && dp.st.txNotReady == 1);
  HttPeerMap peer;
  peer.hasSearch = true;
  peer.hwPeerId = 58;
  peer.astHash = 0x123;
  dpTxSetupPeer(dp, io, 1, kDpPdevSingle, &peer);
  CHECK(dp.txReady);
  CHECK(chip.regs[kDpTclBankConfig] == 0x4a04u);
  CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())));
  {
    const uint8_t *e = dp.tcl.va;
    CHECK(get32(e) == uint32_t(dp.tx[0].bus));
    CHECK(get32(e + 4) == ((uint32_t(dp.tx[0].bus >> 32) & 0xffu) | 5u << 8 | 0u << 12));
    CHECK(get32(e + 8) == 0);                                        // a buffer, bank 0
    CHECK(get32(e + 12) == (1u | 1u << 3 | 0u << 11) << 16);         // vdev based, vdev 1, radio 0
    CHECK(get32(e + 16) == 121);
    CHECK(get32(e + 20) == (1u | 0u << 4 | 1u << 24));               // TID overwritten (0), vdev 1
    CHECK(get32(e + 24) == (58u | 0x3u << 20));
    CHECK(get32(e + 28) == 0);
    CHECK(std::memcmp(dp.tx[0].va, out.data(), out.size()) == 0);
    CHECK(chip.regs[kDpTcl1R2] == 8);
    CHECK(dp.tx[0].busy && dp.st.txEapol == 1 && dp.st.txFrames == 1 && dp.st.txBytes == 121);
  }
  // its completion: acknowledged, the buffer free again, our tail moved
  {
    uint8_t *e = dp.txComp.va;
    put32(e, uint32_t(dp.tx[0].bus));
    put32(e + 4, (uint32_t(dp.tx[0].bus >> 32) & 0xffu) | 5u << 8 | 0u << 12);
    put32(e + 8, kDpRelSrcTqm | 0u << kDpTqmReasonShift);
    *dp.txComp.theirs = dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.txCompletions == 1 && dp.st.txAcked == 1 && !dp.tx[0].busy);
    CHECK(chip.regs[kDpWbm2Sw0R2 + 4] == 8);
  }
  // a frame not acknowledged (reason 2), one released by the firmware, one with a cookie that is not in flight
  {
    CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())));   // buffer 1, slot 1
    uint8_t *e = dp.txComp.va + 8 * 4;
    put32(e, uint32_t(dp.tx[1].bus));
    put32(e + 4, (uint32_t(dp.tx[1].bus >> 32) & 0xffu) | 5u << 8 | 1u << 12);
    put32(e + 8, kDpRelSrcTqm | 2u << kDpTqmReasonShift);
    e += 32;
    put32(e, uint32_t(dp.tx[3].bus));
    put32(e + 4, (uint32_t(dp.tx[3].bus >> 32) & 0xffu) | 5u << 8 | 3u << 12);
    put32(e + 8, kDpRelSrcFw);
    *dp.txComp.theirs = 3 * dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(dp.st.txNotAcked == 1 && dp.st.txFwReleased == 1 && dp.st.txBadCookie == 1);
    CHECK(dp.st.lastTxSource == kDpRelSrcFw);   // the last one seen
    CHECK(!dp.tx[1].busy);
  }
  // the limits: too short, too long, every buffer in flight
  CHECK(!dpSend(dp, io, out.data(), 10) && dp.st.txTooLong == 1);
  {
    std::vector<uint8_t> big(kDpTxBufferBytes + 1, 0);
    CHECK(!dpSend(dp, io, big.data(), uint32_t(big.size())) && dp.st.txTooLong == 2);
  }
  uint32_t sent = 0;
  while (dpSend(dp, io, out.data(), uint32_t(out.size()))) {
    ++sent;
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;   // the chip consumes TCL while completions are still pending
  }
  CHECK(sent == kDpTxBuffers && dp.st.txNoBuffer == 1);
  // the TCL ring full before the buffers run out (the chip has read nothing: its tail stays where it was)
  {
    dpReleaseTxAfterFence(dp);
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;   // everything so far read
    uint32_t more = 0;
    for (uint32_t i = 0; i < 2 * kDpTclEntries && more < kDpTclEntries; ++i) {
      const uint32_t noBuffer = dp.st.txNoBuffer;
      if (!dpSend(dp, io, out.data(), uint32_t(out.size()))) {
        if (dp.st.txNoBuffer != noBuffer) {   // the buffers ran out first: the chip "completed" them all
          dpReleaseTxAfterFence(dp);
          continue;
        }
        break;
      }
      ++more;
    }
    CHECK(more == kDpTclEntries - 1 && dp.st.txRingFull == 1);
  }
  dpTxStop(dp);
  CHECK(!dpSend(dp, io, out.data(), uint32_t(out.size())));

  // ---- block by block (boot 10c's reset): the trace comes before each block's first access, and the owner may stop early
  {
    Arena a2;
    uint8_t *w2 = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, 12u << 20));
    arenaInit(a2, w2, 0x2000'0000ull, 12u << 20);   // three data-path plans at the HE160 depths, one window each (WifiDp.h)
    Dp d2;
    CHECK(dpPlan(d2, a2, &rx));
    Chip c2;
    ChipIo io2{&c2, chipRead, chipWrite};
    std::vector<std::pair<uint32_t, size_t>> traced;   // block, accesses before it
    dpProgramBlocks(d2, io2, kDpBlockReo, [&](uint32_t block) {
      traced.push_back({block, c2.writes.size()});
      return true;
    });
    CHECK(traced.size() == 4 && traced[0].first == kDpBlockProbe && traced[3].first == kDpBlockReo);
    CHECK(traced[0].second == 0 && traced[1].second == 0);   // block 0 only reads
    CHECK(!d2.programmed && d2.blocksDone == 4);
    CHECK(written(c2, kDpTcl1R0) && written(c2, kDpWbm2Sw0R0) && written(c2, kDpReo2Sw1R0));
    CHECK(!written(c2, kDpReo2Sw0R0) && !written(c2, kDpIdleLinkR0) && !written(c2, kDpReoDestIx2));
    // each block's first write is inside the range the trace names
    for (size_t i = 1; i < traced.size(); ++i) {
      const DpBlockRange g = dpBlockRange(d2, traced[i].first);
      const uint32_t first = c2.writes[traced[i].second].first;
      CHECK(first >= g.first && first <= g.last);
    }
    Dp d3;
    CHECK(dpPlan(d3, a2, &rx));
    Chip c3;
    ChipIo io3{&c3, chipRead, chipWrite};
    uint32_t calls = 0;
    dpProgramBlocks(d3, io3, kDpBlocks - 1, [&](uint32_t) { ++calls; return true; });
    CHECK(calls == kDpBlocks && d3.programmed && d3.blocksDone == kDpBlocks && c3.regs[kDpReoDestIx3] == 0x11111111u);
    for (uint32_t b = 0; b < kDpBlocks; ++b) CHECK(dpBlockName(b)[0] != '?');
    // Losing L0 at the start of the REO block leaves that block untouched.
    Dp d4;
    CHECK(dpPlan(d4, a2, &rx));
    Chip c4;
    ChipIo io4{&c4, chipRead, chipWrite};
    dpProgramBlocks(d4, io4, kDpBlocks - 1, [](uint32_t block) { return block < kDpBlockReo; });
    CHECK(!d4.programmed && d4.blocksDone == kDpBlockReo);
    CHECK(written(c4, kDpWbm2Sw0R0) && !written(c4, kDpReo2Sw1R0));
    std::free(w2);
  }

  // ---- a window too small for the data path: dpPlan says so
  {
    Arena tiny;
    std::vector<uint8_t> small(64 * 1024);
    arenaInit(tiny, small.data(), 0x8000'0000ull, uint32_t(small.size()));
    Dp none;
    CHECK(!dpPlan(none, tiny, &rx) && !none.planned);
  }
  // ---- the pairwise key's verdict over a status window (2026-12-05: a second tablet with the same en0 address had joined; the
  // tablet's own counters of 01:38: 107 decryption failures, 2 unencrypted frames, the reorder ring +0)
  {
    CHECK(kDpRxdmaErrDecrypt == 3 && kDpRxdmaErrUnencrypted == 5);   // ath12k hal.h enum hal_reo_entr_rxdma_ecode
    CHECK(dpKeyLost(107, 0));           // the dead window as measured
    CHECK(dpKeyLost(kDpKeyLostFrames, 0));
    CHECK(!dpKeyLost(4, 0));            // the frames before the key's installation at a join (1 to 7 seen): not a verdict
    CHECK(!dpKeyLost(107, 17));         // unicast still delivered: stray undecryptable frames, the key works
    CHECK(!dpKeyLost(0, 0));            // an idle window
  }

  // ---- AWDL M1 dynamic HTT_RX_RING_SELECTION_CFG (Mode 1 MO Action vs Mode 0 rxmon_disable) & dpPollAwdlMo
  {
    uint8_t m[128] = {};
    // Mode 1: FP/MO/MD ACTION + ACTION_NOACK (0x7e00) in flags1 (word 3), rxmon enabled (bit 28 = 1), FP data + BAR preserved.
    CHECK(httBuildRxSelectionForMode(m, sizeof m, 0, kHttRxModeAwdlAction, false) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 1u << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid | kHttRxSelRxMon));
    CHECK(get32(m + 8) == 0 && get32(m + 12) == kHttRxSelMgmtActionAll && get32(m + 12) == 0x7e00u);
    CHECK(get32(m + 16) == kHttRxSelCtrlBar && get32(m + 20) == (kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull));
    // Mode 0 restore: rxmon_disable (bit 28 = 0), MGMT filters cleared (0), FP data + BAR intact for en0.
    CHECK(httBuildRxSelectionForMode(m, sizeof m, 1, kHttRxModeNormal, true) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 2u << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid));
    CHECK((get32(m) & kHttRxSelRxMon) == 0 && get32(m + 12) == 0);
    CHECK(get32(m + 16) == kHttRxSelCtrlBar && get32(m + 20) == (kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull));
    // M2 Mode 2: adds MD/MO MCAST/UCAST DATA (bits 19,20,22,23) to flags3 alongside Mode 1 Action filters.
    CHECK(httBuildRxSelectionForMode(m, sizeof m, 0, kHttRxModeAwdlData, false) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 1u << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid | kHttRxSelRxMon));
    CHECK(get32(m + 12) == kHttRxSelMgmtActionAll);
    CHECK(get32(m + 20) == (kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull | kHttRxSelDataAwdlMoMd));
    // Monitor status ring: keep status byte swap off, enable PPDU TLVs only during ROC (mode 1 Action, mode 2 Action+Data).
    CHECK(httBuildMonStatusSelection(m, sizeof m, 0, true) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 1u << 8 | kHttRingRxdmaMonitorStatus << 16 | kHttRxSelRxMon));
    CHECK(get32(m + 12) == kHttRxSelMgmtActionAll && get32(m + 20) == 0 && get32(m + 24) == 0x1f01u);
    CHECK(httBuildMonStatusSelectionForMode(m, sizeof m, 1, kHttRxModeAwdlData) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 2u << 8 | kHttRingRxdmaMonitorStatus << 16 | kHttRxSelRxMon));
    CHECK(get32(m + 12) == kHttRxSelMgmtActionAll && get32(m + 20) == kHttRxSelDataAwdlMoMd && get32(m + 24) == 0x1f01u);
    CHECK(httBuildMonStatusSelection(m, sizeof m, 0, false) == 72);
    CHECK(get32(m) == (kHttMsgRxRingSelectionCfg | 1u << 8 | kHttRingRxdmaMonitorStatus << 16));
    for (unsigned i = 2; i < 18; ++i) CHECK(get32(m + 4 * i) == 0);

    // dpPollAwdlMo: moOwned keeps httTurn from discarding kHttErrDst/kHttStatus0..1; direct MSDU & link-desc MSDUs both deliver & recycle.
    Arena ma;
    auto *mw = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, 12u << 20));
    arenaInit(ma, mw, 0x3000'0000ull, 12u << 20);
    HttRx mrx;
    CHECK(httPlan(mrx, ma, true));
    CHECK(wifi_test::allocateRefill(mrx, ma));
    httFill(mrx);
    for (unsigned i = 0; i < kHttRings; ++i) mrx.ring[i].announced = true;
    mrx.moOwned = true;
    // Simulate firmware consuming 10 refill buffers so httRefillPost has room to recycle them.
    *mrx.ring[kHttRefill].tail = 10 * mrx.ring[kHttRefill].entryWords;
    Dp mdp;
    CHECK(dpPlan(mdp, ma, &mrx));
    Chip mc;
    ChipIo mio{&mc, chipRead, chipWrite};
    dpProgram(mdp, mio);

    // Put a monitor status buffer with HAL_PHYRX_RSSI_LEGACY (snr = 55 -> -40 dBm) on status ring 0.
    HttRing &st0 = mrx.ring[kHttStatus0];
    uint8_t *sva = mrx.statusVa[0][0];
    std::memset(sva, 0, kRxBufferBytes);
    put32(sva + 0, (100u << 1) | (168u << 10));
    sva[8 + 164] = uint8_t(55);   // -95 + 55 = -40 dBm
    put32(sva + 176, 293u << 1);
    *st0.tail = 1 * st0.entryWords;
    // Verify httTurn does NOT steal kHttStatus0 or kHttErrDst while moOwned == true.
    httTurn(mrx);
    CHECK(st0.ours == st0.entries - 1);

    // Build two fake 48-byte Action frames: cookie 0 (direct MSDU, kRxDecapRaw) and cookie 1 (inside link descriptor 0, kRxDecapNativeWifi).
    std::vector<uint8_t> act0(48, 0x11), act1(48, 0x22);
    fillRx(mrx, 0, act0, 0, 0, true, kRxDecapRaw);
    fillRx(mrx, 1, act1, 2, 0, true, kRxDecapNativeWifi);
    HttRing &err = mrx.ring[kHttErrDst];
    // Slot 0: direct MSDU cookie 0.
    uint8_t *e0 = err.va + 0 * err.entryWords * 4;
    std::memset(e0, 0, err.entryWords * 4);
    httdetail::putBuffer(e0, mrx.refillBus[0], kRxBufRbmSw1, 0);
    // Slot 1: link descriptor 0 pointing to cookie 1.
    uint8_t *link0 = mdp.linkVa;
    std::memset(link0, 0, kDpLinkDescBytes);
    httdetail::putBuffer(link0 + kDpLinkMsduAt, mrx.refillBus[1], kRxBufRbmSw1, 1);
    uint8_t *e1 = err.va + 1 * err.entryWords * 4;
    std::memset(e1, 0, err.entryWords * 4);
    httdetail::putBuffer(e1, mdp.linkBus, kDpRbmIdleDescDev0, 0);
    put32(e0 + 28, 1); // odd PPDU id does not make this a link
    put32(e1 + 8, 1);  // one valid MSDU, even PPDU id. Never repost the stale second slot.
    httdetail::putBuffer(link0 + kDpLinkMsduAt + kDpLinkMsduBytes, mrx.refillBus[2], kRxBufRbmSw1, 2);
    *err.head = 2 * err.entryWords;

    DpAwdlMoStats moStats;
    struct SeenAct { uint32_t len; bool raw; int8_t rssi; uint32_t freq; uint8_t first; };
    std::vector<SeenAct> got;
    const uint32_t polled = dpPollAwdlMo(mdp, mio, moStats, true, 5745, 999999,
                                         [&](const uint8_t *f, uint32_t len, bool raw, int8_t rssi, uint32_t freq, uint64_t) {
      got.push_back({len, raw, rssi, freq, f[0]});
      return true;
    });
    CHECK(polled == 3 && moStats.statusRecycled == 1 && moStats.statusPpdus == 1 && moStats.lastRssiDbm == -40);
    CHECK(moStats.errEntries == 2 && moStats.errLinks == 1 && moStats.errLinksReturned == 1 && moStats.errMsdus == 2);
    CHECK(moStats.errRecycled == 2 && moStats.errActionDelivered == 2 && got.size() == 2);
    CHECK(got[0].len == 48 && got[0].raw && got[0].rssi == -40 && got[0].freq == 5745 && got[0].first == 0x11);
    CHECK(got[1].len == 48 && !got[1].raw && got[1].rssi == -40 && got[1].freq == 5745 && got[1].first == 0x22);
    CHECK(mdp.linkReturn.ours == 1 && *err.tail == 2 * err.entryWords);

    auto drain = [&](unsigned head, bool active) {
      *err.head = head * err.entryWords;
      return dpPollAwdlMo(mdp, mio, moStats, active, 5745, 1000000,
                          [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) {
                            CHECK(false); // inactive, invalid or incomplete
                            return false;
                          });
    };
    auto slot = [&](unsigned i) { return err.va + i * err.entryWords * 4; };
    // Bad cookie/bus pairs cannot address a refill slot. A valid buffer with a corrupt
    // length is recycled without exposing a byte past the DMA allocation.
    httdetail::putBuffer(slot(2), mrx.refillBus[2], kRxBufRbmSw1, kRxBufCookieMask);
    httdetail::putBuffer(slot(3), mrx.refillBus[2], kRxBufRbmSw1, 3);
    httdetail::putBuffer(slot(4), mrx.refillBus[2], kRxBufRbmSw1, 2);
    fillRx(mrx, 2, act0, 2, 0, true, kRxDecapRaw);
    put32(mrx.refillVa[2] + kRxDescInfo10, kRxBufferBytes);
    CHECK(drain(5, true) == 3 && moStats.errBadCookie == 2 && moStats.errDropped == 1 && moStats.errRecycled == 3);
    // Seven buffers in two links. One WBM slot free cannot accept the chain.
    auto &wbm = mdp.linkReturn;
    wbm.ours = wbm.entries - 2;
    auto *link1 = link0 + kDpLinkDescBytes;
    auto *link2 = link1 + kDpLinkDescBytes;
    std::memset(link1, 0, 2 * kDpLinkDescBytes);
    httdetail::putBuffer(slot(5), mdp.linkBus + kDpLinkDescBytes, kDpRbmIdleDescDev0, 1);
    put32(slot(5) + 8, 7);
    httdetail::putBuffer(link1 + 4, mdp.linkBus + 2 * kDpLinkDescBytes, kDpRbmIdleDescDev0, 2);
    for (unsigned i = 0; i < 7; ++i) {
      uint8_t *link = i < 6 ? link1 : link2;
      httdetail::putBuffer(link + kDpLinkMsduAt + (i % 6) * kDpLinkMsduBytes, mrx.refillBus[i + 3], kRxBufRbmSw1, i + 3);
      fillRx(mrx, i + 3, act0, 0, 0, true, kRxDecapRaw);
    }
    CHECK(!drain(6, false) && moStats.errLinkFull == 1 && moStats.errRecycled == 3 && err.ours == 5);
    *wbm.theirs = wbm.words;
    CHECK(drain(6, false) == 1 && wbm.ours == 0 && moStats.errLinksReturned == 3 && moStats.errRecycled == 10);
    CHECK(dpdetail::cookieOf(wbm.va + (wbm.entries - 1) * wbm.words * 4) == 2);
    // A split MSDU is never an Action frame, including its final fragment.
    *mrx.ring[kHttRefill].tail = 12 * mrx.ring[kHttRefill].entryWords;
    *wbm.theirs = 2 * wbm.words;
    httdetail::putBuffer(slot(6), mdp.linkBus, kDpRbmIdleDescDev0, 0);
    put32(slot(6) + 8, 1);
    for (unsigned i = 0; i < 2; ++i) {
      auto *info = link0 + kDpLinkMsduAt + i * kDpLinkMsduBytes;
      httdetail::putBuffer(info, mrx.refillBus[i + 10], kRxBufRbmSw1, i + 10);
      put32(info + 8, i ? kDpMsduLast : kDpMsduContinuation);
      fillRx(mrx, i + 10, act1, 0, 0, true, kRxDecapNativeWifi);
    }
    CHECK(drain(7, true) == 1 && moStats.errRecycled == 12 && moStats.errActionCandidates == 2);

    // ---- M2: 64-slot (peer_id, tid, seq_ctrl) 250 ms dedup window, A-MSDU subframes, MO Data RX & en0 reinjection ----
    {
      DpRxDedup dedup;
      // Same tuple within 250 ms is dropped; at 251 ms it is accepted again.
      CHECK(!dedup.checkAndRecord(7, 2, 0x0100, 1000));
      CHECK(dedup.checkAndRecord(7, 2, 0x0100, 1250));
      CHECK(!dedup.checkAndRecord(7, 3, 0x0100, 1100));   // distinct TID
      CHECK(!dedup.checkAndRecord(8, 2, 0x0100, 1100));   // distinct peer_id
      CHECK(!dedup.checkAndRecord(7, 2, 0x0110, 1100));   // distinct seq_ctrl
      CHECK(!dedup.checkAndRecord(7, 2, 0x0100, 1251));   // expired past 250 ms window
      CHECK(dedup.dropped == 1);
      // 64-slot FIFO eviction: 64 distinct tuples stay remembered; inserting a 65th evicts slot 0.
      dedup.reset();
      for (uint16_t s = 0; s < DpRxDedup::kSlots; ++s) CHECK(!dedup.checkAndRecord(1, 0, uint16_t(s << 4), 2000));
      CHECK(dedup.checkAndRecord(1, 0, 0, 2050));          // slot 0 still present
      CHECK(!dedup.checkAndRecord(1, 0, uint16_t(64 << 4), 2050));   // evicts slot 0
      CHECK(!dedup.checkAndRecord(1, 0, 0, 2060));         // evicted tuple accepted again
      // 3-subframe A-MSDU shares one (peer_id, tid, seq_ctrl): all 3 accepted first time, all 3 dropped on dup.
      dedup.reset();
      bool act = false, drp = false;
      CHECK(!dedup.checkMsdu(9, 4, 0x0400, kRxDescFirstMsdu, 3000, act, drp));
      CHECK(!dedup.checkMsdu(9, 4, 0x0400, 0, 3000, act, drp));
      CHECK(!dedup.checkMsdu(9, 4, 0x0400, kRxDescLastMsdu, 3000, act, drp));
      CHECK(!act && !drp);
      CHECK(dedup.checkMsdu(9, 4, 0x0400, kRxDescFirstMsdu, 3100, act, drp));
      CHECK(dedup.checkMsdu(9, 4, 0x0400, 0, 3100, act, drp));
      CHECK(dedup.checkMsdu(9, 4, 0x0400, kRxDescLastMsdu, 3100, act, drp));
      CHECK(!act && !drp);

      // End-to-end MO Data RX routing + en0 reinjection + cross-ring REO2SW1 <-> kHttErrDst dedup.
      const DpRxAssociation en0{kAp, kOwn, 11, true};
      auto stampKey = [&](uint32_t cookie, uint16_t peerId, uint8_t tid, uint16_t seqCtrl, bool validFlag) {
        uint8_t *va = mrx.refillVa[cookie];
        put32(va + kRxDescMpduInfo3, kRxDescAstValid);
        va[kRxDescPeerId] = uint8_t(peerId);
        va[kRxDescPeerId + 1] = uint8_t(peerId >> 8);
        put32(va + kRxDescMpduInfo2, uint32_t(tid & kRxDescTidMask) << kRxDescTidShift);
        if (validFlag) {
          put32(va + kRxDescMpduInfo4, kRxDescSeqCtrlValid | kRxDescQosCtrlValid);
          va[kRxDescSeqCtrl] = uint8_t(seqCtrl);
          va[kRxDescSeqCtrl + 1] = uint8_t(seqCtrl >> 8);
        } else {
          put32(va + kRxDescMpduInfo4,
                (uint32_t(seqCtrl >> 4) << kRxDescInfo4SeqNumShift) | (uint32_t(seqCtrl & 0xfu) << kRxDescInfo4FragShift));
        }
        put32(va + kRxDescMpduInfo4, dpdetail::get32(va + kRxDescMpduInfo4) |
              kRxDescFrameCtrlValid | kRxDescAddr1Valid | kRxDescAddr2Valid);
        put32(va + kRxDescFrameCtrl, 0x0208);
        memcpy(va + kRxDescAddr1, kOwn, 6);
        memcpy(va + kRxDescAddr2, kAp, 6);
      };

      dedup.reset();
      auto duplicate = [&]() { return dpdetail::rxDuplicate(dedup, mrx.refillVa[12], 0, 4000, act, drp); };
      stampKey(12, 11, 0, 0x1234, false);
      CHECK(!duplicate() && !duplicate() && dedup.cursor == 0); // invalid even with nonzero info4 seq and fragment
      stampKey(12, 11, 0, 0x1234, true);
      CHECK(!duplicate() && duplicate());
      put32(mrx.refillVa[12] + kRxDescMpduInfo4, kRxDescSeqCtrlValid);
      CHECK(!duplicate() && duplicate()); // non-QoS is independent of TID 0
      put32(mrx.refillVa[12] + kRxDescMpduInfo3, 0);
      CHECK(!duplicate() && dedup.cursor == 2);

      // Reserve enough room in the refill ring tail for 6 more buffers (cookies 12..17).
      *mrx.ring[kHttRefill].tail = 20 * mrx.ring[kHttRefill].entryWords;
      std::vector<uint8_t> dot11Data(64, 0x55);
      dot11Data[0] = 0x08;   // 802.11 Data
      std::vector<uint8_t> dot11Qos(66, 0x66);
      dot11Qos[0] = 0x88;    // 802.11 QoS Data
      const auto en0Ip = ethFrame(0x0800, 40, 0x77);
      const auto en0Eapol = ethFrame(0x888e, 40, 0x88);

      fillRx(mrx, 12, dot11Data, 0, 0, true, kRxDecapRaw);
      fillRx(mrx, 13, dot11Qos, 2, 0, true, kRxDecapNativeWifi);
      fillRx(mrx, 14, en0Ip, 0, 0, true, kRxDecapEthernet);
      stampKey(14, 11, 0, 0x0220, true);
      fillRx(mrx, 15, en0Eapol, 0, 0, true, kRxDecapEthernet);
      stampKey(15, 11, 6, 0x0230, false);   // invalid seq/frag still delivers, without recording a key

      for (unsigned k = 0; k < 4; ++k) {
        std::memset(slot(7 + k), 0, err.entryWords * 4);
        put32(slot(7 + k) + 24, 1);
        httdetail::putBuffer(slot(7 + k), mrx.refillBus[12 + k], kRxBufRbmSw1, 12 + k);
      }
      *err.head = 11 * err.entryWords;

      dedup.reset();
      uint32_t dataSeen = 0, en0EthSeen = 0, en0EapolSeen = 0;
      const uint32_t m2Polled = dpPollAwdlMo(
          mdp, mio, moStats, true, &en0, 5745, 5000000ULL, &dedup,
          [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) {
            CHECK(false);   // none of these 4 are Action frames
            return false;
          },
          [&](const uint8_t *f, uint32_t len, bool raw, int8_t, uint32_t freq, uint64_t) {
            CHECK(freq == 5745);
            if (dataSeen == 0) CHECK(raw && len == 64 && f[0] == 0x08);
            else CHECK(!raw && len == 66 && f[0] == 0x88);
            ++dataSeen;
            return true;
          },
          [&](uint32_t kind, const uint8_t *, uint32_t len) {
            CHECK(len == 54);
            if (kind == kDpRxEapol) ++en0EapolSeen;
            else ++en0EthSeen;
          });
      CHECK(m2Polled == 4 && dataSeen == 2 && moStats.errDataCandidates == 2 && moStats.errDataDelivered == 2);
      CHECK(en0EthSeen == 1 && en0EapolSeen == 1 && moStats.errEn0Reinjected == 2 && moStats.errEn0DedupDropped == 0);

      CHECK(dedup.cursor == 1 && !dedup.checkAndRecord(11, 6, 0x0230, 5000));

      // Cross-ring dedup: en0Ip (peer 11, tid 0, seq 0x0220) now also arrives on REO2SW1 within 250 ms -> dropped!
      fillRx(mrx, 16, en0Ip, 0, 0, true, kRxDecapEthernet);
      stampKey(16, 11, 0, 0x0220, true);
      fillRx(mrx, 17, en0Ip, 0, 0, true, kRxDecapEthernet);
      stampKey(17, 11, 0, 0x0240, true);   // fresh seq on REO2SW1 -> delivered!
      reoEntry(mdp, 0, mrx.refillBus[16], 16, uint32_t(en0Ip.size()));
      reoEntry(mdp, 1, mrx.refillBus[17], 17, uint32_t(en0Ip.size()));
      *mdp.reo.theirs = 2 * mdp.reo.words;
      const uint32_t dropsBefore = dedup.dropped;
      uint32_t reoDelivered = 0;
      dpPoll(mdp, mio, [&](uint32_t kind, const uint8_t *, uint32_t) {
        CHECK(kind == kDpRxEthernet);
        ++reoDelivered;
      }, DpIgnoreRx{}, nullptr, nullptr, &dedup, 5100);
      CHECK(reoDelivered == 1 && dedup.dropped == dropsBefore + 1);

      // Reverse direction: cookie 17's (11, 0, 0x0240) now appears on kHttErrDst at t=5200 (100 ms later) -> dropped,
      // and when en0ReinjectActive=false, even a fresh Ethernet frame on kHttErrDst is NOT reinjected.
      std::memset(slot(11), 0, err.entryWords * 4);
      put32(slot(11) + 24, 1);
      httdetail::putBuffer(slot(11), mrx.refillBus[17], kRxBufRbmSw1, httRefillCookie(mrx, 17));
      *err.head = 12 * err.entryWords;
      dpPollAwdlMo(mdp, mio, moStats, false, &en0, 5745, 5200000ULL, &dedup,
                   [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                   [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                   [&](uint32_t, const uint8_t *, uint32_t) { CHECK(false); });
      CHECK(moStats.errEn0DedupDropped == 1 && moStats.errEn0Reinjected == 2);

      // With en0ReinjectActive=false (monitor path off), Ethernet frames on kHttErrDst are ignored & recycled.
      fillRx(mrx, 18, en0Ip, 0, 0, true, kRxDecapEthernet);
      stampKey(18, 11, 0, 0x0250, true);
      std::memset(slot(12), 0, err.entryWords * 4);
      put32(slot(12) + 24, 1);
      httdetail::putBuffer(slot(12), mrx.refillBus[18], kRxBufRbmSw1, 18);
      *err.head = 13 * err.entryWords;
      dpPollAwdlMo(mdp, mio, moStats, false, nullptr, 5745, 5300000ULL, &dedup,
                   [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                   [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                   [&](uint32_t, const uint8_t *, uint32_t) { CHECK(false); });
      CHECK(moStats.errEn0Reinjected == 2 && moStats.errEn0DedupDropped == 1);

      // Neither foreign Ethernet/EAPOL nor RXDMA errors/flushes can poison
      // the key for the valid tail packet following them.
      dedup.reset();
      *mrx.ring[kHttRefill].tail = 40 * mrx.ring[kHttRefill].entryWords;
      for (unsigned i = 0; i < 10; ++i) {
        const unsigned cookie = 19 + i;
        fillRx(mrx, cookie, i == 6 ? en0Eapol : en0Ip, 0);
        stampKey(cookie, 11, 0, 0x0260, true);
        auto *va = mrx.refillVa[cookie];
        auto *e = slot(13 + i);
        httdetail::putBuffer(e, mrx.refillBus[cookie], kRxBufRbmSw1, cookie);
        put32(e + 24, i == 0 ? 4 : i == 1 ? 2 : 1);
        if (i == 2) va[kRxDescAddr1] ^= 2;
        if (i == 3) va[kRxDescAddr2] ^= 2;
        if (i == 4) va[kRxDescPeerId]++;
        if (i == 5) put32(va + kRxDescMpduInfo4, 0);
        if (i == 6) va[kRxDescBytes + 6] ^= 2;
        if (i == 7) va[kRxDescBytes] ^= 2;
        if (i == 8) va[kRxDescFrameCtrl + 1] = 0;
      }
      *err.head = 23 * err.entryWords;
      CHECK(dpPollAwdlMo(mdp, mio, moStats, false, &en0, 5745, 5400000ULL, &dedup,
                         [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                         [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { return false; },
                         [&](uint32_t kind, const uint8_t *p, uint32_t) {
                           CHECK(kind == kDpRxEthernet && p == mrx.refillVa[28] + kRxDescBytes);
                         }) == 10);
      CHECK(dedup.cursor == 1 && moStats.errEn0Reinjected == 3 && moStats.errEn0DedupDropped == 1);
    }
    std::free(mw);
  }
  std::free(window);
  if (failures) {
    std::printf("dp_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("dp_host: all checks passed\n");
  return 0;
}
