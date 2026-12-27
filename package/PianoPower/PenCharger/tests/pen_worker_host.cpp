// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The pen from its Hall sensor to its rail with the code that ships at every step but the IOKit shell: the state machine over a
// wire-level SC96231, the C calls of PenPower.cpp, PianoPower's own serviceMca, pumpCharger and servicePen (cut from
// PianoPower.cpp by tests/portcharge_source.py), PianoMca.c, and the gate's writes over Gauge.h's bus on a wire-level SC8541.
// The charger firmware is portcharge_host.cpp's model. Both threads run only when their own wake-ups and deadlines say so.
#define PORTCHARGE_PEN 1
#define main portcharge_main
#include "../../tests/portcharge_host.cpp"
#undef main
#include "PenModel.h"
#include "../PenChargerSession.h"

static IOLock *IOLockAlloc() {return new IOLock;}
static void IODelay(unsigned) {}
#define IOLog(...) ((void)0)
#include "../PenPower.cpp"

// ---- the SC8541 on pack A's bus, as servicePen reaches it
namespace {
using pianopen::test::Chip;
using pianopen::test::WireSlave;
using Log = std::vector<std::string>;
Log gLog;
struct TestPin {struct {uintptr_t va = 1;} page;};
struct GaugeBus {TestPin sda, scl;};
GaugeBus gBuses[1];
bool gTaken, gUntaken;
WireSlave *gPump;
[[maybe_unused]] void takePin(TestPin &) {gTaken = true;}
[[maybe_unused]] void givePin(TestPin &) {gTaken = false;}
[[maybe_unused]] void busSda(void *, bool r) {gUntaken |= !gTaken; gPump->sda(r);}
[[maybe_unused]] void busScl(void *, bool r) {gUntaken |= !gTaken; gPump->scl(r);}
[[maybe_unused]] bool busReadSda(void *) {return gPump->sdaLine();}
[[maybe_unused]] bool busReadScl(void *) {return gPump->sclLine();}
[[maybe_unused]] void busDelay(void *, unsigned) {}
}  // namespace
#include "portcharge_pen.inc"
#ifndef PORTCHARGE_HAS_PEN
void PianoPower::servicePen(uint64_t) {}   // a worker from before the pen: it never looks
#endif

namespace {
using namespace pianopen;
constexpr uint64_t kPen = 0x123456789abcull;   // synthetic

struct PenBench : Bench {
  Chip chip{&gLog};
  WireSlave pump{PIANO_CP_ADDRESS, 1};
  bool hall[kHalls] = {};
  Session s;
  bool woken = true, event = false;
  uint32_t delay = 0;
  uint64_t delayFrom = 0;
  unsigned penSteps = 0;
  std::function<bool(uint32_t, uint32_t)> mute;                   // this write gets no answer
  std::function<bool(uint32_t, uint32_t)> fail;                   // the firmware refuses this write
  bool blind = false;                                             // VBUS cannot be read
  bool boost = false;
  unsigned mv = 0;

  PenBench() : s({this,
      [](void *c, uint16_t r, uint8_t *d, unsigned n) {return readRegs(static_cast<PenBench *>(c)->chip.i2c, kI2cAddress, r, d, n);},
      [](void *c, uint16_t r, const uint8_t *d, unsigned n) {return writeRegs(static_cast<PenBench *>(c)->chip.i2c, kI2cAddress, r, d, n);},
      [](void *c, bool high) {static_cast<PenBench *>(c)->chip.setEnable(high);},
      [](void *c) {return hallDocked(static_cast<PenBench *>(c)->hall, false, false);},
      [](void *c) {auto *b = static_cast<PenBench *>(c); b->chip.latched = false; b->chip.armed = true;},
      [](void *c) {static_cast<PenBench *>(c)->chip.armed = false;},
      [](void *c, bool on) {
        CHECK(on || !static_cast<PenBench *>(c)->chip.enable);      // the coil ends before its rail is given up
        return piano_power_pen_supply_request(on);
      }})
  {
    pianopen::penLink = {};
    pianopen::supply = {};
    gLog.clear();
    gTaken = gUntaken = false;
    gPump = &pump;
    pump.regs[PIANO_CP_REG_CTRL2] = 0;
    pump.regs[0x40] = 0x13;
    pump.wrote = [](uint16_t reg, uint8_t v) {
      char line[32];
      std::snprintf(line, sizeof line, reg == 0x40 ? "gate %02x" : "pump %02x!", v);
      gLog.push_back(line);
    };
    gFw.value[PIANO_MCA_BUS_VOLTAGE] = 0;
    gFw.refuse = [this](const uint8_t *q) {
      if (get32(q) == PIANO_MCA_OWNER && get32(q + 8) == PIANO_MCA_OP_WRITE) firmware(get32(q + 12), get32(q + 20));
      return false;
    };
    piano_power_pen_attach([](void *c) {static_cast<PenBench *>(c)->woken = true;}, this);
    penPowerStart(p.fMca, &p);
  }
  void firmware(uint32_t property, uint32_t v)
  {
    if (property != PIANO_MCA_PEN_BOOST && property != PIANO_MCA_PEN_VOLTAGE) return;
    if (fail && fail(property, v)) return;
    if (property == PIANO_MCA_PEN_VOLTAGE) mv = v & 0xffff;
    else boost = v == PIANO_MCA_PEN_ON;
    chip.setRail(boost ? mv : 0);
    gLog.push_back(property == PIANO_MCA_PEN_VOLTAGE ? std::to_string(mv) + " mV" : boost ? "boost on" : "boost off");
  }
  // The model answers every write with success: turn the chosen ones into refusals or silence.
  void answers(size_t from)
  {
    for (size_t i = from; i < gFw.replies.size(); ++i) {
      auto &d = gFw.replies[i].data;
      if (d.size() != PIANO_MCA_RESPONSE_BYTES || get32(d.data()) != PIANO_MCA_OWNER) continue;
      if (blind && get32(&d[12]) == PIANO_MCA_BUS_VOLTAGE) put32(&d[16], 5);
      if (get32(&d[8]) != PIANO_MCA_OP_WRITE) continue;
      const uint32_t property = get32(&d[12]), v = lastWrite(property);
      if (fail && fail(property, v)) put32(&d[16], 5);
      else if (mute && mute(property, v)) gFw.replies.erase(gFw.replies.begin() + long(i--));
    }
  }
  static uint32_t lastWrite(uint32_t property)
  {
    for (size_t i = gFw.sent.size(); i--;)
      if (get32(gFw.sent[i].data.data()) == PIANO_MCA_OWNER && get32(&gFw.sent[i].data[8]) == PIANO_MCA_OP_WRITE &&
          get32(&gFw.sent[i].data[12]) == property) return get32(&gFw.sent[i].data[20]);
    return 0;
  }
  void penThread()
  {
    const bool irq = chip.armed && chip.latched;
    if (irq) chip.latched = false;
    if (!irq && !event && !woken && (delay == Session::kIdle || gNow < delayFrom + delay)) return;
    const bool e = irq || event;
    event = woken = false;
    SupplyState state;
    piano_power_pen_supply_state(&state);
    delay = s.step(gNow, state, e);
    delayFrom = gNow;
    ++penSteps;
  }
  void run(uint64_t ms)
  {
    for (const uint64_t end = gNow + ms; gNow < end; ++gNow) {
      for (size_t i = 0; i < gFw.replies.size();) {
        if (gFw.replies[i].at > gNow) {++i; continue;}
        const auto m = gFw.replies[i].data;
        gFw.replies.erase(gFw.replies.begin() + long(i));
        deliver(m);
      }
      const uint64_t due = penPowerDue(p.fWasUp);                 // run()'s own two lines for the pen
      if (p.fRingCount || p.fLinkChanged || gNow >= next || (due && gNow >= due) || penPowerAsked()) {
        const size_t had = gFw.replies.size();
        pass();
        answers(had);
      }
      penThread();
    }
  }
  void dock(bool on) {hall[kHallN3] = on; event = true;}
  void vbus(uint32_t uv)
  {
    gFw.value[PIANO_MCA_BUS_VOLTAGE] = uv;
    std::vector<uint8_t> m(32);
    put32(m.data(), PIANO_MCA_OWNER); put32(&m[4], PIANO_MCA_TYPE_NOTIFY);
    deliver(m);                                                   // the firmware's "changed": VBUS is read first
  }
  void charging()
  {
    run(2000);
    dock(true);
    run(1000);
    chip.pen(kPen, 40);
    chip.raise(kIrqRxDetected | kIrqBleConnect | kIrqSoc);
    run(100);
  }
};
const Log kUp = {"gate 53", "5000 mV", "boost on", "5500 mV", "6000 mV", "6500 mV", "enable 1", "tx on"};
const Log kRest = {"5200 mV", "boost off", "gate 13"};
std::string join(const Log &l) {std::string t; for (const auto &x : l) t += (t.empty() ? "" : ", ") + x; return t;}
bool same(const Log &want)
{
  if (gLog == want) return true;
  std::printf("  got  %s\n  want %s\n", join(gLog).c_str(), join(want).c_str());
  return false;
}
Log operator+(Log a, const Log &b) {a.insert(a.end(), b.begin(), b.end()); return a;}

void attach()
{
  PenBench b;
  b.run(2000);
  CHECK(same({}));                                                // the rail is down while the dock is empty
  const uint64_t start = gNow;
  b.dock(true);
  while (!b.chip.transmitting && gNow < start + 3000) b.run(1);
  std::printf("  seated to transmitting: %llu ms with a 60 ms write answer\n", (unsigned long long)(gNow - start));
  CHECK(same(kUp) && b.chip.railMv == 6500 && !gUntaken);
  b.chip.pen(kPen, 40);
  b.chip.raise(kIrqBleConnect | kIrqSoc);
  b.run(100);
  CHECK(b.s.status().attached && b.s.status().bleMac == kPen && b.s.status().penSoc == 40);
  const unsigned pen = b.penSteps, worker = b.passes;
  const size_t sent = gFw.sent.size();
  b.run(600000);
  const size_t chargingSent = gFw.sent.size();
  CHECK(b.chip.transmitting && b.penSteps == pen);
  PenBench idle;                                                  // the same ten minutes with an empty dock
  idle.run(3100);
  const unsigned idleWorker = idle.passes;
  const size_t idleSent = gFw.sent.size();
  idle.run(600000);
  std::printf("  ten minutes: charging %u worker passes, %zu codec requests, %u pen thread passes; empty dock %u, %zu\n",
              b.passes - worker, chargingSent - sent, b.penSteps - pen, idle.passes - idleWorker, gFw.sent.size() - idleSent);
}

// Every pause of the way up, by the clock of the firmware's writes.
void timing()
{
  PenBench b;
  b.run(2000);
  std::map<std::string, uint64_t> at;
  b.dock(true);
  for (unsigned i = 0; i < 1000; ++i) {
    const size_t n = gLog.size();
    b.run(1);
    for (size_t k = n; k < gLog.size(); ++k) at[gLog[k]] = gNow;
  }
  CHECK(at.count("tx on"));
  constexpr uint64_t kAnswer = 60;                                // the model's; every pause counts from the write's answer
  CHECK(at["5000 mV"] - at["gate 53"] >= 100 && at["boost on"] - at["5000 mV"] >= kAnswer);
  CHECK(at["5500 mV"] - at["boost on"] >= kAnswer + 20 && at["6000 mV"] - at["5500 mV"] >= kAnswer + 20 &&
        at["6500 mV"] - at["6000 mV"] >= kAnswer + 20);
  CHECK(at["tx on"] - at["enable 1"] >= 40);
  gLog.clear();
  b.dock(false);
  for (unsigned i = 0; i < 500; ++i) {
    const size_t n = gLog.size();
    b.run(1);
    for (size_t k = n; k < gLog.size(); ++k) at[gLog[k]] = gNow;
  }
  CHECK(at["boost off"] - at["5200 mV"] >= kAnswer + 10);
}

void removal()
{
  PenBench b;
  b.charging();
  gLog.clear();
  b.dock(false);
  b.run(1000);
  CHECK(same(Log{"tx off", "enable 0"} + kRest) && !penPowerDirty() && !b.s.status().attached);
}

void thermal()
{
  PenBench b;
  b.charging();
  gLog.clear();
  b.chip.raise(kIrqEpt);
  b.run(1000);
  CHECK(same(Log{"tx off", "enable 0"} + kRest) && b.s.status().stopReason == StopReason::Protection);
  gLog.clear();
  b.run(60000);
  CHECK(same({}));                                                // held off while the pen stays
}

void wired()
{
  PenBench b;
  b.charging();
  gLog.clear();
  b.vbus(5000000);
  b.run(1000);
  CHECK(!b.chip.transmitting && !b.chip.enable && !b.chip.railMv && !penPowerDirty() && b.pump.regs[0x40] == 0x13);
  CHECK(!gLog.empty() && gLog.back() == "gate 13");
  gLog.clear();
  b.run(60000);
  CHECK(same({}) && b.s.status().phase == Phase::WaitReady);      // the cable has the port
  b.vbus(0);
  b.run(1500);
  CHECK(same(kUp));                                               // and gives it back without a new seat
  // A source without the firmware's notification: the rail's own reading every two seconds finds it, not the codec's five.
  PenBench c;
  c.charging();
  c.run(20000);
  for (const uint64_t due = c.p.fCycleDue; c.p.fCycleDue == due;) c.run(1);
  c.run(1000);                                                    // the codec has read VBUS and does again in four seconds
  gFw.value[PIANO_MCA_BUS_VOLTAGE] = 5000000;
  c.run(kPollMs + 500);
  CHECK(!c.chip.railMv && !penPowerDirty() && !c.chip.enable);
  c.run(20000);
  CHECK(!c.chip.railMv && c.s.status().phase == Phase::WaitReady);
}

// A VBUS the firmware cannot tell counts as a source: the rail goes, and comes back with the reading.
void blindVbus()
{
  PenBench b;
  b.charging();
  for (const uint64_t due = b.p.fCycleDue; b.p.fCycleDue == due;) b.run(1);
  b.run(1000);                                                    // the rail's own reading comes first
  b.blind = true;
  b.run(kPollMs + 500);
  b.blind = false;
  CHECK(!b.chip.railMv && !penPowerDirty() && !b.chip.enable);
  b.run(6000);
  CHECK(b.chip.railMv == 6500 && b.chip.transmitting);
}

// VBUS came after the codec's last reading: the sequence's own reading refuses, nothing is switched.
void race()
{
  PenBench b;
  b.run(2000);
  b.p.fCycleDue = gNow + 5000;
  gFw.value[PIANO_MCA_BUS_VOLTAGE] = 9000000;
  b.dock(true);
  b.run(1000);
  CHECK(same({}) && b.s.status().phase == Phase::WaitReady && !b.s.status().supplyErrors);
}

void lostFirmware()
{
  PenBench b;
  b.charging();
  gLog.clear();
  gPdUp = false;                                                  // charger_pd goes, and the pen boost's state with it
  b.p.fLinkChanged = 1;
  b.chip.setRail(0);
  b.run(3000);
  CHECK(!b.chip.enable && !b.chip.transmitting && penPowerDirty());   // the gate is still ours: nothing else may use the port
  bool settled = true, forward = false;
  b.p.sourceSettleView(settled, forward);
  CHECK(!settled);
  gPdUp = true; ++gPdUps;
  b.p.fLinkChanged = 1;
  gLog.clear();
  b.run(3000);
  CHECK(same(kRest + kUp));                                       // settled first, then up again by itself
}

void failedClimb()
{
  PenBench b;
  b.fail = [](uint32_t property, uint32_t v) {return property == PIANO_MCA_PEN_VOLTAGE && v == PIANO_MCA_PEN_MV(6000);};
  b.run(2000);
  b.dock(true);
  b.run(1500);
  CHECK(same(Log{"gate 53", "5000 mV", "boost on", "5500 mV"} + kRest));
  CHECK(b.s.status().stopReason == StopReason::Supply && b.s.status().supplyErrors == 1 && !b.chip.enable && !penPowerDirty());
}

void stuckOff()
{
  PenBench b;
  b.charging();
  unsigned lost = 0;
  b.mute = [&lost](uint32_t property, uint32_t v) {return property == PIANO_MCA_PEN_BOOST && v == PIANO_MCA_PEN_OFF && lost++ < 1;};
  gLog.clear();
  b.dock(false);
  b.run(1500);
  CHECK(penPowerDirty() && b.pump.regs[0x40] == 0x53 && !b.chip.enable);   // unconfirmed: the gate stays shut
  bool settled = true, forward = false;
  b.p.sourceSettleView(settled, forward);
  CHECK(!settled && b.p.portHeld());
  b.run(3000);
  CHECK(!penPowerDirty() && b.pump.regs[0x40] == 0x13);
}

void isolateFails()
{
  PenBench b;
  b.run(2000);
  b.pump.powered = [] {return false;};
  b.dock(true);
  b.run(1000);
  CHECK(!b.chip.railMv && !b.boost && !penPowerDirty() && b.s.status().stopReason == StopReason::Supply);
  PenBench c;                                                     // the pump switches: its gate is not ours to shut
  c.run(2000);
  c.pump.regs[PIANO_CP_REG_CTRL2] = PIANO_CP_CHG_EN;
  c.dock(true);
  c.run(1000);
  CHECK(same({}) && c.s.status().stopReason == StopReason::Supply);
}

// The pump was given up under a cable (the driver's bus errors latch the real session), then the cable went. Only another attach
// clears that latch, and the pen charges between the two: whether the pump switches is the chip's CHG_EN, which the gate reads.
void latchedPump()
{
  for (const bool switching : {false, true}) {
    PenBench b;
    b.run(2000);
    Sc8541 pump({nullptr, [](void *) {return gNow;}});
    const I2cIo io = {&gBuses[0], busSda, busScl, busReadSda, busReadScl, busDelay};
    I2cBus bus(io);
    b.pump.regs[PIANO_CP_REG_DEVICE] = PIANO_CP_DEVICE_ID;
    takePin(gBuses[0].scl);
    CHECK(pump.probe(bus));
    b.pump.powered = [] {return false;};
    for (unsigned i = 0; i < PIANO_CP_MAX_BUS_ERRORS; ++i) pump.pollSwitching(bus);
    b.pump.powered = [] {return true;};
    givePin(gBuses[0].scl);
    CHECK(pump.lost() && !pump.switching() && !pump.stopPending());
    CpSession session;
    piano_cp_init(&session.st);
    session.sys.now_ms = gNow;
    session.sys.awake = session.sys.attached = session.sys.physical_sink = 1;
    session.sys.attach_seq = 1;
    pump.fill(&session.drv);
    piano_cp_decide(&session.sys, &session.drv, &session.st, &session.plan);
    session.sys.attached = session.sys.physical_sink = 0;         // unplugged: no new attach
    session.sys.now_ms += 1000;
    piano_cp_decide(&session.sys, &session.drv, &session.st, &session.plan);
    CHECK(session.st.state == PIANO_CPS_LATCHED);
    gCpHook = &pump;
    gCpSess = &session;
    if (switching) b.pump.regs[PIANO_CP_REG_CTRL2] = PIANO_CP_CHG_EN;
    b.dock(true);
    b.run(1500);
    CHECK(same(switching ? Log{} : kUp));
    gCpSess = nullptr;
    gCpHook = nullptr;
  }
}

void policyWaits()
{
  PenBench b;
  b.charging();
  piano_mca_refresh(&b.p.fMca);
  b.run(1500);
  gFw.sent.clear();
  CHECK(piano_mca_queue(&b.p.fMca, PIANO_MCA_ICL, 1500, 4) == 0);
  b.run(3000);
  CHECK(writes(PIANO_MCA_ICL).empty());                           // no charging write into a shut gate
  const unsigned decisions = b.p.decisions;
  b.dock(false);
  b.run(1000);
  CHECK(!b.p.portHeld() && b.p.decisions > decisions);
  CHECK(piano_mca_queue(&b.p.fMca, PIANO_MCA_ICL, 1500, 4) == 0);
  b.run(3000);
  CHECK(writes(PIANO_MCA_ICL) == std::vector<uint32_t>{1500});
}

void sleepAndShutdown()
{
  PenBench b;
  b.charging();
  gLog.clear();
  SupplyState st;
  piano_power_pen_supply_state(&st);
  b.s.beginSuspend(st);
  CHECK(!b.s.sleepAckReady() && !b.chip.enable);
  const uint64_t start = gNow;
  while (!b.s.sleepAckReady() && gNow < start + 5000) b.run(1);
  std::printf("  sleep notification to rail down: %llu ms\n", (unsigned long long)(gNow - start));
  CHECK(same(Log{"tx off", "enable 0"} + kRest) && !penPowerDirty() && gNow - start < 3000);
  b.p.fHandover.request(true);
  gLog.clear();
  b.run(5000);
  b.p.fHandover.request(false);
  b.s.resume();
  b.woken = true;
  b.run(1500);
  CHECK(same(kUp));
  // Shutdown: no notification reaches the pen driver, the worker takes the rail itself.
  b.p.fShutdownAsk = 1;
  b.run(1000);
  CHECK(!b.chip.railMv && !penPowerDirty() && !b.chip.enable);
}

void loan()
{
  PenBench b;
  b.charging();
  gLog.clear();
  gSourcePower.outstanding = true;                                // PianoUsbHost asks for the port
  b.run(1500);
  CHECK(!b.chip.railMv && !penPowerDirty() && !b.chip.enable && b.s.status().phase == Phase::WaitReady);
  bool settled = false, forward = false;
  b.p.sourceSettleView(settled, forward);
  CHECK(settled);
}

void channelRules()
{
  PenBench b;
  b.run(2000);
  PianoMca &m = b.p.fMca;
  for (const uint32_t v : {0u, 1u, 0x20102u, 0x1ffffu, 0x20000u}) CHECK(!piano_mca_pen_allowed(1, PIANO_MCA_PEN_BOOST, v));
  for (const uint32_t v : {4999u, 5001u, 6501u, 7000u, 10000u}) CHECK(!piano_mca_pen_allowed(1, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(v)));
  CHECK(!piano_mca_pen_allowed(1, PIANO_MCA_PEN_VOLTAGE, 6500));  // without bit 16
  for (const uint32_t p : {PIANO_MCA_ICL, PIANO_MCA_FCC, PIANO_MCA_BUS_VOLTAGE, 0x21002u}) CHECK(!piano_mca_pen_allowed(1, p, 0));
  CHECK(!piano_mca_pen_allowed(0, PIANO_MCA_PEN_BOOST, 0));
  CHECK(piano_mca_pen_request(&m, 1, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(7000)) == -1);
  int32_t rc = 0;
  uint32_t v = 0;
  piano_mca_link(&m, 0);                                          // the link goes under a request: it is answered
  CHECK(piano_mca_pen_request(&m, 0, PIANO_MCA_BUS_VOLTAGE, 0) == 0);
  piano_mca_link(&m, 1);
  CHECK(piano_mca_pen_take(&m, &rc, &v) == 1 && rc == -54 && piano_mca_pen_take(&m, &rc, &v) == 0);
  // A firmware set without the property: refused, not sent, and the owner hears it.
  piano_fwset_use("noid");
  piano_mca_init(&m, 1, 1);
  piano_mca_allow_pen(&m, &pianopen::channel);
  uint8_t out[PIANO_MCA_REQUEST_BYTES];
  CHECK(piano_mca_pen_request(&m, 1, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(5000)) == 0 && piano_mca_next(&m, out) == 0);
  CHECK(piano_mca_pen_take(&m, &rc, &v) == 1 && rc == -19);
  piano_fwset_use("os3");
}
}  // namespace

int main(int argc, char **argv)
{
  const std::string only = argc > 1 ? argv[1] : "";
  const struct {const char *name; void (*run)();} cases[] = {
    {"attach", attach}, {"timing", timing}, {"removal", removal}, {"thermal", thermal}, {"wired", wired}, {"race", race}, {"blind-vbus", blindVbus},
    {"lost-firmware", lostFirmware}, {"failed-climb", failedClimb}, {"stuck-off", stuckOff}, {"isolate-fails", isolateFails}, {"latched-pump", latchedPump},
    {"policy-waits", policyWaits}, {"sleep-shutdown", sleepAndShutdown}, {"loan", loan}, {"channel", channelRules}};
  unsigned bad = 0;
  for (const auto &c : cases) {
    if (!only.empty() && only != c.name) continue;
    const unsigned failed = gFailed;
    gCase = c.name;
    std::printf("%s\n", c.name);
    c.run();
    bad += gFailed != failed;
    std::printf("  %s\n", gFailed == failed ? "ok" : "FAILED");
  }
  std::printf("pen_worker_host: %u checks, %u failures, %u cases failed\n", gChecks, gFailed, bad);
  return gFailed != 0;
}
