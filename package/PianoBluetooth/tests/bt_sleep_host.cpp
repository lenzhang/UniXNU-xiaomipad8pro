// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the in-band sleep and of a system sleep with the controller's power on (BtSleep.h, W-639), against the whole ladder of
// BtBringup.h on the simulated board and controller of BtBoardSim.h.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoKeyboard -I../../include bt_sleep_host.cpp -o /tmp/bt_sleep_host && /tmp/bt_sleep_host
#include "BtSleep.h"
#include "BtBoardSim.h"
#include "HciH4.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianobt;
using namespace pianobt::sim;
using Bytes = std::vector<uint8_t>;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static const uint8_t kMadeUpAddress[6] = {0x02, 0x00, 0x00, 0x5e, 0x10, 0x01};
static uint8_t gNvm[kNvmMaxBytes], gRaw[4096];
static Bringup gB;

struct Tablet {
  Board b;
  Hw hw = hwFor(b);
  Options o;
  Bytes host;   // what reached the daemon
  explicit Tablet(bool dfs = false)
  {
    gB = {};
    if (dfs) {
      const uint32_t r = kGccS6Rcg;
      b.gcc[r + kRcgDfsCmd] = 1;
      b.gcc[r + kRcgDfsPerf + 0] = b.gcc[r + kRcgDfsPerf + 12] = (6u << 8) | (2u << 12) | 1u;
      b.gcc[r + kRcgDfsM + 0] = 384;
      b.gcc[r + kRcgDfsN + 0] = ~(15625u - 384u);
      b.gcc[r + kRcgDfsM + 12] = 64;
      b.gcc[r + kRcgDfsN + 12] = ~(375u - 64u);
    }
    o.level = 4;
    o.setup.address = kMadeUpAddress;
    o.setup.ibs = o.setup.deepSleep = 1;
    climb();
  }
  void climb()
  {
    CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk && gB.up && gB.setup.inBand == 1);
    gB.port.raw = gRaw;
    gB.port.rawCap = sizeof gRaw;
    gB.port.rawHave = 0;
  }
  static int flush(void *c)
  {
    Tablet &t = *static_cast<Tablet *>(c);
    t.host.insert(t.host.end(), gRaw, gRaw + gB.port.rawHave);
    gB.port.rawHave = 0;
    return kBtOk;
  }
  // The worker's turns.
  void pump(unsigned ms)
  {
    for (const uint64_t until = b.us + ms * 1000; b.us < until; hw.udelay(hw.ctx, 200)) {
      (void)portPoll(gB.port);
      flush(this);
      CHECK(portAck(gB.port) == kBtOk);
    }
  }
  int send(const Bytes &d) { return portSend(gB.port, d.data(), d.size(), 1000, flush, this); }
  int park() { return btPark(gB, hw, flush, this); }
  int resume() { return btResume(gB, hw, o, gRaw, sizeof gRaw); }
  void event(const Bytes &e) { b.chip.events.push_back({b.chip.chipBaud, e}); }
  void off() const
  {
    CHECK(!b.powered && !gB.up && !gB.parked && b.g(kGccQup2Vote) == 0 && !(b.railState & PIANO_WCN_BT));
    for (unsigned i = kPinCts; i <= kPinRx; ++i)
      CHECK(b.tlmm.at(kPins[i].gpio * kTlmmStride) == pinConfig(-1, 0, kUartDriveMa, false));
  }
};

static const Bytes kKey = {0x3e, 6, 1, 2, kIbsWakeInd, kIbsSleepInd, kIbsWakeAck, 9};   // its payload holds the in-band bytes' values
static Bytes h4(Bytes event) { event.insert(event.begin(), kH4Event); return event; }

static void awake()
{
  Tablet t;
  Sim &chip = t.b.chip;
  // The NVM has both bits, as Linux sets them, and the controller sleeps from its reset on: the set-up's later commands woke it first.
  CHECK((gB.setup.nvmInfo.hciAfter & 0x80) && (gB.setup.nvmInfo.sleepAfter & 1) && chip.inBand && chip.hostAwake && !chip.lostAsleep);
  CHECK(gB.setup.addressKept && chip.junk == 0);
  const unsigned acks = chip.acks, inds = chip.inds;
  // The controller sleeps whenever it likes. Its packet comes after WAKE_IND and our answer; the host sees the packet only.
  for (unsigned i = 0; i < 3; ++i) {
    chip.sleepNow();
    t.pump(5);
    CHECK(gB.port.chipAsleep && t.host.empty());
    t.event(kKey);
    t.pump(5);
    CHECK(t.host == h4(kKey) && !gB.port.chipAsleep && !gB.port.ackDue && chip.acks == acks + i + 1 && chip.inds == inds + i + 1);
    t.host.clear();
  }
  // The answer never goes into the middle of a packet of ours.
  const Bytes command = {kH4Command, 0x13, 0x0c, 6, 'p', 'i', 'a', 'n', 'o', 0};
  chip.answer[0x0c13] = 0;
  chip.sleepNow();
  CHECK(t.send({command.begin(), command.begin() + 6}) == kBtOk);
  t.event(kKey);
  t.pump(20);
  CHECK(gB.port.ackDue && chip.acks == acks + 3 && t.host.empty());
  CHECK(t.send({command.begin() + 6, command.end()}) == kBtOk);
  t.pump(20);
  CHECK(chip.acks >= acks + 4 && chip.config[0x0c13] == Bytes(command.begin() + 4, command.end()) && !chip.junk && !chip.lostAsleep);
  Bytes both = h4(kKey);
  const Bytes done = {4, 0x0e, 4, 1, 0x13, 0x0c, 0};
  both.insert(both.end(), done.begin(), done.end());
  CHECK(t.host == both);
}

static void sleepAndWake(bool dfs, bool idle)
{
  Tablet t(dfs);
  Sim &chip = t.b.chip;
  const size_t patch = chip.received[Sim::kPatch].size();
  const unsigned resets = chip.resets, writes = unsigned(t.b.pmicWrites.size()), rails = t.b.rails.txs;
  if (idle) chip.sleepNow();   // it slept already: it does not say so again
  t.pump(5);
  for (unsigned i = 0; i < 3; ++i) {
    const uint64_t t0 = t.b.us;
    CHECK(t.park() == kBtOk && gB.parked && !gB.up && t.b.us - t0 < 20000);
    // Power and rails stay; the clocks go; the pads as the stock system leaves them. RX is left to the controller.
    CHECK(t.b.powered && t.b.rails.allOn() && t.b.pmicWrites.size() == writes && t.b.rails.txs == rails);
    CHECK(t.b.g(kGccQup2Vote) == 0 && !t.b.sActive && !t.b.mActive);
    CHECK(t.b.tlmm[27 * kTlmmStride] == pinConfig(0, 0, 2, false) && t.b.tlmm[26 * kTlmmStride] == pinConfig(1, 0, 2, false) &&
          t.b.tlmm[25 * kTlmmStride] == pinConfig(-1, 0, 2, false) && t.b.tlmm[24 * kTlmmStride] == pinConfig(0, 0, 2, false));
    CHECK(!chip.hostAwake && chip.asleep);
    t.hw.msleep(t.hw.ctx, 5000);
    t.b.tick();
    CHECK(t.b.rxEdges == i);
    // A key: the controller's WAKE_IND is an edge of gpio27, which ends the suspend.
    t.event(kKey);
    t.b.tick();
    CHECK(t.b.rxEdges == i + 1);
    const uint64_t t1 = t.b.us;
    CHECK(t.resume() == kBtOk && gB.up && !gB.parked && t.b.us - t1 < 50000);
    CHECK(t.b.hostBaud() == 3200000 && !t.b.garbage && !t.b.unclocked && !chip.junk && !chip.lostAsleep);
    t.pump(120);   // its WAKE_IND again at the latest
    CHECK(t.host == h4(kKey));
    t.host.clear();
    CHECK(t.send({kH4Command, 0x01, 0x10, 0}) == kBtOk);
    t.pump(5);
    CHECK(t.host.size() > 7 && t.host[1] == 0x0e);
    t.host.clear();
    CHECK(chip.resets == resets && chip.received[Sim::kPatch].size() == patch);   // the same controller, nothing loaded again
  }
  safeOff(gB, t.hw, t.o);
  t.off();
}

// The worst line there is: it sleeps after each packet, so every answer of the set-up and of the stream needs a WAKE_ACK first.
static void eager()
{
  Tablet t;
  safeOff(gB, t.hw, t.o);
  t.b.chip.eager = true;
  const auto keep = t.hw.cancelled;
  t.hw.cancelled = [](void *c) { static_cast<Board *>(c)->chip.eager = true; return false; };   // the power cut forgets it
  t.climb();
  t.hw.cancelled = keep;
  CHECK(t.b.chip.acks >= 5 && !t.b.chip.junk && !t.b.chip.lostAsleep);
  for (unsigned i = 0; i < 20; ++i) t.event(kKey);
  t.pump(60);
  CHECK(t.host.size() == 20 * h4(kKey).size());
}

// Its WAKE_IND comes while the receiver is being stopped for the sleep.
static void lateWake()
{
  Tablet t;
  static bool late;
  late = true;
  const unsigned acks = t.b.chip.acks;
  t.hw.write = [](void *c, unsigned win, uint32_t off, uint32_t v, const char *what) {
    Board &b = *static_cast<Board *>(c);
    if (late && win == kWinSe && off == kSCmdCtrl) {
      late = false;
      b.chip.events.push_back({b.chip.chipBaud, kKey});
      b.tick();
    }
    b.write(win, off, v, what);
  };
  CHECK(t.park() == kBtOk && !late && t.host == h4(kKey) && t.b.chip.acks == acks + 1);
}

static void lastWords()
{
  // It has one more packet when the host goes to sleep: answered, handed up, and then it sleeps.
  Tablet t;
  t.pump(2);
  t.b.chip.sleepNow();
  t.pump(2);
  t.event(kKey);
  t.b.tick();
  CHECK(!t.b.chipTx.empty() || !t.b.rxFifo.empty());
  const int first = t.park();   // WAKE_IND is on its way: the packet follows
  if (first == kBtOk) CHECK(t.host == h4(kKey));
  else CHECK(first == kBtNoSleep && gB.up && !gB.parked);
}

static void refusals()
{
  {   // It does not go to sleep: bounded, and the caller cuts its power.
    Tablet t;
    t.b.chip.neverSleeps = true;
    const uint64_t t0 = t.b.us;
    CHECK(t.park() == kBtNoSleep && t.b.us - t0 <= 220000 && gB.up && !gB.parked);
    safeOff(gB, t.hw, t.o, PowerOff::sleep);
    t.off();
    t.climb();
  }
  {   // Inside a packet of the host's, or without the in-band sleep.
    Tablet t;
    CHECK(t.send({kH4Command, 0x13}) == kBtOk && t.park() == kBtNoSleep && gB.up);
    gB.port.txAt = {};
    gB.port.inBand = false;
    CHECK(t.park() == kBtNoSleep && gB.up);
  }
  {   // It does not answer after the sleep: about a second of tries, its power cut, and the next climb has it back.
    Tablet t;
    CHECK(t.park() == kBtOk);
    t.b.chip.mute = true;
    const uint64_t t0 = t.b.us;
    CHECK(t.resume() == kBtNoWake && t.b.us - t0 <= 1200000);
    t.off();
    t.climb();
    CHECK(t.park() == kBtOk && t.resume() == kBtOk);
  }
  {   // The GCC vote lock stays held, at the sleep and at the wake.
    Tablet t;
    t.b.gccVoteBusy = true;
    CHECK(t.park() == kBtVoteLock && !gB.parked);
    t.b.gccVoteBusy = false;
    safeOff(gB, t.hw, t.o);
    t.off();
    t.climb();
    CHECK(t.park() == kBtOk);
    t.b.gccVoteBusy = true;
    CHECK(t.resume() == kBtVoteLock && !gB.parked && !t.b.powered);
  }
  {   // A shutdown, or a daemon that closes its file, while it sleeps.
    Tablet t;
    CHECK(t.park() == kBtOk);
    safeOff(gB, t.hw, t.o, PowerOff::shutdown);
    t.off();
    CHECK(!t.b.unclocked);
  }
  {   // The next sleep while it is being woken.
    Tablet t;
    CHECK(t.park() == kBtOk);
    t.b.chip.mute = t.b.sleepPending = true;
    const uint64_t t0 = t.b.us;
    CHECK(t.resume() == kBtCancelled && t.b.us - t0 < 50000 && !gB.up);
    safeOff(gB, t.hw, t.o, PowerOff::sleep);
    t.off();
  }
}

static void withoutInBand()
{
  // A controller whose NVM did not take the bit: the climb goes on, and the driver knows.
  gB = {};
  Board b;
  const Hw hw = hwFor(b);
  Options o;
  o.level = 4;
  o.setup.address = kMadeUpAddress;
  o.setup.ibs = 0;
  CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk && !gB.setup.inBand && !gB.port.inBand);
}

// The host's scan over a sleep.
static void scans()
{
  struct Case { bool extended; uint8_t policy; bool on, stays; };
  for (const Case &c : {Case{false, 0, true, false}, Case{false, 1, true, true}, Case{false, 2, true, false}, Case{false, 3, true, true},
                        Case{true, 0, true, false}, Case{true, 1, true, true}, Case{true, 2, true, false}, Case{true, 0, false, true}}) {
    H4LeScanClamp scan;
    uint8_t out[512];
    Bytes host;
    const auto send = [&](const Bytes &d) { CHECK(scan.host(d.data(), d.size(), out, sizeof out, false, [](auto) {}) == d.size()); };
    const auto answer = [&](uint16_t op, uint8_t status) {
      const Bytes e = {4, 0x0e, 4, 1, uint8_t(op), uint8_t(op >> 8), status};
      const auto fed = scan.filterController(e.data(), e.size(), out, sizeof out);
      CHECK(fed.in == e.size());
      return fed.out;
    };
    const uint16_t params = c.extended ? 0x2041 : 0x200b, enable = c.extended ? 0x2042 : 0x200c;
    if (c.extended) send({1, 0x41, 0x20, 8, 1, c.policy, 1, 1, 48, 0, 48, 0});
    else send({1, 0x0b, 0x20, 7, 1, 48, 0, 48, 0, 1, c.policy});
    CHECK(answer(params, 0) == 7);
    const Bytes on = c.extended ? Bytes{1, 0x42, 0x20, 6, 1, 1, 0, 0, 0, 0} : Bytes{1, 0x0c, 0x20, 2, 1, 1};
    if (c.on) {
      send(on);
      CHECK(!scan.pauseScan(out, sizeof out));   // not before its answer
      CHECK(answer(enable, 0) == 7 && scan.scanning());
    }
    CHECK(scan.scanWakes() == !c.stays);
    size_t n = scan.pauseScan(out, sizeof out);
    CHECK((n != 0) == !c.stays);
    if (c.stays) {
      CHECK(!scan.resumeScan(out, sizeof out));
      continue;
    }
    Bytes off = on;
    off[4] = 0;
    CHECK(Bytes(out, out + n) == off && scan.scanWakes() && !scan.hostTxReady());
    CHECK(answer(enable, 0) == 0 && !scan.scanning() && !scan.scanWakes() && scan.scanPaused() && scan.hostTxReady());
    n = scan.resumeScan(out, sizeof out);
    CHECK(Bytes(out, out + n) == on && !scan.resumeScan(out, sizeof out));
    CHECK(answer(enable, 0) == 0 && scan.scanning() && !scan.scanPaused());
    // Refused: it is still on, so this sleep cannot keep the controller awake to it.
    CHECK(scan.pauseScan(out, sizeof out) && answer(enable, 0x0c) == 0 && scan.scanWakes() && !scan.scanPaused());
    // The host's own reset while paused ends it.
    CHECK(scan.pauseScan(out, sizeof out) && answer(enable, 0) == 0);
    send({1, 3, 12, 0});
    CHECK(answer(0x0c03, 0) == 7 && !scan.scanPaused() && !scan.resumeScan(out, sizeof out));
  }
}

static void budget()
{
  constexpr uint64_t kMin = 60000;
  WakeBudget w;
  uint64_t now = 1000;
  for (unsigned i = 0; i < WakeBudget::kWakes; ++i, now += 30000) {
    CHECK(w.allows(now));
    w.woke(now);
  }
  CHECK(!w.allows(now) && !w.allows(now + 20 * kMin));
  CHECK(w.allows(now + 30 * kMin));   // one more
  w.woke(now + 30 * kMin);
  CHECK(!w.allows(now + 31 * kMin));
  w.lit();
  CHECK(w.allows(now + 31 * kMin) && !w.used());
  // A day of a controller that wakes the tablet at each chance: five wakes and two an hour.
  WakeBudget d;
  unsigned wakes = 0;
  for (now = 0; now < 24 * 60 * kMin; now += 40000) {
    if (!d.allows(now)) continue;
    d.woke(now);
    ++wakes;
  }
  CHECK(wakes >= 50 && wakes <= 53);
  // Someone's key now and then is never refused.
  WakeBudget k;
  for (now = 0; now < 24 * 60 * kMin; now += 31 * kMin) {
    CHECK(k.allows(now));
    k.woke(now);
  }
}

int main()
{
  awake();
  for (const bool dfs : {false, true})
    for (const bool idle : {false, true}) sleepAndWake(dfs, idle);
  eager();
  lateWake();
  lastWords();
  refusals();
  withoutInBand();
  scans();
  budget();
  if (failures) {
    std::printf("bt_sleep_host: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("bt_sleep_host: all tests passed");
  return 0;
}
