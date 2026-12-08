// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo's video clock (ANALYSIS-clock-load.md): the load of the live sessions picks the core's operating point.
//   - the ladder (VideoSurvey.h loadStreamHz / oppForLoad): one stream's vote by the Linux vpu3x terms, the sums ceil'd into the
//     OPP table, above the top clipped to it; an unknown rate is 30;
//   - the tables: PLL0's L/alpha per OPP against pllHz (VideoHw.h kPllOppL/kPllOppAlpha), the rail corners per OPP, the video-mem
//     bandwidth table (bw_tbl_dec);
//   - the sequences on a scripted VIDEO_CC and DRV-2 model (VideoPower.h Power::setOpp, VideoRpmh.h railsOpp): a raise votes the
//     corners before PLL0 is touched and a lower touches PLL0 before the corners; a latch without ACK_LATCH puts the old L/alpha
//     back and keeps the OPP; a corner vote that fails means no PLL write; one stream at 1080p or 4K leaves the transcript empty.
//   The power-on's acceptance of a PLL0 found at a table rate (and its refusal of another) is bringup_host.cpp's (its SoC model).
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include clock_load_host.cpp -o /tmp/clock_load_host && /tmp/clock_load_host
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "VideoPower.h"

using namespace pianovideo;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------- the cmd-db
// ARC tables (vlvl per hlvl) and BCM addresses in the cmd-db's shape, as bringup_host.cpp's: piano's level lists.
static const uint16_t kMxcLevels[] = {0x0, 0x10, 0x30, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x180};
static const uint16_t kMmcxLevels[] = {0x0, 0x10, 0x30, 0x38, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x150, 0x180};
constexpr uint32_t kAddrMxc = 0x30050, kAddrMmcx = 0x30060, kAddrMm1 = 0x50034;
constexpr uint32_t kMxcSvs = 4, kMxcSvsL1 = 5, kMxcNom = 6, kMmcxFloorH = 8, kMmcxTurboH = 10;

static void put16(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
  b[at] = uint8_t(v);
  b[at + 1] = uint8_t(v >> 8);
}
static void put32(std::vector<uint8_t> &b, size_t at, uint32_t v)
{
  put16(b, at, v);
  put16(b, at + 2, v >> 16);
}
// Two slaves (ARC 3, BCM 5), each list of (name, address, aux data) after a 144-byte header.
static std::vector<uint8_t> makeCmdDb()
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

// --------------------------------------------------------------------------------------------------------------- the ladder
static LoadStream stream(LoadCodec codec, uint32_t width, uint32_t height, uint32_t fps)
{
  return {codec, (width + 15) / 16, (height + 15) / 16, fps};
}
static uint64_t sum(const LoadStream &s, unsigned n)
{
  uint64_t hz = 0;
  for (unsigned i = 0; i < n; ++i) hz += loadStreamHz(s);
  return hz;
}
static void ladderTests()
{
  constexpr LoadCodec Avc = LoadCodec::Avc, Hevc = LoadCodec::Hevc, Vp9 = LoadCodec::Vp9, Av1 = LoadCodec::Av1;
  const LoadStream avc4k60 = stream(Avc, 3840, 2160, 60), hevc4k30 = stream(Hevc, 3840, 2160, 30), p1080p60 = stream(Avc, 1920, 1080, 60);
  // One stream's vote: the Linux terms, in the same integers (4K AVC 4K60 113.49 MHz, 4K30 56.74, 1080p60 31.64).
  CHECK(avc4k60.mbColumns == 240 && avc4k60.mbRows == 135 && loadStreamHz(avc4k60) == 113485617ull);
  CHECK(loadStreamHz(hevc4k30) == 56742808ull && loadStreamHz(p1080p60) == 31639469ull);
  CHECK(loadStreamHz(stream(Hevc, 3840, 2176, 30)) == 57163125ull);   // the CTB-aligned picture Linux's own mbpf would count
  // The kind is no term of the formula: every codec at the same picture and rate votes the same.
  CHECK(loadStreamHz(stream(Vp9, 3840, 2160, 60)) == loadStreamHz(avc4k60) && loadStreamHz(stream(Av1, 3840, 2160, 60)) == loadStreamHz(avc4k60));
  // An unknown rate is 30, as Linux's DEFAULT_FPS.
  CHECK(stream(Avc, 1920, 1080, 0).fps == 0 && loadStreamHz(stream(Avc, 1920, 1080, 0)) == loadStreamHz(stream(Avc, 1920, 1080, 30)));
  // The ladder: the summed load ceil'd into the OPP table (devfreq's ceil: the first entry at or above the load). The pins the
  // analysis and the step brief list, as the formula gives them: 1x AVC 4K60 -> 240; 2x HEVC10 4K30 -> 240; 8x AVC 4K30 -> 533;
  // 4x AVC 4K60 -> 533; above 630 -> 630. Two of the brief's rows are not what its own formula gives, and the formula wins:
  // 4x HEVC10 4K30 is 228.7 MHz, inside 240 (REA-clock-scaling.md's "228.7 | 338" was not a ceil), and 16x 1080p60 is 506.2 MHz,
  // inside the 533 entry (630 needs 19).
  CHECK(oppForLoad(sum(avc4k60, 1)) == 0 && kOppMHz[oppForLoad(sum(avc4k60, 1))] == 240);
  CHECK(oppForLoad(sum(hevc4k30, 2)) == 0);
  // Four streams sum to 228.7 MHz, still inside 240 (devfreq's ceil is the first entry at or above the load); the fifth needs 338.
  CHECK(oppForLoad(sum(hevc4k30, 3)) == 0 && sum(hevc4k30, 4) == 226971232ull && oppForLoad(sum(hevc4k30, 4)) == 0 &&
        oppForLoad(sum(hevc4k30, 5)) == 1 && kOppMHz[oppForLoad(sum(hevc4k30, 5))] == 338);
  CHECK(oppForLoad(sum(hevc4k30, 6)) == 2 && oppForLoad(sum(hevc4k30, 7)) == 2 && kOppMHz[oppForLoad(sum(hevc4k30, 7))] == 420);
  CHECK(oppForLoad(sum(stream(Avc, 3840, 2160, 30), 7)) == 2 && oppForLoad(sum(stream(Avc, 3840, 2160, 30), 8)) == 4);
  CHECK(oppForLoad(sum(avc4k60, 2)) == 0 && oppForLoad(sum(avc4k60, 3)) == 2 && oppForLoad(sum(avc4k60, 4)) == 4 &&
        kOppMHz[oppForLoad(sum(avc4k60, 4))] == 533);
  // 1080p60: 31.64 MHz each, 15 streams 474.6 MHz and 16 streams 506.2 MHz are both below the 533 entry; 19 pass 570; more is clipped.
  CHECK(oppForLoad(sum(p1080p60, 15)) == 4 && sum(p1080p60, 16) == 506231504ull && oppForLoad(sum(p1080p60, 16)) == 4);
  CHECK(oppForLoad(sum(p1080p60, 18)) == 5 && oppForLoad(sum(p1080p60, 19)) == 6 && oppForLoad(sum(p1080p60, 24)) == 6);
  CHECK(oppForLoad(sum(avc4k60, 9)) == 6 && kOppMHz[6] == 630);
  // The table's edges: exactly an entry is that entry, one Hz more the next; the top holds everything above it.
  CHECK(oppForLoad(0) == 0 && oppForLoad(240000000ull) == 0 && oppForLoad(240000001ull) == 1 && oppForLoad(338000000ull) == 1);
  CHECK(oppForLoad(630000000ull) == 6 && oppForLoad(~0ull) == 6);
  // The video-mem bandwidth table (bw_tbl_dec, voted at 30 fps): a 4K stream 826 MB/s, 1080p 567, the 4096x2160 at 60 the top row.
  CHECK(videoMemKbps(hevc4k30) == 826000 && videoMemKbps(stream(Avc, 3840, 2160, 60)) == 826000 && videoMemKbps(p1080p60) == 567000);
  CHECK(videoMemKbps(stream(Avc, 4096, 2160, 60)) == 826000 && videoMemKbps(stream(Avc, 7680, 4320, 60)) == 1608000);
  CHECK(videoMemKbps(stream(Avc, 1280, 720, 30)) == 294000);
}

// -------------------------------------------------------------------------------------------------------------- the tables
static void tableTests()
{
  // PLL0's L/alpha per OPP give OPP x 3 within 1 MHz, are the table's own entries, and through the /3 divider land on the OPP.
  for (unsigned i = 0; i < kOppCount; ++i) {
    const uint64_t hz = pllHz(kPllOppL[i], kPllOppAlpha[i]);
    const int64_t off = int64_t(hz) - int64_t(kPllOppMHz[i]) * 1000000;
    CHECK(off < 1000000 && off > -1000000);
    CHECK(pllOppIndex(kPllOppL[i], kPllOppAlpha[i]) == int(i));
    CHECK(oppIndex(hz / 3) == int(i) && (kPllOppMHz[i] + 1) / 3 == kOppMHz[i]);
  }
  CHECK(pllOppIndex(kPllOppL[0] | kPllCalL, kPllOppAlpha[0]) == 0);              // the calibration value above L is ignored
  CHECK(pllOppIndex(46, 0xe000) == -1 && pllOppIndex(48, 0) == -1 && pllOppIndex(52, 0xd001) == -1);   // 900 MHz, 921.6, a near miss
  CHECK(pllHz(46, 0xe000) == 900000000u && kPllOppMHz[0] == 720 && kPllOppL[0] == kPllConfigL);
  // The corners climb with the OPP and never fall: MXC svs, svs, svs_l1 x3, nom x2; MMCX's every need is at or above the floor once
  // voted (the helper's rule), and the 630 row's turbo is the only one above it.
  for (unsigned i = 1; i < kOppCount; ++i) CHECK(kOppMxcNeed[i] >= kOppMxcNeed[i - 1] && kOppMmcxNeed[i] >= kOppMmcxNeed[i - 1]);
  CHECK(kOppMxcNeed[0] == kMxcNeed && kOppMxcNeed[2] == kVlvlSvsL1 && kOppMxcNeed[5] == kVlvlNom && kOppMmcxNeed[6] == kVlvlTurbo);
  CHECK(kOppMmcxNeed[5] == kMmcxDisplayFloor && kOppMmcxNeed[6] > kMmcxDisplayFloor && kVlvlSvsL1 == 0xc0 && kVlvlNom == 0x100 && kVlvlTurbo == 0x180);
}

// ------------------------------------------------------------------------------------------------------------ the sequences
static void sequenceTests()
{
  const LoadStream p1080p60 = stream(LoadCodec::Avc, 1920, 1080, 60), avc4k60 = stream(LoadCodec::Avc, 3840, 2160, 60),
                  hevc4k30 = stream(LoadCodec::Hevc, 3840, 2160, 30);
  const uint64_t seven = sum(hevc4k30, 7), five = sum(hevc4k30, 5);   // 397.2 MHz -> OPP 2; 285.7 MHz -> OPP 1
  {
    // One stream, 1080p or 4K60: OPP 0 is where the core already is. Nothing is written and nothing is voted: the transcript of
    // a single-session core is the power-on's own.
    Fixture x;
    const unsigned writes = x.m.writes, requests = x.votes.requests;
    for (const LoadStream &s : {p1080p60, avc4k60, stream(LoadCodec::Hevc, 3840, 2176, 60)}) {
      CHECK(oppForLoad(loadStreamHz(s)) == 0 && x.power.setOpp(oppForLoad(loadStreamHz(s)), 1, loadStreamHz(s)) == kOk);
      CHECK(x.m.events.empty() && x.m.writes == writes && x.votes.requests == requests && x.pst.opp == 0 && x.pst.oppRaises == 0 &&
            !x.m.logged("video clock") && x.pst.loadKhz == loadStreamHz(s) / 1000);
    }
    CHECK(x.pst.loadKhz == 114326);
  }
  {
    // A raise to OPP 2 (420 MHz: seven HEVC 4K30 streams' ceil): MXC to svs_l1 first, then PLL0 to 1260 MHz by the latch. MMCX's
    // row (svs) is below the display floor it already holds: nothing is sent for it.
    Fixture x;
    CHECK(x.power.setOpp(2, 7, seven) == kOk);
    CHECK(x.vote() == 0 && x.pll() > x.vote() && x.count("vote mxc 5") == 1 && x.count("vote mmcx") == 0 && x.m.mxc == kMxcSvsL1);
    CHECK(x.l() == (kPllCalL | kPllOppL[2]) && x.alpha() == kPllOppAlpha[2] && !(x.m.R(kVideoCc + kCcPll0) & kPllLatchInput));
    CHECK(x.pst.opp == 2 && x.pst.oppRails == 2 && x.pst.oppRaises == 1 && x.pst.oppLowers == 0 && x.pst.latchFailed == 0 &&
          x.pst.cornerFailed == 0 && x.pst.loadKhz == seven / 1000);
    CHECK(x.m.logged("video clock: opp 0 -> 2 (420 MHz) load-khz 397199 sessions 7 mxc hlvl 5 mmcx hlvl 8 latch ok"));
    // The latch itself: L, alpha, LATCH_INPUT, the acknowledge read a reference cycle later, LATCH_INPUT cleared, LOCK_DET, 100 us.
    CHECK(x.firstEvent("rsc trigger") == 0 && x.firstEvent("write videocc+16") == 2 && x.firstEvent("write videocc+20") == 3 &&
          x.firstEvent("write videocc+0") == 4 && x.firstEvent("latch") == 6 && x.count("write videocc+0") == 2 &&
          x.count("write videocc") == 4 && x.count("latch") == 1);
    CHECK(x.m.firstLatchReadUs == uint32_t(x.m.latchAtUs + 1) && x.m.now >= x.m.lockAtUs + 100);
    // On to the top (630 MHz): both rails move first (MXC nom, MMCX turbo above the floor), then PLL0 to 1890 MHz.
    x.m.events.clear();
    CHECK(x.power.setOpp(6, 1, 900000000ull) == kOk && x.count("vote mxc 6") == 1 && x.count("vote mmcx 10") == 1 && x.pll() > x.vote());
    CHECK(x.m.mxc == kMxcNom && x.m.mmcx == kMmcxTurboH && x.l() == (kPllCalL | 98) && x.alpha() == 0x7000 && x.pst.opp == 6 && x.pst.oppRaises == 2);
    // The lower, back to 240 MHz with no session left: PLL0 first, then the rails (MXC svs, MMCX to the floor).
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.pll() >= 0 && x.vote() > x.pll() && x.count("vote mxc 4") == 1 && x.count("vote mmcx 8") == 1);
    CHECK(x.m.mxc == kMxcSvs && x.m.mmcx == kMmcxFloorH && x.l() == (kPllCalL | kPllConfigL) && x.alpha() == kPllConfigAlpha);
    CHECK(x.pst.opp == 0 && x.pst.oppRails == 0 && x.pst.oppLowers == 1 && x.pst.oppRaises == 2 && x.pst.latchFailed == 0);
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.m.events.empty());
  }
  {
    // ACK_LATCH withheld: the old L/alpha go back through the same latch and the OPP stays; one attempt, one count (the rails'
    // bookkeeping holds OPP 1's corners, which are OPP 0's: nothing was sent for them).
    Fixture x;
    x.m.ackLatch = false;
    CHECK(x.power.setOpp(1, 5, five) == kErrPll);
    CHECK(x.l() == (kPllCalL | kPllConfigL) && x.alpha() == kPllConfigAlpha && x.pst.opp == 0 && x.pst.oppRails == 1 &&
          x.pst.latchFailed == 1 && x.pst.oppRaises == 0 && x.pst.oppLowers == 0);
    CHECK(x.count("latch") == 2 && x.count("write videocc+16") == 2 && x.count("write videocc+20") == 2 && x.count("write videocc+0") == 4);
    CHECK(x.vote() == -1 && x.m.logged("latch failed: the old L/alpha restored, OPP 0 kept") && x.m.logged("no ACK_LATCH after 100 us"));
    // With corners to raise they are voted first and stay there when the latch fails (above the OPP kept: harmless); the next
    // attempt sends nothing for them and the raise completes.
    Fixture y;
    y.m.ackLatch = false;
    CHECK(y.power.setOpp(2, 7, seven) == kErrPll && y.count("vote mxc 5") == 1 && y.pst.opp == 0 && y.pst.oppRails == 2 && y.pst.latchFailed == 1);
    y.m.ackLatch = true;
    CHECK(y.power.setOpp(2, 7, seven) == kOk && y.count("vote mxc") == 1 && y.pst.opp == 2 && y.pst.oppRails == 2 && y.pst.oppRaises == 1 &&
          y.pst.latchFailed == 1 && y.m.logged("video clock: opp 0 -> 2 (420 MHz) load-khz 397199 sessions 7 mxc hlvl 5 mmcx hlvl 8 latch ok"));
  }
  {
    // An acknowledged latch whose LOCK_DET does not come back: the same recovery, the same count.
    Fixture x;
    x.m.noLock = true;
    CHECK(x.power.setOpp(2, 7, seven) == kErrPll && x.l() == (kPllCalL | kPllConfigL) && x.pst.opp == 0 && x.pst.latchFailed == 1 &&
          x.m.logged("LOCK_DET did not come back after the latch"));
  }
  {
    // A corner vote that does not complete: no PLL write at all, the OPP kept, counted; the next TCS carries the retry.
    Fixture x;
    x.m.rpmhNoComplete = true;
    CHECK(x.power.setOpp(2, 7, seven) == kErrRpmh);
    CHECK(x.pll() == -1 && x.count("write videocc") == 0 && x.pst.opp == 0 && x.pst.oppRails == 0 && x.pst.cornerFailed == 1 &&
          x.pst.oppRaises == 0 && x.m.mxc == kMxcSvs && x.m.logged("corner-failed: no clock raise"));
    CHECK(x.votes.stuck[0] + x.votes.stuck[1] + x.votes.stuck[2] == 1);
    x.m.rpmhNoComplete = false;
    CHECK(x.power.setOpp(2, 7, seven) == kOk && x.pst.opp == 2 && x.m.mxc == kMxcSvsL1 && x.count("vote mxc 5") == 1 && x.pst.oppRaises == 1);
  }
  {
    // A lower whose corner vote fails: the clock is already lower (counted), the rails stay above the OPP, counted; the next
    // evaluation only finishes the rails.
    Fixture x;
    CHECK(x.power.setOpp(2, 7, seven) == kOk);
    x.m.rpmhNoComplete = true;
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kErrRpmh && x.pll() >= 0 && x.vote() > x.pll() && x.m.mxc == kMxcSvsL1);
    CHECK(x.l() == (kPllCalL | kPllConfigL) && x.pst.opp == 0 && x.pst.oppRails == 2 && x.pst.oppLowers == 1 && x.pst.cornerFailed == 1);
    CHECK(x.m.logged("latch ok corner-failed: the rails stay above this OPP"));
    x.m.rpmhNoComplete = false;
    x.m.events.clear();
    // MMCX never left the display floor (OPP 2's row is below it): only MXC is voted.
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.count("write videocc") == 0 && x.count("vote mxc 4") == 1 && x.count("vote mmcx") == 0);
    CHECK(x.m.mxc == kMxcSvs && x.m.mmcx == kMmcxFloorH && x.pst.oppRails == 0 && x.pst.oppLowers == 1 && x.pst.cornerFailed == 1);
  }
  {
    // Not a powered core, or not an operating point: nothing is touched.
    Fixture x;
    x.pst.on = false;
    CHECK(x.power.setOpp(2, 7, seven) == kErrArgument && x.m.events.empty());
    x.pst.on = true;
    CHECK(x.power.setOpp(kOppCount, 4, seven) == kErrArgument && x.power.setOpp(7, 4, seven) == kErrArgument && x.m.events.empty());
  }
}

int main()
{
  ladderTests();
  tableTests();
  sequenceTests();
  if (!failures)
    std::puts("video clock PASS: the load ladder (240..630, above clipped), L/alpha table within 1 MHz, corners before PLL0 on a raise "
              "and PLL0 before corners on a lower, latch without ACK_LATCH restores the old L/alpha, a failed corner vote writes no "
              "PLL word, one stream at 1080p/4K writes nothing");
  return failures ? 1 : 0;
}
