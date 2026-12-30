// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Host tests of PianoVideo levels 2-4 (V1-V3: VideoBringup.h and the headers under it) against one model of the SoC:
//   - GCC's video branches; VIDEO_CC (PLL0 that locks only when configured and running, the shared RCG whose update completes only
//     on a running source, GDSCs whose CFG reports power-up/down, branches that run only inside a powered GDSC on a running RCG, the
//     free-running clock's memory enable); the core's controller and codec registers, refused (a violation) whenever their GDSC or
//     clocks are off; VIDEO_CC refused while its rails (MXC/MMCX from our RPMh votes) or GCC's video AHB are off;
//   - apps DRV-2 (TCSes that complete or not, every access refused without the DRV-2 lock) and a cmd-db image; the boot display's
//     MMCX vote (NOM_L1) that a lower DRV-2 vote would take away;
//   - the secure world (PAS 9, MP_VIDEO_VAR, SET_REMOTE_STATE, PAS shutdown; the hold of the secure-call lock at each call; the
//     metadata blob and the carveout's contents checked at auth_and_reset);
//   - the apps SMMU (stream-match groups, banks, TLB maintenance) and a firmware that reaches the queue table and queues only by
//     walking our bank's table (SEP 0 faults every IOVA with bit 31 set, as this hypervisor family does), boots on CTRL_INIT when
//     the UC region is right, answers SYS_INIT / IMAGE_VERSION / PC_PREP in the message queue and writes the debug queue;
//   - every fault the sequences must survive: each wait made to fail, each secure call refused, no answer, a system error, a
//     malformed answer, no memory, the stop argument at every step. After each: everything off, the votes dropped, no violation.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. bringup_host.cpp QcomMdt.o -o /tmp/bringup_host && /tmp/bringup_host
//   (VIDEO_HOST_ECHO=1 prints every log line; VIDEO_HOST_FW=<path> also checks the owner's vpu35_4v.mbn against the real pin.)
// PianoRam.h's kernel half too (the step-41 case below runs the real pianoram::gate() over doubles of the kernel's answers).
#define PIANO_RAM_KERNEL_HALF 1
#include <cstdint>
using ppnum_t = unsigned int;
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <CommonCrypto/CommonDigest.h>
#include "PianoFirmware.h"
#include "VideoBringup.h"
#include "VideoDirect.h"
#include "VideoEncodeContract.h"
#include "RamModel.h"
#include "Wide8k.h"

using namespace pianovideo;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

#include "VideoEncodePeer.h"

// ------------------------------------------------------------------------------------------------------------- the cmd-db
// ARC tables (vlvl per hlvl) and BCM addresses as piano's cmd-db has their shape.
static const uint16_t kMxcLevels[] = {0x0, 0x10, 0x30, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x180};
static const uint16_t kMmcxLevels[] = {0x0, 0x10, 0x30, 0x38, 0x40, 0x80, 0xc0, 0x100, 0x140, 0x150, 0x180};
static const uint16_t kCxLevels[] = {0x0, 0x10, 0x40, 0x80, 0x100, 0x140, 0x180};
constexpr uint32_t kAddrCx = 0x30000, kAddrMxc = 0x30050, kAddrMmcx = 0x30060, kAddrSh0 = 0x50000, kAddrMm0 = 0x50030, kAddrMm1 = 0x50034;
constexpr uint32_t kMxcSvs = 4, kMxcLowSvs = 3, kMmcxLowSvs = 4, kMmcxNomL1 = 8;

struct DbEntry {
  const char *name;
  uint32_t addr;
  std::vector<uint8_t> aux;
};
static std::vector<uint8_t> levelsAux(const uint16_t *v, size_t n, size_t pad)
{
  std::vector<uint8_t> a;
  for (size_t i = 0; i < n + pad; ++i) {
    const uint16_t x = i < n ? v[i] : 0;
    a.push_back(uint8_t(x));
    a.push_back(uint8_t(x >> 8));
  }
  return a;
}
static std::vector<uint8_t> bcmAux(uint32_t unit, uint16_t width, uint8_t vcd)
{
  return {uint8_t(unit), uint8_t(unit >> 8), uint8_t(unit >> 16), uint8_t(unit >> 24), uint8_t(width), uint8_t(width >> 8), vcd, 0};
}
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
static std::vector<uint8_t> makeCmdDb(const std::vector<DbEntry> &arcs, const std::vector<DbEntry> &bcms)
{
  std::vector<uint8_t> db(kCmdDbBytes, 0);
  put32(db, 0, 1);
  put32(db, 4, rpmh::kMagic);
  uint32_t cursor = 0;   // from the data area (byte 144)
  const struct {
    unsigned id;
    const std::vector<DbEntry> *list;
  } slaves[] = {{3, &arcs}, {5, &bcms}};
  for (unsigned s = 0; s < 2; ++s) {
    const auto &list = *slaves[s].list;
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
    put16(db, h, slaves[s].id);
    put16(db, h + 2, table);
    put16(db, h + 4, data);
    put16(db, h + 6, uint32_t(list.size()));
  }
  return db;
}
static std::vector<uint8_t> pianoCmdDb()
{
  return makeCmdDb({{"cx.lvl", kAddrCx, levelsAux(kCxLevels, 7, 9)}, {"mxc.lvl", kAddrMxc, levelsAux(kMxcLevels, 9, 7)},
                    {"mmcx.lvl", kAddrMmcx, levelsAux(kMmcxLevels, 11, 5)}},
                   {{"SH0", kAddrSh0, bcmAux(1000, 16, 0)}, {"MM0", kAddrMm0, bcmAux(1000, 32, 1)}, {"MM1", kAddrMm1, bcmAux(1000, 32, 1)}});
}

// ------------------------------------------------------------------------------------------------------ the firmware image
// A small signed-image layout of the real one's shape: PT_NULL headers segment, relocatable PT_LOADs (one with a memory-only tail,
// one memory-only), the hash segment at the end of the file.
struct ImageSpec {
  bool noHash = false, outside = false, notElf = false;
};
constexpr uint32_t kImgMin = 0xf500000;
static std::vector<uint8_t> makeImage(const ImageSpec &s = {})
{
  const unsigned n = 5;
  std::vector<uint8_t> f(0x2100, 0);
  for (size_t i = 0x1000; i < f.size(); ++i) f[i] = uint8_t(i * 7 + 3);
  const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0};
  for (unsigned i = 0; i < 8; ++i) f[i] = ident[i];
  if (s.notElf) f[1] = 'X';
  put16(f, 16, 2);
  put16(f, 18, 0xa4);
  put32(f, 20, 1);
  put32(f, 24, kImgMin);
  put32(f, 28, 52);
  put16(f, 40, 52);
  put16(f, 42, 32);
  put16(f, 44, n);
  struct Ph {
    uint32_t type, off, pa, fsz, msz, flags;
  } ph[n] = {
      {0, 0, 0, 52 + 32 * n, 0, 0x7000000},
      {1, 0x1000, kImgMin, 0x800, 0x800, 0x8000005},
      {1, 0x1800, kImgMin + 0x1000, 0x400, 0x2000, 0x8000006},
      {1, 0, kImgMin + (s.outside ? 0x900000u : 0x100000u), 0, 0x1000, 0x8000006},
      {0, 0x2000, 0, 0x100, 0x100, s.noHash ? 0x7000000u : 0x2000000u},
  };
  for (unsigned i = 0; i < n; ++i) {
    const size_t p = 52 + 32 * i;
    put32(f, p, ph[i].type);
    put32(f, p + 4, ph[i].off);
    put32(f, p + 8, ph[i].pa);
    put32(f, p + 12, ph[i].pa);
    put32(f, p + 16, ph[i].fsz);
    put32(f, p + 20, ph[i].msz);
    put32(f, p + 24, ph[i].flags);
    put32(f, p + 28, 0x1000);
  }
  return f;
}
static void sha256(const uint8_t *p, uint64_t n, uint8_t out[32]) { CC_SHA256(p, CC_LONG(n), out); }

// ------------------------------------------------------------------------------------------------------------------ the SoC
struct Faults {
  bool gccStuck = false, gdscStuck = false, codecGdscStuck = false, pllNoLock = false, rcgStuck = false, latchNoAck = false,
       branchStuck = false, wrongDivider = false, rpmhNoComplete = false, rpmhLockBusy = false, lpiDeny = false,
       cpuLpiStuck = false, notIdle = false, noCmdDb = false, noFile = false, dmaFail = false, fwNoBoot = false, fwBadUc = false,
       fwNoReply = false, fwInitFail = false, fwSysError = false, fwNoVersion = false, fwNotIdle = false, smmuExisting = false,
       smmuNoBank = false, tlbStuck = false, sepFaults = true, s1BadTcr = false, s1BadSctlr = false,
       releaseSmrStuck = false, faultIgnored = false, rungTableRefused = false;
  bool gdscStaysOn = false;                           // a collapsed controller GDSC goes on reading powered
  unsigned tlbStuckBank = ~0u, smrStuckGroup = ~0u;   // one bank's TLB sync, one group's release: a single route that does not detach
  bool sessionAnswers = false;                        // the firmware acknowledges OPEN, START, STOP and CLOSE of every session
  std::string scmFail;   // the secure call to refuse ("init", "memsetup", "auth", "mpvideovar", "shutdown", "remote0", "remote1")
};

struct Model {
  // ---------------------------------------------------------------------------------------------------- bookkeeping
  uint64_t now = 0;
  bool echo = std::getenv("VIDEO_HOST_ECHO") != nullptr;
  std::vector<std::string> lines, events, violations;
  std::vector<int> stages;
  Faults f;
  unsigned writes = 0, reads = 0, cleans = 0;
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    lines.push_back(b);
    if (echo) std::printf("  | %s\n", b);
  }
  void violation(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char b[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (violations.size() < 50) violations.push_back(b);
    if (echo) std::printf("  ! %s\n", b);
  }
  void stage(int n, const char *what)
  {
    stages.push_back(n);
    if (echo) std::printf("  | stage %d: %s\n", n, what);
  }
  void event(const std::string &e) { events.push_back(e); }
  unsigned count(const std::string &e) const
  {
    unsigned n = 0;
    for (const auto &x : events) n += x == e;
    return n;
  }
  int first(const std::string &e) const
  {
    for (size_t i = 0; i < events.size(); ++i)
      if (events[i] == e) return int(i);
    return -1;
  }
  int last(const std::string &e) const
  {
    for (size_t i = events.size(); i-- > 0;)
      if (events[i] == e) return int(i);
    return -1;
  }
  bool logged(const char *text) const
  {
    for (const auto &l : lines)
      if (l.find(text) != std::string::npos) return true;
    return false;
  }
  void delayUs(uint32_t us) { now += us; }
  void sleepMs(uint32_t ms) { now += uint64_t(ms) * 1000; }
  uint64_t nowUs() { return now; }
  void barrier() {}
  void cleanToPoc(const void *, uint64_t) { ++cleans; }
  void invalidateFromPoc(const void *, uint64_t) {}

  // ------------------------------------------------------------------------------------------------------- registers
  std::map<uint64_t, uint32_t> r;
  uint32_t &R(uint64_t pa) { return r[pa]; }
  static bool in(uint64_t pa, uint64_t base, uint64_t bytes) { return pa >= base && pa < base + bytes; }

  Model()
  {
    // The tablet's cold survey: AHB is enabled-capable but hardware-gated while idle,
    // XO is kept off until Linux's probe sets CLK_ENABLE, and both AXI branches are HW_CTL.
    R(kGcc + kGccVideoAhb) = kCbcrHwcg;
    R(kGcc + kGccVideoXo) = 0;
    R(kGcc + kGccVideoAxi0) = kCbcrHwcg;
    R(kGcc + kGccVideoAxi1) = kCbcrHwcg;
    R(kVideoCc + kCcMvs0cGdsc) = kGdscCollapse | 0x00222000;
    R(kVideoCc + kCcMvs0Gdsc) = kGdscCollapse | 0x00222000;
    R(kVideoCc + kCcMvs0Clk) = kCbcrHwcg;
    R(kVideoCc + kCcMvs0FreerunMem) = kMemEnable;
    R(kVideoCc + kCcAhbClk) = 1;
    R(kVideoCc + kCcXoClk) = 1;
    R(kVideoCc + kCcSleepClk) = 1;
    cmddb = pianoCmdDb();
    smmuInit();
    carve.assign(kCarveoutBytes, 0xaa);
    image = makeImage();
  }
  void coldAhbOff() { R(kGcc + kGccVideoAhb) = 0; }

  // --------------------------------------------------------------------------------------------------- rails, DRV-2
  uint32_t mxc = 0, mmcx = kMmcxNomL1, mm1 = kBcmMm1Off;   // the boot display holds MMCX at NOM_L1 (on DRV-2)
  bool allowMmcxDrop = false;
  unsigned batches = 0;
  std::vector<uint8_t> cmddb;
  const uint8_t *cmdDb(uint32_t *bytes)
  {
    *bytes = uint32_t(cmddb.size());
    return f.noCmdDb ? nullptr : cmddb.data();
  }
  // The shared multimedia votes' words (PianoA830's piano_mm_votes / piano_mm_votes_owner in the kernel): PianoVideo the only client
  // unless a test adds the camera's needs.
  volatile uint32_t mmWords_[PIANO_MM_WORDS] = {};
  volatile uint32_t mmLock_ = 0;
  volatile uint32_t *mmWords() { return mmWords_; }
  volatile uint32_t *mmLock() { return &mmLock_; }
  void vote(uint32_t addr, uint32_t data)
  {
    if (addr == kAddrMxc) {
      mxc = data;
      event("vote mxc " + std::to_string(data));
    } else if (addr == kAddrMmcx) {
      mmcx = data;
      event("vote mmcx " + std::to_string(data));
      if (data < kMmcxNomL1 && !allowMmcxDrop) violation("MMCX voted below the boot display's NOM_L1 (hlvl %u)", data);
    } else if (addr == kAddrMm1) {
      mm1 = data;
      event(data == kBcmMm1On ? "mm1 on" : data == kBcmMm1Off ? "mm1 off" : "mm1 ?");
    } else {
      violation("a vote for an RPMh address that is not the video's: %#x", addr);
    }
  }
  // The kernel's transport (PianoRpmhVote.h): every word of the batch, or none and its answer.
  int rpmhVote(const piano_rpmh_cmd *cmds, unsigned n)
  {
    ++batches;
    if (f.rpmhLockBusy) now += 2000000;               // the owner word stayed held for the transport's 2 s
    if (f.rpmhLockBusy || f.rpmhNoComplete) return -60;
    for (unsigned i = 0; i < n; ++i) {
      if (!cmds[i].wait) violation("a video vote nobody waits for: %#x", cmds[i].addr);
      vote(cmds[i].addr, cmds[i].data);
    }
    return 0;
  }

  // ------------------------------------------------------------------------------------------------------------ GCC
  bool gccEn(uint32_t o) { return R(kGcc + o) & kCbcrEnable; }
  uint32_t gccRd(uint32_t o)
  {
    uint32_t v = R(kGcc + o);
    if (o == kGccVideoAhb || o == kGccVideoXo || o == kGccVideoAxi0 || o == kGccVideoAxi1) {
      const bool on = (v & kCbcrEnable) && !(f.gccStuck && o == kGccVideoAhb);
      // Linux's clk-branch halt check is skipped for HW_CTL branches: CLK_OFF remains set
      // while the hardware gate is idle, even though CLK_ENABLE is asserted.
      v = on && !(v & kCbcrHwcg) ? v & ~kCbcrOff : v | kCbcrOff;
    }
    return v;
  }
  void gccWr(uint32_t o, uint32_t v)
  {
    const uint32_t old = R(kGcc + o);
    if ((o == kGccVideoAxi0 || o == kGccVideoAxi1) && (v & kCbcrAres) && !(old & kCbcrAres)) {
      event(o == kGccVideoAxi0 ? "reset axi0" : "reset axi1");
      if (o == kGccVideoAxi0 ? mvs0On() : mvs0cOn()) violation("an ARES with its GDSC on");
    }
    if (o == kGccVideoAhb && !(v & 1)) violation("GCC video AHB turned off");
    R(kGcc + o) = v;
  }

  // ------------------------------------------------------------------------------------------------------- VIDEO_CC
  bool pcalDone = false, rcgPending = false;
  uint32_t rcgActive = 0;   // the CFG the RCG runs with
  bool vccOk()
  {
    const uint32_t v = gccRd(kGccVideoAhb);
    return (!(v & kCbcrOff) || ((v & (kCbcrEnable | kCbcrHwcg)) == (kCbcrEnable | kCbcrHwcg))) && mxc >= kMxcLowSvs &&
           mmcx >= kMmcxLowSvs;
  }
  // PLL0 is locked at any rate of the operating-point table (PLL0 = OPP x 3; VideoHw.h kPllOppL/kPllOppAlpha): the 720 MHz one the
  // power-on configures, or another one it finds running (the video clock re-locks it between them).
  bool pllLocked()
  {
    const uint64_t p = kVideoCc + kCcPll0;
    return R(p + kPllOpmode) == kPllRun && (R(p) & kPllResetN) && pllOppIndex(R(p + kPllL), R(p + kPllAlpha)) >= 0 && !f.pllNoLock;
  }
  bool pllOut() { return pllLocked() && (R(kVideoCc + kCcPll0) & kPllOutctrl) && (R(kVideoCc + kCcPll0 + kPllUserCtl) & 7) == 7; }
  bool rcgRunning() { return ((rcgActive >> 8) & 7) == 1 ? pllOut() : true; }
  bool mvs0cOn() { return !(R(kVideoCc + kCcMvs0cGdsc) & kGdscCollapse) && !f.gdscStuck; }
  bool mvs0On()
  {
    const uint32_t g = R(kVideoCc + kCcMvs0Gdsc);
    return mvs0cOn() && (!(g & kGdscCollapse) || (g & kGdscHwControl)) && !f.codecGdscStuck;
  }
  bool branchOn(uint32_t o)
  {
    const uint32_t v = R(kVideoCc + o);
    if (!(v & kCbcrEnable)) return false;
    switch (o) {
    case kCcMvs0cClk:
    case kCcMvs0cFreerun: return mvs0cOn() && rcgRunning() && !f.branchStuck;
    case kCcMvs0Clk: return mvs0On() && rcgRunning();
    case kCcMvs0Freerun: return mvs0On() && rcgRunning() && !(R(kVideoCc + kCcMvs0FreerunMem) & kMemEnable);
    default: return true;
    }
  }
  uint32_t ccRd(uint32_t o)
  {
    uint32_t v = R(kVideoCc + o);
    switch (o) {
    case kCcPll0:
      // The latch's acknowledge follows LATCH_INPUT while it is set (a running PLL), unless the fault withholds it.
      return (v & ~(kPllLockDet | kPllPcalNotDone | kPllAckLatch)) | (pllLocked() ? kPllLockDet : 0) | (pcalDone ? 0 : kPllPcalNotDone) |
             ((v & kPllLatchInput) && !f.latchNoAck ? kPllAckLatch : 0);
    case kCcMvs0Rcg: {
      v &= ~(kRcgUpdate | kRcgRootOff);
      if (rcgPending) {
        v |= kRcgUpdate;
        const uint32_t cfg = R(kVideoCc + kCcMvs0Rcg + 4);
        const bool sourceOk = ((cfg >> 8) & 7) == 1 ? pllOut() : true;
        if (!f.rcgStuck && sourceOk && (R(kVideoCc + kCcMvs0Rcg) & kRcgRootEn)) {
          rcgPending = false;
          rcgActive = cfg;
          event(((cfg >> 8) & 7) == 1 ? "rcg pll0" : "rcg xo");
        }
      }
      const bool child = branchOn(kCcMvs0cClk) || branchOn(kCcMvs0cFreerun) || branchOn(kCcMvs0Clk) || branchOn(kCcMvs0Freerun);
      if (!(R(kVideoCc + kCcMvs0Rcg) & kRcgRootEn) && !child) v |= kRcgRootOff;
      return v;
    }
    case kCcMvs0cGdsc: return (v & ~kGdscPwrOn) | (mvs0cOn() || f.gdscStaysOn ? kGdscPwrOn : 0);
    case kCcMvs0Gdsc: return (v & ~kGdscPwrOn) | (mvs0On() ? kGdscPwrOn : 0);
    case kCcMvs0cGdsc + kGdscCfg: return mvs0cOn() ? kGdscPowerUpComplete : kGdscPowerDownComplete;
    case kCcMvs0Gdsc + kGdscCfg: return mvs0On() ? kGdscPowerUpComplete : kGdscPowerDownComplete;
    case kCcMvs0cClk:
    case kCcMvs0cFreerun:
    case kCcMvs0Clk:
    case kCcMvs0Freerun:
    case kCcAhbClk:
    case kCcXoClk:
    case kCcSleepClk: return branchOn(o) ? v & ~kCbcrOff : v | kCbcrOff;
    case kCcMvs0FreerunMem: return (v & ~kMemAck) | ((v & kMemEnable) ? 0 : kMemAck);
    case kCcMvs0Div: return f.wrongDivider ? 0 : kMvs0DivFor240;
    case kCcMvs0cDiv2: return 1;
    }
    return v;
  }
  void ccWr(uint32_t o, uint32_t v)
  {
    const bool wasC = mvs0cOn(), wasD = mvs0On();
    if (o == kCcMvs0Div || o == kCcMvs0cDiv2) violation("a write to a read-only divider");
    if (o == kCcMvs0Rcg && (v & kRcgUpdate)) rcgPending = true;
    if ((o == kCcMvs0cFreerun || o == kCcMvs0Freerun) && (v & kCbcrAres) && !(R(kVideoCc + o) & kCbcrAres)) {
      event(o == kCcMvs0cFreerun ? "reset core" : "reset vcodec0");
      if (mvs0cOn()) violation("a VIDEO_CC ARES with the controller GDSC on");
    }
    if ((o == kCcMvs0cClk || o == kCcMvs0Clk) && (v & kCbcrEnable) && !(R(kVideoCc + o) & kCbcrEnable)) {
      if (!mvs0cOn()) violation("a core clock enabled with its GDSC off");
      if (mxc < kMxcSvs) violation("the core clock on below MXC svs");
    }
    R(kVideoCc + o) = v & (o == kCcMvs0Rcg ? ~kRcgUpdate : ~0u);
    if (o == kCcPll0 + kPllOpmode && v == kPllRun && pllLocked()) pcalDone = true;
    const bool isC = mvs0cOn(), isD = mvs0On();
    if (!wasC && isC) event("gdsc mvs0c on");
    if (wasC && !isC) {
      event("gdsc mvs0c off");
      coreReset();
    }
    if (!wasD && isD) {
      event("gdsc mvs0 on");
      if (!isC) violation("MVS0 on without MVS0C");
    }
    if (wasD && !isD) event("gdsc mvs0 off");
    for (uint32_t b : {kCcMvs0cClk, kCcMvs0cFreerun, kCcMvs0Clk, kCcMvs0Freerun})
      if (o == b) event(std::string("branch ") + std::to_string(b) + ((v & 1) ? " on" : " off"));
  }

  // ------------------------------------------------------------------------------------------------------------ the core
  bool ctrlOn() { return mvs0cOn() && gccEn(kGccVideoAxi1) && branchOn(kCcMvs0cClk) && branchOn(kCcMvs0cFreerun); }
  bool codecOn() { return ctrlOn() && mvs0On() && gccEn(kGccVideoAxi0) && branchOn(kCcMvs0Clk) && branchOn(kCcMvs0Freerun); }
  void coreReset()
  {
    if (!fw.suspended) sessions.clear();   // SET_REMOTE_STATE(0): the firmware keeps its sessions in its memory
    for (auto it = r.lower_bound(kIris); it != r.end() && it->first < kIris + kIrisBytes;) it = r.erase(it);
    fw.hfiUp = false;
    fw.pcReady = false;
    fw.ucError = 0;
  }
  uint32_t irisRd(uint32_t o)
  {
    if (o >= kVcodecIdleStatus && o < kVcodecIdleStatus + 4 * kVppPipes) return f.notIdle ? 0 : kVcodecIdle;
    switch (o) {
    case kWrapperHwVersion: return 0x30050000;
    case kCorePowerStatus: return codecOn() ? kCorePowered : 0;
    case kAonNocLpiStatus: return (R(kIris + kAonNocLpiCtl) & 1) ? (f.lpiDeny ? kLpiDeny : kLpiDone) : 0;
    case kCpuNocLpiStatus: return (R(kIris + kCpuNocLpiCtl) & 1) && !f.cpuLpiStuck ? kLpiDone : 0;
    case kAonVideoCtlNocLpiStatus: return (R(kIris + kAonVideoCtlNocLpiCtl) & 1) ? (f.lpiDeny ? kLpiDeny : kLpiDone) : 0;
    case kDebugBridgeLpiStatus: return 0;
    case kCtrlStatus: return ctrlStatus();
    case kTzCpuStatus: return fw.wfi ? 1 : 0;
    }
    return R(kIris + o);
  }
  void irisWr(uint32_t o, uint32_t v)
  {
    if (o == kCpuCsA2hSoftIntClr) violation("A2HSOFTINTCLR written");
    R(kIris + o) = v;
    if (o == kCtrlInit && (v & 1)) fwBoot();
    if (o == kCpuIcSoftInt) fwService();
    if (o == kAonNocLpiCtl && (v & 1)) event("lpi mvp");
    if (o == kCpuNocLpiCtl && (v & 1)) event("lpi cpu");
  }

  // ----------------------------------------------------------------------------------------------------------- the SMMU
  void smmuInit()
  {
    R(kSmmu + vsmmu::kIdr0) = 1u << 30 | 1u << 14 | 100;
    R(kSmmu + vsmmu::kIdr1) = 0x60000053;
    R(kSmmu + vsmmu::kIdr2) = 1u << 12 | 2u << 4;
    for (unsigned g = 0; g < 100; ++g) R(kSmmu + vsmmu::s2crOffset(g)) = 0x0300006e; // observed invalid free baseline
    R(kSmmu + vsmmu::smrOffset(0)) = 0x80000800;
    R(kSmmu + vsmmu::s2crOffset(0)) = 2;
    R(kSmmu + vsmmu::smrOffset(1)) = 0x80000060;
    R(kSmmu + vsmmu::s2crOffset(1)) = 1u << 16;
    R(kSmmu + vsmmu::smrOffset(3)) = 0x80011400;
    R(kSmmu + vsmmu::s2crOffset(3)) = 2;
    R(kSmmu + (128 + 2) * 4096) = 1;    // bank 2 translates (someone's)
    R(kSmmu + (128 + 81) * 4096) = 1;   // bank 81 translates, no group yet (another kext's)
    R(kSmmu + vsmmu::cbarOffset(80)) = 0; // observed unsupported TYPE0, must never be restored
    R(kSmmu + (128 + 80) * 4096 + vsmmu::kFsr) = 0x400; // Format=2, no valid fault
    for (unsigned b : {2u, 81u}) {
      R(kSmmu + vsmmu::cbarOffset(b)) = vsmmu::kCbarStage1;
      R(kSmmu + (128 + b) * 4096 + vsmmu::kTtbr0Hi) = b << 16;
      R(kSmmu + (128 + b) * 4096 + vsmmu::kTtbr1Hi) = b << 16;
    }
    R(kSmmu + vsmmu::cba2rOffset(80)) = 0;
    groupsFound = snapshotSmmu();
  }
  std::map<uint64_t, uint32_t> groupsFound;
  std::map<uint64_t, uint32_t> snapshotSmmu()
  {
    std::map<uint64_t, uint32_t> s;
    for (unsigned g = 0; g < 100; ++g) {
      s[vsmmu::smrOffset(g)] = R(kSmmu + vsmmu::smrOffset(g));
      s[vsmmu::s2crOffset(g)] = R(kSmmu + vsmmu::s2crOffset(g));
    }
    for (unsigned b = 0; b < 83; ++b) {
      s[vsmmu::cbarOffset(b)] = R(kSmmu + vsmmu::cbarOffset(b));
      s[vsmmu::cba2rOffset(b)] = R(kSmmu + vsmmu::cba2rOffset(b));
      s[(128 + b) * 4096] = R(kSmmu + (128 + b) * 4096) & 1;
    }
    return s;
  }
  uint32_t smmuRd(uint32_t o)
  {
    if ((o & 0xfff) == vsmmu::kTlbStatus && o >= 128 * 4096) return f.tlbStuck || o / 4096 - 128 == f.tlbStuckBank ? 1 : 0;
    if (o == vsmmu::kTlbGstatus) return 0;
    return R(kSmmu + o);
  }
  void smmuWr(uint32_t o, uint32_t v)
  {
    if (!ctrlOn() || !codecOn() || mm1 != kBcmMm1On) violation("SMMU write/TLB without video power and NoC");
    if (o >= 0x1000 && o < 0x1000 + 4 * 83 && ((v >> 16) & 3) != 1) violation("unsupported CBAR type restored");
    if (o >= 0xc00 && o < 0xc00 + 4 * 100) {
      if (!vsmmu::s2crRestorable(v, 83)) violation("illegal S2CR bank restored");
      if (f.faultIgnored && v == vsmmu::kS2crFault) return; // trapped FAULT write leaves legal translate
    }
    if (o >= 0x800 && o < 0x800 + 4 * 100 && !(v & 0x80000000u)) {
      event("smmu route-off");
      if (f.releaseSmrStuck || (o - 0x800) / 4 == f.smrStuckGroup) return;
    }
    if (o == vsmmu::kTlbGsync) event("smmu global-sync");
    if (o >= 128 * 4096 && (o & 0xfff) == vsmmu::kSctlr) {
      if (v & 1) event("smmu bank-on");
      v &= ~(1u << 12); // hardware keeps ASIDPNE at zero
      if (f.s1BadSctlr) v &= ~4u;
    }
    if (o >= 128 * 4096 && (o & 0xfff) == vsmmu::kTcr2) v |= 0x60; // observed TBI0/1 readback
    if (o >= 128 * 4096 && (o & 0xfff) == vsmmu::kTcr && f.s1BadTcr) v ^= 1;

    if (!v && (o == vsmmu::kTlbiAllNsnh || o == vsmmu::kTlbGsync || (o >= 128 * 4096 && ((o & 0xfff) == vsmmu::kTlbiAll ||
                                                                                         (o & 0xfff) == vsmmu::kTlbSync))))
      violation("an SMMU TLB register written with 0 (the trap path needs a non-zero value)");
    if (o >= 0x800 && o < 0x800 + 4 * 100 && (v & 0x80000000u)) {
      const unsigned g = (o - 0x800) / 4;
      const uint32_t s2cr = R(kSmmu + vsmmu::s2crOffset(g));
      const unsigned b = s2cr & 0xff;
      if (((s2cr >> 16) & 3) == 0 && !(R(kSmmu + (128 + b) * 4096) & 1)) violation("an SMR made valid before its bank translates");
      event("smr valid " + std::to_string(v & 0x7fff));
    }
    if ((o & 0xfff) == vsmmu::kFsr && o >= 128 * 4096) {
      R(kSmmu + o) &= ~v;   // write one to clear
      return;
    }
    R(kSmmu + o) = v;
  }
  // The SMMU's translation of a video stream's access, as the hardware walks our bank's table.
  bool translate(uint16_t sid, uint32_t iova, uint64_t *pa)
  {
    for (unsigned g = 0; g < 100; ++g) {
      const uint32_t smr = R(kSmmu + vsmmu::smrOffset(g));
      if (!(smr & 0x80000000u) || !vsmmu::covers(smr, sid)) continue;
      const uint32_t s2cr = R(kSmmu + vsmmu::s2crOffset(g)), type = (s2cr >> 16) & 3, b = s2cr & 0xff;
      if (type == 1) {
        *pa = iova;
        return true;
      }
      if (type != 0) return false;
      const uint32_t cb = (128 + b) * 4096;
      if (!(R(kSmmu + cb) & 1)) {
        *pa = iova;
        return true;
      }
      auto faultAt = [&](uint32_t bit) {
        R(kSmmu + cb + vsmmu::kFsr) |= bit;
        R(kSmmu + cb + vsmmu::kFarLo) = iova;
        return false;
      };
      if (f.sepFaults && ((R(kSmmu + cb + vsmmu::kTcr2) >> 15) & 7) != 7 && (iova >> 31)) return faultAt(1u << 1);
      if ((R(kSmmu + cb + vsmmu::kTcr) & 0x3f) != 32) return faultAt(1u << 1);
      const uint64_t ttbr = (uint64_t(R(kSmmu + cb + vsmmu::kTtbr0Hi) & 0xffff) << 32) | R(kSmmu + cb + vsmmu::kTtbr0Lo);
      uint64_t d = phys64(ttbr + 8 * (iova >> 30));
      if ((d & 3) != 3) return faultAt(1u << 1);
      d = phys64((d & vsmmu::kOutMask) + 8 * ((iova >> 21) & 511));
      if ((d & 3) != 3) return faultAt(1u << 1);
      d = phys64((d & vsmmu::kOutMask) + 8 * ((iova >> 12) & 511));
      if ((d & 3) != 3) return faultAt(1u << 1);
      if (!(d & vsmmu::kAf)) return faultAt(1u << 2);
      if (((d >> 2) & 7) != 0 || ((d >> 6) & 3) != 1) return faultAt(1u << 3);   // attribute 0, read-write
      CHECK(d >> 11 & 1);   // not-global: no other bank may hit it, whatever this session maps
      *pa = (d & vsmmu::kOutMask) | (iova & 0xfff);
      return true;
    }
    return false;
  }

  // ------------------------------------------------------------------------------------------ physical memory, DMA, the core's view
  std::map<uint64_t, uint8_t *> phys;   // 4 KiB page -> host bytes
  std::vector<uint8_t> uc, scratchPage;
  std::vector<uint64_t> tableMem, pixelTableMem;
  struct Backing {
    std::vector<uint8_t> bytes;
    std::vector<uint64_t> pages;
    unsigned place = 0;   // its stretch of physical memory, no other live arena's
  };
  std::map<SessionArena *, Backing> arenas;
  bool pixelTableAvailable = false;
  unsigned dmaAllocs = 0, dmaFrees = 0, arenaAttempts = 0, arenaFailures = 0, arenaFrees = 0, reclaims = 0;
  uint8_t *physPtr(uint64_t pa)
  {
    auto it = phys.find(pa & ~0xfffull);
    return it == phys.end() ? nullptr : it->second + (pa & 0xfff);
  }
  uint64_t phys64(uint64_t pa)
  {
    uint8_t *p = physPtr(pa);
    uint64_t v = 0;
    if (p) std::memcpy(&v, p, 8);
    return v;
  }
  void hashActive(const volatile uint8_t *base, char text[65])
  {
    CC_SHA256_CTX ctx; CC_SHA256_Init(&ctx);
    session::activeRows(base, [&](const uint8_t *p, unsigned n) { CC_SHA256_Update(&ctx,p,n); });
    uint8_t digest[32]; CC_SHA256_Final(digest,&ctx); session::hexDigest(digest,text);
  }
  bool dmaAlloc(Dma &d)
  {
    if (f.dmaFail) return false;
    ++dmaAllocs;
    uc.assign(kUcBytes, 0);
    scratchPage.assign(4096, 0);
    // As the kernel's owner (PianoVideo.cpp dmaAlloc): the session table in full, or today's pages when the larger contiguous
    // allocation is refused (the IOVA rung's high-only fallback).
    d.tablePages = d.session ? (f.rungTableRefused ? vsmmu::kHighOnlyTablePages : vsmmu::kMaxSessionTablePages) : vsmmu::kTablePages;
    const unsigned tablePages = d.tablePages;
    tableMem.assign(tablePages * 512, 0x5a5a5a5a5a5a5a5aull);
    for (unsigned i = 0; i < vsmmu::kUcPages; ++i) {
      d.pages[i] = 0x8d0000000ull + uint64_t((i * 389u) % 773u) * 0x1000;   // scattered, unique
      phys[d.pages[i]] = uc.data() + 4096 * i;
    }
    d.scratch = 0x8e0000000ull;
    phys[d.scratch] = scratchPage.data();
    d.tablesPa = 0x8e1000000ull;
    for (unsigned i = 0; i < tablePages; ++i) phys[d.tablesPa + 4096 * i] = reinterpret_cast<uint8_t *>(tableMem.data()) + 4096 * i;
    d.tables = tableMem.data();
    if (d.wantPixel && pixelTableAvailable) {
      pixelTableMem.resize(vsmmu::kPixelTablePages * 512);
      d.pixel = {pixelTableMem.data(), 0x8e2000000ull, vsmmu::kPixelTablePages, true};
      for (unsigned i = 0; i < d.pixel.pageCount; ++i)
        phys[d.pixel.pa + 4096 * i] = reinterpret_cast<uint8_t *>(d.pixel.cpu + 512 * i);
    }
    d.uc = reinterpret_cast<volatile uint32_t *>(uc.data());
    return true;
  }
  // One session's arena: the model's pages and bytes, described by the session's own SessionArena.
  // sparseArena (the 8K two-run tests): the page list is the full arena's, the CPU bytes and the DMA-readable pages are one page's:
  // those tests look at the table and the IOVA runs, never at pictures.
  bool sparseArena = false;
  bool arenaAlloc(SessionArena &a, const Dma &, uint32_t bytes, const session::Layout &)
  {
    ++arenaAttempts;
    if (arenaFailures) { --arenaFailures; return false; }
    // Give each simultaneously live arena its own storage and page list.
    auto [it, inserted] = arenas.try_emplace(&a);
    CHECK(inserted && arenas.size() <= 6);
    std::set<unsigned> used;
    for (const auto &[owner, backing] : arenas)
      if (owner != &a) used.insert(backing.place);
    while (used.count(it->second.place)) ++it->second.place;
    const unsigned place = it->second.place;
    auto &sessionPa = it->second.pages;
    auto &sessionArena = it->second.bytes;
    sessionPa.assign(bytes / 4096, 0);
    a.arenaPages = sessionPa.data();
    sessionArena.assign(sparseArena ? 4096 : bytes, 0);
    a.arena = sessionArena.data();
    a.arenaBytes = bytes;
    for (unsigned i = 0; i < sessionPa.size(); ++i) {
      a.arenaPages[i] = place ? 0xb00000000ull + (place - 1) * 0x60000000ull + i * 8192ull :
                        i < 2 ? testram::kRegion0Page + i * 4096 : 0x900000000ull + i * 8192ull;
      if (!sparseArena) phys[a.arenaPages[i]] = sessionArena.data() + 4096 * i;
    }
    return true;
  }
  // k27 0139: the session asks the kernel's synchronous reclaim for the bytes it wanted (the double notes them).
  uint32_t reclaimWant = 0, refusedIova = 0;
  void reclaimArenaMemory(uint32_t want) { ++reclaims; reclaimWant = want; }
  void noteRefusedIova(uint32_t bytes) { refusedIova += bytes; }
  void arenaFree(SessionArena &a, bool)
  {
    ++arenaFrees;
    for (auto pa : arenas.at(&a).pages) phys.erase(pa);
    arenas.erase(&a);
    a = SessionArena{};
  }
  void dmaFree(Dma &d)
  {
    if (fw.authed) violation("DMA freed before PAS quiesce");
    if (f.tlbStuck) violation("DMA freed after unconfirmed TLB sync");
    for (unsigned g = 0; g < 100; ++g) {
      const uint32_t smr = R(kSmmu + vsmmu::smrOffset(g));
      if ((smr & 0x80000000u) && (vsmmu::covers(smr, kStreamFirst) || vsmmu::covers(smr, kStreamSecond)))
        violation("DMA freed with a video stream still routed");
    }
    event("dma free");
    ++dmaFrees;
    phys.clear();
    d.uc = nullptr;
    d.tables = nullptr;
    d.pixel = vsmmu::Tables{};
  }
  bool dmaRd(uint16_t sid, uint32_t iova, uint32_t *v)
  {
    uint64_t pa = 0;
    if (!translate(sid, iova, &pa)) return false;
    uint8_t *p = physPtr(pa);
    if (!p) {
      violation("the core read %#x -> pa %#llx: not memory of ours", iova, (unsigned long long)pa);
      return false;
    }
    std::memcpy(v, p, 4);
    return true;
  }
  bool dmaWr(uint16_t sid, uint32_t iova, uint32_t v)
  {
    uint64_t pa = 0;
    if (!translate(sid, iova, &pa)) return false;
    uint8_t *p = physPtr(pa);
    if (!p) {
      violation("the core wrote %#x -> pa %#llx: not memory of ours", iova, (unsigned long long)pa);
      return false;
    }
    std::memcpy(p, &v, 4);
    return true;
  }

  // ------------------------------------------------------------------------------------------------------------ the firmware
  struct Fw {
    bool authed = false, suspended = false, hfiUp = false, pcReady = false, idle = false, wfi = false;
    uint32_t ucError = 0, session = 0;
    unsigned boots = 0, inits = 0, versions = 0, ifpcs = 0, pcPreps = 0, services = 0;
    uint32_t ubwc[7] = {};
    std::vector<uint32_t> headerIds, packetIds;
    uint32_t replyId = 0;
  } fw;
  uint32_t ctrlStatus()
  {
    if (!fw.hfiUp) return fw.ucError;
    return kCtrlStatusInitDone | (fw.idle ? kCtrlStatusIdle : 0) | (fw.pcReady ? kCtrlStatusPcReady : 0);
  }
  uint32_t qtbl() { return R(kIris + kQtblAddr); }
  bool ucRight()
  {
    const uint32_t t = qtbl();
    if (R(kIris + kUcRegionAddr) != t || (t & (kUcRegionAlign - 1)) || R(kIris + kUcRegionSize) != kUcRegionBytes ||
        R(kIris + kQtblInfo) != 1 || R(kIris + kWrapperSpare0) != 1 || R(kIris + kSfrAddr) != t + kSfrOffset + 1)
      return false;
    uint32_t v = 0;
    const struct {
      uint32_t off, want;
    } words[] = {{hfi::kTblSize, 456}, {hfi::kTblQhdr0Offset, 288}, {hfi::kTblQhdrSize, 56}, {hfi::kTblNumQ, 3}, {hfi::kTblNumActiveQ, 3},
                 {kSfrOffset, kSfrBytes}};
    for (const auto &w : words)
      if (!dmaRd(kStreamFirst, t + w.off, &v) || v != w.want) return false;
    for (unsigned q = 0; q < 3; ++q) {
      const uint32_t h = t + hfi::qhdr(q);
      const struct {
        uint32_t off, want;
      } qw[] = {{hfi::kQStatus, 1}, {hfi::kQStart, t + hfi::qbase(q)}, {hfi::kQType, q | 0x0101u << 16}, {hfi::kQSize, kHfiQueueBytes / 4},
                {hfi::kQPktSize, 0}};
      for (const auto &w : qw)
        if (!dmaRd(kStreamFirst, h + w.off, &v) || v != w.want) return false;
    }
    return true;
  }
  void fwBoot()
  {
    ++fw.boots;
    event("ctrl init");
    if (!fw.authed || fw.suspended || f.fwNoBoot) {
      fw.ucError = 0;
      return;
    }
    if (f.fwBadUc || !ucRight()) {
      fw.ucError = kCtrlStatusErrorUcRegion;
      return;
    }
    fw.hfiUp = true;
    fw.idle = fw.wfi = true;
    fw.pcReady = false;
  }
  // The firmware's side of a queue (variable-size packets in words, wrapping), through the SMMU.
  bool qRead(unsigned q, std::vector<uint32_t> &out)
  {
    const uint32_t h = qtbl() + hfi::qhdr(q), base = qtbl() + hfi::qbase(q);
    uint32_t w = 0, rd = 0, size = 0;
    if (!dmaRd(kStreamFirst, h + hfi::kQWrite, &w) || !dmaRd(kStreamFirst, h + hfi::kQRead, &rd) || w == rd) return false;
    if (!dmaRd(kStreamFirst, base + 4 * rd, &size) || !size || size > 4096) return false;
    out.assign(size / 4, 0);
    for (uint32_t i = 0; i < size / 4; ++i)
      if (!dmaRd(kStreamFirst, base + 4 * ((rd + i) % (kHfiQueueBytes / 4)), &out[i])) return false;
    // The firmware queue table and rings use the non-pixel context for both reads and writes.
    return dmaWr(kStreamFirst, h + hfi::kQRead, (rd + size / 4) % (kHfiQueueBytes / 4));
  }
  void qWrite(unsigned q, const std::vector<uint32_t> &msg)
  {
    const uint32_t h = qtbl() + hfi::qhdr(q), base = qtbl() + hfi::qbase(q);
    uint32_t w = 0;
    if (!dmaRd(kStreamFirst, h + hfi::kQWrite, &w)) return;
    for (size_t i = 0; i < msg.size(); ++i)
      if (!dmaWr(kStreamFirst, base + 4 * ((w + i) % (kHfiQueueBytes / 4)), msg[i])) return;
    dmaWr(kStreamFirst, h + hfi::kQWrite, uint32_t((w + msg.size()) % (kHfiQueueBytes / 4)));
  }
  void reply(uint32_t type, uint32_t flags, const std::vector<uint32_t> &payload)
  {
    std::vector<uint32_t> m = {uint32_t(64 + 4 * payload.size()), 0, fw.replyId++, 0, 0, 0, 0, 1,
                               uint32_t(32 + 4 * payload.size()), type, flags, 0, 0, 0, 0, 0};
    m.insert(m.end(), payload.begin(), payload.end());
    qWrite(hfi::kMsgq, m);
  }
  std::set<uint32_t> sessions;   // opened and not closed
  void sessionReply(uint32_t sid, uint32_t type, uint32_t port)
  {
    qWrite(hfi::kMsgq, {64, sid, fw.replyId++, 0, 0, 0, 0, 1, 32, type, kHfiFwSuccess, 0, port, 0, 0, 0});
  }
  void debugLine(const char *text)
  {
    std::vector<uint8_t> b(16 + 1 + std::strlen(text) + 1, 0);
    std::memcpy(b.data() + 17, text, std::strlen(text));
    while (b.size() % 4) b.push_back(0);
    std::vector<uint32_t> m(b.size() / 4);
    std::memcpy(m.data(), b.data(), b.size());
    m[0] = uint32_t(b.size());
    qWrite(hfi::kDbgq, m);
  }
  void fwService()
  {
    if (!fw.hfiUp || f.fwNoReply) return;
    ++fw.services;
    std::vector<uint32_t> msg;
    while (qRead(hfi::kCmdq, msg)) {
      if (msg[1] && msg[1] != fw.session && !sessions.count(msg[1])) violation("a host message with a session before any session");
      fw.headerIds.push_back(msg[2]);
      uint32_t at = 8;
      for (uint32_t i = 0; i < msg[7] && at < msg.size(); ++i) {
        const uint32_t *p = msg.data() + at, size = p[0], type = p[1], flags = p[2];
        fw.packetIds.push_back(p[5]);
        if (type == session::Open) {
          fw.session = p[8];
          sessions.insert(p[8]);
        }
        if (f.sessionAnswers && (type == session::Open || type == session::Start || type == session::Stop || type == session::Close))
          sessionReply(type == session::Open ? p[8] : msg[1], type, p[4]);
        if (type == session::Close) sessions.erase(msg[1]);
        else if (type == kHfiCmdInit) {
          ++fw.inits;
          if (p[8] != kHfiArchLx || flags != (kHfiHostResponse | kHfiHostIntr | kHfiHostNonDiscardable) || size != 36)
            violation("a malformed INIT packet");
          debugLine("VIDEO: system init");
          if (f.fwSysError) reply(0x05000001, kHfiFwSystemError, {});
          else reply(kHfiCmdInit, f.fwInitFail ? 0 : kHfiFwSuccess, {});
        } else if (type >= kHfiPropUbwcMaxChannels && type <= kHfiPropUbwcBankSpreading) {
          fw.ubwc[type - kHfiPropUbwcMaxChannels] = p[8];
        } else if (type == kHfiPropImageVersion) {
          ++fw.versions;
          if (!(flags & kHfiHostGetProperty) || size != 32) violation("a malformed IMAGE_VERSION get-property");
          if (!f.fwNoVersion) {
            char text[kHfiVersionChars] = "video-firmware.vpu35.model";
            text[30] = 0;   // NULs inside become spaces
            text[31] = 'x';
            std::vector<uint32_t> payload(kHfiVersionChars / 4);
            std::memcpy(payload.data(), text, kHfiVersionChars);
            reply(kHfiPropImageVersion, kHfiFwSuccess, payload);
          }
        } else if (type == kHfiPropIntraFramePc) {
          ++fw.ifpcs;
        } else if (type == kHfiCmdPowerCollapse) {
          ++fw.pcPreps;
          fw.pcReady = true;
        }
        at += size / 4;
      }
    }
    fw.idle = fw.wfi = !f.fwNotIdle;
  }

  // --------------------------------------------------------------------------------------------- the firmware file, the secure world
  std::vector<uint8_t> image, carve, meta;
  unsigned releases = 0, metaFrees = 0;
  bool carveMapped = false;
  int depth = 0, maxDepth = 0;
  std::vector<std::pair<std::string, int>> calls;
  int fwRead(const uint8_t **bytes, uint64_t *size)
  {
    if (f.noFile) return 2;
    *bytes = image.data();
    *size = image.size();
    return 0;
  }
  void fwRelease() { ++releases; }
  void sha256(const uint8_t *p, uint64_t n, uint8_t out[32]) { ::sha256(p, n, out); }
  uint8_t *fwMetadata(uint64_t bytes, uint64_t *pa)
  {
    meta.assign(bytes, 0xee);
    *pa = 0x8f0000000ull;
    return meta.data();
  }
  void fwMetadataFree() { ++metaFrees; }
  volatile uint8_t *carveoutMap(uint64_t pa, uint64_t bytes)
  {
    if (pa != kCarveout || bytes > kCarveoutBytes) violation("a carveout mapping outside video@9c300000");
    carveMapped = true;
    return carve.data();
  }
  void carveoutUnmap() { carveMapped = false; }
  void scmHold(bool take)
  {
    depth += take ? 1 : -1;
    if (depth < 0) violation("the secure-call lock given back without a hold");
    if (depth > maxDepth) maxDepth = depth;
    event(take ? "scm take" : "scm give");
  }
  int call(const char *name)
  {
    calls.push_back({name, depth});
    event(std::string("scm ") + name);
    return f.scmFail == name ? 1 : 0;
  }
  bool metaRight() const
  {
    const ImageSpec s;
    const std::vector<uint8_t> img = makeImage(s);
    if (meta.size() != 212 + 0x100) return false;
    return std::memcmp(meta.data(), img.data(), 212) == 0 && std::memcmp(meta.data() + 212, img.data() + 0x2000, 0x100) == 0;
  }
  bool carveRight() const
  {
    for (uint32_t i = 0; i < 0x800; ++i)
      if (carve[i] != image[0x1000 + i]) return false;
    for (uint32_t i = 0; i < 0x400; ++i)
      if (carve[0x1000 + i] != image[0x1800 + i]) return false;
    for (uint32_t i = 0x1400; i < 0x3000; ++i)
      if (carve[i]) return false;
    for (uint32_t i = 0x100000; i < 0x101000; ++i)
      if (carve[i]) return false;
    return carve[0x800] == 0xaa;   // not part of any segment: untouched
  }
  int scmPasInit(uint64_t pa)
  {
    if (pa != 0x8f0000000ull || !metaRight()) violation("init_image with the wrong metadata");
    if (!codecOn()) violation("PAS with the core unpowered");
    return call("init");
  }
  int scmPasMemSetup(uint64_t pa, uint64_t bytes)
  {
    if (pa != kCarveout || bytes != 0x101000) violation("mem_setup with %#llx + %#llx", (unsigned long long)pa, (unsigned long long)bytes);
    return call("memsetup");
  }
  int scmPasAuth()
  {
    if (!carveRight()) violation("auth_and_reset with the carveout not as the image says");
    if (carveMapped) violation("auth_and_reset with the carveout still mapped");
    const int rc = call("auth");
    if (!rc) fw.authed = true;
    return rc;
  }
  int scmMpVideoVar(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
  {
    if (a != 0 || b != 0x25800000 || c != 0x01000000 || d != 0x24800000) violation("MP_VIDEO_VAR with other ranges");
    if (!fw.authed) violation("MP_VIDEO_VAR before auth_and_reset");
    return call("mpvideovar");
  }
  int scmPasShutdown()
  {
    if (!codecOn()) violation("PAS shutdown with the core unpowered");
    const int rc = call("shutdown");
    if (!rc) { fw.authed = false; fw.hfiUp = false; }
    return rc;
  }
  int scmRemoteState(uint32_t s)
  {
    if (s == 0) {
      if (!fw.pcReady) violation("SET_REMOTE_STATE(0) before PC_READY");
      fw.suspended = true;
    } else {
      fw.suspended = false;
    }
    return call(s ? "remote1" : "remote0");
  }

  // ------------------------------------------------------------------------------------------------------------- dispatch
  uint32_t rd(uint64_t pa)
  {
    ++reads;
    if (in(pa, kGcc, 0x200000)) return gccRd(uint32_t(pa - kGcc));
    if (in(pa, kVideoCc, kVideoCcBytes)) {
      if (!vccOk()) violation("VIDEO_CC +%#x read with its rails or GCC's video AHB off", uint32_t(pa - kVideoCc));
      return ccRd(uint32_t(pa - kVideoCc));
    }
    if (in(pa, kIris, kIrisBytes)) {
      const uint32_t o = uint32_t(pa - kIris);
      if (o == kCpuIcSoftInt || o == kCpuCsA2hSoftIntClr) violation("an acting register read");
      if (o < 0xa0000 ? !codecOn() : !ctrlOn()) violation("core +%#x read with its domain off", o);
      return irisRd(o);
    }
    if (in(pa, kSmmu, kSmmuBytes)) return smmuRd(uint32_t(pa - kSmmu));
    violation("a read of %#llx", (unsigned long long)pa);
    return 0;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    ++writes;
    if (in(pa, kGcc, 0x200000)) return gccWr(uint32_t(pa - kGcc), v);
    if (in(pa, kVideoCc, kVideoCcBytes)) {
      if (!vccOk()) violation("VIDEO_CC +%#x written with its rails or GCC's video AHB off", uint32_t(pa - kVideoCc));
      return ccWr(uint32_t(pa - kVideoCc), v);
    }
    if (in(pa, kIris, kIrisBytes)) {
      const uint32_t o = uint32_t(pa - kIris);
      if (o < 0xa0000 ? !codecOn() : !ctrlOn()) violation("core +%#x written with its domain off", o);
      return irisWr(o, v);
    }
    if (in(pa, kSmmu, kSmmuBytes)) return smmuWr(uint32_t(pa - kSmmu), v);
    violation("a write to %#llx", (unsigned long long)pa);
  }

  // Everything back off: what every failure must leave.
  bool allOff()
  {
    const bool clocks = !(R(kVideoCc + kCcMvs0cClk) & 1) && !(R(kVideoCc + kCcMvs0cFreerun) & 1) && !(R(kVideoCc + kCcMvs0Clk) & 1) &&
                        !(R(kVideoCc + kCcMvs0Freerun) & 1) && !gccEn(kGccVideoAxi0) && !gccEn(kGccVideoAxi1);
    const bool pll = R(kVideoCc + kCcPll0 + kPllOpmode) == kPllStandby && !(R(kVideoCc + kCcPll0) & kPllOutctrl);
    return !mvs0cOn() && !mvs0On() && clocks && pll && mxc == 0 && mm1 != kBcmMm1On && depth == 0;
  }
};

// The pin of the synthetic image (Firmware::pinBytes/pinSha), set for every run.
struct Pin {
  uint8_t sha[32];
  uint64_t bytes;
};
static Pin pinOf(const std::vector<uint8_t> &img)
{
  Pin p;
  sha256(img.data(), img.size(), p.sha);
  p.bytes = img.size();
  return p;
}

struct Run {
  std::unique_ptr<Model> m = std::make_unique<Model>();
  std::unique_ptr<Bringup<Model>> b;
  Pin pin;
  SessionMemory mem;
  Run()
  {
    b = std::make_unique<Bringup<Model>>(*m);
    pin = pinOf(m->image);
    b->firmware.pinBytes = pin.bytes;
    b->firmware.pinSha = pin.sha;
  }
  int go(uint32_t floor = kMmcxDisplayFloor) { return b->run(floor, mem); }
  int powerOn()
  {
    uint32_t bytes = 0;
    const uint8_t *db = m->cmdDb(&bytes);
    b->res = rpmh::resources(db, bytes);
    return b->res.error ? kErrRpmh : b->on();
  }
  int powerCycle()
  {
    const int rc = powerOn();
    return rc ? rc : b->off();
  }
};

static void quiet(const Model &m, const char *what)
{
  if (!m.violations.empty()) {
    std::printf("  %s: %zu violation(s), first: %s\n", what, m.violations.size(), m.violations[0].c_str());
    ++failures;
  }
}

// ======================================================================================================================== V1
static void testPowerCycles()
{
  Run one;
  CHECK(one.powerCycle() == kOk);
  quiet(*one.m, "V1 one cycle");
  Run x;
  for (unsigned i = 0; i < 20; ++i) CHECK(x.powerCycle() == kOk);
  quiet(*x.m, "V1 20 cycles");
  Model &m = *x.m;
  CHECK(m.allOff());
  // The votes: MXC up and down every cycle, MM1 on and off, MMCX sent once at the display's floor and never lowered.
  CHECK(m.count("vote mxc 4") == 20 && m.count("vote mxc 0") == 20);
  CHECK(m.count("mm1 on") == 20 && m.count("mm1 off") == 20);
  CHECK(m.count("vote mmcx 8") == 1 && m.mmcx == kMmcxNomL1);
  CHECK(one.b->votes.requests == 4 && x.b->votes.requests == 80);   // rails up, MM1 on, MM1 off, rails down: four a cycle
  // The order, cycle 1: rails before VIDEO_CC, MVS0C before its clocks, PLL0 locked before the RCG switch, MVS0C before MVS0, the
  // codec off before the controller, the resets after the controller's GDSC, MM1 off before the rails go down.
  CHECK(m.first("vote mxc 4") < m.first("gdsc mvs0c on"));
  CHECK(m.first("gdsc mvs0c on") < m.first("rcg pll0") && m.first("rcg pll0") < m.first("branch 32860 on"));
  CHECK(m.first("gdsc mvs0c on") < m.first("gdsc mvs0 on"));
  CHECK(m.first("gdsc mvs0 off") < m.first("gdsc mvs0c off"));
  CHECK(m.first("gdsc mvs0c off") < m.first("reset axi0") && m.first("reset vcodec0") > m.first("gdsc mvs0c off"));
  CHECK(m.first("lpi mvp") < m.first("gdsc mvs0 off") && m.first("lpi cpu") < m.first("gdsc mvs0c off"));
  CHECK(m.first("mm1 off") < m.first("vote mxc 0"));
  CHECK(m.first("rcg xo") > m.first("gdsc mvs0 off") && m.first("rcg xo") < m.first("gdsc mvs0c off"));
  CHECK(m.count("reset axi0") == 20 && m.count("reset axi1") == 20 && m.count("reset core") == 20 && m.count("reset vcodec0") == 20);
  CHECK(m.R(kVideoCc + kCcMvs0Rcg + 4) == kRcgCfgXo);
  // Every write logged once: twenty cycles log what two cycles log (the second cycle adds exactly the two GDSC words with RETAIN_FF
  // kept from the first, as Linux keeps it); the log has one line per logged pair.
  Run two;
  for (unsigned i = 0; i < 2; ++i) CHECK(two.powerCycle() == kOk);
  std::set<std::string> firstCycle;
  for (const auto &l : one.m->lines)
    if (l.rfind("write ", 0) == 0) firstCycle.insert(l);
  std::vector<std::string> added;
  for (const auto &l : two.m->lines)
    if (l.rfind("write ", 0) == 0 && !firstCycle.count(l)) added.push_back(l);
  CHECK(added.size() == 2 && added[0] == "write videocc+0x8034 = 00226800 (mvs0c GDSC: out of collapse)" &&
        added[1] == "write videocc+0x8068 = 00226800 (mvs0 GDSC: out of collapse)");
  // (every cycle after the first writes the same count; each of them reached the hardware)
  CHECK(x.b->log.logged == two.b->log.logged &&
        x.b->log.writes == one.b->log.writes + 19 * (two.b->log.writes - one.b->log.writes) && two.b->log.writes > one.b->log.writes);
  unsigned writeLines = 0;
  for (const auto &l : m.lines) writeLines += l.rfind("write ", 0) == 0;
  CHECK(writeLines == x.b->log.logged && x.b->log.overflow == 0);
  CHECK(m.logged("branch gcc_video_ahb_clk: on raw before 80000002"));
  CHECK(m.logged("branch gcc_video_ahb_clk: on raw after 80000003 (halt check skipped)"));
  CHECK(m.logged("branch gcc_video_xo_clk: on raw after 00000001 (halt check skipped)"));
  CHECK(m.logged("GDSC mvs0c GDSC: out of collapse raw before"));
  CHECK(m.logged("GDSC mvs0c GDSC: out of collapse raw after"));
  CHECK(m.logged("branch video_cc_mvs0c_freerun_clk: on raw after") && m.logged("(running)"));
  // The calibration ran once (PCAL_NOT_DONE), PLL0's configuration was written once (the probe's set-up is once per boot).
  CHECK(m.pcalDone);
}

static void testPowerAhbOff()
{
  Run x;
  x.m->coldAhbOff();
  CHECK(x.powerCycle() == kOk);
  quiet(*x.m, "V1 with GCC's video AHB off at first");
  CHECK(x.b->pst.gccAhbOn && x.m->gccEn(kGccVideoAhb));   // turned on and left on, as Linux does
}

static void testPowerFaults()
{
  struct Case {
    const char *name;
    void (*set)(Faults &);
    int error, step;
  } cases[] = {
      {"rails not completed", [](Faults &f) { f.rpmhNoComplete = true; }, kErrRpmh, kStepRails},
      {"the RPMh owner word held", [](Faults &f) { f.rpmhLockBusy = true; }, kErrRpmh, kStepRails},
      {"controller GDSC stuck", [](Faults &f) { f.gdscStuck = true; }, kErrGdsc, kStepCtrlGdsc},
      {"PLL0 no lock", [](Faults &f) { f.pllNoLock = true; }, kErrPll, kStepCtrlClocks},
      {"RCG update stuck", [](Faults &f) { f.rcgStuck = true; }, kErrRcg, kStepCtrlClocks},
      {"mvs0 divider", [](Faults &f) { f.wrongDivider = true; }, kErrDivider, kStepCtrlClocks},
      {"branch stuck", [](Faults &f) { f.branchStuck = true; }, kErrBranch, kStepCtrlClocks},
      {"codec GDSC stuck", [](Faults &f) { f.codecGdscStuck = true; }, kErrGdsc, kStepCodecGdsc},
  };
  for (const Case &c : cases) {
    Run x;
    c.set(x.m->f);
    if (x.m->f.gccStuck) x.m->coldAhbOff();
    const int rc = x.powerCycle();
    if (rc != c.error || x.b->pst.failedStep != c.step)
      std::printf("  case %s: rc %d (%s) step %d\n", c.name, rc, errorName(rc), x.b->pst.failedStep);
    CHECK(rc == c.error && x.b->pst.failedStep == c.step);
    CHECK(x.m->allOff());
    if (x.m->f.rpmhNoComplete) CHECK(x.b->votes.last == -60 && x.m->mxc == 0);
    quiet(*x.m, c.name);
  }
}

// MVS0 found hardware-controlled with SW_COLLAPSE clear (the survey's "off, hardware-controlled"): VIDEO_CC's set-up takes it out of
// hardware control, as Linux's gdsc_init does, which leaves it requested on; a failure before the codec's own step still collapses it.
static void testPowerFoundRequestedOn()
{
  for (bool fail : {false, true}) {
    Run x;
    x.m->R(kVideoCc + kCcMvs0Gdsc) = kGdscHwControl | 0x00222000;
    x.m->f.pllNoLock = fail;
    CHECK(x.powerCycle() == (fail ? kErrPll : kOk));
    CHECK(x.m->logged("the codec GDSC was found requested on") && !x.m->mvs0On() && x.m->allOff());
    quiet(*x.m, "V1 MVS0 found requested on");
  }
}

// PLL0 found running at a rate outside the operating-point table: its configuration is kept (as Linux does), so the power-on
// refuses it at step 15 (no corner could be voted for it).
static void testPllFoundRunning()
{
  Run x;
  const uint64_t p = kVideoCc + kCcPll0;
  x.m->R(p) = kPllOutctrl | kPllResetN;
  x.m->R(p + kPllOpmode) = kPllRun;
  x.m->R(p + kPllUserCtl) = kPllOutMask;
  x.m->R(p + kPllL) = 0x30;
  x.m->R(p + kPllAlpha) = 0;
  x.m->pcalDone = true;   // a PLL that runs has calibrated
  CHECK(x.powerCycle() == kErrPll && x.b->pst.failedStep == kStepCtrlClocks);
  CHECK(x.m->logged("PLL0 already runs (L 0x30)") && x.m->logged("not an operating point of the table"));
  CHECK(!x.m->mvs0cOn() && !x.m->mvs0On() && x.m->mxc == 0 && x.m->mm1 != kBcmMm1On);
}

// PLL0 found running at 1014 MHz (OPP 1: L 52, alpha 0xd000) or 900 MHz (L 46, alpha 0xe000: 46.875 x 19.2, not a table rate): the
// table rate is taken as the operating point and the cycle completes; the power-off puts PLL0 back to 720 MHz through the latch
// (Linux's LATCH_INPUT / ACK_LATCH sequence on the running PLL), so the next power-on finds the proven configuration. A latch that
// is not acknowledged leaves it there and says so.
static void testPllFoundAtOpp()
{
  for (bool ack : {true, false}) {
    Run x;
    const uint64_t p = kVideoCc + kCcPll0;
    x.m->R(p) = kPllOutctrl | kPllResetN;
    x.m->R(p + kPllOpmode) = kPllRun;
    x.m->R(p + kPllUserCtl) = kPllOutMask;
    x.m->R(p + kPllL) = kPllOppL[1];
    x.m->R(p + kPllAlpha) = kPllOppAlpha[1];
    x.m->pcalDone = true;
    x.m->f.latchNoAck = !ack;
    CHECK(x.powerCycle() == kOk);
    CHECK(x.m->logged("PLL0 already runs at 1014 MHz (OPP 1, 338 MHz core): taken as that operating point"));
    // OPP 1's corners are OPP 0's (MXC svs; MMCX at the display floor): nothing was sent for them.
    CHECK(x.m->count("vote mxc 4") == 1 && x.m->mxc == 0 && x.m->allOff());
    CHECK(ack ? (x.m->R(p + kPllL) & 0xffff) == kPllConfigL && (x.m->R(p + kPllAlpha) & 0xffff) == kPllConfigAlpha &&
               x.b->pst.opp == 0 && x.b->pst.oppLowers == 1 && x.b->pst.latchFailed == 0 && x.m->logged("PLL0 back to 720 MHz")
             : (x.m->R(p + kPllL) & 0xffff) == kPllOppL[1] && x.b->pst.opp == 1 && x.b->pst.oppLowers == 0 &&
               x.b->pst.latchFailed == 1 && x.m->logged("return to 720 MHz was not latched"));
    // The cycle's write log is the cycle's own: one latch at the power-off, no corner vote.
    CHECK(x.b->log.writes > 0 && x.b->pst.oppRaises == 0 && x.b->pst.cornerFailed == 0);
    quiet(*x.m, "V1 PLL0 found at OPP 1");
  }
  for (uint32_t l : {46u, 48u}) {   // 900 MHz (L 46, alpha 0xe000) and 921.6 MHz (L 48): outside the table
    Run x;
    const uint64_t p = kVideoCc + kCcPll0;
    x.m->R(p) = kPllOutctrl | kPllResetN;
    x.m->R(p + kPllOpmode) = kPllRun;
    x.m->R(p + kPllUserCtl) = kPllOutMask;
    x.m->R(p + kPllL) = l;
    x.m->R(p + kPllAlpha) = l == 46 ? 0xe000 : 0;
    x.m->pcalDone = true;
    CHECK(x.powerCycle() == kErrPll && x.b->pst.failedStep == kStepCtrlClocks && x.b->pst.opp == 0 && x.m->allOff());
  }
  CHECK(pllHz(46, 0xe000) == 900000000u);
}

static void testPowerOffWarnings()
{
  for (int which = 0; which < 3; ++which) {
    Run x;
    if (which == 0) x.m->f.lpiDeny = true;
    if (which == 1) x.m->f.notIdle = true;
    if (which == 2) x.m->f.cpuLpiStuck = true;
    CHECK(x.powerCycle() == kOk);   // Linux goes on past these; so do we: the power-off completes
    CHECK(x.b->pst.offWarnings >= 1 && x.m->allOff());
    quiet(*x.m, "V1 off-side warnings");
  }
}

static void testMmcxFloor()
{
  Run x;
  x.m->allowMmcxDrop = true;
  CHECK(x.go(0) == kOk);
  CHECK(x.m->count("vote mmcx 8") == 1 && x.m->count("vote mmcx 4") == 0 && x.m->count("vote mmcx 0") == 0);
  CHECK(x.b->votes.floorVlvl == kMmcxDisplayFloor);
  CHECK(x.m->logged("boot-display guard"));
  quiet(*x.m, "V1 floor 0");
}

// The shared votes (package/include/PianoMmVotes.h) with the camera as the other client: the camera already holds MXC at low_svs
// (hlvl 3), MMCX at the floor (hlvl 8) and MM1 on. A V1 cycle raises MXC to svs and, at its power-off, gives MXC back to the
// camera's level instead of 0 and leaves MM1 on: the video core's release never drops the camera's need. Then the camera's own
// release (as PianoCamera makes it) takes MXC to 0 and MM1 off.
static void testSharedVotes()
{
  Run x;
  Model &m = *x.m;
  volatile uint32_t *w = m.mmWords();
  w[piano_mm_need_index(PIANO_MM_MXC, PIANO_MM_CAMERA)] = 0x40;
  w[piano_mm_need_index(PIANO_MM_MMCX, PIANO_MM_CAMERA)] = 0x40;
  w[piano_mm_need_index(PIANO_MM_MM1, PIANO_MM_CAMERA)] = PIANO_MM_BCM_ON;
  w[piano_mm_floor_index(PIANO_MM_MMCX)] = kVlvlNomL1;
  w[piano_mm_sent_index(PIANO_MM_MXC)] = 3;
  w[piano_mm_sent_index(PIANO_MM_MMCX)] = 8;
  w[piano_mm_sent_index(PIANO_MM_MM1)] = PIANO_MM_BCM_ON;
  w[PIANO_MM_SENT_VALID] = PIANO_MM_ALL;
  m.mxc = 3;
  m.mm1 = kBcmMm1On;
  CHECK(x.powerCycle() == kOk);
  quiet(m, "V1 with the camera's votes");
  CHECK(m.count("vote mxc 4") == 1 && m.count("vote mxc 3") == 1 && m.count("vote mxc 0") == 0);
  CHECK(m.count("mm1 on") == 0 && m.count("mm1 off") == 0 && m.mm1 == kBcmMm1On && m.mxc == 3);
  CHECK(m.count("vote mmcx 8") == 0 && m.mmcx == kMmcxNomL1);
  CHECK(x.b->votes.requests == 2);   // MXC up, MXC back to the camera's level; MM1 needed by the camera throughout
  CHECK(piano_mm_need(&x.b->votes.mm, PIANO_MM_MXC, PIANO_MM_VIDEO) == 0 && w[piano_mm_sent_index(PIANO_MM_MXC)] == 3);
  // The camera's release through the same words (its kext's half, simulated with the video model's DRV-2 as the transport).
  struct Cam {
    Model *m;
    static uint32_t addr(void *, unsigned r) { return r == PIANO_MM_MXC ? kAddrMxc : r == PIANO_MM_MMCX ? kAddrMmcx : kAddrMm1; }
    static int level(void *, unsigned, uint32_t vlvl, uint32_t *h)
    {
      *h = vlvl == 0 ? 0 : vlvl <= 0x40 ? 3 : 8;
      return 0;
    }
    static int send(void *c, const PianoMmCmd *cmds, unsigned n)
    {
      for (unsigned i = 0; i < n; ++i) static_cast<Cam *>(c)->m->vote(cmds[i].addr, cmds[i].data);
      return 0;
    }
    static void sleep(void *, uint32_t) {}
  } cam{&m};
  const PianoMmVotesOps ops = {&cam, Cam::addr, Cam::level, Cam::send, Cam::sleep, nullptr};
  PianoMmVotes c{};
  c.words = w;
  c.lock = m.mmLock();
  c.tag = PianoMmTagCamera;
  c.client = PIANO_MM_CAMERA;
  c.floor[PIANO_MM_MMCX] = kVlvlNomL1;
  c.ops = &ops;
  CHECK(piano_mm_votes_bus(&c, 0) == 0 && m.mm1 == kBcmMm1Off);
  CHECK(piano_mm_votes_rails(&c, 0, 0) == 0 && m.mxc == 0 && m.mmcx == kMmcxNomL1);
  CHECK(m.allOff() && *m.mmLock() == 0);
  quiet(m, "the camera's release");
}

static void testNoCmdDb()
{
  Run x;
  x.m->f.noCmdDb = true;
  CHECK(x.go() == kErrRpmh && x.m->writes == 0);
  Run y;
  y.m->cmddb = makeCmdDb({{"mxc.lvl", kAddrMxc, levelsAux(kMxcLevels, 9, 7)}}, {{"MM1", kAddrMm1, bcmAux(1000, 32, 1)}});
  CHECK(y.go() == kErrRpmh && y.m->writes == 0 && y.b->res.missing && std::strcmp(y.b->res.missing, "mmcx.lvl") == 0);
}

// ======================================================================================================================== V2
static void testFirmwarePas()
{
  CHECK(kPasId == 9 && kPasId != 1 && kPasId != 13 && kPasId != 36);
  CHECK(kCarveout == 0x9c300000 && kCarveoutBytes == 0x800000);
  Run x;
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(x.powerOn() == kOk);
    CHECK(x.b->firmware.load() == kOk);
    CHECK(x.b->firmware.unload() == kOk);
    CHECK(x.b->off() == kOk);
  }
  quiet(*x.m, "V2");
  Model &m = *x.m;
  CHECK(m.allOff() && !m.fw.authed && x.b->votes.requests == 12);
  // Per cycle: init, mem_setup, auth, MP_VIDEO_VAR under one hold of the secure-call lock; the shutdown a call of its own.
  CHECK(m.calls.size() == 15);
  for (unsigned c = 0; c < 3; ++c) {
    const auto *k = &m.calls[5 * c];
    CHECK(k[0].first == "init" && k[1].first == "memsetup" && k[2].first == "auth" && k[3].first == "mpvideovar" && k[4].first == "shutdown");
    CHECK(k[0].second == 1 && k[1].second == 1 && k[2].second == 1 && k[3].second == 1 && k[4].second == 0);
  }
  CHECK(m.maxDepth == 1 && m.count("scm take") == 3 && m.count("scm give") == 3);
  CHECK(m.last("scm shutdown") < m.last("gdsc mvs0 off"));   // PAS shutdown while the core is powered
  CHECK(m.releases == 3 && m.metaFrees == 3);
  CHECK(m.logged("the pinned vpu35_4v.mbn"));
  CHECK(m.logged("3 loadable, hash at 4, relocatable, span 0x101000 at 0xf500000"));
  CHECK(!m.logged("V3 ") && m.dmaAllocs == 0 && m.fw.boots == 0);
}

static void testCpuLpiTimeoutCleanup()
{
  Run x;
  x.m->f.cpuLpiStuck = true;
  for (unsigned i = 0; i < 3; ++i) CHECK(x.powerCycle() == kOk);
  quiet(*x.m, "V2 CPU NoC timeout cleanup");
  CHECK(x.m->count("lpi cpu") == 3);
  CHECK((x.m->R(kIris + kCpuNocLpiCtl) & kLpiReq) == 0);
  CHECK(x.m->logged("CPU NoC LPI: request withdrawn after timeout (cycle-safe)"));
  unsigned readbacks = 0;
  for (const auto &line : x.m->lines)
    readbacks += line == "power-off: CPU NoC request readback 00000000 after timeout (cycle-safe)";
  CHECK(readbacks == 3);
}

static void testFirmwareRefusals()
{
  {   // the pin: another file is refused before any secure call
    Run x;
    x.b->firmware.pinBytes = kFirmwareBytes;
    x.b->firmware.pinSha = kFirmwareSha256;
    CHECK(x.b->firmware.load() == kErrFwPin && x.b->fst.failedStep == kStepFwPin);
    CHECK(x.m->calls.empty() && x.m->allOff() && x.m->releases == 1);
    CHECK(x.m->logged("NOT the pinned file"));
    quiet(*x.m, "V2 pin");
  }
  {   // one byte changed: refused
    Run x;
    x.m->image[0x1100] ^= 1;
    CHECK(x.b->firmware.load() == kErrFwPin && x.m->calls.empty());
  }
  for (int kind = 0; kind < 3; ++kind) {   // images that do not parse or do not fit
    Run x;
    ImageSpec s;
    s.noHash = kind == 0;
    s.outside = kind == 1;
    s.notElf = kind == 2;
    x.m->image = makeImage(s);
    x.pin = pinOf(x.m->image);
    x.b->firmware.pinBytes = x.pin.bytes;
    x.b->firmware.pinSha = x.pin.sha;
    CHECK(x.b->firmware.load() == kErrFwImage && x.b->fst.failedStep == kStepFwParse && x.m->calls.empty() && x.m->allOff());
  }
  {
    Run x;
    x.m->f.noFile = true;
    CHECK(x.b->firmware.load() == kErrFwFile && x.b->fst.failedStep == kStepFwFile && x.m->calls.empty() && x.m->allOff());
    CHECK(x.m->logged("PianoVideo/vpu35_4v.mbn not loaded") && x.m->logged("stage the owner's copy"));
  }
  {   // minor HyperOS OTA vpu35_4v.mbn repinned in KC via PianoFw1: accepted and PAS-authenticated, while 1-byte corruption is refused
    Run x;
    x.m->image.resize(0x2500, 0x5a);   // new minor-OTA byte length and SHA-256 not in os3.0.303 or os4.0.5
    const Pin ota = pinOf(x.m->image);
    x.b->firmware.pinBytes = kFirmwareBytes;
    x.b->firmware.pinSha = kFirmwareSha256;
    CHECK(x.b->firmware.load() == kErrFwPin && x.m->calls.empty());
    PianoFirmwarePin repinned = {PIANO_FW_PIN_MAGIC_INIT, "PianoVideo/vpu35_4v.mbn", uint32_t(ota.bytes), 0, {}};
    std::memcpy(repinned.sha256, ota.sha, 32);
    const volatile PianoFirmwarePin *vp = &repinned;
    x.b->firmware.bindRuntimePin(&vp->size, vp->sha256);
    CHECK(x.powerOn() == kOk);
    CHECK(x.b->firmware.load() == kOk);
    CHECK(x.b->firmware.unload() == kOk);
    CHECK(x.b->off() == kOk);
    quiet(*x.m, "V2 repinned minor-OTA");
    x.m->calls.clear();
    x.m->image[0x1100] ^= 1;
    CHECK(x.b->firmware.load() == kErrFwPin && x.b->fst.failedStep == kStepFwPin && x.m->calls.empty());
  }
}

static void testFirmwareScmFailures()
{
  struct Case {
    const char *call;
    int step;
    bool shutdown;
  } cases[] = {{"init", kStepPasInit, false},   {"memsetup", kStepPasMemSetup, true}, {"auth", kStepPasAuth, true},
               {"mpvideovar", kStepMpVideoVar, true}, {"shutdown", kStepPasShutdown, false}};
  for (const Case &c : cases) {
    Run x;
    x.m->f.scmFail = c.call;
    CHECK(x.powerOn() == kOk);
    const bool unloading = c.step == kStepPasShutdown;
    if (unloading) CHECK(x.b->firmware.load() == kOk);
    const int rc = unloading ? x.b->firmware.unload() : x.b->firmware.load();
    CHECK(rc == kErrScm);
    if (!unloading) CHECK(x.b->fst.failedStep == c.step);
    CHECK(x.b->off() == kOk);
    CHECK(x.m->allOff() && x.m->depth == 0);
    const unsigned shutdowns = x.m->count("scm shutdown");
    CHECK(std::strcmp(c.call, "shutdown") == 0 ? shutdowns == 1 : shutdowns == (c.shutdown ? 1u : 0u));
    if (c.shutdown) CHECK(x.m->calls.back().first == "shutdown" && x.m->calls.back().second == 1);   // inside the same hold
    quiet(*x.m, c.call);
  }
}

// ======================================================================================================================== V3
static void released(Model &m, const vsmmu::Plan &p)
{
  auto want = m.groupsFound;
  for (unsigned g : p.group) {
    CHECK(!(m.R(kSmmu + vsmmu::smrOffset(g)) & 0x80000000u));
    const uint32_t found = want[vsmmu::s2crOffset(g)];
    if (m.R(kSmmu + vsmmu::s2crOffset(g)) != found)
      want[vsmmu::s2crOffset(g)] = vsmmu::s2crRestorable(found, p.banks) ? found : m.f.faultIgnored ? p.bank : vsmmu::kS2crFault;
  }
  if (!vsmmu::cbarRestorable(p.cbarFound, p.idr0) || p.cba2rFound != 1) {
    want[vsmmu::cbarOffset(p.bank)] = vsmmu::kCbarStage1;
    want[vsmmu::cba2rOffset(p.bank)] = 1;
  }
  CHECK(m.snapshotSmmu() == want);
}

static void testNativeStartup()
{
  Run x;
  const int rc = x.go();
  if (rc) std::printf("  V3: %s at %d\n", errorName(rc), x.b->rep.failedStep);
  CHECK(rc == kOk);
  quiet(*x.m, "V3");
  Model &m = *x.m;
  // The plan: the two highest free groups, the first bank below the top that nobody uses and that does not translate.
  CHECK(x.b->plan.group[0] == 99 && x.b->plan.group[1] == 98 && x.b->plan.bank == 80 && x.b->plan.pasize == 2);
  // The handshake: INIT with the seven UBWC properties of SM8750, IMAGE_VERSION, the version string (NULs as spaces).
  CHECK(m.fw.inits == 1 && m.fw.versions == 1 && m.fw.ifpcs == 1 && m.fw.pcPreps == 0);
  const uint32_t ubwc[7] = {8, 32, 16, 0, 1, 1, 1};
  CHECK(std::memcmp(m.fw.ubwc, ubwc, sizeof ubwc) == 0);
  CHECK(x.b->rep.version && std::strcmp(x.b->rep.versionText, "video-firmware.vpu35.model     x") == 0);   // 5 NULs, trailing ones cut
  CHECK(m.logged("hfi: firmware version: video-firmware.vpu35.model     x"));
  for (size_t i = 0; i < m.fw.headerIds.size(); ++i) CHECK(m.fw.headerIds[i] == i);
  for (size_t i = 0; i < m.fw.packetIds.size(); ++i) CHECK(m.fw.packetIds[i] == i);
  CHECK(m.fw.boots == 1 && x.b->firstHfi);
  CHECK(x.b->teardown(&x.mem) == kOk);
  CHECK(m.count("scm remote0") == 0 && m.count("scm remote1") == 0 && m.count("scm init") == 1 && m.count("scm shutdown") == 1);
  CHECK(x.b->rep.fsr == 0 && x.b->rep.debugLines >= 1);
  // Unloaded: PAS shut down, everything off, the SMMU exactly as found, the memory freed.
  CHECK(m.allOff() && !m.fw.authed && m.dmaFrees == 1 && m.dmaAllocs == 1);
  released(m, x.b->plan);
  CHECK(m.count("smr valid 6464") == 1 && m.count("smr valid 6471") == 1);
  CHECK(m.logged("V3 memory: walk 1024/1024 ok"));
  CHECK(m.logged("V3 first-HFI PASS: INIT success version received cmd-consumed 113 doorbells 3"));
  CHECK(x.b->txEvents == x.b->doorbells && x.b->teardownRc == kOk);
  CHECK(m.first("gdsc mvs0 on") < m.first("smmu bank-on"));
  CHECK(m.last("scm shutdown") < m.first("smmu route-off"));
  CHECK(m.last("smmu global-sync") < m.last("mm1 off") && m.last("mm1 off") < m.first("dma free"));
  CHECK(m.logged("verify SCTLR want 00001027 got 00000027 mask 00000027 mismatch 00000000 PASS"));
  CHECK(m.logged("TBI 60 tolerated 60") && m.logged("FSR raw 00000400 fault-bits 00000000 format 2 valid 0"));
}

static void testNativeEvidenceFailures()
{
  // Do not turn INIT-only into "CPU never started", or discard the partial evidence on a version timeout.
  {
    Run x;
    x.m->f.fwNoVersion = true;
    CHECK(x.go() == kErrHfiTimeout);
    CHECK(x.m->logged("V3 INIT success elapsed") && x.m->logged("init 1 init-failed 0 version 0"));
    CHECK(x.m->logged("V3 version error -20 stage 48 received 0"));
    CHECK(x.m->logged("V9c quarantine reason") && x.b->dmaHeld && x.m->dmaFrees == 0);
    CHECK(!x.b->firstHfi);
  }
  // A failed final shutdown or TLB sync must not produce an unloaded/ok verdict.
  for (unsigned kind = 0; kind < 3; ++kind) {
    Run x;
    uint32_t dbBytes = 0;
    const uint8_t *db = x.m->cmdDb(&dbBytes);
    x.b->res = rpmh::resources(db, dbBytes);
    CHECK(x.b->smmuSetup() == kOk && x.b->on() == kOk && x.b->smmuApply() == kOk && x.b->firmware.load() == kOk);
    if (kind == 0) x.m->f.scmFail = "shutdown";
    if (kind == 1) x.m->f.tlbStuck = true;
    if (kind == 2) x.m->R(kIris + kWrapperIntrStatus) = 8;
    CHECK(x.b->teardown() == (kind == 0 ? kErrScm : kind == 1 ? kErrSmmu : kErrWatchdog));
    CHECK(x.m->dmaFrees == 0 && x.b->dmaHeld && !x.m->allOff());
    quiet(*x.m, "V3 teardown evidence");
  }
  // An intervening group or bank owner is refused before apply's first MMIO write.
  for (unsigned kind = 0; kind < 4; ++kind) {
    Run x;
    const vsmmu::Plan p = vsmmu::plan([&](uint32_t off) { return x.m->rd(kSmmu + off); });
    CHECK(!p.error);
    if (kind == 0) x.m->R(kSmmu + vsmmu::smrOffset(p.group[0])) = 0x80000abc;
    if (kind == 1) x.m->R(kSmmu + p.cb() + vsmmu::kSctlr) = 1;
    if (kind >= 2) {
      x.m->R(kSmmu + vsmmu::smrOffset(50)) = kind == 2 ? 0x80000abc : 0x80001940;
      x.m->R(kSmmu + vsmmu::s2crOffset(50)) = p.bank;
    }
    const auto before = x.m->snapshotSmmu();
    vsmmu::Routed done;
    CHECK(vsmmu::apply(p, 0x880000000ull, x.b->ops, done) != nullptr);
    CHECK(!done.bank && !done.group[0] && !done.group[1] && x.m->writes == 0);
    CHECK(x.m->snapshotSmmu() == before);
  }
}

static void testNativePlatformLifecycle()
{
  // An ignored FAULT write is acceptable only with both SMRs invalid, M clear, and completed TLB maintenance.
  {
    Run x;
    x.m->f.faultIgnored = true;
    CHECK(x.go() == kOk && x.b->teardown(&x.mem) == kOk);
    released(*x.m, x.b->plan);
    quiet(*x.m, "FAULT emulation");
  }
  // Real S1 mismatches still reject before PAS and retain the core's DMA.
  for (unsigned i = 0; i < 2; ++i) {
    Run x;
    x.m->f.s1BadTcr = i == 0;
    x.m->f.s1BadSctlr = i == 1;
    CHECK(x.go() == kErrSmmu && x.b->rep.failedStep == kStepSmmuRoute);
    CHECK(x.m->count("scm init") == 0 && x.m->dmaFrees == 0 && x.b->dmaHeld);
    quiet(*x.m, "required S1 fields");
  }
  // Independently used ASID in TTBR0 OR TTBR1 refuses the transaction without touching that owner.
  for (unsigned off : {vsmmu::kTtbr0Hi, vsmmu::kTtbr1Hi}) {
    Run x;
    x.m->R(kSmmu + (128 + 2) * 4096 + off) = 80u << 16;
    CHECK(x.go() == kErrSmmu && !x.b->routed.bank && x.m->count("scm init") == 0);
    CHECK(x.m->R(kSmmu + (128 + 2) * 4096 + off) == 80u << 16 && x.m->dmaFrees == 0);
    quiet(*x.m, "ASID collision");
  }
}

static void testNativeStartupFailures()
{
  struct Case {
    const char *name;
    void (*set)(Faults &);
    int error, step;
  } cases[] = {
      {"existing entry", [](Faults &f) { f.smmuExisting = true; }, kErrSmmu, kStepSmmuPlan},
      {"no bank", [](Faults &f) { f.smmuNoBank = true; }, kErrSmmu, kStepSmmuPlan},
      {"no memory", [](Faults &f) { f.dmaFail = true; }, kErrNoMemory, kStepSmmuTables},
      {"TLB sync stuck", [](Faults &f) { f.tlbStuck = true; }, kErrSmmu, kStepSmmuRoute},
      {"no boot", [](Faults &f) { f.fwNoBoot = true; }, kErrBoot, kStepCtrlStatus},
      {"UC region refused", [](Faults &f) { f.fwBadUc = true; }, kErrBoot, kStepCtrlStatus},
      {"no reply", [](Faults &f) { f.fwNoReply = true; }, kErrHfiTimeout, kStepHfiWait},
      {"INIT failed", [](Faults &f) { f.fwInitFail = true; }, kErrHfi, kStepHfiWait},
      {"system error", [](Faults &f) { f.fwSysError = true; }, kErrSysError, kStepHfiWait},
      {"no version", [](Faults &f) { f.fwNoVersion = true; }, kErrHfiTimeout, kStepHfiWait},
      {"auth", [](Faults &f) { f.scmFail = "auth"; }, kErrScm, kStepPasAuth},
  };
  for (const Case &c : cases) {
    Run x;
    c.set(x.m->f);
    if (x.m->f.smmuExisting) {
      x.m->R(kSmmu + vsmmu::smrOffset(5)) = 0x80001940;
      x.m->groupsFound = x.m->snapshotSmmu();
    }
    if (x.m->f.smmuNoBank) {
      for (unsigned b = 0; b < 83; ++b) x.m->R(kSmmu + (128 + b) * 4096) = 1;
      x.m->groupsFound = x.m->snapshotSmmu();
    }
    const unsigned writesBefore = x.m->writes;
    const int rc = x.go();
    if (rc != c.error || x.b->rep.failedStep != c.step)
      std::printf("  case %s: rc %d (%s) step %d\n", c.name, rc, errorName(rc), x.b->rep.failedStep);
    CHECK(rc == c.error && x.b->rep.failedStep == c.step);
    Model &m = *x.m;
    CHECK(m.dmaFrees == 0 && x.b->coreFault == (m.f.dmaFail ? kOk : c.error));
    CHECK(x.b->dmaHeld == (c.step != kStepSmmuPlan && !m.f.dmaFail));
    if (c.step == kStepSmmuPlan) CHECK(m.writes == writesBefore);
    if (c.step < kStepCtrlStatus) CHECK(m.count("scm init") == 0 || c.step == kStepPasAuth);
    if (!m.f.tlbStuck) quiet(m, c.name);
  }
}

static void testDecodeArenaTeardown()
{
  // The session peer is tested separately; here an unresponsive peer reaches real V3 teardown with the expanded scatter arena.
  for (unsigned kind=0; kind<3; ++kind) {
    Run x;
    uint32_t bytes=0;
    const uint8_t *db=x.m->cmdDb(&bytes);
    x.b->res = rpmh::resources(db, bytes);
    CHECK(x.b->prepareSession(x.mem) && x.b->smmuSetup(&x.mem)==0 && x.b->on()==0 && x.b->smmuApply()==0 && x.b->firmware.load()==0 && x.b->bootCore()==0);
    CHECK(x.b->tables.pageCount == vsmmu::kMaxSessionTablePages && x.mem.arena.arena);
    for (unsigned i=0;i<x.mem.arena.arenaBytes/4096;++i) if (x.mem.layout.mapped(i)) {
      uint64_t pa=0;
      CHECK(x.m->translate(kStreamFirst,session::kArenaBase+4096*i,&pa) && pa==x.mem.arena.arenaPages[i]);
      CHECK(x.m->translate(kStreamSecond,session::kArenaBase+4096*i,&pa) && pa==x.mem.arena.arenaPages[i]);
    }
    session::SelfTest<Bringup<Model>> test(*x.b,x.mem.layout);
    test.backing = &x.mem.arena;   // the transaction reads its session's arena
    CHECK(test.nativeInput(session::kSessionId, session::kAccessUnit, sizeof session::kAccessUnit, session::kTimestamp));
    CHECK(test.run()==kErrHfiTimeout && test.r.stage==session::Finished && test.r.close!=0 && !test.r.closed);
    CHECK(x.b->dmaHeld && x.m->dmaFrees==0 && x.m->fw.authed);
    if (kind==1) x.m->f.scmFail="shutdown";
    if (kind==2) x.m->f.tlbStuck=true;
    const int rc=x.b->teardown(&x.mem);
    CHECK(rc==(kind==1?kErrScm:kind==2?kErrSmmu:0));
    CHECK(x.b->dmaHeld==(kind!=0) && x.m->dmaFrees==(kind==0?1u:0u));
    if (!kind) CHECK(x.m->allOff() && !x.m->fw.authed && x.m->last("scm shutdown")<x.m->first("smmu route-off"));
    quiet(*x.m,"V4 unresponsive session teardown");
  }
}

static void testV5DemandLifetime()
{
  for (unsigned kind = 0; kind < 4; ++kind) {
    Run x;
    CHECK(x.go() == kOk && x.b->firstHfi && x.b->rep.version);
    CHECK(x.b->dmaHeld && x.b->dma.session && x.b->pst.on && x.m->fw.authed);
    CHECK(x.b->tables.pageCount == vsmmu::kMaxSessionTablePages);
    CHECK(x.m->fw.session == 0 && x.m->fw.pcPreps == 0);
    CHECK(!x.mem.layout.find(enc::BufArp, 0) && !x.m->logged("E1 "));
    if (kind == 1) x.m->f.scmFail = "shutdown";
    if (kind == 2) x.m->f.tlbStuck = true;
    if (kind == 3) x.m->f.releaseSmrStuck = true;
    const int rc = x.b->teardown();
    CHECK(rc == (kind == 1 ? kErrScm : kind ? kErrSmmu : kOk));
    CHECK(x.b->dmaHeld == (kind != 0) && x.m->dmaFrees == (kind ? 0u : 1u));
    if (!kind) CHECK(x.m->allOff() && !x.m->fw.authed);
    quiet(*x.m, "V5 demand owner teardown");
  }
}

static void testNativeQuarantine()
{
  // Real Bringup against the existing register/PAS/DMA model: quarantine must
  // precede every cleanup MMIO, PAS shutdown, domain detach and physical off.
  for (unsigned kind=0;kind<4;++kind) {
    Run x;
    x.mem.arena.mixed = kind == 2;
    CHECK(x.go()==kOk && x.b->dmaHeld && x.b->pst.on && x.m->fw.authed);
    session::Buffer *arp = nullptr;
    enc::Geometry geometry;
    if (kind == 0) {
      CHECK(x.b->retireArena(x.mem) == kOk);
      x.mem.encoding = &geometry;
      CHECK(geometry.configure(640, 480) && x.b->prepareResidentSession(x.mem) == kOk);
      arp = x.mem.layout.find(enc::BufArp, 0);
      CHECK(arp);
      if (arp) arp->queued = true;   // emulate an E1 CLOSE timeout with ARP outstanding
      x.b->quarantineReason = kErrHfiTimeout;
    }
    if(kind==1)x.b->watchdogSeen=8;
    if(kind==2) {
      // Adopted region0 pages under the video bank: the first two arena pages are below 4 GiB, the third in the window.
      uint64_t pa = 0;
      CHECK(x.m->translate(kStreamFirst, session::kArenaBase, &pa) && pa == testram::kRegion0Page);
      CHECK(x.m->translate(kStreamSecond, session::kArenaBase + 4096, &pa) && pa == testram::kRegion0Page + 4096);
      CHECK(x.m->translate(kStreamFirst, session::kArenaBase + 8192, &pa) && pa == x.mem.arena.arenaPages[2] && pa > 0x880000000ull);
      const auto &buf = *x.mem.layout.find(session::Bitstream, 0);
      CHECK(!x.m->translate(kStreamFirst, buf.iova() + buf.capacity, &pa));
      CHECK(x.b->checkFault() == kErrFault);
    }
    if(kind==3)x.m->R(kIris+kWrapperIntrStatus)=8;
    const unsigned reads=x.b->ops.reads,writes=x.b->log.writes,frees=x.m->dmaFrees;
    const auto calls=x.m->calls;
    const int want=kind==0?kErrHfiTimeout:(kind==1||kind==3)?kErrWatchdog:kErrFault;
    CHECK(x.b->teardown(&x.mem)==want && x.b->quarantineReason==want);
    CHECK(x.b->ops.reads==reads+(kind==3?1u:0u) && x.b->log.writes==writes && x.m->calls==calls);
    CHECK(x.b->dmaHeld && x.b->pst.on && x.m->fw.authed && x.m->dmaFrees==frees);
    if (arp)
      CHECK(arp->queued && vsmmu::walk(x.b->tables, arp->iova()) == x.mem.arena.arenaPages[arp->off / 4096]);
    CHECK(x.b->teardown(&x.mem)==want && x.b->ops.reads==reads+(kind==3?1u:0u) && x.b->log.writes==writes);
    CHECK(x.m->logged("no-cleanup-MMIO 1 reboot-required 1"));
    if (kind == 2) {
      CHECK(x.mem.arena.arena && x.mem.arena.arenaPages && x.b->dma.tables && x.mem.arena.arenaBytes == x.mem.layout.arenaBytes());
      CHECK(x.m->logged("session arena quarantined:"));
    }
    quiet(*x.m,"native failure quarantine");
  }

  // Cold bring-up errors use v3fail before teardown. A latched SMMU fault
  // must not trigger a second diagnostic read of Iris or its bank.
  Run fault;
  CHECK(fault.go()==kOk && fault.b->dmaHeld);
  fault.b->rep.fsr=2;
  const unsigned reads=fault.b->ops.reads,writes=fault.b->log.writes;
  CHECK(fault.b->v3fail(kStepSmmuRoute,kErrFault,&fault.mem)==kErrFault && fault.b->dmaHeld);
  CHECK(fault.b->ops.reads==reads && fault.b->log.writes==writes && fault.m->dmaFrees==0);

  Run watchdog;
  watchdog.m->R(kIris+kWrapperIntrStatus)=8;
  CHECK(watchdog.go()==kErrWatchdog && watchdog.b->dmaHeld);
  CHECK(!watchdog.b->routed.bank && !watchdog.m->fw.authed && watchdog.m->dmaFrees==0);
}

// ------------------------------------------------------------------------------------- the controlled stop and the restart
static bool quiesced(int) { return true; }
// One session's arena on a resident core, and its own first page as each stream sees it.
static bool reaches(Run &x, const SessionMemory &s, uint16_t sid = kStreamFirst)
{
  uint64_t pa = 0;
  return x.m->translate(sid, s.layout.base, &pa) && pa == s.arena.arenaPages[0];
}
static void heldFor(Run &x, SessionMemory &s, CoreStep step, const char *what)
{
  auto &b = *x.b;
  CHECK(b.life.state == CoreState::Quarantined && b.life.generation == 1 && b.life.holdStep == step && b.life.holds == 1);
  CHECK(b.quarantineReason && b.coreFault && b.dmaHeld && s.arena && !x.m->dmaFrees && !x.m->arenaFrees);
  CHECK(b.retireArena(s) == kErrSmmu && b.releaseStopped(s) == kErrSmmu && s.arena);   // no way round the hold
  CHECK(x.m->logged("no-cleanup-MMIO 1 reboot-required 1"));
  // Nothing clears it, whatever answers later: neither a second stop nor a start touches the hardware again.
  x.m->f = Faults{};
  const unsigned reads = x.m->reads, writes = x.m->writes;
  const auto calls = x.m->calls;
  SessionMemory next;
  CHECK(b.controlledStop(kErrHfiTimeout, quiesced) != kOk && b.run(kMmcxDisplayFloor, next) != kOk && b.sessionRefused && !next.arena);
  CHECK(b.teardown(&s) != kOk);
  CHECK(x.m->reads == reads && x.m->writes == writes && x.m->calls == calls && x.m->fw.boots == 1);
  CHECK(b.life.state == CoreState::Quarantined && b.quarantineReason);
  quiet(*x.m, what);
}

// Whatever made the core fail, the controlled stop turns it off, and the next run() starts it from cold with a session of before
// still holding its arena. The six kinds are testRestart's of yzddmr6/onepluspad-2pro-macos 0d74c15e (BSD-2-Clause-Patent,
// Copyright (c) 2026 yzddmr6 and contributors; ../UPSTREAM). Here a refused PAS shutdown is not retried: that core stays held.
// The system sleep's collapse: testResidentSleepResume of yzddmr6/onepluspad-2pro-macos 0be515d5 (BSD-2-Clause-Patent,
// Copyright (c) 2026 yzddmr6 and contributors; ../UPSTREAM), over Piano's sessions.
static void testResidentSleepResume()
{
  for (unsigned banks = 0; banks < 2; ++banks) {
    Run x;
    x.m->pixelTableAvailable = banks;
    CHECK(x.go() == kOk && x.b->firstHfi && !x.b->residentCollapsed);
    auto &b = *x.b;
    const unsigned remote0 = x.m->count("scm remote0"), remote1 = x.m->count("scm remote1"), auths = x.m->count("scm auth");
    CHECK(b.suspendResident() == kOk && b.residentCollapsed && !b.pst.on && b.pst.offVerified);
    CHECK(b.rep.collapses == 1 && x.m->allOff() && x.m->fw.authed && x.m->fw.pcPreps == 1);
    CHECK(x.m->count("scm remote0") == remote0 + 1);
    const unsigned reads = x.m->reads, writes = x.m->writes;
    CHECK(b.suspendResident() == kOk && b.rep.collapses == 1 && x.m->reads == reads && x.m->writes == writes);
    // The next prepare brings the core back, with no PAS and no new firmware, and the first session still reaches its pages.
    SessionMemory second;
    CHECK(b.prepareResidentSession(second) == kOk && !b.residentCollapsed && b.pst.on && second.arena);
    CHECK(reaches(x, x.mem) && reaches(x, second));
    CHECK(x.m->count("scm remote1") == remote1 + 1 && x.m->count("scm auth") == auths && b.life.generation == 1);
    // And again with both open.
    CHECK(b.suspendResident() == kOk && b.resumeResident() == kOk && b.pst.on && b.rep.collapses == 2 && b.arenasLive() == 2);
    quiet(*x.m, "resident sleep and resume");
  }
  {
    Run x;
    CHECK(x.go() == kOk);
    x.m->fw.wfi = x.m->fw.idle = x.m->fw.pcReady = false;
    CHECK(x.b->suspendResident() == kErrPc && !x.b->residentCollapsed && x.b->pst.on && !x.b->quarantineReason);
    CHECK(!x.m->count("scm remote0") && !x.b->rep.collapses);
    quiet(*x.m, "resident sleep, firmware busy");
  }
  {   // the core does not come back: its failure, and the controlled stop still turns it off
    Run x;
    CHECK(x.go() == kOk && x.b->suspendResident() == kOk);
    x.m->f.scmFail = "remote1";
    CHECK(x.b->resumeResident() == kErrScm && x.b->residentCollapsed && x.b->coreFault == kErrScm);
    x.m->f = Faults{};
    CHECK(x.b->controlledStop(kErrScm, quiesced) == kOk && x.m->allOff() && !x.b->residentCollapsed && !x.b->firstHfi);
    quiet(*x.m, "resident resume refused");
  }
}

static void testRestart()
{
  for (unsigned kind = 0; kind < 6; ++kind) {
    Run x;
    x.m->pixelTableAvailable = kind & 1;   // both routes in one bank, and in two
    CHECK(x.go() == kOk && x.b->life.state == CoreState::Active && x.b->life.starts == 1);
    auto &b = *x.b;
    SessionMemory &before = x.mem, second, after;
    CHECK(b.prepareResidentSession(second) == kOk && reaches(x, before) && reaches(x, second));
    if (kind == 0) b.quarantine(kErrHfiTimeout);
    if (kind == 1) b.watchdogSeen = 8;
    if (kind == 2) b.rep.fsr = 2;
    if (kind == 3) x.m->R(kIris + kWrapperIntrStatus) = 8;
    if (kind == 4) x.m->f.scmFail = "shutdown";
    if (kind == 5) {   // a collapsed core: its firmware suspended, its power read off by this driver
      x.m->fw.pcReady = true;
      CHECK(!x.m->scmRemoteState(0) && b.off() == kOk && b.pst.offVerified && x.m->fw.authed);
    }
    const int cause = kind == 0 ? kErrHfiTimeout : kind == 2 ? kErrFault : kind == 5 ? kErrSmmu : kErrWatchdog;
    const auto plan = b.plan;
    bool asked = false;
    const int rc = b.controlledStop(cause, [&](int why) {
      asked = why == cause && b.life.state == CoreState::Draining && b.quarantineReason && b.coreFault && x.m->fw.authed;
      return true;
    });
    CHECK(asked && b.life.firstCause == cause && b.life.lastCause == cause && b.life.failures == 1);
    if (kind == 4) {   // it may still write to its memory
      CHECK(rc == kErrScm && b.life.pasRc == kErrScm && b.life.pixelRc == 1 && x.m->fw.authed && b.routed.bank && b.pst.on);
      CHECK(reaches(x, before) && reaches(x, second));
      heldFor(x, before, CoreStep::Pas, "restart: PAS shutdown refused");
      CHECK(second.arena && b.arenasLive() == 2);
      continue;
    }
    CHECK(rc == kOk && x.m->allOff() && !x.m->fw.authed && x.m->count("scm shutdown") == 1);
    if (kind == 5) CHECK(x.m->count("scm remote1") == 1 && x.m->last("scm remote1") < x.m->first("scm shutdown"));
    CHECK(!b.life.pasRc && !b.life.pixelRc && !b.life.primaryRc && !b.life.offRc);
    CHECK(x.m->last("scm shutdown") < x.m->first("smmu route-off") && x.m->last("smmu global-sync") < x.m->last("mm1 off"));
    if (!x.m->pixelTableAvailable) released(*x.m, plan);
    CHECK(b.life.state == CoreState::SafelyOff && b.life.generation == 2 && b.life.stops == 1);
    CHECK(!b.quarantineReason && !b.coreFault && !b.watchdogSeen && !b.rep.fsr && !b.firstHfi && !b.arenasLive());
    CHECK(!b.arenaIova.usedMib(false) && !b.arenaIova.usedMib(true) && !b.arenaIova.pixelUsedMib());
    // The old sessions' pages are still theirs and nothing reaches them.
    CHECK(before.arena && second.arena && !x.m->arenaFrees && !reaches(x, before) && !reaches(x, second));
    CHECK(b.retireArena(before) == kErrSmmu && before.arena);   // not the way out for an old session
    CHECK(b.releaseStopped(second) == kOk && !second.arena && x.m->arenaFrees == 1);
    CHECK(b.releaseStopped(second) == kOk && x.m->arenaFrees == 1);   // once

    CHECK(b.run(kMmcxDisplayFloor, after) == kOk && b.life.state == CoreState::Active && b.life.restarts == 1);
    CHECK(x.m->fw.boots == 2 && x.m->fw.authed && b.life.serves(after.generation) && !b.life.serves(before.generation));
    // The new session took the old one's IOVA. The late close of the old one frees its own pages and leaves the new mapping.
    CHECK(after.layout.base == before.layout.base && reaches(x, after) && !reaches(x, before));
    const auto table = std::vector<uint64_t>(b.tables.cpu, b.tables.cpu + b.tables.pageCount * 512);
    CHECK(b.retireArena(before) == kErrSmmu && b.releaseStopped(before) == kOk && !before.arena && x.m->arenaFrees == 2);
    CHECK(table == std::vector<uint64_t>(b.tables.cpu, b.tables.cpu + b.tables.pageCount * 512) && reaches(x, after));
    CHECK(b.arenasLive() == 1 && b.checkFault() == kOk);
    b.life.output();
    b.life.output();
    CHECK(b.life.restartOutputs == 1 && b.retireArena(after) == kOk && !b.arenasLive());
    quiet(*x.m, "restart after a failure");
  }
}

// Each thing a stop has to prove, made to fail alone. Everything the core could still reach stays held for the boot.
static void testStopNotProven()
{
  enum { Interrupt, PixelRoute, PrimaryRoute, PixelSync, PrimarySync, Gdsc, Votes, Unpowered, UnprovenOff, Kinds };
  for (unsigned kind = 0; kind < Kinds; ++kind) {
    Run x;
    x.m->pixelTableAvailable = true;
    CHECK(x.go() == kOk && x.b->pixelRouted.bank);
    auto &b = *x.b;
    auto &f = x.m->f;
    if (kind == PixelRoute) f.smrStuckGroup = b.pixelPlan.group[1];
    if (kind == PrimaryRoute) f.smrStuckGroup = b.plan.group[0];
    if (kind == PixelSync) f.tlbStuckBank = b.pixelPlan.bank;
    if (kind == PrimarySync) f.tlbStuckBank = b.plan.bank;
    if (kind == Gdsc) f.gdscStaysOn = true;
    if (kind == Votes) f.rpmhNoComplete = true;
    if (kind == Unpowered) b.pst.on = false;   // off, but not by a power-off that this driver proved
    if (kind == UnprovenOff) b.pst.on = b.pst.railsUp = b.pst.busOn = false;   // every word says off, only the read is missing
    CHECK(!b.pst.offVerified);
    const unsigned stateReads = x.m->reads;
    const int rc = b.controlledStop(kErrWatchdog, [&](int) { return kind != Interrupt; });
    CHECK(rc != kOk);
    const auto &l = b.life;
    if (kind == Interrupt || kind >= Unpowered) {
      CHECK(l.pasRc == 1 && x.m->reads == stateReads && !x.m->count("scm shutdown") && reaches(x, x.mem));
      heldFor(x, x.mem, kind == Interrupt ? CoreStep::Interrupt : CoreStep::Resume, "stop: before the core is touched");
    } else if (kind <= PrimarySync) {
      const bool pixel = kind == PixelRoute || kind == PixelSync;
      // The other route was tried and is gone; this one is named, and the power and the bus it needs stay on.
      CHECK(!l.pasRc && l.pixelRc == (pixel ? kErrSmmu : kOk) && l.primaryRc == (pixel ? kOk : kErrSmmu) && l.offRc == 1);
      CHECK((pixel ? !b.routed.bank && b.pixelRouted.bank : b.routed.bank && !b.pixelRouted.bank));
      CHECK(b.pst.on && b.domainPowerReady() && x.m->mm1 == kBcmMm1On && !x.m->count("mm1 off"));
      heldFor(x, x.mem, CoreStep::Detach, "stop: one route not detached");
    } else {
      CHECK(!l.pasRc && !l.pixelRc && !l.primaryRc && l.offRc && !b.pst.offVerified);
      heldFor(x, x.mem, CoreStep::PowerOff, "stop: power not verified off");
    }
  }
  // A dead firmware leaves the CPU NoC handshake unanswered. That is reported; the collapsed GDSCs decide.
  Run x;
  CHECK(x.go() == kOk);
  x.m->f.cpuLpiStuck = true;
  CHECK(x.b->controlledStop(kErrHfiTimeout, quiesced) == kOk && x.b->life.offWarnings == 1 && x.m->allOff());
  quiet(*x.m, "stop: NoC handshake unanswered");
}

// One start per demand, and no loop: a start that fails is final, and so is a restart that failed before it gave anything.
static void testRestartLimits()
{
  {   // the cold start after a stop fails
    Run x;
    CHECK(x.go() == kOk && x.b->controlledStop(kErrHfiTimeout, quiesced) == kOk);
    x.m->f.fwNoReply = true;
    SessionMemory next;
    CHECK(x.b->run(kMmcxDisplayFloor, next) == kErrHfiTimeout && x.b->life.state == CoreState::Quarantined);
    CHECK(x.b->life.holdStep == CoreStep::ColdStart && x.b->life.failures == 2 && x.b->life.starts == 1 && x.b->life.restarts == 0);
    CHECK(x.b->quarantineReason && x.b->dmaHeld && next.arena && x.b->releaseStopped(x.mem) == kOk && !x.mem.arena);
    x.m->f = Faults{};
    const unsigned boots = x.m->fw.boots, writes = x.m->writes;
    SessionMemory third;
    CHECK(x.b->run(kMmcxDisplayFloor, third) != kOk && x.b->controlledStop(kErrHfiTimeout, quiesced) != kOk);
    CHECK(x.m->fw.boots == boots && x.m->writes == writes && next.arena && x.b->releaseStopped(next) == kErrSmmu);
    quiet(*x.m, "restart: the cold start fails");
  }
  {   // restarted, no output, failed again: stopped with proof, its memory given back, and not started a third time
    Run x;
    CHECK(x.go() == kOk && x.b->controlledStop(kErrWatchdog, quiesced) == kOk);
    SessionMemory next, third;
    CHECK(x.b->run(kMmcxDisplayFloor, next) == kOk && x.b->controlledStop(kErrHfiTimeout, quiesced) == kOk);
    CHECK(x.b->life.state == CoreState::Quarantined && x.b->life.holdStep == CoreStep::RestartLimit && x.b->life.stops == 2);
    CHECK(x.b->quarantineReason && !x.b->dmaHeld && x.m->dmaFrees == 1 && x.m->allOff() && !x.m->fw.authed);
    CHECK(x.b->life.firstCause == kErrWatchdog && x.b->life.lastCause == kErrHfiTimeout);
    CHECK(x.b->releaseStopped(x.mem) == kOk && x.b->releaseStopped(next) == kOk && x.m->arenaFrees == 2);
    CHECK(x.b->run(kMmcxDisplayFloor, third) != kOk && !third.arena && x.m->fw.boots == 2);
    quiet(*x.m, "restart: failed again without an output");
  }
  {   // ten failures, an output between each two: ten clean restarts, and nothing accumulates
    Run x;
    CHECK(x.go() == kOk);
    SessionMemory *live = &x.mem, spare;
    for (unsigned i = 1; i <= 10; ++i) {
      x.b->life.output();
      CHECK(x.b->controlledStop(i & 1 ? kErrWatchdog : kErrHfiTimeout, quiesced) == kOk && x.m->allOff());
      SessionMemory *next = live == &x.mem ? &spare : &x.mem;
      CHECK(x.b->run(kMmcxDisplayFloor, *next) == kOk && x.b->releaseStopped(*live) == kOk);
      CHECK(x.b->arenasLive() == 1 && x.m->arenas.size() == 1 && reaches(x, *next) && x.b->life.restarts == i);
      live = next;
    }
    CHECK(x.b->life.generation == 11 && x.m->fw.boots == 11 && x.m->dmaAllocs == 1 && !x.m->dmaFrees);
    CHECK(x.b->teardown(live) == kOk && x.m->allOff() && x.m->dmaFrees == 1 && x.m->arenas.empty());
    quiet(*x.m, "restart: ten cycles");
  }
  {   // a refused start is no start: the next demand has it still
    Run x;
    CHECK(x.go() == kOk && x.b->controlledStop(kErrWatchdog, quiesced) == kOk);
    SessionMemory next;
    x.m->arenaFailures = 2;
    CHECK(x.b->run(kMmcxDisplayFloor, next) == kErrNoMemory && x.b->sessionRefused && !next.arena && x.m->allOff());
    CHECK(x.b->life.state == CoreState::SafelyOff && !x.b->quarantineReason && !x.b->life.holds);
    CHECK(x.b->run(kMmcxDisplayFloor, next) == kOk && x.b->life.restarts == 1 && reaches(x, next));
    quiet(*x.m, "restart: memory refused first");
  }
  {   // the second bank is taken by another driver while the core is off: the tables follow the new plan
    Run x;
    x.m->pixelTableAvailable = true;
    CHECK(x.go() == kOk && x.b->pixelRouted.bank && x.b->controlledStop(kErrWatchdog, quiesced) == kOk);
    for (unsigned b = 0; b < 80; ++b) x.m->R(kSmmu + (128 + b) * 4096 + vsmmu::kSctlr) = 1;
    SessionMemory next;
    CHECK(x.b->run(kMmcxDisplayFloor, next) == kOk && !x.b->pixelRouted.bank && !x.b->dma.pixel.cpu && !next.layout.pixelBank);
    CHECK(x.m->dmaFrees == 1 && x.m->dmaAllocs == 2 && reaches(x, next) && reaches(x, next, kStreamSecond));
    quiet(*x.m, "restart: one bank fewer");
  }
}

static void testSessionArenaPressure()
{
  using stream::Owner;
  for (bool resident : {false, true}) {
    Run x;
    Owner lease;
    if (resident) {
      CHECK(x.go() == kOk);
      CHECK(x.b->retireArena(x.mem) == kOk && x.m->arenaFrees == 1 && x.b->dmaHeld);
    }
    uint32_t sid = 0;
    CHECK(lease.acquire(&sid) == 0);
    const unsigned writes = x.m->writes, reads = x.b->ops.reads, attempts = x.m->arenaAttempts;
    x.m->arenaFailures = 2;
    CHECK((resident ? x.b->prepareResidentSession(x.mem) : x.go()) == kErrNoMemory);
    CHECK(x.b->sessionRefused && !x.mem.arena.arena && !x.b->quarantineReason && x.b->dmaHeld == resident);
    CHECK(x.m->arenaAttempts == attempts + 2 && x.m->reclaims == 1);
    CHECK(x.m->reclaimWant == x.mem.layout.arenaBytes());   // the kernel's reclaim is asked for the arena's bytes
    CHECK(x.m->writes == writes && x.m->fw.session == 0);
    if (resident) CHECK(x.b->ops.reads == reads);
    CHECK(lease.closing(sid, false) == 0);
    lease.closed(false);
    CHECK(lease.phase == Owner::Idle);
    CHECK(lease.acquire(&sid) == 0);
    x.m->arenaFailures = 1;
    CHECK((resident ? x.b->prepareResidentSession(x.mem) : x.go()) == kOk);
    CHECK(x.m->arenaAttempts == attempts + 4 && x.m->reclaims == 2 && !x.b->sessionRefused && x.m->refusedIova == 0);
    const auto span = x.mem.arena.arenaBytes;
    const auto first = x.mem.layout.base;
    uint64_t pa = 0;
    CHECK(first == session::kArenaBase && x.m->translate(kStreamFirst, first, &pa) && pa == x.mem.arena.arenaPages[0]);
    CHECK(lease.closing(sid, false) == 0 && x.b->retireArena(x.mem) == kOk);
    lease.closed(false);
    CHECK(lease.phase == Owner::Idle && x.m->arenaFrees == (resident ? 2u : 1u));
    CHECK(!x.mem.arena.arena && !x.mem.arena.arenaPages && x.b->dmaHeld && x.b->firstHfi);
    for (uint32_t off = 0; off < span; off += 4096)
      CHECK(vsmmu::walk(x.b->tables, first + off) == 0);
    CHECK(x.m->translate(kStreamFirst, kIovaBase, &pa) && pa == x.b->dma.pages[0]);
    CHECK(lease.acquire(&sid) == 0 && x.b->prepareResidentSession(x.mem) == kOk && x.mem.layout.base == first);
    x.m->R(kSmmu + x.b->plan.cb() + vsmmu::kTlbStatus) = 1;
    x.m->f.tlbStuck = true;
    CHECK(x.b->retireArena(x.mem) == kErrSmmu && x.mem.arena.arena && x.mem.arena.arenaPages);
    CHECK(x.m->arenaFrees == (resident ? 2u : 1u));
  }
}

// The real Bringup over the register/DMA model with 4K Main10 sessions whose SPS asks for eight pictures (608 MiB arenas). With the whole table a third session
// takes LOW and a fifth is refused; when the larger contiguous allocation is refused, the core keeps today's 771 pages and HIGH
// alone: two sessions place exactly as today (the second across 0xC0000000) and the third is refused before any allocation or
// hardware write, with today's status. Either way nothing below 0x25A00000 or from 0xE0000000 translates.
static void testIovaRungFallback()
{
  session::Layout wide;
  wide.minDpb = 8;
  CHECK(wide.initHevc(3840, 2176, 10) && wide.arenaBytes() == 608u << 20);
  const uint32_t bytes = wide.arenaBytes(), pages = bytes / 4096;
  const uint32_t bases[4] = {session::kArenaBase, session::kArenaBase + bytes, kIovaLowBase, kIovaLowBase + bytes};
  for (bool refused : {false, true}) {
    Run x;
    x.m->f.rungTableRefused = refused;
    CHECK(x.go() == kOk && x.b->dmaHeld && x.b->firstHfi);
    const unsigned tablePages = refused ? vsmmu::kHighOnlyTablePages : vsmmu::kMaxSessionTablePages;
    CHECK(x.b->dma.tablePages == tablePages && x.b->tables.pageCount == tablePages && x.mem.layout.base == session::kArenaBase);
    CHECK(x.b->retireArena(x.mem) == kOk && x.b->dmaHeld && x.m->arenaFrees == 1);
    CHECK(x.b->tables.cpu[0] == (refused ? 0u : vsmmu::tableDesc(x.b->tables.pa + 4096ull * vsmmu::kL2Page[0])));
    x.mem.selection.hevc = true; x.mem.selection.avcWidth = 3840; x.mem.selection.avcHeight = 2176; x.mem.selection.bitdepth = 10; x.mem.selection.minDpb = 8;
    // Each session the way the native path runs them, one after the other: its base, its pages under both streams.
    const auto checkSession = [&](unsigned n) {
      uint64_t pa = 0;
      CHECK(x.mem.arena.arenaBytes == bytes && x.mem.arena.arena && !x.b->sessionRefused && x.mem.layout.base == bases[n]);
      for (unsigned i : {0u, 1u, pages / 2, pages - 2}) {
        if (!x.mem.layout.mapped(i)) { CHECK(!vsmmu::walk(x.b->tables, bases[n] + 4096 * i)); continue; }
        CHECK(vsmmu::walk(x.b->tables, bases[n] + 4096 * i) == x.mem.arena.arenaPages[i]);
        CHECK(x.m->translate(kStreamFirst, bases[n] + 4096 * i, &pa) && pa == x.mem.arena.arenaPages[i]);
        CHECK(x.m->translate(kStreamSecond, bases[n] + 4096 * i + 0x10, &pa) && pa == x.mem.arena.arenaPages[i] + 0x10);
      }
      CHECK(!vsmmu::walk(x.b->tables, bases[n] + bytes));   // the block after the arena: walk only, a DMA read would latch FSR
      // M0: the model's 608 MiB arena is non-adjacent pages (an adopted pair, then every other page), and every page of it is
      // under the table: its own backing, or nothing for the guards.
      CHECK(session::paRuns(x.mem.arena.arenaPages, pages) == pages - 1);
      for (unsigned i = 0; i < pages; ++i)
        CHECK(vsmmu::walk(x.b->tables, bases[n] + 4096 * i) == (x.mem.layout.mapped(i) ? x.mem.arena.arenaPages[i] : 0));
      // The first session alone in HIGH; the others beside the ranges held for their owners.
      CHECK(x.b->arenaIova.usedMib(false) == (n == 0 ? 608 : 1216) && x.b->arenaIova.usedMib(true) == (n == 2 ? 608 : 0));
      CHECK(x.m->translate(kStreamFirst, kIovaBase, &pa) && pa == x.b->dma.pages[0]);
      CHECK(!vsmmu::walk(x.b->tables, kIovaLowBase - 4096) && !vsmmu::walk(x.b->tables, kIovaLimit));
    };
    const auto checkRefused = [&]() {
      const unsigned writes = x.m->writes, reads = x.b->ops.reads, attempts = x.m->arenaAttempts, allocs = x.m->dmaAllocs, reclaims = x.m->reclaims;
      CHECK(x.b->prepareResidentSession(x.mem) == kErrNoMemory && x.b->sessionRefused && !x.mem.arena.arena && !x.b->quarantineReason);
      CHECK(x.m->writes == writes && x.b->ops.reads == reads && x.m->arenaAttempts == attempts && x.m->dmaAllocs == allocs && x.m->reclaims == reclaims);
      CHECK(x.b->dmaHeld && x.m->fw.session == 0);
    };
    // Sessions the way the native path runs them: the first alone at today's base; the second while the first keeps its
    // range, so it lands across 0xC0000000 as today; each retired before the next.
    for (unsigned n : {0u, 1u}) {
      if (n == 1) CHECK(x.b->arenaIova.take(bytes) == bases[0]);
      CHECK(x.b->prepareResidentSession(x.mem) == kOk);
      checkSession(n);
      CHECK(x.b->retireArena(x.mem) == kOk && x.b->dmaHeld && !x.mem.arena.arena);
      if (n == 1) CHECK(x.b->arenaIova.release(bases[0], bytes));
      CHECK(x.b->arenaIova.usedMib(false) == 0 && x.b->arenaIova.usedMib(true) == 0);
    }
    // Two sessions keep their ranges (their arenas live on their owners): the window alone admits or refuses the third.
    CHECK(x.b->arenaIova.take(bytes) == bases[0] && x.b->arenaIova.take(bytes) == bases[1]);
    if (refused) {
      checkRefused();
      CHECK(!x.b->tables.cpu[0] && !x.b->tables.cpu[1] && !vsmmu::walk(x.b->tables, kIovaLowBase));
    } else {
      CHECK(x.b->prepareResidentSession(x.mem) == kOk);
      checkSession(2);
      CHECK(x.b->retireArena(x.mem) == kOk && x.b->dmaHeld);
      CHECK(x.b->arenaIova.take(bytes) == bases[2] && x.b->arenaIova.take(bytes) == bases[3]);
      checkRefused();   // all four placed: HIGH and LOW are both short of a fifth
    }
    for (unsigned n = 0; n < (refused ? 2u : 4u); ++n) CHECK(x.b->arenaIova.release(bases[n], bytes));
    CHECK(x.b->arenaIova.usedMib(false) == 0 && x.b->arenaIova.usedMib(true) == 0);
    // The core is intact after a refusal: a 1080p session starts at today's base, and the core tears down cleanly.
    x.mem.selection.avcWidth = 1920; x.mem.selection.avcHeight = 1088;
    CHECK(x.b->prepareResidentSession(x.mem) == kOk && x.mem.layout.base == session::kArenaBase && x.b->retireArena(x.mem) == kOk);
    CHECK(x.b->teardown(&x.mem) == kOk && x.m->allOff() && !x.m->fw.authed && x.m->dmaFrees == 1);
    quiet(*x.m, refused ? "IOVA rung: high-only table" : "IOVA rung: whole table");
  }
}

static void testV3SepFault()
{
  // With SEP 0 in TCR2 (what a bank left as found could hold), the model's hypervisor family faults every IOVA with bit 31 set: the
  // firmware would never see the queue table. Ours has SEP 7 (testV3 runs through it); here a bank with SEP 0 faults, FSR says so.
  CHECK(vsmmu::tcr2For(2) == (2u | 7u << 15));
  Model m;
  uint64_t pa = 0;
  m.R(kSmmu + vsmmu::smrOffset(10)) = 0x80001940;
  m.R(kSmmu + vsmmu::s2crOffset(10)) = 80;
  const uint32_t cb = (128 + 80) * 4096;
  m.R(kSmmu + cb) = 1;
  m.R(kSmmu + cb + vsmmu::kTcr) = 32;
  m.R(kSmmu + cb + vsmmu::kTcr2) = 2;   // SEP 0
  CHECK(!m.translate(kStreamFirst, kIovaBase, &pa) && (m.R(kSmmu + cb + vsmmu::kFsr) & 2));
}

static void testEncoderRaw(Run &, SessionMemory &, const enc::Geometry &, uint32_t);

static void testPixelBank()
{
  using namespace session;
  Run x;
  x.m->pixelTableAvailable = true;
  x.m->sparseArena = true;
  x.mem.selection = {3840, 2176, true, false, false, 10};
  x.mem.arena.copyOut = false;
  CHECK(x.go() == kOk);
  auto &core = *x.b;
  auto &l = x.mem.layout;
  auto &p = core.dma.pixel;
  CHECK(core.routed.bank && core.pixelRouted.bank && core.plan.bank != core.pixelPlan.bank);
  CHECK(core.routed.group[0] && !core.routed.group[1] && !core.pixelRouted.group[0] && core.pixelRouted.group[1]);
  CHECK(l.pixelBank && l.base2 == kPixelIovaBase && l.backedBytes() == x.mem.arena.arenaBytes);
  CHECK(l.arenaBytes() - l.backedBytes() >= 3u * 25067520);   // three of the four RAW are surface-only (P010 3840x2176)
  CHECK(core.arenaIova.pixelUsedMib() == l.runBytes(1) >> 20);
  CHECK(vsmmu::walk(core.tables, kIovaBase) == core.dma.pages[0] && !vsmmu::walk(p, kIovaBase));
  CHECK(!vsmmu::walk(p, kPixelIovaBase - 4096) && !vsmmu::walk(p, kIovaLimit));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &buffer = l.buf[i];
    const bool pixel = buffer.port == 2;
    const auto &table = pixel ? p : core.tables;
    CHECK(!vsmmu::walk(pixel ? core.tables : p, buffer.iova()));
    CHECK(!vsmmu::walk(table, buffer.iova() + ((buffer.capacity + 4095) & ~4095u)));
    if (buffer.surfaceOnly) {
      CHECK(buffer.type == Raw && buffer.index && !vsmmu::walk(table, buffer.iova()) && !x.mem.arena.cpu(buffer));
      continue;
    }
    uint64_t pa = 0;
    CHECK(x.m->translate(pixel ? kStreamSecond : kStreamFirst, buffer.iova(), &pa));
    CHECK(pa == x.mem.arena.arenaPages[buffer.off / 4096]);
  }
  auto &raw = *l.find(Raw, 1);
  const unsigned count = unsigned(viewLength(raw) / 4096);
  std::vector<uint64_t> frames(count);
  for (unsigned i = 0; i < count; ++i) frames[i] = 0xa00000000ull + 4096ull * i;
  CHECK(!retargetRaw(p, l, raw, nullptr, frames.data(), count - 1));
  CHECK(!retargetRaw(core.tables, l, raw, nullptr, frames.data(), count));
  CHECK(retargetRaw(p, l, raw, nullptr, frames.data(), count));
  uint64_t pa = 0;
  CHECK(x.m->translate(kStreamSecond, raw.iova(), &pa) && pa == frames.front());
  CHECK(x.m->translate(kStreamSecond, raw.iova() + (count - 1) * 4096, &pa) && pa == frames.back());
  // Leave a direct UHD Main10 decoder surface installed across encoder opens,
  // RAW retarget/EBD, and retirement. The two DPBs must never alias.
  auto &decodeDpb = *l.find(Dpb, 0);
  const auto decodePa = vsmmu::walk(p, decodeDpb.iova());
  CHECK(decodePa);
  for (auto codec : {enc::CodecEncodeHevc, enc::CodecEncodeAvc}) {
    SessionMemory sibling;
    enc::Geometry g;
    CHECK(g.configure(3840, 2160, codec, enc::RcCq));
    sibling.encoding = &g;
    sibling.encoderId = 0x56360002;
    CHECK(core.prepareResidentSession(sibling) == kOk && core.arenasLive() == 2);
    const auto &dpb = *sibling.layout.find(enc::BufDpb, 0);
    CHECK(dpb.port == enc::PortBitstream && sibling.layout.pixelBank);
    for (uint32_t off : {0u, 0x3000u, dpb.size - 1}) {
      CHECK(x.m->translate(kStreamSecond, dpb.iova() + off, &pa));
      CHECK(pa == sibling.arena.arenaPages[(dpb.off + off) / 4096] + off % 4096);
      CHECK(!vsmmu::walk(core.tables, dpb.iova() + off));
    }
    for (auto format : {enc::k420v, enc::k420f, enc::kBgra}) {
      testEncoderRaw(x, sibling, g, format);
      CHECK(vsmmu::walk(p, raw.iova()) == frames.front() && vsmmu::walk(p, decodeDpb.iova()) == decodePa);
    }
    CHECK(core.retireArena(sibling) == kOk && core.arenasLive() == 1);
    CHECK(!vsmmu::walk(p, dpb.iova()) && vsmmu::walk(p, decodeDpb.iova()) == decodePa);
    CHECK(x.m->translate(kStreamSecond, raw.iova(), &pa) && pa == frames.front());
  }
  std::puts("Concurrent UHD HEVC direct decoder + AVC/HEVC CQ encode: split-bank DPB, RAW, EBD and independent retirement PASS");
  CHECK(retargetRaw(p, l, raw, nullptr, nullptr, 0) && !vsmmu::walk(p, raw.iova()));
  const uint32_t rawIova = raw.iova(), firstIova = l.base;
  CHECK(core.retireArena(x.mem) == kOk && !core.arenasLive() && !core.arenaIova.pixelUsedMib());
  CHECK(!vsmmu::walk(p, l.base2) && !vsmmu::walk(core.tables, firstIova));
  x.mem.arena.copyOut = false;
  CHECK(core.prepareResidentSession(x.mem) == kOk && l.base == firstIova);
  CHECK(!x.m->translate(kStreamSecond, rawIova, &pa));  // invalid again after reuse
  SelfTest<Bringup<Model>> tx(core, l);
  tx.streaming = true;
  tx.backing = &x.mem.arena;
  CHECK(tx.pump() == kErrFault && core.rep.pixelFsr && !core.rep.primaryFsr);
  CHECK(core.arenaAt(rawIova, true) && !core.arenaAt(rawIova));
  CHECK(core.retireArena(x.mem) == kErrSmmu && x.mem.arena && core.arenaIova.pixelUsedMib());
  const unsigned writes = x.m->writes;
  CHECK(core.teardown(&x.mem) == kErrFault && core.dmaHeld && x.mem.arena);
  CHECK(core.routed.bank && core.pixelRouted.bank && core.arenaIova.pixelUsedMib() && x.m->writes == writes);
  quiet(*x.m, "pixel bank");

  Run clean;
  clean.m->pixelTableAvailable = true;
  CHECK(clean.go() == kOk && clean.b->pixelRouted.bank);
  CHECK(clean.b->teardown(&clean.mem) == kOk && !clean.b->dmaHeld && !clean.mem.arena);
  CHECK(!clean.b->routed.bank && !clean.b->pixelRouted.bank && !clean.b->arenaIova.pixelUsedMib() && clean.m->allOff());
  quiet(*clean.m, "pixel bank teardown");

  // A core with just one free bank retains both routes in its original aperture.
  Run single;
  single.m->pixelTableAvailable = true;
  for (unsigned b = 0; b < 80; ++b) single.m->R(kSmmu + (128 + b) * 4096 + vsmmu::kSctlr) = 1;
  CHECK(single.go() == kOk && !single.b->dma.wantPixel && !single.mem.layout.pixelBank);
  CHECK(single.b->routed.group[0] && single.b->routed.group[1] && !single.b->pixelRouted.bank);
  CHECK(single.b->teardown(&single.mem) == kOk && !single.b->dmaHeld);
  quiet(*single.m, "no spare pixel bank");
  std::puts("PianoVideo pixel bank: routes, guards, sparse retarget, fault attribution, retire, teardown and one-bank fallback PASS");
}

// Reconstruct the pre-fix port-only split independently of the placement rule.
// Only the primary run needs populating for the two walks of the captured FAR.
static void testEncoderReconFault()
{
  Run x;
  x.m->pixelTableAvailable = x.m->sparseArena = true;
  auto &core = *x.b;
  CHECK(x.go() == kOk && core.retireArena(x.mem) == kOk);
  SessionMemory old;
  enc::Geometry g;
  session::Layout buffers, primary;
  CHECK(g.configure(1920, 1080, enc::CodecEncodeAvc, enc::RcCq) && enc::buildLayout(buffers, g));
  for (unsigned i = 0; i < buffers.used; ++i) {
    const auto &b = buffers.buf[i];
    if (b.port != enc::PortRaw) CHECK(primary.add(b.type, b.index, b.capacity, b.port));
  }
  CHECK(primary.place(0x80400000) && primary.arenaBytes() == 68u << 20);
  auto &l = old.layout;
  l = primary;
  l.pixelBank = true;
  l.bytes = l.split = primary.arenaBytes();
  for (unsigned i = 0; i < enc::kRaws; ++i) CHECK(l.add(enc::BufRaw, i, g.rawBytes, enc::PortRaw));
  CHECK(l.placeRuns(0x80400000, 0x00200000) && l.runBytes(1) == 14u << 20 && l.backedBytes() == 85983232);
  old.encoding = &g;
  old.encoderId = 0x56360018;
  CHECK(x.m->arenaAlloc(old.arena, core.dma, l.backedBytes(), l));
  CHECK(session::buildArena(core.tables, primary, old.arena.arenaPages));
  core.arenaLeased(old);
  const auto &dpb = *l.find(enc::BufDpb, 0);
  constexpr uint32_t far = 0x83a7f000;
  CHECK(dpb.iova() == 0x83a7c000 && dpb.size == 12636160 && dpb.port == 1 && dpb.iova() + 0x3000 == far);
  CHECK(core.arenasLive() == 1 && core.arenaAt(far) && !core.arenaAt(far, true));
  uint64_t pa = 0;
  CHECK(x.m->translate(0x1940, far, &pa) && pa == old.arena.arenaPages[dpb.off / 4096 + 3]);
  CHECK(!x.m->translate(0x1947, far, &pa));
  enc::EncodeSelfTest<Bringup<Model>> tx(core, l);
  tx.sessionId = old.encoderId;
  tx.streaming = true;
  tx.stage(enc::Frames);
  CHECK(tx.pump() == kErrFault && tx.r.failedStage == 6 && core.rep.pixelFsr == 2 && !core.rep.primaryFsr);
  CHECK(x.m->logged("83a7f000 bank pixel other-bank encoder 56360018 DPB[0] port 1 payload +0x3000"));
  CHECK(x.m->logged("E1 first-error -23 stage 6 session 56360018"));
  CHECK(core.retireArena(old) == kErrSmmu && core.arenasLive() == 1);
  quiet(*x.m, "encoder recon fault");
  std::puts("PianoVideo encoder: reproduced 83a7f000 DPB[0]+0x3000 on pixel SID, stage 6 fault and retained ownership PASS");
}

static void testEncoderRaw(Run &x, SessionMemory &mem, const enc::Geometry &g, uint32_t format)
{
  auto &core = *x.b;
  const auto &l = mem.layout;
  const auto &slot = *l.find(enc::BufRaw, 0);
  const bool bgra = format == enc::kBgra, full = format == enc::k420f;
  const uint32_t row = g.width * (bgra ? 4 : g.tenBit ? 2 : 1);
  const uint32_t uv = 512 + row * g.height;
  const uint32_t bytes = uv + (bgra ? 0 : row * (g.height / 2));
  const session::DirectSurface packed{bytes, {512, uv}, {row, row}};
  CHECK(enc::planRawInput(format, packed, g, full).refused);
  std::vector<uint8_t> source(bytes, 0x55), staged(g.rawBytes), target(g.rawBytes);
  const enc::InputPlane planes[] = {{512, row}, {uv, row}};
  const enc::InputView view{source.data(), source.size(), format, g.width, g.height, planes, bgra ? 1u : 2u};
  CHECK(enc::copyEncoderInput(view, staged.data(), staged.size(), g, full));
  if (format == enc::k420v && g.height == 1080) {
    CHECK(uv == 2074112 && bytes == 3110912 && g.uvOffset == 2088960 && g.rawBytes == 3133440);
    CHECK(staged[2073599] == 0x55 && !staged[2073600] && !staged[g.uvOffset - 1] && staged[g.uvOffset] == 0x55);
  }

  // The sparse model needs a CPU view only for the slot we actually submit.
  SessionArena backing = mem.arena;
  backing.arena = nullptr;
  backing.owner = target.data();
  backing.view = [](void *p, const session::Buffer &b) -> volatile uint8_t * {
    return b.type == enc::BufRaw && !b.index ? static_cast<uint8_t *>(p) : nullptr;
  };
  enc::EncodeSelfTest<Bringup<Model>> tx(core, mem.layout);
  tx.g = g;
  tx.backing = &backing;
  tx.sessionId = x.m->fw.session = mem.encoderId;
  tx.streaming = tx.outputStarted = true;
  tx.bindInputBank();
  CHECK(!tx.submitStream(staged.data(), g.rawBytes, 1) && target == staged);
  CHECK(core.tx[12] == 2 && core.tx[18] == slot.iova() && core.tx[23] == g.rawBytes);
  tx.completion(core.tx + 8);  // echo the descriptor as EBD
  CHECK(!tx.r.error && !slot.queued);

  const session::DirectSurface aligned{g.rawBytes, {0, g.uvOffset}, {g.stride, g.stride}};
  const auto plan = enc::planRawInput(format, aligned, g, full);
  if (bgra) { CHECK(plan.refused); return; }
  CHECK(!plan.refused && plan.pages == g.rawBytes / 4096);
  std::vector<uint64_t> pages(plan.pages);
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = 0xa80000000ull + 4096ull * i;
  enc::DirectInput pin{pages.data(), staged.data(), plan.pages, [](enc::DirectInput *) { return true; }};
  auto *input = &pin;
  auto &sync = x.m->R(kSmmu + (l.pixelBank ? core.pixelPlan : core.plan).cb() + vsmmu::kTlbSync);
  auto &primary = x.m->R(kSmmu + core.plan.cb() + vsmmu::kTlbSync);
  sync = primary = 0;
  CHECK(!tx.submitStream(nullptr, g.rawBytes, 2, false, &input) && !input && sync && (!l.pixelBank || !primary));
  uint64_t pa = 0;
  const uint32_t last = slot.iova() + slot.size - 1;
  CHECK(x.m->translate(0x1947, slot.iova(), &pa) && pa == pages.front());
  CHECK(x.m->translate(0x1947, last, &pa) && pa == pages.back() + 4095);
  CHECK(!vsmmu::walk(*tx.inputTables, last + 1));
  sync = 0;
  tx.completion(core.tx + 8);
  CHECK(!tx.r.error && sync && (!l.pixelBank || !primary));
  CHECK(x.m->translate(0x1947, last, &pa) && pa == backing.arenaPages[(slot.off + slot.size - 1) / 4096] + 4095);
  enc::RetiredInputs retired;
  tx.takeRetiredInputs(retired);
  CHECK(retired.input[0] == &pin && retired.release());
}

static void testEncoderArenaMatrix()
{
  struct Shape { unsigned height; bool hevc, ten; uint32_t dpb, bytes; };
  for (const Shape s : {Shape{720, false, false, 0x008e8000, 5804032}, Shape{720, true, false, 0x00780000, 5804032},
                        Shape{1080, false, false, 0x00e10000, 12636160}, Shape{1080, true, false, 0x00e10000, 12636160},
                        Shape{2160, false, false, 0x03dec000, 50434048}, Shape{2160, true, false, 0x031e0000, 50434048},
                        Shape{720, true, true, 0x00ce0000, 8130560}, Shape{1080, true, true, 0x01a00000, 16879616},
                        Shape{2160, true, true, 0x031d8000, 67407872}}) {
    for (bool split : {true, false}) {
      Run x;
      x.m->pixelTableAvailable = split;
      x.m->sparseArena = true;
      auto &core = *x.b;
      enc::Geometry g;
      CHECK(g.configure(s.height * 16 / 9, s.height, s.hevc ? enc::CodecEncodeHevc : enc::CodecEncodeAvc, enc::RcCq, s.ten));
      // Exercise reuse of an idle decoder's context banks as on the captured boot.
      if (split) CHECK(x.go() == kOk && core.retireArena(x.mem) == kOk && !core.arenasLive());
      x.mem.encoding = &g;
      x.mem.encoderId = 0x56360018;
      const auto &l = x.mem.layout;
      CHECK((split ? core.prepareResidentSession(x.mem) : x.go()) == kOk);
      CHECK(l.pixelBank == split && core.arenasLive() == 1);
      CHECK(l.used <= enc::kLayoutSlots);
      for (unsigned i = 0; i < l.used; ++i) {
        const auto &b = l.buf[i];
        const bool pixel = b.type == enc::BufDpb || b.type == enc::BufRaw || b.type == enc::BufVpss;
        const auto &table = split && pixel ? core.dma.pixel : core.tables;
        const auto &other = pixel ? core.tables : core.dma.pixel;
        uint64_t pa = 0;
        for (uint32_t off : {0u, b.capacity - 1}) {
          CHECK(x.m->translate(pixel ? 0x1947 : 0x1940, b.iova() + off, &pa));
          CHECK(pa == x.mem.arena.arenaPages[(b.off + off) / 4096] + off % 4096);
          if (split) CHECK(!vsmmu::walk(other, b.iova() + off));
        }
        const uint32_t guard = b.iova() + ((b.capacity + 16383) & ~16383u);
        for (uint32_t at = b.iova() + ((b.capacity + 4095) & ~4095u); at < guard + 16384; at += 4096)
          CHECK(!vsmmu::walk(table, at));
        core.faultArenaNote(guard, split && pixel);
        CHECK(x.m->lines.back().find(" guard ") != std::string::npos);
      }
      const auto &dpb = *l.find(enc::BufDpb, 0);
      CHECK(dpb.port == 1 && dpb.size == s.bytes && (!split || dpb.iova() == s.dpb));
      uint64_t pa = 0;
      CHECK(x.m->translate(0x1947, dpb.iova() + 0x3000, &pa) && pa == x.mem.arena.arenaPages[dpb.off / 4096 + 3]);
      if (split && !s.hevc && s.height == 1080) {
        CHECK(l.split == 56u << 20 && l.runBytes(1) == 26u << 20);
        CHECK(!vsmmu::walk(core.tables, 0x83a7f000) && !vsmmu::walk(core.dma.pixel, 0x83a7f000));
        core.faultArenaNote(0x00e13000, true);
        CHECK(x.m->lines.back().find("same-bank encoder 56360018 DPB[0] port 1 payload +0x3000") != std::string::npos);
        core.faultArenaNote(0x83a74600, false);
        CHECK(x.m->lines.back().find("LINE[0] port 1 page-tail") != std::string::npos);
        core.faultArenaNote(0x83a75000, false);
        CHECK(x.m->lines.back().find("LINE[0] port 1 alignment-gap") != std::string::npos);
        core.faultArenaNote(0x83a78000, false);
        CHECK(x.m->lines.back().find("LINE[0] port 1 guard") != std::string::npos);
        core.faultArenaNote(0x83a7f000, false);
        CHECK(x.m->lines.back().find("run padding") != std::string::npos);
      }
      if (s.ten) testEncoderRaw(x, x.mem, g, enc::kX420);
      else for (auto f : {enc::k420v, enc::k420f, enc::kBgra}) testEncoderRaw(x, x.mem, g, f);
      CHECK(core.retireArena(x.mem) == kOk && !core.arenasLive() && !core.arenaIova.pixelUsedMib());
      CHECK(!vsmmu::walk(split ? core.dma.pixel : core.tables, dpb.iova()));
      CHECK(core.teardown() == kOk);
      quiet(*x.m, "encoder matrix");
    }
  }
  std::puts("PianoVideo encoder: 12 probe cases + 720p and HEVC x420, single/split SID guards, staged RAW, pins and EBD PASS");
}

static void testEncoderPixelBank()
{
  using encfixture::StopReturn;
  struct BankPeer : encfixture::Peer {
    Run &run;
    std::set<std::pair<uint32_t, uint32_t>> registered;
    explicit BankPeer(Run &r) : run(r) {}

    int send(unsigned bytes, const char *why)
    {
      if (tx[9] != enc::Buffers) return Peer::send(bytes, why);
      const auto *v = tx + 16;
      const auto *b = layout->find(v[0], v[1]);
      const uint32_t port = v[0] == enc::BufRaw || v[0] == enc::BufVpss ? enc::PortRaw
                          : v[0] == enc::BufArp ? enc::PortNone : enc::PortBitstream;
      // The DMA stream is independent of the gen2 registration port for recon.
      const bool pixel = v[0] == enc::BufDpb || v[0] == enc::BufRaw || v[0] == enc::BufVpss;
      const uint16_t sid = pixel ? 0x1947 : 0x1940;
      const auto &core = *run.b;
      const auto &table = pixel ? core.dma.pixel : core.tables;
      const auto &other = pixel ? core.tables : core.dma.pixel;
      uint64_t pa = 0;
      CHECK(b && tx[12] == port && v[10] == enc::kHostNonSecure && v[5] && !v[3] && !v[4]);
      if (!b || !v[5]) return kErrHfi;
      CHECK(v[5] == b->capacity && v[2] == b->iova());
      CHECK(run.m->translate(sid, v[2], &pa) && pa == run.mem.arena.arenaPages[b->off / 4096]);
      const uint32_t last = v[5] - 1;
      CHECK(run.m->translate(sid, v[2] + last, &pa) &&
            pa == run.mem.arena.arenaPages[(b->off + last) / 4096] + last % 4096);
      CHECK(!vsmmu::walk(other, v[2]) && !vsmmu::walk(table, v[2] + (last | 4095u) + 1));
      CHECK(registered.emplace(v[0], v[1]).second);
      if (v[0] != enc::BufRaw) return Peer::send(bytes, why);
      // Model a RAW return without reading the sparse arena's pixel bytes.
      reply({packet(enc::Buffers, kHfiFwSuccess, port, enc::PayloadStructure, {v, v + 16})});
      return 0;
    }
  };

  for (const auto mode : {StopReturn::Neutral, StopReturn::WrongIova, StopReturn::Truncated, StopReturn::SessionError}) {
    for (const bool hevc : {false, true}) {
      if (!hevc && mode != StopReturn::Neutral) continue;
      Run x;
      x.m->pixelTableAvailable = x.m->sparseArena = true;
      auto &layout = x.mem.layout;
      BankPeer peer(x);
      enc::EncodeSelfTest<BankPeer> encode(peer, layout);
      encode.set.rc = enc::RcCq;
      if (hevc) {
        encode.set.codec = enc::CodecEncodeHevc;
        encode.set.profile = enc::HevcMain;
        encode.set.level = enc::LevelHevc50;
      }
      CHECK(encode.g.configure(3840, 2160, encode.set.codec, encode.set.rc));
      x.mem.encoding = &encode.g;
      CHECK(x.go() == kOk && layout.pixelBank && x.b->plan.bank != x.b->pixelPlan.bank);
      CHECK(layout.base == 0x80400000 && layout.base2 == 0x00200000);
      CHECK(layout.find(enc::BufBitstream, 0)->iova() == layout.base);
      CHECK(layout.find(enc::BufRaw, 0)->iova() == layout.base2);
      CHECK(bool(layout.find(enc::BufVpss, 0)) == !hevc);  // AVC's RAW height is padded past its coded height.
      peer.bind(encode.g, layout, nullptr, peer.mem);
      peer.streaming = encode.streaming = true;
      peer.stopReturn = mode;
      CHECK(encode.startSession() == 0 && encode.r.stage == enc::Frames);
      for (unsigned i = 0; i < enc::kRaws; ++i) {
        auto *raw = layout.find(enc::BufRaw, i);
        CHECK(raw && encode.buffer(*raw, raw->size) == 0 && encode.pump() == 0 && !raw->queued);
      }
      CHECK(peer.registered.size() == layout.used && encode.r.ebd == enc::kRaws && !encode.r.error);
      CHECK(encode.shutdown() == 0 && encode.r.closed && encode.r.stopBitstream && encode.r.stopRaw);
      if (mode == StopReturn::Neutral) CHECK(!encode.r.error && peer.hw.log.find("E1 first-error") == std::string::npos);
      else CHECK(encode.r.error == kErrHfi && encode.r.failedStage == enc::Stopping &&
                 encode.r.errorType == enc::Buffers && encode.r.errorPort == enc::PortBitstream);
      CHECK(x.b->retireArena(x.mem) == kOk && !x.b->arenaIova.pixelUsedMib() && x.b->teardown() == kOk);
      quiet(*x.m, "two-bank encoder");
    }
  }
  std::puts("PianoVideo two-bank encoder: AVC/HEVC registration, neutral STOP returns and corrupt descriptors PASS");
}

// ============================================================================================================ the pieces alone
static void testQueues()
{
  std::vector<uint32_t> buf(kUcBytes / 4, 0);
  hfi::Mem m;
  m.uc = buf.data();
  hfi::initQueues(m);
  CHECK(m.ld(hfi::kTblSize) == 456 && m.ld(hfi::kTblQhdr0Offset) == 288 && m.ld(hfi::kTblQhdrSize) == 56 && m.ld(hfi::kTblNumQ) == 3);
  CHECK(m.ld(hfi::kTblName) == ('i' | 'r' << 8 | 'i' << 16 | 's' << 24));
  CHECK(m.ld(hfi::qhdr(0) + hfi::kQStart) == kIovaBase + 456 && m.ld(hfi::qhdr(2) + hfi::kQStart) == kIovaBase + 456 + 2 * kHfiQueueBytes);
  CHECK(m.ld(hfi::qhdr(1) + hfi::kQRxReq) == 1 && m.ld(hfi::qhdr(2) + hfi::kQRxReq) == 0 && m.ld(kSfrOffset) == 4096);
  auto bar = [] {};
  // A packet across the end of the queue: written in two parts, read back whole.
  const uint32_t end = kHfiQueueBytes / 4;
  m.st(hfi::qhdr(1) + hfi::kQWrite, end - 3);
  m.st(hfi::qhdr(1) + hfi::kQRead, end - 3);
  uint32_t pkt[16];
  for (unsigned i = 0; i < 16; ++i) pkt[i] = 0x1000 + i;
  pkt[0] = 64;
  CHECK(hfi::write(m, 1, pkt, 64, bar) == 0 && m.ld(hfi::qhdr(1) + hfi::kQWrite) == 13);
  uint32_t out[1024], bytes = 0;
  CHECK(hfi::read(m, 1, out, sizeof out, &bytes, bar) == 0 && bytes == 64 && std::memcmp(out, pkt, 64) == 0);
  CHECK(m.ld(hfi::qhdr(1) + hfi::kQRead) == 13 && hfi::read(m, 1, out, sizeof out, &bytes, bar) == 1);
  // An earlier command is consumed even if the read cursor passed its fence and a later command remains queued.
  const uint32_t command = hfi::qhdr(hfi::kCmdq);
  m.commandWordsWritten = end - 4;
  m.st(command + hfi::kQRead, end - 4);
  m.st(command + hfi::kQWrite, end - 4);
  CHECK(hfi::write(m, hfi::kCmdq, pkt, 64, bar) == 0);
  const uint64_t fence = m.commandWordsWritten;
  CHECK(m.ld(command + hfi::kQWrite) == 12 && !hfi::commandConsumed(m, fence));
  CHECK(hfi::write(m, hfi::kCmdq, pkt, 64, bar) == 0 && hfi::write(m, hfi::kCmdq, pkt, 64, bar) == 0);
  CHECK(hfi::read(m, hfi::kCmdq, out, sizeof out, &bytes, bar) == 0);
  CHECK(hfi::read(m, hfi::kCmdq, out, sizeof out, &bytes, bar) == 0);
  CHECK(hfi::commandConsumed(m, fence) && !hfi::commandConsumed(m, m.commandWordsWritten));
  // A full queue refuses; an oversized packet is dropped; a zero size is an error; indices outside the queue are refused.
  m.st(hfi::qhdr(0) + hfi::kQWrite, 0);
  m.st(hfi::qhdr(0) + hfi::kQRead, 16);
  CHECK(hfi::write(m, 0, pkt, 64, bar) == -1);
  m.st(hfi::qbase(2), 8192);
  m.st(hfi::qhdr(2) + hfi::kQWrite, 100);
  CHECK(hfi::read(m, 2, out, sizeof out, &bytes, bar) == -2 && m.ld(hfi::qhdr(2) + hfi::kQRead) == 100);
  m.st(hfi::qbase(2) + 400, 0);
  m.st(hfi::qhdr(2) + hfi::kQWrite, 120);
  CHECK(hfi::read(m, 2, out, sizeof out, &bytes, bar) == -1);
  m.st(hfi::qhdr(2) + hfi::kQWrite, end);
  CHECK(hfi::read(m, 2, out, sizeof out, &bytes, bar) == -3);
  const uint32_t invalidWords = (UINT32_MAX / 4u) + 1;
  m.st(hfi::qhdr(2) + hfi::kQRead, 0);
  m.st(hfi::qhdr(2) + hfi::kQWrite, invalidWords);
  CHECK(hfi::read(m, 2, out, sizeof out, &bytes, bar) == -3 && bytes == 0);
  CHECK(hfi::write(m, 2, pkt, sizeof pkt, bar) == -2 && m.ld(hfi::qhdr(2) + hfi::kQWrite) == invalidWords);
}

static void testPackets()
{
  uint32_t b[1024];
  hfi::Ids ids;
  CHECK(hfi::sysInit(b, ids) == 320 && b[7] == 8 && b[2] == 0 && ids.header == 1 && ids.packet == 8);
  CHECK(b[8] == 36 && b[9] == kHfiCmdInit && b[10] == 7 && b[11] == kHfiPayloadU32 && b[16] == kHfiArchLx);
  CHECK(b[17] == 36 && b[18] == kHfiPropUbwcMaxChannels && b[25] == 8 && b[18 + 9 * 6] == kHfiPropUbwcBankSpreading);
  CHECK(hfi::imageVersion(b, ids) == 64 && b[9] == kHfiPropImageVersion && b[10] == (2 | 1 | 8) && b[13] == 8 && b[2] == 1);
  CHECK(hfi::interframePowerCollapse(b, ids) == 68 && b[9] == kHfiPropIntraFramePc && b[16] == 1);
  CHECK(hfi::pcPrep(b, ids) == 64 && b[9] == kHfiCmdPowerCollapse && b[10] == 0 && ids.header == 4 && ids.packet == 11);
  // Answers.
  hfi::Reply r;
  uint32_t a[48] = {64, 0, 5, 0, 0, 0, 0, 1, 32, kHfiCmdInit, kHfiFwSuccess, 0, 0, 0, 0, 0};
  CHECK(hfi::parse(a, 64, r) && r.initDone && !r.initFailed);
  a[10] = 0;
  hfi::Reply f;
  CHECK(hfi::parse(a, 64, f) && f.initFailed);
  hfi::Reply e;
  a[9] = 0x05000001;
  a[10] = kHfiFwSystemError;
  CHECK(hfi::parse(a, 64, e) && e.sysError && e.errorType == 0x05000001);
  hfi::Reply e2;
  a[9] = kHfiCmdInit;
  a[10] = kHfiFwSuccess | kHfiFwSystemError;
  CHECK(hfi::parse(a, 64, e2) && e2.sysError);
  hfi::Reply bad;
  a[8] = 200;   // a packet past the message's end
  CHECK(!hfi::parse(a, 64, bad) && bad.malformed == 1);
  a[8] = 32;
  a[0] = 60;
  CHECK(!hfi::parse(a, 64, bad));
  a[0] = 64;
  a[7] = 0;
  CHECK(!hfi::parse(a, 64, bad));
  a[7] = 1;
  a[0] = 68;
  hfi::Reply trailing;
  CHECK(!hfi::parse(a, 68, trailing) && trailing.malformed == 1 && !trailing.initDone && !trailing.packets);
  a[0] = 64;
  a[1] = 3;     // a session's message: not ours to answer yet, counted
  hfi::Reply s;
  CHECK(hfi::parse(a, 64, s) && s.sessionHeaders == 1 && !s.initDone);
  // The version string: 128 bytes, NULs as spaces, short ones refused.
  uint32_t v[8 + 8 + 32] = {64 + 128, 0, 1, 0, 0, 0, 0, 1, 32 + 128, kHfiPropImageVersion, 1, 0, 0, 0, 0, 0};
  std::memcpy(v + 16, "abc\0def", 8);
  hfi::Reply vr;
  CHECK(hfi::parse(v, 192, vr) && vr.version && std::strncmp(vr.text, "abc def", 7) == 0 && std::strlen(vr.text) == 127);
  v[0] = 64 + 8;
  v[8] = 40;
  hfi::Reply vs;
  CHECK(hfi::parse(v, 72, vs) && !vs.version && vs.malformed == 1);
  // A debug line.
  uint32_t d[8] = {24, 1, 0, 0, 0, 0, 0, 0};
  std::memcpy(reinterpret_cast<uint8_t *>(d) + 17, "hi\n!", 4);
  char line[16];
  CHECK(hfi::debugText(d, 32, line, sizeof line) && std::strcmp(line, "hi!") == 0);
}

static void testRpmhPieces()
{
  const std::vector<uint8_t> db = pianoCmdDb();
  rpmh::Arc a;
  CHECK(rpmh::arc(db.data(), uint32_t(db.size()), "mxc.lvl", &a) == rpmh::kFound && a.count == 9 && a.addr == kAddrMxc);
  uint32_t h = 0;
  CHECK(rpmh::level(a, 0x80, &h) && h == 4 && rpmh::level(a, 0x81, &h) && h == 5 && !rpmh::level(a, 0x200, &h));
  CHECK(rpmh::arc(db.data(), uint32_t(db.size()), "gfx.lvl", &a) == rpmh::kNotFound);
  uint32_t addr = 0;
  CHECK(rpmh::bcm(db.data(), uint32_t(db.size()), "MM1", &addr) == rpmh::kFound && addr == kAddrMm1);
  CHECK(rpmh::bcm(db.data(), uint32_t(db.size()), "mxc.lvl", &addr) == rpmh::kCorrupt);    // an ARC asked as a BCM (A830's rule)
  CHECK(rpmh::bcm(db.data(), uint32_t(db.size()), "MM9", &addr) == rpmh::kNotFound);
  std::vector<uint8_t> dup = makeCmdDb({{"mxc.lvl", kAddrMxc, levelsAux(kMxcLevels, 9, 7)}, {"mxc.lvl", kAddrMmcx, levelsAux(kMxcLevels, 9, 7)}}, {});
  CHECK(rpmh::arc(dup.data(), uint32_t(dup.size()), "mxc.lvl", &a) == rpmh::kCorrupt);
  std::vector<uint8_t> dummy = makeCmdDb({{"mxc.lvl", kAddrMxc, levelsAux(kMxcLevels, 1, 15)}}, {});
  CHECK(rpmh::arc(dummy.data(), uint32_t(dummy.size()), "mxc.lvl", &a) == rpmh::kCorrupt);
  std::vector<uint8_t> nodb(kCmdDbBytes, 0);
  CHECK(rpmh::arc(nodb.data(), uint32_t(nodb.size()), "mxc.lvl", &a) == rpmh::kNotCmdDb);
  CHECK(rpmh::commandOk({kAddrMxc, 4}) && !rpmh::commandOk({kAddrMxc, 0x100}) && rpmh::commandOk({kAddrMm1, kBcmMm1On}) &&
        !rpmh::commandOk({kAddrMm1, 0x80000000u}) && !rpmh::commandOk({0x40000, 1}) && !rpmh::commandOk({kAddrMxc + 1, 1}));
  // One request is one batch of the kernel's; a refused word sends nothing, a failure is the caller's to see.
  Model m;
  WriteLog log;
  Ops<Model> ops(m, log);
  int r = 1;
  const rpmh::Cmd c[2] = {{kAddrMxc, 4}, {kAddrMm1, kBcmMm1On}};
  CHECK(rpmh::send(ops, c, 2, 3, &r) == kOk && r == 0 && m.batches == 1 && m.mxc == 4 && m.mm1 == kBcmMm1On);
  m.f.rpmhNoComplete = true;
  CHECK(rpmh::send(ops, c, 1, 1, &r) == kErrRpmh && r == -60 && m.batches == 2);
  const rpmh::Cmd bad = {kAddrMxc, 0x100};
  CHECK(rpmh::send(ops, c, 1, 2, &r) == kErrArgument && rpmh::send(ops, &bad, 1, 1, &r) == kErrArgument && m.batches == 2);
  quiet(m, "rpmh pieces");
}

static void testSmmuPieces()
{
  Model m;
  auto rd = [&m](uint32_t off) { return m.R(kSmmu + off); };
  vsmmu::Plan p = vsmmu::plan(rd);
  CHECK(!p.error && p.group[0] == 99 && p.group[1] == 98 && p.bank == 80 && p.freeGroups == 97 && p.pasize == 2);
  CHECK(p.s2crFound[0] == 0x0300006e && p.cbarFound == 0);
  // The plan's one line (video-multi 4b) lists exactly the banks the search decided free, high to low: every bank below the top
  // with no group reference and SCTLR.M clear (bank 81 translates, bank 2 is referenced and translating), the chosen bank and
  // groups, the free group count, and the video sids.
  std::string planLine;
  CHECK(!vsmmu::plan(rd, [&](const char *l) { planLine = l; }).error);
  std::string want = "smmu: video plan bank 80 groups 99/98 free-banks 80 [";
  for (unsigned b = 81; b-- > 0;)
    if (b != 2) want += (b == 80 ? "" : " ") + std::to_string(b);
  want += "] free-groups 97 sid 1940 1947";
  CHECK(planLine == want);
  // A bank a valid group starts translating through drops out of the list and its count; the group itself stops being free,
  // the bank is still taken from the top.
  m.R(kSmmu + vsmmu::smrOffset(50)) = 0x80000abc;
  m.R(kSmmu + vsmmu::s2crOffset(50)) = 5;
  planLine.clear();
  CHECK(!vsmmu::plan(rd, [&](const char *l) { planLine = l; }).error);
  want = "smmu: video plan bank 80 groups 99/98 free-banks 79 [";
  for (unsigned b = 81; b-- > 0;)
    if (b != 2 && b != 5) want += (b == 80 ? "" : " ") + std::to_string(b);
  want += "] free-groups 96 sid 1940 1947";
  CHECK(planLine == want);
  m.R(kSmmu + vsmmu::kScr0) = vsmmu::kScr0ExidEnable;
  CHECK(vsmmu::plan(rd).error);
  m.R(kSmmu + vsmmu::kScr0) = 0;
  m.R(kSmmu + vsmmu::kIdr2) = 1u << 12;   // 32-bit output
  CHECK(vsmmu::plan(rd).error);
  m.R(kSmmu + vsmmu::kIdr2) = 1u << 12 | 1u << 4;   // 36-bit output
  const auto oas36 = vsmmu::plan(rd);
  CHECK(!oas36.error && oas36.pasize == 1);
  m.R(kSmmu + vsmmu::kIdr2) = 1u << 12 | 2u << 4;
  m.R(kSmmu + vsmmu::kIdr0) = 100;        // no stage 1
  CHECK(vsmmu::plan(rd).error);
  m.R(kSmmu + vsmmu::kIdr0) = 1u << 30 | 3;
  m.R(kSmmu + vsmmu::smrOffset(2)) = 0x80000001;
  CHECK(vsmmu::plan(rd).error && std::strstr(vsmmu::plan(rd).error, "fewer than two"));
  m.R(kSmmu + vsmmu::kIdr0) = 1u << 30 | 100;
  m.R(kSmmu + vsmmu::smrOffset(7)) = 0x800f1940;   // a masked group covering 0x1940..0x194f
  CHECK(vsmmu::plan(rd).error && std::strstr(vsmmu::plan(rd).error, "already has"));
  // The table: mapped pages, scratch for the rest, faults outside. A page is one the kernel manages, wherever the probe put it
  // (0x9ee00000 adopted, 0x880000000 below the old window base, 0xdfffff000 the top); a firmware address is refused.
  std::vector<uint64_t> mem(vsmmu::kTablePages * 512);
  vsmmu::Tables t;
  t.cpu = mem.data();
  t.pa = 0xc00000000ull;
  std::vector<uint64_t> pages(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) pages[i] = 0xc01000000ull + 0x2000ull * i;
  pages[0] = testram::kRegion0Page;
  pages[1] = testram::kRegion1Page;
  pages[2] = testram::kTopPage;
  pages.back() = 0xdfffff000ull;
  constexpr uint64_t scratch = 0xdffffe000ull;
  CHECK(vsmmu::build(t, pages.data(), vsmmu::kUcPages, scratch));
  for (unsigned i = 0; i < vsmmu::kWindowPages; ++i) CHECK((mem[1024 + i] & 0xfff) == 0xe43);   // Linux's word: not-global, accessed
  CHECK(vsmmu::walk(t, kIovaBase + 0x123) == pages[0] + 0x123 && vsmmu::walk(t, kIovaBase + kUcBytes - 4) == pages.back() + 0xffc);
  CHECK(vsmmu::walk(t, kIovaBase + kUcBytes) == scratch && vsmmu::walk(t, kIovaBase + kUcRegionBytes) == 0);
  CHECK(vsmmu::walk(t, kIovaBase - 4) == 0 && vsmmu::walk(t, 0x10000000) == 0);
  // The fixture pages as the scratch, and as the table's storage (a contiguous adopted run, the window's top).
  pages[0] = 0xc01000000ull;
  for (uint64_t good : {testram::kRegion0Page, testram::kRegion1Page, testram::kTopPage}) {
    CHECK(vsmmu::build(t, pages.data(), vsmmu::kUcPages, good));
    CHECK(vsmmu::validTableStorage({mem.data(), good}));
  }
  const uint64_t saved = pages[3];
  pageManagedHook = [](uint64_t pa) { return pa != testram::kRegion0Page + 4096 && testram::pageManaged(pa); };
  CHECK(!vsmmu::validTableStorage({mem.data(), testram::kRegion0Page}));
  testram::bind();
  for (uint64_t bad : testram::kFirmwarePages) {
    CHECK(!vsmmu::build(t, pages.data(), vsmmu::kUcPages, bad));
    pages[3] = bad;
    CHECK(!vsmmu::build(t, pages.data(), vsmmu::kUcPages, scratch));
    pages[3] = saved;
    CHECK(!vsmmu::validTableStorage({mem.data(), bad}));
  }
  // Unbound (before the kext's start): nothing is accepted.
  pageManagedHook = nullptr;
  CHECK(!vsmmu::build(t, pages.data(), vsmmu::kUcPages, scratch) && !arenaPagePa(testram::kRegion1Page));
  testram::bind();
}

// The doubles of the kernel's DRAM answers for the step-41 case: the pad2 unit under kernel A (efdbc228), as the step-2 capture
// (video-step41-notes.txt) saw it. DarwinBoot 0006 publishes dram-size = the SUM of the banks (24 GiB), so base + size = 0x680000000
// lies below the VM window; vm_last_phys is the window's end. (The other names are the kernel half's, unused by the case.)
extern "C" {
uint64_t gDramBase = 0x80000000ull, gDramSize = 0x600000000ull, vm_last_phys = 0xe00000000ull, vm_outside_last_phys = 0x100000000ull;
bool (*gKernelModel)(uint64_t pa) = nullptr;   // the case below swaps in pad1's gap16 answers; null = the testram unit
static bool kernelManaged(uint64_t pa) { return gKernelModel ? gKernelModel(pa) : pianovideo::testram::pageManaged(pa); }
bool piano_ram_page_managed(ppnum_t pn) { return kernelManaged(uint64_t(pn) << 12); }
int arm_aperture_contains_pa(unsigned long long pa) { return kernelManaged(pa); }
int arm_is_dram_address(uint64_t pa) { return pa >= gDramBase && pa < gDramBase + gDramSize; }
}

// Step 41 of the step-2 capture: "smmu: a page of the UC region or the table is not a 4 KiB page of XNU's RAM". The table the
// kernel handed (0x8e40c4000, a managed page of the window) was refused because the probed top (0x680000000) lay below every page
// of the window. With the gate's top (the VM's own end) the same table passes the check and the OAS gate. Before the fix the top
// was gDramBase + gDramSize and this case failed on the first CHECK.
static void testTableStorageUnderBankSumTop()
{
  using namespace pianovideo;
  testram::bind();
  std::vector<uint64_t> mem(vsmmu::kTablePages * 512);
  vsmmu::Tables t;
  t.cpu = mem.data();
  t.pa = 0x8e40c4000ull;
  CHECK(testram::pageManaged(t.pa) && arenaPagePa(t.pa));   // the KPI never was the problem
  // The old top: base + size. The table is refused (the capture's V9c quarantine).
  dramTopHook = []() { return gDramBase + gDramSize; };
  CHECK(dramTop() == 0x680000000ull && !vsmmu::validTableStorage(t));
  // The probed top of the fixed PianoRam.h gate(): reaches the window, and the table passes, as does the SMMU's OAS gate.
  dramTopHook = []() { return pianoram::gate().top; };
  CHECK(dramTop() == 0xe00000000ull && vsmmu::validTableStorage(t));
  CHECK(!pianoram::gateWhy(pianoram::PaGate{dramTop()}, 36));
  // Bounds still hold: a table that starts below the top and runs past it, a table at the top, and a firmware page are refused.
  t.pa = 0xe00000000ull - 4096;
  CHECK(!vsmmu::validTableStorage(t));
  t.pa = 0xe00000000ull;
  CHECK(!vsmmu::validTableStorage(t));
  t.pa = 0x9c300000ull;
  CHECK(!vsmmu::validTableStorage(t));
  testram::bind();
}

// The same check on pad1's gap16 shape under kernel A (16 GiB: banks 2 + 6 + 8): dram-size = 0x400000000, so base + size =
// 0x480000000; the window is the high bank [0x880000000, 0xc00000000) and the adopted runs sit inside the low outside span
// [0x89d80000, 0xd7e00000) (vm_outside_last_phys), a bitmap: the kept-DMA hole at 0xd4e00000 and the gaps between runs are not RAM.
static bool gap16Managed(uint64_t pa)
{
  if (pa >= 0x880000000ull && pa < 0xc00000000ull) return true;
  static const uint64_t runs[][2] = {{0x89d80000ull, 0x89e00000ull}, {0x89e00000ull, 0x9b000000ull}, {0x9ee00000ull, 0xa3400000ull},
                                     {0xbd980000ull, 0xd4e00000ull}, {0xd5200000ull, 0xd7e00000ull}};
  for (const auto &r : runs)
    if (pa >= r[0] && pa < r[1]) return true;
  return false;
}

static void testTableStorageUnderGap16Top()
{
  using namespace pianovideo;
  const uint64_t savedBase = gDramBase, savedSize = gDramSize, savedLast = vm_last_phys, savedOutside = vm_outside_last_phys;
  gDramBase = 0x80000000ull;
  gDramSize = 0x400000000ull;
  vm_last_phys = 0xc00000000ull;
  vm_outside_last_phys = 0xd7e00000ull;
  gKernelModel = gap16Managed;
  pageManagedHook = [](uint64_t pa) { return gap16Managed(pa); };
  std::vector<uint64_t> mem(vsmmu::kMaxSessionTablePages * 512);
  vsmmu::Tables t;
  t.cpu = mem.data();
  const uint64_t top = 0xc00000000ull, tableBytes = uint64_t(vsmmu::kTablePages) * 4096;
  // The old top (base + size = 0x480000000) is below the whole window: every window table is refused.
  dramTopHook = []() { return gDramBase + gDramSize; };
  t.pa = 0xbff000000ull;
  CHECK(dramTop() == 0x480000000ull && arenaPagePa(t.pa) && !vsmmu::validTableStorage(t));
  // The gate's top is the window end: the highest managed PA + 1.
  dramTopHook = []() { return pianoram::gate().top; };
  CHECK(dramTop() == top && !pianoram::gateWhy(pianoram::PaGate{dramTop()}, 36));
  // A table 16 MiB short of the top fits, and so does one that ends exactly at the top.
  CHECK(vsmmu::validTableStorage(t));
  t.pa = top - tableBytes;
  CHECK(vsmmu::validTableStorage(t));
  // One that starts below the top and crosses it is refused, as are one at the top and one past it.
  for (uint64_t pa : {top - tableBytes + 4096, top - 4096, top, top + 4096}) {
    t.pa = pa;
    CHECK(!vsmmu::validTableStorage(t));
  }
  // The largest session table ending at the top fits; one page later does not.
  t.pageCount = vsmmu::kMaxSessionTablePages;
  t.pa = top - uint64_t(t.pageCount) * 4096;
  CHECK(vsmmu::validTableStorage(t));
  t.pa += 4096;
  CHECK(!vsmmu::validTableStorage(t));
  t.pageCount = vsmmu::kTablePages;
  // An adopted low run is RAM below the top (a table inside it passes); a table that reaches the kept-DMA hole or a gap between
  // runs does not, though it starts below the top.
  t.pa = 0x9ee00000ull;
  CHECK(vsmmu::validTableStorage(t));
  t.pa = 0xd4e00000ull - tableBytes;
  CHECK(vsmmu::validTableStorage(t));
  t.pa = 0xd4e00000ull - 4096;
  CHECK(!vsmmu::validTableStorage(t));
  t.pa = 0x9b000000ull - 4096;
  CHECK(!vsmmu::validTableStorage(t));
  t.pa = 0x1c00000ull;   // a device page
  CHECK(!vsmmu::validTableStorage(t));
  gKernelModel = nullptr;
  gDramBase = savedBase;
  gDramSize = savedSize;
  vm_last_phys = savedLast;
  vm_outside_last_phys = savedOutside;
  testram::bind();
}

// The owner's own file when it is on this Mac: the real pin, the real headers.
static void testRealFirmware()
{
  const char *path = std::getenv("VIDEO_HOST_FW");
  if (!path || !*path) {
    std::printf("PianoVideo bring-up host tests: the owner's vpu35_4v.mbn not given (VIDEO_HOST_FW): its check skipped\n");
    return;
  }
  FILE *f = std::fopen(path, "rb");
  if (!f) {
    std::printf("PianoVideo bring-up host tests: %s not readable: its check skipped\n", path);
    return;
  }
  std::vector<uint8_t> bytes;
  uint8_t chunk[65536];
  for (size_t n; (n = std::fread(chunk, 1, sizeof chunk, f)) > 0;) bytes.insert(bytes.end(), chunk, chunk + n);
  std::fclose(f);
  Model m;
  m.image = bytes;
  WriteLog log;
  Ops<Model> ops(m, log);
  FwState st;
  Firmware<Ops<Model>> fw(ops, st);   // the real pin
  CHECK(fw.check(bytes.data(), bytes.size()) == kOk && st.pinOk == 1);
  CHECK(st.mdt.relocatable && st.span <= kCarveoutBytes && st.loadable > 0 && st.metaBytes > 0 && st.metaBytes < 64 * 1024);
  uint64_t stored = 0;
  for (unsigned i = 0; i < st.mdt.count; ++i)
    if (st.mdt.segment[i].load) stored += st.mdt.segment[i].file_size;
  std::printf("PianoVideo bring-up host tests: the owner's vpu35_4v.mbn: pin ok; %s; %llu bytes to store\n",
              m.lines.empty() ? "" : m.lines.back().c_str() + 10, (unsigned long long)stored);
}


// E6 on the real Bringup over the register/DMA model: an 8K layout is two runs (non-pixel in HIGH, pixel in LOW). prepareLayout would
// build it from the stream's coded size once the geometry caps move; here the layout is built directly (Wide8k.h) and leaseLayout
// does the rest of prepareSession: the runs, the backing, the lease. Both runs are mapped through the one bank, both are released by
// retireArena and by a teardown, a half-placed layout releases its first run, and the high-only table refuses the layout with
// nothing opened with the firmware.
static int leaseResident(Run &x)
{
  Bringup<Model> &b = *x.b;
  b.sessionRefused = false;
  if (!b.leaseLayout(x.mem)) return kErrNoMemory;
  if (const int rc = b.checkFault()) return rc;
  if (!b.mapArena(x.mem)) return kErrSmmu;
  b.hw.cleanToPoc(b.tables.cpu, b.tables.pageCount * 4096);
  if (!vsmmu::tlbSync(b.ops, b.plan.cb()) || !vsmmu::globalSync(b.ops)) return kErrSmmu;
  return b.checkFault();
}

static void testTwoRunSession()
{
  using namespace wide8k;
  for (bool refused : {false, true}) {
    Run x;
    x.m->f.rungTableRefused = refused;
    x.m->sparseArena = true;
    CHECK(x.go() == kOk && x.b->dmaHeld && x.b->firstHfi && x.b->retireArena(x.mem) == kOk && x.m->arenaFrees == 1);
    CHECK(build(x.mem.layout, kAvc) && x.mem.layout.split);
    const uint32_t total = x.mem.layout.arenaBytes();
    const auto resident4k = [&]() {
      x.mem.selection.hevc = true; x.mem.selection.avcWidth = 3840; x.mem.selection.avcHeight = 2176; x.mem.selection.bitdepth = 10;
      CHECK(x.b->prepareResidentSession(x.mem) == kOk && x.mem.layout.base == session::kArenaBase && !x.mem.layout.split);
    };
    if (refused) {
      // HIGH-only: the two-run layout is refused before any allocation or hardware write; nothing is held, nothing opened.
      const unsigned writes = x.m->writes, reads = x.b->ops.reads, attempts = x.m->arenaAttempts, allocs = x.m->dmaAllocs, reclaims = x.m->reclaims;
      CHECK(leaseResident(x) == kErrNoMemory && x.b->sessionRefused && !x.mem.arena.arena && !x.b->quarantineReason);
      CHECK(x.m->writes == writes && x.b->ops.reads == reads && x.m->arenaAttempts == attempts && x.m->dmaAllocs == allocs && x.m->reclaims == reclaims);
      CHECK(x.m->fw.session == 0 && x.m->refusedIova == x.mem.layout.arenaBytes() && x.b->arenasLive() == 0 && x.b->dmaHeld);
      CHECK(x.b->arenaIova.usedMib(false) == 0 && x.b->arenaIova.usedMib(true) == 0);
      resident4k();   // the core is intact: a 4K session places as ever
      CHECK(x.b->retireArena(x.mem) == kOk);
      quiet(*x.m, "two-run session: high-only table");
      continue;
    }
    // A half-placed layout: the pixel run finds no room (LOW held), the non-pixel run is released again; nothing allocated.
    {
      ArenaIova &iova = x.b->arenaIova;
      CHECK(iova.take(session::kArenaIovaBytes) == session::kArenaBase && iova.take(session::kLowIovaBytes) == kIovaLowBase &&
            iova.release(session::kArenaBase, session::kArenaIovaBytes));
      const unsigned writes = x.m->writes, attempts = x.m->arenaAttempts;
      CHECK(leaseResident(x) == kErrNoMemory && x.b->sessionRefused && !x.mem.arena.arena && x.b->arenasLive() == 0);
      CHECK(iova.usedMib(false) == 0 && iova.usedMib(true) == 1446 && x.m->refusedIova == total);
      CHECK(x.m->writes == writes && x.m->arenaAttempts == attempts && x.m->fw.session == 0);
      CHECK(iova.release(kIovaLowBase, session::kLowIovaBytes) && iova.usedMib(true) == 0);
      x.m->refusedIova = 0;
    }
    // Placed: run 0 (non-pixel) first in HIGH, run 1 (pixel) in LOW. Both mapped through the one bank, under both streams.
    CHECK(build(x.mem.layout, kAvc) && leaseResident(x) == kOk && !x.b->sessionRefused);
    const Layout &l = x.mem.layout;
    CHECK(l.split && l.base == session::kArenaBase && l.base2 == kIovaLowBase && x.mem.arena.arenaBytes == total && x.m->refusedIova == 0);
    CHECK(l.runBytes(0) == 964u * kMiB && l.runBytes(1) == 956u * kMiB);
    CHECK(x.b->arenaIova.usedMib(false) == 964 && x.b->arenaIova.usedMib(true) == 956 && x.b->arenasLive() == 1);
    CHECK(x.b->arenaAt(l.base) && x.b->arenaAt(l.base + l.runBytes(0) - 1) && x.b->arenaAt(l.base2) && x.b->arenaAt(l.base2 + l.runBytes(1) - 1));
    CHECK(!x.b->arenaAt(l.base + l.runBytes(0)) && !x.b->arenaAt(l.base2 + l.runBytes(1)) && !x.b->arenaAt(kIovaBase));
    uint64_t pa = 0;
    for (unsigned i = 0; i < l.used; ++i) {
      const Buffer &b = l.buf[i];
      const uint64_t first = x.mem.arena.arenaPages[b.off / 4096], last = x.mem.arena.arenaPages[(b.off + b.capacity - 1) / 4096];
      CHECK(vsmmu::walk(x.b->tables, b.iova()) == first && vsmmu::walk(x.b->tables, b.iova() + b.capacity - 1) == last + (b.capacity - 1) % 4096);
      CHECK(x.m->translate(kStreamFirst, b.iova(), &pa) && pa == first);
      CHECK(x.m->translate(kStreamSecond, b.iova() + b.capacity - 1, &pa) && pa == last + (b.capacity - 1) % 4096);
      CHECK(!vsmmu::walk(x.b->tables, b.iova() + ((b.capacity + 16383) & ~16383u)));
    }
    unsigned live = 0, expected = 0;   // exactly the layout's pages in the window, and the UC region as ever
    for (unsigned i = 0; i < total / 4096; ++i) expected += l.mapped(i);
    for (uint64_t iova = session::kArenaBase; iova < kIovaLimit; iova += 4096) live += vsmmu::walk(x.b->tables, uint32_t(iova)) != 0;
    for (uint64_t iova = kIovaLowBase; iova < kIovaBase; iova += 4096) live += vsmmu::walk(x.b->tables, uint32_t(iova)) != 0;
    CHECK(live == expected && x.m->translate(kStreamFirst, kIovaBase, &pa) && pa == x.b->dma.pages[0]);
    CHECK(!x.b->quarantineReason && !x.b->rep.fsr && x.b->checkFault() == kOk);
    // Close: both runs unmapped, both reservations released, the lease gone; the same layout places again at the same bases.
    CHECK(x.b->retireArena(x.mem) == kOk && !x.mem.arena.arena && x.b->arenasLive() == 0 && x.m->arenaFrees == 2);
    CHECK(x.b->arenaIova.usedMib(false) == 0 && x.b->arenaIova.usedMib(true) == 0);
    for (unsigned i = 0; i < total / 4096; ++i) CHECK(vsmmu::walk(x.b->tables, x.mem.layout.iovaAt(i * 4096)) == 0);
    CHECK(x.m->translate(kStreamFirst, kIovaBase, &pa) && pa == x.b->dma.pages[0]);
    CHECK(build(x.mem.layout, kAvc) && leaseResident(x) == kOk && x.mem.layout.base == session::kArenaBase && x.mem.layout.base2 == kIovaLowBase);
    // A teardown with the session live releases both runs too.
    CHECK(x.b->teardown(&x.mem) == kOk && x.b->arenaIova.usedMib(false) == 0 && x.b->arenaIova.usedMib(true) == 0 && x.b->arenasLive() == 0);
    CHECK(x.m->arenaFrees == 3 && !x.mem.arena.arena);
    quiet(*x.m, "two-run session");
  }
}

// Diagnostic only: mapArena's refusal names why. One case per buildArena branch (and the backing check) on the real Bringup over the
// two-run layout; each asserts the exact V4 note, the page cases the page index and PA, and a clean map afterwards.
static void testArenaMapRefusalNotes()
{
  using namespace wide8k;
  Run x;
  x.m->sparseArena = true;
  CHECK(x.go() == kOk && x.b->retireArena(x.mem) == kOk);
  CHECK(build(x.mem.layout, kAvc) && x.mem.layout.split && leaseResident(x) == kOk);
  Layout &l = x.mem.layout;
  Bringup<Model> &b = *x.b;
  const uint32_t total = l.arenaBytes();
  const auto refusals = [&](size_t from) {
    std::vector<std::string> out;
    for (size_t i = from; i < x.m->lines.size(); ++i)
      if (x.m->lines[i].rfind("V4 arena map refused", 0) == 0 || x.m->lines[i].rfind("managed-check", 0) == 0) out.push_back(x.m->lines[i]);
    return out;
  };
  const auto note = [&](const char *reason, unsigned index, uint64_t pa, uint32_t arenaBytes) {
    char t[200];
    std::snprintf(t, sizeof t, "V4 arena map refused: reason %s index %u pa %#llx arena-bytes %u layout-bytes %u", reason, index,
                  (unsigned long long)pa, unsigned(arenaBytes), unsigned(total));
    return std::string(t);
  };
  const auto refused = [&](const std::string &expect, const char *what) {
    const size_t from = x.m->lines.size();
    const bool mapped = b.mapArena(x.mem);
    const auto got = refusals(from);
    const bool ok = !mapped && got.size() == 1 && got[0] == expect;
    if (!ok) {
      std::printf("  arena map refusal %s: mapped %d, %zu note(s), wanted \"%s\", got \"%s\"\n", what, int(mapped), got.size(),
                  expect.c_str(), got.empty() ? "" : got[0].c_str());
      ++failures;
    }
  };
  CHECK(refusals(0).empty() && b.mapArena(x.mem));
  {   // backing: a backing of another size than the layout
    x.mem.arena.arenaBytes -= 4096;
    refused(note("backing", 0, 0, total - 4096), "backing");
    x.mem.arena.arenaBytes += 4096;
  }
  {   // layout: the tables do not hold it
    const unsigned pc = b.tables.pageCount;
    b.tables.pageCount = 0;
    refused(note("layout", 0, 0, total), "layout");
    b.tables.pageCount = pc;
  }
  {   // slots: more buffers than slots
    const unsigned used = l.used;
    l.used = session::kSlots + 1;
    refused(note("slots", session::kSlots + 1, 0, total), "slots");
    l.used = used;
  }
  {   // placement: a buffer off the 16 KiB grid
    l.buf[1].off += 4096;
    refused(note("placement", 1, 0, total), "placement");
    l.buf[1].off -= 4096;
  }
  {   // guard: the last buffer and its guard end past the layout
    const unsigned n = l.used - 1;
    l.buf[n].capacity += 4u << 20;
    refused(note("guard", n, 0, total), "guard");
    l.buf[n].capacity -= 4u << 20;
  }
  {   // run-cross: the last buffer of run 0 reaches over the run boundary with its guard
    unsigned n = 0;
    for (unsigned i = 0; i < l.used; ++i)
      if (l.buf[i].off < l.split && l.buf[i].off >= l.buf[n].off) n = i;
    const uint32_t saved = l.buf[n].capacity;
    l.buf[n].capacity = l.split - l.buf[n].off - 16383;
    refused(note("run-cross", n, 0, total), "run-cross");
    l.buf[n].capacity = saved;
  }
  {   // unmanaged: a firmware page in the middle of the arena
    const unsigned n = l.used / 2;
    const unsigned page = l.buf[n].off / 4096 + (l.buf[n].capacity > 4096 ? 1 : 0);
    const uint64_t saved = x.mem.arena.arenaPages[page], bad = testram::kFirmwarePages[0];
    x.mem.arena.arenaPages[page] = bad;
    char dram[80];
    std::snprintf(dram, sizeof dram, "managed-check: dram-top %#llx", (unsigned long long)dramTop());
    const size_t from = x.m->lines.size();
    CHECK(!b.mapArena(x.mem));
    const auto got = refusals(from);
    CHECK(got.size() == 2 && got[0] == note("unmanaged", page, bad, total) && got[1] == dram);
    CHECK(bad && page && page != l.buf[0].off / 4096 && page < total / 4096 - 1);
    x.mem.arena.arenaPages[page] = saved;
  }
  {   // walk: a page whose address the descriptor cannot hold reads back another (the IOVA stands in the pa field)
    const unsigned n = l.used / 2;
    const unsigned page = l.buf[n].off / 4096;
    const uint64_t saved = x.mem.arena.arenaPages[page], high = (1ull << 48) + 0x1000;
    x.mem.arena.arenaPages[page] = high;
    pageManagedHook = [](uint64_t pa) { return pa == (1ull << 48) + 0x1000 || testram::pageManaged(pa); };
    refused(note("walk", page, l.iovaAt(page * 4096), total), "walk");
    x.mem.arena.arenaPages[page] = saved;
    testram::bind();
  }
  // Everything restored: the same arena maps again with no refusal note.
  const size_t from = x.m->lines.size();
  CHECK(b.mapArena(x.mem) && refusals(from).empty());
  CHECK(b.retireArena(x.mem) == kOk);
  quiet(*x.m, "arena map refusal notes");
}

int main()
{
  testram::bind();
  decodeQuiet = 0;  // These qualification cases inspect the detailed readbacks.
  testPowerCycles();
  testPowerAhbOff();
  testPowerFaults();
  testPowerFoundRequestedOn();
  testPllFoundRunning();
  testPllFoundAtOpp();
  testPowerOffWarnings();
  testMmcxFloor();
  testSharedVotes();
  testNoCmdDb();
  testFirmwarePas();
  testCpuLpiTimeoutCleanup();
  testFirmwareRefusals();
  testFirmwareScmFailures();
  testNativeStartup();
  testNativeEvidenceFailures();
  testNativePlatformLifecycle();
  testNativeStartupFailures();
  testV3SepFault();
  testDecodeArenaTeardown();
  testV5DemandLifetime();
  testSessionArenaPressure();
  testIovaRungFallback();
  testPixelBank();
  testEncoderPixelBank();
  testEncoderReconFault();
  testEncoderArenaMatrix();
  testTwoRunSession();
  testArenaMapRefusalNotes();
  testNativeQuarantine();
  testResidentSleepResume();
  testRestart();
  testStopNotProven();
  testRestartLimits();
  testQueues();
  testPackets();
  testRpmhPieces();
  testSmmuPieces();
  testTableStorageUnderBankSumTop();
  testTableStorageUnderGap16Top();
  testRealFirmware();
  if (failures) {
    std::printf("PianoVideo bring-up host tests: %d failed\n", failures);
    return 1;
  }
  std::printf("PianoVideo bring-up host tests: all passed\n");
  return 0;
}
