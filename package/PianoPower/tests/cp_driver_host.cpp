// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: host tests of the SC8541 driver (ChargePump.h / ChargePumpImpl.h) against a line-level I2C model of the shared bus
// i2c@a94000: the SC8541 (0x6a) and pack A's bq27z561 (0x55) on the same two open-drain lines, a fake clock advanced by the bus's own
// delays, and fault injection (NAK, stuck SDA, clock stretch, a register that ignores writes, CHG_EN latency and a stop that does not
// take, the SC8541's own watchdog).
#include "ChargePumpImpl.h"
#include "ReverseVbus.h"
#include "FirmwareSource.h"
#include "Gauge.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianopower;

static int gFail = 0, gPass = 0;
#define CHECK(c, ...) do { if (c) ++gPass; else { ++gFail; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

// ------------------------------------------------------------------------------------------------ the model of the shared bus
struct Clock { uint64_t us = 0; uint64_t ms() const { return us / 1000; } };

struct Dev {
  uint8_t address;
  // line state the device drives
  bool sdaLow = false, sclLow = false;
  // protocol state
  enum St { idle, addr, reg, data, tx, ignore } st = idle;
  uint8_t shift = 0, bits = 0, ptr = 0, txByte = 0, txBits = 0;
  bool ackPhase = false, ackMine = false, masterNack = false;
  // fault injection
  unsigned nackAddrCount = 0;      // the next n address bytes for us are not acknowledged
  unsigned addrSeen = 0, nackFrom = 0, nackTo = 0;   // the address bytes for us, and the first and last that are not acknowledged
  unsigned stuckClocks = 0;        // SDA held low until this many SCL falls
  bool stuckForever = false;
  uint64_t stretchUntilUs = 0;     // SCL held low until then
  virtual ~Dev() {}
  virtual uint8_t readReg(uint8_t r) = 0;
  virtual void writeReg(uint8_t r, uint8_t v) = 0;
  unsigned writes = 0, reads = 0;
};

struct Sc8541Sim : Dev {
  Clock *clk;
  uint8_t regs[256] = {};
  unsigned ignoreWrite = 0;        // ignore the nth write only
  int stuckReg = -1;               // writes to it are ignored (read-back mismatch)
  unsigned chgEnLatencyMs = 50;    // CHG_EN reads set this long after it is written
  uint64_t chgEnSetAtMs = 0;
  bool chgEn = false;              // the stage's real state
  int onesReg = -1;                // the next onesReads reads of it or the register after it give 0xff: nothing drives SDA
  unsigned onesReads = 0, onesAfter = 0, onesGap = 0;   // so many right ones first, and between two
  uint8_t ctrl2ReadFlip = 0, ctrl2WriteFlip = 0;   // disturbances on the next read/write
  unsigned flipAt = 1;
  unsigned stopIgnoredCount = 0;   // the next n CHG_EN clears do not take
  unsigned wdPeriodMs = 5000;      // the hardware watchdog (the model's choice; the real period is open, CP-SPEC.md 3)
  uint64_t lastWdWriteMs = 0;
  bool wdFired = false;
  std::vector<uint8_t> writeLog;   // register of every write, in order
  explicit Sc8541Sim(Clock *c) : clk(c)
  {
    address = 0x6a;
    regs[PIANO_CP_REG_DEVICE] = PIANO_CP_DEVICE_ID;
    regs[PIANO_CP_REG_USBOVP] = 0x60 | 0x05;    // the stock VAC OVP field, other bits arbitrary
    regs[PIANO_CP_REG_CTRL3] = 0x04;            // a watchdog field the driver must restore later
    regs[PIANO_CP_REG_CTRL2] = 0x01;            // a bit beside CHG_EN that must survive
  }
  void tick()
  {
    const uint64_t now = clk->ms();
    if (chgEn && (regs[PIANO_CP_REG_CTRL3] & PIANO_CP_WD_MASK) == PIANO_CP_WD_ACTIVE && now > lastWdWriteMs + wdPeriodMs) {
      chgEn = false;               // the watchdog ends switching in hardware
      wdFired = true;
      regs[0x18] |= 0x01;
    }
  }
  uint8_t readReg(uint8_t r) override
  {
    tick();
    reads++;
    if (onesReads && (int(r) == onesReg || int(r) == onesReg + 1)) {
      if (!onesAfter) {--onesReads; onesAfter = onesGap; return 0xff;}
      --onesAfter;
    }
    if (r == PIANO_CP_REG_CTRL2) {
      const bool shown = chgEn && clk->ms() >= chgEnSetAtMs + chgEnLatencyMs;
      const uint8_t flip = ctrl2ReadFlip && --flipAt == 0 ? ctrl2ReadFlip : 0;
      if (flip) {ctrl2ReadFlip = 0; flipAt = 1;}
      return uint8_t(((regs[r] & ~PIANO_CP_CHG_EN) | (shown ? PIANO_CP_CHG_EN : 0)) ^ flip);
    }
    return regs[r];
  }
  void writeReg(uint8_t r, uint8_t v) override
  {
    tick();
    writes++;
    writeLog.push_back(r);
    if (int(r) == stuckReg || writes == ignoreWrite) return;
    if (r == PIANO_CP_REG_CTRL3) lastWdWriteMs = clk->ms();
    if (r == PIANO_CP_REG_CTRL2) {
      v ^= ctrl2WriteFlip;
      ctrl2WriteFlip = 0;
      const bool on = v & PIANO_CP_CHG_EN;
      if (on && !chgEn) {chgEn = true; chgEnSetAtMs = clk->ms(); lastWdWriteMs = clk->ms() > lastWdWriteMs ? lastWdWriteMs : clk->ms();}
      if (!on && chgEn) {
        if (stopIgnoredCount) --stopIgnoredCount;
        else chgEn = false;
      }
      regs[r] = uint8_t(v & ~PIANO_CP_CHG_EN);
      return;
    }
    regs[r] = v;
  }
};

struct GaugeSim : Dev {
  Clock *clk;
  unsigned stretchUsPerRead = 0;   // each word read holds SCL this long (a gauge preparing data)
  explicit GaugeSim(Clock *c) : clk(c) { address = 0x55; }
  uint8_t readReg(uint8_t r) override { reads++; return uint8_t(r * 3 + 1); }
  void writeReg(uint8_t, uint8_t) override { writes++; }
};

struct Bus {
  Clock clk;
  bool mSda = true, mScl = true;
  bool lastSda = true, lastScl = true;
  std::vector<Dev *> devs;
  unsigned starts = 0, transactions = 0;
  bool sda() const { bool v = mSda; for (Dev *d : devs) if (d->sdaLow || d->stuckForever || d->stuckClocks) v = false; return v; }
  bool scl() const { bool v = mScl; for (Dev *d : devs) if (d->sclLow || clk.us < d->stretchUntilUs) v = false; return v; }
  void update()
  {
    const bool d = sda(), c = scl();
    if (c && lastScl && lastSda != d) {
      if (!d) { starts++; for (Dev *x : devs) {x->st = Dev::addr; x->bits = 0; x->shift = 0; x->ackPhase = false; x->sdaLow = false;} }
      else for (Dev *x : devs) {x->st = Dev::idle; x->sdaLow = false; x->ackPhase = false;}
    }
    if (!lastScl && c) for (Dev *x : devs) rising(*x, d);
    if (lastScl && !c) for (Dev *x : devs) falling(*x);
    lastSda = sda();
    lastScl = scl();
  }
  void rising(Dev &x, bool d)
  {
    if (x.ackPhase) { if (!x.ackMine) x.masterNack = d; return; }
    if (x.st == Dev::addr || x.st == Dev::reg || x.st == Dev::data) { x.shift = uint8_t(x.shift << 1 | (d ? 1 : 0)); x.bits++; }
  }
  void load(Dev &x)
  {
    x.txByte = x.readReg(x.ptr++);
    x.txBits = 1;
    x.sdaLow = !((x.txByte >> 7) & 1);
  }
  void falling(Dev &x)
  {
    if (x.stuckClocks) { x.stuckClocks--; }
    if (x.ackPhase) {
      x.ackPhase = false;
      if (x.ackMine) {
        x.sdaLow = false;
        if (x.st == Dev::tx) load(x);
      } else if (x.masterNack) {
        x.sdaLow = false;
        x.st = Dev::ignore;
      } else {
        load(x);
      }
      return;
    }
    if (x.st == Dev::tx) {
      if (x.txBits < 8) { x.sdaLow = !((x.txByte >> (7 - x.txBits)) & 1); x.txBits++; }
      else { x.sdaLow = false; x.ackPhase = true; x.ackMine = false; x.masterNack = false; }
      return;
    }
    if ((x.st == Dev::addr || x.st == Dev::reg || x.st == Dev::data) && x.bits == 8) {
      x.bits = 0;
      if (x.st == Dev::addr) {
        if ((x.shift >> 1) == x.address) {
          ++x.addrSeen;
          if (x.addrSeen >= x.nackFrom && x.addrSeen <= x.nackTo) { x.st = Dev::ignore; x.shift = 0; return; }
          if (x.nackAddrCount) { x.nackAddrCount--; x.st = Dev::ignore; x.shift = 0; return; }
          transactions++;
          x.st = (x.shift & 1) ? Dev::tx : Dev::reg;
          x.sdaLow = true; x.ackPhase = true; x.ackMine = true;
        } else {
          x.st = Dev::ignore;
        }
      } else if (x.st == Dev::reg) {
        x.ptr = x.shift; x.st = Dev::data; x.sdaLow = true; x.ackPhase = true; x.ackMine = true;
      } else {
        x.writeReg(x.ptr++, x.shift); x.sdaLow = true; x.ackPhase = true; x.ackMine = true;
      }
      x.shift = 0;
    }
  }
  static void setSda(void *c, bool rel) { Bus *b = static_cast<Bus *>(c); b->mSda = rel; b->update(); }
  static void setScl(void *c, bool rel) { Bus *b = static_cast<Bus *>(c); b->mScl = rel; b->update(); }
  static bool getSda(void *c) { return static_cast<Bus *>(c)->sda(); }
  static bool getScl(void *c) { return static_cast<Bus *>(c)->scl(); }
  static void delay(void *c, unsigned us) { Bus *b = static_cast<Bus *>(c); b->clk.us += us; b->update(); }
  I2cIo io() { return I2cIo{this, setSda, setScl, getSda, getScl, delay}; }
};

static uint64_t nowMs(void *ctx) { return static_cast<Bus *>(ctx)->clk.ms(); }

struct Rig {
  Bus bus;
  Sc8541Sim cp{&bus.clk};
  GaugeSim gauge{&bus.clk};
  I2cBus i2c{bus.io()};
  Sc8541 drv{Sc8541::Clock{&bus, nowMs}};
  Rig() { bus.devs = {&cp, &gauge}; }
  void advanceMs(unsigned ms) { bus.clk.us += uint64_t(ms) * 1000; cp.tick(); }
  void hook() { i2c.setHook([](void *ctx, I2cBus &b) { static_cast<Sc8541 *>(ctx)->beforeBusTransaction(b); }, &drv); }
};

// ------------------------------------------------------------------------------------------------------------------ the tests
static void testAllowlist()
{
  unsigned allowed = 0;
  for (unsigned reg = 0; reg <= 0x41; ++reg)
    for (unsigned m = 0; m < 6; ++m) {
      const uint8_t masks[6] = {0xff, 0x9f, 0x80, 0x10, 0x08, 0x1c};
      for (unsigned v = 0; v < 256; ++v) {
        const bool ok = cpWriteAllowed(uint8_t(reg), masks[m], uint8_t(v), -1);
        if (!ok) continue;
        ++allowed;
        bool inTable = false;
        for (const CpAllowedWrite &w : kCpAllowed)
          if (w.reg == reg && w.mask == masks[m] && (v & masks[m]) == v && v >= w.lo && v <= w.hi) inTable = true;
        CHECK(inTable, "write reg %#x mask %#x value %#x allowed but not in the table", reg, masks[m], v);
      }
    }
  // exactly: 10 fixed rows (including ADC off) + BUSOCP 25 values + CHG_EN 2 values = 37
  CHECK(allowed == 37, "allowed writes %u, expected 37", allowed);
  CHECK(!cpWriteAllowed(PIANO_CP_REG_REVERSE, 0xff, 0, -1), "REVERSE refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_USBOVP, 0xe0, 0x60, -1), "USBOVP refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_PROT_CTRL, 0x80, 0x80, -1), "PROT_CTRL refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_BUSOVP, 0xff, 0x78, -1), "BUSOVP 13000 refused (pick 11000)");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_BUSOCP, 0x9f, 25, -1), "BUSOCP 7250 refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_BUSOCP, 0x9f, 0x80, -1), "BUSOCP disable refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_BATOVP, 0xff, 0x61, -1), "BATOVP 4810 refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_BATOVP, 0xff, 0xe0, -1), "BATOVP disable refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_TEMP_CTRL, 0x80, 0x80, -1), "TSHUT disable refused");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_CTRL3, 0x1c, 0x04, -1), "CTRL3 other value refused without a saved field");
  CHECK(cpWriteAllowed(PIANO_CP_REG_CTRL3, 0x1c, 0x04, 0x04), "CTRL3 back to the saved field allowed");
  CHECK(!cpWriteAllowed(PIANO_CP_REG_CTRL3, 0x1c, 0x08, 0x04), "CTRL3 another value refused even with a saved field");
  CHECK(!cpWriteAllowed(0x40, 0xff, 0, -1) && !cpWriteAllowed(0x41, 0xff, 0, -1), "gate / manual reverse refused");
}

static void testGaugeNeverWritten()
{
  Rig r;
  CHECK(r.i2c.writeRegisterByte(0x55, 0x00, 0x01) == I2cResult::refused, "a write to the gauge address is refused");
  CHECK(r.bus.starts == 0 && r.gauge.writes == 0, "no bus activity for a refused write");
}

static void testProbe()
{
  Rig r;
  CHECK(r.drv.probe(r.i2c) && r.drv.present(), "probe reads id 0x41");
  CHECK(r.cp.writes == 0, "probe writes nothing");
  Rig bad;
  bad.cp.regs[PIANO_CP_REG_DEVICE] = 0x42;
  CHECK(!bad.drv.probe(bad.i2c) && (bad.drv.takeFaults() & PIANO_CP_FAULT_ID), "a wrong id is not the SC8541");
  CHECK(!bad.drv.start(bad.i2c, 3500) && bad.cp.writes == 0, "not present: no write");
}

static void testStart()
{
  Rig r;
  r.drv.probe(r.i2c);
  CHECK(r.drv.start(r.i2c, 3500), "start");
  CHECK(r.drv.switching(), "switching after start");
  const uint8_t *g = r.cp.regs;
  CHECK(g[PIANO_CP_REG_BATOVP] == 0x60 && g[PIANO_CP_REG_BATOVP_ALM] == 0x4c, "BATOVP 4800 / 4600");
  CHECK(g[PIANO_CP_REG_BUSOVP] == 80 && g[PIANO_CP_REG_BUSOVP_ALM] == 70, "BUSOVP 11000 / 10500");
  CHECK((g[PIANO_CP_REG_BUSOCP] & 0x9f) == 10, "BUSOCP 3500 = 10");
  CHECK(g[PIANO_CP_REG_BATOCP] == 0x78, "BATOCP 12000, the trip on");
  CHECK(!(g[PIANO_CP_REG_TEMP_CTRL] & 0x80), "TSHUT on");
  CHECK((g[PIANO_CP_REG_ADC_CTRL1] & 0xc3) == 0x80 && g[PIANO_CP_REG_ADC_CTRL2] == 0, "ADC on, all channels");
  CHECK((g[PIANO_CP_REG_CTRL3] & 0x1c) == 0x10, "watchdog active");
  CHECK(r.cp.chgEn && (g[PIANO_CP_REG_CTRL2] & 0x01), "CHG_EN set, the bit beside it kept");
  bool usbovp = false, chgBeforeWd = false, seenWd = false;
  for (uint8_t reg : r.cp.writeLog) {
    if (reg == PIANO_CP_REG_USBOVP) usbovp = true;
    if (reg == PIANO_CP_REG_CTRL3) seenWd = true;
    if (reg == PIANO_CP_REG_CTRL2 && !seenWd) chgBeforeWd = true;
  }
  CHECK(!usbovp, "VAC OVP never written");
  CHECK(!chgBeforeWd, "the watchdog is taken before any CTRL2 write");
  uint8_t c2 = 0;
  r.drv.readCtrl2(r.i2c, &c2);
  CHECK(!(c2 & PIANO_CP_CHG_EN), "CHG_EN reads clear within its latency");
  r.advanceMs(60);
  r.drv.readCtrl2(r.i2c, &c2);
  CHECK(c2 & PIANO_CP_CHG_EN, "CHG_EN reads set after its latency");
  CHECK(r.drv.takeFaults() == 0, "no faults on a clean start");
  // stop, guard, final disarm to the saved field
  r.drv.stop(r.i2c, 7);
  CHECK(!r.cp.chgEn && !r.drv.switching(), "stopped");
  CHECK(!r.drv.idleAdc(r.i2c) && (g[PIANO_CP_REG_ADC_CTRL1] & PIANO_CP_ADC_EN), "no cleanup before guard");
  r.advanceMs(PIANO_CP_GUARD_MS + 1);
  CHECK(r.drv.guard(r.i2c), "guard: clear");
  CHECK((r.cp.regs[PIANO_CP_REG_CTRL3] & 0x1c) == PIANO_CP_WD_ACTIVE, "watchdog retained through hand-back");
  CHECK(r.drv.idleAdc(r.i2c) && !(g[PIANO_CP_REG_ADC_CTRL1] & PIANO_CP_ADC_EN), "ADC off after proof");
  r.drv.disarm(r.i2c);
  CHECK((r.cp.regs[PIANO_CP_REG_CTRL3] & 0x1c) == 0x04, "watchdog field back to the saved 0x04");
}

// Pin the corruptions to transactions even if the simulator's random stream shifts.
static void testStopReplay()
{
  Rig r;
  r.hook();
  CHECK(r.drv.probe(r.i2c) && r.drv.start(r.i2c, 3750), "start");
  r.advanceMs(100);
  r.cp.ctrl2WriteFlip = 0x40;
  r.drv.stop(r.i2c, 7);
  CHECK(!r.cp.chgEn && r.drv.stopPending(), "first STOP cleared CHG_EN");
  r.advanceMs(550);
  CHECK(r.drv.guard(r.i2c), "first clear guard");
  const unsigned writes = r.cp.writes;
  r.advanceMs(550);
  r.cp.ctrl2ReadFlip = PIANO_CP_CHG_EN;
  r.cp.ctrl2WriteFlip = PIANO_CP_CHG_EN;
  r.drv.stop(r.i2c, 7);
  r.drv.disarm(r.i2c);
  piano_cp_in in{};
  r.drv.fill(&in);
  CHECK(r.drv.stopPending() && !in.stop_proven && !r.drv.start(r.i2c, 3750), "retry needs new proof");
  CHECK(r.cp.writes == writes && !r.cp.chgEn && r.cp.ctrl2WriteFlip, "no repeat write on disagreement");
  CHECK((r.cp.regs[PIANO_CP_REG_CTRL3] & PIANO_CP_WD_MASK) == PIANO_CP_WD_ACTIVE, "no premature disarm");
  r.advanceMs(550);
  CHECK(!r.cp.chgEn && r.drv.guard(r.i2c), "no delayed re-enable");
  r.drv.fill(&in);
  CHECK(in.stop_proven && in.ctrl2_valid && !in.switching, "fresh off proof");
  r.drv.disarm(r.i2c);
  r.cp.ctrl2WriteFlip = 0;
  r.cp.chgEn = true;
  r.drv.stop(r.i2c, 7);
  CHECK(!r.cp.chgEn && (r.cp.regs[PIANO_CP_REG_CTRL3] & PIANO_CP_WD_MASK) == PIANO_CP_WD_ACTIVE,
        "confirmed unexpected enable after release gets watchdog and STOP");
}

static void testVacOvp()
{
  Rig r;
  r.cp.regs[PIANO_CP_REG_USBOVP] = 0xe0;
  r.drv.probe(r.i2c);
  CHECK(!r.drv.start(r.i2c, 3500), "start refused on a non-stock VAC OVP");
  CHECK(r.cp.writes == 0, "no write at all (%u)", r.cp.writes);
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_VACOVP, "VAC OVP fault");
}

static void testReadback()
{
  Rig r;
  r.cp.stuckReg = PIANO_CP_REG_BUSOVP;
  r.drv.probe(r.i2c);
  CHECK(!r.drv.start(r.i2c, 3500), "start fails on a read-back mismatch");
  CHECK(r.drv.lost(), "read-back mismatch: CP lost");
  CHECK(!r.cp.chgEn, "CHG_EN never set");
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_READBACK, "read-back fault");
  const unsigned w = r.cp.writes;
  CHECK(!r.drv.start(r.i2c, 3500) && r.cp.writes == w, "lost: no further writes");
  CHECK(!r.drv.setBusOcp(r.i2c, 4000) || r.cp.writes == w, "lost: no BUSOCP write");
}

static void testNak()
{
  Rig r;
  r.drv.probe(r.i2c);
  r.cp.nackAddrCount = 2;
  CHECK(!r.drv.start(r.i2c, 3500), "start fails on a transfer that fails twice");
  CHECK(!r.drv.lost(), "one transfer: not lost");
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_BUS, "bus fault");
  r.advanceMs(PIANO_CP_GUARD_MS + 1);
  r.drv.guard(r.i2c);
  CHECK(r.drv.start(r.i2c, 3500), "start works after the NAK");
  Rig q;
  q.drv.probe(q.i2c);
  q.cp.nackAddrCount = 100;
  q.drv.start(q.i2c, 3500);
  for (int i = 0; i < 4; ++i) { uint8_t v; q.drv.readCtrl2(q.i2c, &v); }
  CHECK(q.drv.lost(), "repeated NAKs: lost");
  q.cp.nackAddrCount = 0;
  const unsigned w = q.cp.writes;
  CHECK(!q.drv.start(q.i2c, 3500) && q.cp.writes == w, "lost after NAKs: no writes");
}

// A pump that runs, for the transfers of one pass: what the worker does with it every 100 ms, the kick and a new BUSOCP among it.
struct Pass {
  Rig r;
  piano_cp_adc adc{};
  Pass()
  {
    r.drv.probe(r.i2c);
    r.drv.start(r.i2c, 3500);
    r.cp.regs[PIANO_CP_REG_ADC_BASE + 2 * PIANO_CP_ADC_VBUS] = 2400 >> 8;
    r.cp.regs[PIANO_CP_REG_ADC_BASE + 2 * PIANO_CP_ADC_VBUS + 1] = uint8_t(2400);   // 9000 mV
    r.advanceMs(1000);
    r.drv.pollSwitching(r.i2c);
    r.drv.takeFaults();
  }
  void run()
  {
    r.drv.kick(r.i2c);
    r.drv.pollSwitching(r.i2c);
    r.drv.readAdc(r.i2c, &adc);
    r.drv.setBusOcp(r.i2c, 4500);
  }
};

// 2027-01-01, tablet 2: one failed transfer ended a session at 10.2 A. Any transfer of a pass may fail once; twice in a row ends it.
static void testOneBadTransfer()
{
  unsigned transfers = 0;
  {
    Pass p;
    const unsigned before = p.r.cp.addrSeen;
    p.run();
    transfers = p.r.cp.addrSeen - before;
    CHECK(transfers > 20 && !p.r.drv.takeFaults() && p.r.cp.chgEn, "a pass without a failure: %u address bytes", transfers);
    CHECK(!p.r.drv.busCount().repeated && !p.r.drv.busCount().failed, "nothing repeated");
  }
  for (unsigned k = 1; k <= transfers; ++k) {
    Pass p;
    const unsigned writes = p.r.cp.writes;
    p.r.cp.nackFrom = p.r.cp.nackTo = p.r.cp.addrSeen + k;
    p.run();
    const auto &b = p.r.drv.busCount();
    CHECK(!p.r.drv.takeFaults() && !p.r.drv.lost() && p.r.drv.switching() && p.r.cp.chgEn, "address byte %u once: the pump runs on", k);
    CHECK(p.adc.valid && p.adc.vbus_mv == 9000 && p.r.drv.busOcpMa() == 4500 && p.r.cp.regs[PIANO_CP_REG_BUSOCP] == PIANO_CP_ENC_BUSOCP(4500),
          "address byte %u once: every reading and both writes are there", k);
    CHECK(b.repeated == 1 && !b.failed && b.reg && b.result == I2cResult::nackAddress, "address byte %u: counted (%u, %u, %#x)", k, b.repeated, b.failed, b.reg);
    CHECK(p.r.cp.writes == writes + 2, "address byte %u: the kick and the BUSOCP, once each (%u)", k, p.r.cp.writes - writes);
  }
  for (unsigned k = 1; k <= transfers; ++k) {
    Pass p;
    p.r.cp.nackFrom = p.r.cp.addrSeen + k;
    p.r.cp.nackTo = p.r.cp.nackFrom + 1;
    p.run();
    CHECK(p.r.drv.takeFaults() & PIANO_CP_FAULT_BUS, "address bytes %u and %u: the transfer failed twice, a bus fault", k, k + 1);
    CHECK(p.r.drv.busCount().failed == 1 && !p.r.drv.lost(), "one transfer given up, the pump not lost");
  }
  {
    Pass p;
    p.r.cp.nackFrom = 1;
    p.r.cp.nackTo = ~0u;
    for (int i = 0; i < 3; ++i) p.run();
    CHECK(p.r.drv.lost() && !p.r.drv.switching(), "a bus that stays away: lost, no more kicks");
    p.r.advanceMs(6000);
    CHECK(p.r.cp.wdFired && !p.r.cp.chgEn, "and the chip's watchdog ends it");
  }
}

// The write that sets CHG_EN is never made again by itself, and the proof that the stage is off takes reads that did not fail.
static void testNeverRepeated()
{
  unsigned transfers = 0;
  {
    Rig r;
    r.drv.probe(r.i2c);
    const unsigned before = r.cp.addrSeen;
    CHECK(r.drv.start(r.i2c, 3500), "start");
    transfers = r.cp.addrSeen - before;
  }
  unsigned refused = 0;
  for (unsigned k = 1; k <= transfers; ++k) {
    Rig r;
    r.drv.probe(r.i2c);
    r.cp.nackFrom = r.cp.nackTo = r.cp.addrSeen + k;
    if (r.drv.start(r.i2c, 3500)) {CHECK(r.cp.chgEn && !r.drv.takeFaults(), "start goes on after address byte %u", k); continue;}
    ++refused;
    CHECK(k == transfers && !r.cp.chgEn && !r.drv.switching() && r.drv.stopPending() && (r.drv.takeFaults() & PIANO_CP_FAULT_BUS),
          "only the last transfer, CHG_EN itself, refuses the start (address byte %u of %u)", k, transfers);
  }
  CHECK(refused == 1, "one of the %u address bytes is CHG_EN's: %u", transfers, refused);
  for (unsigned k = 1; k <= 4; ++k) {   // the guard's pair of reads
    Pass p;
    p.r.drv.stop(p.r.i2c, 7);
    p.r.advanceMs(PIANO_CP_GUARD_MS + 1);
    p.r.cp.nackFrom = p.r.cp.nackTo = p.r.cp.addrSeen + k;
    piano_cp_in in{};
    CHECK(!p.r.drv.guard(p.r.i2c), "a failed read in the proof (address byte %u): not proven", k);
    p.r.drv.fill(&in);
    CHECK(!in.stop_proven && p.r.drv.stopPending(), "the proof starts over");
    p.r.advanceMs(101);
    CHECK(p.r.drv.guard(p.r.i2c), "and is complete without one");
  }
}

// A read that was cut off ends in ones. In the watchdog's register such a read is neither written back nor the end of the pump.
static void testOneBadValue()
{
  for (unsigned after = 0; after < 3; ++after) {   // the first read, the second, the read back
    Pass p;
    const uint8_t had = p.r.cp.regs[PIANO_CP_REG_CTRL3];
    p.r.cp.onesReg = PIANO_CP_REG_CTRL3;
    p.r.cp.onesAfter = after;
    p.r.cp.onesReads = 1;
    CHECK(p.r.drv.kick(p.r.i2c) && !p.r.drv.takeFaults() && !p.r.drv.lost() && p.r.cp.chgEn, "one wrong read of CTRL3 (%u right before it): kicked", after);
    CHECK(p.r.cp.regs[PIANO_CP_REG_CTRL3] == had && p.r.drv.busCount().repeated == 1, "the register keeps its other bits: %#x", p.r.cp.regs[PIANO_CP_REG_CTRL3]);
  }
  {   // two pairs that disagree: no value to build a write from
    Pass p;
    const uint8_t had = p.r.cp.regs[PIANO_CP_REG_CTRL3];
    p.r.cp.onesReg = PIANO_CP_REG_CTRL3;
    p.r.cp.onesReads = 2;
    p.r.cp.onesGap = 1;
    CHECK(!p.r.drv.kick(p.r.i2c) && (p.r.drv.takeFaults() & PIANO_CP_FAULT_READBACK) && p.r.cp.regs[PIANO_CP_REG_CTRL3] == had,
          "CTRL3 never read twice the same: nothing written, %#x", p.r.cp.regs[PIANO_CP_REG_CTRL3]);
  }
  Pass p;
  p.r.cp.stuckReg = PIANO_CP_REG_BUSOCP;
  CHECK(!p.r.drv.setBusOcp(p.r.i2c, 4500) && p.r.drv.lost() && !p.r.cp.chgEn && (p.r.drv.takeFaults() & PIANO_CP_FAULT_READBACK),
        "a protection that does not hold what was written: off for the attachment, as before");
}

static void testStuckBus()
{
  Rig r;
  r.cp.stuckClocks = 5;              // SDA held for 5 clocks: the 9-clock recovery frees it
  CHECK(r.drv.probe(r.i2c), "probe after a recovered stuck bus");
  Rig q;
  q.cp.stuckForever = true;
  uint8_t v;
  for (int i = 0; i < 3; ++i) q.drv.readCtrl2(q.i2c, &v);
  CHECK(q.drv.lost() && (q.drv.takeFaults() & PIANO_CP_FAULT_BUS), "a bus that never frees: lost");
}

static void testStopStuck()
{
  for (unsigned n = 1; n <= 4; ++n) {
    Rig t;
    t.hook();
    CHECK(t.drv.probe(t.i2c) && t.drv.start(t.i2c, 3750), "start");
    t.advanceMs(100);
    t.drv.pollSwitching(t.i2c);
    t.cp.stopIgnoredCount = 1;
    t.drv.stop(t.i2c, 9);
    t.cp.flipAt = n;
    t.cp.ctrl2ReadFlip = PIANO_CP_CHG_EN;
    t.advanceMs(501);
    t.drv.beforeBusTransaction(t.i2c);
    CHECK(!t.cp.chgEn && t.drv.stopPending(), "first guard clears stuck stage despite false clear %u", n);
    t.advanceMs(501);
    t.drv.beforeBusTransaction(t.i2c);
    CHECK(!t.drv.stopPending(), "second guard proves off %u", n);
  }
  {
    Rig t;
    CHECK(t.drv.probe(t.i2c) && t.drv.start(t.i2c, 3750), "start");
    t.advanceMs(100);
    t.drv.pollSwitching(t.i2c);
    t.cp.chgEn = false;
    t.drv.pollSwitching(t.i2c);
    t.cp.ctrl2WriteFlip = PIANO_CP_CHG_EN;
    t.drv.stop(t.i2c, 9);
    CHECK(!t.cp.chgEn && t.cp.ctrl2WriteFlip, "trip must leave disturbed STOP write unused");
    t.advanceMs(501);
    CHECK(t.drv.guard(t.i2c), "trip off proof");
  }
  Rig r;
  r.drv.probe(r.i2c);
  r.drv.start(r.i2c, 3500);
  r.advanceMs(100);
  r.cp.stopIgnoredCount = 1;
  r.drv.stop(r.i2c, 9);
  CHECK(r.cp.chgEn, "the first stop did not take (model)");
  r.advanceMs(PIANO_CP_GUARD_MS + 1);
  CHECK(!r.drv.guard(r.i2c), "guard sees it still set");
  CHECK(!r.cp.chgEn, "guard stopped it again");
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_STOP_STUCK, "stop-stuck fault");
  r.advanceMs(PIANO_CP_GUARD_MS + 1);
  CHECK(r.drv.guard(r.i2c), "second guard: clear");
}

// A pump lost on an earlier attach (three bus errors in a row) gets one new try per attach, and only when its id reads and CHG_EN and
// BYPASS read clear twice. renew() writes nothing.
static void testRenew()
{
  const auto lose = [](Rig &r) {
    uint8_t v = 0;
    CHECK(r.drv.probe(r.i2c), "probe");
    r.cp.nackAddrCount = 1000;
    for (int i = 0; i < 3; ++i) r.drv.readCtrl2(r.i2c, &v);
    CHECK(r.drv.lost(), "three errors in a row: lost");
    r.drv.takeFaults();
  };
  Rig fine;
  CHECK(fine.drv.probe(fine.i2c) && fine.drv.renew(fine.i2c), "nothing to renew");
  Rig r;
  lose(r);
  CHECK(!r.drv.renew(r.i2c) && r.drv.lost(), "the chip still does not answer: lost stays");
  r.cp.nackAddrCount = 0;
  CHECK(!r.drv.start(r.i2c, 3500) && !r.cp.writes, "no start while lost");
  r.cp.chgEn = true;
  r.advanceMs(100);
  CHECK(!r.drv.renew(r.i2c) && r.drv.lost(), "CHG_EN reads set: lost stays");
  r.cp.chgEn = false;
  r.cp.regs[PIANO_CP_REG_DEVICE] = 0x42;
  CHECK(!r.drv.renew(r.i2c) && r.drv.lost(), "another id: lost stays");
  r.cp.regs[PIANO_CP_REG_DEVICE] = PIANO_CP_DEVICE_ID;
  CHECK(r.drv.renew(r.i2c) && !r.drv.lost() && !r.cp.writes, "id and CTRL2 fine: usable again, nothing written");
  CHECK(r.drv.start(r.i2c, 3500), "and it starts");
}

static void testPhysicalProof()
{
  Rig hot;
  hot.cp.regs[PIANO_CP_REG_ADC_BASE + 2 * PIANO_CP_ADC_TDIE + 1] = 250; // 125.0 C
  CHECK(hot.drv.probe(hot.i2c) && !hot.drv.start(hot.i2c, 3500) && !hot.cp.chgEn,
        "hot die refuses physical enable");
  Rig interrupted;
  CHECK(interrupted.drv.probe(interrupted.i2c) && interrupted.drv.start(interrupted.i2c, 3500), "start with readback delay");
  interrupted.drv.stop(interrupted.i2c, 0);
  CHECK(!interrupted.cp.chgEn && interrupted.drv.stopPending(), "stop cancels an enable before CTRL2 reads set");
  for (unsigned fault = 0; fault < 3; ++fault) {
    Rig r;
    CHECK(r.drv.probe(r.i2c) && r.drv.start(r.i2c, 3500), "start");
    piano_cp_in in{};
    r.drv.pollSwitching(r.i2c);
    r.drv.fill(&in);
    CHECK(in.ctrl2_valid && !in.switching, "write ACK does not prove CHG_EN");
    r.advanceMs(100);
    r.cp.regs[0x15] = 0x04;  // normal VBUS present
    r.cp.regs[0x1b] = 0x80;  // ADC done
    r.drv.pollSwitching(r.i2c);
    r.drv.fill(&in);
    CHECK(in.ctrl2_valid && in.switching && in.stat_valid && !r.drv.takeFaults(), "physical CHG_EN confirmed");
    if (fault == 0) r.cp.chgEn = false;
    if (fault == 1) r.cp.regs[0x13] = 0x02; // live VBUS OVP
    if (fault == 2) r.cp.regs[0x1b] |= 0x04; // latched thermal shutdown
    r.drv.pollSwitching(r.i2c);
    CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_HW, "hardware fault %u", fault);
    r.drv.stop(r.i2c, 0);
    CHECK(!r.drv.guard(r.i2c), "early guard cannot prove stop");
    r.advanceMs(PIANO_CP_GUARD_MS);
    r.cp.nackAddrCount = 1;
    CHECK(!r.drv.guard(r.i2c) && r.drv.stopPending(), "failed guard requires another observation");
    CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_STOP_STUCK, "read failure raises STOP_STUCK");
    r.drv.fill(&in);
    CHECK(!in.stop_proven && !in.ctrl2_valid, "a failed read gives no stop proof");
    r.advanceMs(PIANO_CP_GUARD_MS);
    CHECK(r.drv.guard(r.i2c) && !r.drv.stopPending(), "guard completes on confirmed clear");
    r.drv.fill(&in);
    CHECK(in.stop_proven && in.ctrl2_valid && !in.switching, "physical stop proved");
  }
}

static void testBusOcp()
{
  Rig r;
  r.drv.probe(r.i2c);
  r.drv.start(r.i2c, 3500);
  r.drv.setBusOcp(r.i2c, 7500); CHECK(r.drv.busOcpMa() == 7000 && (r.cp.regs[PIANO_CP_REG_BUSOCP] & 0x1f) == 24, "7500 -> 7000");
  r.drv.setBusOcp(r.i2c, 900);  CHECK(r.drv.busOcpMa() == 1000 && (r.cp.regs[PIANO_CP_REG_BUSOCP] & 0x1f) == 0, "900 -> 1000");
  r.drv.setBusOcp(r.i2c, 3600); CHECK(r.drv.busOcpMa() == 3500, "3600 -> 3500 (rounded down)");
  CHECK(!(r.cp.regs[PIANO_CP_REG_BUSOCP] & 0x80), "BUSOCP stays enabled");
}

static void testAdc()
{
  Rig r;
  r.drv.probe(r.i2c);
  r.drv.start(r.i2c, 3500);
  auto put = [&](unsigned ch, uint16_t raw) { r.cp.regs[PIANO_CP_REG_ADC_BASE + 2 * ch] = uint8_t(raw >> 8); r.cp.regs[PIANO_CP_REG_ADC_BASE + 2 * ch + 1] = uint8_t(raw); };
  put(PIANO_CP_ADC_IBUS, 1600);   // 4000 mA
  put(PIANO_CP_ADC_VBUS, 2400);   // 9000 mV
  put(PIANO_CP_ADC_VBAT, 3200);   // 4000 mV
  put(PIANO_CP_ADC_IBAT, 2560);   // 8000 mA
  put(PIANO_CP_ADC_TDIE, 900);    // 450 = 45.0 C
  piano_cp_adc a{};
  CHECK(r.drv.readAdc(r.i2c, &a), "ADC read");
  CHECK(a.ibus_ma == 4000 && a.vbus_mv == 9000 && a.vbat_mv == 4000 && a.ibat_ma == 8000 && a.tdie_dc == 4500,
        "ADC scales: ibus %d vbus %d vbat %d ibat %d tdie %d", a.ibus_ma, a.vbus_mv, a.vbat_mv, a.ibat_ma, a.tdie_dc);
  // 2026-12-31, tablet 1: the last channel of one block read came back as 0xffff ("tdie=327675") and ended a session at 36.5 C.
  put(PIANO_CP_ADC_TDIE, 73);     // 36.5 C
  r.cp.onesReg = PIANO_CP_REG_ADC_BASE + 2 * PIANO_CP_ADC_TDIE;
  r.cp.onesReads = 2;
  CHECK(r.drv.readAdc(r.i2c, &a) && a.tdie_dc == 365 && (a.valid >> PIANO_CP_ADC_TDIE & 1), "one all-ones channel is read again: tdie %d valid %#x",
        a.tdie_dc, a.valid);
  r.cp.onesReads = 4;
  CHECK(r.drv.readAdc(r.i2c, &a) && !(a.valid >> PIANO_CP_ADC_TDIE & 1) && (a.valid >> PIANO_CP_ADC_VBUS & 1) && a.vbus_mv == 9000,
        "all ones twice: this channel has no value, the others keep theirs (valid %#x)", a.valid);
  r.cp.onesReads = 0;
  CHECK(r.drv.blockRereads() == 2, "two blocks were read again: %u", r.drv.blockRereads());
  // the same end of a block in the protection flags (0x18..0x1c): a pump that carried 2.9 A was latched off for the whole attachment
  (void)r.drv.takeFaults();
  r.cp.onesReg = PIANO_CP_REG_STAT_FIRST + PIANO_CP_STAT_BYTES - 2;
  r.cp.onesReads = 2;
  r.drv.pollSwitching(r.i2c);
  CHECK(!(r.drv.takeFaults() & PIANO_CP_FAULT_HW), "flags of ones, right the second time: no protection fault");
  r.cp.onesReads = 4;
  r.drv.pollSwitching(r.i2c);
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_HW, "ones both times: a fault");
  r.cp.onesReads = 0;
  r.cp.regs[PIANO_CP_REG_STAT_FIRST] = 0x80;
  r.drv.pollSwitching(r.i2c);
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_HW, "a real protection status is a fault at once");
  r.cp.regs[PIANO_CP_REG_STAT_FIRST] = 0;
  put(PIANO_CP_ADC_TDIE, 250);    // 125.0 C: a real reading at the limit stays one
  CHECK(r.drv.readAdc(r.i2c, &a) && a.tdie_dc == 1250 && (a.valid >> PIANO_CP_ADC_TDIE & 1), "125 C is a reading: %d", a.tdie_dc);
  Rig off;
  off.drv.probe(off.i2c);
  piano_cp_adc b{};
  CHECK(!off.drv.readAdc(off.i2c, &b) && b.valid == 0 && off.cp.writes == 0, "ADC off: no values, no write");
}

// The worker under gauge load. runLoad: 60 s of a worker that reads pack A's gauge (12 words) every 2 s, each word held stretchMs by
// clock stretching, and services the CP's deadlines between gauge batches; returns the longest gap between two watchdog writes.
static uint64_t runLoad(Rig &r, unsigned stretchMs)
{
  uint64_t lastWd = r.cp.lastWdWriteMs, maxGap = 0;
  auto see = [&]() {
    if (r.cp.lastWdWriteMs != lastWd) {
      const uint64_t g = r.cp.lastWdWriteMs - lastWd;
      if (g > maxGap) maxGap = g;
      lastWd = r.cp.lastWdWriteMs;
    }
  };
  const uint64_t end = r.bus.clk.ms() + 60000;
  uint64_t nextGauge = r.bus.clk.ms();
  while (r.bus.clk.ms() < end) {
    if (r.bus.clk.ms() >= nextGauge) {
      for (int w = 0; w < 12; ++w) {
        r.gauge.stretchUntilUs = r.bus.clk.us + uint64_t(stretchMs) * 1000;
        uint16_t v;
        r.i2c.readWord(0x55, uint8_t(0x06 + 2 * w), &v);
        see();
      }
      nextGauge = r.bus.clk.ms() + 2000;
    }
    if (r.drv.kickDue(r.bus.clk.ms())) r.drv.kick(r.i2c);
    see();
    r.advanceMs(10);
  }
  return maxGap;
}

static void testWatchdogUnderLoad()
{
  {
    // the test's own sensitivity: without the bus hook, 12 x 40 ms of gauge stretching delays the kick past its period
    Rig n;
    n.drv.probe(n.i2c);
    n.drv.start(n.i2c, 3500);
    const uint64_t gap = runLoad(n, 40);
    CHECK(gap > PIANO_CP_KICK_MS + 150, "without the hook the kick is late under load (%llu ms): the test can see it",
          (unsigned long long)gap);
  }
  Rig r;
  r.hook();
  r.drv.probe(r.i2c);
  r.drv.start(r.i2c, 3500);
  const uint64_t gap = runLoad(r, 40);
  CHECK(gap <= PIANO_CP_KICK_MS + 100, "with the hook (one 40 ms word at most): kick gap under 12 x 40 ms gauge load %llu ms", (unsigned long long)gap);
  CHECK(!r.cp.wdFired && r.cp.chgEn, "the hardware watchdog never fired under load");
  CHECK(r.drv.takeFaults() == 0, "no faults under load");
  // a worker stall of 6 s: the model's hardware watchdog (5 s) ends switching; the next kick reports it late and stops
  r.advanceMs(6000);
  CHECK(r.cp.wdFired && !r.cp.chgEn, "a host stall: the hardware watchdog stopped switching");
  CHECK(!r.drv.kick(r.i2c), "the late kick is refused");
  CHECK(r.drv.takeFaults() & PIANO_CP_FAULT_KICK_LATE, "kick-late fault");
  CHECK(!r.drv.switching(), "driver: not switching after the stall");
}

static void testReverseGate()
{
  Rig r;
  ReverseVbus gate;
  ReverseVbus::Inputs in{false, true, true, true, false, true, true, true, false, false};
  gate.step(r.i2c, in);
  CHECK(!gate.blocksSink() && !r.cp.reads && !r.cp.writes, "no request: no SC8541 access");
  in.request = true;
  in.forward = true;
  gate.step(r.i2c, in);
  CHECK(gate.blocksSink() && !gate.permits() && !r.cp.writes, "forward CP owner excludes reverse, including CHG_EN read latency");
  in.forward = false;
  r.cp.chgEn = true;
  r.advanceMs(100);
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && !r.cp.writes, "independent CHG_EN readback excludes reverse");
  r.cp.chgEn = false;
  in.penOff = false;
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && !r.cp.writes, "pen or wireless boost active or unreadable");
  in.penOff = true;
  r.cp.regs[ReverseVbus::kGate] = ReverseVbus::kManual;
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && !r.cp.writes, "manual isolation from another client conflicts");
  r.cp.regs[ReverseVbus::kGate] = 2;
  in.settled = false;
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && !r.cp.writes, "sink write still in flight");
  in.settled = true;
  in.gate = false;
  gate.step(r.i2c, in);
  CHECK(gate.ownsHardware() && !gate.permits() && r.cp.writes == 2, "SC8541 enabled, wait for independent gate readback");
  in.gate = true;
  gate.step(r.i2c, in);
  CHECK(gate.permits() && r.cp.writes == 2 && r.cp.regs[ReverseVbus::kGate] == 0x62, "readback grants lease, duplicate ON writes nothing");
  in.on = false;
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && gate.ownsHardware() && gate.safeForSleep() && r.cp.regs[ReverseVbus::kGate] == 0x42,
        "OFF verifies isolation while retaining ownership until detach");
  in.on = true;
  gate.step(r.i2c, in);
  CHECK(!gate.permits() && gate.blocksSink(), "late ON cannot revive an isolated lease");
  r.cp.regs[PIANO_CP_REG_REVERSE] = 0x85;
  r.cp.regs[ReverseVbus::kReverseMode] = 0x92;
  in.cleanup = true;
  gate.step(r.i2c, in);
  CHECK(!gate.ownsHardware() && !gate.permits() && r.cp.regs[ReverseVbus::kGate] == 2, "detach clears manual enable with readback");
  CHECK(r.cp.regs[PIANO_CP_REG_REVERSE] == 1 && r.cp.regs[ReverseVbus::kReverseMode] == 2, "detach clears only reverse bits");
  gate.newRequest();
  in.cleanup = false;
  gate.step(r.i2c, in);
  CHECK(gate.permits(), "a fresh ticket can enable again after verified retirement");
}

static void testReverseFaults()
{
  {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs in{true, true, true, true, false, true, true, true, false, false};
    gate.step(r.i2c, in);
    CHECK(gate.permits(), "verified source before actuator telemetry disappears");
    in.gate = false;
    gate.step(r.i2c, in);
    CHECK(!gate.permits() && (r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask) == ReverseVbus::kManual,
          "lost actuator readback revokes and disables");
  }
  for (unsigned write : {1u, 2u}) {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs in{true, true, true, true, false, true, true, true, false, false};
    r.cp.ignoreWrite = write;
    gate.step(r.i2c, in);
    CHECK(!gate.permits() && (r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask) == ReverseVbus::kManual,
          "failed ON write %u forces the gate off", write);
    gate.step(r.i2c, in);
    CHECK(!gate.permits(), "failed ticket cannot be retried as a new enable");
  }

  for (unsigned reg : {unsigned(ReverseVbus::kGate), unsigned(ReverseVbus::kReverseMode), PIANO_CP_REG_REVERSE, PIANO_CP_REG_CTRL2}) {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs in{true, true, true, true, false, true, true, true, false, false};
    gate.step(r.i2c, in);
    CHECK(gate.permits(), "lease enabled before fault injection");
    r.cp.stuckReg = int(reg);
    r.cp.regs[ReverseVbus::kReverseMode] = 0x92;
    r.cp.regs[PIANO_CP_REG_REVERSE] = 0x84;
    r.cp.regs[PIANO_CP_REG_CTRL2] = PIANO_CP_EN_BYPASS;
    r.cp.regs[PIANO_CP_REG_STAT_FIRST] = 0x80;  // protection trip seen during active monitor
    gate.step(r.i2c, in);
    CHECK(!gate.permits() && gate.ownsHardware() && gate.blocksSink() && !gate.safeForSleep(),
          "readback failure at %#x keeps ownership and defers sleep", reg);
    r.cp.stuckReg = -1;
    in.request = false;
    gate.step(r.i2c, in);
    CHECK(!gate.permits() && gate.ownsHardware() && gate.safeForSleep() &&
          (r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask) == ReverseVbus::kManual,
          "revocation retry verifies isolation at %#x without reopening the gate", reg);
    in.cleanup = true;
    gate.step(r.i2c, in);
    CHECK(!gate.ownsHardware() && !(r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask),
          "detach returns gate control after verified cleanup at %#x", reg);
  }
}

// G3 (P7, the loan cycle at the SC8541 gate): the boost arms only after the charging settle, a charging restart
// mid-loan isolates it (the back-feed interlock), the physical detach returns the gate, and a DFP (the Mac) at
// boot never sees a single SC8541 access.
static void testSourceLoanSettle()
{
  // (a) daily CP+MiPPS still running (the pump owns the source, MiPPS in flight): the gate waits, no access at all
  {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs busy{true, true, true, false, true, true, true, true, false, false};
    gate.newRequest();
    for (unsigned i = 0; i < 4; ++i) gate.step(r.i2c, busy);
    CHECK(gate.state() == ReverseVbus::State::waiting && !gate.permits() && !r.cp.reads && !r.cp.writes,
          "charging busy: the gate waits with zero SC8541 access (settled confirmation before the boost)");
  }
  // (a) the settle completed (a fresh ticket after the stand-down): the boost arms with readback, then the
  // interlock isolates it the moment charging tries to come back, until the independent physical detach.
  {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs settled{true, true, true, true, false, true, true, true, false, false};
    gate.newRequest();
    gate.step(r.i2c, settled);
    CHECK(gate.permits() && gate.ownsHardware() && gate.blocksSink() && r.cp.writes == 2 &&
          r.cp.regs[ReverseVbus::kGate] == (ReverseVbus::kManual | ReverseVbus::kOvpGate),
          "settled: the boost arms once (manual gate, OVP off) and the permit commits; sinks blocked while ours");
    ReverseVbus::Inputs resumed{true, true, true, false, true, true, true, true, false, false};
    r.cp.regs[ReverseVbus::kReverseMode] = 0x92;
    r.cp.regs[PIANO_CP_REG_REVERSE] = 0x84;
    gate.step(r.i2c, resumed);
    CHECK(!gate.permits() && gate.ownsHardware() && gate.state() == ReverseVbus::State::isolated &&
          (r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask) == ReverseVbus::kManual,
          "a charging restart mid-loan isolates the boost and keeps ownership until the detach");
    CHECK((r.cp.regs[PIANO_CP_REG_CTRL2] & ReverseVbus::kCpMode) == 0 &&
          (r.cp.regs[PIANO_CP_REG_REVERSE] & 0x84) == 0 && (r.cp.regs[ReverseVbus::kReverseMode] & 0x90) == 0,
          "isolation clears the pump mode and the reverse bits");
    resumed.cleanup = true;   // the independent physical detach
    gate.step(r.i2c, resumed);
    CHECK(!gate.ownsHardware() && !(r.cp.regs[ReverseVbus::kGate] & ReverseVbus::kGateMask),
          "the detach returns the gate to the firmware");
    resumed.request = false;
    gate.step(r.i2c, resumed);
    CHECK(gate.state() == ReverseVbus::State::idle, "the retired ticket leaves the gate idle");
    gate.newRequest();
    resumed.cleanup = false;
    resumed.request = true;
    resumed.settled = true;
    resumed.forward = false;
    gate.step(r.i2c, resumed);
    CHECK(gate.permits(), "a fresh settled ticket arms again (the cycle is repeatable)");
  }
  // (b) Mac DFP plugged at boot: we sink, no route, no boost evidence — never a single reverse attempt
  {
    Rig r;
    ReverseVbus gate;
    ReverseVbus::Inputs dfp{true, false, false, true, false, true, false, false, false, false};
    for (unsigned i = 0; i < 8; ++i) gate.step(r.i2c, dfp);
    CHECK(gate.state() == ReverseVbus::State::waiting && !gate.permits() && !r.cp.reads && !r.cp.writes,
          "Mac DFP at boot: zero reverse-boost attempts (no SC8541 read or write)");
    gate.step(r.i2c, {});
    CHECK(gate.state() == ReverseVbus::State::idle && !r.cp.reads && !r.cp.writes,
          "the retired ticket: back to idle, still zero access");
  }
}

// 20261206-usb-host: the source lease follows the firmware-sourced VBUS (FirmwareSource.h). The live OTG plug of 12-06 (pad2:
// OTG boost/gate status 0, VBUS 5.08 V, 137 mA, notification 10 unknown) gets its permit for a whole 10 s loan window, and the
// SC8541 sees zero writes: with piano-power-reverse-vbus=0 PianoPower never steps the gate (zero access); with it =1 the gate is
// stepped with the live inputs (no boost status) and only reads. A detach drops the permit; the gate still writes nothing.
static void testFirmwareSourceNoSc8541()
{
  FwSourceSample live;
  live.wanted = true;
  live.portOk = live.attached = live.sinkSeen = true;
  live.typecMisc = 0xcb;
  live.contract = live.ownBus = live.boardAcked = live.settled = live.gaugesFresh = true;
  auto at = [](int32_t v) { FwReading r; r.has = true; r.ageMs = 400; r.value = v; return r; };
  live.plugin = at(1); live.snkSrc = at(2); live.typecMode = at(5);
  live.busUv = at(5080000); live.ibusUa = at(137000); live.lpd = at(0);
  live.connValid = 3; live.connMilliC[0] = live.connMilliC[1] = 31000;
  for (int reverseVbus = 0; reverseVbus < 2; ++reverseVbus) {
    for (int notification10 = 0; notification10 < 2; ++notification10) {
      Rig r;
      ReverseVbus gate;
      FirmwareSource fw;
      gate.newRequest();
      unsigned permits = 0;
      for (unsigned pass = 0; pass < 100; ++pass) {   // 10 s of 100 ms passes
        if (fw.step(live) == FwSourceWhy::ok) ++permits;
        if (reverseVbus) {
          // the kext's gate inputs for this plug: route yes, settled, pen off, OTG boost (0x200d) 0, OTG gate (0x200e) 0
          ReverseVbus::Inputs in{true, true, notification10 != 0, true, false, true, false, false, false, false};
          gate.step(r.i2c, in);
        }
        r.advanceMs(100);
      }
      CHECK(permits == 100 && fw.granted(), "reverse-vbus %d, notification 10 %d: the firmware permit holds every pass",
            reverseVbus, notification10);
      CHECK(!r.cp.writes && !gate.ownsHardware() && !gate.permits(),
            "reverse-vbus %d, notification 10 %d: zero SC8541 writes on the firmware path", reverseVbus, notification10);
      CHECK(reverseVbus || !r.cp.reads, "reverse-vbus 0: not even an SC8541 read");
      FwSourceSample gone = live;
      gone.attached = gone.sinkSeen = false;
      CHECK(fw.step(gone) == FwSourceWhy::detached && !fw.granted(), "the detach drops the permit");
      if (reverseVbus) gate.step(r.i2c, {true, false, false, true, false, true, false, false, false, true});
      CHECK(!r.cp.writes, "the detach writes nothing to the SC8541 either (the gate never armed)");
    }
  }
}

int main()
{
  testAllowlist();
  testGaugeNeverWritten();
  testProbe();
  testStart();
  testStopReplay();
  testVacOvp();
  testReadback();
  testNak();
  testOneBadTransfer();
  testNeverRepeated();
  testOneBadValue();
  testStuckBus();
  testStopStuck();
  testRenew();
  testPhysicalProof();
  testBusOcp();
  testAdc();
  testWatchdogUnderLoad();
  testReverseGate();
  testReverseFaults();
  testSourceLoanSettle();
  testFirmwareSourceNoSc8541();
  std::printf("cp_driver_host: %d passed, %d failed\n", gPass, gFail);
  return gFail ? 1 : 0;
}
