// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoTorch's portable part (FlashHw.h, TorchCore.h, TorchSpmi.h) against a model of the SPMI arbiter v7 (APID map,
// owner table, EE 0's observer channels, the owner write channels) with the PM8550 flash module and two other peripherals:
//   - level 1: only observer reads of the flash APID, never a write, never another peripheral, never past its 256 bytes;
//   - the refusals (no APID, another owner, not a flash module, the three-channel layout, channels 3/4 in use, a partial survey);
//   - the on sequence: only the twelve allowlisted registers of PPID 0x1ee, masked read-modify-write (other bits kept), each read
//     back; 50 mA -> ITARGET 4 on both channels, default clamp 39, 5 mA steps, software strobe, timers off; the hard 400 mA cap;
//   - off; a read-back mismatch and a denied write (both: off attempted, the state off);
//   - the guard: the time limit, the module's thermal/current/voltage/short bits, no temperature or supply limit of our own,
//     one unreadable poll tolerated and two not, the enables found off.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoPower torch_host.cpp -o /tmp/torch_host && /tmp/torch_host
#include "TorchSpmi.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>
#include <vector>

using namespace pianotorch;
using pianopower::Window;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// --------------------------------------------------------------------------------------------------------- the arbiter model
struct Arbiter {
  struct Apid {
    uint16_t ppid;
    uint32_t owner;
  };
  std::vector<Apid> apids;
  std::map<uint32_t, uint8_t> pmic;               // ppid << 8 | reg
  std::map<uint32_t, bool> ignoresWrites;          // a register that keeps its value (a read-back mismatch)
  std::map<uint8_t, bool> unreadableRegs;
  std::map<int, uint32_t> obsvStatus, obsvD0, obsvD1;
  std::map<int, uint32_t> chnlStatus, chnlData;
  std::vector<std::tuple<uint16_t, uint8_t, unsigned>> reads;   // ppid, reg, bytes
  std::vector<std::tuple<uint16_t, uint8_t, uint8_t>> writes;   // ppid, reg, value
  unsigned failReads = 0;                                       // the next N observer reads fail (status error)
  unsigned writeAttempts = 0, failWriteAt = 0;
  uint32_t failedWriteStatus = 0;
  bool applyFailedWrite = false;

  uint8_t &r(uint16_t ppid, uint8_t reg) { return pmic[uint32_t(ppid) << 8 | reg]; }
  uint8_t flash(uint8_t reg) { return r(kPpid, reg); }

  uint32_t rd(Window w, uint32_t off)
  {
    if (w == Window::core) {
      if (off == 0) return 0x70020000;
      if (off == 4) return uint32_t(apids.size());
      if (off >= 0x2000 && off < 0x2000 + 4 * apids.size()) return uint32_t(apids[(off - 0x2000) / 4].ppid) << 8;
      return 0;
    }
    if (w == Window::cnfg) return off / 4 < apids.size() ? apids[off / 4].owner : 0;
    const int apid = int(off / 0x20);
    switch (off % 0x20) {
      case 0x08: return obsvStatus[apid];
      case 0x18: return obsvD0[apid];
      case 0x1c: return obsvD1[apid];
    }
    return 0;
  }
  void wr(Window w, uint32_t off, uint32_t value)
  {
    CHECK(w == Window::obsv);
    if (w != Window::obsv || off % 0x20 != 0) return;
    const int apid = int(off / 0x20);
    CHECK((value >> 27) == 1);   // an extended read: the observer channel never writes
    const uint8_t reg = uint8_t(value >> 4);
    const unsigned bytes = (value & 7) + 1;
    const uint16_t ppid = apids[apid].ppid;
    reads.emplace_back(ppid, reg, bytes);
    CHECK(unsigned(reg) + bytes <= 0x100);
    if (failReads || unreadableRegs[reg]) {
      if (failReads) --failReads;
      obsvStatus[apid] = 0x3;
      return;
    }
    uint32_t lo = 0, hi = 0;
    for (unsigned b = 0; b < bytes; ++b) (b < 4 ? lo : hi) |= uint32_t(r(ppid, uint8_t(reg + b))) << (8 * (b & 3));
    obsvD0[apid] = lo;
    obsvD1[apid] = hi;
    obsvStatus[apid] = 1;
  }
  // the owner channel of one APID (offsets into its 0x20 bytes)
  uint32_t chRd(int apid, uint32_t off) { return off == kChnlStatus ? chnlStatus[apid] : 0; }
  void chWr(int apid, uint32_t off, uint32_t value)
  {
    if (off == kChnlWdata0) {
      chnlData[apid] = value;
      return;
    }
    CHECK(off == kChnlCmd);
    CHECK((value >> 27) == kOpExtWriteL && (value & 7) == 0);
    const uint8_t reg = uint8_t(value >> 4);
    const uint16_t ppid = apids[apid].ppid;
    const bool fail = ++writeAttempts == failWriteAt;
    if (apids[apid].owner != 0) {
      chnlStatus[apid] = 0x5;   // done + denied
      return;
    }
    if (!fail || applyFailedWrite) {
      writes.emplace_back(ppid, reg, uint8_t(chnlData[apid]));
      if (!ignoresWrites[uint32_t(ppid) << 8 | reg]) r(ppid, reg) = uint8_t(chnlData[apid]);
    }
    chnlStatus[apid] = fail ? failedWriteStatus : 1;
  }
};

static Arbiter *gArb;
static uint32_t ioRd(void *, Window w, uint32_t off) { return gArb->rd(w, off); }
static void ioWr(void *, Window w, uint32_t off, uint32_t v) { gArb->wr(w, off, v); }
static void ioDelay(void *, unsigned) {}
static int gChApid;
static uint32_t chRd(void *, uint32_t off) { return gArb->chRd(gChApid, off); }
static void chWr(void *, uint32_t off, uint32_t v) { gArb->chWr(gChApid, off, v); }
static const pianopower::Io kIo = {nullptr, ioRd, ioWr, ioDelay};
static const ChnlIo kChnl = {nullptr, chRd, chWr, ioDelay};

// Piano's PMICs as far as the test needs: the PON (SID 0), a PM8550 GPIO, the flash module (four channels, off, reset values 0).
static void piano(Arbiter &a, uint32_t flashOwner = 0)
{
  a = Arbiter();
  a.apids = {{0x013, 0}, {0x18d, 0}, {kPpid, flashOwner}};
  a.r(kPpid, kRegRevision) = 0x02;
  a.r(kPpid, kRegType) = kTypeFlash;
  a.r(kPpid, kRegSubtype) = kSubtype4ch;
  a.r(kPpid, kRegThermThrsh1) = 0x03;
  a.r(kPpid, kRegThermThrsh2) = 0x01;
  a.r(0x013, 0x10) = 0x80;
  gArb = &a;
}

struct Port {
  SpmiPort port;
  Bus bus;
  explicit Port(bool writes)
  {
    const pianopower::Arbiter arb = pianopower::spmiArbiter(kIo);
    const pianopower::Apid ap = pianopower::spmiFindApid(kIo, arb, kPpid);
    port.io = &kIo;
    port.apid = ap.apid;
    gChApid = ap.apid;
    port.chnl = writes ? &kChnl : nullptr;
    bus = portBus(port);
  }
};

constexpr uint8_t kRtLit = 0x30;   // INT_RT_STS of a lit lamp on both tablets (2026-12-31, 2027-01-01): bit 4, all channels ramped up

static bool inAllowlist(uint8_t reg)
{
  for (const Writable &w : kWritable)
    if (w.reg == reg) return true;
  return false;
}

// Every read is of the flash APID, at most 8 bytes, inside its 256 bytes; every write is to an allowlisted register of it.
static bool onlyFlash(const Arbiter &a)
{
  for (const auto &[ppid, reg, bytes] : a.reads)
    if (ppid != kPpid || unsigned(reg) + bytes > 0x100 || bytes > 8) return false;
  for (const auto &[ppid, reg, value] : a.writes)
    if (ppid != kPpid || !inAllowlist(reg)) return false;
  return true;
}

static void testConstants()
{
  CHECK(kPpid == 0x1ee);
  CHECK(itargetForMa(50) == 4 && itargetForMa(100) == 9 && itargetForMa(400) == 39 && itargetForMa(10) == 0 && itargetForMa(5) == 0);
  CHECK(itargetForMa(45) == 3 && maForItarget(3) == 40);   // rounds down, never up
  CHECK(kDefaultLevel == 2 && kOnMa == 400 && kHardMaxMa == 400);
  CHECK(clampMa(500, 100) == 100 && clampMa(1, 100) == 10 && clampMa(80, 500) == 80 && clampMa(500, 500) == 400);
  CHECK(boundedRequest(0, 100) == 0 && boundedRequest(50, 100) == 50 && boundedRequest(1ull << 32, 100) == 100);
  CHECK(boundedRequest(UINT64_MAX, 1800) == 1800);
  CHECK(clampForMa(100) == 9 && clampForMa(60) == 5 && clampForMa(400) == 39);
  CHECK(writable(kRegThermThrsh1, 0x07) && writable(kRegThermThrsh2, 0x07) && !writable(0xd0, 0xff) && !writable(0x3d, 0xff));
  CHECK(!writable(kRegChanEn, 0x10) && !writable(kRegIres, 0x10) && !writable(kRegModuleEn, 0x7f) && !writable(kRegChanEn, 0));
  CHECK(!writable(kRegChanEn, 0x0c) && !writable(kRegItarget0 + 2, 0x7f));
  const Faults f = decodeFaults(0x04, 0x20, 0x00, kPianoChannelMask);
  CHECK(f.shortCircuit && f.thermal && !f.current && !f.voltage && !f.timeout && !f.open);
  const Faults o = decodeFaults(0x02, 0, 0, kPianoChannelMask);
  CHECK(o.open && !o.shortCircuit && o.any());   // channel 0's open bit (the no-light signature)
  CHECK(!decodeFaults(0x10, 0, 0x10, kPianoChannelMask).any());   // channel 2's bits are not piano's
  CHECK(std::strcmp(strobeName(0x01), "software, level, active high") == 0);
  char faults[80];
  formatFaults(decodeFaults(0x06, 0x01, 0, kPianoChannelMask), faults, sizeof faults);
  CHECK(std::strcmp(faults, "SHORT OPEN LOW-SUPPLY") == 0);
  formatFaults(Faults(), faults, sizeof faults);
  CHECK(std::strcmp(faults, "none") == 0);
}

static void testAllowlist()
{
  uint8_t masks[256] = {};
  for (unsigned ch = 0; ch < 2; ++ch) {
    masks[kRegTimer0 + ch] = 0xff;
    masks[kRegItarget0 + ch] = 0x7f;
    masks[kRegStrobe0 + ch] = 0x7f;
  }
  masks[kRegModuleEn] = 0x80;
  masks[kRegIres] = 3;
  masks[kRegChanEn] = 3;
  masks[kRegThermThrsh1] = masks[kRegThermThrsh2] = 7;
  masks[kRegTorchClamp] = 0x7f;
  unsigned registers = 0;
  for (unsigned reg = 0; reg < 256; ++reg) {
    registers += masks[reg] != 0;
    for (unsigned mask = 0; mask < 256; ++mask)
      CHECK(writable(uint8_t(reg), uint8_t(mask)) == (mask && !(mask & ~masks[reg])));
  }
  CHECK(registers == 12 && sizeof kWritable / sizeof kWritable[0] == 12);
}

static void testRequestBoundaries()
{
  Arbiter a;
  piano(a);
  Port p(true);
  Torch t(p.bus, kHardMaxMa);
  const struct { uint64_t request; unsigned current; } cases[] = {
    {0, 0}, {1, 10}, {9, 10}, {10, 10}, {11, 10}, {99, 90}, {100, 100}, {200, 200}, {399, 390}, {400, 400}, {401, 400},
    {UINT32_MAX, 400}, {1ull << 32, 400}, {(1ull << 32) + 1, 400}, {UINT64_MAX, 400},
  };
  for (const auto &[raw, current] : cases) {
    const auto o = t.request(0, boundedRequest(raw, kHardMaxMa), boundedRequest(1ull << 32, UINT32_MAX));
    CHECK(o.steps.ok && o.lit == (current != 0) && t.ma() == current);
    CHECK(t.maxMa() == 400 && !(a.flash(kRegChanEn) & ~kPianoChannelMask));
    if (current) {
      const uint8_t target = uint8_t(current / 10 - 1);
      CHECK(a.flash(kRegItarget0) == target && a.flash(kRegItarget0 + 1) == target && a.flash(kRegTorchClamp) == 39);
      CHECK(a.flash(kRegChanEn) == kPianoChannelMask && (a.flash(kRegModuleEn) & kModuleEnBit));
      CHECK(t.deadlineMs() == uint64_t(UINT32_MAX) * 1000 && t.turnOff(1, Reason::user).steps.ok);
    }
    CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
  }
}

static void testSurvey()
{
  Arbiter a;
  piano(a);
  Port p(false);
  CHECK(p.port.apid == 2);
  const Survey s = survey(p.bus);
  CHECK(s.identity && s.flash && s.fourChannel && s.complete && s.failures == 0);
  CHECK(s.revision == 0x02 && !s.lit() && s.reg[kRegThermThrsh1] == 0x03);
  CHECK(a.writes.empty() && onlyFlash(a));
  CHECK(writeRefusal(s, p.port.apid, 0) == nullptr);
  CHECK(writeRefusal(s, -1, 0) != nullptr && writeRefusal(s, 2, 2) != nullptr);
  // level 1 has no write path at all: put() refuses before any bus access
  Controller c(p.bus);
  StepResult r;
  CHECK(!c.put(r, kRegChanEn, 0x03, 0x03) && r.refused == 1 && a.writes.empty());

  // not a flash module: only the identity read
  piano(a);
  a.r(kPpid, kRegType) = 0x51;
  Port q(false);
  const Survey t = survey(q.bus);
  CHECK(t.identity && !t.flash && t.reads == 1 && writeRefusal(t, 2, 0) != nullptr);
  // three channels: read and logged, never written
  piano(a);
  a.r(kPpid, kRegSubtype) = kSubtype3chPm8150;
  Port q3(false);
  const Survey u = survey(q3.bus);
  CHECK(u.flash && !u.fourChannel && writeRefusal(u, 2, 0) != nullptr);
  // someone else's channel on
  piano(a);
  a.r(kPpid, kRegChanEn) = 0x04;
  Port q4(false);
  CHECK(writeRefusal(survey(q4.bus), 2, 0) != nullptr);
  // a read that fails: told, and refused only when it is the one with the enables (every write reads its register first)
  piano(a);
  Port q5(false);
  a.failReads = 0;
  Survey v = survey(q5.bus);
  CHECK(v.complete);
  a.reads.clear();
  a.failReads = 0;
  // fail the second range read
  struct Once {
    static bool read(void *ctx, uint8_t reg, uint8_t *value, unsigned bytes)
    {
      if (reg == 0x10) return false;
      return portRead(ctx, reg, value, bytes);
    }
  };
  Bus flaky = q5.bus;
  flaky.read = Once::read;
  v = survey(flaky);
  CHECK(!v.complete && v.failures == 1 && writeRefusal(v, 2, 0) == nullptr);
  flaky.read = [](void *ctx, uint8_t reg, uint8_t *value, unsigned bytes) { return reg != 0x48 && portRead(ctx, reg, value, bytes); };
  CHECK(writeRefusal(survey(flaky), 2, 0) != nullptr);
}

static void testOnOff()
{
  Arbiter a;
  piano(a);
  a.r(kPpid, kRegIres) = 0x04;        // channel 3's bit: kept
  a.r(kPpid, kRegModuleEn) = 0x01;    // a low bit: kept
  a.r(kPpid, kRegItarget0) = 0x80;    // bit 7: kept
  Port p(true);
  Torch t(p.bus, kHardMaxMa);
  char line[120];
  t.describe(0, line, sizeof line);
  CHECK(std::strcmp(line, "off") == 0);
  Torch::Outcome o = t.request(1000, kOnMa, 0);
  CHECK(o.lit && o.steps.ok && o.steps.writes == 16 && o.steps.readbacks == 16 && t.ma() == 400 && t.itarget() == 39);
  CHECK(a.flash(kRegModuleEn) == 0x81 && a.flash(kRegChanEn) == 0x03 && a.flash(kRegIres) == 0x07);
  CHECK(a.flash(kRegItarget0) == 0xa7 && a.flash(kRegItarget0 + 1) == 39 && a.flash(kRegTorchClamp) == 39);
  CHECK(a.flash(kRegStrobe0) == 0x01 && a.flash(kRegStrobe0 + 1) == 0x01 && a.flash(kRegTimer0) == 0 && a.flash(kRegTimer0 + 1) == 0);
  CHECK(onlyFlash(a));
  CHECK(t.deadlineMs() == UINT64_MAX);
  t.describe(1000, line, sizeof line);
  CHECK(std::strcmp(line, "on 400 mA (2 x 200 mA, itarget 39)") == 0);

  a.writes.clear();
  o = t.request(2000, 0, 0);
  CHECK(!o.lit && o.steps.ok && o.steps.writes == 4 && !t.lit() && t.lastReason() == Reason::user);
  CHECK(a.flash(kRegModuleEn) == 0x01 && a.flash(kRegChanEn) == 0 && a.flash(kRegItarget0) == 0x80 && a.flash(kRegItarget0 + 1) == 0);
  t.describe(2000, line, sizeof line);
  CHECK(std::strcmp(line, "off (asked)") == 0);

  // clamped to the configured default cap (400 mA) and lower custom caps
  o = t.request(3000, 900, 99999);
  CHECK(o.lit && t.ma() == 400 && t.itarget() == 39 && t.deadlineMs() == 3000 + 99999 * 1000);
  t.request(3001, 0, 0);
  Torch ubuntuCap(p.bus, kUbuntuTorchMaxMa);
  o = ubuntuCap.request(3500, 400, 10);
  CHECK(o.lit && ubuntuCap.ma() == 100 && a.flash(kRegItarget0 + 1) == 9 && a.flash(kRegTorchClamp) == 9);
  ubuntuCap.request(3600, 0, 0);
  Torch low(p.bus, 60);
  o = low.request(4000, 100, 10);
  CHECK(o.lit && low.ma() == 60 && a.flash(kRegItarget0 + 1) == 5 && a.flash(kRegTorchClamp) == 5);
  low.request(4500, 0, 0);
  Torch oversized(p.bus, 500);
  o = oversized.request(5000, 500, 10);
  CHECK(o.lit && oversized.maxMa() == 400 && oversized.ma() == 400 && oversized.itarget() == 39);
  CHECK((a.flash(kRegItarget0) & kItargetMask) == 39 && a.flash(kRegItarget0 + 1) == 39 && a.flash(kRegTorchClamp) == 39);
  oversized.request(6000, 0, 0);
  Controller c(p.bus);
  const StepResult capped = c.on(60, 60);
  CHECK(capped.ok && a.flash(kRegItarget0 + 1) == 39 && a.flash(kRegTorchClamp) == 39);
  c.off();
  const StepResult lowerClamp = c.on(77, 5);
  CHECK(lowerClamp.ok && a.flash(kRegItarget0 + 1) == 5 && a.flash(kRegTorchClamp) == 5);
  c.off();

  a.writes.clear();
  a.r(kPpid, kRegIres) = 0x03;      // the piano pair's bits stand
  CHECK(!c.on(4, 9, 0x0c).ok && a.writes.empty());
  CHECK(!c.off(0x0c).ok && a.writes.empty());
  StepResult unauthorized;
  CHECK(!c.put(unauthorized, kRegIres, 0x04, 0x04) && a.writes.empty());
  CHECK(!c.put(unauthorized, kRegTimer0 + 3, 0xff, 0) && a.writes.empty());
  a.r(kPpid, kRegChanEn) = 0x04;
  CHECK(!c.on(9, 9).ok && a.writes.empty());
}

static void testFailures()
{
  Arbiter a;
  piano(a);
  a.ignoresWrites[uint32_t(kPpid) << 8 | (kRegItarget0 + 1)] = true;
  a.r(kPpid, kRegItarget0 + 1) = 0x11;
  Port p(true);
  Torch t(p.bus, 100);
  Torch::Outcome o = t.request(1000, 50, 0);
  CHECK(!o.lit && !t.lit() && o.reason == Reason::writeFailed && o.steps.why && o.steps.failedReg == kRegItarget0 + 1);
  CHECK(o.steps.failedWant == 4 && o.steps.failedGot == 0x11);
  CHECK(a.flash(kRegModuleEn) == 0 && a.flash(kRegChanEn) == 0);   // never enabled, and off ran
  o = t.request(1000 + 59000, 50, 0);
  CHECK(!o.lit && o.reason == Reason::writeFailed && t.needsOff());
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);   // still retrying OFF
  a.ignoresWrites.clear();
  t.poll(1000 + 59500);
  o = t.request(1000 + 60000, 50, 0);
  CHECK(o.lit);
  t.request(70000, 0, 0);

  // the arbiter denies (another owner): the first write fails, nothing changes
  piano(a, 3);
  Port q(true);
  Torch u(q.bus, 100);
  o = u.request(1000, 50, 0);
  CHECK(!o.lit && o.reason == Reason::writeFailed && a.writes.empty() && q.port.writeFailures >= 1 && (q.port.lastWriteStatus & 0xe));

  // a fault the module reports right after on: off again
  piano(a);
  a.r(kPpid, kRegStatus2) = kSts2Otst1;
  Port r(true);
  Torch w(r.bus, 100);
  o = w.request(1000, 50, 0);
  CHECK(!o.lit && o.reason == Reason::pmicThermal && a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
}

static void testGuard()
{
  Arbiter a;
  piano(a);
  Port p(true);
  Torch t(p.bus, 100);
  a.r(kPpid, kRegIntRtSts) = kRtLit;
  // the time limit
  CHECK(t.request(0, 50, 5).lit);
  CHECK(t.poll(4000).lit);
  Torch::Outcome o = t.poll(5000);
  CHECK(!o.lit && o.reason == Reason::timeout && a.flash(kRegChanEn) == 0);
  // the module's own bits, while on
  CHECK(t.request(10000, 50, 0).lit);
  // a low supply and the current limits are told, not acted on, as in the stock drivers (W-504)
  a.r(kPpid, kRegStatus2) = kSts2BobIlimS1 | kSts2BobIlimS2 | kSts2BclIbat | kSts2VphLow;
  CHECK(t.poll(11000).lit && t.request(11500, 100, 0).lit);
  char line[128];
  t.describe(11500, line, sizeof line);
  CHECK(!strcmp(line, "on 100 mA (2 x 50 mA, itarget 9); the module reports CURRENT-LIMIT LOW-SUPPLY"));
  CHECK(t.request(11600, 0, 0).steps.ok && t.request(11700, 50, 0).lit);   // and a new press lights the lamp
  a.r(kPpid, kRegStatus2) = 0;
  t.poll(11800);
  t.describe(11800, line, sizeof line);
  CHECK(!strcmp(line, "on 50 mA (2 x 25 mA, itarget 4)"));
  CHECK(t.request(12000, 50, 0).lit);
  CHECK(t.request(71000, 50, 0).lit);
  a.r(kPpid, kRegStatus1) = 0x01;   // channel 0 short
  o = t.poll(72000);
  CHECK(!o.lit && o.reason == Reason::shortCircuit);
  a.r(kPpid, kRegStatus1) = 0;
  // one unreadable poll is tolerated, two are not
  CHECK(t.request(300000, 50, 0).lit);
  a.failReads = 1;
  CHECK(t.poll(301000).lit);
  CHECK(t.poll(302000).lit);
  // spmiRead retries a failed command four times (SpmiObserver.h), so a single failed command no longer makes a poll unreadable:
  // from here every read fails, the first unreadable poll is tolerated, the second is not
  a.failReads = 1000;
  CHECK(t.poll(303000).lit);
  o = t.poll(304000);
  CHECK(!o.lit && o.reason == Reason::statusUnreadable);
  a.failReads = 0;
  CHECK(t.poll(305000).steps.ok && !t.needsOff());
  // someone (or the module) turned the channels off
  CHECK(t.request(400000, 50, 0).lit);
  a.r(kPpid, kRegChanEn) = 0x01;
  o = t.poll(401000);
  CHECK(!o.lit && o.reason == Reason::lostState);
  // sleep and shutdown: off with their reason
  CHECK(t.request(500000, 50, 0).lit);
  o = t.turnOff(500500, Reason::sleep);
  CHECK(!o.lit && t.lastReason() == Reason::sleep && a.flash(kRegModuleEn) == 0);
  a.r(kPpid, kRegStatus1) = 0x02;
  a.r(kPpid, kRegIntRtSts) = kRtFault;
  CHECK(t.request(600000, 50, 0).lit && t.poll(601000).lit);
  a.r(kPpid, kRegStatus1) |= 0x04;
  CHECK(t.poll(602000).reason == Reason::shortCircuit && !a.flash(kRegChanEn));
  CHECK(onlyFlash(a));
}

// W-555: a level change of a lamp that is up writes the steps and the targets only, as the vendor's driver does. A lamp the
// module does not call up is set up from the start, and the guard says so.
// The lamp's supply (W-555). The model is what tablet 1 showed on 2027-01-01 with a cool lamp: 0.75 V or more between the battery
// and BOB1's set point, and the ramp is taken back at its first step (rt 49, no bit 4), at every current.
static std::vector<unsigned> gBob1Votes;
static bool gBob1Refuses;
static size_t gWritesAtVote;
static Arbiter *gLamp;
static bool voteBob1(void *, bool lit)
{
  gBob1Votes.push_back(lit ? kBob1LitMv : kBob1RestMv);
  gWritesAtVote = gLamp->writes.size();
  return !gBob1Refuses;
}
static void testSupply()
{
  constexpr unsigned kOthersMv = 3484;
  for (bool vote : {false, true}) {
    for (unsigned batteryMv : {3700u, 4200u, 4240u, 4350u, 4480u}) {
      for (unsigned ma : {10u, 100u, 200u, 400u}) {
        Arbiter a;
        piano(a);
        gLamp = &a;
        gBob1Votes.clear();
        Port p(true);
        Bus bus = p.bus;
        if (vote) bus.supply = voteBob1;
        Torch t(bus, 400);
        CHECK(t.request(0, ma, 0).lit);
        const unsigned bob1 = gBob1Votes.empty() ? kOthersMv : std::max(kOthersMv, gBob1Votes.back());
        a.r(kPpid, kRegIntRtSts) = batteryMv >= bob1 + 750 ? 0x49 : kRtLit;
        CHECK(t.poll(1000).lit);
        char line[160];
        t.describe(1000, line, sizeof line);
        CHECK(!std::strstr(line, "NO-RAMP-UP") == (vote || batteryMv < kOthersMv + 750));
      }
    }
  }

  Arbiter a;
  piano(a);
  gLamp = &a;
  gBob1Votes.clear();
  Port p(true);
  Bus bus = p.bus;
  bus.supply = voteBob1;
  Torch t(bus, 400);
  using Votes = std::vector<unsigned>;
  const Votes up = {kBob1LitMv}, both = {kBob1LitMv, kBob1RestMv};
  CHECK(!t.checkBootState(0, survey(bus)).steps.writes && gBob1Votes.empty());   // nothing before the first on
  // up before the 12 writes that set the lamp on, once; a level change and the guard leave it; back after the off's writes
  CHECK(t.request(0, 400, 0).lit && gBob1Votes == up && gWritesAtVote + 12 == a.writes.size());
  a.r(kPpid, kRegIntRtSts) = kRtLit;
  CHECK(t.request(1000, 100, 0).lit && t.poll(2000).lit && gBob1Votes == up);
  const size_t lit = a.writes.size();
  CHECK(t.request(3000, 0, 0).steps.ok && gBob1Votes == both && gWritesAtVote == lit + 4);
  CHECK(t.request(3500, 0, 0).steps.ok && gBob1Votes == both);   // off again: nothing to take back
  // the time limit, a fault and a sleep take it back too
  gBob1Votes.clear();
  CHECK(t.request(4000, 400, 1).lit && !t.poll(5000).lit && gBob1Votes == both);
  gBob1Votes.clear();
  a.r(kPpid, kRegIntRtSts) = 0;
  CHECK(t.request(6000, 400, 0).lit);
  CHECK(t.quiesce(6500, Reason::sleep).steps.ok && gBob1Votes == both);
  t.resume();
  // a vote that fails: the lamp is tried all the same, and the rest vote still follows
  gBob1Votes.clear();
  gBob1Refuses = true;
  CHECK(t.request(7000, 400, 0).lit && t.request(8000, 0, 0).steps.ok && gBob1Votes == both);
  gBob1Refuses = false;
  CHECK(t.request(8500, 0, 0).steps.ok && gBob1Votes == (Votes{kBob1LitMv, kBob1RestMv, kBob1RestMv}));   // tried again
  // an off that is not confirmed: the lamp may still be lit, so the supply stays until one is
  gBob1Votes.clear();
  CHECK(t.request(9000, 400, 0).lit);
  a.ignoresWrites[uint32_t(kPpid) << 8 | kRegChanEn] = true;
  CHECK(!t.request(9500, 0, 0).steps.ok && t.needsOff() && gBob1Votes == up);
  a.ignoresWrites[uint32_t(kPpid) << 8 | kRegChanEn] = false;
  CHECK(t.poll(10000).steps.ok && !t.needsOff() && gBob1Votes == both);
}

static void testLevelChange()
{
  Arbiter a;
  piano(a);
  Port p(true);
  Torch t(p.bus, kHardMaxMa);
  char line[128];
  const auto written = [&] {
    std::vector<uint8_t> regs;
    for (const auto &[ppid, reg, value] : a.writes) regs.push_back(reg);
    a.writes.clear();
    return regs;
  };
  const std::vector<uint8_t> level = {kRegIres, kRegItarget0, kRegItarget0 + 1};

  CHECK(t.request(0, 400, 0).lit && written().size() == 16);
  t.describe(0, line, sizeof line);
  CHECK(!std::strcmp(line, "on 400 mA (2 x 200 mA, itarget 39)"));   // right after an on the ramp is not judged
  a.r(kPpid, kRegIntRtSts) = kRtLit;
  CHECK(t.poll(1000).lit && written().empty());
  for (const unsigned ma : {200u, 100u, 200u, 400u}) {
    const Torch::Outcome o = t.request(2000, ma, 7);
    CHECK(o.lit && o.ma == ma && t.ma() == ma && o.steps.writes == 3 && o.steps.readbacks == 3 && written() == level);
    CHECK(a.flash(kRegItarget0) == itargetForMa(ma) && a.flash(kRegItarget0 + 1) == itargetForMa(ma));
    CHECK(a.flash(kRegModuleEn) == 0x80 && a.flash(kRegChanEn) == 3 && a.flash(kRegTorchClamp) == 39 && t.deadlineMs() == 9000);
  }
  // off, then on: the whole sequence again, whatever the bit still says
  CHECK(t.request(3000, 0, 0).steps.ok && written().size() == 4);
  CHECK(t.request(3100, 400, 0).lit && written().size() == 16);

  // on by its registers, but the current never got up
  a.r(kPpid, kRegIntRtSts) = 0;
  CHECK(t.poll(4100).lit && written().empty());
  t.describe(4100, line, sizeof line);
  CHECK(!std::strcmp(line, "on 400 mA (2 x 200 mA, itarget 39); the module reports NO-RAMP-UP"));
  CHECK(t.request(5000, 200, 0).lit && written().size() == 16);
  a.r(kPpid, kRegIntRtSts) = kRtLit;
  CHECK(t.poll(6000).lit);
  t.describe(6000, line, sizeof line);
  CHECK(!std::strcmp(line, "on 200 mA (2 x 100 mA, itarget 19)"));

  // a failed write on the way to another level puts the lamp out, as before
  for (const unsigned step : {1u, 2u, 3u}) {
    CHECK(t.request(7000, 200, 0).lit);
    a.failWriteAt = a.writeAttempts + step;
    a.failedWriteStatus = kStatusDone | pianospmi::kDenied;
    const Torch::Outcome o = t.request(7100, 400, 0);
    CHECK(!o.lit && o.reason == Reason::writeFailed && o.cleanedUp && o.cleanup.ok && !t.needsOff());
    CHECK(!a.flash(kRegChanEn) && !(a.flash(kRegModuleEn) & kModuleEnBit));
  }
  // the longest line still fits the driver's state (128 bytes)
  CHECK(t.request(8000, 400, UINT32_MAX / 1000).lit);
  a.r(kPpid, kRegStatus1) = 0x02;
  a.r(kPpid, kRegStatus2) = kSts2VphLow | kSts2BclIbat;
  a.r(kPpid, kRegStatus3) = 0x01;
  a.r(kPpid, kRegIntRtSts) = 0;
  CHECK(t.poll(8000).lit);
  t.describe(8000, line, sizeof line);
  CHECK(!std::strcmp(line, "on 400 mA (2 x 200 mA, itarget 39), off in 4294967 s; the module reports OPEN TIMER-EXPIRED CURRENT-LIMIT LOW-SUPPLY NO-RAMP-UP"));
  CHECK(onlyFlash(a));
}

static void testRegisterChanges()
{
  Arbiter a;
  piano(a);
  Port p(false);
  const Survey before = survey(p.bus);
  char line[160];
  formatChanges(before, survey(p.bus), line, sizeof line);
  CHECK(!std::strcmp(line, "none"));
  a.r(kPpid, 0x4f) = 0x02;
  a.r(kPpid, kRegTorchClamp) = 0x27;
  formatChanges(before, survey(p.bus), line, sizeof line);
  CHECK(!std::strcmp(line, "4f 00>02 ed 00>27"));
  for (unsigned i = 0x50; i < 0xa0; ++i) a.r(kPpid, uint8_t(i)) ^= 0xff;
  for (const unsigned size : {1u, 9u, 10u, 160u}) {   // never past the end, never half a register
    std::memset(line, '#', sizeof line);
    formatChanges(before, survey(p.bus), line, size);
    const size_t length = std::strlen(line);
    CHECK(length < size && (size < 10 || length % 9 == 8));
  }
}

static void testGuardRegressions()
{
  Arbiter a;
  piano(a);
  Port p(true);
  Torch t(p.bus, kHardMaxMa);

  CHECK(t.request(0, 50, 10).lit);
  a.failReads = 1000;
  CHECK(t.poll(250).lit);
  CHECK(t.poll(500).reason == Reason::statusUnreadable);
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);

  a.failReads = 0;
  CHECK(t.poll(1000).steps.ok && !t.needsOff());
  CHECK(t.request(61000, 50, 10).lit);
  a.r(kPpid, kRegIntRtSts) = kRtFault;
  CHECK(t.poll(61500).lit);
  CHECK(t.request(61501, 0, 0).steps.ok);
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);

  piano(a);
  Torch retry(p.bus, kHardMaxMa);
  CHECK(retry.request(0, 50, 1).lit);
  const uint32_t enable = uint32_t(kPpid) << 8 | kRegChanEn;
  a.ignoresWrites[enable] = true;
  CHECK(!retry.poll(1000).steps.ok && a.flash(kRegModuleEn) == 0);
  a.ignoresWrites.erase(enable);
  retry.poll(1500);
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
}

static void testPartialGuardSample()
{
  for (uint8_t lost : {kRegChanEn, kRegModuleEn}) {
    Arbiter a;
    piano(a);
    Port p(true);
    Torch t(p.bus, 100);
    CHECK(t.request(0, 100, 10).lit);
    a.unreadableRegs[kRegStatus1] = true;
    a.r(kPpid, lost) = lost == kRegChanEn ? 1 : 0;
    const auto trip = t.poll(1);
    CHECK(trip.sampled && !trip.live.ok && trip.reason == Reason::lostState && !trip.lit && trip.steps.ok);
    CHECK(trip.steps.writes == 4 && a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
  }
}

static void testActivationSpmiFaults()
{
  // The final channel-enable command may reach the PMIC even if SPMI times out.
  for (unsigned step = 5; step <= 16; ++step) {
    for (uint32_t status : {0u, 0x3u}) {
      Arbiter a;
      piano(a);
      Port p(true);
      Torch t(p.bus, 100);
      a.failWriteAt = step;
      a.failedWriteStatus = status;
      a.applyFailedWrite = status == 0;
      const auto on = t.request(0, 100, 10);
      CHECK(!on.lit && !on.steps.ok && on.reason == Reason::writeFailed && p.port.writeFailures == 1);
      CHECK(on.steps.writes == step - 1 && on.cleanedUp && on.cleanup.ok && on.cleanup.readbacks == 4);
      CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
      CHECK(a.flash(kRegItarget0) == 0 && a.flash(kRegItarget0 + 1) == 0);
      CHECK(!t.needsOff() && onlyFlash(a));
    }
  }
}

static void testTeardownRetry()
{
  Arbiter a;
  piano(a);
  Port p(true);
  Torch t(p.bus, 100);
  CHECK(t.request(0, 100, 10).lit);
  a.apids[gChApid].owner = 1;   // Neither synchronous OFF attempt can reach the PMIC.
  const auto sleep = t.quiesce(1, Reason::sleep);
  CHECK(!sleep.steps.ok && !t.operational() && t.needsOff() && p.port.writeFailures == 8);
  CHECK(a.flash(kRegChanEn) == kPianoChannelMask && a.flash(kRegModuleEn) == kModuleEnBit);
  char state[128];
  t.describe(1, state, sizeof state);
  CHECK(std::strcmp(state, "off unconfirmed (system sleep)") == 0);
  a.apids[gChApid].owner = 0;
  CHECK(!t.request(2, 100, 10).lit && p.port.writeFailures == 8);
  t.resume();
  // An ON request arriving before the worker's next poll must service the pending OFF.
  const auto retry = t.request(3, 100, 10);
  CHECK(!retry.lit && retry.reason == Reason::writeFailed && !t.needsOff());
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
  CHECK(t.request(4, 100, 10).lit);
  a.failWriteAt = a.writeAttempts + 1;
  a.failedWriteStatus = 0;
  const auto shutdown = t.quiesce(5, Reason::shutdown);
  CHECK(shutdown.steps.ok && shutdown.steps.writes == 7 && shutdown.steps.readbacks == 7);
  CHECK(a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0 && !t.needsOff());
  t.resume();
  CHECK(!t.operational() && !t.request(60001, 100, 10).lit);
}

// The write can succeed even when its readback is lost. Do not trust the
// logical lit flag, or let a queued refresh bypass the pending OFF.
static void testOffReadbackRace()
{
  for (uint8_t lost : {kRegChanEn, kRegModuleEn}) {
    Arbiter a;
    piano(a);
    Port p(true);
    Torch t(p.bus, kHardMaxMa);
    CHECK(t.request(1, 100, 2).lit);
    CHECK(t.poll(2000).lit && t.deadlineMs() == 2001);
    a.unreadableRegs[lost] = true;
    const auto expiry = t.request(2001, 100, 2);
    CHECK(expiry.reason == Reason::timeout && !expiry.steps.ok && t.needsOff());
    CHECK(expiry.steps.failedReg == lost && expiry.steps.writes == 8);
    CHECK(a.flash(kRegModuleEn) == 0 && a.flash(kRegChanEn) == 0);
    const auto sleep = t.quiesce(2002, Reason::sleep);
    CHECK(!sleep.steps.ok && t.needsOff() && !t.operational());
    a.unreadableRegs.clear();
    t.resume();
    const auto retry = t.request(2003, 100, 2);
    CHECK(!retry.lit && retry.reason == Reason::writeFailed && !t.needsOff());
    CHECK(!t.poll(2004).lit && a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
  }
}

static void testBootOff()
{
  for (bool asleep : {false, true}) {
    Arbiter a;
    piano(a);
    a.r(kPpid, kRegModuleEn) = kModuleEnBit;
    a.r(kPpid, kRegChanEn) = kPianoChannelMask;
    Port p(true);
    Torch t;
    if (asleep) t.quiesce(0, Reason::sleep);
    t.configure(p.bus, 100);
    const auto boot = t.checkBootState(1, survey(p.bus));
    if (asleep) {
      CHECK(!t.operational() && t.needsOff() && a.writes.empty());
      t.resume();
      const auto retry = t.poll(2);
      CHECK(retry.steps.ok && retry.steps.readbacks == 4 && retry.reason == Reason::bootFoundOn);
    } else {
      CHECK(boot.steps.ok && boot.steps.readbacks == 4 && boot.reason == Reason::bootFoundOn);
    }
    CHECK(!t.lit() && !t.needsOff() && a.flash(kRegChanEn) == 0 && a.flash(kRegModuleEn) == 0);
  }
}
#include "pm8550.inc"
#include "log_line.inc"

int main()
{
  CHECK(testLogLines() == 0);
  testModule();
  testConstants();
  testAllowlist();
  testRequestBoundaries();
  testSurvey();
  testOnOff();
  testFailures();
  testGuard();
  testSupply();
  testLevelChange();
  testRegisterChanges();
  testGuardRegressions();
  testPartialGuardSample();
  testActivationSpmiFaults();
  testTeardownRetry();
  testOffReadbackRace();
  testBootOff();
  if (failures) {
    std::printf("torch_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("torch_host: all passed\n");
  return 0;
}
