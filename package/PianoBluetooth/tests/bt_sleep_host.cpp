// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the in-band sleep and of a system sleep with the controller's power on (BtSleep.h, W-639), against the whole ladder of
// BtBringup.h on the simulated board and controller of BtBoardSim.h.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoKeyboard -I../../include bt_sleep_host.cpp -o /tmp/bt_sleep_host && /tmp/bt_sleep_host
#include "BtSleep.h"
#include "BtBoardSim.h"
#include "HciH4.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pianobt;
using namespace pianobt::sim;
using Bytes = std::vector<uint8_t>;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static const uint8_t kMadeUpAddress[6] = {0x02, 0x00, 0x00, 0x5e, 0x10, 0x01};
static uint8_t gNvm[kNvmMaxBytes], gRaw[4096 + kHoldTail];
static Bringup gB;

struct Tablet {
  Board b;
  Hw hw = hwFor(b);
  Options o;
  Bytes host;   // what reached the daemon
  explicit Tablet(bool dfs = false, int ibs = 1)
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
    o.setup.ibs = ibs;
    climb();
  }
  void climb()
  {
    CHECK(bringUp(gB, hw, o, fwFor(b), gNvm, sizeof gNvm) == kBtOk && gB.up && gB.setup.inBand == o.setup.ibs);
    gB.port.raw = gRaw;
    gB.port.rawCap = sizeof gRaw - kHoldTail;
    gB.port.rawHave = 0;
  }
  static int flush(void *c)
  {
    Tablet &t = *static_cast<Tablet *>(c);
    t.host.insert(t.host.end(), gRaw, gRaw + gB.port.rawHave);
    portConsume(gB.port, gB.port.rawHave);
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
  int hold() { return btHold(gB, hw, sizeof gRaw); }
  int resume() { return btResume(gB, hw, o); }
  void event(const Bytes &e) { b.chip.events.push_back({b.chip.chipBaud, e}); }
  void off() const
  {
    CHECK(!b.powered && !gB.up && !gB.parked && b.g(kGccQup2Vote) == 0 && !(b.railState & PIANO_WCN_BT));
    for (unsigned i = kPinCts; i <= kPinRx; ++i)
      CHECK(b.tlmm.at(kPins[i].gpio * kTlmmStride) == pinConfig(-1, 0, kUartDriveMa, false));
  }
};

static const Bytes kKey = {0x3e, 6, 1, 2, kIbsWakeInd, kIbsSleepInd, kIbsWakeAck, 9};   // its payload holds the in-band bytes' values
static void operator+=(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }
static Bytes h4(Bytes event) { event.insert(event.begin(), kH4Event); return event; }

static void awake()
{
  Tablet t;
  Sim &chip = t.b.chip;
  // The NVM has the in-band sleep where this chip reads it (the older chips' bit stays as the file has it), and the controller sleeps from its reset on: the set-up's later commands woke it first.
  CHECK(gB.setup.nvmInfo.hci0 == 0x15 && (gB.setup.nvmInfo.sleepAfter & 1) && chip.inBand && chip.hostAwake && !chip.lostAsleep);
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
  {   // It does not go to sleep: bounded. The caller may still cut its power.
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

// A controller that stays awake keeps its power too, held by flow control. Nothing of either stream is lost or changed.
static void held(int ibs, unsigned lag)
{
  Tablet t(false, ibs);
  Sim &chip = t.b.chip;
  chip.neverSleeps = true;
  t.b.rfrLag = lag;
  chip.answer[0x0c13] = 0;
  const unsigned resets = chip.resets, writes = unsigned(t.b.pmicWrites.size()), rails = t.b.rails.txs, wakes = chip.wakeInds;
  const Bytes command = {kH4Command, 0x13, 0x0c, 6, 'p', 'i', 'a', 'n', 'o', 0}, done = {4, 0x0e, 4, 1, 0x13, 0x0c, 0};
  Bytes want;
  for (unsigned i = 0; i < 4; ++i) {
    const bool inside = i & 1;   // the sleep comes inside a packet of ours and of its
    if (inside) CHECK(t.send({command.begin(), command.begin() + 6}) == kBtOk);
    else CHECK(t.park() == kBtNoSleep && gB.port.hostAsleep == (ibs == 1));
    for (unsigned k = 0; k < 3; ++k, want += h4(kKey)) t.event(kKey);
    t.b.tick();
    if (inside) (void)portPoll(gB.port);
    const uint64_t t0 = t.b.us;
    CHECK(t.hold() == kBtOk && gB.parked && !gB.up && t.b.us - t0 < 6000 && t.hold() == kBtArgument);
    CHECK(t.b.powered && t.b.rails.allOn() && t.b.pmicWrites.size() == writes && t.b.rails.txs == rails);
    CHECK(t.b.g(kGccQup2Vote) == 0 && !t.b.sActive && !t.b.mActive);
    // RTS high: it may not send. TX idle. The other two are the controller's.
    CHECK(t.b.tlmm[27 * kTlmmStride] == pinConfig(0, 0, 2, false) && t.b.tlmm[26 * kTlmmStride] == pinConfig(1, 0, 2, false) &&
          t.b.tlmm[25 * kTlmmStride] == pinConfig(1, 0, 2, false) && t.b.tlmm[24 * kTlmmStride] == pinConfig(0, 0, 2, false));
    for (unsigned k = 0; k < 3; ++k, want += h4(kKey)) t.event(kKey);   // during the sleep
    t.b.se.erase(kUartManualRfr);                                     // and its registers do not survive
    t.b.se.erase(kUartRxTransCfg);
    t.hw.msleep(t.hw.ctx, 5000);
    t.b.tick();
    CHECK(!t.b.rxEdges && t.b.rxFifo.empty());
    const uint64_t t1 = t.b.us;
    CHECK(t.resume() == kBtOk && gB.up && !gB.parked && !gB.port.hostAsleep && t.b.us - t1 < 50000);
    CHECK(t.b.hostBaud() == 3200000 && !t.b.garbage && !t.b.unclocked && !chip.junk && !chip.lostAsleep);
    CHECK(t.send(inside ? Bytes(command.begin() + 6, command.end()) : command) == kBtOk);
    t.pump(20);
    want += done;
    CHECK(t.host == want);
    CHECK(chip.resets == resets && chip.config[0x0c13] == Bytes(command.begin() + 4, command.end()));
  }
  CHECK(chip.wakeInds == wakes + (ibs == 1 ? 2 : 0));   // WAKE_IND only where SLEEP_IND went before
}

// A linked headset: packets come during the whole sleep and at each step of the UART's way back. The daemon's strict decoder sees none
// missing and no byte more, at each of two sleeps, whichever way the controller slept.
static Board *gStepBoard;
static std::set<int> gSteps;
static void heldEverywhere(bool inBand)
{
  Tablet t;
  t.b.chip.neverSleeps = !inBand;
  gStepBoard = &t.b;
  gSteps.clear();
  t.hw.step = [](void *, int step, const char *) {
    gSteps.insert(step);
    gStepBoard->chip.events.push_back({gStepBoard->chip.chipBaud, kKey});
    gStepBoard->tick();
  };
  H4ControllerRx rx;
  Bytes want;
  const unsigned resets = t.b.chip.resets, lost = t.b.lostEvents;
  for (unsigned i = 0; i < 2; ++i) {
    if (inBand) CHECK(t.park() == kBtOk);
    else CHECK(t.park() == kBtNoSleep && t.hold() == kBtOk);
    for (unsigned s = 0; s < 350; ++s) {
      if (s % 10 == 0) {
        t.event(kKey);
        want += h4(kKey);
      }
      t.hw.msleep(t.hw.ctx, 1000);
    }
    CHECK(t.resume() == kBtOk && !gB.port.hostAsleep);
    CHECK((gSteps == std::set<int>{kStepClocks, kStepSeCheck, kStepSource, kStepSeInit, kStepPins}));
    for (size_t s = 0; s < gSteps.size(); ++s) want += h4(kKey);
    t.pump(250);   // asleep in band, it asks again only after 100 ms
    CHECK(t.host == want && t.b.chip.resets == resets && t.b.lostEvents == lost && !t.b.garbage && !t.b.breaks);
    rx.reset();
    CHECK(rx.inspect(t.host.data(), t.host.size()) == t.host.size() && rx.fault() == H4ControllerRx::Fault::none);
  }
}

static void heldBurst()
{
  // It has ten milliseconds of packets to send when it is held: it stops at the line, and the rest comes after the sleep.
  Tablet t;
  t.b.chip.neverSleeps = true;
  t.b.rfrLag = 16;
  Bytes want;
  for (unsigned i = 0; i < 300; ++i, want += h4(kKey)) t.event(kKey);
  const uint64_t t0 = t.b.us;
  CHECK(t.hold() == kBtOk && t.b.us - t0 < 1000 && gB.port.rawHave < 200);
  t.hw.msleep(t.hw.ctx, 100);
  CHECK(t.resume() == kBtOk);
  t.pump(50);
  CHECK(t.host == want && !t.b.garbage);
}

static void heldFull()
{
  // The daemon reads nothing: the stream's buffer is full, and the FIFO's last bytes still find room, at each of two sleeps.
  Tablet t;
  t.b.chip.neverSleeps = true;
  Port &p = gB.port;
  const size_t cap = p.rawCap;
  std::memset(gRaw, 0x55, sizeof gRaw);
  p.rawHave = cap;
  for (unsigned i = 0; i < 20; ++i) t.event(kKey);
  (void)portPoll(p);
  CHECK(p.rawHave == cap && t.b.rxFifo.size() > 40);
  size_t have = 0;
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(t.hold() == kBtOk && t.b.rxFifo.empty() && p.rawCap == cap && p.rawHave > cap + 40 && (!i || p.rawHave == have));
    have = p.rawHave;
    CHECK(t.resume() == kBtOk && !t.b.rfrReady() && p.rawHave == have);
    t.b.tick();
    CHECK(t.b.rxFifo.empty());
  }
  // Taken again: RFR is ready once there is room, and the stream goes on without a gap.
  std::memmove(gRaw, gRaw + cap - 1, have - cap + 1);
  portConsume(p, cap - 1);
  CHECK(!t.b.se[kUartManualRfr]);
  Bytes want = {0x55};
  for (unsigned i = 0; i < 20; ++i) want += h4(kKey);
  t.pump(20);
  CHECK(t.host == want);
  // Only the last byte over the limit opens it.
  p.rawHave = cap + 2;
  t.b.se[kUartManualRfr] = kRfrManual | kRfrNotReady;
  portConsume(p, 1);
  CHECK(!t.b.rfrReady());
  portConsume(p, 1);
  CHECK(t.b.rfrReady());
}

static void heldFaults()
{
  const auto held = [](Tablet &t) {
    t.b.chip.neverSleeps = true;
    CHECK(t.park() == kBtNoSleep && t.hold() == kBtOk);
  };
  {   // It does not answer after the sleep: its power is cut, and the next climb has it back.
    Tablet t;
    held(t);
    t.b.chip.mute = true;
    CHECK(t.resume() == kBtNoWake);
    t.off();
    t.climb();
  }
  for (const int ibs : {1, 0}) {   // No SLEEP_IND went, as its stream was not at rest: it is asked all the same, where it can be.
    Tablet t(false, ibs);
    t.b.chip.neverSleeps = true;
    CHECK(t.hold() == kBtOk && !gB.port.hostAsleep);
    t.b.chip.mute = true;
    CHECK(t.resume() == (ibs ? kBtNoWake : kBtOk) && gB.up == !ibs && t.b.powered == !ibs);
    if (ibs) {
      t.off();
      t.climb();
    }
  }
  {   // The UART does not come back.
    Tablet t;
    held(t);
    t.b.stuckBranch = true;
    CHECK(t.resume() == kBtBranch && !gB.parked && !t.b.powered);
  }
  {   // A shutdown, or a daemon that closes its file, while it is held.
    Tablet t;
    held(t);
    safeOff(gB, t.hw, t.o, PowerOff::shutdown);
    t.off();
    CHECK(!t.b.unclocked && !gB.port.hostAsleep);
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

// machdep.piano_bt_park_test and the line of each park: every kind of controller reads differently, and none loses its power.
static void parkTest()
{
  ParkWay way = ParkWay::cut;
  const auto test = [&way](Tablet &t, uint32_t &back) {
    return btParkTest(gB, t.hw, t.o, sizeof gRaw, Tablet::flush, &t, way, back);
  };
  const auto line = [&way](bool isTest, const char *result, uint32_t back) {
    ParkHost h;
    for (uint16_t op : {0x0c1a, 0x200c, 0x2042, 0x2005, 0x0c03}) hostCommand(h, op, 1000);
    h.scan = "paused";
    static char out[320];
    CHECK(formatPark(out, sizeof out, 7, isTest, way, result, gB.port, h, 5000, back) < 300);
    return std::string(out);
  };
  const auto works = [](Tablet &t) {   // the same controller goes on, both ways
    t.host.clear();
    CHECK(t.send({kH4Command, 0x01, 0x10, 0}) == kBtOk);
    t.pump(5);
    CHECK(t.host.size() > 7 && t.host[1] == 0x0e && t.b.powered && gB.up && !gB.parked && !t.b.chip.lostAsleep && !t.b.chip.junk);
  };
  uint32_t back = 0;
  {   // It sleeps: down and up, ten times.
    Tablet t;
    const unsigned resets = t.b.chip.resets;
    for (unsigned i = 0; i < 10; ++i) {
      const uint64_t t0 = t.b.us;
      CHECK(test(t, back) == kBtOk && way == ParkWay::inBand && t.b.us - t0 < 300000 && back < 50);
      const ParkTrace &p = gB.port.park;
      CHECK(p.sent && p.slept && p.sleepMs < 5 && p.sleeps == 1 && !p.wakes && !p.acks && p.bytes == 1 && p.first[0] == kIbsSleepInd);
      works(t);
    }
    CHECK(t.b.chip.resets == resets);
    CHECK(line(true, "asleep and back", 3) ==
          "n=7 test way=in-band result=\"asleep and back\" slept-at-ms=0 waited-ms=0 rx=1:fe000000 after-w/s/a=0/1/0 setup-w/s/a=11/10/11 "
          "host=0c03,2005,2042,200c:4ms scan=paused adv=0 links=0 back-ms=3");
  }
  {   // It sleeps late: this says when. A system sleep would have given up.
    Tablet t;
    t.b.chip.lateMs = 600;
    CHECK(test(t, back) == kBtOk && gB.port.park.slept && gB.port.park.sleepMs >= 595 && gB.port.park.sleepMs <= 610);
    works(t);
    CHECK(t.park() == kBtNoSleep && !gB.port.park.slept && gB.port.park.waitedMs >= 199 && gB.port.park.waitedMs <= 202);
  }
  {   // It never does, and its packets come without WAKE_IND: held, powered, and the line has the kind of what came.
    Tablet t;
    t.b.chip.neverSleeps = true;
    for (unsigned i = 0; i < 3; ++i) {
      t.host.clear();
      t.event(kKey);
      const uint64_t t0 = t.b.us;
      CHECK(test(t, back) == kBtOk && way == ParkWay::held && t.b.us - t0 >= 2100000 && t.b.us - t0 < 2200000 && back < 50);
      const ParkTrace &p = gB.port.park;
      CHECK(p.sent && !p.slept && !p.wakes && !p.sleeps && !p.acks && p.bytes == h4(kKey).size() && p.first[0] == kH4Event && p.first[1] == 0x3e);
      CHECK(t.host == h4(kKey));
      works(t);
    }
    const std::string l = line(true, "no sleep", 1);
    CHECK(l.find("test way=parked ") != std::string::npos && l.find("slept-at-ms=never waited-ms=2000 rx=9:043e0601 after-w/s/a=0/0/0 setup-w/s/a=1/0/4 ") != std::string::npos);
  }
  {   // It slept before it was asked.
    Tablet t;
    t.b.chip.sleepNow();
    t.pump(5);
    CHECK(test(t, back) == kBtOk && gB.port.park.slept && !gB.port.park.bytes);
    works(t);
  }
  {   // Inside a packet of the host's no in-band byte is sent, before or after: it is held at once.
    Tablet t;
    const unsigned wakes = t.b.chip.wakeInds;
    CHECK(t.send({kH4Command, 0x13}) == kBtOk && test(t, back) == kBtOk && way == ParkWay::held);
    CHECK(!gB.port.park.sent && t.b.chip.wakeInds == wakes && gB.up && gB.port.inBand);
  }
  {   // Dead after it: the caller's fault path, in bounded time.
    Tablet t;
    t.b.chip.mute = true;
    const uint64_t t0 = t.b.us;
    CHECK(test(t, back) == kBtNoWake && way == ParkWay::cut && t.b.us - t0 < 3400000 && back >= 900);
    t.off();
  }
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
  for (const int ibs : {1, 0})
    for (const unsigned lag : {0u, 16u}) held(ibs, lag);
  for (const bool inBand : {false, true}) heldEverywhere(inBand);
  heldBurst();
  heldFull();
  heldFaults();
  withoutInBand();
  parkTest();
  scans();
  budget();
  if (failures) {
    std::printf("bt_sleep_host: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("bt_sleep_host: all tests passed");
  return 0;
}
