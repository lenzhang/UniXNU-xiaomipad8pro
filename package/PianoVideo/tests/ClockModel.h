// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo's video clock on a host (ANALYSIS-clock-load.md): the SoC model the clock tests share. VIDEO_CC's PLL0 (it locks at a
// table rate; LATCH_INPUT is acknowledged after one reference cycle unless withheld; LOCK_DET comes back kRelockUs after a latch
// unless withheld) and apps DRV-2 (three ACTIVE TCSes that complete at once, or never), the cmd-db in its own shape with piano's ARC
// level lists, and the Fixture: a core as the power-on leaves it (PLL0 at 720 MHz, MXC svs, MMCX at the display floor, MM1 on, OPP 0
// with OPP 0's corners), steps 10 and 11 run through the real vote functions. The transcript (`m.events`: every register write and
// every RPMh vote in order; `m.lines`: every note) is the clock's own from there. The model refuses nothing by itself: the tests
// pin what was written. Users: tests/clock_load_host.cpp (the load ladder) and tests/clock_thermal_host.cpp (the thermal cap).
#pragma once
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "VideoPower.h"

using namespace pianovideo;

// The suite's counter and check (each test binary is one translation unit, so one counter).
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------- the cmd-db
// ARC tables (vlvl per hlvl) and BCM addresses in the cmd-db's shape, as bringup_host.cpp's: piano's level lists.
static const uint16_t kMxcLevels[] = {0x0, 0x10, 0x30, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x180};
static const uint16_t kMmcxLevels[] = {0x0, 0x10, 0x30, 0x38, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x150, 0x180};
constexpr uint32_t kAddrMxc = 0x30050, kAddrMmcx = 0x30060, kAddrMm1 = 0x50034;
constexpr uint32_t kMxcSvs = 4, kMxcSvsL1 = 5, kMxcNom = 6, kMmcxFloorH = 8, kMmcxTurboH = 10;

inline void put16(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
  b[at] = uint8_t(v);
  b[at + 1] = uint8_t(v >> 8);
}
inline void put32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
  put16(b, at, v);
  put16(b, at + 2, v >> 16);
}
// Two slaves (ARC 3, BCM 5), each list of (name, address, aux data) after a 144-byte header.
inline std::vector<uint8_t> makeCmdDb()
{
  struct Entry {
    const char *name;
    uint32_t addr;
    std::vector<uint8_t> aux;
  };
  std::vector<uint8_t> mxcAux, mmcxAux;
  for (uint16_t x : kMxcLevels) { mxcAux.push_back(uint8_t(x)); mxcAux.push_back(uint8_t(x >> 8)); }
  for (int i = 0; i < 7; ++i) mxcAux.push_back(0), mxcAux.push_back(0);
  for (uint16_t x : kMmcxLevels) { mmcxAux.push_back(uint8_t(x)); mmcxAux.push_back(uint8_t(x >> 8)); }
  for (int i = 0; i < 5; ++i) mmcxAux.push_back(0), mmcxAux.push_back(0);
  const std::vector<Entry> arcs[] = {{{"mxc.lvl", kAddrMxc, mxcAux}, {"mmcx.lvl", kAddrMmcx, mmcxAux}},
                                     {{"MM1", kAddrMm1, {0xe8, 0x03, 0, 0, 0x20, 0, 1, 0}}}};
  const unsigned ids[] = {3, 5};
  std::vector<uint8_t> db(kCmdDbBytes, 0);
  put32(db, 0, 1);
  put32(db, 4, rpmh::kMagic);
  uint32_t cursor = 0;
  for (unsigned s = 0; s < 2; ++s) {
    const auto &list = arcs[s];
    const uint32_t table = cursor;
    cursor += uint32_t(24 * list.size());
    const uint32_t data = cursor;
    uint32_t auxAt = 0;
    for (size_t i = 0; i < list.size(); ++i) {
      const size_t e = 144 + table + 24 * i;
      for (unsigned c = 0; c < 8 && list[i].name[c]; ++c) db[e + c] = uint8_t(list[i].name[c]);
      put32(db, e + 16, list[i].addr);
      put16(db, e + 20, uint32_t(list[i].aux.size()));
      put16(db, e + 22, auxAt);
      for (size_t k = 0; k < list[i].aux.size(); ++k) db[144 + data + auxAt + k] = list[i].aux[k];
      auxAt += uint32_t(list[i].aux.size());
    }
    cursor = data + auxAt;
    const size_t h = 8 + 16 * s;
    put16(db, h, ids[s]);
    put16(db, h + 2, table);
    put16(db, h + 4, data);
    put16(db, h + 6, uint32_t(list.size()));
  }
  return db;
}

// --------------------------------------------------------------------------------------------------------------- the model
// VIDEO_CC's PLL0 (it locks at a table rate; LATCH_INPUT is acknowledged after one reference cycle unless withheld; LOCK_DET
// comes back kRelockUs after a latch unless withheld) and apps DRV-2 (three ACTIVE TCSes that complete at once, or never).
struct Model {
  std::map<uint64_t, uint32_t> r;
  std::vector<std::string> events;   // every register write and every RPMh vote, in order
  uint64_t now = 0, latchAtUs = 0, lockAtUs = 0;
  bool ackLatch = true, noLock = false, rpmhNoComplete = false;
  uint32_t mxc = 0, mmcx = kMmcxFloorH, mm1 = 0;   // the boot display holds MMCX at NOM_L1 (DRV-2 hlvl 8)
  uint32_t firstLatchReadUs = 0;
  bool drv2Held = false, tcsBusy[kRscActiveTcs] = {};
  uint32_t irqStatus = 0;
  std::vector<uint8_t> cmddb = makeCmdDb();
  volatile uint32_t mmWords_[PIANO_MM_WORDS] = {};
  volatile uint32_t mmLock_ = 0;
  unsigned reads = 0, writes = 0;
  std::vector<std::string> lines;

  uint32_t &R(uint64_t pa) { return r[pa]; }
  uint32_t R(uint64_t pa) const { const auto it = r.find(pa); return it == r.end() ? 0 : it->second; }
  void event(const std::string &e) { events.push_back(e); }
  int firstEvent(const char *prefix) const
  {
    for (size_t i = 0; i < events.size(); ++i)
      if (!strncmp(events[i].c_str(), prefix, strlen(prefix))) return int(i);
    return -1;
  }
  unsigned countEvent(const char *prefix) const
  {
    unsigned n = 0;
    for (const auto &e : events)
      if (!strncmp(e.c_str(), prefix, strlen(prefix))) ++n;
    return n;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    lines.push_back(b);
  }
  bool logged(const char *text) const
  {
    for (const auto &l : lines)
      if (l.find(text) != std::string::npos) return true;
    return false;
  }
  void stage(int, const char *) {}
  void delayUs(uint32_t us) { now += us; }
  void sleepMs(uint32_t ms) { now += uint64_t(ms) * 1000; }
  uint64_t nowUs() { return now; }
  void barrier() {}

  // PLL0 as the power-on leaves it: running at 720 MHz (L 37, alpha 0x8000, CAL 0x44 above), locked, outputs on.
  void pllAt(unsigned opp)
  {
    const uint64_t p = kVideoCc + kCcPll0;
    R(p) = kPllOutctrl | kPllResetN;
    R(p + kPllOpmode) = kPllRun;
    R(p + kPllL) = kPllOppL[opp] | kPllCalL;
    R(p + kPllAlpha) = kPllOppAlpha[opp];
    R(p + kPllUserCtl) = kPllOutMask;
    lockAtUs = 0;
  }
  bool pllRunning() const { return (R(kVideoCc + kCcPll0 + kPllOpmode) & kPllRun) && (R(kVideoCc + kCcPll0) & kPllOutctrl); }
  bool pllLocked() const
  {
    const uint64_t p = kVideoCc + kCcPll0;
    return pllRunning() && now >= lockAtUs && !noLock && pllOppIndex(R(p + kPllL), R(p + kPllAlpha)) >= 0;
  }

  // The rails' and MM1's votes as the power-on leaves them, through the real functions.
  bool drv2Take(uint32_t *waits) { *waits = 0; drv2Held = true; return true; }
  void drv2Give() { drv2Held = false; }
  volatile uint32_t *mmWords() { return mmWords_; }
  volatile uint32_t *mmLock() { return &mmLock_; }
  void vote(uint32_t addr, uint32_t data)
  {
    if (addr == kAddrMxc) {
      mxc = data;
      event("vote mxc " + std::to_string(data));
      if (data < kMxcSvs) event("VIOLATION mxc below svs");
    } else if (addr == kAddrMmcx) {
      mmcx = data;
      event("vote mmcx " + std::to_string(data));
      if (data < kMmcxFloorH) event("VIOLATION mmcx below the display floor");
    } else if (addr == kAddrMm1) {
      mm1 = data;
      event(data == kBcmMm1On ? "mm1 on" : "mm1 off");
    } else event("VIOLATION unknown vote");
  }
  uint32_t rscRd(uint32_t o)
  {
    if (o == 0) return 0x00030000;                    // DRV id: version 3
    if (o == 0xc) return 16u << 27 | 6u << 12;        // NCMD 16, NTCS of DRV 2: 6
    if (o == rpmh::kIrqStatus) return irqStatus;
    for (unsigned t = 0; t < kRscActiveTcs; ++t)
      if (o == kRscTcsBlock + t * kRscTcsStride + 0x28) return tcsBusy[t] ? 0 : 1;   // STATUS
    return R(kRscDrv2 + o);
  }
  void rscWr(uint32_t o, uint32_t v)
  {
    if (o == rpmh::kIrqClear) {
      irqStatus &= ~v;
      return;
    }
    R(kRscDrv2 + o) = v;
    for (unsigned t = 0; t < kRscActiveTcs; ++t) {
      const uint32_t b = kRscTcsBlock + t * kRscTcsStride;
      if (o != b + 0x24 || v != (rpmh::kAmcEnable | rpmh::kAmcTrigger)) continue;
      event("rsc trigger");
      if (rpmhNoComplete) {
        tcsBusy[t] = true;
        return;
      }
      const uint32_t enable = R(kRscDrv2 + b + 0x2c);
      for (unsigned i = 0; i < 16; ++i) {
        if (!(enable & (1u << i))) continue;
        vote(R(kRscDrv2 + b + 0x38 + 24 * i), R(kRscDrv2 + b + 0x3c + 24 * i));
        R(kRscDrv2 + b + 0x40 + 24 * i) = rpmh::kCmdComplete;
      }
      irqStatus |= 1u << t;
    }
  }
  uint32_t rd(uint64_t pa)
  {
    ++reads;
    if (kRscDrv2 <= pa && pa < kRscDrv2 + kRscDrv2Bytes) return rscRd(uint32_t(pa - kRscDrv2));
    if (pa == kVideoCc + kCcPll0) {
      uint32_t v = R(pa) & ~(kPllLockDet | kPllAckLatch);
      if (pllLocked()) v |= kPllLockDet;
      if ((v & kPllLatchInput) && ackLatch && now >= latchAtUs + 1) {
        v |= kPllAckLatch;
        if (!firstLatchReadUs) firstLatchReadUs = uint32_t(now);
      }
      return v;
    }
    return R(pa);
  }
  void wr(uint64_t pa, uint32_t v)
  {
    ++writes;
    if (kRscDrv2 <= pa && pa < kRscDrv2 + kRscDrv2Bytes) return rscWr(uint32_t(pa - kRscDrv2), v);
    if (kVideoCc <= pa && pa < kVideoCc + kVideoCcBytes) event("write videocc+" + std::to_string(pa - kVideoCc));
    if (pa == kVideoCc + kCcPll0) {
      const bool was = R(pa) & kPllLatchInput, is = v & kPllLatchInput;
      if (is && !was) latchAtUs = now;
      if (was && !is) {
        lockAtUs = now + 50;   // the new L/alpha take effect: LOCK_DET drops, back 50 us later
        event("latch");
      }
    }
    R(pa) = v;
  }
};

// -------------------------------------------------------------------------------------------------------------- the fixture
// A powered core as the power-on leaves it (steps 10 and 11 through the real vote functions, the rest by state): PLL0 at 720 MHz,
// MXC svs, MMCX at the display floor, MM1 on, OPP 0 with OPP 0's corners.
struct Fixture {
  Model m;
  WriteLog log;
  Ops<Model> ops{m, log};
  rpmh::Resources res;
  rpmh::Votes votes;
  PowerState pst;
  Power<Ops<Model>> power{ops, res, votes, pst};
  Fixture()
  {
    res = rpmh::resources(m.cmddb.data(), uint32_t(m.cmddb.size()));
    pst.on = pst.railsUp = pst.busOn = pst.ccConfigured = pst.pll = pst.rcg = true;
    pst.ctrlGdsc = pst.ctrlFreerun = pst.ctrlClk = pst.codecGdsc = pst.codecFreerun = pst.codecClk = pst.axi0 = pst.axi1 = true;
    pst.opp = pst.oppRails = 0;
    m.pllAt(0);
    // Steps 10 and 11 as the power-on runs them; from here the transcript is the clock's own.
    CHECK(res.error == rpmh::kFound && rpmh::railsUp(ops, res, votes) == kOk && rpmh::bus(ops, res, votes, true) == kOk);
    CHECK(m.mxc == kMxcSvs && m.mmcx == kMmcxFloorH && m.mm1 == kBcmMm1On && votes.requests == 2);
    m.events.clear();
    m.lines.clear();
  }
  int firstEvent(const char *prefix) const { return m.firstEvent(prefix); }
  unsigned count(const char *prefix) const { return m.countEvent(prefix); }
  int pll() const { return m.firstEvent("write videocc+"); }            // the first VIDEO_CC write (PLL0's words are the only ones)
  int vote() const
  {
    const int a = m.firstEvent("vote "), b = m.firstEvent("rsc trigger");
    return a < 0 ? b : b < 0 ? a : a < b ? a : b;
  }
  uint32_t l() const { return m.R(kVideoCc + kCcPll0 + kPllL); }
  uint32_t alpha() const { return m.R(kVideoCc + kCcPll0 + kPllAlpha); }
};

// -------------------------------------------------------------------------------------------------------------- the streams
inline LoadStream stream(LoadCodec codec, uint32_t width, uint32_t height, uint32_t fps, uint32_t auBytes = 0)
{
  LoadStream s{codec, (width + 15) / 16, (height + 15) / 16, fps};
  s.auBytes = auBytes;
  // VideoSession.h decoderStage: STAGE_1 only below all three limits.
  s.stage2 = !(s.mbColumns * s.mbRows < 80 * 45 && width < 1280 && height < 1280);
  return s;
}
inline uint64_t sum(const LoadStream &s, unsigned n)
{
  uint64_t hz = 0;
  for (unsigned i = 0; i < n; ++i) hz += loadStreamHz(s);
  return hz;
}
