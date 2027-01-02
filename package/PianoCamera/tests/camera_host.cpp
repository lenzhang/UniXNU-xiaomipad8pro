// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// Upstream portions and adaptations are recorded in UPSTREAM.hardening-1228.
// Host tests of PianoCamera's portable parts against a board model:
//   - the clock controllers and CAMSS with their gates (a load or store to CAMCC without GCC's camera AHB, to the MCLK controller
//     without its AHB, to CCI0 or a CSID/TFE without TITAN_TOP and their clocks, to QUP2 SE1 without its clocks: a "stall", a
//     failure); branches, RCGs, the TITAN_TOP GDSC, the MCLK PLL; TLMM with open-drain bus lines whose pull-ups need the sensor's
//     vddio; PMIC LDOs over a SPMI observer and RPMh VRM votes; cmd-db; the SMMU's groups;
//   - CCI0 executing its queues against the rear sensor, and a bit-level I2C slave per bus (16-bit register pointer) that answers only
//     when its sensor is powered, clocked and out of reset long enough;
//   - level 1: loads only, the gates respected, what is reported; level 2 per sensor and bus: the chip ID, the drivers' order and
//     waits, every rail at its exact voltage in HPM, and after power-down every register and rail exactly as found; failures at each
//     step (a missing sensor, a wrong ID, a rail at another voltage, a failed vote, a GDSC that stays off, a stuck bus, a stop step),
//     each powered down cleanly; the refusals (nothing stored); the allowlist; the CCI's packing, errors and recovery;
//   - the sensor tables' header (generated from data/camera by the build) against data/camera/MANIFEST's counts.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../PianoKeyboard -I<gen> camera_host.cpp -o /tmp/camera_host && /tmp/camera_host
#include "CameraPower.h"
#include "CameraRpmh.h"
#include "CameraSurvey.h"
#include "CameraStream.h"
#include "CameraPlan.h"
#include "CameraIsp.h"
#include "PianoCameraABI.h"
#include "CameraTables.h"
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "../../include/tests/PianoRamFixture.h"

using namespace pianocamera;
// The modelled probed DRAM top of the 24 GB unit (IMPL-WP3): what the SMMU window's PaGate OAS gate reaches for; the kext
// passes gDramBase + gDramSize, the tests pass this.
constexpr uint64_t kDramTop = 0xe00000000ull;
static int failures;
#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                   \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// --------------------------------------------------------------------------------------------------------- the I2C slave
struct Slave {
  uint8_t address = 0x10;
  std::map<uint16_t, uint8_t> reg;
  uint16_t pointer = 0;
  bool sdaLow = false, sclLow = false, masterSda = true, masterScl = true, lastSda = true, lastScl = true;
  enum { idle, addr, ackAddr, wr, ackWr, rd, rdAck, ignore } st = idle;
  int bits = 0, wbytes = 0;
  uint8_t shift = 0, byte = 0;
  bool reading = false, masterAck = false, present = true;
  unsigned writes = 0, starts = 0, acks = 0;
  // faststart's injections: a sensor whose register address does not advance within a write (every value lands in the first
  // register), or one that refuses a fourth value in one write (no acknowledge; the driver's own writes have three at most).
  bool noAutoIncrement = false, nackFourthValue = false;
  std::function<bool()> ready;
  bool sda() const { return masterSda && !sdaLow; }
  bool scl() const { return masterScl && !sclLow; }
  void load()
  {
    byte = reg.count(pointer) ? reg[pointer] : 0;
    ++pointer;
    sdaLow = !(byte & 0x80);
  }
  void rising()
  {
    if (st == addr || st == wr) {
      shift = uint8_t(shift << 1 | (sda() ? 1 : 0));
      ++bits;
    } else if (st == rdAck) {
      masterAck = !sda();
    }
  }
  void falling()
  {
    switch (st) {
    case addr:
      if (bits == 8) {
        if ((shift >> 1) == address && present && ready && ready()) {
          st = ackAddr;
          reading = shift & 1;
          sdaLow = true;
          ++acks;
        } else {
          st = ignore;
        }
      }
      break;
    case ackAddr:
      sdaLow = false;
      if (reading) {
        st = rd;
        bits = 0;
        load();
      } else {
        st = wr;
        bits = 0;
        shift = 0;
        wbytes = 0;
      }
      break;
    case wr:
      if (bits == 8) {
        if (wbytes == 0) pointer = uint16_t(shift << 8);
        else if (wbytes == 1) pointer = uint16_t(pointer | shift);
        else if (wbytes >= 5 && nackFourthValue) {
          st = ignore;
          break;
        } else {
          reg[pointer] = shift;
          if (!noAutoIncrement) ++pointer;
          ++writes;
        }
        ++wbytes;
        st = ackWr;
        sdaLow = true;
      }
      break;
    case ackWr:
      sdaLow = false;
      st = wr;
      bits = 0;
      shift = 0;
      break;
    case rd:
      if (++bits < 8) sdaLow = !((byte >> (7 - bits)) & 1);
      else {
        sdaLow = false;
        st = rdAck;
      }
      break;
    case rdAck:
      if (masterAck) {
        st = rd;
        bits = 0;
        load();
      } else {
        st = ignore;
        sdaLow = false;
      }
      break;
    default: break;
    }
  }
  void update()
  {
    const bool s = sda(), c = scl();
    if (c && lastScl && lastSda && !s) {
      st = addr;
      bits = 0;
      shift = 0;
      ++starts;
    } else if (c && lastScl && !lastSda && s) {
      st = idle;
    } else if (c && !lastScl) {
      rising();
    } else if (!c && lastScl) {
      falling();
    }
    lastSda = sda();
    lastScl = scl();
  }
};

// ---------------------------------------------------------------------------------------------------------- the board
struct PmicLdo {
  uint8_t sid, page, subtype = 0x31;
  uint16_t mv = 1800;
  uint8_t mode = 0x05, en = 0;
  int apid;
};

struct Board {
  std::map<uint64_t, uint32_t> r;   // every register's value
  std::vector<std::string> violations;
  uint64_t now = 0;
  unsigned loads = 0, stores = 0, quietStores = 0, cciStarts = 0;
  // injections
  bool titanStuck = false, rearAbsent = false, frontAbsent = false, sdaStuck = false, pllNoLock = false;
  bool ignoreMclkRcgN = false;   // the 24 MHz MCLK RCG's ~(N-M) store does not hold
  bool requireMxc = false, mxcVoted = false;   // CAMCC stalls without MXC (the tablet's case is unknown: the strict model)
  uint16_t rearId = 0x38e1, frontId = 0x5632;
  int vrmFail = -1, vrmEnableTimeout = -1, vrmDisableFailure = -1, wrongMv = -1;
  uint16_t wrongMvValue = 0;
  bool noCmdDb[kRailCount] = {};
  // PMIC
  std::vector<PmicLdo> ldo;
  // timing
  int64_t at[32];
  enum { tRearVddd, tRearVdda, tRearVddio, tRearAfvdd, tRearMclk, tRearReset, tFrontVddio, tFrontDvdd, tFrontAvdd, tFrontMclk,
         tFrontReset, tRearResetLow, tRearMclkOff, tRearVdddOff, tRearVddaOff, tFrontResetLow, tFrontMclkOff, tFrontRailOff };
  Slave rearSlave, frontSlave;
  // CCI
  std::vector<uint32_t> queue[2];
  std::vector<uint32_t> readFifo;
  enum class FocusFault { none, nack, timeout, noReset, moveTimeout };
  FocusFault focusFault = FocusFault::none;
  bool focusStuck = false, focusNoHalt = false;
  unsigned focusTraffic = 0, sensorAfterFocusFault = 0, focusRecoveries = 0;
  unsigned focusDac = 0, focusReads = 0;
  std::vector<std::vector<uint8_t>> focusWrites;
  std::vector<uint64_t> focusWriteAt;
  unsigned railVotes = 0;
  std::vector<std::string> vrmLog;
  // Level 3: CAMCC PLL0, the CAMSS blocks, the SMMU, the frame buffer, the frames.
  bool pll0NoLock = false, csidResetStuck = false, sensorMute = false, framePadded = false, dmaFail = false;
  bool wmStopStuck = false;
  unsigned extraLines = 0;   // a frame longer than the mode by this many lines (an overflow)
  bool mm1On = false;
  // The tablet's rules (tabletC1/tabletC3): an MCLK RCG on the XO has a root and its branch runs only while GCC's camera XO branch
  // is enabled (inferred from c2r/c2f, 2026-11-12); a BUF_DONE set at once at stream-on, before any frame (a stale bit).
  bool mclkNeedsCameraXo = false, mclkNeedsTitan = false, staleBufDoneAtStart = false, staleSeen = false, bufDoneAtRdiStart = false;
  unsigned smmuStores = 0;
  // The order of the power-down's events (the teardown check): "wm off", "rdi stop", "smmu sync", "camnoc off", "hf axi off",
  // "mm1 off", "titan off", "mxc off".
  std::vector<std::string> events;
  long lastEvent(const char *what) const
  {
    for (size_t i = events.size(); i-- > 0;)
      if (events[i] == what) return long(i);
    return -1;
  }
  // The pixel path (CameraPix.h): each sensor's full CSID and TFE, the TFE's power domain, PLL and clocks. The address update is
  // modelled as a shadow (one armed target, consumed by the next frame; a frame without one is not written).
  bool pixGdscStuck = false, pixPllNoLock = false, pixNoBufDone = false, pixCsidResetStuck = false, pixArmed = false, pixRupPending = false;
  unsigned pixSpot = 0;                 // a small lamp (3 % of the picture), this many percent of the scene's light when in focus; 0: none
  bool pixCeilingLamp = false;          // overlay a Y=255 ceiling LED disc + halo at (x=62%, y=22%, r=7%) on NV12 output
  uint32_t pixArmedY = 0, pixArmedC = 0, pixActiveGain[3] = {68, 68, 68};   // the gains latched by the last register update (G, B, R)
  unsigned pixFramesWritten = 0, pixFramesDropped = 0, pixRearmed = 0;
  uint64_t pixNextFrameAt = 0;
  uint32_t pixTint[2] = {1024, 1024};   // the scene's red and blue relative to green (Q10) as the sensor sees it
  std::vector<uint32_t> pixTargets;     // the Y address (>> 8) of every frame written
  uint8_t pixLast[3] = {};              // the last frame's Y, Cb, Cr
  // The rear lens for autofocus: with pixLensPeak >= 0 the luma carries a 4-pixel texture whose amplitude falls off with the
  // distance of the actuator's code from it (none within 25 ms of a move: the lens is travelling).
  int pixLensPeak = -1;
  int pixCornerPeak = -1;   // the top left ninth of the picture is in focus at this code instead
  unsigned pixLensWidth = 90, pixLensAmp = 60, pixLastAmp = 0;
  uint64_t memPa = 0x880000000ull, tablePa = 0x8f0000000ull;
  static constexpr uint64_t sharedPa = 0x890000000ull;
  std::vector<uint8_t> mem;
  std::vector<uint8_t> sharedMem;
  std::vector<uint64_t> tableMem;
  std::vector<uint32_t> aupFifo;   // the write master's latched addresses (address >> 8)
  bool rupPending = false;
  uint64_t nextFrameAt = 0;
  struct PllTrace {
    unsigned writes = 0, clears = 0;
  } clocks[4]; // MCLK, CAMCC PLL0, TFE0 and TFE1
  unsigned framesWritten = 0, framesDropped = 0, smmuFaults = 0, allocs = 0, frees = 0, cleans = 0, invalidates = 0;
  unsigned rgb[8][4];              // the colour bars: each band's value per Bayer position (10 bits)
  // The scene: 0 the flat grey 300 + position (exposure and gain ignored); else a lit scene whose value above the black level (64)
  // is scene * exposure * gain / 1x / 1000 (at most 1023), with the controls a frame late (they apply at the next frame).
  uint64_t scene[2] = {0, 0};      // rear, front
  uint64_t sceneEg[2] = {0, 0};    // exposure x gain / 1x as latched for the frame being written
  unsigned sceneEgSet[2] = {0, 0};
  bool rejectLiveControl = false;
  bool sceneBlack = false;         // no light at all: the black level whatever the controls
  unsigned highlightColumns = 0;  // optional bright patch on the left, under the same controls
  uint64_t highlightScene = 0;
  unsigned mains = 0, latchedLines = 0;
  double modulation = 0;
  // Independently integrate a full-amplitude sinusoid over the previous frame's shutter.
  // The starting phase advances across the sensor rows and with simulated time.
  void latchLamp(bool rear)
  {
    if (!mains) return;
    const auto &regs = rear ? rearSlave.reg : frontSlave.reg;
    const uint32_t e = rear ? (regs.at(0x0202) << 8 | regs.at(0x0203))
                            : (regs.at(0x3500) << 16 | regs.at(0x3501) << 8 | regs.at(0x3502));
    const double cycles = (latchedLines ? latchedLines : e) * double(kFrameUs) * 2 * mains / (1e6 * (rear ? 4288 : 2820));
    modulation = std::sin(M_PI * cycles) / (M_PI * cycles);
    latchedLines = e;
  }
  double light(bool rear, unsigned row) const
  {
    return 1 + modulation * std::cos(4 * M_PI * mains * (now + double(row) * kFrameUs / (rear ? 4288 : 2820)) / 1e6);
  }
  uint64_t controlsEg(bool rear) const
  {
    const Slave &s = rear ? rearSlave : frontSlave;
    auto at = [&](uint16_t a) -> uint64_t { return s.reg.count(a) ? s.reg.at(a) : 0; };
    if (rear) return (at(0x0202) << 8 | at(0x0203)) * (at(0x0204) << 8 | at(0x0205)) / 32;
    return (at(0x3500) << 16 | at(0x3501) << 8 | at(0x3502)) * (at(0x3508) << 8 | at(0x3509)) / 256;
  }

  Board()
  {
    for (unsigned b = 0; b < 8; ++b)
      for (unsigned p = 0; p < 4; ++p) rgb[b][p] = 64 + 100 * b + 20 * p;
    for (auto &x : at) x = -1;
    // GCC: the AHB/XO branches on (their reset state), the AXI ones off.
    for (uint32_t o : {kGccCameraAhb, kGccCameraXo, kGccMclkAhb}) r[kGcc + o] = 0x1;
    for (uint32_t o : {kGccCameraHfAxi, kGccCameraSfAxi, kGccQmipNrt, kGccQmipRt, kGccQmipCmd}) r[kGcc + o] = 0x80000000u;
    r[kGcc + kGccQup2Vote] = 0;
    for (uint32_t o : {kGccQup2MAhb, kGccQup2SAhb, kGccQup2Core, kGccQup2Core2x, kGccQup2S1}) r[kGcc + o] = 0x80000000u;
    r[kGcc + kGccQup2S1Rcg] = 0x80000000u;
    // CAMCC: everything off, TITAN_TOP collapsed with other wait values.
    for (const Reg &g : kCcGdscs) {
      r[kCamCc + g.off] = 0x00222001;
      r[kCamCc + g.off + 4] = kGdscCfgDownDone;
    }
    for (const Reg &b : kCcBranches) r[kCamCc + b.off] = 0x80000000u;
    for (const Reg &c : kCcRcgs) {
      r[kCamCc + c.off] = 0x80000000u;
      r[kCamCc + c.off + 4] = 0;
    }
    r[kCamCc + kCcSlowAhbRcg + 4] = 0x0000020f;   // found on a PLL source: level 2 must switch it to the XO and back
    for (unsigned n = 0; n < kMclkCount; ++n) {
      r[kMclkCc + mclkRcg(n)] = 0x80000000u;
      for (uint32_t o : {kRcgCfg, kRcgM, kRcgN, kRcgD}) r[kMclkCc + mclkRcg(n) + o] = 0;
      r[kMclkCc + mclkBranch(n)] = 0x80000000u;
    }
    for (uint32_t o = 0; o <= 0x30; o += 4) r[kMclkCc + kMclkPll + o] = 0;
    r[kCamCc + kCcCci0Rcg + kRcgM] = r[kCamCc + kCcCci0Rcg + kRcgN] = r[kCamCc + kCcCci0Rcg + kRcgD] = 0;
    r[kMclkCc + kMclkSleep] = 0x1;
    // TLMM: the DT's sleep states (reset/enable output low with pull-down, MCLK pins in their function with pull-down), the buses
    // as GPIO inputs; egpio present on the pins that have it, owned by another processor on one of them.
    auto pin = [&](unsigned gpio, uint32_t cfg, uint32_t io) {
      r[tlmmCfg(gpio)] = cfg;
      r[tlmmIo(gpio)] = io;
    };
    pin(6, 0x201 | kTlmmEgpioPresent | kTlmmEgpioEnable, 0);
    pin(7, 0x201 | kTlmmEgpioPresent, 0);
    pin(175, 0x201 | kTlmmEgpioPresent | kTlmmEgpioEnable, 0);
    pin(176, 0x201 | kTlmmEgpioPresent | kTlmmEgpioEnable, 0);
    pin(90, 1u << 2 | 1u << 6 | 1, 0);
    pin(93, 1u << 2 | 1, 0);
    pin(115, 0x1, 0);
    pin(116, 0x1, 0);
    pin(4, 1u << 6 | kTlmmEgpioPresent | kTlmmEgpioEnable, 0);
    pin(5, 1u << 6 | kTlmmEgpioPresent | kTlmmEgpioEnable, 0);
    // CCI0
    r[kCci0 + kCciHwVersion] = 0x20000000;
    // SMMU: 64 groups (stage 1 supported), 83 banks, NUMPAGENDXB 6 (128 global pages, then the banks); 40-bit output, 4 KiB tables
    r[kSmmu + 0x20] = 64 | 1u << 30;
    r[kSmmu + 0x24] = 6u << 28 | 83;   // the tablet's (PianoVideo's survey: 128 pages, 83 banks)
    r[kSmmu + 0x28] = 2u << 4 | 1u << 12;
    r[kSmmu] = 0x002d0406;             // c1's SCR0 (USFCFG set: an unmatched stream faults)
    // The pixel path's branches and sources off, its PLLs unconfigured.
    for (const pix::TfeFacts &t : pix::kTfe) {
      for (uint32_t o : t.branch) r[kCamCc + o] = 0x80000000u;
      r[kCamCc + t.rcg] = 0x80000000u;
      r[kCamCc + t.rcg + 4] = 0;
      for (uint32_t o = 0; o <= 0x30; o += 4) r[kCamCc + t.pll + o] = 0;
    }
    r[kCamCc + pix::kCamnocRtTfeMain[2]] = 0x80000000u;
    // Level 3's other CAMCC branches, PLL0 off
    for (uint32_t o : {kCcCamnocNrtAxi, kCcCamnocRtIfeLite, kCcQdssDebugXo}) r[kCamCc + o] = 0x80000000u;
    for (uint32_t o = 0; o <= 0x30; o += 4) r[kCamCc + kCcPll0 + o] = 0;
    // PMIC: the camera LDOs off; the CSIPHY ones on. L1I and L3I at the SM8550 page (0x40 + n - 1), the rest at 0xc0 + n.
    int apid = 100;
    for (unsigned i = 0; i < kRailCount; ++i) {
      const Rail &t = kRails[i];
      PmicLdo l{t.sid, t.sid == 8 ? ldoPageAlt(t.ldo) : ldoPage(t.ldo), 0x31, 1800, 0x05, 0, apid++};
      l.mv = t.voted ? 1504 : t.mv;
      l.en = t.voted ? 0 : 0x80;
      ldo.push_back(l);
    }
    rearSlave.reg[0x0000] = 0x38;
    rearSlave.reg[0x0001] = 0xe1;
    frontSlave.reg[0x300a] = 0x56;
    frontSlave.reg[0x300b] = 0x32;
    rearSlave.ready = [this] { return sensorReady(true); };
    frontSlave.ready = [this] { return sensorReady(false); };
  }

  // ------------------------------------------------------------------------------------------- derived state and gates
  uint32_t v(uint64_t pa) const
  {
    auto it = r.find(pa);
    return it == r.end() ? 0 : it->second;
  }
  bool running(uint64_t cbcr) const { return !(v(cbcr) & kCbcrClkOff); }
  bool titan() const { return v(kCamCc + kGdscTitanTop) & kGdscPwrOn; }
  bool railOn(unsigned i) const { return ldo[i].en & 0x80; }
  bool pinHigh(unsigned gpio) const
  {
    const uint32_t c = v(tlmmCfg(gpio)), io = v(tlmmIo(gpio));
    return pinFunction(c) == 0 && (c & kTlmmOe) && (io & kTlmmOut);
  }
  bool mclkRunning(unsigned n) const { return running(kMclkCc + mclkBranch(n)); }
  bool sensorReady(bool rear) const
  {
    if (rear) {
      if (rearAbsent) return false;
      return railOn(kRailRearVddd) && railOn(kRailRearVddio) && pinHigh(175) && mclkRunning(1) && pinHigh(6) && at[tRearReset] >= 0 &&
             int64_t(now) >= at[tRearReset] + 10000;
    }
    if (frontAbsent) return false;
    return railOn(kRailFrontVddio) && railOn(kRailFrontDvdd) && pinHigh(176) && mclkRunning(4) && pinHigh(7) && at[tFrontReset] >= 0 &&
           int64_t(now) >= at[tFrontReset] + 20000;
  }
  bool inRange(uint64_t pa, uint64_t base, uint64_t bytes) const { return pa >= base && pa < base + bytes; }
  bool camssRange(uint64_t pa) const
  {
    for (const Block &b : kBlocks)
      if (inRange(pa, b.pa, 0x1000)) return true;
    if (pixBlock(pa) >= 0) return true;
    return inRange(pa, kCci0, kCci0Bytes) || inRange(pa, kTfeLite0, kTfeLiteBytes) || inRange(pa, csiphyBase(1), kCsiphyBytes) ||
           inRange(pa, csiphyBase(4), kCsiphyBytes);
  }
  // 0/1: the full CSID of TFE 0/1; 2/3: TFE 0/1 itself; -1: neither.
  int pixBlock(uint64_t pa) const
  {
    for (int n = 0; n < 2; ++n) {
      if (inRange(pa, pix::kTfe[n].csid, pix::kCsidFullBytes)) return n;
      if (inRange(pa, pix::kTfe[n].tfe, pix::kTfeFullBytes)) return 2 + n;
    }
    return -1;
  }
  bool pixGdscOn(unsigned n) const { return v(kCamCc + pix::kTfe[n].gdsc) & kGdscPwrOn; }
  bool pixPllRunning(unsigned n) const
  {
    const uint64_t p = kCamCc + pix::kTfe[n].pll;
    return (v(p) & kPllLockDet) && (v(p) & kPllOutctrl) && (v(p + kPllOpmode) & 1u) && (v(p + kTaycanUserCtl) & kPllOutputs) == kPllOutputs;
  }
  bool pixWmEnabled() const
  {
    for (const pix::TfeFacts &t : pix::kTfe)
      if ((v(t.tfe + pix::wm(pix::kWmFdY)) | v(t.tfe + pix::wm(pix::kWmFdC))) & pix::kWmEnable) return true;
    return false;
  }
  // Whether an access to pa would complete on the real bus: every block's register access with its block's clocks, its power
  // domain and the votes under them held.
  const char *gate(uint64_t pa) const
  {
    if (inRange(pa, kCamCc, kCamCcBytes) && !gccClockOn(v(kGcc + kGccCameraAhb))) return "CAMCC without GCC's camera AHB";
    if (inRange(pa, kCamCc, kCamCcBytes) && requireMxc && !mxcVoted) return "CAMCC without MXC";
    if (camssRange(pa) && requireMxc && !mxcVoted) return "a CAMSS block without CAMCC's domains (MXC)";
    if (inRange(pa, kMclkCc, kMclkCcBytes) && !gccClockOn(v(kGcc + kGccMclkAhb))) return "the MCLK controller without its AHB";
    const bool camAhb = gccClockOn(v(kGcc + kGccCameraAhb)) && titan() && running(kCamCc + kCcCamTopAhb);
    if (inRange(pa, kCci0, kCci0Bytes) && !(camAhb && running(kCamCc + kCcCci0))) return "CCI0 unpowered or unclocked";
    if (const int block = pixBlock(pa); block >= 0) {
      const pix::TfeFacts &t = pix::kTfe[block & 1];
      if (block < 2) return camAhb && running(kCamCc + pix::kCsidBranch) ? nullptr : "a full CSID unpowered or unclocked";
      if (!(camAhb && pixGdscOn(block & 1) && running(kCamCc + t.branch[0]) && running(kCamCc + t.branch[2])))
        return "a TFE without its power domain, main clock or fast AHB";
      if (pa - t.tfe >= 0x6000 && !(running(kCamCc + t.branch[1]) && running(kCamCc + t.branch[3])))
        return "a TFE image module without the Bayer clocks";
      return nullptr;
    }
    for (const Block &b : kBlocks)
      if (inRange(pa, b.pa, 0x1000) && !(camAhb && running(kCamCc + b.branch))) return "a CAMSS block unpowered or unclocked";
    if (inRange(pa, kTfeLite0, kTfeLiteBytes) && !(camAhb && running(kCamCc + kCcIfeLite) && running(kCamCc + kCcIfeLiteAhb)))
      return "TFE-lite0 unpowered or unclocked";
    if (inRange(pa, kCsidLite0, 0x1000) && !running(kCamCc + kCcIfeLiteCphyRx)) return "CSID-lite0 without its PHY RX clock";
    for (unsigned n : {1u, 4u})
      if (inRange(pa, csiphyBase(n), kCsiphyBytes) && !(camAhb && running(kCamCc + csiphyBranch(n)) && running(kCamCc + csiTimerBranch(n))))
        return "a CSIPHY unpowered or unclocked";
    if (inRange(pa, kQup2Se1, 0x4000)) return "QUP2 SE1 (never clocked in this model)";
    return nullptr;
  }

  // ------------------------------------------------------------------------------------------------- loads and stores
  uint32_t rd(uint64_t pa)
  {
    ++loads;
    if (const char *g = gate(pa)) {
      violations.push_back(std::string("load stalled: ") + g);
      return 0xffffffffu;
    }
    if (inRange(pa, kTlmm, 0x200000) && (pa & 0xfff) == 4) return ioValue(pa);
    for (const pix::TfeFacts &t : pix::kTfe) {
      if (pa == t.csid) return 0x90800000u;   // HW_VERSION
      if (pa == t.tfe) return 0x90800001u;
    }
    if (pa == kCci0 + cciReadData(kCciMaster)) {
      if (readFifo.empty()) return 0;
      const uint32_t w = readFifo.front();
      readFifo.erase(readFifo.begin());
      r[kCci0 + cciReadLevel(kCciMaster)] = uint32_t(readFifo.size());
      return w;
    }
    return v(pa);
  }
  uint32_t ioValue(uint64_t pa)
  {
    const unsigned gpio = unsigned((pa - kTlmm) / kTlmmStride);
    uint32_t io = v(pa) & kTlmmOut;
    bool level = false;
    if (gpio == 4 || gpio == 5 || gpio == 115 || gpio == 116) {
      level = line(gpio);
    } else {
      const uint32_t c = v(tlmmCfg(gpio));
      level = (c & kTlmmOe) && (v(pa) & kTlmmOut);
    }
    return io | (level ? kTlmmIn : 0);
  }
  bool ourLow(unsigned gpio) const
  {
    const uint32_t c = v(tlmmCfg(gpio));
    return pinFunction(c) == 0 && (c & kTlmmOe) && !(v(tlmmIo(gpio)) & kTlmmOut);
  }
  bool pulled(unsigned gpio) const
  {
    const bool front = gpio == 4 || gpio == 5;
    const bool supply = front ? railOn(kRailFrontVddio) : railOn(kRailRearVddio);
    return supply || (v(tlmmCfg(gpio)) & kTlmmPullMask) == 3;
  }
  bool line(unsigned gpio)
  {
    Slave &s = (gpio == 4 || gpio == 5) ? frontSlave : rearSlave;
    const bool sda = gpio == 4 || gpio == 115;
    if (sda && sdaStuck) return false;
    return pulled(gpio) && !ourLow(gpio) && !(sda ? s.sdaLow : s.sclLow);
  }
  void syncSlave(bool front)
  {
    Slave &s = front ? frontSlave : rearSlave;
    const unsigned sda = front ? 4 : 115, scl = front ? 5 : 116;
    if (pinFunction(v(tlmmCfg(sda))) != 0) return;   // CCI owns the rear pins
    s.masterSda = pulled(sda) && !ourLow(sda) && !(sdaStuck && front);
    s.masterScl = pulled(scl) && !ourLow(scl);
    s.update();
  }
  // The table pages lie apart in physical memory, as the allocator gives them: a page of something else after each.
  uint64_t tablePagePa(uint32_t off) const { return tablePa + 2ull * (off & ~4095u); }
  const uint64_t *tableAt(uint64_t pa) const
  {
    const uint64_t at = pa - tablePa;
    return pa < tablePa || at % 8192 || at / 2 + 4096 > tableMem.size() * 8 ? nullptr : tableMem.data() + at / 16;
  }
  // Our window is live: the camera stream's group valid and translating through a bank with translation on and our table.
  bool windowLive() const
  {
    const unsigned groups = v(kSmmu + 0x20) & 0xffu, pages = 1u << (((v(kSmmu + 0x24) >> 28) & 7u) + 1);
    for (unsigned i = 0; i < groups; ++i) {
      const uint32_t smr = v(kSmmu + 0x800 + 4 * i);
      if (!(smr & 0x80000000u) || (smr & 0x7fffu) != kCamStream) continue;
      const uint32_t s2cr = v(kSmmu + 0xc00 + 4 * i);
      const uint64_t cb = kSmmu + uint64_t(pages + (s2cr & 0xffu)) * 4096;
      const uint64_t ttbr = uint64_t(v(cb + 0x20)) | uint64_t(v(cb + 0x24) & 0xffffu) << 32;
      return ((s2cr >> 16) & 3u) == 0 && (v(cb) & 1u) && ttbr == tablePa;
    }
    return false;
  }
  bool wmEnabled() const { return (v(kTfeLite0 + kWm0 + kWmCfg) & kWmEnable) || pixWmEnabled(); }
  bool cameraNocUp() const
  {
    return mm1On && (v(kGcc + kGccCameraHfAxi) & kCbcrEnable) && running(kCamCc + kCcCamnocRtAxi);
  }
  // The apps SMMU as the hypervisor presents it (c1: IDR0 0x4c017e7f, stage 1 only): a store of a configuration it does not have
  // aborts (c3rp/c3r: the free group's S2CR 0x0300006e written back, "Unhandled implementation specific error"); the TLB
  // maintenance of the camera's stream needs the camera NoC (the camera TBU: inferred, the conservative rule).
  void smmuStore(uint32_t off, uint32_t value)
  {
    ++smmuStores;
    const uint32_t idr0 = v(kSmmu + 0x20), idr1 = v(kSmmu + 0x24);
    const unsigned banks = idr1 & 0xffu, pages = 1u << (((idr1 >> 28) & 7u) + 1);
    char why[160] = {};
    if (off >= 0xc00 && off < 0xc00 + 4 * 128) {
      const uint32_t type = (value >> 16) & 3u;
      if (type == 3 || (type == 0 && (value & 0xffu) >= banks))
        std::snprintf(why, sizeof why, "SMMU abort: S2CR %u := %08x (bank %u of %u)", (off - 0xc00) / 4, value, value & 0xffu, banks);
    } else if (off >= 0x1000 && off < 0x1000 + 4 * 128) {
      const uint32_t type = (value >> 16) & 3u;
      if (type == 1 ? !(idr0 & (1u << 30)) : !(idr0 & (1u << 29)))
        std::snprintf(why, sizeof why, "SMMU abort: CBAR %u := %08x (a context type this SMMU lacks)", (off - 0x1000) / 4, value);
    } else if (off == 0x68 || off == 0x70 || (off >= pages * 4096 && ((off & 0xfff) == 0x618 || (off & 0xfff) == 0x7f0))) {
      if (!cameraNocUp()) std::snprintf(why, sizeof why, "SMMU TLB maintenance (%#x) without the camera NoC voted and clocked", off);
      if (off == 0x70) events.push_back("smmu sync");
    }
    if (why[0]) {
      violations.push_back(why);
      return;
    }
    r[kSmmu + off] = value;
  }
  void wr(uint64_t pa, uint32_t value)
  {
    ++stores;
    if (const char *g = gate(pa)) {
      violations.push_back(std::string("store stalled: ") + g);
      return;
    }
    // BSD-2-Clause-Patent, adapted from drivers/soc/camera/tests/camera_host.cpp (n61/NOTICE-full-antiband-1227.md).
    const uint64_t bases[] = {kMclkCc + kMclkPll, kCamCc + kCcPll0, kCamCc + pix::kTfe[0].pll, kCamCc + pix::kTfe[1].pll};
    for (unsigned n = 0; n < 4; ++n) {
      const uint64_t p = bases[n];
      if (pa == p && (v(p) & kPllResetN) && !(value & kPllResetN)) ++clocks[n].clears;
      if (pa < p + 0x10 || pa > p + 0x28) continue;
      if (!n && pa == p + kPllRivianUserCtl) continue;
      if (n && pa == p + kTaycanUserCtl && !((value ^ v(pa)) & ~kPllOutputs) && ((value | v(pa)) & kPllOutputs))
        continue;  // output gating, no divider change
      ++clocks[n].writes;
      if (v(p) & kPllResetN) violations.push_back("PLL configured while RESET_N high");
    }
    if (inRange(pa, kSmmu, kSmmuBytes)) return smmuStore(uint32_t(pa - kSmmu), value);
    if (wmStopStuck && pa == kTfeLite0 + kWm0 + kWmCfg && !(value & kWmEnable)) return;
    if (pa == kTfeLite0 + kWm0 + kWmCfg && !(value & kWmEnable) && wmEnabled()) events.push_back("wm off");
    if (pa == kCsidLite0 + kCsidRdiCtrl && !(value & 1u) && (v(pa) & 1u)) events.push_back("rdi stop");
    if (pa == kCsidLite0 + kCsidRstCmd) events.push_back("csid reset");
    for (unsigned n : {1u, 4u}) {
      if (pa != csiphyBase(n) + kCsiphyTableCommon + 5 * 4 || value || !v(pa)) continue;
      events.push_back("phy off");
      const auto &regs = (n == 1 ? rearSlave : frontSlave).reg;
      const auto stream = regs.find(0x0100);
      if (stream != regs.end() && (stream->second & 1) && sensorReady(n == 1))
        violations.push_back("PHY disabled before sensor stream-off or sensor reset");
    }
    if ((pa == kGcc + kGccCameraHfAxi || pa == kCamCc + kCcCamnocRtAxi) && !(value & kCbcrEnable) && (v(pa) & kCbcrEnable)) {
      events.push_back(pa == kGcc + kGccCameraHfAxi ? "hf axi off" : "camnoc off");
      if (wmEnabled()) violations.push_back("the camera NoC's clock off while the write master is enabled");
      if (windowLive()) violations.push_back("the camera NoC's clock off while the SMMU window is live");
    }
    if (inRange(pa, kTlmm, 0x200000)) {
      const unsigned gpio = unsigned((pa - kTlmm) / kTlmmStride);
      if ((pa & 0xfff) == 4) value &= kTlmmOut;
      const bool wasHigh[2] = {pinHigh(6), pinHigh(7)};
      const bool mclkWas[2] = {mclkRunning(1), mclkRunning(4)};
      (void)mclkWas;
      r[pa] = value;
      if ((gpio == 4 || gpio == 5 || gpio == 115 || gpio == 116) && pinFunction(v(tlmmCfg(gpio))) == 0 && (v(tlmmCfg(gpio)) & kTlmmOe) &&
          (v(tlmmIo(gpio)) & kTlmmOut))
        violations.push_back("an I2C line driven high");
      if (gpio == 175 && pinHigh(175) && at[tRearVdda] < 0) at[tRearVdda] = int64_t(now);
      if (gpio == 175 && !pinHigh(175) && at[tRearVdda] >= 0 && at[tRearVddaOff] < 0) at[tRearVddaOff] = int64_t(now);
      if (gpio == 176 && pinHigh(176) && at[tFrontAvdd] < 0) at[tFrontAvdd] = int64_t(now);
      if (gpio == 6 && pinHigh(6) && !wasHigh[0]) at[tRearReset] = int64_t(now);
      if (gpio == 6 && !pinHigh(6) && wasHigh[0]) at[tRearResetLow] = int64_t(now);
      if (gpio == 7 && pinHigh(7) && !wasHigh[1]) at[tFrontReset] = int64_t(now);
      if (gpio == 7 && !pinHigh(7) && wasHigh[1]) at[tFrontResetLow] = int64_t(now);
      if (gpio == 4 || gpio == 5) syncSlave(true);
      if (gpio == 115 || gpio == 116) syncSlave(false);
      return;
    }
    if (inRange(pa, kCci0, kCci0Bytes)) return cciWrite(uint32_t(pa - kCci0), value);
    if (inRange(pa, kCsidLite0, kCsidLiteBytes)) return csidWrite(uint32_t(pa - kCsidLite0), value);
    if (const int block = pixBlock(pa); block >= 0) {
      const pix::TfeFacts &t = pix::kTfe[block & 1];
      if (block < 2) return pixCsidWrite(unsigned(block), uint32_t(pa - t.csid), value);
      if ((pa == t.tfe + pix::wm(pix::kWmFdY) || pa == t.tfe + pix::wm(pix::kWmFdC)) && !(value & pix::kWmEnable) && (v(pa) & pix::kWmEnable))
        events.push_back("pix wm off");
      r[pa] = value;
      return;
    }
    for (unsigned n = 0; n < 2; ++n) {
      const pix::TfeFacts &t = pix::kTfe[n];
      const uint64_t p = kCamCc + t.pll, g = kCamCc + t.gdsc;
      if (pa == p || pa == p + kPllOpmode) {
        r[pa] = value;
        const uint32_t mode = v(p), op = v(p + kPllOpmode);
        const bool lock = (mode & kPllResetN) && (op & 1u) && v(p + kTaycanL) == pix::kTfePllL && v(p + kTaycanAlpha) == pix::kTfePllAlpha &&
                          v(p + kTaycanConfigCtl) == kPll0ConfigCtl && mxcVoted && !pixPllNoLock;
        r[p] = (mode & ~kPllLockDet) | (lock ? kPllLockDet : 0);
        return;
      }
      if (pa == g) {
        const bool wasOn = pixGdscOn(n);
        r[pa] = value;
        if (!(value & kGdscCollapse) && titan() && !pixGdscStuck) {
          r[pa] |= kGdscPwrOn;
          r[pa + 4] = kGdscCfgUpDone;
        } else {
          if (wasOn) {
            events.push_back("tfe gdsc off");
            if (pixWmEnabled()) violations.push_back("a TFE's power domain collapsed with its write masters enabled");
            if (running(kCamCc + t.branch[0])) violations.push_back("a TFE's power domain collapsed with its main clock running");
            for (auto it = r.begin(); it != r.end();) it = inRange(it->first, t.tfe, pix::kTfeFullBytes) ? r.erase(it) : std::next(it);
          }
          r[pa] &= ~kGdscPwrOn;
          r[pa + 4] = (value & kGdscCollapse) ? kGdscCfgDownDone : 0;
        }
        return;
      }
    }
    if (pa == kCamCc + kCcPll0 || pa == kCamCc + kCcPll0 + kPllOpmode) {
      r[pa] = value;
      const uint64_t p = kCamCc + kCcPll0;
      const uint32_t mode = v(p), op = v(p + kPllOpmode);
      const bool lock = (mode & kPllResetN) && (op & 1u) && v(p + kTaycanL) == kPll0LVal && v(p + kTaycanConfigCtl) == kPll0ConfigCtl &&
                        mxcVoted && !pll0NoLock;
      r[p] = (mode & ~kPllLockDet) | (lock ? kPllLockDet : 0);
      return;
    }
    // CBCRs, GDSCs, RCGs, the PLL: by address.
    const uint64_t g = kCamCc + kGdscTitanTop;
    if (pa == g) {
      const bool wasOn = titan();
      r[pa] = value;
      const bool on = !(value & kGdscCollapse) && running(kCamCc + kCcGdscClk) && !titanStuck;
      if (on) {
        r[pa] |= kGdscPwrOn;
        r[pa + 4] = kGdscCfgUpDone;
      } else {
        if (wasOn) {
          events.push_back("titan off");
          if (wmEnabled()) violations.push_back("TITAN_TOP collapsed with the write master enabled");
          if (windowLive()) violations.push_back("TITAN_TOP collapsed while the SMMU window is live");
          resetCamss();   // collapsed: CSID, TFE and CSIPHY registers lose their state
        }
        r[pa] &= ~kGdscPwrOn;
        r[pa + 4] = (value & kGdscCollapse) ? kGdscCfgDownDone : 0;
        if (!(value & kGdscCollapse)) {
          // stays off: the branches under it stop
        }
      }
      return;
    }
    if (isCbcr(pa)) {
      const bool mclk1 = pa == kMclkCc + mclkBranch(1), mclk4 = pa == kMclkCc + mclkBranch(4);
      const bool was = running(pa);
      // A hardware-gated branch (HW_CTL) reads CLK_OFF set while idle, enabled or not (the tablet's GCC AHB branches).
      r[pa] = (value & ~kCbcrClkOff) | (branchCanRun(pa, value) && !(value & kCbcrHwCtl) ? 0 : kCbcrClkOff);
      if (mclk1 && running(pa) && !was) at[tRearMclk] = int64_t(now);
      if (mclk1 && !running(pa) && was) at[tRearMclkOff] = int64_t(now);
      if (mclk4 && running(pa) && !was) at[tFrontMclk] = int64_t(now);
      if (mclk4 && !running(pa) && was) at[tFrontMclkOff] = int64_t(now);
      return;
    }
    if (isRcgCmd(pa)) {
      // The update completes at once, if the configured source runs (a CAMCC PLL0 output: only with PLL0 locked, outputs on).
      const unsigned src = rcgSource(v(pa + kRcgCfg));
      bool camcc = false;   // level 3's sources only (level 2's found-on-a-PLL slow AHB keeps its old model)
      for (const L3Rcg &l : kL3Rcgs) camcc = camcc || pa == kCamCc + (l.off ? l.off : kCcCsi1TimerRcg) || pa == kCamCc + kCcCsi4TimerRcg;
      camcc = camcc || pa == kCamCc + pix::kCsidRcg;
      uint32_t x = (value & kRcgUpdate) && camcc && src >= 1 && src <= 3 && !pll0Running() ? value : value & ~kRcgUpdate;
      for (unsigned n = 0; n < 2; ++n)   // a TFE source switched to its PLL's even output: only with that PLL running
        if (pa == kCamCc + pix::kTfe[n].rcg && (value & kRcgUpdate) && src == 6 && !pixPllRunning(n)) x = value;
      if ((value & kRcgRootEn) && !(inRange(pa, kMclkCc, kMclkCcBytes) && src == 0 && !mclkXo())) x &= ~kRcgRootOff;
      else x |= kRcgRootOff;
      r[pa] = x;
      return;
    }
    if (pa == kMclkCc + kMclkPll || pa == kMclkCc + kMclkPll + 4) {
      r[pa] = value;
      const uint32_t mode = v(kMclkCc + kMclkPll), op = v(kMclkCc + kMclkPll + 4);
      const bool lock = (mode & 4u) && (op & 1u) && v(kMclkCc + kMclkPll + kPllRivianL) == 0x32 &&
                        v(kMclkCc + kMclkPll + 0x1c) == 0x12000000 && !pllNoLock && mclkXo();
      r[kMclkCc + kMclkPll] = (mode & ~kPllLockDet) | (lock ? kPllLockDet : 0);
      return;
    }
    if (ignoreMclkRcgN && pa == kMclkCc + mclkRcg(1) + kRcgN) return;
    r[pa] = value;
  }
  bool isCbcr(uint64_t pa) const
  {
    for (uint32_t o : {kGccCameraAhb, kGccCameraXo, kGccMclkAhb, kGccCameraHfAxi})
      if (pa == kGcc + o) return true;
    for (const Reg &b : kCcBranches)
      if (pa == kCamCc + b.off) return true;
    for (uint32_t o : {kCcCamnocNrtAxi, kCcCamnocRtIfeLite, kCcQdssDebugXo, pix::kCamnocRtTfeMain[2]})
      if (pa == kCamCc + o) return true;
    for (const pix::TfeFacts &t : pix::kTfe)
      for (uint32_t o : t.branch)
        if (pa == kCamCc + o) return true;
    for (unsigned n = 0; n < kMclkCount; ++n)
      if (pa == kMclkCc + mclkBranch(n)) return true;
    return false;
  }
  bool isRcgCmd(uint64_t pa) const
  {
    for (const Reg &c : kCcRcgs)
      if (pa == kCamCc + c.off) return true;
    for (const pix::TfeFacts &t : pix::kTfe)
      if (pa == kCamCc + t.rcg) return true;
    for (unsigned n = 0; n < kMclkCount; ++n)
      if (pa == kMclkCc + mclkRcg(n)) return true;
    return false;
  }
  bool branchCanRun(uint64_t pa, uint32_t value) const
  {
    if (!(value & kCbcrEnable)) return false;
    // A branch under TITAN_TOP runs only with it powered; the MCLK branch at 24 MHz only with the PLL locked.
    if (pa == kCamCc + kCcCamTopAhb || pa == kCamCc + kCcCci0) return titan();
    if (pa == kMclkCc + mclkBranch(1) && rcgSource(v(kMclkCc + mclkRcg(1) + 4)) == 3)
      return v(kMclkCc + kMclkPll) & kPllLockDet;
    for (unsigned n = 0; n < kMclkCount; ++n)   // an MCLK from the XO (and the MCLK PLL's reference): GCC's camera XO (the tablet's)
      if (pa == kMclkCc + mclkBranch(n) && !mclkXo()) return false;
    // The pixel path's: a TFE's own branches only with its power domain on and their source running (its PLL's even output).
    for (unsigned n = 0; n < 2; ++n) {
      const pix::TfeFacts &t = pix::kTfe[n];
      for (unsigned i = 0; i < pix::kTfeBranches; ++i) {
        if (pa != kCamCc + t.branch[i]) continue;
        if (!titan() || (i < 4 && !pixGdscOn(n))) return false;
        if (i == 2 || i == 3) return true;   // the fast AHB branches: the shared AHB source
        const unsigned src = rcgSource(v(kCamCc + t.rcg + kRcgCfg));
        return src == 0 || (src == 6 && pixPllRunning(n));
      }
    }
    if (pa == kCamCc + pix::kCamnocRtTfeMain[2]) return titan();
    // Level 3's branches: under TITAN_TOP, and only with their source running (a PLL0 output needs PLL0).
    if (inRange(pa, kCamCc, kCamCcBytes))
      if (const uint32_t rcg = rcgOfBranch(uint32_t(pa - kCamCc))) {
        if (!titan()) return false;
        const unsigned src = rcgSource(v(kCamCc + rcg + kRcgCfg));
        return src == 0 || (src <= 3 && pll0Running());
      }
    return true;
  }
  static uint32_t rcgOfBranch(uint32_t off)
  {
    switch (off) {
    case kCcCsiphy1: case kCcCsiphy4: case kCcIfeLiteCphyRx: case kCcCsidCsiphyRx: return kCcCphyRxRcg;
    case kCcCsid: return kCcCsidRcg;
    case kCcCsi1Timer: return kCcCsi1TimerRcg;
    case kCcCsi4Timer: return kCcCsi4TimerRcg;
    case kCcCamnocRtAxi: case kCcCamnocNrtAxi: return kCcCamnocRtAxiRcg;
    case kCcIfeLite: case kCcCamnocRtIfeLite: return kCcIfeLiteRcg;
    case kCcIfeLiteCsid: return kCcIfeLiteCsidRcg;
    case kCcIfeLiteAhb: return kCcSlowAhbRcg;
    case kCcCamTopFastAhb: return kCcFastAhbRcg;
    case kCcQdssDebugXo: return kCcXoRcg;
    default: return 0;
    }
  }
  // An MCLK runs from the XO only with GCC's camera XO (mclkNeedsCameraXo: c2f) and TITAN_TOP up (mclkNeedsTitan: c2fx of
  // 2026-11-13, the minimal path with the camera XO on, did not run MCLK4; c3f's path with TITAN_TOP and CAMCC's domains did).
  bool mclkXo() const
  {
    return (!mclkNeedsCameraXo || (v(kGcc + kGccCameraXo) & kCbcrEnable)) && (!mclkNeedsTitan || titan());
  }
  bool pll0Running() const
  {
    const uint64_t p = kCamCc + kCcPll0;
    return (v(p) & kPllLockDet) && (v(p) & kPllOutctrl) && (v(p + kPllOpmode) & 1u) && (v(p + kTaycanUserCtl) & kPllOutputs) == kPllOutputs;
  }

  // ------------------------------------------------------------------------------------------------- level 3's CAMSS
  void resetCamss()
  {
    for (auto it = r.begin(); it != r.end();) {
      const uint64_t pa = it->first;
      const bool camss = inRange(pa, kCsidLite0, kCsidLiteBytes) || inRange(pa, kTfeLite0, kTfeLiteBytes) ||
                         inRange(pa, csiphyBase(1), kCsiphyBytes) || inRange(pa, csiphyBase(4), kCsiphyBytes) || pixBlock(pa) >= 0;
      it = camss ? r.erase(it) : std::next(it);
    }
    aupFifo.clear();
    rupPending = false;
    nextFrameAt = 0;
    pixArmed = pixRupPending = false;
    pixNextFrameAt = 0;
  }
  // ------------------------------------------------------------------------------------------- the CSIDs' interrupt lines
  // Edge triggered, as the device tree says: a status raised under its mask drives the line, and only its rise is an interrupt. The
  // CLEAR words are staged; IRQ_CMD applies them. A line nobody cleared stays high and never interrupts again.
  std::function<void(unsigned)> interrupt;   // the GIC: the line's handler
  bool lineHigh[kCsidIrqCount] = {};
  unsigned irqLose = 0, irqEdges[kCsidIrqCount] = {};   // (an injection: this many edges are not delivered)
  bool irqDead = false;                                 // (an injection: none is)
  void irqLevel(unsigned n)
  {
    const CsidIrqRegs &q = kCsidIrqs[n];
    const bool high = v(q.pa + q.topStatus) & v(q.pa + q.topMask);
    const bool rise = high && !lineHigh[n];
    lineHigh[n] = high;
    if (!rise) return;
    ++irqEdges[n];
    if (irqLose) --irqLose;
    else if (!irqDead && interrupt) interrupt(n);
  }
  // Status bits set by the hardware. TOP's bit for a sub-block follows that block's mask; without `line` it stays out of TOP.
  void irqRaise(unsigned n, uint32_t top, uint32_t buf, uint32_t path, bool line = true)
  {
    const CsidIrqRegs &q = kCsidIrqs[n];
    r[q.pa + q.topStatus] |= top;
    r[q.pa + q.bufStatus] |= buf;
    r[q.pa + q.pathStatus] |= path;
    if (line && (buf & v(q.pa + q.bufMask))) r[q.pa + q.topStatus] |= q.topBufDone;
    if (line && q.sofIrq && (path & v(q.pa + pix::kCsidIppMask))) r[q.pa + q.topStatus] |= pix::kCsidTopIpp;
    irqLevel(n);
  }
  void irqClear(unsigned n)
  {
    const CsidIrqRegs &q = kCsidIrqs[n];
    r[q.pa + q.topStatus] &= ~v(q.pa + q.topClear);
    r[q.pa + q.bufStatus] &= ~v(q.pa + q.bufClear);
    r[q.pa + q.pathStatus] &= ~v(q.pa + q.pathClear);
    irqLevel(n);
  }
  uint32_t errorBits = 0;       // (an injection: path error bits in the frame number errorAt, counted from 1)
  unsigned errorAt = 0;

  // ------------------------------------------------------------------------------------------- the pixel path's blocks
  void pixCsidWrite(unsigned n, uint32_t off, uint32_t value)
  {
    const pix::TfeFacts &t = pix::kTfe[n];
    const uint64_t c = t.csid;
    switch (off) {
    case pix::kCsidRstCmd:
      events.push_back("pix csid reset");
      if (!pixCsidResetStuck) irqRaise(n, pix::kCsidTopRstDone, 0, 0);
      pixArmed = pixRupPending = false;
      return;
    case pix::kCsidIrqCmd: return irqClear(n);
    case pix::kCsidRupAupSet:
      if (!(value & 1u)) return;
      if (v(c + pix::kCsidAupCmd) & pix::kCsidRupAupIpp) {   // the write masters' addresses become the next frame's
        if (pixArmed) ++pixRearmed;
        pixArmed = true;
        pixArmedY = v(t.tfe + pix::wm(pix::kWmFdY) + pix::kWmImageAddr);
        pixArmedC = v(t.tfe + pix::wm(pix::kWmFdC) + pix::kWmImageAddr);
        r[c + pix::kCsidAupCmd] = 0;
      }
      if (v(c + pix::kCsidRupCmd) & pix::kCsidRupAupIpp) {
        pixRupPending = true;
        r[c + pix::kCsidRupCmd] = 0;
      }
      return;
    case pix::kCsidIppCtrl:
      if (!(value & 1u) && (v(c + off) & 1u)) events.push_back("ipp stop");
      r[c + off] = value;
      return;
    default: r[c + off] = value; return;
    }
  }
  // The stream of TFE n: its sensor on, the PHY ready, the full CSID's RX and IPP port as the plan writes them (the CFA order the
  // sensor sends with its orientation), every clock, the TFE's modules and both write masters on, the camera NoC up.
  bool pixStreamReady(unsigned n) const
  {
    const pix::TfeFacts &t = pix::kTfe[n];
    const bool rear = n == 0;
    const unsigned phy = rear ? 1 : 4;
    const Slave &sl = rear ? rearSlave : frontSlave;
    auto it = sl.reg.find(0x0100);
    const bool sensorOn = it != sl.reg.end() && (it->second & 1) && !sensorMute && sensorReady(rear) &&
                          (!rear || rcgSource(v(kMclkCc + mclkRcg(1) + kRcgCfg)) == 3);
    if (!titan() || !sensorOn || !pixGdscOn(n)) return false;
    for (uint32_t o : t.branch)
      if (!running(kCamCc + o)) return false;
    if (!running(kCamCc + pix::kCsidBranch) || !running(kCamCc + pix::kCsidRxBranch) || !running(kCamCc + kCcCamnocRtAxi) ||
        !(v(kGcc + kGccCameraHfAxi) & kCbcrEnable) || !mm1On || !phyReady(phy))
      return false;
    const unsigned flip = rear && sl.reg.count(0x0101) ? sl.reg.at(0x0101) & 3u : 0;
    const uint32_t bayer = rear ? pix::kRearBayerByFlip[flip] : uint32_t(kPianoCameraBGGR);
    const uint64_t c = t.csid, f = t.tfe;
    if (v(c + pix::kCsidRxCfg0) != csidRxCfg0(4, phy) || v(c + pix::kCsidIppCfg0) != pix::ippCfg0(true) || v(c + pix::kCsidIppCtrl) != 1 ||
        v(c + pix::kCsidIppPixStore) != 9 || v(c + pix::kCsidIppCamifFrameCfg) != pix::kIppCfa[bayer] << 24)
      return false;
    for (uint32_t o : {pix::kDemuxEn, pix::kWbEn, 0x7760u, pix::kCstEn, pix::kGlutEn})
      if (v(f + o) != 1) return false;
    return v(f + pix::wm(pix::kWmFdY)) == pix::kWmEnable && v(f + pix::wm(pix::kWmFdC)) == pix::kWmEnable;
  }
  uint8_t *dmaPixelPage(uint64_t pa)
  {
    if (pa >= memPa && pa + iova::kPageBytes <= memPa + mem.size())
      return mem.data() + (pa - memPa);
    // The shared pages are physically nonadjacent and in reverse order.
    if (pa >= sharedPa && pa < sharedPa + 2 * sharedMem.size() && (pa - sharedPa) % (2 * iova::kPageBytes) == 0)
      return sharedMem.data() + (sharedMem.size() - iova::kPageBytes - (pa - sharedPa) / 2);
    return nullptr;
  }
  void dmaFill(uint64_t bus, uint64_t bytes, uint8_t even, uint8_t odd)
  {
    while (bytes) {
      const uint64_t page = bus & ~0xfffull, n = std::min<uint64_t>(bytes, page + 4096 - bus);
      const uint64_t pa = smmuTranslate(page);
      if (uint8_t *dst = dmaPixelPage(pa)) {
        for (uint64_t i = 0; i < n; ++i) dst[(bus & 0xfff) + i] = ((bus + i) & 1) ? odd : even;
      } else {
        ++smmuFaults;
        if (pa) violations.push_back("a write master store outside the frame buffer");
      }
      bus += n;
      bytes -= n;
    }
  }
  void dmaFill4(uint64_t bus, uint64_t bytes, uint8_t high, uint8_t low)
  {
    while (bytes) {
      const uint64_t page = bus & ~0xfffull, n = std::min<uint64_t>(bytes, page + 4096 - bus);
      const uint64_t pa = smmuTranslate(page);
      if (uint8_t *dst = dmaPixelPage(pa)) {
        for (uint64_t i = 0; i < n; ++i) dst[(bus & 0xfff) + i] = ((bus + i) & 3) < 2 ? high : low;
      } else {
        ++smmuFaults;
        if (pa) violations.push_back("a write master store outside the frame buffer");
      }
      bus += n;
      bytes -= n;
    }
  }
  static uint8_t pixEncode(uint64_t linear)   // the tone curve the plan loads (the port's contrast), 10 bits in, 8 out
  {
    const uint32_t l = uint32_t(std::min<uint64_t>(linear, 1023)), seg = std::min(l / 16, 63u);
    const uint32_t a = pix::tone(seg, pix::kDefaultContrast), b = pix::tone(seg + 1, pix::kDefaultContrast);
    return uint8_t(std::min((a + (b - a) * (l - seg * 16) / 16) / 4, 255u));
  }
  // One NV12 frame of a flat scene into the armed slot: the scene under the sensor's controls of the frame before, the gains the
  // last register update latched (white balance x digital gain), the tone curve, full-range BT.601.
  void pixProduce(unsigned n)
  {
    const pix::TfeFacts &t = pix::kTfe[n];
    const bool rear = n == 0;
    uint32_t path = 0;
    if (pixRupPending) {
      path |= pix::kIppRupDone;
      pixRupPending = false;
      pixActiveGain[0] = v(t.tfe + pix::kWbGainG);
      pixActiveGain[1] = v(t.tfe + pix::kWbGainB);
      pixActiveGain[2] = v(t.tfe + pix::kWbGainR);
    }
    const unsigned si = rear ? 0 : 1;
    const uint64_t eg = sceneEgSet[si] ? sceneEg[si] : controlsEg(rear);
    latchLamp(rear);
    sceneEg[si] = controlsEg(rear);
    sceneEgSet[si] = 1;
    if (!pixArmed) {
      ++pixFramesDropped;
      irqRaise(n, 0, 0, path | pix::kIppEof);
      return;
    }
    pixArmed = false;
    const uint32_t cfg0 = v(t.tfe + pix::wm(pix::kWmFdY) + pix::kWmImageCfg0), width = cfg0 & 0xffffu, height = cfg0 >> 16;
    const uint32_t stride = v(t.tfe + pix::wm(pix::kWmFdY) + pix::kWmImageCfg2);
    const uint64_t raw = sceneBlack ? 0 : scene[si] ? std::min<uint64_t>(uint64_t(scene[si] * eg * light(rear, 0) / 1000), 959) : 236;   // above black, 10 bits
    const uint64_t green = raw * 1023 / 959;
    const int G = pixEncode(green * pixActiveGain[0] / 68), B = pixEncode(green * pixTint[1] / 1024 * pixActiveGain[1] / 68),
              R = pixEncode(green * pixTint[0] / 1024 * pixActiveGain[2] / 68);
    const int Y = (306 * R + 601 * G + 117 * B) / 1024;
    pixLast[0] = uint8_t(Y);
    pixLast[1] = uint8_t(std::clamp(128 + (-173 * R - 339 * G + 512 * B) / 1024, 0, 255));
    pixLast[2] = uint8_t(std::clamp(128 + (512 * R - 429 * G - 83 * B) / 1024, 0, 255));
    pixLastAmp = 0;
    if (rear && pixLensPeak >= 0 && (focusWriteAt.empty() || now - focusWriteAt.back() >= 25000)) {
      const int64_t d = int64_t(focusDac) - pixLensPeak, w2 = int64_t(pixLensWidth) * pixLensWidth;
      pixLastAmp = unsigned(std::min<int64_t>({int64_t(pixLensAmp) * w2 / (w2 + d * d), Y, 255 - Y}));
    }
    if (pixLastAmp)
      dmaFill4(uint64_t(pixArmedY) << 8, uint64_t(stride) * height, uint8_t(Y + pixLastAmp), uint8_t(Y - pixLastAmp));
    else
      dmaFill(uint64_t(pixArmedY) << 8, uint64_t(stride) * height, pixLast[0], pixLast[0]);
    if (pixCornerPeak >= 0) {
      const int64_t d = int64_t(focusDac) - pixCornerPeak, w2 = int64_t(pixLensWidth) * pixLensWidth;
      const unsigned amp = unsigned(std::min<int64_t>({int64_t(pixLensAmp) * w2 / (w2 + d * d), Y, 255 - Y}));
      for (unsigned row = 0; row < height / 3; ++row)
        dmaFill4((uint64_t(pixArmedY) << 8) + uint64_t(row) * stride, width / 3 & ~3u, uint8_t(Y + amp), uint8_t(Y - amp));
    }
    dmaFill(uint64_t(pixArmedC) << 8, uint64_t(stride) * (height / 2), pixLast[1], pixLast[2]);
    if (pixSpot) {   // out of focus its light spreads: down to 300 % as the lens leaves it
      const int64_t d = int64_t(focusDac) - pixLensPeak, w2 = int64_t(pixLensWidth) * pixLensWidth;
      const uint64_t percent = 300 + (pixSpot - 300) * w2 / (w2 + d * d);
      const uint8_t spot = pixEncode(std::min<uint64_t>(scene[si] * eg / 1000 * percent / 100, 959) * 1023 / 959);
      for (unsigned row = height * 40 / 100; row < height * 60 / 100; ++row)
        dmaFill((uint64_t(pixArmedY) << 8) + uint64_t(row) * stride + (width * 30 / 100 & ~1u), width * 15 / 100 & ~1u, spot, spot);
    }
    if (pixCeilingLamp && width >= 128 && height >= 64) {
      const uint64_t yBase = uint64_t(pixArmedY) << 8, cBase = uint64_t(pixArmedC) << 8;
      // Round ceiling LED disc (Y=255) at (x=62%, y=22%, r=7% of width -> col ~ 55..69%, row ~ 10..34%) plus green-clipped halo.
      const unsigned r0 = height * 2 / 100, r1 = height * 43 / 100;
      const unsigned c0 = (width * 50 / 100) & ~1u, c1 = (width * 74 / 100) & ~1u;
      const double cx = width * 0.62, cy = height * 0.22, rad = width * 0.07, halo = width * 0.11;
      for (unsigned row = r0; row < r1 && row < height; row += 2) {
        for (unsigned col = c0; col + 1 < c1 && col + 1 < width; col += 2) {
          const double dx = double(col) - cx, dy = double(row) - cy, d2 = dx * dx + dy * dy;
          if (d2 <= rad * rad) {
            for (unsigned dr = 0; dr < 2; ++dr) dmaFill(yBase + uint64_t(row + dr) * stride + col, 2, 255, 255);
            dmaFill(cBase + uint64_t(row / 2) * stride + col, 2, 128, 128);
          } else if (d2 <= halo * halo) {
            // Single-channel clipped halo (Y=212, Cb=112, Cr=104 -> G=242 > 235): rejected from AWB.
            for (unsigned dr = 0; dr < 2; ++dr) dmaFill(yBase + uint64_t(row + dr) * stride + col, 2, 212, 212);
            dmaFill(cBase + uint64_t(row / 2) * stride + col, 2, 112, 104);
          }
        }
      }
    }
    pixTargets.push_back(pixArmedY);
    ++pixFramesWritten;
    if (errorAt && pixFramesWritten == errorAt) path |= errorBits;
    irqRaise(n, 0, 0, path | pix::kIppEof);
    if (!pixNoBufDone) irqRaise(n, 0, pix::kCsidBufIppFd, 0);
  }
  void csidWrite(uint32_t off, uint32_t value)
  {
    const uint64_t c = kCsidLite0;
    switch (off) {
    case kCsidRstCmd:
      aupFifo.clear();
      if (!csidResetStuck) irqRaise(kCsidIrqLite, kCsidRstDone, 0, 0);
      return;
    case kCsidIrqCmd: return irqClear(kCsidIrqLite);
    case kCsidRdiCtrl:   // (an injection: a BUF_DONE left set when RDI0 starts, before any frame)
      if ((value & 1u) && bufDoneAtRdiStart) r[c + kCsidBufStatus] |= kCsidBufRdi0;
      r[c + off] = value;
      return;
    case kCsidRupAup:
      // Each write with the AUP bit latches the write master's address; the RUP bit takes effect at the next frame's start.
      if (value & kCsidAupRdi0) aupFifo.push_back(v(kTfeLite0 + kWm0 + kWmImageAddr));
      if (aupFifo.size() > 4) aupFifo.erase(aupFifo.begin());
      if (value & kCsidRupRdi0) rupPending = true;
      r[c + off] = value;
      return;
    default: r[c + off] = value; return;
    }
  }
  unsigned phyOf() const
  {
    const uint32_t cfg = v(kCsidLite0 + kCsidRxCfg0);
    return (cfg >> 20) ? (cfg >> 20) - 1 : 99;
  }
  bool phyReady(unsigned n) const
  {
    const uint64_t b = csiphyBase(n), cm = b + kCsiphyTableCommon;
    if (v(cm + 4 * 5) != 0xd5 || v(cm + 4 * 6) != 1 || v(cm + 4 * 7) != 2) return false;
    const uint8_t settle = csiphySettle(kSensors[n == 1 ? 0 : 1].linkHz, 400000000);
    for (const CsiphyLaneReg &e : kCsiphyLaneRegs) {
      if (e.kind == 7) continue;
      if (v(b + e.offset) != (e.kind == 2 ? settle : e.value)) {
        // a register written twice (0x094: 0x00, then 0x07) holds its last value: only the last entry per offset counts
        bool later = false;
        for (const CsiphyLaneReg *q = &e + 1; q < kCsiphyLaneRegs + sizeof kCsiphyLaneRegs / sizeof kCsiphyLaneRegs[0]; ++q)
          later = later || (q->offset == e.offset && q->kind != 7);
        if (!later) return false;
      }
    }
    return true;
  }
  bool streamReady() const
  {
    const unsigned n = phyOf();
    if (n != 1 && n != 4) return false;
    const bool rear = n == 1;
    const Slave &s = rear ? rearSlave : frontSlave;
    auto it = s.reg.find(0x0100);
    const bool sensorOn = it != s.reg.end() && (it->second & 1) && !sensorMute && sensorReady(rear) &&
                          (!rear || rcgSource(v(kMclkCc + mclkRcg(1) + kRcgCfg)) == 3);   // the rear streams only at 24 MHz
    const uint64_t c = kCsidLite0;
    const bool csid = v(c + kCsidRxCfg0) == csidRxCfg0(4, n) && (v(c + kCsidRdiCfg0) & kRdiCfg0Enable) && v(c + kCsidRdiCtrl) == 1 &&
                      running(kCamCc + kCcIfeLiteCsid) && running(kCamCc + kCcIfeLiteCphyRx);
    const bool wm = v(kTfeLite0 + kWm0 + kWmCfg) == (kWmEnable | kWmFrameMode) && running(kCamCc + kCcIfeLite) &&
                    running(kCamCc + kCcCamnocRtAxi) && (v(kGcc + kGccCameraHfAxi) & kCbcrEnable) && mm1On;
    return titan() && sensorOn && phyReady(n) && csid && wm;
  }
  // The SMMU for stream 0x1c00: 0 when the write faults.
  uint64_t smmuTranslate(uint64_t bus) const
  {
    const unsigned groups = v(kSmmu + 0x20) & 0xffu, pages = 1u << (((v(kSmmu + 0x24) >> 28) & 7u) + 1);
    for (unsigned i = 0; i < groups; ++i) {
      const uint32_t smr = v(kSmmu + 0x800 + 4 * i);
      if (!(smr & 0x80000000u) || ((smr ^ kCamStream) & 0x7fffu & ~((smr >> 16) & 0x7fffu))) continue;
      const uint32_t s2cr = v(kSmmu + 0xc00 + 4 * i), type = (s2cr >> 16) & 3u;
      if (type == 1) return bus;
      if (type != 0) return 0;
      const unsigned b = s2cr & 0xffu;
      const uint64_t cb = kSmmu + uint64_t(pages + b) * 4096;
      if (!(v(cb) & 1u)) return (v(kSmmu + 0x1800 + 4 * b) & 1u) ? bus : bus & 0xffffffffull;
      if (bus >> 32) return 0;
      const uint64_t ttbr = uint64_t(v(cb + 0x20)) | uint64_t(v(cb + 0x24) & 0xffffu) << 32;
      const uint64_t *l1Page = tableAt(ttbr);
      if (!l1Page) return 0;
      const uint64_t l1 = l1Page[(bus >> 30) & 3];
      if ((l1 & 3) != 3) return 0;
      const uint64_t *l2Page = tableAt(l1 & iova::kOutMask);
      if (!l2Page) return 0;
      const uint64_t l2 = l2Page[(bus >> 21) & 511];
      if ((l2 & 3) != 3) return 0;
      const uint64_t *l3Page = tableAt(l2 & iova::kOutMask);
      if (!l3Page) return 0;
      const uint64_t leaf = l3Page[(bus >> 12) & 511];
      return (leaf & 3) == 3 && (leaf >> 11 & 1) ? (leaf & iova::kOutMask) | (bus & 0xfff) : 0;   // Wi-Fi's window shares these addresses: a global leaf is no route
    }
    return 0;   // unmatched: USFCFG faults it
  }
  // A line of a frame through the SMMU, a 4 KiB page at a time.
  void dmaWrite(uint64_t bus, const uint8_t *from, uint64_t bytes)
  {
    while (bytes) {
      const uint64_t n = std::min<uint64_t>(bytes, 4096 - (bus & 0xfff));
      const uint64_t page = smmuTranslate(bus & ~0xfffull), pa = page + (bus & 0xfff);
      if (page && pa >= memPa && pa + n <= memPa + mem.size()) {
        std::memcpy(&mem[pa - memPa], from, n);
      } else {
        ++smmuFaults;
        if (page) violations.push_back("a write master store outside the frame buffer");
      }
      bus += n;
      from += n;
      bytes -= n;
    }
  }
  // One frame: the colour bars (the rear's test pattern) or a flat grey scene, RAW10 MIPI-packed, the lines unpadded (or padded to
  // 16 bytes with framePadded), written through the SMMU at the latched address; SOF/EOF, BUF_DONE, RUP_DONE.
  void produceFrame()
  {
    const bool rear = phyOf() == 1;
    const unsigned width = rear ? kRearL3Width : kFrontL3Width, height = (rear ? kRearL3Height : kFrontL3Height) + extraLines;
    irqRaise(kCsidIrqLite, 0, 0, kRdiInputSof | kRdiCamifSof | (rupPending ? kRdiRupDone : 0));
    rupPending = false;
    if (aupFifo.empty()) {
      ++framesDropped;
      return;
    }
    const uint64_t base = uint64_t(aupFifo.front()) << 8;
    aupFifo.erase(aupFifo.begin());
    const uint32_t bpl = raw10Bytes(width), stride = framePadded ? (bpl + 15u) & ~15u : bpl;
    const bool bars = rear && rearSlave.reg.count(0x0601) && rearSlave.reg.at(0x0601) == 2;
    const unsigned si = rear ? 0 : 1;
    const uint64_t eg = sceneEgSet[si] ? sceneEg[si] : controlsEg(rear);   // the controls of the frame before
    latchLamp(rear);
    sceneEg[si] = controlsEg(rear);
    sceneEgSet[si] = 1;
    const uint64_t lit = scene[si] * eg / 1000;
    const unsigned sceneValue = sceneBlack ? 64 : scene[si] ? unsigned(64 + (lit > 959 ? 959 : lit)) : 300;
    const unsigned highlightValue = unsigned(64 + std::min<uint64_t>(highlightScene * eg / 1000, 959));
    std::vector<uint8_t> rows[2];   // every even line is the same, and every odd one
    for (unsigned y = 0; y < 2; ++y) {
      rows[y].resize(bpl);
      for (unsigned x = 0; x < width; x += 4) {
        uint8_t *g = &rows[y][x / 4 * 5];
        for (unsigned k = 0; k < 4; ++k) {
          const unsigned px = x + k, pos = (y & 1u) * 2 + (px & 1u);
          const unsigned value = px < highlightColumns ? highlightValue : sceneValue;
          const unsigned val = bars ? rgb[px * 8 / width][pos] : std::min(value + pos, 1023u);
          g[k] = uint8_t(val >> 2);
          g[4] |= uint8_t((val & 3u) << (2 * k));
        }
      }
    }
    for (unsigned y = 0; y < height; ++y) {
      if (mains) {
        // Flat RAW10 row, rounded to a multiple of four (low bits zero).
        const unsigned v = std::min(1023u, 64u + unsigned(lit * light(rear, y)));
        auto &row = rows[y & 1];
        std::memset(row.data(), v >> 2, bpl);
        for (unsigned j = 4; j < bpl; j += 5) row[j] = 0;
      }
      dmaWrite(base + uint64_t(y) * stride, rows[y & 1].data(), bpl);
    }
    ++framesWritten;
    irqRaise(kCsidIrqLite, 0, kCsidBufRdi0, kRdiInputEof | kRdiCamifEof | (errorAt && framesWritten == errorAt ? errorBits : 0));
  }
  uint64_t kFrameUs = 33333;
  static constexpr uint64_t kReadoutUs = 24000;
  // What happened since the last call, each thing at its own time (an interrupt's time stamp is that of its cause).
  void tick()
  {
    if (ticking) return;   // (the handler's own accesses)
    ticking = true;
    const uint64_t end = now;
    const int pixStream = pixStreamReady(0) ? 0 : pixStreamReady(1) ? 1 : -1;
    if (pixStream < 0) {
      pixNextFrameAt = 0;
      pixStarted = false;
    } else if (!pixNextFrameAt) {
      pixNextFrameAt = now + kFrameUs;
      pixStarted = false;
    }
    if (!streamReady()) {
      nextFrameAt = 0;
    } else {
      if (staleBufDoneAtStart && !staleSeen) {   // a BUF_DONE at once, no frame behind it
        staleSeen = true;
        irqRaise(kCsidIrqLite, 0, kCsidBufRdi0, 0);
      }
      if (!nextFrameAt) nextFrameAt = now + kFrameUs;
    }
    for (uint64_t at; (at = nextEvent()) && at <= end;) {
      now = at;
      if (pixNextFrameAt && !pixStarted && at == pixNextFrameAt - kReadoutUs) {
        pixStarted = true;
        irqRaise(unsigned(pixStream), 0, 0, pix::kIppSof);
      } else if (at == pixNextFrameAt) {
        pixProduce(unsigned(pixStream));
        pixNextFrameAt += kFrameUs;
        pixStarted = false;
      } else {
        produceFrame();
        nextFrameAt += kFrameUs;
      }
    }
    now = end;
    ticking = false;
  }
  bool ticking = false, pixStarted = false;
  uint64_t nextEvent() const   // 0: no sensor streams
  {
    const uint64_t p = pixNextFrameAt ? pixNextFrameAt - (pixStarted ? 0 : kReadoutUs) : 0;
    return !p || (nextFrameAt && nextFrameAt < p) ? nextFrameAt : p;
  }

  // --------------------------------------------------------------------------------------------------------------- CCI
  void cciWrite(uint32_t off, uint32_t value)
  {
    const unsigned m = kCciMaster;
    if (off == kCciResetCmd) {
      if (focusStuck && value == kCciResetM1) {
        ++focusRecoveries;
        if (focusFault == FocusFault::noReset) return;
      }
      focusStuck = false;
      queue[0].clear();
      queue[1].clear();
      r[kCci0 + kCciIrqStatus] |= kCciRstDone;
      r[kCci0 + cciCurCount(m, 0)] = r[kCci0 + cciCurCount(m, 1)] = 0;
      return;
    }
    if (off == kCciHaltReq) {
      if (!focusStuck || !focusNoHalt) r[kCci0 + kCciIrqStatus] |= cciHaltAck(m);
      return;
    }
    if (off == kCciIrqClear) {
      r[kCci0 + kCciIrqStatus] &= ~value;
      return;
    }
    for (unsigned q = 0; q < 2; ++q)
      if (off == cciLoad(m, q)) {
        queue[q].push_back(value);
        r[kCci0 + cciCurCount(m, q)] = uint32_t(queue[q].size());
        return;
      }
    if (off == kCciQueueStart) {
      ++cciStarts;
      for (unsigned q = 0; q < 2; ++q)
        if (value & (1u << (2 * m + q))) runQueue(q);
      return;
    }
    r[kCci0 + off] = value;
  }
  void runQueue(unsigned q)
  {
    const unsigned m = kCciMaster;
    if (v(kCci0 + cciExecCount(m, q)) != queue[q].size()) violations.push_back("CCI queue started without EXEC_WORD_CNT");
    uint8_t address = 0;
    uint32_t status = 0;
    bool error = false;
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < queue[q].size() && !error; ++i) {
      const uint32_t w = queue[q][i], cmd = w & 0xf;
      if (cmd == kCciSetParam) {
        address = uint8_t((w >> 4) & 0x7f);
      } else if (cmd == kCciWrite) {
        const unsigned count = (w >> 4) & 0xf;
        bytes.clear();
        for (unsigned b = 1; b <= count; ++b) {
          const size_t word = i + b / 4;
          bytes.push_back(uint8_t(queue[q][word] >> (8 * (b % 4))));
        }
        i += (count + 1 + 3) / 4 - 1;
        if (address == 0x0c) {
          ++focusTraffic;
          if (q || !railOn(kRailRearAfvdd) || ldo[kRailRearAfvdd].mv != 2800 || !railOn(kRailRearVddio) ||
              ldo[kRailRearVddio].mv != 1800 || at[tRearAfvdd] < 0 || at[tRearVddio] - at[tRearAfvdd] < 10000 ||
              int64_t(now) - at[tRearVddio] < 2000) violations.push_back("GT9764 queue or rail sequence");
          const unsigned dac = count == 3 ? unsigned(bytes[1]) * 256 + bytes[2] : 0;
          if (focusFault == FocusFault::timeout || focusFault == FocusFault::noReset ||
              (focusFault == FocusFault::moveTimeout && !focusRecoveries && dac)) {
            if (focusFault == FocusFault::moveTimeout) focusDac = dac;   // the slave received it before the lost report
            focusStuck = true;
            return;   // no report, queue words still occupied
          }
          if (focusFault == FocusFault::nack) {
            focusStuck = true;
            status |= cciNack(m, q) | (1u << 13);
            break;
          }
          if (count == 1) CHECK(bytes[0] == 0x03);
          else {
            if (count == 3) focusDac = dac;
            focusWrites.push_back(bytes);
            focusWriteAt.push_back(now);
          }
          continue;
        }
        if (focusTraffic && focusFault != FocusFault::none && focusRecoveries) ++sensorAfterFocusFault;
        if (address != rearSlave.address || !sensorReady(true)) {
          error = true;
          status |= cciNack(m, q) | (1u << 13);
          break;
        }
        if (rejectLiveControl && count > 2 && bytes[0] == 2 && (bytes[1] == 2 || bytes[1] == 4)) {
          rejectLiveControl = false;
          error = true;
          status |= cciNack(m, q) | (1u << 13);
          break;
        }
        if (count >= 2) rearSlave.pointer = uint16_t(bytes[0] << 8 | bytes[1]);
        for (unsigned b = 2; b < count; ++b) rearSlave.reg[rearSlave.pointer++] = bytes[b];
      } else if (cmd == kCciRead) {
        const unsigned count = (w >> 4) & 0xf;
        if (address != 0x0c && (address != rearSlave.address || !sensorReady(true))) {
          error = true;
          status |= cciNack(m, q) | (1u << 13);
          break;
        }
        std::vector<uint8_t> data = {uint8_t(address << 1 | 1)};
        if (address == 0x0c) {
          CHECK(q == 1 && count == 2);
          ++focusReads;
          data.push_back(uint8_t(focusDac >> 8));
          data.push_back(uint8_t(focusDac));
        } else {
          for (unsigned b = 0; b < count; ++b) {
            const uint16_t p = rearSlave.pointer++;
            uint8_t val = rearSlave.reg.count(p) ? rearSlave.reg[p] : 0;
            if (p == 0x0000) val = uint8_t(rearId >> 8);
            if (p == 0x0001) val = uint8_t(rearId);
            data.push_back(val);
          }
        }
        readFifo.clear();
        for (size_t b = 0; b < data.size(); b += 4) {
          uint32_t word = 0;
          for (size_t k = 0; k < 4 && b + k < data.size(); ++k) word |= uint32_t(data[b + k]) << (8 * k);
          readFifo.push_back(word);
        }
        if (count % 4 == 3) readFifo.push_back(0);   // the controller's count / 4 + 1 words
        r[kCci0 + cciReadLevel(m)] = uint32_t(readFifo.size());
        status |= cciRdDone(m);
      } else if (cmd == kCciReport) {
        status |= cciQReport(m, q);
      }
    }
    queue[q].clear();
    r[kCci0 + cciCurCount(m, q)] = 0;
    r[kCci0 + kCciIrqStatus] |= status;
  }

  // ------------------------------------------------------------------------------------------------------------- PMIC
  int apidOf(uint16_t ppid) const
  {
    for (const PmicLdo &l : ldo)
      if (uint16_t(l.sid << 8 | l.page) == ppid) return l.apid;
    return -1;
  }
  PmicLdo *byApid(int apid)
  {
    for (PmicLdo &l : ldo)
      if (l.apid == apid) return &l;
    return nullptr;
  }
  int pmicRead(int apid, uint8_t reg, uint8_t *value, unsigned n)
  {
    PmicLdo *l = byApid(apid);
    if (!l) return -5;
    for (unsigned i = 0; i < n; ++i) {
      const uint8_t a = uint8_t(reg + i);
      value[i] = a == kPmicType ? kPmicTypeLdo : a == kPmicSubtype ? l->subtype : a == kPmicStatus1 ? ((l->en & 0x80) ? kPmicReady : 0)
               : a == kPmicVset ? uint8_t(l->mv) : a == kPmicVset + 1 ? uint8_t(l->mv >> 8) : a == kPmicMode ? l->mode
               : a == kPmicEnCtl ? l->en : 0;
    }
    return 0;
  }
  int vrm(unsigned rail, const VrmCmd *cmds, unsigned n)
  {
    ++railVotes;
    if (int(rail) == vrmFail || (int(rail) == vrmDisableFailure && n == 1)) return -16;
    if (!kRails[rail].voted) violations.push_back("a read-only rail voted");
    PmicLdo &l = ldo[rail];
    char line[96];
    std::string s = kRails[rail].cmdDb;
    for (unsigned i = 0; i < n; ++i) {
      std::snprintf(line, sizeof line, " %u=%u", cmds[i].reg, cmds[i].value);
      s += line;
      if (cmds[i].reg == kVrmVoltage) l.mv = (int(rail) == wrongMv) ? wrongMvValue : uint16_t(cmds[i].value);
      if (cmds[i].reg == kVrmMode) l.mode = cmds[i].value == kVrmModeHpm ? 0x07 : 0x05;
      if (cmds[i].reg == kVrmEnable) {
        const bool was = l.en & 0x80;
        l.en = cmds[i].value ? 0x80 : 0;
        if (!was && cmds[i].value) {
          if (rail == kRailRearVddd) at[tRearVddd] = int64_t(now);
          if (rail == kRailRearVddio) at[tRearVddio] = int64_t(now);
          if (rail == kRailRearAfvdd) at[tRearAfvdd] = int64_t(now);
          if (rail == kRailFrontVddio) at[tFrontVddio] = int64_t(now);
          if (rail == kRailFrontDvdd) at[tFrontDvdd] = int64_t(now);
        }
        if (was && !cmds[i].value) {
          if (rail == kRailRearVddd) at[tRearVdddOff] = int64_t(now);
          if (rail == kRailFrontVddio || rail == kRailFrontDvdd) at[tFrontRailOff] = int64_t(now);
        }
      }
    }
    vrmLog.push_back(s);
    return int(rail) == vrmEnableTimeout && n == 3 ? -60 : 0;
  }
  // The snapshot level 2 must leave unchanged: GCC/CAMCC/MCLKCC/TLMM registers and the rails' enables and modes. CCI0's own
  // registers are left as the reset made them (not compared); the PLL's lock bit is derived.
  std::map<uint64_t, uint32_t> snapshot() const
  {
    std::map<uint64_t, uint32_t> s;
    for (auto &[pa, val] : r)
      if (!inRange(pa, kCci0, kCci0Bytes)) s[pa] = val;
    // The rails' enables (a withdrawn vote leaves the mode and set point votes, as PianoWcnRails.h does: compared apart).
    for (unsigned i = 0; i < ldo.size(); ++i) s[0xf000000000ull + i] = uint32_t(ldo[i].en) << 8;
    return s;
  }
};

static bool same(const std::map<uint64_t, uint32_t> &a, const std::map<uint64_t, uint32_t> &b)
{
  bool ok = true;
  for (auto &[pa, v] : b) {
    auto it = a.find(pa);
    const uint32_t was = it == a.end() ? 0u : it->second;   // a register never written reads 0 in the model
    if (was != v) {
      std::printf("  changed: %#llx: %08x -> %08x\n", (unsigned long long)pa, was, v);
      ok = false;
    }
  }
  return ok;
}

// ---------------------------------------------------------------------------------------------------------- the ops
struct TestOps {
  explicit TestOps(Board &board) : b(board)
  {
    b.interrupt = [this](unsigned n) { deliver(n); };
  }
  // The interrupt: the production handler (CameraIrq.h) over the board's registers, and a work loop in the model's own time.
  CsidIrq irq;
  unsigned irqMasked = 7;       // the distributor's mask, one bit a line
  bool irqWake = false, irqRefuse = false;
  unsigned loopRuns = 0, sleeps = 0;
  void deliver(unsigned n)
  {
    if (!(irqMasked & (1u << n))) fire(n);
  }
  void fire(unsigned n)   // the handler, whatever the distributor says (an interrupt already on its way)
  {
    const CsidIrqRegs &q = kCsidIrqs[n];
    if (irq.handle(q, b.now, [&](uint32_t off) { return b.rd(q.pa + off); }, [&](uint32_t off, uint32_t v) { b.wr(q.pa + off, v); }))
      irqWake = true;
  }
  bool irqOn(const CsidIrqRegs &q)
  {
    if (irqRefuse) return false;
    CHECK(!irq.armed());
    irq.arm(q);
    irqMasked &= ~(1u << (&q - kCsidIrqs));
    return true;
  }
  CsidIrqCounts irqOff()
  {
    irqMasked = 7;
    irq.disarm([] {});
    return irq.counts();
  }
  bool irqNext(CsidEvent &e) { return irq.next(e); }
  // Sleep until the handler (or a cancel) wakes, or until then: the board's next event is stepped to, not polled for.
  void irqWait(uint64_t until)
  {
    ++sleeps;
    const bool cancelled = liveCancelled();
    while (!irqWake && b.now < until && liveCancelled() == cancelled) {
      uint64_t to = b.nextEvent() > b.now ? b.nextEvent() : b.now + 500;
      if (cancelAtUs > b.now && cancelAtUs < to) to = cancelAtUs;
      if (until < to) to = until;
      udelay(unsigned(to - b.now));
    }
    irqWake = false;
  }
  uint64_t ticksUs(uint64_t ticks) { return ticks; }
  uint64_t usTicks(uint64_t us) { return us; }
  std::function<void()> loopHook;
  template <class S>
  void frames(S &stream)
  {
    for (;;) {
      ++loopRuns;
      if (loopHook) loopHook();
      const uint64_t at = stream.onLoop();
      if (!at) return;
      CHECK(at > b.now);
      irqWait(at);
    }
  }
  Board &b;
  std::vector<std::string> notes;
  std::vector<int> steps;
  unsigned gccLocks = 0, gccUnlocks = 0;
  bool strayIrqs = false;       // (an injection: an interrupt on every line around every access and wait)
  void strays()
  {
    if (strayIrqs)
      for (unsigned n = 0; n < kCsidIrqCount; ++n) fire(n);
  }
  uint32_t rd(uint64_t pa) { return b.rd(pa); }
  void wr(uint64_t pa, uint32_t v, const char *)
  {
    b.wr(pa, v);
    strays();
  }
  void wrQuiet(uint64_t pa, uint32_t v)
  {
    ++b.quietStores;
    b.wr(pa, v);
  }
  void udelay(unsigned us)
  {
    b.now += us;
    b.syncSlave(true);
    b.syncSlave(false);
    b.tick();
    strays();
  }
  // Level 3's additions.
  std::vector<bool> mmBusCalls;
  bool mmBusFail = false;
  int mmBus(bool on)
  {
    mmBusCalls.push_back(on);
    if (mmBusFail) return -5;
    if (!on && b.mm1On) {   // the camera NoC's vote withdrawn: nothing may still use it
      b.events.push_back("mm1 off");
      if (b.wmEnabled()) b.violations.push_back("MM1 withdrawn with the write master enabled");
      if (b.windowLive()) b.violations.push_back("MM1 withdrawn while the SMMU window is live");
    }
    b.mm1On = on;
    return 0;
  }
  bool dmaAlloc(uint64_t bytes, bool tables, Dma &d)
  {
    if (b.dmaFail) return false;
    b.mem.assign(bytes, 0x5a);
    d.pa = b.memPa;
    d.bytes = bytes;
    d.cpu = b.mem.data();
    d.cookie = &b;
    if (tables) {
      b.tableMem.assign(iova::tableBytes(uint32_t(bytes)) / 8, 0x1234567812345678ull);
      d.tables = b.tableMem.data();
    }
    ++b.allocs;
    return true;
  }
  uint32_t invalidDmaOffset = UINT32_MAX;
  uint32_t invalidTableOffset = UINT32_MAX;
  uint64_t dmaTablePage(const Dma &, uint32_t off) const { return off == invalidTableOffset ? 0 : b.tablePagePa(off); }
  uint64_t dmaPage(const Dma &d, uint32_t off) const { return off == invalidDmaOffset ? 0 : d.pa + off; }
  bool dmaAllocDirect(uint32_t privateBytes, uint32_t windowBytes, Dma &d)
  {
    CHECK(b.sharedMem.size() == kLiveRingBytes);
    if (!dmaAlloc(privateBytes, false, d)) return false;
    b.tableMem.assign(iova::tableBytes(windowBytes) / sizeof(uint64_t), 0);
    d.tables = b.tableMem.data();
    d.sharedCpu = b.sharedMem.data();
    d.sharedCookie = &b.sharedMem;
    return true;
  }
  uint64_t dmaSharedPage(const Dma &, uint32_t off) const
  {
    return Board::sharedPa + 2 * (kLiveRingBytes - iova::kPageBytes - off);
  }
  void dmaFree(Dma &d)
  {
    ++b.frees;
    d = Dma();
  }
  void cacheClean(const void *, uint64_t) { ++b.cleans; }
  std::function<void(const void *, uint64_t)> invalidateHook;
  void cacheInvalidate(const void *p, uint64_t n)
  {
    ++b.invalidates;
    if (invalidateHook) invalidateHook(p, n);
  }
  // level 5's copy of the last frame (the kernel's Ops keeps it for the user client)
  std::vector<uint8_t> kept;
  void frameReady(const uint8_t *buf, const StreamResult &r) { kept.assign(buf, buf + uint64_t(r.stats.stride) * r.height); }
  unsigned liveFrames = 0, liveSkips = 0, liveLimit = 0;
  unsigned cancelDelayUs = 0;
  int cancelStep = 0;
  uint64_t cancelAtUs = 0;
  uint64_t liveSequence = 0, liveSOF = 0;
  bool expectMissing = false;   // (the RAW path loses a frame only when a test makes it)
  std::function<void(const StreamResult &)> liveHook;
  unsigned focusRequest = kPianoCameraFocusUnknown;
  std::vector<std::pair<uint32_t, uint32_t>> focusStates;
  unsigned takeFocusRequest()
  {
    const unsigned command = focusRequest;
    focusRequest = kPianoCameraFocusUnknown;
    return command;
  }
  void focusStatus(uint32_t state, uint32_t dac) { focusStates.emplace_back(state, dac); }
  // continuous autofocus: the live switch (machdep.piano_camera_caf) and the last report (machdep.piano_camera_af_state)
  bool caf = true;
  bool cafEnabled() { return caf; }
  pianocamera::af::Report afLast;
  uint32_t afLastDac = kPianoCameraFocusUnknown;
  unsigned afReports = 0;
  void afReport(const pianocamera::af::Report &r, uint32_t dac, unsigned)
  {
    afLast = r;
    afLastDac = dac;
    ++afReports;
  }
  bool liveCancelled()
  {
    return (liveLimit && liveFrames >= liveLimit) || (cancelAtUs && b.now >= cancelAtUs) ||
           (cancelStep && !steps.empty() && steps.back() >= cancelStep);
  }
  void livePaced(uint64_t missing) { liveSkips += 1 + missing; }
  void liveFrame(const uint8_t *frame, const StreamResult &result, uint64_t seq, uint64_t sof, uint64_t missing)
  {
    CHECK(seq > liveSequence && sof > liveSOF);
    CHECK(missing == 0 || expectMissing);
    CHECK(b.aupFifo.size() == 1);
    if (!b.aupFifo.empty()) {
      const uint64_t next = (uint64_t(b.aupFifo.front()) << 8) - kIovaWindowBase;
      CHECK(next + result.frameBytes <= result.bytes);
      CHECK((next == 0) != (frame == b.mem.data()));
    }
    pixMissing += missing;
    liveSequence = seq;
    liveSOF = sof;
    ++liveFrames;
    if (liveHook) liveHook(result);
  }
  // The pixel path's frames, optionally staged through the same ring code as the user client.
  unsigned pixFrames = 0;
  uint64_t pixMissing = 0, pixCopies = 0, pixCopyBytes = 0;
  LiveRing pixRing{};
  std::function<void(const uint8_t *, const pix::Geometry &, const StreamResult &)> pixHook;
  std::function<void(unsigned, bool)> pixRingHook;
  unsigned liveFreeSlots() const { return pixRing.freeSlots(); }
  bool livePix(unsigned dmaSlot, const uint8_t *copySource, const pix::Geometry &g, const StreamResult &result,
               uint64_t seq, uint64_t sof, uint64_t missing)
  {
    CHECK(seq > liveSequence && sof > liveSOF);
    liveSequence = seq;
    liveSOF = sof;
    pixMissing += missing;
    ++pixFrames;
    ++liveFrames;
    if (pixHook) pixHook(copySource, g, result);
    if (!pixRing.active) return false;
    const unsigned slot = pixRing.stagePix(g.frameBytes, dmaSlot, copySource, [&](unsigned index, const uint8_t *source, uint32_t count) {
      ++pixCopies;
      pixCopyBytes += count;
      std::memcpy(b.sharedMem.data() + liveSlotOffset(index), source, count);
    });
    if (slot < kPianoCameraSlots)
      pixRing.publish({kPianoCameraLiveVersion, kPianoCameraFront, slot, g.outW, g.outH, g.stride, kPianoCameraNV12, 0,
                       result.exposure, result.gain, kFrontExposure.gUnit, g.frameBytes, seq, sof, pixMissing});
    if (pixRingHook) pixRingHook(dmaSlot, slot < kPianoCameraSlots);
    return !copySource && slot < kPianoCameraSlots;
  }
  uint64_t nowUs() { return b.now; }
  void msleep(unsigned ms) { udelay(ms * 1000); }
  int vrm(unsigned rail, const VrmCmd *cmds, unsigned n) { return b.vrm(rail, cmds, n); }
  int pmic(unsigned rail, RailState &r)
  {
    r = RailState();
    r.found = true;
    r.apid = b.ldo[rail].apid;
    uint8_t st = 0, vs[2], me[2];
    b.pmicRead(r.apid, kPmicStatus1, &st, 1);
    b.pmicRead(r.apid, kPmicVset, vs, 2);
    b.pmicRead(r.apid, kPmicMode, me, 2);
    r.status = st;
    r.mv = uint16_t(vs[0] | vs[1] << 8);
    r.mode = me[0];
    r.en = me[1];
    r.read = true;
    return 0;
  }
  bool gccLock(bool take)
  {
    (take ? gccLocks : gccUnlocks)++;
    return true;
  }
  // Step 202's survey (the kernel logs its controller lines).
  std::vector<Survey> surveys;
  void surveyed(const Survey &s) { surveys.push_back(s); }
  // The shared votes as the board sees them: CAMCC (and so every CAMSS block) is readable only with MXC voted (Board::mxc).
  std::vector<bool> mmCalls;
  bool mmFail = false;
  int mmRails(bool on)
  {
    mmCalls.push_back(on);
    if (mmFail) return -5;
    if (!on && b.mxcVoted) {   // CAMCC's domains withdrawn: TITAN_TOP and every CAMCC branch must be off by now
      b.events.push_back("mxc off");
      if (b.titan()) b.violations.push_back("CAMCC's domains withdrawn with TITAN_TOP on");
    }
    b.mxcVoted = on;
    return 0;
  }
  std::vector<std::string> log;   // the steps and notes in their order
  std::function<void(int)> stepHook;
  void step(int n, const char *)
  {
    steps.push_back(n);
    log.push_back("step " + std::to_string(n));
    if (n == kStepL3Stream && cancelDelayUs) cancelAtUs = b.now + cancelDelayUs;
    if (stepHook) stepHook(n);
  }
  void note(const char *fmt, ...)
  {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    notes.push_back(line);
    log.push_back(line);
    // The console cuts a line at 255 characters with its "PianoCamera: " prefix (c3r): every line must fit.
    if (std::strlen(line) + 13 > 254) b.violations.push_back(std::string("a log line too long for the console: ") + line);
  }
  long logIndex(const char *prefix) const
  {
    for (size_t i = 0; i < log.size(); ++i)
      if (!log[i].compare(0, std::strlen(prefix), prefix)) return long(i);
    return -1;
  }
};

static uint32_t bRd(void *c, uint64_t pa) { return static_cast<Board *>(c)->rd(pa); }
static int bApid(void *c, uint16_t ppid, int *apid, uint32_t *owner)
{
  *apid = static_cast<Board *>(c)->apidOf(ppid);
  *owner = 0;
  return *apid < 0 ? -19 : 0;
}
static int bPmicRead(void *c, int apid, uint8_t reg, uint8_t *v, unsigned n) { return static_cast<Board *>(c)->pmicRead(apid, reg, v, n); }
static int bCmdDb(void *c, const char *name, uint32_t *address)
{
  Board *b = static_cast<Board *>(c);
  for (unsigned i = 0; i < kRailCount; ++i)
    if (!std::strcmp(kRails[i].cmdDb, name)) {
      if (b->noCmdDb[i]) return -2;
      *address = 0x30000u + 0x100u * i;
      return 0;
    }
  return -2;
}

struct Rig {
  Board b;
  TestOps ops{b};
  Loader loader{&b, bRd};
  Pmic pmic{&b, bApid, bPmicRead, bCmdDb};
  SurveyOptions so;
  Survey survey() { return pianocamera::survey(loader, pmic, so); }
  SensorResult run(Sensor w, const PowerOptions &po)
  {
    Survey s = survey();
    Session<TestOps> session(ops, po);
    return session.run(w, loader, pmic, so, s);
  }
};

// --------------------------------------------------------------------------------------------------------------- tests
static void testSurvey()
{
  Rig r;
  const Survey s = r.survey();
  CHECK(r.b.stores == 0);
  CHECK(r.b.violations.empty());
  CHECK(s.cc.read && !s.cc.titanOn());
  CHECK(s.mclk.read);
  CHECK(!s.cci.read && !std::strcmp(s.cci.why, "TITAN_TOP GDSC off"));
  for (const BlockState &b : s.blocks) CHECK(!b.read);
  CHECK(!s.se1.read);
  for (unsigned i = 0; i < kRailCount; ++i) {
    CHECK(s.rails[i].found && s.rails[i].read && s.rails[i].address);
    CHECK(s.rails[i].alt == (kRails[i].sid == 8));
    CHECK(s.rails[i].enabled() == !kRails[i].voted);
  }
  CHECK(s.cc.rcg[0].cfg == 0x20f && rcgSource(s.cc.rcg[0].cfg) == 2);
  CHECK(s.smmu.read && s.smmu.count == 0 && s.smmu.groups == 64);
  CHECK(!s.pins[kPinRearReset].cfg || !pinDrivenHigh(s.pins[kPinRearReset].cfg, s.pins[kPinRearReset].io));
  BusChoice bus;
  CHECK(sensorRefusal(s, Sensor::rear, bus) == nullptr);
  CHECK(sensorRefusal(s, Sensor::front, bus) == nullptr);

  // Without GCC's camera AHB, CAMCC is never touched (and so neither is anything under it).
  Rig r2;
  r2.b.r[kGcc + kGccCameraAhb] = 0x80000000u;
  r2.b.r[kGcc + kGccMclkAhb] = 0x80000000u;
  const Survey s2 = r2.survey();
  CHECK(r2.b.violations.empty());
  CHECK(!s2.cc.read && !s2.mclk.read && !s2.cci.read);
  CHECK(sensorRefusal(s2, Sensor::front, bus) != nullptr);

  // With TITAN_TOP and the clocks on (another owner), CCI0 and the CSIDs are read; a group covering the stream is listed.
  Rig r3;
  r3.b.r[kCamCc + kCcGdscClk] = 1;
  r3.b.wr(kCamCc + kGdscTitanTop, 0);
  r3.b.r[kCamCc + kCcCamTopAhb] = 1;
  r3.b.r[kCamCc + kCcCci0] = 1;
  r3.b.r[kCamCc + kCcCsid] = 1;
  r3.b.r[kSmmu + 0x800 + 4 * 5] = 0x80000000u | 0x1c00;
  r3.b.r[kSmmu + 0xc00 + 4 * 5] = 1u << 16;
  r3.b.stores = 0;
  const Survey s3 = r3.survey();
  CHECK(r3.b.violations.empty());
  CHECK(s3.cci.read && s3.cci.version == 0x20000000);
  CHECK(s3.blocks[0].read && s3.blocks[1].read && !s3.blocks[5].read);
  CHECK(s3.smmu.count == 1 && s3.smmu.found[0].index == 5 && ((s3.smmu.found[0].s2cr >> 16) & 3) == 1);
  CHECK(r3.b.stores == 0);

  // Refusals: a reset line driven high, an MCLK already on, a rail missing from cmd-db or found at another voltage.
  Rig r4;
  r4.b.r[tlmmIo(6)] = kTlmmOut;
  CHECK(sensorRefusal(r4.survey(), Sensor::rear, bus) != nullptr);
  Rig r5;
  r5.b.r[kMclkCc + mclkBranch(4)] = 1;
  CHECK(sensorRefusal(r5.survey(), Sensor::front, bus) != nullptr);
  Rig r6;
  r6.b.noCmdDb[kRailFrontDvdd] = true;
  CHECK(sensorRefusal(r6.survey(), Sensor::front, bus) != nullptr);
  CHECK(sensorRefusal(r6.survey(), Sensor::rear, bus) == nullptr);
  Rig r7;
  r7.b.ldo[kRailRearVddio].en = 0x80;
  r7.b.ldo[kRailRearVddio].mv = 1200;
  CHECK(sensorRefusal(r7.survey(), Sensor::rear, bus) != nullptr);
}

// The drivers' order and waits, from the board's event times.
static void checkRearTiming(const Board &b)
{
  using B = Board;
  CHECK(b.at[B::tRearVddd] >= 0 && b.at[B::tRearVdda] >= b.at[B::tRearVddd] + 1000);
  CHECK(b.at[B::tRearVddio] >= b.at[B::tRearVdda] && b.at[B::tRearAfvdd] >= b.at[B::tRearVddio]);
  CHECK(b.at[B::tRearMclk] >= b.at[B::tRearAfvdd] && b.at[B::tRearReset] >= b.at[B::tRearMclk]);
  CHECK(b.at[B::tRearResetLow] >= b.at[B::tRearReset] && b.at[B::tRearMclkOff] >= b.at[B::tRearResetLow]);
  CHECK(b.at[B::tRearVdddOff] >= b.at[B::tRearVddaOff] + 1000 && b.at[B::tRearVddaOff] >= b.at[B::tRearMclkOff]);
}
static void checkFrontTiming(const Board &b)
{
  using B = Board;
  const int64_t supplies = std::max(std::max(b.at[B::tFrontVddio], b.at[B::tFrontDvdd]), b.at[B::tFrontAvdd]);
  CHECK(b.at[B::tFrontVddio] >= 0 && b.at[B::tFrontDvdd] >= 0 && b.at[B::tFrontAvdd] >= 0);
  CHECK(b.at[B::tFrontMclk] >= supplies + 5000);
  CHECK(b.at[B::tFrontReset] >= b.at[B::tFrontMclk] + 10000);
  CHECK(b.at[B::tFrontResetLow] >= b.at[B::tFrontReset] && b.at[B::tFrontMclkOff] >= b.at[B::tFrontResetLow]);
  CHECK(b.at[B::tFrontRailOff] >= b.at[B::tFrontMclkOff]);
}

static void testRearCci()
{
  Rig r;
  const auto before = r.b.snapshot();
  PowerOptions po;
  const SensorResult res = r.run(Sensor::rear, po);
  CHECK(res.idOk && res.id == 0x38e1 && res.tries == 1);
  CHECK(res.cleanOff && res.refusedStores == 0);
  CHECK(res.cciVersion == 0x20000000);
  CHECK(r.b.violations.empty());
  for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
  CHECK(same(before, r.b.snapshot()));
  checkRearTiming(r.b);
  // Each voted rail: HPM, its exact voltage, enabled in one transaction; then the enable withdrawn.
  CHECK(r.b.vrmLog.size() == 6);
  if (r.b.vrmLog.size() == 6) {
    CHECK(r.b.vrmLog[0] == "ldoi1 8=7 0=1096 4=1");
    CHECK(r.b.vrmLog[1] == "ldob6 8=7 0=1800 4=1");
    CHECK(r.b.vrmLog[2] == "ldob7 8=7 0=2800 4=1");
    CHECK(r.b.vrmLog[3] == "ldob7 4=0" && r.b.vrmLog[4] == "ldob6 4=0" && r.b.vrmLog[5] == "ldoi1 4=0");
  }
  CHECK(r.ops.gccLocks == r.ops.gccUnlocks);
  CHECK(r.b.quietStores == 0);
  // The steps in order, ending with the power-down.
  CHECK(!r.ops.steps.empty() && r.ops.steps.back() == kStepDown);
  for (size_t i = 1; i < r.ops.steps.size(); ++i) CHECK(r.ops.steps[i] > r.ops.steps[i - 1]);
}

static void testRearGpio()
{
  Rig r;
  const auto before = r.b.snapshot();
  PowerOptions po;
  po.rearCci = false;
  po.camss = false;   // the minimal path (piano-camera-camss=0)
  const SensorResult res = r.run(Sensor::rear, po);
  CHECK(res.idOk && res.id == 0x38e1);
  CHECK(res.cleanOff && r.b.violations.empty());
  CHECK(same(before, r.b.snapshot()));
  CHECK(r.b.quietStores > 50);
  CHECK(r.b.cciStarts == 0);
  checkRearTiming(r.b);
  // No CAMCC store at all on this path.
  CHECK(r.b.v(kCamCc + kGdscTitanTop) == 0x00222001);
  // The default (camss): TITAN_TOP up for the sensor as well (its DT power domain), all as found after.
  Rig q;
  const auto beforeQ = q.b.snapshot();
  PowerOptions pq;
  pq.rearCci = false;
  const SensorResult rq = q.run(Sensor::rear, pq);
  CHECK(rq.idOk && rq.cleanOff && q.b.violations.empty() && same(beforeQ, q.b.snapshot()) && q.b.cciStarts == 0);
}

static void testRearMclk24()
{
  Rig r;
  const auto before = r.b.snapshot();
  PowerOptions po;
  po.mclk24 = true;
  const SensorResult res = r.run(Sensor::rear, po);
  CHECK(res.idOk && res.mclkHz == 24000000);
  CHECK(res.cleanOff && r.b.violations.empty());
  // Everything as found but the PLL's configuration words, which stay programmed (Linux writes them once, at its probe), and its
  // MODE's RESET_N | BYPASSNL (the configured standby state).
  auto after = r.b.snapshot(), was = before;
  for (uint32_t o : {0x10u, 0x1cu, 0x20u, 0x24u}) {
    after.erase(kMclkCc + kMclkPll + o);
    was.erase(kMclkCc + kMclkPll + o);
  }
  CHECK(after[kMclkCc + kMclkPll] == 6u);
  after[kMclkCc + kMclkPll] = was[kMclkCc + kMclkPll];
  CHECK(same(was, after));
  // The PLL is in standby, its outputs off, the RCG back on the XO.
  CHECK(!(r.b.v(kMclkCc + kMclkPll) & kPllOutctrl) && r.b.v(kMclkCc + kMclkPll + 4) == 0);
  CHECK(r.b.v(kMclkCc + mclkRcg(1) + 4) == 0);
  CHECK(r.b.v(kMclkCc + kMclkPll + kPllRivianL) == 0x32 && r.b.v(kMclkCc + kMclkPll + 0x1c) == 0x12000000);
  // 24 MHz from the settings level 2 programs.
  CHECK(rcgRate(960000000ull, 19u | 3u << 8 | 2u << 12, 1, 0xfc, 8) == 24000000ull);
  CHECK(rcgRate(kXoHz, 0, 0, 0, 8) == kXoHz);
  // A PLL that never locks: the step fails, everything is taken down.
  Rig r2;
  r2.b.pllNoLock = true;
  const auto before2 = r2.b.snapshot();
  const SensorResult f = r2.run(Sensor::rear, po);
  CHECK(!f.idOk && f.failure == Failure::pll && f.failedStep == -kStepMclk && f.cleanOff);
  for (unsigned i = 0; i < kRailCount; ++i) CHECK(r2.b.ldo[i].en == before2.at(0xf000000000ull + i) >> 8);
  CHECK(r2.b.v(kMclkCc + mclkRcg(1) + 4) == 0 && !(r2.b.v(kMclkCc + mclkBranch(1)) & kCbcrEnable));
  // An RCG M/N store that does not read back as written fails the clock step: the RCG is verified, not assumed.
  Rig r3;
  r3.b.ignoreMclkRcgN = true;
  const SensorResult bad = r3.run(Sensor::rear, po);
  CHECK(!bad.idOk && bad.failure == Failure::rcg && bad.failedStep == -kStepMclk);
}

static void testFront()
{
  Rig r;
  const auto before = r.b.snapshot();
  PowerOptions po;
  po.camss = false;   // the minimal path (piano-camera-camss=0); the default is testFrontCamss's
  const SensorResult res = r.run(Sensor::front, po);
  CHECK(res.idOk && res.id == 0x5632 && res.tries == 1);
  CHECK(res.cleanOff && r.b.violations.empty());
  for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
  CHECK(same(before, r.b.snapshot()));
  checkFrontTiming(r.b);
  CHECK(r.b.vrmLog.size() == 4);
  if (r.b.vrmLog.size() == 4) {
    CHECK(r.b.vrmLog[0] == "ldob10 8=7 0=1800 4=1" && r.b.vrmLog[1] == "ldog2 8=7 0=1200 4=1");
    CHECK(r.b.vrmLog[2] == "ldog2 4=0" && r.b.vrmLog[3] == "ldob10 4=0");
  }
  // The minimal front path never touches CAMCC or CCI0.
  CHECK(r.b.v(kCamCc + kGdscTitanTop) == 0x00222001 && r.b.cciStarts == 0);
  // gpio7's egpio bit was not ours: set while in use (as Linux claims the pin), back as found after.
  CHECK(!(r.b.v(tlmmCfg(7)) & kTlmmEgpioEnable));
}

static void tabletC1(Board &b);
// c2f (2026-11-12): the front's MCLK4 never ran ("a clock branch did not run", its CBCR 0x88000000) with GCC's camera XO off and
// TITAN_TOP down; the rear's MCLK1 did (c2r) with both on. Against the tablet's model (an MCLK from the XO only with GCC's camera
// XO enabled): the minimal path now turns the camera XO on (and off again), the default path powers TITAN_TOP too (the sensors' DT
// power domain), both find 0x5632 and leave everything as found; the MCLK RCG gets Linux's shared-RCG enable even at the XO.
static void testFrontCamss()
{
  // The model's rule itself: with the camera XO off, MCLK4's RCG root and branch stay off.
  {
    Board b;
    tabletC1(b);
    b.r[kGcc + kGccMclkAhb] = 0x88000003u;
    b.wr(kMclkCc + mclkRcg(4), kRcgRootEn);
    b.wr(kMclkCc + mclkBranch(4), kCbcrEnable);
    CHECK((b.v(kMclkCc + mclkRcg(4)) & kRcgRootOff) && (b.v(kMclkCc + mclkBranch(4)) & kCbcrClkOff));
    b.r[kGcc + kGccCameraXo] = 0x08000001u;
    b.wr(kMclkCc + mclkRcg(4), kRcgRootEn);
    b.wr(kMclkCc + mclkBranch(4), kCbcrEnable);
    CHECK(!(b.v(kMclkCc + mclkRcg(4)) & kRcgRootOff) && !(b.v(kMclkCc + mclkBranch(4)) & kCbcrClkOff));
  }
  for (bool camss : {false, true}) {
    Rig r;
    tabletC1(r.b);
    const auto before = r.b.snapshot();
    PowerOptions po;
    po.camss = camss;
    const SensorResult res = r.run(Sensor::front, po);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(res.idOk && res.id == 0x5632 && res.cleanOff && r.b.violations.empty());
    CHECK(same(before, r.b.snapshot()));
    checkFrontTiming(r.b);
    CHECK(res.voted == camss && r.ops.mmCalls.size() == (camss ? 2u : 0u) && !r.b.mxcVoted);
    CHECK(r.b.cciStarts == 0);
  }
  // The tablet (c2fx, 2026-11-13): the minimal path's MCLK4 does not run (step 214, everything as found); level 3's path runs it.
  for (bool camss : {false, true}) {
    Rig r;
    tabletC1(r.b);
    r.b.mclkNeedsTitan = true;
    const auto before = r.b.snapshot();
    PowerOptions po;
    po.camss = camss;
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(res.cleanOff && r.b.violations.empty() && same(before, r.b.snapshot()));
    CHECK(camss ? res.idOk : !res.idOk && (res.failure == Failure::branch || res.failure == Failure::rcg) && res.failedStep == -kStepMclk);
  }
}

static void testFailures()
{
  PowerOptions po;
  // A missing rear sensor: NACK, three tries, a clean power-down.
  {
    Rig r;
    r.b.rearAbsent = true;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::rear, po);
    CHECK(!res.idOk && res.failure == Failure::idRead && res.cci == CciResult::nack && res.tries == 3);
    CHECK(res.cleanOff && same(before, r.b.snapshot()) && r.b.violations.empty());
  }
  // The same without the front sensor (software I2C: no ACK for the address), five tries.
  {
    Rig r;
    r.b.frontAbsent = true;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(!res.idOk && res.failure == Failure::idRead && res.i2c == I2c::nackAddress && res.tries == 5);
    CHECK(res.cleanOff && same(before, r.b.snapshot()) && r.b.violations.empty());
  }
  // Another chip at the address.
  {
    Rig r;
    r.b.rearId = 0x30d5;
    const SensorResult res = r.run(Sensor::rear, po);
    CHECK(!res.idOk && res.failure == Failure::idMismatch && res.id == 0x30d5 && res.cleanOff);
  }
  // A rail that reads back at another voltage: the step fails at once, the rails voted so far are withdrawn.
  {
    Rig r;
    r.b.wrongMv = kRailRearVddio;
    r.b.wrongMvValue = 1200;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::rear, po);
    CHECK(!res.idOk && res.failure == Failure::railVoltage && res.failedStep == -kStepRails && res.cleanOff);
    CHECK(same(before, r.b.snapshot()));
    CHECK(r.b.at[Board::tRearMclk] < 0 && r.b.at[Board::tRearReset] < 0);   // never clocked, never out of reset
  }
  // A vote that does not complete.
  {
    Rig r;
    r.b.vrmFail = kRailFrontDvdd;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(!res.idOk && res.failure == Failure::rail && res.cleanOff && same(before, r.b.snapshot()));
  }
  // TITAN_TOP stays off: the CCI clocks never come on, nothing under TITAN_TOP is touched.
  {
    Rig r;
    r.b.titanStuck = true;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::rear, po);
    CHECK(!res.idOk && res.failure == Failure::gdsc && res.failedStep == -kStepBus);
    CHECK(r.b.violations.empty() && res.cleanOff);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(same(before, r.b.snapshot()));
    CHECK(r.b.railVotes == 0);   // the bus comes first: no rail was voted
  }
  // A bus held low: the software I2C gives up, the sensor is powered down.
  {
    Rig r;
    r.b.sdaStuck = true;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(!res.idOk && res.failure == Failure::idRead && res.i2c == I2c::busBusy && res.cleanOff && same(before, r.b.snapshot()));
  }
  // piano-camera-stop: after the rails, powered down.
  {
    Rig r;
    PowerOptions stop = po;
    stop.stopAt = kStepRails;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::rear, stop);
    CHECK(!res.idOk && res.failure == Failure::stopped && res.cleanOff && same(before, r.b.snapshot()));
    CHECK(r.b.vrmLog.size() == 6);
  }
  // A refusal: nothing is stored at all (GCC's branches were on already).
  {
    Rig r;
    r.b.r[tlmmIo(7)] = kTlmmOut;
    r.b.r[tlmmCfg(7)] |= kTlmmOe;
    r.b.stores = 0;
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(res.failure == Failure::refused && res.why && r.b.stores == 0 && r.b.railVotes == 0);
  }
  // A rail found on at its voltage: used, never voted, never withdrawn.
  {
    Rig r;
    r.b.ldo[kRailFrontVddio].en = 0x80;
    r.b.ldo[kRailFrontVddio].mv = 1800;
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(res.idOk && res.cleanOff && !res.rails[0].voted && r.b.ldo[kRailFrontVddio].en == 0x80);
    CHECK(r.b.vrmLog.size() == 2);
  }
  // GCC's MCLK controller AHB found off: turned on for the run, off again after (and the survey then reads the controller).
  {
    Rig r;
    r.b.r[kGcc + kGccMclkAhb] = 0x80000000u;
    const auto before = r.b.snapshot();
    const SensorResult res = r.run(Sensor::front, po);
    CHECK(res.idOk && res.cleanOff && same(before, r.b.snapshot()) && r.b.violations.empty());
    CHECK(r.ops.gccLocks == 2 && r.ops.gccUnlocks == 2);
  }
}

// The tablet as the c1 survey found it (2026-11-12): GCC's camera AHB 0x88000002, camera XO 0x88000000 and MCLK-controller AHB
// 0x88000002 (all off; both AHBs hardware-gated), HF AXI 0x8a200000; CAMCC readable only with MXC voted (the strict model). Level 1
// reads neither controller; level 2 votes CAMCC's domains, enables the three branches (the hardware-gated ones counting on without
// CLK_OFF clearing, Linux's rule), finds both IDs, and leaves everything as found (votes withdrawn, the branches' enables cleared).
// With what the c2/c3 runs (2026-11-12) taught: an MCLK from the XO runs only with GCC's camera XO enabled (c2f's MCLK4 did not run
// with it off, c2r's MCLK1 did with it on: inferred), and the apps SMMU as the hypervisor presents it: IDR0 0x4c017e7f (127 groups,
// stage 1 only), IDR1 83 banks, five groups in use (c1: 122 of 127 free; their streams and banks stand in, NativeUfs's bank 82
// among them), every free group's S2CR reading 0x0300006e (c3r's, written back by the old release: the abort).
static void tabletC1(Board &b)
{
  b.r[kGcc + kGccCameraAhb] = 0x88000002u;
  b.r[kGcc + kGccCameraXo] = 0x88000000u;
  b.r[kGcc + kGccMclkAhb] = 0x88000002u;
  b.r[kGcc + kGccCameraHfAxi] = b.r[kGcc + kGccCameraSfAxi] = 0x8a200000u;
  b.requireMxc = true;
  b.mclkNeedsCameraXo = true;
  b.r[kSmmu + 0x20] = 0x4c017e7fu;
  const struct {
    uint16_t stream;
    unsigned bank;
    uint32_t sctlr;
  } used[5] = {{0x0400, 0, 1}, {0x0060, 82, 0}, {0x0800, 1, 0x27}, {0x0040, 3, 0xe0}, {0x0c00, 2, 0x27}};
  for (unsigned i = 0; i < 127; ++i) {
    b.r[kSmmu + 0x800 + 4 * i] = i < 5 ? 0x80000000u | used[i].stream : 0;
    b.r[kSmmu + 0xc00 + 4 * i] = i < 5 ? used[i].bank : 0x0300006eu;
  }
  for (const auto &u : used) b.r[kSmmu + (128 + u.bank) * 4096] = u.sctlr;
}
static void testTabletC1()
{
  Rig r;
  tabletC1(r.b);
  const Survey s = r.survey();
  CHECK(r.b.stores == 0 && r.b.violations.empty());
  CHECK(!s.cc.read && !s.mclk.read && !s.cci.read);
  CHECK(!gccClockOn(s.gcc.cameraAhb) && !gccClockOn(s.gcc.mclkAhb));
  BusChoice bus;
  const char *why = sensorRefusal(s, Sensor::rear, bus);
  CHECK(why && std::strstr(why, "GCC AHB is off"));   // the level 1 verdict; level 2's step 201 turns the AHB on first
  for (Sensor w : {Sensor::rear, Sensor::front}) {
    Rig q;
    tabletC1(q.b);
    const auto before = q.b.snapshot();
    const SensorResult res = q.run(w, PowerOptions());
    CHECK(res.idOk && res.cleanOff && q.b.violations.empty());
    for (auto &v : q.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(same(before, q.b.snapshot()));
    // Both sensors (the rear through CCI0, the front for TITAN_TOP, its power domain) vote CAMCC's domains first, withdraw them last.
    CHECK(q.ops.mmCalls.size() == 2 && q.ops.mmCalls[0] && !q.ops.mmCalls[1] && res.voted && !q.b.mxcVoted);
  }
  // c1b: level 2 stopped after step 202 (the rear's path): GCC's branches enabled and CAMCC's domains voted, both controllers read
  // (the survey handed to the kernel's log), then everything as found: no rail, pin or CAMCC store.
  {
    Rig q;
    tabletC1(q.b);
    const auto before = q.b.snapshot();
    PowerOptions po;
    po.stopAt = kStepResurvey;
    const SensorResult res = q.run(Sensor::rear, po);
    CHECK(res.failure == Failure::stopped && res.cleanOff && q.b.violations.empty() && same(before, q.b.snapshot()));
    CHECK(q.ops.surveys.size() == 1 && q.ops.surveys[0].cc.read && q.ops.surveys[0].mclk.read && q.b.railVotes == 0);
    CHECK(q.ops.mmCalls.size() == 2 && !q.b.mxcVoted);
  }
  // Without the votes (piano-camera-votes=0) the strict model stalls on CAMCC: the reason the votes come first.
  {
    Rig q;
    tabletC1(q.b);
    PowerOptions po;
    po.votes = false;
    q.run(Sensor::rear, po);
    CHECK(!q.b.violations.empty());
  }
  // A vote that is refused: nothing of CAMCC is touched, the step fails, the power-down is clean.
  {
    Rig q;
    tabletC1(q.b);
    q.ops.mmFail = true;
    const auto before = q.b.snapshot();
    const SensorResult res = q.run(Sensor::rear, PowerOptions());
    CHECK(!res.idOk && res.failure == Failure::votes && res.failedStep == -kStepGcc && res.cleanOff && q.b.violations.empty());
    CHECK(same(before, q.b.snapshot()));
  }
}

static void testAllowlist()
{
  Board b;
  TestOps ops{b};
  Session<TestOps> s(ops, PowerOptions());
  CHECK(s.writable(kGcc + kGccCameraAhb) && s.writable(tlmmCfg(176)) && s.writable(tlmmIo(4)) && s.writable(kCci0 + kCciResetCmd));
  CHECK(!s.writable(kGcc + kGccQup2Vote) && !s.writable(kGcc + kGccCameraHfAxi) && !s.writable(tlmmCfg(16)) && !s.writable(tlmmCfg(8)));
  CHECK(!s.writable(kCamCc + kGdscTfe0) && !s.writable(kCamCc + kCcCsid) && !s.writable(kMclkCc + mclkBranch(0)));
  CHECK(!s.writable(kBlocks[0].pa) && !s.writable(kSmmu) && !s.writable(kCci0 + 0x1000) && !s.writable(kCci0 + 2));
  CHECK(!s.writable(kCmdDb));
}

// The CCI master alone: packing, a 4-byte read, NACK recovery, a queue that never finishes.
struct CciModel {
  Board b;
  CciModel()
  {
    b.r[kCamCc + kCcGdscClk] = 1;
    b.wr(kCamCc + kGdscTitanTop, 0);
    b.r[kCamCc + kCcCamTopAhb] = 1;
    b.r[kCamCc + kCcCci0] = 1;
  }
};
static uint32_t mRd(void *c, uint32_t off) { return static_cast<Board *>(c)->rd(kCci0 + off); }
static std::vector<std::pair<uint32_t, uint32_t>> gCciWrites;
static void mWr(void *c, uint32_t off, uint32_t v, const char *)
{
  gCciWrites.push_back({off, v});
  static_cast<Board *>(c)->wr(kCci0 + off, v);
}
static void mDelay(void *c, unsigned us) { static_cast<Board *>(c)->now += us; }
static void testCci()
{
  CciModel m;
  // the rear sensor "ready": powered and out of reset long ago
  m.b.ldo[kRailRearVddd].en = m.b.ldo[kRailRearVddio].en = 0x80;
  m.b.r[tlmmCfg(175)] = kTlmmOe;
  m.b.r[tlmmIo(175)] = kTlmmOut;
  m.b.r[tlmmCfg(6)] = kTlmmOe;
  m.b.r[tlmmIo(6)] = kTlmmOut;
  m.b.r[kMclkCc + mclkBranch(1)] = 1;
  m.b.at[Board::tRearReset] = 0;
  m.b.now = 100000;
  CciMaster c(CciIo{&m.b, mRd, mWr, mDelay});
  CHECK(c.init(kCciXo400k) == CciResult::ok && c.version == 0x20000000);
  CHECK(m.b.v(kCci0 + cciSclCtl(1)) == (20u << 16 | 28u) && m.b.v(kCci0 + cciMiscCtl(1)) == (6u << 4 | 3u));
  gCciWrites.clear();
  const uint8_t w[4] = {0x01, 0x00, 0x00, 0x01};
  CHECK(c.write(0x10, w, 4) == CciResult::ok);
  // SET_PARAM 0x101, then WRITE|4<<4 with 3 bytes in the first word and 1 in the second, REPORT|IRQ.
  std::vector<uint32_t> loads;
  for (auto &[off, v] : gCciWrites)
    if (off == cciLoad(1, 0)) loads.push_back(v);
  CHECK(loads.size() == 4 && loads[0] == 0x101 && loads[1] == (0x49u | 0x01u << 8 | 0x00u << 16 | 0x00u << 24) && loads[2] == 0x01 &&
        loads[3] == 0x108);
  CHECK(m.b.rearSlave.reg[0x0100] == 0x00 && m.b.rearSlave.reg[0x0101] == 0x01);
  m.b.rearSlave.reg[0x0002] = 0xa0;
  m.b.rearSlave.reg[0x0003] = 0x05;
  uint8_t out[4] = {};
  CHECK(c.readReg(0x10, 0x0000, 2, out, 4) == CciResult::ok);
  CHECK(out[0] == 0x38 && out[1] == 0xe1 && out[2] == 0xa0 && out[3] == 0x05);
  // NACK: halt, reset of master 1, the failure reported; the next transfer works again.
  const unsigned resets = c.resets;
  CHECK(c.readReg(0x11, 0x0000, 2, out, 2) == CciResult::nack && c.resets == resets + 1);
  CHECK(c.readReg(0x10, 0x0000, 2, out, 2) == CciResult::ok && out[0] == 0x38);
  CHECK(c.write(0x10, w, 12) == CciResult::tooLong);
}

static void testCciWaitPastErrors()
{
  // An error can precede a halt/reset acknowledgement and remain set when it arrives.
  struct DelayedAck {
    uint32_t irq = 0, pending = 0;
    unsigned halts = 0, resets = 0;
    static uint32_t rd(void *ctx, uint32_t off)
    {
      return off == kCciIrqStatus ? static_cast<DelayedAck *>(ctx)->irq : 0;
    }
    static void wr(void *ctx, uint32_t off, uint32_t value, const char *)
    {
      auto &f = *static_cast<DelayedAck *>(ctx);
      if (off == kCciIrqClear) {
        CHECK(!f.pending);
        f.irq &= ~value;
      } else if (off == kCciQueueStart) {
        f.irq |= cciNack(kCciMaster, 0) | cciQReport(kCciMaster, 0);
      } else if (off == kCciHaltReq || off == kCciResetCmd) {
        CHECK(!f.pending);
        f.irq |= cciErrors(kCciMaster);
        f.pending = off == kCciHaltReq ? cciHaltAck(kCciMaster) : kCciRstDone;
      }
    }
    static void delay(void *ctx, unsigned)
    {
      auto &f = *static_cast<DelayedAck *>(ctx);
      if (f.pending == cciHaltAck(kCciMaster)) ++f.halts;
      if (f.pending == kCciRstDone) ++f.resets;
      f.irq |= f.pending;
      f.pending = 0;
    }
  } f;
  CciMaster c(CciIo{&f, DelayedAck::rd, DelayedAck::wr, DelayedAck::delay});
  CHECK(c.init(kCciXo400k) == CciResult::ok && f.resets == 1 && !f.irq);
  const uint8_t bytes[] = {0x01, 0x00, 0x00};
  CHECK(c.write(0x10, bytes, sizeof bytes) == CciResult::nack);
  CHECK(f.halts == 1 && f.resets == 2 && !f.irq && (c.lastStatus & cciNack(kCciMaster, 0)));
  f.irq = cciQReport(0, 0);   // the other master's interrupt survives auxiliary recovery
  uint8_t out;
  CHECK(c.readAuxReg(0x0c, 0x03, &out, 1) == CciResult::nack);
  CHECK(f.halts == 2 && f.resets == 3 && f.irq == cciQReport(0, 0) && c.ready);
}

static void testCciAuxDeadline()
{
  CciModel m;
  m.b.ldo[kRailRearAfvdd].en = m.b.ldo[kRailRearVddio].en = 0x80;
  m.b.ldo[kRailRearAfvdd].mv = 2800;
  m.b.ldo[kRailRearVddio].mv = 1800;
  m.b.at[Board::tRearAfvdd] = 0;
  m.b.at[Board::tRearVddio] = 10000;
  m.b.now = 12000;
  CciMaster c(CciIo{&m.b, mRd, mWr, mDelay});
  CHECK(c.init(kCciXo100k) == CciResult::ok);
  m.b.r[kCci0 + kCciIrqStatus] = cciQReport(0, 0) | cciQReport(1, 0);
  m.b.focusFault = Board::FocusFault::noReset;
  m.b.focusNoHalt = true;
  const unsigned budget = CciMaster::kAuxPhaseUs;
  const uint64_t start = m.b.now;
  const uint8_t write[] = {0x03, 0x02, 0xcd};
  gCciWrites.clear();
  CHECK(c.startAuxWrite(0x0c, write, sizeof write, start) == CciResult::pending);
  const std::vector<std::pair<uint32_t, uint32_t>> expected = {
    {kCciIrqClear, cciQReport(1, 0)}, {kCciIrqGlobalClear, 1}, {cciLoad(1, 0), 0xc1}, {cciLoad(1, 0), 0xcd020339},
    {cciLoad(1, 0), 0x108}, {cciExecCount(1, 0), 3}, {kCciQueueStart, 4},
  };
  CHECK(gCciWrites == expected);
  CHECK(c.write(0x10, write, sizeof write) == CciResult::queueBusy && m.b.cciStarts == 1);
  CHECK(c.pollAux(start + budget - 1) == CciResult::pending && !c.resets);
  CHECK(c.pollAux(start + budget) == CciResult::pending && c.resets == 1 && c.auxCount == 3);
  CHECK(c.pollAux(start + 2 * budget) == CciResult::pending && m.b.focusRecoveries == 1);
  CHECK(c.pollAux(start + 3 * budget) == CciResult::resetTimeout && !c.ready && !c.auxPending());
  CHECK(m.b.now == start && m.b.cciStarts == 1 && m.b.violations.empty());
  CHECK(m.b.v(kCci0 + kCciIrqStatus) == cciQReport(0, 0));
}

static void testTables()
{
  // The generated header against data/camera/MANIFEST's counts (the build passes MANIFEST's path).
  const char *man = std::getenv("PIANO_CAMERA_MANIFEST");
  CHECK(man != nullptr);
  if (!man) return;
  FILE *f = std::fopen(man, "r");
  CHECK(f != nullptr);
  if (!f) return;
  char line[512];
  unsigned checked = 0, phyLines = 0;
  while (std::fgets(line, sizeof line, f)) {
    if (line[0] == '#') continue;
    char file[32], sha[80];
    int at = 0;
    if (std::sscanf(line, "%31s %79s %n", file, sha, &at) != 2) continue;
    std::string sensor(file);
    if (sensor == std::string(kCsiphyTableName) + ".tbl") {
      // The PHY table: one section, its entry count.
      char item[80];
      CHECK(std::sscanf(line + at, "%79s", item) == 1);
      CHECK(std::string(item) == "lanes:dphy-4lane=" + std::to_string(sizeof kCsiphyLaneRegs / sizeof kCsiphyLaneRegs[0]));
      ++phyLines;
      continue;
    }
    sensor = sensor.substr(0, sensor.find('.'));
    const char *p = line + at;
    char item[80];
    int used = 0;
    while (std::sscanf(p, "%79s%n", item, &used) == 1) {
      p += used;
      std::string it(item);
      const size_t colon = it.find(':'), eq = it.find('=');
      const std::string kind = it.substr(0, colon), name = it.substr(colon + 1, eq - colon - 1);
      const unsigned count = unsigned(std::atoi(it.c_str() + eq + 1));
      bool found = false;
      for (const CameraTableSection &s : kCameraTableSections)
        if (sensor == s.sensor && kind == s.kind && name == s.name) {
          found = true;
          unsigned writes = 0;
          for (uint32_t k = s.first; k < s.first + s.words; k += 2)
            if ((kCameraTableWords[k] >> 16) != 0xffff) ++writes;
          CHECK(writes == count);
          ++checked;
        }
      CHECK(found);
    }
  }
  std::fclose(f);
  CHECK(checked == sizeof kCameraTableSections / sizeof kCameraTableSections[0]);
  CHECK(phyLines == 1);
  // The PHY table: 103 entries (4 data lanes x 21 at 0x000/0x400/0x800/0xc00, the clock lane's 19 at 0xe00), five settle entries
  // (one per lane), five 209 us delays, 16 skew entries; the common block at 0x1000, its status words at +0x138.
  unsigned settle = 0, skew = 0, delays = 0, lanes[5] = {};
  for (const CsiphyLaneReg &e : kCsiphyLaneRegs) {
    settle += e.kind == 2;
    skew += e.kind == 7;
    delays += e.delayUs == 209;
    CHECK(e.offset < kCsiphyTableCommon && !(e.offset & 3) && (e.kind == 0 || e.kind == 2 || e.kind == 7));
    ++lanes[e.offset >= 0xe00 ? 4 : e.offset >> 10];
  }
  CHECK(settle == 5 && skew == 16 && delays == 5);
  CHECK(lanes[0] == 21 && lanes[1] == 21 && lanes[2] == 21 && lanes[3] == 21 && lanes[4] == 19);
  CHECK(kCsiphyTableCommon == 0x1000 && kCsiphyTableStatus == 0x138);
  // Spot checks: the rear's init starts with the page register; each mode's parameters; delays decode.
  const CameraTableSection *init = nullptr;
  for (const CameraTableSection &s : kCameraTableSections)
    if (!std::strcmp(s.sensor, "s5kjn1") && !std::strcmp(s.kind, "init")) init = &s;
  CHECK(init && kCameraTableWords[init->first] == (2u << 30 | 0x6028) && kCameraTableWords[init->first + 1] == 0x2400);
  bool rearMode = false, frontMode = false;
  for (const CameraTableMode &m : kCameraTableModes) {
    if (!std::strcmp(m.sensor, "s5kjn1") && m.width == 4080) rearMode = m.height == 3072 && m.a == 4352 && m.b == 4288;
    if (!std::strcmp(m.sensor, "ov32d40") && m.width == 3264 && m.height == 2448) frontMode = m.a == 4728 && m.b == 2820;
  }
  CHECK(rearMode && frontMode);
  for (uint32_t k = 0; k < sizeof kCameraTableWords / sizeof kCameraTableWords[0]; k += 2) {
    const uint32_t a = kCameraTableWords[k];
    if ((a >> 16) == 0xffff) CHECK((a & 0xffff) * 100 <= kCameraTableWords[k + 1]);
    else CHECK((a >> 30) >= 1 && ((a >> 16) & 0x3fff) == 0);
  }
}

// ========================================================================================================== level 3
// The board as c1 found it, with the camera AHB's source on the XO (a consistent state: PLL0 is off).
// A window's table pages one after another from pa.
static auto tablesAt(uint64_t pa) { return [pa](uint32_t off) { return pa + off; }; }
struct L3Rig : Rig {
  L3Rig()
  {
    tabletC1(b);
    b.r[kCamCc + kCcSlowAhbRcg + 4] = 0;
  }
  StreamResult run(Sensor w, StreamOptions o = StreamOptions(), PowerOptions po = PowerOptions())
  {
    if (!o.dramTop) o.dramTop = kDramTop;   // the kext passes the probed top (gDramBase + gDramSize); the model supplies it
    po.camss = true;
    po.votes = true;
    po.mclk24 = w == Sensor::rear;
    Survey s = survey();
    Session<TestOps> session(ops, po);
    Stream<TestOps> st(ops, session, o);
    StreamResult res = st.run(w, loader, pmic, so, s);
    plan = st.routePlan();
    return res;
  }
  RoutePlan plan;
};
// What level 3 leaves changed on purpose: CAMCC PLL0's and the MCLK PLL's configuration words (Linux writes them once, at its probe,
// and leaves the PLL configured in standby with RESET_N), the window's table pages.
static std::map<uint64_t, uint32_t> l3Snapshot(const Board &b)
{
  std::map<uint64_t, uint32_t> s = b.snapshot();
  for (uint32_t o = 0; o <= 0x30; o += 4) s.erase(kCamCc + kCcPll0 + o);
  for (uint32_t o : {0x0u, 0x10u, 0x1cu, 0x20u, 0x24u}) s.erase(kMclkCc + kMclkPll + o);
  // The SMMU's TLB invalidate and sync words are commands (write-only), not state.
  for (auto it = s.begin(); it != s.end();) {
    const uint64_t pa = it->first;
    const bool command = pa == kSmmu + 0x68 || pa == kSmmu + 0x70 ||
                         (pa >= kSmmu + 128 * 4096 && pa < kSmmu + kSmmuBytes && ((pa & 0xfff) == 0x618 || (pa & 0xfff) == 0x7f0));
    it = command ? s.erase(it) : std::next(it);
  }
  return s;
}
// The words the window's release keeps on purpose (CameraSmmu.h: a found value this SMMU would refuse): each must hold the kept value
// (S2CR fault; CBAR/CBA2R our stage-1 words), and they are then left out of the as-found comparison.
static std::map<uint64_t, uint32_t> withoutKept(std::map<uint64_t, uint32_t> s, const StreamResult &res, const RoutePlan &p, const Board &b)
{
  if (p.route != Route::window) return s;
  if (res.release.s2crKept) {
    CHECK(b.v(kSmmu + 0xc00 + 4 * p.slot) == kS2crFault);
    s.erase(kSmmu + 0xc00 + 4 * p.slot);
  }
  if (res.release.cbarKept) {
    CHECK(b.v(kSmmu + 0x1000 + 4 * p.bank) == iova::kCbarStage1 && b.v(kSmmu + 0x1800 + 4 * p.bank) == 1);
    s.erase(kSmmu + 0x1000 + 4 * p.bank);
    s.erase(kSmmu + 0x1800 + 4 * p.bank);
  }
  return s;
}
static bool asFound(const std::map<uint64_t, uint32_t> &before, const StreamResult &res, const RoutePlan &p, const Board &b)
{
  return same(withoutKept(before, res, p, b), withoutKept(l3Snapshot(b), res, p, b));
}
static void checkBars(const StreamResult &r, const Board &b)
{
  bool exact = true;
  for (unsigned band = 0; band < 8; ++band)
    for (unsigned p = 0; p < 4; ++p) exact = exact && r.stats.band[band][p] == b.rgb[band][p];
  CHECK(exact);
  CHECK(r.stats.ch[0].min == b.rgb[0][0] && r.stats.ch[3].max == b.rgb[7][3]);
}

static void testL3Rear()
{
  L3Rig r;
  const auto before = l3Snapshot(r.b);
  const StreamResult res = r.run(Sensor::rear);
  CHECK(res.ok && res.cleanOff && res.bufferFreed && res.failedStep == 0);
  for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
  CHECK(r.b.violations.empty() && res.refusedStores == 0);
  CHECK(res.route == Route::window && res.busAddr == kIovaWindowBase && res.pa == r.b.memPa && res.bytes == 16u << 20);
  CHECK(res.bufDone == 2 && res.sof >= 2 && res.eof >= 2 && res.lateFrames == 0 && r.b.smmuFaults == 0 && r.b.framesWritten >= 2);
  CHECK(res.settle == 29 && res.phyWritten == 87 && res.phySkipped == 16);
  CHECK(res.tableWrites == 7 + 30 + 278 + 1 + 1 && res.controlWrites == 5);   // start, init, the mode, on, off; 5 controls
  CHECK(res.stats.done && res.stats.guardIntact && res.stats.stride == 5100 && res.stats.written == 5100ull * 3072);
  checkBars(res, r.b);
  for (unsigned p = 0; p < 4; ++p) CHECK(res.stats.ch[p].count == 4080ull * 3072 / 4);
  // Everything as found: votes withdrawn, MM1 off, the SMMU's group and bank as found (but the found words this SMMU refuses: the
  // tablet's free S2CR 0x0300006e and a free bank's stage-2 CBAR 0, kept at fault and at our stage-1 words), TITAN_TOP collapsed
  // (the CAMSS blocks reset), the clocks, the branches, GCC, the pins and the rails.
  CHECK(res.release.s2crKept && res.release.cbarKept && !res.release.error);
  CHECK(r.plan.slot == 5 && r.plan.bank == 81 && r.plan.foundS2cr == 0x0300006eu);   // c3r's group and bank
  CHECK(asFound(before, res, r.plan, r.b));
  CHECK(!r.b.mm1On && !r.b.mxcVoted && r.ops.mmBusCalls.size() == 2 && r.ops.mmCalls.size() == 2);
  CHECK(r.b.allocs == 1 && r.b.frees == 1 && r.b.invalidates == 1 && r.b.cleans == 2);
  // Only the eight L3 tables of the 16 MiB frame buffer are linked.
  unsigned linked = 0;
  for (unsigned i = 0; i < 512; ++i) linked += (r.b.tableMem[512 + i] & 3) == 3;
  CHECK(linked == 8 && (r.b.tableMem[0] & 3) == 3);
  CHECK(r.b.tableMem[1024] == (r.b.memPa | 0x60000000000c43ull));   // never executable, not-global, accessed, read-write
  // The CSIPHY's version needs no store besides SHOW_REV_ID; the PLL0 configuration stays (standby, RESET_N).
  CHECK((r.b.v(kCamCc + kCcPll0) & kPllResetN) && !(r.b.v(kCamCc + kCcPll0) & kPllOutctrl) && r.b.v(kCamCc + kCcPll0 + kPllOpmode) == 0);
}

static void testL3Variants()
{
  // Frame mode pads the lines to 16 bytes: the statistics find the stride from the written extent.
  {
    L3Rig r;
    r.b.framePadded = true;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.ok && res.stats.stride == 5104 && res.stats.written == 5104ull * 3072);
    checkBars(res, r.b);
  }
  // The scene (no test pattern): the flat grey of the model.
  {
    L3Rig r;
    StreamOptions o;
    o.pattern = false;
    o.frames = 3;
    const StreamResult res = r.run(Sensor::rear, o);
    CHECK(res.ok && res.bufDone == 3 && res.stats.ch[0].mean() == 300 && res.stats.ch[3].mean() == 303);
    CHECK(res.stats.ch[1].hist[300 >> 7] == res.stats.ch[1].count);
    // the flat grey ignores the controls: the exposure loop's second sample says so and ends it
    CHECK(res.aeVerdict == AeVerdict::noResponse && res.aeCount == 2 && res.ae[0].exposure == 3840 && res.ae[0].gain == 192);
    CHECK(res.readBack && res.readExposure == 3840 && res.readGain == 192);
  }
  // The front: CSIPHY4, its 3264x1836 mode over the software I2C (880 writes), MCLK4 from the XO.
  {
    L3Rig r;
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::front);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && res.bytes == 8u << 20);
    // its driver's control defaults (exposure 1024, gain 7936, the test pattern off), read back
    CHECK(res.tableWrites == 1 + 811 + 54 + 4 + 4 && res.controlWrites == 4 && res.settle == 29);
    CHECK(res.readBack && res.readExposure == 1024 && res.readGain == 7936 && r.b.frontSlave.reg[0x3019] == 0xd2);
    CHECK(res.aeVerdict == AeVerdict::noResponse);
    CHECK(res.stats.stride == 4080 && res.stats.ch[2].mean() == 302);
    CHECK(asFound(before, res, r.plan, r.b));
  }
  // Bypass cannot contain a malformed frame. Refuse before allocating or arming hardware.
  {
    L3Rig r;
    r.b.r[kSmmu + 0x800 + 4 * 7] = 0x80000000u | kCamStream;
    r.b.r[kSmmu + 0xc00 + 4 * 7] = 1u << 16;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(!res.ok && res.cleanOff && res.failure == StreamFailure::refused && res.route == Route::bypass);
    CHECK(r.b.allocs == 0 && r.b.smmuStores == 0 && r.b.framesWritten == 0 && r.b.violations.empty());
  }
  // The stream's own exact group left faulting by the boot chain (redirected in place, then given back as found: its fault S2CR is
  // a configuration this SMMU has).
  {
    L3Rig r;
    r.b.r[kSmmu + 0x800 + 4 * 6] = 0x80000000u | kCamStream;
    r.b.r[kSmmu + 0xc00 + 4 * 6] = kS2crFault;
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.ok && res.route == Route::window && r.plan.window.reuse && r.plan.slot == 6 && !res.release.s2crKept && res.release.cbarKept);
    CHECK(r.b.violations.empty() && asFound(before, res, r.plan, r.b) && r.b.v(kSmmu + 0x800 + 4 * 6) == (0x80000000u | kCamStream));
  }
  // A group that translates through someone's bank: refused before any stream; nothing of the SMMU or the sensor's stream touched.
  {
    L3Rig r;
    r.b.r[kSmmu + 0x800 + 4 * 9] = 0x80000000u | kCamStream;
    r.b.r[kSmmu + 0xc00 + 4 * 9] = 12;
    r.b.r[kSmmu + (128 + 12) * 4096] = 1;   // the bank's SCTLR.M
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::rear);
    CHECK(!res.ok && res.failure == StreamFailure::refused && res.failedStep == -kStepL3Smmu && res.cleanOff && r.b.allocs == 0);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(asFound(before, res, r.plan, r.b) && r.b.violations.empty() && r.b.framesWritten == 0 && r.b.smmuStores == 0);
  }
}

static void testL3Failures()
{
  struct Case {
    const char *what;
    std::function<void(L3Rig &)> inject;
    int step;
    StreamFailure failure;
  };
  const Case cases[] = {
    {"PLL0 never locks", [](L3Rig &r) { r.b.pll0NoLock = true; }, kStepL3Pll, StreamFailure::pll},
    {"MM1 refused", [](L3Rig &r) { r.ops.mmBusFail = true; }, kStepL3Bus, StreamFailure::votes},
    {"no frame buffer", [](L3Rig &r) { r.b.dmaFail = true; }, kStepL3Memory, StreamFailure::memory},
    {"CSID reset stuck", [](L3Rig &r) { r.b.csidResetStuck = true; }, kStepL3CsidReset, StreamFailure::csidReset},
    {"the sensor never streams", [](L3Rig &r) { r.b.sensorMute = true; }, kStepL3Stream, StreamFailure::noFrame},
    {"the sensor is missing", [](L3Rig &r) { r.b.rearAbsent = true; }, kStepL3Sensor, StreamFailure::sensor},
  };
  for (const Case &k : cases) {
    L3Rig r;
    k.inject(r);
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::rear);
    const bool ok = !res.ok && res.failedStep == -k.step && res.failure == k.failure && res.cleanOff && r.b.violations.empty() &&
                    asFound(before, res, r.plan, r.b) && !r.b.mm1On && !r.b.mxcVoted && r.b.frees == r.b.allocs;
    if (!ok)
      std::printf("  L3 %s: step %d failure %s clean %d violations %zu\n", k.what, -res.failedStep, streamFailureName(res.failure),
                  res.cleanOff, r.b.violations.size());
    CHECK(ok);
  }
  // TITAN_TOP already on (someone else's CAMSS): refused before any level 3 store.
  {
    L3Rig r;
    r.b.r[kCamCc + kCcGdscClk] = 1;
    r.b.r[kCamCc + kGdscTitanTop] = kGdscPwrOn | 0x00222000;   // powered and requested on (someone else's)
    r.b.r[kCamCc + kGdscTitanTop + 4] = kGdscCfgUpDone;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(!res.ok && res.failure == StreamFailure::refused && res.failedStep == -kStepL3Sensor && res.writes == 0);
  }
  // An overflow into the guard (64 lines more than the mode): reported, not ok, still clean.
  {
    L3Rig r;
    r.b.extraLines = 64;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(!res.ok && res.bufDone == 2 && !res.stats.guardIntact && res.cleanOff && r.b.violations.empty() && r.b.smmuFaults == 0);
  }
  // An overflow past the buffer: the window faults it (nothing reaches other memory), the guard says so.
  {
    L3Rig r;
    r.b.extraLines = 400;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(!res.ok && !res.stats.guardIntact && r.b.smmuFaults > 0 && r.b.violations.empty() && res.cleanOff);
  }
}

static void testL3Stops()
{
  for (int step : {kStepL3Sensor, kStepL3Axi, kStepL3Pll, kStepL3Clocks, kStepL3Versions, kStepL3Smmu, kStepL3Memory, kStepL3CsidReset,
                   kStepL3Wm, kStepL3Csid, kStepL3Phy, kStepL3Sensor2}) {
    L3Rig r;
    StreamOptions o;
    o.stopAt = step;
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::rear, o);
    const bool ok = res.failure == StreamFailure::stopped && res.failedStep == -step && res.cleanOff && r.b.violations.empty() &&
                    asFound(before, res, r.plan, r.b) && r.b.frees == r.b.allocs && !r.b.mm1On;
    if (!ok) std::printf("  L3 stop at %d: failure %s clean %d\n", step, streamFailureName(res.failure), res.cleanOff);
    CHECK(ok);
  }
}

// The model's SMMU rules themselves (the tablet's c1 SMMU): the old release's store of c3r's found S2CR, a stage-2 CBAR on a stage-1
// only SMMU, and TLB maintenance without the camera NoC are each caught as a violation (each was, or could be, an abort).
static void testSmmuRules()
{
  Board b;
  tabletC1(b);
  b.wr(kSmmu + 0xc00 + 4 * 5, 0x0300006eu);   // c3rp/c3r: "Unhandled implementation specific error" right after this store
  CHECK(b.violations.size() == 1 && b.violations[0].find("S2CR 5") != std::string::npos);
  b.wr(kSmmu + 0x1000 + 4 * 81, 0);           // CBAR "stage 2" (IDR0 has no S2TS)
  CHECK(b.violations.size() == 2);
  b.wr(kSmmu + 0x70, 0xffffffffu);            // TLB sync with MM1 off, HF AXI off, the camera NoC unclocked
  CHECK(b.violations.size() == 3);
  b.wr(kSmmu + 0xc00 + 4 * 5, kS2crFault);    // what the release now leaves
  b.wr(kSmmu + 0x1000 + 4 * 81, iova::kCbarStage1);
  CHECK(b.violations.size() == 3 && b.v(kSmmu + 0xc00 + 4 * 5) == kS2crFault);
  CHECK(!s2crRestorable(0x0300006eu, 83) && s2crRestorable(kS2crFault, 83) && s2crRestorable(1u << 16, 83) && s2crRestorable(82, 83));
  CHECK(!cbarRestorable(0, 0x4c017e7fu) && cbarRestorable(iova::kCbarStage1, 0x4c017e7fu) && cbarRestorable(0, 0x6c017e7fu));
}

static void testSmmuOasGate()
{
  {
    Board b;
    tabletC1(b);
    b.r[kSmmu + iova::kIdr2] = 1u << 4 | iova::kIdr2Ptfs4k;   // 36-bit output (OAS 1)
    const RoutePlan plan = planRoute(kSmmuBytes, kDramTop, [&](uint32_t off) { return b.v(kSmmu + off); });
    CHECK(plan.route == Route::window && plan.window.pasize == 1);   // 36 bits reach the 24 GB probed top
    const RoutePlan widerDram = planRoute(kSmmuBytes, (1ull << 36) + 4096, [&](uint32_t off) { return b.v(kSmmu + off); });
    CHECK(widerDram.route == Route::refused);

    using namespace piano_ram_fixture;
    constexpr uint32_t bytes = kIovaBlockBytes + 2 * iova::kPageBytes;
    uint64_t tables[iova::tableBytes(bytes) / sizeof(uint64_t)]{};
    const auto scatter = [&](uint32_t offset) {
      return managed[(offset / iova::kPageBytes) % 3] + offset % blockBytes;
    };
    iova::Window window;
    CHECK(iova::buildWindow(window, tables, tablesAt(managed[0] + (1u << 20)), bytes, kIovaWindowBase, 1ull << 36,
                            [&](uint32_t off) {
                              const uint64_t pa = scatter(off);
                              return pianoram::pageManaged(pa, managedPage) ? pa : 0;
                            }));
    for (uint32_t off = 0; off < bytes; off += iova::kPageBytes)
      CHECK(iova::translate(window, kIovaWindowBase + off + 4095) == scatter(off) + 4095);
    CHECK(iova::translate(window, kIovaWindowBase - 1) == 0);
    CHECK(iova::translate(window, kIovaWindowBase + bytes) == 0);
    for (uint64_t bad : firmware) {
      CHECK(!iova::buildWindow(window, tables, tablesAt(managed[0]), bytes, kIovaWindowBase, 1ull << 36,
                               [&](uint32_t off) {
                                 const uint64_t pa = off == kIovaBlockBytes ? bad : scatter(off);
                                 return pianoram::pageManaged(pa, managedPage) ? pa : 0;
                               }));
      CHECK(iova::translate(window, kIovaWindowBase) == 0);
    }
  }
  {
    Board b;
    tabletC1(b);
    b.r[kSmmu + iova::kIdr2] = iova::kIdr2Ptfs4k;   // 32-bit output (OAS 0)
    const RoutePlan plan = planRoute(kSmmuBytes, kDramTop, [&](uint32_t off) { return b.v(kSmmu + off); });
    CHECK(plan.route == Route::refused);
    CHECK(std::strcmp(plan.why, "the SMMU's output size does not reach the probed DRAM top") == 0);
  }
  {
    Board b;
    tabletC1(b);
    const RoutePlan plan = planRoute(kSmmuBytes, 0, [&](uint32_t off) { return b.v(kSmmu + off); });
    CHECK(plan.route == Route::refused && std::strcmp(plan.why, "the DRAM top was not probed") == 0);
  }
}

// c3rp/c3r's teardown (2026-11-12): the window released while the camera NoC is voted and clocked, before anything it depends on goes;
// the found words this SMMU refuses kept; the report (the chip ID first) logged before the power-down; the order of the events.
static void testL3Teardown()
{
  for (int stop : {0, int(kStepL3Sensor2)}) {   // c3r, and c3rp (stopped before stream-on)
    L3Rig r;
    StreamOptions o;
    o.stopAt = stop;
    const auto before = l3Snapshot(r.b);
    const StreamResult res = r.run(Sensor::rear, o);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(r.b.violations.empty() && res.cleanOff && res.bufferFreed && asFound(before, res, r.plan, r.b));
    CHECK(stop ? (res.failure == StreamFailure::stopped && res.failedStep == -kStepL3Sensor2 && !res.streamed) : res.ok);
    const Board &b = r.b;
    const long wm = b.lastEvent("wm off"), rdi = b.lastEvent("rdi stop"), sync = b.lastEvent("smmu sync"), camnoc = b.lastEvent("camnoc off"),
               hf = b.lastEvent("hf axi off"), mm1 = b.lastEvent("mm1 off"), titan = b.lastEvent("titan off"), mxc = b.lastEvent("mxc off");
    const long phy = b.lastEvent("phy off"), reset = b.lastEvent("csid reset");
    CHECK(wm >= 0 && wm < rdi && rdi < phy && phy < reset && reset < sync);
    CHECK(sync < camnoc && camnoc < hf && hf < mm1 && mm1 < titan && titan < mxc);
    const long id = r.ops.logIndex("rear S5KJN1: chip ID 0x38e1 (expected 0x38e1): OK over CCI0 master 1"),
               report = r.ops.logIndex("level 3 (before the power-down): rear S5KJN1 4080x3072 RAW10"), down = r.ops.logIndex("step 340"),
               kept = r.ops.logIndex("smmu: group 5's S2CR left at fault (00020000): the found 0300006e"),
               found = r.ops.logIndex("smmu: window: group 5 (found smr 00000000 s2cr 0300006e: not restorable), bank 81 of 83");
    CHECK(id >= 0 && found > id && report > found && down > report && kept > down);
    CHECK(r.ops.logIndex("route: our translating window") > report && r.ops.logIndex("route: our translating window") < down);
    if (stop) CHECK(r.ops.logIndex("stopped before stream-on (piano-camera-stop=312)") > 0 && r.b.framesWritten == 0);
    else CHECK(r.ops.logIndex("frame: row 3071: 4080 of 5100 bytes not the fill") > report && r.ops.logIndex("stream: frame 2: SOF +") > report);
  }
}

// The stream's diagnostics: per-frame times, a stale BUF_DONE at stream-on (not a frame), a BUF_DONE left before stream-on (logged
// and cleared), the first rows' bytes.
static void testL3Diagnostics()
{
  {
    L3Rig r;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.ok && res.bufDone == 2 && res.staleBufDone == 0 && res.preBuf == 0);
    CHECK(res.bufUs[0] >= 33000 && res.bufUs[1] >= res.bufUs[0] + 33000 && res.bufUs[1] <= res.bufUs[0] + 34000);
    CHECK(res.sofUs[0] && res.sofUs[0] <= res.bufUs[0] && res.eofUs[1] > res.bufUs[0] && res.eofUs[1] <= res.bufUs[1]);
    CHECK(res.phyFirstRead && res.firstFrameUs == res.bufUs[0] && res.lastIntervalUs >= 33000);
    // The bars' values have no low bits: each group's fifth byte is 0, so 4 of 5 bytes of a row are not the fill.
    CHECK(res.stats.rowIndex[0] == 0 && res.stats.rowIndex[4] == 3071 && res.stats.rowNonzero[0] == 4080 && res.stats.rowNonzero[4] == 4080);
    CHECK(!std::memcmp(res.stats.rowHead[0], res.stats.head, 16) && res.stats.rowHead[1][0] == uint8_t(r.b.rgb[0][2] >> 2));
  }
  {
    L3Rig r;
    r.b.staleBufDoneAtStart = true;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.ok && res.staleBufDone == 1 && res.bufDone == 2 && res.bufUs[0] >= 33000 && r.b.violations.empty());
  }
  {
    L3Rig r;
    r.b.bufDoneAtRdiStart = true;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.ok && res.preBuf == kCsidBufRdi0 && res.staleBufDone == 0 && res.bufDone == 2 && res.bufUs[0] >= 33000);
    CHECK(r.ops.logIndex("stream: before stream-on: top 00000000 buf-done 00000002") > 0);
  }
  {   // no frame at all: the deadline, the report still before the power-down
    L3Rig r;
    r.b.sensorMute = true;
    const StreamResult res = r.run(Sensor::rear);
    CHECK(res.failure == StreamFailure::noFrame && res.cleanOff && r.b.violations.empty() && res.streamUs >= 1000000);
    CHECK(r.ops.logIndex("level 3 (before the power-down): rear S5KJN1 4080x3072 RAW10: FAILED at step 320") <
          r.ops.logIndex("step 340"));
  }
}

static void testL3Allowlist()
{
  Board b;
  TestOps ops{b};
  Session<TestOps> s(ops, PowerOptions());
  Stream<TestOps> st(ops, s, StreamOptions());
  CHECK(st.writable(kGcc + kGccCameraHfAxi) && st.writable(csiphyBase(1) + 0x1014) && st.writable(kCsidLite0 + kCsidRdiCfg0));
  CHECK(st.writable(kTfeLite0 + kWm0 + kWmCfg) && st.writable(kCamCc + kCcCphyRxRcg + 4) && st.writable(kCamCc + kCcCsiphy1));
  CHECK(!st.writable(csiphyBase(4)) && !st.writable(kCamCc + kCcCsiphy4) && !st.writable(kTfeLite0 + kWm0 + 0x100));
  CHECK(!st.writable(kGcc + kGccCameraAhb) && !st.writable(kCamCc + kGdscTfe0) && !st.writable(kCamCc + kGdscTitanTop));
  CHECK(!st.writable(kSmmu + 0x800) && !st.writable(kSmmu + 0x68) && !st.writable(kBlocks[0].pa) && !st.writable(kCsidLite0 + 0xa00));
  CHECK(!st.writable(kCamCc + 0x1000) && !st.writable(kTfeLite0 + 0x1000) && !st.writable(kCci0));
}

// The statistics alone: RAW10 unpacking (the low bits in the fifth byte), the bands, the histogram, the guard.
static void testFrameStats()
{
  const unsigned w = 16, h = 4;
  std::vector<uint8_t> buf(4096, 0);
  for (unsigned y = 0; y < h; ++y)
    for (unsigned x = 0; x < w; x += 4) {
      uint8_t *g = buf.data() + y * raw10Bytes(w) + x / 4 * 5;
      for (unsigned k = 0; k < 4; ++k) {
        const unsigned v = (x + k) * 64 + y;   // 10 bits
        g[k] = uint8_t(v >> 2);
        g[4] |= uint8_t((v & 3u) << (2 * k));
      }
    }
  const uint32_t frame = raw10Bytes(w) * h;
  for (uint32_t i = frame; i < 4096; ++i) buf[i] = 0xa5;
  FrameStats s;
  frameStats(buf.data(), 4096, frame, w, h, s);
  CHECK(s.done && s.guardIntact && s.stride == 20 && s.written == frame);
  CHECK(s.ch[0].min == 0 && s.ch[1].max == 15 * 64 + 2 && s.ch[3].count == 16);
  CHECK(s.band[0][0] == 1 && s.band[0][1] == 65 && s.band[7][3] == 15 * 64 + 2);   // two pixels a band, rows 0 and 2 (or 1 and 3)
  CHECK(s.ch[0].hist[0] == 2 && s.ch[0].hist[7] == 2);   // x = 0, 2 (v < 128) and x = 14 (896..): the 8 bins of 128
  buf[frame + 10] = 0;
  frameStats(buf.data(), 4096, frame, w, h, s);
  CHECK(!s.guardIntact && s.guardFirstBad == 10);
  uint8_t shortFrame[5] = {};
  frameStats(shortFrame, sizeof shortFrame, sizeof shortFrame, 4, 1, s);
  CHECK(s.done && s.stride == 5 && s.rowNonzero[1] == 0);
  frameStats(shortFrame, sizeof shortFrame, sizeof shortFrame + 1, 4, 1, s);
  CHECK(!s.done);
  frameStats(shortFrame, sizeof shortFrame, sizeof shortFrame, 6, 1, s);
  CHECK(!s.done);
  frameStats(shortFrame, sizeof shortFrame, sizeof shortFrame, UINT32_MAX - 3, UINT32_MAX, s);
  CHECK(!s.done);
}

// The exposure loop (CameraStream.h): on the model's lit scene (its value follows exposure x gain a frame late) both sensors reach
// the target from their drivers' defaults, the final frames' means with them; a black scene ends DARK at the longest exposure and
// the highest gain, a blinding one saturated at the shortest and lowest; the colour bars never run it; piano-camera-ae=0 neither.
static void testExposureLoop()
{
  const unsigned target = StreamOptions().aeTarget;
  auto near = [&](uint32_t mean) { return mean >= 64 + target - target / 4 && mean <= 64 + target + target / 4; };
  for (Sensor w : {Sensor::rear, Sensor::front}) {
    for (uint64_t scene : {20ull, 1ull, 400ull}) {   // too bright at the defaults, too dim, much too bright
      L3Rig r;
      r.b.scene[w == Sensor::rear ? 0 : 1] = scene;
      StreamOptions o;
      o.pattern = false;
      const StreamResult res = r.run(w, o);
      const bool ok = res.ok && res.aeVerdict == AeVerdict::converged && near(res.stats.ch[0].mean()) && near(res.ae[res.aeCount - 1].mean[0]);
      if (!ok)
        std::printf("  ae %s scene %llu: %s after %u samples, final mean %u (exposure %u gain %u)\n", w == Sensor::rear ? "rear" : "front",
                    (unsigned long long)scene, aeVerdictName(res.aeVerdict), res.aeCount, res.stats.ch[0].mean(), res.exposure, res.gain);
      if (!ok)
        for (unsigned i = 0; i < res.aeCount; ++i)
          std::printf("    sample %u: exposure %u gain %u means %u/%u/%u/%u above %u sat %u\n", i + 1, res.ae[i].exposure, res.ae[i].gain,
                      res.ae[i].mean[0], res.ae[i].mean[1], res.ae[i].mean[2], res.ae[i].mean[3], res.ae[i].above, res.ae[i].satPermille);
      CHECK(ok && res.cleanOff && r.b.violations.empty());
      CHECK(res.aeCount >= 2 && res.aeFrames >= 1 + 3 * (res.aeCount - 1) && res.bufDone == 2);
      const ExposureFacts &f = w == Sensor::rear ? kRearExposure : kFrontExposure;
      CHECK(res.ae[0].exposure == (w == Sensor::rear ? 3840u : f.eDefault) && res.ae[0].gain == f.gDefault);
      CHECK(res.exposure >= f.eMin && res.gain >= f.gMin && res.gain <= f.gMax);
    }
  }
  {   // the tablet's padded rear lines (5104): the samples find the stride
    L3Rig r;
    r.b.framePadded = true;
    r.b.scene[0] = 20;
    StreamOptions o;
    o.pattern = false;
    const StreamResult res = r.run(Sensor::rear, o);
    CHECK(res.ok && res.aeVerdict == AeVerdict::converged && near(res.stats.ch[0].mean()) && res.stats.stride == 5104);
    CHECK(res.ae[0].mean[0] + 3 == res.ae[0].mean[3]);   // whole pixel groups: the four positions 0..3 apart, as the model writes them
  }
  {   // no light
    L3Rig r;
    r.b.sceneBlack = true;
    const StreamResult res = r.run(Sensor::front);
    CHECK(res.ok && res.aeVerdict == AeVerdict::dark && res.exposure == 2820 - 12 && res.gain == kFrontExposure.gMax);
    CHECK(std::any_of(r.ops.log.begin(), r.ops.log.end(), [](const std::string &l) { return l.find("DARK at the longest") != std::string::npos; }));
  }
  {   // blinding
    L3Rig r;
    r.b.scene[0] = 1000000;
    StreamOptions o;
    o.pattern = false;
    const StreamResult res = r.run(Sensor::rear, o);
    CHECK(res.ok && res.aeVerdict == AeVerdict::bright && res.exposure == kRearExposure.eMin && res.gain == kRearExposure.gMin);
  }
  {   // the colour bars and piano-camera-ae=0: no loop; the bars keep the option's gain
    L3Rig r;
    r.b.scene[0] = 20;
    const StreamResult bars = r.run(Sensor::rear);
    CHECK(bars.ok && bars.aeVerdict == AeVerdict::none && bars.aeFrames == 0 && bars.gain == 64);
    L3Rig q;
    q.b.scene[1] = 20;
    StreamOptions o;
    o.ae = false;
    const StreamResult off = q.run(Sensor::front, o);
    CHECK(off.ok && off.aeVerdict == AeVerdict::none && off.exposure == 1024 && off.gain == 7936);
  }
  // the rule alone: converged inside a quarter, no response, the limits
  uint64_t next = 0;
  AeStep s;
  s.above = 150;
  CHECK(aeRule(s, nullptr, 1000, 0, 10, 100000, 160, next) == AeVerdict::converged);
  s.above = 40;
  CHECK(aeRule(s, nullptr, 1000, 0, 10, 100000, 160, next) == AeVerdict::none && next == 4000);
  AeStep p = s;
  CHECK(aeRule(s, &p, 4000, 1000, 10, 100000, 160, next) == AeVerdict::noResponse);
  s.above = 0;
  CHECK(aeRule(s, nullptr, 100000, 0, 10, 100000, 160, next) == AeVerdict::dark);
  s.above = 30;
  CHECK(aeRule(s, nullptr, 100000, 0, 10, 100000, 160, next) == AeVerdict::dim);
  s.above = 900;
  s.satPermille = 600;
  CHECK(aeRule(s, nullptr, 10, 0, 10, 100000, 160, next) == AeVerdict::bright);
  uint32_t e = 0, g = 0;
  CHECK(aeSplit(kFrontExposure, 2808, 1024ull * 7936, e, g));
  CHECK(e == 2808 && g >= 2893 && g <= 2895);   // the exposure first, at the lowest gain, then the gain
  CHECK(aeSplit(kRearExposure, 4266, 100ull * 32, e, g) && e == 100 && g == 32);
  CHECK(aeSplit(kRearExposure, 4266, UINT64_MAX, e, g) && e == 4266 && g == kRearExposure.gMax);
  CHECK(aeSplit(kRearExposure, 22, 22 * 32 + 11, e, g) && e == 22 && g == 33);
  ExposureFacts invalid = kRearExposure;
  invalid.gMin = 0;
  CHECK(!aeSplit(invalid, 4266, 1000, e, g));
  invalid = kRearExposure;
  invalid.eMin = 0;
  CHECK(!aeSplit(invalid, 0, 1000, e, g) && e == 22 && g == 33);

  s = AeStep{};
  CHECK(aeRule(s, nullptr, UINT64_MAX / 2, 0, 1, UINT64_MAX - 1, 160, next) == AeVerdict::none);
  CHECK(next == UINT64_MAX - 1);
  s.above = 20;
  CHECK(aeRule(s, nullptr, UINT64_MAX / 2, 0, 1, UINT64_MAX, 160, next) == AeVerdict::none);
  CHECK(next == UINT64_MAX);
  s.above = 400;
  CHECK(aeRule(s, nullptr, UINT64_MAX - 2, 0, 1, UINT64_MAX, 160, next) == AeVerdict::none);
  CHECK(next == (UINT64_MAX - 2) / 5 * 2 + 1);
  p = s;
  const uint64_t unit = UINT64_MAX / 7;
  CHECK(aeRule(s, &p, 7 * unit, 5 * unit, 1, UINT64_MAX, 160, next) == AeVerdict::noResponse);
  CHECK(aeRule(s, &p, 7 * unit - 1, 5 * unit, 1, UINT64_MAX, 160, next) == AeVerdict::none);
  s.above = UINT32_MAX;
  CHECK(aeRule(s, nullptr, 1000, 0, 1, UINT64_MAX, UINT32_MAX, next) == AeVerdict::converged);
}

static void testAeHighlightBoundary()
{
  CHECK(!StreamOptions().aeV2);
  AeStep sample;
  sample.above = 160;
  uint64_t next = 0;
  // Preserve the legacy boundary and the original no-op steps verdict with V2 off.
  sample.satPermille = 49;
  CHECK(aeRule(sample, nullptr, 4096, 0, 256, 65536, 160, next) == AeVerdict::converged && next == 4096);
  for (unsigned saturation : {50u, 250u}) {
    sample.satPermille = saturation;
    CHECK(aeRule(sample, nullptr, 4096, 0, 256, 65536, 160, next) == AeVerdict::steps && next == 4096);
  }
  sample.satPermille = 251;
  CHECK(aeRule(sample, nullptr, 4096, 0, 256, 65536, 160, next) == AeVerdict::none && next == 1024);
}

static void testAeV2Highlights()
{
  constexpr uint64_t initialEv = 4096;
  uint64_t next = 0;
  for (unsigned saturation = 50; saturation <= 250; ++saturation) {
    AeV2State v2;
    AeStep sample;
    sample.above = 160;
    sample.satPermille = saturation;
    CHECK(aeRule(sample, nullptr, initialEv, 0, 256, 65536, 160, next, &v2) == AeVerdict::none);
    const uint64_t recoveredEv = next;
    CHECK(recoveredEv == initialEv * (1000 - saturation) / 1000 && recoveredEv < initialEv);

    AeStep recovered = sample;
    recovered.above = 140;
    recovered.satPermille = 49;
    CHECK(aeRule(recovered, &sample, recoveredEv, initialEv, 256, 65536, 160, next, &v2) == AeVerdict::converged);
    CHECK(next == recoveredEv);
  }
  AeV2State v2;
  AeStep sample;
  sample.above = 160;
  sample.satPermille = 251;
  CHECK(aeRule(sample, nullptr, initialEv, 0, 256, 65536, 160, next, &v2) == AeVerdict::none && next == 1024);
}

static void testAeV2Damping()
{
  constexpr uint64_t initialEv = 1u << 20;
  constexpr uint64_t evMin = 256, evMax = 8 * initialEv;
  AeV2State v2;
  AeStep sample, previous;
  uint64_t next = 0;
  sample.above = 160;
  CHECK(aeRule(sample, nullptr, initialEv, 0, evMin, evMax, 160, next, &v2) == AeVerdict::converged);
  for (unsigned mean : {125u, 195u, 125u, 195u}) {
    sample.above = mean;
    CHECK(aeRule(sample, nullptr, initialEv, 0, evMin, evMax, 160, next, &v2) == AeVerdict::converged && next == initialEv);
  }
  AeV2State fresh;
  CHECK(aeRule(sample, nullptr, initialEv, 0, evMin, evMax, 160, next, &fresh) == AeVerdict::none && next < initialEv);

  // Both phases cross the hold band. Each reversal halves the maximum
  // movement, then continued alternation holds the same exposure.
  uint64_t ev = initialEv, prevEv = 0;
  for (unsigned i = 0; i < 10; ++i) {
    const bool under = i % 2;
    sample.above = under ? 116 : 204;
    const auto verdict = aeRule(sample, i ? &previous : nullptr, ev, prevEv, evMin, evMax, 160, next, &v2);
    if (i < 3) {
      CHECK(verdict == AeVerdict::none && (under ? next > ev : next < ev));
      if (i == 1) CHECK(next - ev <= (prevEv - ev) / 2);
      if (i == 2) CHECK(ev - next <= (ev - prevEv) / 2);
    } else {
      CHECK(verdict == AeVerdict::converged && next == ev);
    }
    previous = sample;
    prevEv = ev;
    ev = next;
  }
  sample.above = 190;
  CHECK(aeRule(sample, &previous, ev, ev, evMin, evMax, 160, next, &v2) == AeVerdict::converged && next == ev);
  previous = sample;
  sample.above = 116;
  CHECK(aeRule(sample, &previous, ev, ev, evMin, evMax, 160, next, &v2) == AeVerdict::converged && next == ev);
  previous = sample;
  CHECK(aeRule(sample, &previous, ev, prevEv, evMin, evMax, 160, next, &v2) == AeVerdict::none && next == ev * 160 / 116);
  sample.satPermille = 50;
  CHECK(aeRule(sample, &previous, ev, prevEv, evMin, evMax, 160, next, &v2) == AeVerdict::none && next < ev);

  // A linear, two-level light source changes the measured mean with EV.
  // Both phases settle at the same EV after the initial reversals.
  v2 = {};
  ev = 18000;
  prevEv = 0;
  sample.satPermille = 0;
  for (unsigned i = 0; i < 12; ++i) {
    sample.above = uint32_t(ev * (i % 2 ? 10 : 16) / 1000);
    const auto verdict = aeRule(sample, i ? &previous : nullptr, ev, prevEv, evMin, evMax, 160, next, &v2);
    if (i < 3) CHECK(verdict == AeVerdict::none);
    else CHECK(verdict == AeVerdict::converged && next == ev);
    previous = sample;
    prevEv = ev;
    ev = next;
  }
}

static void testAeV2Bounds()
{
  AeV2State v2;
  AeStep sample;
  sample.above = 160;
  sample.satPermille = 50;
  uint64_t next = 0;
  CHECK(aeRule(sample, nullptr, UINT64_MAX, 0, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::none);
  CHECK(next == UINT64_MAX - UINT64_MAX / 20 - 1);
  sample.satPermille = 250;
  CHECK(aeRule(sample, nullptr, UINT64_MAX, 0, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::none);
  CHECK(next == UINT64_MAX - UINT64_MAX / 4 - 1);
  CHECK(aeRule(sample, nullptr, 2, 0, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::none && next == 1);
  CHECK(aeRule(sample, nullptr, 1, 0, 1, 1, 160, next, &v2) == AeVerdict::bright && next == 1);

  sample = {};
  CHECK(aeRule(sample, nullptr, UINT64_MAX / 2, 0, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::none);
  CHECK(next == UINT64_MAX);
  CHECK(aeRule(sample, nullptr, UINT64_MAX, 0, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::dark && next == UINT64_MAX);
  sample.above = 400;
  const uint64_t unit = UINT64_MAX / 7;
  CHECK(aeRule(sample, &sample, 7 * unit, 5 * unit, 1, UINT64_MAX, 160, next, &v2) == AeVerdict::noResponse);

  sample.exposure = 4266;
  sample.gain = 2000;
  const uint64_t ev = uint64_t(sample.exposure) * sample.gain;
  uint32_t e = 0, g = 0;
  CHECK(aeSplit(kRearExposure, 4266, ev - 1, e, g) && e == sample.exposure && g == sample.gain);
  CHECK(aeSplit(kRearExposure, 4266, ev - 1, e, g, &sample) && e == 4265 && g == 2000);
  CHECK(aeSplit(kRearExposure, 4266, ev + 1, e, g, &sample) && e == 4266 && g == 2001);
}

static void testAeV2Stream()
{
  // The modeled RAW10 scene starts at mean 160 with roughly 11% clipped.
  // The same real Stream path either keeps the default exposure or recovers it.
  auto setScene = [](L3Rig &r) {
    r.b.scene[1] = 2;
    r.b.highlightScene = 30;
    r.b.highlightColumns = 352;
  };
  L3Rig finite;
  setScene(finite);
  StreamOptions options;
  options.aeV2 = false;
  const auto off = finite.run(Sensor::front, options);
  CHECK(off.ok && off.cleanOff && off.ae[0].above == 160 && off.ae[0].satPermille == 107);
  CHECK(off.aeVerdict == AeVerdict::steps && off.aeCount == 1 && off.aeWrites == 0);
  CHECK(off.exposure == kFrontExposure.eDefault && off.gain == kFrontExposure.gDefault);

  L3Rig enabled;
  setScene(enabled);
  options.aeV2 = true;
  const auto on = enabled.run(Sensor::front, options);
  CHECK(on.ok && on.cleanOff && on.ae[0].above == off.ae[0].above && on.ae[0].satPermille == off.ae[0].satPermille);
  CHECK(on.aeVerdict == AeVerdict::converged && on.aeCount == 2 && on.aeWrites == 2 && on.ae[1].satPermille == 0);
  CHECK(uint64_t(on.exposure) * on.gain < uint64_t(off.exposure) * off.gain);

  L3Rig live;
  setScene(live);
  live.ops.liveLimit = 2 * 12;  // Same highlight settling time at native publication rate.
  options.live = true;
  const auto streaming = live.run(Sensor::front, options);
  CHECK(streaming.ok && streaming.cleanOff && streaming.aeVerdict == AeVerdict::converged && streaming.aeCount >= 2);
  CHECK(streaming.aeWrites && uint64_t(streaming.exposure) * streaming.gain < uint64_t(off.exposure) * off.gain);
  const uint64_t highlight = kRawBlack + live.b.highlightScene * streaming.exposure * streaming.gain / kFrontExposure.gUnit / 1000;
  CHECK(highlight < 928);
}

static void testLiveShutterGrid()
{
  const auto &rear = *tableMode("s5kjn1", 4080, 3072), &rearFull = *tableMode("s5kjn1", 8160, 6144);
  const auto &front = *tableMode("ov32d40", 3264, 1836), &frontFull = *tableMode("ov32d40", 6528, 4896);
  CHECK(exposureMax(rear, true) == 4266 && exposureMax(rearFull, true) == 6356);
  CHECK(exposureMax(front, false) == 2808 && exposureMax(frontFull, false) == 2539);
  const auto r = shutterGrid(rear, true, 50), f = shutterGrid(front, false, 50);
  CHECK(r.lines(1) == 1287 && r.lines(2) == 2574 && r.lines(3) == 3860);
  CHECK(f.lines(1) == 846 && f.lines(2) == 1692 && f.lines(3) == 2538);
  CHECK(shutterGrid(frontFull, false, 50).lines(1) == 255);
  for (unsigned hz : {50u, 60u}) for (const auto *mode : {&rear, &rearFull, &front, &frontFull}) {
    const bool isRear = mode == &rear || mode == &rearFull;
    const auto grid = shutterGrid(*mode, isRear, hz);
    const auto &facts = isRear ? kRearExposure : kFrontExposure;
    const unsigned max = exposureMax(*mode, isRear);
    unsigned periods = 0;
    const double pi = std::acos(-1.);
    for (unsigned ideal = facts.eMin; ideal <= max; ++ideal) {
      if (ideal == grid.lines(periods + 1)) ++periods;
      const uint64_t ev = uint64_t(ideal) * facts.gMin;
      uint32_t e, g;
      aeLiveSplit(facts, max, grid, ev, e, g);
      const bool near = ideal * 6 >= grid.lines(1) * 5;
      CHECK(e == (periods ? grid.lines(periods) : near ? grid.lines(1) : ideal));
      CHECK(g >= facts.gMin && g <= facts.gMax);
      if (ideal >= e) CHECK(std::abs(int64_t(ev) - int64_t(e) * g) * 2 <= e);
      else CHECK(g == facts.gMin);
      if (near) {
        const double cycles = double(e) * grid.denominator / grid.numerator;
        CHECK(std::abs(std::sin(pi * cycles) / (pi * cycles)) <= 0.5 / e);
      }
    }
    uint32_t e, g;
    aeLiveSplit(facts, max, grid, UINT64_MAX, e, g);
    CHECK(e == grid.lines(periods) && e < max && g == facts.gMax);
    aeLiveSplit(facts, max, {}, UINT64_MAX, e, g);
    CHECK(e == max && g == facts.gMax);
    aeLiveSplit(facts, max, grid, 0, e, g);
    CHECK(e == facts.eMin && g == facts.gMin);
  }
}

static void testLiveHighlightMeter()
{
  AeStep st;
  st.exposure = 1000;
  st.gain = 100;
  st.samples = 65536;
  const uint64_t ev = uint64_t(st.exposure) * st.gain;
  st.above = 160;
  st.p99 = 943;
  CHECK(aeLiveTarget(st, 160) == ev * 832 / 879);
  st.above = 10;
  st.satPermille = 10;
  CHECK(aeLiveTarget(st, 160) == ev * 832 / 879);   // a few clipped samples: the same ceiling, no larger step
  st.p99 = 1023;
  CHECK(aeLiveTarget(st, 160) == ev * 832 / 959);
  st.satPermille = 251;
  CHECK(aeLiveTarget(st, 160) == ev / 4);
  st.satPermille = 0;
  st.p99 = 911;
  CHECK(aeLiveTarget(st, 160) == ev); // highlight hysteresis in a dark backlit scene
  st.p99 = 847;
  CHECK(aeLiveTarget(st, 160) == ev * 832 / 783);
  st.p99 = 95;
  CHECK(aeLiveTarget(st, 160) == ev * 4);
  st.above = 140;
  CHECK(aeLiveTarget(st, 160) == ev);
  st.above = 220;
  CHECK(aeLiveTarget(st, 160) == ev * 160 / 220);
  st.samples = 0;
  CHECK(aeLiveTarget(st, 160) == ev);

  LiveAeMeter meter;
  st.samples = 1000;
  st.above = 280;
  st.p99 = 850;
  CHECK(aeLiveTarget(st, 160) < ev && !meter.add(st, 3));
  st.above = 160;
  st.p99 = 400;
  CHECK(!meter.add(st, 3));
  st.above = 40;
  st.p99 = 200;
  CHECK(aeLiveTarget(st, 160) > ev && meter.add(st, 3));
  CHECK(meter.count == 0 && st.above == 160 && st.p99 == 850 && aeLiveTarget(st, 160) == ev);
}

// Reuse the powered board across extreme scenes. Verify the
// controls read back before stream-on, not just the final converged image.
static void testExposureSwitchReset()
{
  L3Rig r;
  StreamOptions opt;
  opt.pattern = false;
  for (Sensor sensor : {Sensor::front, Sensor::rear, Sensor::front, Sensor::rear}) {
    const bool rear = sensor == Sensor::rear;
    const auto &facts = rear ? kRearExposure : kFrontExposure;
    r.b.sceneBlack = !rear;
    r.b.scene[rear ? 0 : 1] = rear ? 1000000 : 1;
    const auto result = r.run(sensor, opt);
    CHECK(result.ok && result.cleanOff && result.bufferFreed && r.b.allocs == r.b.frees);
    CHECK(result.readBack && result.readExposure == (rear ? 3840u : facts.eDefault));
    CHECK(result.readGain == facts.gDefault && result.aeCount >= 2);
    CHECK(result.ae[0].exposure == result.readExposure && result.ae[0].gain == facts.gDefault);
    CHECK(result.aeVerdict == (rear ? AeVerdict::bright : AeVerdict::dark));
    CHECK(result.exposure == (rear ? facts.eMin : 2808) && result.gain == (rear ? facts.gMin : facts.gMax));
    CHECK(r.b.violations.empty() && r.b.smmuFaults == 0 && r.b.aupFifo.empty());
  }
  CHECK(r.b.allocs == 4 && r.b.frees == 4);
}

// A live stream must keep metering after converged/dark verdicts. Step the scene
// only after a verdict is observed; the board applies controls one frame late.
static void testLiveExposureSteps()
{
  for (Sensor sensor : {Sensor::front, Sensor::rear}) {
    L3Rig r;
    r.b.framePadded = true;
    const unsigned si = sensor == Sensor::rear ? 0 : 1;
    r.b.scene[si] = 20;
    unsigned phase = 0, phaseFrames = 0, lastAe = 0;
    r.ops.liveLimit = 2 * 70;  // Same exposure settling time as 70 publications at half rate.
    r.ops.liveHook = [&](const StreamResult &result) {
      const auto &facts = sensor == Sensor::rear ? kRearExposure : kFrontExposure;
      CHECK(result.exposure >= facts.eMin && result.exposure <= (si ? 2808u : 4266u));
      CHECK(result.gain >= facts.gMin && result.gain <= facts.gMax);
      const auto &mode = *tableMode(si ? "ov32d40" : "s5kjn1", result.width, result.height);
      const auto startup = shutterGrid(mode, !si, 50), measured = measuredGrid(si ? mode.c : mode.b, 33333, 50);
      CHECK(result.exposure == measured.atMost(result.exposure) ||
            (result.bufDone <= 7 && result.exposure == startup.atMost(result.exposure)));
      // Publication precedes AE sampling. Observe only a new verdict, after the
      // new scene has reached at least two actual completed frames.
      if (result.aeCount == lastAe) return;
      lastAe = result.aeCount;
      if (result.bufDone < phaseFrames + 2) return;
      const auto wanted = phase == 1 ? AeVerdict::dark : AeVerdict::converged;
      if (result.aeVerdict != wanted) return;
      phaseFrames = result.bufDone;
      if (++phase == 1) r.b.sceneBlack = true;
      else if (phase == 2) {
        r.b.sceneBlack = false;
        r.b.scene[si] = 400;  // Dark maximum EV to a saturated bright scene.
      } else r.ops.liveLimit = r.ops.liveFrames;
    };
    StreamOptions opt;
    opt.live = true;
    opt.pattern = false;
    const auto result = r.run(sensor, opt);
    CHECK(phase == 3 && result.aeCount >= 4 && result.aeVerdict == AeVerdict::converged);
    CHECK(result.ok && result.cleanOff && result.bufferFreed && r.b.violations.empty());
    CHECK(r.b.smmuFaults == 0 && r.b.aupFifo.empty());
  }

  L3Rig r;
  r.b.scene[1] = 100;
  r.ops.liveLimit = 18;
  StreamOptions opt;
  opt.live = true;
  opt.antiBandingHz = 0;
  opt.pattern = false;
  const auto res = r.run(Sensor::front, opt);
  const auto grid = shutterGrid(*tableMode("ov32d40", res.width, res.height), false, 50);
  CHECK(res.ok && res.cleanOff && res.readExposure == kFrontExposure.eDefault);
  CHECK(res.aeVerdict == AeVerdict::converged && res.exposure > grid.lines(1) && res.exposure != grid.atMost(res.exposure));
}

static void testFocusSweep()
{
  struct Bus {
    std::vector<unsigned> moves;
    CciResult focusWrite(const uint8_t *data, unsigned count, uint64_t)
    {
      if (count == 3) {
        CHECK(data[0] == 0x03 && data[1] <= 3);
        moves.push_back(unsigned(data[1]) * 256 + data[2]);
      }
      return CciResult::pending;
    }
    CciResult focusPoll(uint64_t) { return CciResult::ok; }
    bool focusReadPosition(uint32_t &) { return false; }
  } bus;
  Gt9764 focus;
  focus.begin(true);
  uint64_t now = 0;
  auto tick = [&]() {
    focus.service(bus, now, unsigned(now / 33000));
    now += 100;
  };
  for (unsigned i = 0; i < 100; ++i) tick();
  CHECK(focus.canRequest() && focus.state == kPianoCameraFocusReady && focus.position == 0);
  focus.request(kPianoCameraFocusScan + 1);
  CHECK(focus.state == kPianoCameraFocusReady && bus.moves == std::vector<unsigned>{0});
  focus.request(kPianoCameraFocusScan);
  unsigned samples = 0;
  const uint64_t finish = now + 2500000;
  while (focus.state != kPianoCameraFocusReady && now < finish) {
    tick();
    if (focus.needsScore(now, unsigned(now / 33000))) {
      const unsigned p = focus.position;
      focus.score(1024 - (p > 480 ? p - 480 : 480 - p));
      ++samples;
    }
  }
  CHECK(focus.state == kPianoCameraFocusReady && focus.position == 480 && samples == 18);
  const std::vector<unsigned> coarse = {0, 128, 256, 384, 512, 640, 768, 896, 1023};
  CHECK(bus.moves.size() == samples + 1 && std::equal(coarse.begin(), coarse.end(), bus.moves.begin()));
  focus.request(kPianoCameraFocusScan);
  tick(); // coarse move submitted
  CHECK(!focus.canRequest() && !focus.needsScore(now, unsigned(now / 33000)));
  tick();
  CHECK(focus.canRequest() && !focus.needsScore(now, unsigned(now / 33000)));
  focus.request(1023); // manual control preempts the sweep at the next safe boundary
  while (focus.state != kPianoCameraFocusReady && now < finish + 500000) tick();
  CHECK(focus.position == 1023 && focus.state == kPianoCameraFocusReady);
  CHECK(focusGradient(400, 400) == 0 && focusGradient(64, 300) == 0 && focusGradient(1023, 300) == 0);
  CHECK(focusGradient(300, 400) == 96 * 96 && focusGradient(400, 300) == 96 * 96);
}

static void testLiveFocus()
{
  L3Rig r;
  StreamOptions opt;
  opt.live = opt.rearFocus = true;
  opt.pattern = false;
  r.ops.focusRequest = 1023;
  r.ops.liveLimit = 2 * 14;  // Same lens travel time at 30 instead of 15 publications/s.
  const auto res = r.run(Sensor::rear, opt);
  CHECK(res.ok && res.cleanOff && res.bufferFreed && res.aeCount >= 3 && r.b.violations.empty());
  CHECK(r.b.focusWrites.size() == 5 + 1 + 64);
  const std::vector<std::vector<uint8_t>> init = {{0x02, 0}, {0x02, 2}, {0x06, 0x40}, {0x07, 0x73}, {0x03, 0, 0}, {0x03, 3, 255}};
  CHECK(r.b.focusWrites.size() >= init.size() && std::equal(init.begin(), init.end(), r.b.focusWrites.begin()));
  for (unsigned i = 2; i < init.size() && i < r.b.focusWriteAt.size(); ++i)
    CHECK(r.b.focusWriteAt[i] - r.b.focusWriteAt[i - 1] >= 100);
  unsigned last = 1023;
  for (unsigned i = init.size(); i < r.b.focusWrites.size(); ++i) {
    const auto &write = r.b.focusWrites[i];
    CHECK(write.size() == 3 && write[0] == 0x03);
    const unsigned code = unsigned(write[1]) * 256 + write[2];
    CHECK(code < last && last - code <= 16);
    if (i > init.size()) CHECK(r.b.focusWriteAt[i] - r.b.focusWriteAt[i - 1] >= 7000);
    last = code;
  }
  CHECK(last == 0);
  const size_t n = r.b.vrmLog.size();
  CHECK(n >= 3 && r.b.vrmLog[n - 3] == "ldob6 4=0" && r.b.vrmLog[n - 2] == "ldob7 4=0");
  CHECK(std::find(r.ops.focusStates.begin(), r.ops.focusStates.end(), std::make_pair(uint32_t(kPianoCameraFocusReady), 1023u)) !=
        r.ops.focusStates.end());
}

static void testFocusFailSoft()
{
  StreamOptions opt;
  opt.live = opt.rearFocus = true;
  opt.pattern = false;
  for (auto fault : {Board::FocusFault::nack, Board::FocusFault::timeout, Board::FocusFault::noReset, Board::FocusFault::moveTimeout}) {
    L3Rig r;
    r.b.focusFault = fault;
    r.ops.focusRequest = 700;
    r.ops.liveLimit = 2 * 13;  // Cover the same actuator timeout at full rate.
    const auto res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && res.bufferFreed && r.ops.liveFrames == 2 * 13 && !r.b.smmuFaults && r.b.violations.empty());
    const bool wedged = fault == Board::FocusFault::noReset, moved = fault == Board::FocusFault::moveTimeout;
    CHECK(r.b.focusTraffic == (moved ? 7u + 44u : 1u));
    CHECK(r.b.focusRecoveries == 1 && (r.b.sensorAfterFocusFault != 0) == !wedged);
    CHECK((res.aeCount > 1) == !wedged);
    const auto unknown = std::make_pair(uint32_t(kPianoCameraFocusFailed), uint32_t(kPianoCameraFocusUnknown));
    CHECK(std::find(r.ops.focusStates.begin(), r.ops.focusStates.end(), unknown) != r.ops.focusStates.end());
    CHECK(r.b.focusReads == unsigned(moved) && r.b.focusDac == 0);
    if (moved) {
      unsigned last = 700;
      for (size_t i = 5; i < r.b.focusWrites.size(); ++i) {
        const auto &write = r.b.focusWrites[i];
        const unsigned code = unsigned(write[1]) * 256 + write[2];
        CHECK(code < last && last - code <= 16);
        last = code;
      }
      CHECK(last == 0);
    }
    if (wedged) {
      // Reuse the powered board model after cancellation, as on sensor
      // switch and resume. The next rear start performs its normal full reset.
      r.b.focusFault = Board::FocusFault::none;
      r.ops.liveHook = {};
      r.ops.liveLimit = 2;
      for (Sensor sensor : {Sensor::front, Sensor::rear}) {
        r.ops.liveFrames = 0;
        r.ops.liveSequence = r.ops.liveSOF = 0;
        const auto restart = r.run(sensor, opt);
        CHECK(restart.ok && restart.cleanOff && r.ops.liveFrames == 2 && r.b.violations.empty());
      }
    }
  }
}

static void testFocusGuards()
{
  enum Case { off, front, gpio, externalVio, blind, vioVoteFailure, vioEnableTimeout, vioDisableFailure, cancelBeforeFrame };
  for (auto test : {off, front, gpio, externalVio, blind, vioVoteFailure, vioEnableTimeout, vioDisableFailure, cancelBeforeFrame}) {
    L3Rig r;
    StreamOptions opt;
    opt.live = true;
    opt.rearFocus = test != off;
    opt.pattern = false;
    PowerOptions power;
    power.rearCci = test != gpio;
    power.blind = test == blind;
    if (test == externalVio) {
      r.b.ldo[kRailRearVddio].en = 0x80;
      r.b.ldo[kRailRearVddio].mv = 1800;
    }
    if (test == vioVoteFailure) r.b.vrmFail = kRailRearVddio;
    if (test == vioEnableTimeout) r.b.vrmEnableTimeout = kRailRearVddio;
    if (test == vioDisableFailure) r.b.vrmDisableFailure = kRailRearVddio;
    if (test == cancelBeforeFrame) r.ops.cancelStep = kStepL3Stream;
    r.ops.liveLimit = 3;
    const auto res = r.run(test == front ? Sensor::front : Sensor::rear, opt, power);
    if (test == vioDisableFailure) {
      CHECK(!res.ok && !res.cleanOff && r.b.ldo[kRailRearVddio].en && r.b.ldo[kRailRearAfvdd].en);
      continue;
    }
    CHECK(r.b.focusTraffic == 0 && r.b.violations.empty());
    const bool startFailure = test == vioVoteFailure || test == vioEnableTimeout;
    CHECK(res.cleanOff && res.ok == !startFailure);
    CHECK(r.b.ldo[kRailRearVddio].en == (test == externalVio ? 0x80 : 0) && !r.b.ldo[kRailRearAfvdd].en);
    if (test == vioEnableTimeout) {
      const size_t n = r.b.vrmLog.size();
      CHECK(n >= 3 && r.b.vrmLog[n - 3] == "ldob6 4=0" && r.b.vrmLog[n - 2] == "ldob7 4=0");
    }
    if (test == off || test == blind)
      CHECK(r.b.at[Board::tRearVddio] <= r.b.at[Board::tRearAfvdd]);
    if (test == gpio || test == externalVio || test == blind)
      CHECK(!r.ops.focusStates.empty() && r.ops.focusStates.back().first == kPianoCameraFocusUnavailable);
  }
}

// Level 5's pieces off the tablet: the stream's last frame handed to ops.frameReady (the kernel copies it into memory type 0), and
// the first software ISP (CameraIsp.h) on it and on a synthetic frame: the Bayer orders, grey world, the digital gain, the sizes.
static void testIsp()
{
  CHECK(pianoSrgb8(NAN) == 0 && pianoSrgb8(-INFINITY) == 0 && pianoSrgb8(INFINITY) == 255);
  {
    const uint8_t raw[] = {0, 0, 255, 255, 0xf0, 0, 0, 255, 255, 0xf0};
    uint8_t rgb[6] = {};
    float work[6] = {};
    PianoIspStats stats{};
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, kPianoCameraRGGB, 1022, 1, work, 6, rgb, 6, &stats) == 0);
    CHECK(stats.digital == 1.f && rgb[0] == 0 && rgb[3] == 255);
  }
  {
    // Independent byte fixtures for R=125, G=(40,84), B=65. The two greens straddle black=64.
    const uint8_t rows[4][2][5] = {
      {{31, 10, 31, 10, 0x11}, {21, 16, 21, 16, 0x44}},
      {{10, 31, 10, 31, 0x44}, {16, 21, 16, 21, 0x11}},
      {{10, 16, 10, 16, 0x44}, {31, 21, 31, 21, 0x11}},
      {{16, 10, 16, 10, 0x11}, {21, 31, 21, 31, 0x44}},
    };
    for (uint32_t bayer = 0; bayer < 4; ++bayer) {
      // Odd height and unaligned, padded rows, with only packed bytes stored on the last row.
      constexpr uint32_t stride = 7, h = 5;
      uint8_t storage[1 + (h - 1) * stride + 5];
      std::memset(storage, 0xff, sizeof storage);
      uint8_t *raw = storage + 1;
      for (uint32_t y = 0; y < 4; ++y) std::memcpy(raw + y * stride, rows[bayer][y % 2], 5);
      float work[3] = {};
      uint8_t rgb[3] = {};
      PianoIspStats stats{};
      CHECK(pianoBayerChannel(bayer, UINT32_MAX, 10) == pianoBayerChannel(bayer, 1, 0));
      CHECK(pianoIsp(raw, sizeof storage - 2, 4, h, stride, bayer, 64, 2, work, 3, rgb, 3, &stats) == -1);
      CHECK(pianoIsp(raw, sizeof storage - 1, 4, h, stride, bayer, 64, 2, work, 3, rgb, 3, &stats) == 0);
      CHECK(stats.width == 1 && stats.height == 1);
      CHECK(stats.mean[0] == 61.f && stats.mean[1] == 10.f && stats.mean[2] == 1.f);
      CHECK(stats.gain[0] == 0.25f && stats.gain[1] == 1.f && stats.gain[2] == 4.f && stats.digital == 16.f);
      CHECK(rgb[0] > rgb[1] && rgb[1] > rgb[2] && rgb[2] > 0);
    }
  }
  {
    uint8_t raw[10] = {}, rgb[18] = {};
    float work[18] = {};
    PianoIspStats stats{};
    CHECK(pianoIsp(raw, sizeof raw, 6, 2, 5, kPianoCameraBGGR, 64, 1, work, 18, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, kPianoCameraBGGR, 64, UINT32_MAX, work, 18, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, kPianoCameraBGGR, 1023, 1, work, 18, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, 4, 64, 1, work, 18, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw - 1, 4, 2, 5, kPianoCameraBGGR, 64, 1, work, 18, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, kPianoCameraBGGR, 64, 1, work, 5, rgb, 18, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 5, kPianoCameraBGGR, 64, 1, work, 18, rgb, 5, &stats) == -1);
    CHECK(pianoIsp(raw, sizeof raw, 4, 2, 4, kPianoCameraBGGR, 64, 1, work, 18, rgb, 18, &stats) == -1);
  }
  CHECK(pianoBayerChannel(kPianoCameraGRBG, 0, 0) == 1 && pianoBayerChannel(kPianoCameraGRBG, 0, 1) == 0 &&
        pianoBayerChannel(kPianoCameraGRBG, 1, 0) == 2 && pianoBayerChannel(kPianoCameraBGGR, 0, 0) == 2 &&
        pianoBayerChannel(kPianoCameraBGGR, 1, 1) == 0 && pianoBayerChannel(kPianoCameraRGGB, 0, 0) == 0);
  // GRBG 64 x 32, R 400, G 200, B 100 above black (64), packed with a padded stride
  const uint32_t w = 64, h = 32, stride = raw10Bytes(w) + 16;
  std::vector<uint8_t> raw(stride * h, 0);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; x += 4) {
      uint8_t g[5] = {};
      for (uint32_t k = 0; k < 4; ++k) {
        const int ch = pianoBayerChannel(kPianoCameraGRBG, y & 1, (x + k) & 1);
        const uint32_t v = 64 + (ch == 0 ? 400 : ch == 1 ? 200 : 100);
        g[k] = uint8_t(v >> 2);
        g[4] |= uint8_t((v & 3u) << (2 * k));
      }
      std::memcpy(&raw[y * stride + x / 4 * 5], g, 5);
    }
  CHECK(pianoRaw10(&raw[0], 0) == 264 && pianoRaw10(&raw[0], 1) == 464 && pianoRaw10(&raw[stride], 0) == 164);
  for (uint32_t scale : {1u, 2u}) {
    const uint32_t ow = w / 2 / scale, oh = h / 2 / scale;
    std::vector<float> work(ow * oh * 3);
    std::vector<uint8_t> rgb(ow * oh * 3);
    PianoIspStats st;
    CHECK(pianoIsp(raw.data(), raw.size(), w, h, stride, kPianoCameraGRBG, 64, scale,
                   work.data(), work.size(), rgb.data(), rgb.size(), &st) == 0);
    CHECK(st.width == ow && st.height == oh && std::fabs(st.mean[0] - 400) < 0.5f && std::fabs(st.mean[1] - 200) < 0.5f &&
          std::fabs(st.mean[2] - 100) < 0.5f && std::fabs(st.gain[0] - 0.5f) < 0.01f && std::fabs(st.gain[2] - 2.f) < 0.01f);
    CHECK(rgb[0] == rgb[1] && rgb[1] == rgb[2] && rgb[0] > 200);   // grey after the balance, put near the top by the digital gain
  }
  CHECK(pianoIsp(raw.data(), raw.size(), 2, 2, stride, 0, 64, 1, nullptr, 0, nullptr, 0, nullptr) == -1);
  uint8_t img[4 * 2 * 3] = {}, thumb[2 * 1 * 3] = {};
  for (unsigned i = 0; i < sizeof img; ++i) img[i] = uint8_t(i < 12 ? 10 : 200);   // the first row dark, the second bright
  pianoThumb(img, 4, 2, 2, 1, thumb);
  CHECK(thumb[0] == 105 && thumb[3] == 105);
  pianoThumb(img, UINT32_MAX, UINT32_MAX, 2, 1, thumb);
  pianoThumb(img, 4, 2, UINT32_MAX, UINT32_MAX, thumb);
  CHECK(thumb[0] == 105 && thumb[3] == 105);
  // the model's front scene: the kept frame is the stream's last, the ISP reads it as BGGR
  L3Rig r;
  r.b.scene[1] = 5;
  const StreamResult res = r.run(Sensor::front);
  CHECK(res.ok && r.ops.kept.size() == uint64_t(res.stats.stride) * res.height && res.stats.stride == 4080);
  if (r.ops.kept.size() == uint64_t(res.stats.stride) * res.height) {
    const uint32_t ow = res.width / 2 / 4, oh = res.height / 2 / 4;
    std::vector<float> work(ow * oh * 3);
    std::vector<uint8_t> rgb(ow * oh * 3);
    PianoIspStats st;
    CHECK(pianoIsp(r.ops.kept.data(), r.ops.kept.size(), res.width, res.height, res.stats.stride, kPianoCameraBGGR, 64, 4,
                   work.data(), work.size(), rgb.data(), rgb.size(), &st) == 0);
    // the model's positions 0..3 (B G G R for BGGR) add 0..3 to the scene: R is the brightest, B the darkest
    CHECK(st.width == 408 && st.height == 229 && st.mean[0] > st.mean[1] && st.mean[1] > st.mean[2] && st.mean[1] > 100);
  }
}

// adapted live target tests
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
static void testNativeRawTargets()
{
  StreamOptions opt;
  opt.live = opt.ae = true;
  opt.pattern = false;
  for (Sensor sensor : {Sensor::front, Sensor::rear}) {
    L3Rig r;
    r.ops.liveLimit = 8; // Includes the next AE sample.
    const unsigned bytes = sensor == Sensor::front ? 4080 * 1836 : 5104 * 3072;
    const unsigned second = (bytes + (256u << 10) + 4095u) & ~4095u;
    unsigned payloads = 0, partial = 0;
    r.ops.invalidateHook = [&](const void *p, uint64_t n) {
      const auto offset = static_cast<const uint8_t *>(p) - r.b.mem.data();
      if (n == bytes) {
        CHECK(offset == (payloads % 2 ? second : 0));
        CHECK(payloads == r.ops.liveFrames && r.b.aupFifo.size() == 1);
        ++payloads;
      } else if (offset < bytes || (offset >= second && offset < second + bytes)) ++partial;
    };
    const auto res = r.run(sensor, opt);
    CHECK(res.ok && res.cleanOff && res.bufferFreed && !r.ops.liveSkips);
    CHECK(res.liveTargets == 2 && res.bufDone == 8 && res.liveDrained == 1);
    CHECK(payloads == 8 && !partial && res.aeCount >= 2);
    CHECK(r.b.framesWritten == 9 && r.b.aupFifo.empty() && r.b.violations.empty());
    CHECK(r.ops.liveSequence == 8);
  }
}

static void testNativeRawFence()
{
  StreamOptions opt;
  opt.live = true;
  for (unsigned which : {0u, 1u}) {
    L3Rig r;
    r.ops.liveLimit = 3;
    const unsigned bytes = 4080 * 1836, second = (bytes + (256u << 10) + 4095u) & ~4095u;
    r.ops.invalidateHook = [&](const void *p, uint64_t) {
      const unsigned at = which * second + bytes;
      if (at < r.b.mem.size() && p == r.b.mem.data() + at) r.b.mem[at] = 0;
    };
    const auto res = r.run(Sensor::front, opt);
    CHECK(res.failure == StreamFailure::guard && !res.bufferFreed && !res.cleanOff && !r.ops.liveFrames);
  }
  L3Rig r;
  r.ops.liveLimit = 1;
  r.ops.liveHook = [&](const StreamResult &) { r.b.sensorMute = true; };
  const auto res = r.run(Sensor::front, opt);
  CHECK(res.failure == StreamFailure::frameTimeout && !res.bufferFreed && !res.cleanOff && res.wmStopped);
}

static void testLiveStream()
{
  L3Rig r;
  r.ops.liveLimit = 8;
  StreamOptions opt;
  opt.live = true;
  opt.pattern = false;
  opt.aeTarget = 236;
  const auto result = r.run(Sensor::front, opt);
  CHECK(result.ok && result.cleanOff && result.bufferFreed);
  CHECK(r.ops.liveFrames == 8 && !r.ops.liveSkips && result.aeCount >= 2);
  CHECK(result.aeVerdict == AeVerdict::converged && r.b.smmuFaults == 0 && r.b.violations.empty());
  // Cross avf5's frame/AE counts and run the complete reporting path under the
  // host sanitizers as well; the old finite log arrays must remain bounded.
  L3Rig longRun;
  longRun.ops.liveLimit = 160;
  const auto longResult = longRun.run(Sensor::front, opt);
  CHECK(longResult.ok && longResult.bufDone == 160 && longResult.aeCount >= 26);
  CHECK(longRun.ops.logIndex("csiphy4 status 0-10 at the end:") >= 0 && longRun.b.violations.empty());
}

static void testBoundedLiveStream()
{
  L3Rig r;
  r.b.r[kCsidLite0 + kCsidRdiMeasure0] = 1836u << 16 | 4080u;
  r.b.r[kCsidLite0 + kCsidRdiBytesPing] = 7490880;
  bool sawCountersEnabled = false;
  r.ops.invalidateHook = [&](const void *, uint64_t) {
    if (r.b.v(kCsidLite0 + kCsidRdiCfg0) & kRdiCfg0Enable)
      sawCountersEnabled |= r.b.v(kCsidLite0 + kCsidRdiCfg1) == (kRdiCfg1Mipi | kRdiMeasureEnable) &&
                            !(r.b.v(kCsidLite0 + kCsidRdiMeasureCtrl) & kRdiMeasureCompare);
  };
  StreamOptions opt;
  opt.live = opt.liveDiagnostics = true;
  opt.pattern = false;
  opt.liveProbeFrames = 30;
  const auto bounded = r.run(Sensor::front, opt);
  CHECK(bounded.ok && bounded.cleanOff && bounded.bufferFreed && bounded.bufDone == 30);
  CHECK(r.b.framesWritten == 30 && r.b.aupFifo.empty() && r.ops.liveFrames == 0 && r.b.allocs == r.b.frees);
  CHECK(sawCountersEnabled);
  CHECK(r.ops.logIndex("dma context sensor=2 phase=bounded") >= 0);
  CHECK(r.ops.logIndex("dma frame sensor=2 phase=bounded n=20 ") >= 0);
  CHECK(r.ops.logIndex("dma frame sensor=2 phase=bounded n=21 ") == -1);
  CHECK(r.ops.logIndex("dma rdi sensor=2 phase=bounded n=1 lines=1836 measure=072c0ff0 bytes-ping=00724d40") >= 0);
  CHECK(r.ops.logIndex("dma final sensor=2 phase=bounded frames=30 guard=intact fsr=00000000") >= 0);
  opt.liveProbeFrames = 0;
  r.ops.liveLimit = 4;
  const auto app = r.run(Sensor::front, opt);
  CHECK(app.ok && app.cleanOff && app.bufferFreed && app.pa == bounded.pa && r.ops.liveFrames == 4);
  CHECK(r.ops.logIndex("dma frame sensor=2 phase=app n=1 ") >= 0 && r.b.violations.empty());

  L3Rig timeout;
  opt.liveProbeFrames = 30;
  opt.timeoutMs = 100;
  const auto late = timeout.run(Sensor::front, opt);
  CHECK(!late.ok && late.failure == StreamFailure::frameTimeout && late.bufDone < 30);
  CHECK(timeout.ops.liveFrames == 0 && late.streamUs <= 101000);
}

static void testCameraSmmuFaultModeReadback()
{
  for (uint32_t stuck : {iova::kSctlrCfcfg, iova::kSctlrCfie, iova::kSctlrHupcf}) {
    L3Rig r;
    const RoutePlan plan = planRoute(kSmmuBytes, kDramTop, [&](uint32_t off) { return r.b.v(kSmmu + off); });
    CHECK(plan.route == Route::window);
    auto read = [&](uint32_t off) { return r.b.v(kSmmu + off); };
    auto write = [&](uint32_t off, uint32_t value) {
      if (off == plan.window.cb + iova::kCbSctlr && (value & iova::kSctlrM)) value |= stuck;
      r.b.r[kSmmu + off] = value;
    };
    const char *error = iova::apply(plan.window, kCamStream, 0x90000000, read, write, [] { return true; });
    CHECK(error && std::strstr(error, "terminate/report"));
    CHECK(read(iova::s2crOffset(plan.slot)) == plan.foundS2cr && read(iova::smrOffset(plan.slot)) == plan.foundSmr);
  }
}

// Each stream takes its own mode's memory and has given it back when it ends, in any order of modes; an unconfirmed stop of the
// write master keeps it, and a stream that gets none starts nothing.
static void testStreamDmaLifetime()
{
  L3Rig r;
  StreamOptions opt;
  opt.live = true;
  opt.pattern = false;
  unsigned streams = 0;
  for (Sensor sensor : {Sensor::front, Sensor::rear, Sensor::front}) {
    r.ops.liveFrames = 0;
    r.ops.liveSequence = r.ops.liveSOF = 0;
    r.ops.liveLimit = 3;
    CHECK(r.b.allocs == r.b.frees);
    const auto result = r.run(sensor, opt);
    CHECK(result.ok && result.cleanOff && result.bufferFreed);
    CHECK(r.ops.liveFrames == 3 && result.pa == r.b.memPa);
    CHECK(result.bytes == (sensor == Sensor::rear ? 32u << 20 : 16u << 20) && r.b.mem.size() == result.bytes);
    CHECK(r.b.allocs == ++streams && r.b.frees == streams && r.b.violations.empty());
    // This is the one-boot evidence contract consumed by the tablet spec.
    // A missing completion marker must fail here, before spending a boot.
    for (unsigned step : {201, 202, 203, 205, 210, 213, 214, 215, 230, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309,
                          310, 311, 312, 320, 330, 340}) {
      const std::string prefix = "checkpoint step=" + std::to_string(step) + " sensor=" + (sensor == Sensor::rear ? "1 " : "2 ");
      CHECK(r.ops.logIndex(prefix.c_str()) >= 0);
    }
  }
  r.b.dmaFail = true;
  r.ops.liveFrames = 0;   // else the model's limit cancels it first
  const unsigned stores = r.b.smmuStores;
  const auto none = r.run(Sensor::front, opt);
  CHECK(none.failure == StreamFailure::memory && none.cleanOff && r.b.allocs == streams && r.b.frees == streams);
  CHECK(r.b.smmuStores == stores && r.b.violations.empty());

  L3Rig unsafe;
  unsafe.b.wmStopStuck = true;
  unsafe.ops.liveLimit = 2;
  const auto result = unsafe.run(Sensor::front, opt);
  CHECK(!result.ok && !result.cleanOff && !result.wmStopped && !result.bufferFreed);
  CHECK(unsafe.b.allocs == 1 && unsafe.b.frees == 0);
}

// The window's release ends in two fences, the bank's own and the global one. Either one that does not drain keeps the backing.
static void releaseTimeout(bool context)
{
  L3Rig probe;
  probe.run(Sensor::rear);
  const uint32_t cb = probe.plan.window.cb;   // the plan is the board's: the next run takes the same bank
  L3Rig r;
  r.ops.liveLimit = 2;
  r.ops.stepHook = [&](int step) {
    if (step != kStepL3Down) return;
    CHECK(r.ops.liveFrames == 2 && r.b.aupFifo.empty() && !r.b.wmEnabled());
    CHECK(r.b.mm1On && r.b.cameraNocUp() && r.b.windowLive());
    r.b.r[kSmmu + (context ? cb + iova::kCbTlbStatus : iova::kTlbGStatus)] = 1;
  };
  StreamOptions opt;
  opt.live = true;
  opt.pattern = opt.ae = false;
  const auto result = r.run(Sensor::rear, opt);
  CHECK(!result.ok && result.wmStopped && !result.cleanOff && !result.bufferFreed);
  CHECK(result.release.error && std::strcmp(result.release.error, context ? "context TLB sync timeout" : "TLB sync timeout") == 0);
  const long reset = r.b.lastEvent("csid reset"), sync = r.b.lastEvent("smmu sync");
  CHECK(r.plan.window.cb == cb && reset >= 0 && (context ? sync < reset : reset < sync && sync < r.b.lastEvent("camnoc off")));
  CHECK(r.b.v(kSmmu + iova::s2crOffset(r.plan.slot)) == kS2crFault);
  CHECK((r.b.v(kSmmu + cb + iova::kCbTtbr0Lo) == uint32_t(r.b.tablePa)) == context);   // the bank's words go back after its fence
  CHECK(r.b.allocs == 1 && r.b.frees == 0 && r.b.violations.empty());
}

static void testLiveReleaseTimeout()
{
  releaseTimeout(false);
  releaseTimeout(true);
}

// Exercise the ownership boundary through the real Stream, including the
// cancellation interleaving omitted by the original frame-count-only model.
// Fault injections test containment, not a claim about avf5's physical cause.
static void testLiveDmaFence()
{
  StreamOptions opt;
  opt.live = true;
  opt.pattern = false;
  opt.ae = false;
  {
    L3Rig r;
    r.ops.cancelDelayUs = 10000;   // cancellation before the first 33 ms completion
    const auto result = r.run(Sensor::front, opt);
    CHECK(result.ok && result.cleanOff && result.bufDone == 0 && result.liveDrained == 1 && r.ops.liveFrames == 0);
    CHECK(result.streamUs > r.ops.cancelDelayUs && result.streamUs < 1000000 && r.b.violations.empty());
  }
  for (bool stuck : {false, true}) {
    L3Rig r;
    r.b.wmStopStuck = stuck;
    r.b.sensorMute = true;   // no BUF_DONE: damage must still be detected
    bool injected = false;
    r.ops.invalidateHook = [&](const void *p, uint64_t) {
      if (!injected) {
        injected = true;
        *const_cast<uint8_t *>(static_cast<const uint8_t *>(p)) = 0x19;
      }
    };
    const auto result = r.run(Sensor::front, opt);
    CHECK(injected && result.failure == StreamFailure::guard && !result.ok && !result.cleanOff);
    CHECK(!result.bufferFreed && result.bufDone == 0 && result.stats.guardFirstBad == 0);
    CHECK(result.wmStopped == !stuck && r.b.allocs == r.b.frees + 1);
    CHECK(r.b.v(kSmmu + iova::s2crOffset(r.plan.slot)) == kS2crFault);
    CHECK(r.b.titan() && r.b.mm1On && r.b.cameraNocUp() && r.b.violations.empty());
    CHECK(r.ops.logIndex("dma fence sensor=2") >= 0 && r.ops.logIndex("dma quarantine sensor=2") >= 0);
    CHECK(r.ops.logIndex("step 340") == -1 && r.ops.logIndex("step 330") == -1);
    CHECK(r.ops.logIndex("dma fence") < r.ops.logIndex("stream failed"));
    // The exact lease, not the reserved rear-sized arena, is mapped.
    iova::Window w;
    w = {r.b.tableMem.data(), r.b.tablePa, kIovaWindowBase, uint32_t(result.bytes)};
    CHECK(iova::translate(w, kIovaWindowBase - 1) == 0);
    CHECK(iova::translate(w, kIovaWindowBase + result.bytes - 1) == r.b.memPa + result.bytes - 1);
    CHECK(iova::translate(w, kIovaWindowBase + result.bytes) == 0);
  }
  {
    L3Rig r;
    r.ops.liveLimit = 2;
    bool injected = false;
    r.ops.invalidateHook = [&](const void *p, uint64_t) {
      if (!injected && !r.ops.steps.empty() && r.ops.steps.back() == kStepL3Stop) {
        injected = true;
        *const_cast<uint8_t *>(static_cast<const uint8_t *>(p)) = 0x73;
      }
    };
    const auto result = r.run(Sensor::front, opt);
    CHECK(injected && result.failure == StreamFailure::guard && result.failedStep == -kStepL3Stop);
    CHECK(!result.cleanOff && !result.bufferFreed && result.wmStopped && r.b.allocs == r.b.frees + 1);
    CHECK(r.b.lastEvent("rdi stop") == -1 && r.ops.logIndex("step 340") == -1 && r.b.violations.empty());
  }
  {
    L3Rig r;
    r.b.extraLines = 1;
    const auto result = r.run(Sensor::front, opt);
    CHECK(result.failure == StreamFailure::guard && r.ops.liveFrames == 0 && !result.bufferFreed);
    CHECK(result.stats.guardFirstBad == 0 && result.wmStopped && r.b.allocs == r.b.frees + 1);
    CHECK(r.b.smmuFaults == 0 && r.b.violations.empty());
  }
  {
    L3Rig r;
    bool injected = false;
    r.ops.invalidateHook = [&](const void *, uint64_t) {
      if (injected) return;
      injected = true;
      const unsigned pages = 1u << (((r.b.v(kSmmu + iova::kIdr1) >> 28) & 7u) + 1);
      for (unsigned i = 0; i < 128; ++i)
        if (r.b.v(kSmmu + iova::smrOffset(i)) == (0x80000000u | kCamStream)) {
          const unsigned bank = r.b.v(kSmmu + iova::s2crOffset(i)) & 0xffu;
          r.b.r[kSmmu + (pages + bank) * 4096 + iova::kCbFsr] = 2;
          r.b.r[kSmmu + (pages + bank) * 4096 + 0x60] = kIovaWindowBase + (8u << 20);
          r.b.r[kSmmu + (pages + bank) * 4096 + 0x68] = 0x10;
        }
    };
    const auto result = r.run(Sensor::front, opt);
    CHECK(result.failure == StreamFailure::smmu && result.fault.fsr == 2);
    CHECK(result.fault.farLo == kIovaWindowBase + (8u << 20) && !result.bufferFreed && r.b.allocs == r.b.frees + 1);
    CHECK(result.fault.fsynr0 == 0x10);
    CHECK(r.ops.logIndex("dma fault sensor=2 fsr=00000002 far=0000000020800000 fsynr=00000010") >= 0);
    CHECK(result.wmStopped && r.b.violations.empty() && r.ops.liveFrames == 0);
  }
  for (bool bank : {false, true}) {
    L3Rig r;
    r.b.r[kSmmu + iova::smrOffset(7)] = 0x80000000u | kCamStream;
    r.b.r[kSmmu + iova::s2crOffset(7)] = bank ? 0 : 1u << 16;
    r.b.r[kSmmu + iova::cba2rOffset(0)] = 1;
    r.b.r[kSmmu + 0x2000] = 0;   // bank0 translation off (tabletC1 has2 global pages)
    const auto result = r.run(Sensor::front, opt);
    CHECK(result.failure == StreamFailure::refused && result.failedStep == -kStepL3Smmu);
    CHECK(result.cleanOff && r.b.allocs == 0 && r.b.framesWritten == 0);
  }
}

static void testUnsafeDiagnosticStop()
{
  L3Rig r;
  r.b.wmStopStuck = true;
  const auto result = r.run(Sensor::rear);
  CHECK(!result.ok && !result.cleanOff && !result.wmStopped && !result.bufferFreed);
  CHECK(r.b.allocs == 1 && r.b.frees == 0 && r.b.violations.empty());
  CHECK(r.b.titan() && r.b.cameraNocUp());
  CHECK(r.b.v(kSmmu + iova::s2crOffset(r.plan.slot)) == kS2crFault);

  L3Rig reset;
  reset.ops.stepHook = [&](int step) {
    if (step == kStepL3Stop) reset.b.csidResetStuck = true;
  };
  const auto unconfirmed = reset.run(Sensor::front);
  CHECK(!unconfirmed.ok && unconfirmed.wmStopped && !unconfirmed.cleanOff && !unconfirmed.bufferFreed);
  CHECK(unconfirmed.failure == StreamFailure::csidReset && reset.b.frees == 0 && reset.b.violations.empty());
  CHECK(reset.b.v(kSmmu + iova::s2crOffset(reset.plan.slot)) == kS2crFault);

  L3Rig bus;
  bus.ops.stepHook = [&](int step) {
    if (step == kStepL3Stop) bus.b.rearAbsent = true;
  };
  const auto offFailed = bus.run(Sensor::rear);
  CHECK(!offFailed.ok && offFailed.failure == StreamFailure::table && offFailed.sensor.sensorWriteFailures);
  CHECK(offFailed.cleanOff && offFailed.bufferFreed && bus.ops.kept.empty() && bus.b.violations.empty());
}

static void testInvalidWindow()
{
  uint64_t pages[iova::tableBytes(kIovaBlockBytes) / 8] = {};
  iova::Window window;
  const auto top = [](uint32_t off) { return (1ull << 48) - kIovaBlockBytes + off; };
  CHECK(!iova::buildWindow(window, pages, tablesAt(UINT64_MAX - 4095), kIovaBlockBytes, kIovaWindowBase, 1ull << 48, top));
  CHECK(!iova::buildWindow(window, pages, tablesAt(0x1000), kIovaBlockBytes, kIovaWindowBase, 1ull << 36, top));
  CHECK(!iova::buildWindow(window, pages, tablesAt((1ull << 36) - 4096), kIovaBlockBytes, kIovaWindowBase, 1ull << 36,
                           [](uint32_t off) { return 0x880000000ull + off; }));
  CHECK(iova::buildWindow(window, pages, tablesAt(0x1000), kIovaBlockBytes, iova::kWindowEnd - kIovaBlockBytes, 1ull << 48, top));
  CHECK(iova::translate(window, iova::kWindowEnd - 1) == (1ull << 48) - 1);
  CHECK(iova::translate(window, iova::kWindowEnd) == 0);
  CHECK(!iova::buildWindow(window, pages, tablesAt(0x1000), 2 * kIovaBlockBytes, iova::kWindowEnd - kIovaBlockBytes, 1ull << 48, top));
  CHECK(!iova::buildWindow(window, pages, tablesAt(0x1000), 4096, kIovaWindowBase, 1ull << 48, [](uint32_t) { return 0x880000001ull; }));
  iova::Plan plan;
  auto read = [](uint32_t) { return 0u; };
  auto write = [](uint32_t, uint32_t) { CHECK(false); };
  CHECK(iova::apply(plan, kCamStream, UINT64_MAX - 4095, read, write, [] { return true; }) != nullptr);
}

static void testModeLayouts()
{
  const struct Mode {
    const char *sensor;
    uint32_t width, height, stride, payload, arenaMiB;
    bool daily;
  } modes[] = {
    {"s5kjn1", 8160, 6144, 10208, 62717952, 62, false},
    {"ov32d40", 3264, 1836, 4080, 7490880, 8, true},
    {"ov32d40", 6528, 4896, 8160, 39951360, 40, false},
    {"s5kjn1", 4080, 3072, 5104, 15679488, 16, true},
    {"ov32d40", 3264, 2448, 4080, 9987840, 10, false},
  };
  CHECK(sizeof modes / sizeof modes[0] == sizeof kCameraTableModes / sizeof kCameraTableModes[0]);
  std::vector<uint64_t> pages(iova::tableBytes(62u << 20) / sizeof(uint64_t));
  iova::Window window;
  constexpr uint64_t pa = 4ull << 30;
  for (const Mode &mode : modes) {
    const auto *table = tableMode(mode.sensor, mode.width, mode.height);
    CHECK(table && tableSection(mode.sensor, "mode", table->name));
    CHECK(mode.daily == ((mode.width == kRearL3Width && mode.height == kRearL3Height) ||
                         (mode.width == kFrontL3Width && mode.height == kFrontL3Height)));
    FrameLayout layout;
    CHECK(frameLayout(mode.width, mode.height, layout));
    CHECK(layout.stride == mode.stride && layout.payload == mode.payload && layout.arena == (mode.arenaMiB << 20));
    CHECK(!(layout.stride & 15u) && layout.arena - layout.payload >= (256u << 10));
    CHECK(iova::buildWindow(window, pages.data(), tablesAt(0x1000), layout.arena, kIovaWindowBase, 1ull << 36,
                            [](uint32_t off) { return pa + off; }));
    CHECK(iova::translate(window, kIovaWindowBase - 1) == 0);
    CHECK(iova::translate(window, kIovaWindowBase) == pa);
    CHECK(iova::translate(window, kIovaWindowBase + layout.arena - 1) == pa + layout.arena - 1);
    CHECK(iova::translate(window, kIovaWindowBase + layout.arena) == 0);
    CHECK((mode.arenaMiB <= 16) == (layout.payload <= kPianoCameraSlotBytes));
    if (mode.daily) continue;
    const uint32_t scale = 8;
    PianoIspLayout isp{};
    CHECK(pianoIspLayout(mode.width, mode.height, layout.stride, layout.payload, scale, &isp) == 0);
    CHECK(isp.width == mode.width / 16 && isp.height == mode.height / 16);
    std::vector<uint8_t> raw(layout.payload, 0xff), rgb(isp.samples);
    std::vector<float> work(isp.samples);
    PianoIspStats stats;
    CHECK(pianoIsp(raw.data(), raw.size(), mode.width, mode.height, layout.stride, kPianoCameraBGGR, 64,
                   scale, work.data(), work.size(), rgb.data(), rgb.size(), &stats) == 0);
    CHECK(!rgb.empty() && stats.width == isp.width && stats.height == isp.height && stats.mean[0] == 959 &&
          rgb.front() == 255 && rgb.back() == 255);
  }
  FrameLayout layout;
  const uint32_t maxHeight = (iova::kWindowEnd - kIovaWindowBase - (256u << 10)) / 16;
  CHECK(frameLayout(4, maxHeight, layout) && layout.arena == iova::kWindowEnd - kIovaWindowBase);
  CHECK(!frameLayout(4, maxHeight + 1, layout) && !layout.arena);
  CHECK(!frameLayout(UINT32_MAX - 3, UINT32_MAX, layout));
  CHECK(!frameLayout(4096, 0, layout) && !frameLayout(0, 4096, layout));
  CHECK(!frameLayout(3266, 1836, layout));
  PianoIspLayout isp;
  CHECK(pianoIspLayout(65536, 262144, 81920, SIZE_MAX, 1, &isp) == -1);
}

static void testStartUnwind()
{
  const uint64_t invalid[] = {0, UINT64_MAX & ~uint64_t(kIovaBlockBytes - 1), 1ull << 40, 1ull << 36};
  for (uint64_t pa : invalid) {
    L3Rig r;
    r.b.memPa = pa;
    r.b.r[kSmmu + iova::kIdr2] = 1u << 4 | iova::kIdr2Ptfs4k;
    const auto result = r.run(Sensor::front);
    CHECK(result.failure == StreamFailure::memory && result.cleanOff && result.bufferFreed);
    CHECK(r.b.allocs == 1 && r.b.frees == 1 && !r.b.smmuStores && r.b.violations.empty());
  }
  for (bool table : {false, true}) {   // one unusable page of the frame or of the tables: refused before any SMMU store
    L3Rig missing;
    if (table) missing.ops.invalidTableOffset = 3 * iova::kPageBytes;
    else missing.ops.invalidDmaOffset = kIovaBlockBytes + iova::kPageBytes;
    const auto result = missing.run(Sensor::front);
    CHECK(result.failure == StreamFailure::memory && result.cleanOff && result.bufferFreed);
    CHECK(missing.b.allocs == 1 && missing.b.frees == 1);
    CHECK(!missing.b.smmuStores && missing.b.violations.empty());
  }
  StreamResult early;
  early.pix = true;
  early.failure = StreamFailure::memory;
  CHECK(!pixelModeFailed(early, false));
  early.failure = StreamFailure::csidReset;
  CHECK(pixelModeFailed(early, false) && !pixelModeFailed(early, true));
  {
    L3Rig changed;
    changed.ops.stepHook = [&](int step) {
      if (step != kStepL3Memory) return;
      const RoutePlan old = planRoute(kSmmuBytes, kDramTop, [&](uint32_t off) { return changed.b.v(kSmmu + off); });
      CHECK(old.route == Route::window);
      for (unsigned slot : {old.slot, old.slot + 1}) {
        changed.b.r[kSmmu + iova::smrOffset(slot)] = 0x80000000u | kCamStream;
        changed.b.r[kSmmu + iova::s2crOffset(slot)] = kS2crFault;
      }
    };
    const auto result = changed.run(Sensor::front);
    CHECK(result.failure == StreamFailure::refused && result.cleanOff && result.bufferFreed);
    CHECK(changed.b.allocs == 1 && changed.b.frees == 1 && !changed.b.smmuStores);
  }
  L3Rig r;
  StreamOptions live;
  live.live = true;
  for (int checkpoint : {kStepL3Memory, kStepL3Wm, kStepL3Csid, kStepL3Phy, kStepL3Sensor2}) {
    r.ops.cancelStep = checkpoint;
    const auto result = r.run(Sensor::front, live);
    CHECK(result.ok && result.cleanOff && result.bufferFreed && !result.streamed && r.b.allocs == r.b.frees);
    CHECK(!r.b.windowLive() && !r.b.titan() && r.b.aupFifo.empty() && r.b.violations.empty());
  }
  r.ops.cancelStep = 0;
  r.ops.liveLimit = 2;
  const auto result = r.run(Sensor::rear, live);
  CHECK(result.ok && result.cleanOff && result.bufferFreed && r.ops.liveFrames == 2 && r.b.allocs == r.b.frees);
  CHECK(r.b.violations.empty());
}

// The plan (CameraPlan.h): the names parse to their images' arguments; on one board (c1's tablet) c3rp, c2fx, c3r, c3rs and c3f run
// one after another, each from what the one before left (the SMMU words the release keeps, PLL0's configuration), each with its
// power-down complete, the board as found after the last.
// ------------------------------------------------------------------------------------------------ the pixel path
static StreamOptions pixOptions()
{
  StreamOptions opt;
  opt.live = true;
  opt.pattern = false;
  opt.pix = true;
  return opt;
}

static void testPixRingGeometry()
{
  static_assert(kPianoCameraSlots == 3 && kPianoCameraSlotBytes == (16u << 20) && kLiveRingBytes == (48u << 20));
  LiveRing ring{};
  ring.active = true;
  auto noCopy = [](unsigned, const uint8_t *, uint32_t) { CHECK(false); };
  for (unsigned slot = 0; slot < kPianoCameraSlots; ++slot) {
    CHECK(liveSlotOffset(slot) == slot * (16u << 20));
    CHECK(liveSlotOffset(slot) + kPianoCameraSlotBytes <= kLiveRingBytes);
    CHECK(ring.stagePix(kPianoCameraSlotBytes, slot, nullptr, noCopy) == slot);
    CHECK(ring.stagePix(1, slot, nullptr, noCopy) == kPianoCameraSlots);
    ring.discardWrite(slot);
  }
  CHECK(liveSlotOffset(kPianoCameraSlots - 1) + kPianoCameraSlotBytes == kLiveRingBytes);
  CHECK(ring.stagePix(kPianoCameraSlotBytes + 1, 0, nullptr, noCopy) == kPianoCameraSlots);
  CHECK(ring.stagePix(0, 0, nullptr, noCopy) == kPianoCameraSlots);
  CHECK(ring.stagePix(1, kPianoCameraSlots, nullptr, noCopy) == kPianoCameraSlots);
  CHECK(ring.stagePix(1, ~0u, nullptr, noCopy) == kPianoCameraSlots);
}

static void testPixDirectRing()
{
  constexpr uint32_t bytes = 3110400;
  constexpr unsigned releaseAt = 28, stopAt = 36;
  StreamOptions opt = pixOptions();
  opt.directRing = true;
  opt.ae = false;
  for (unsigned heldCount = 1; heldCount <= kPianoCameraSlots; ++heldCount) {
    L3Rig r;
    auto &ring = r.ops.pixRing;
    auto &mapping = r.b.sharedMem;
    mapping.resize(kLiveRingBytes);
    ring.active = true;
    std::vector<PianoCameraLiveFrame> held;
    std::array<std::vector<uint8_t>, kPianoCameraSlots> snapshots;
    unsigned busy = 0, drops = 0, sinkTargets = 0, resumed = 0;
    const void *lastFrameInvalidated = nullptr;
    r.ops.invalidateHook = [&](const void *p, uint64_t n) {
      if (n == bytes) lastFrameInvalidated = p;
    };
    r.ops.pixRingHook = [&](unsigned slot, bool published) {
      const unsigned n = r.ops.pixFrames;
      const uint64_t target = uint64_t(r.b.pixTargets.back()) << 8;
      if (slot < kPianoCameraSlots) {
        const uint32_t offset = liveSlotOffset(slot);
        CHECK(!(busy & (1u << slot)));
        CHECK(target == kIovaWindowBase + offset);
        CHECK(lastFrameInvalidated == mapping.data() + offset);
        CHECK(published);
        const uint8_t *frame = mapping.data() + offset;
        CHECK(frame[0] == r.b.pixLast[0] && frame[bytes - 1] == r.b.pixLast[2]);
        snapshots[slot].assign(frame, frame + bytes);
        const iova::Window w{r.b.tableMem.data(), r.b.tablePa, kIovaWindowBase,
                             uint32_t(kLiveRingBytes + r.b.mem.size())};
        CHECK(iova::translate(w, target) == r.ops.dmaSharedPage({}, offset));
        CHECK(iova::translate(w, target + 4096) == r.ops.dmaSharedPage({}, offset + 4096));
        CHECK(iova::translate(w, target + ((bytes + 4095) & ~4095u)) == 0);
        if (held.size() < heldCount) {
          CHECK(!ring.release(slot, r.ops.liveSequence));   // ready, no Wait yet
          if (const auto *frameInfo = ring.leaseOldest()) held.push_back(*frameInfo);
          else CHECK(false);
        }
        if (n > releaseAt) {
          CHECK(!held.empty() && slot == held.front().slot);
          ++resumed;
        }
      } else {
        CHECK(!published && slot < kPianoCameraSlots + 2);
        CHECK(target >= kIovaWindowBase + kLiveRingBytes);
        if (slot < kPianoCameraSlots + 2) sinkTargets |= 1u << (slot - kPianoCameraSlots);
        ++drops;
      }
      CHECK(r.b.pixArmed);   // the next target was committed before delivery or dropping this frame
      if (n == releaseAt) {
        CHECK(held.size() == heldCount && drops >= 20 && sinkTargets == 3);
        CHECK(ring.freeSlots() == 0);
        for (unsigned s = 0; s < kPianoCameraSlots; ++s)
          CHECK(snapshots[s].size() == bytes &&
                std::memcmp(mapping.data() + liveSlotOffset(s), snapshots[s].data(), bytes) == 0);
        if (!held.empty()) {
          const auto &first = held.front();
          CHECK(!ring.release(first.slot, first.sequence + 1));
          CHECK(ring.freeSlots() == 0);
          CHECK(ring.release(first.slot, first.sequence));
        }
      }
      busy = ~ring.freeSlots();
      r.b.sceneBlack = !r.b.sceneBlack;
    };
    r.ops.liveLimit = stopAt;   // client disappears with leases outstanding
    const auto result = r.run(Sensor::front, opt);
    CHECK(result.ok && result.cleanOff && result.bufferFreed && resumed == 1 && ring.freeSlots() == 0 && result.bufDone == stopAt);
    CHECK(!result.pixNoSlot && !result.pixUnarmed && !r.b.pixFramesDropped && !r.b.pixRearmed);
    CHECK(!r.ops.pixCopies && !r.ops.pixCopyBytes && !r.b.smmuFaults && r.b.violations.empty());
    CHECK(r.b.allocs == 1 && r.b.frees == 1 && !r.b.windowLive());

    // Start a new connection with a fresh mapping even if the old mapping survives its connection.
    ring.active = false;
    auto oldMapping = std::move(mapping);
    mapping.assign(kLiveRingBytes, 0);
    ring.resetSlots();
    ring.active = true;
    r.ops.liveFrames = r.ops.pixFrames = 0;
    r.ops.liveSequence = r.ops.liveSOF = 0;
    r.ops.liveLimit = 24;
    unsigned delivered = 0;
    r.ops.pixRingHook = [&](unsigned slot, bool published) {
      CHECK(published && slot < kPianoCameraSlots);
      const auto *frame = ring.leaseOldest();
      CHECK(frame && frame->slot == slot && frame->sequence == r.ops.liveSequence);
      if (frame) CHECK(ring.release(frame->slot, frame->sequence));
      ++delivered;
      r.b.sceneBlack = !r.b.sceneBlack;
    };
    const auto again = r.run(Sensor::front, opt);
    CHECK(again.ok && again.cleanOff && again.bufferFreed && delivered == 24 && again.bufDone == 24);
    CHECK(!again.pixNoSlot && !again.pixUnarmed && !r.b.pixFramesDropped && !r.b.pixRearmed);
    CHECK(!r.ops.pixCopies && !r.b.smmuFaults && r.b.violations.empty() && r.b.allocs == 2 && r.b.frees == 2);
    for (unsigned slot = 0; slot < kPianoCameraSlots; ++slot)
      CHECK(snapshots[slot].size() == bytes &&
            std::memcmp(oldMapping.data() + liveSlotOffset(slot), snapshots[slot].data(), bytes) == 0);
  }
}

static void testPixRingCopyFallback()
{
  L3Rig r;
  r.b.sharedMem.resize(kLiveRingBytes);
  r.ops.pixRing.active = true;
  r.ops.liveLimit = 8;
  r.ops.pixRingHook = [&](unsigned, bool published) {
    CHECK(published);
    const auto *frame = r.ops.pixRing.leaseOldest();
    CHECK(frame && frame->slot == 0 && frame->bytes == 3110400);
    if (frame) {
      const uint8_t *copy = r.b.sharedMem.data() + liveSlotOffset(frame->slot);
      const uint64_t offset = (uint64_t(r.b.pixTargets.back()) << 8) - kIovaWindowBase;
      CHECK(offset + frame->bytes <= r.b.mem.size());
      if (offset + frame->bytes <= r.b.mem.size())
        CHECK(std::memcmp(copy, r.b.mem.data() + offset, frame->bytes) == 0);
      CHECK(r.ops.pixRing.release(frame->slot, frame->sequence));
    }
  };
  const auto result = r.run(Sensor::front, pixOptions());
  CHECK(result.ok && result.cleanOff && result.bufferFreed && result.bufDone == 8);
  CHECK(r.ops.pixCopies == 8 && r.ops.pixCopyBytes == 8 * 3110400ull);
  CHECK(!result.pixNoSlot && !result.pixUnarmed && r.b.violations.empty() && !r.b.smmuFaults);
}

// The Spectra pixel path end to end on the model: clocks and power in the reference's order, the plan's words, five slots rotated
// with the next one armed before the completed one is read, every sensor frame published (30 a second), exposure and white
// balance metered on the output, everything off and returned at the end.
static void testPllStandbyReopen()
{
  for (const auto sensor : {Sensor::rear, Sensor::front}) {
    L3Rig r;
    const bool rear = sensor == Sensor::rear;
    const uint64_t m = kMclkCc + kMclkPll, c = kCamCc + kCcPll0, t = kCamCc + pix::kTfe[rear ? 0 : 1].pll;
    r.b.r[m + 0x18] = 0x12345678;
    r.b.r[m + 0x28] = 0x87654321;
    for (unsigned pass = 0; pass < 3; ++pass) {
      if (pass == 2) {  // mismatched standby needs reset before writes
        r.b.r[m + kPllRivianL] = 0x20;
        r.b.r[c + kTaycanL] = 0x20;
        r.b.r[t + kTaycanAlpha] ^= 1;
      }
      for (auto &trace : r.b.clocks) trace = {};
      r.ops.liveSequence = r.ops.liveSOF = 0;
      r.ops.liveLimit = r.ops.liveFrames + 2;
      const auto res = r.run(sensor, pixOptions());
      CHECK(res.ok && res.cleanOff && r.b.violations.empty());
      if (rear) {
        CHECK((r.b.v(m) & 7u) == 6u && !r.b.v(m + 4) && !(r.b.v(m) & kPllLockDet));
        CHECK(!r.b.v(m + 0x18) && !r.b.v(m + 0x28) && r.b.v(m + kPllRivianL) == 0x32);
      }
      for (auto p : {c, t}) {
        CHECK((r.b.v(p) & (kPllResetN | kPllOutctrl | kPllLockDet)) == kPllResetN);
        CHECK(!r.b.v(p + kPllOpmode));
      }
      for (unsigned n = 0; n < 4; ++n) {
        const bool used = n == 0 ? rear : n == 1 || n == (rear ? 2u : 3u);
        CHECK(r.b.clocks[n].writes == (used && pass != 1 ? n ? 7u : 6u : 0u));
        CHECK(r.b.clocks[n].clears == unsigned(used && pass == 2));
      }
    }
  }
}

static void testAntiBanding()
{
  CHECK(validAntiBandingHz(0) && validAntiBandingHz(50) && validAntiBandingHz(60));
  CHECK(!validAntiBandingHz(45) && !validAntiBandingHz(100) && !validAntiBandingHz((1ull << 32) + 50));
  CHECK(measuredGrid(2500, 31884, 50).lines(1) == 784 && measuredGrid(2500, 31884, 60).lines(1) == 653);
  CHECK(measuredGrid(2500, 33333, 50).lines(1) == 750 && measuredGrid(2500, 33333, 60).lines(1) == 625);
  CHECK(measuredGrid(3200, 33333, 50).lines(1) == 960 && measuredGrid(3200, 33333, 60).lines(1) == 800);
  CHECK(!measuredGrid(2500, 31884, 0).lines(1) && !measuredGrid(2500, 31884, 55).lines(1));
  const ShutterGrid grid{784, 1};
  const auto &f = kFrontExposure;
  uint32_t e, g;
  for (unsigned x : {300u, 700u, 1100u, 1900u, 2352u}) {
    aeLiveSplit(f, 2352, grid, uint64_t(x) * f.gMin, e, g);
    CHECK(e == (x == 300 ? x : x <= 1100 ? 784u : x == 1900 ? 1568u : 2352u));
    CHECK(g == std::max(f.gMin, (x * f.gMin + e / 2) / e));
  }
  aeLiveSplit(f, 500, grid, 300ull * f.gMin, e, g);
  CHECK(e == 300 && g == f.gMin);
}

static void testLiveControlFailure()
{
  // The RAW path has queued the opposite target when the write fails: drained by its frame, or, with a sensor that went silent,
  // ended by the ordinary stop.
  for (unsigned kind : {0u, 1u, 2u}) {
    const bool pixel = kind == 1, silent = kind == 2;
    L3Rig r;
    auto opt = pixOptions();
    opt.pix = pixel;
    r.ops.liveLimit = 12;
    r.b.scene[0] = 20;
    r.ops.liveHook = [&](const StreamResult &) { r.b.sensorMute = silent; };
    r.ops.stepHook = [&](int step) { if (step == kStepL3Stream) r.b.rejectLiveControl = true; };
    const auto res = r.run(Sensor::rear, opt);
    CHECK(!r.b.rejectLiveControl && res.sensor.sensorWriteFailures == 1);
    CHECK(!res.ok && res.aeVerdict == AeVerdict::failed && res.failedStep == -kStepL3Stream && res.failure == StreamFailure::table);
    CHECK(res.cleanOff && res.bufferFreed && r.b.violations.empty() && !r.b.smmuFaults);
    CHECK(res.liveDrained == (kind == 0) && (pixel || r.ops.liveFrames == 1));
  }
}

static void testMainsReplay()
{
  for (unsigned hz : {50u, 60u}) for (const bool pixel : {false, true}) for (const bool rear : {false, true}) {
    L3Rig r;
    auto opt = pixOptions();
    opt.pix = pixel;
    opt.antiBandingHz = hz;
    r.b.framePadded = true;
    r.b.mains = hz;
    r.b.kFrameUs = 31884; // donor off-nominal cadence
    r.b.scene[rear ? 0 : 1] = 20;
    r.ops.liveLimit = 60;
    const auto &facts = rear ? kRearExposure : kFrontExposure;
    uint32_t before = 0;
    double residual = 0;
    auto observe = [&](const StreamResult &res) {
      CHECK(res.exposure >= facts.eMin && res.exposure <= (rear ? 4266u : 2808u));
      CHECK(res.gain >= facts.gMin && res.gain <= facts.gMax);
      if (!before && res.bufDone >= 33) {
        before = res.exposure * res.gain;
        r.b.scene[rear ? 0 : 1] = 5;
      }
      if (res.bufDone >= 50) residual = std::max(residual, std::abs(r.b.modulation));
    };
    r.ops.liveHook = observe;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &res) { observe(res); };
    const auto res = r.run(rear ? Sensor::rear : Sensor::front, opt);
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && res.bufDone >= 50);
    CHECK(before && res.exposure * res.gain > before);
    CHECK(r.ops.logIndex("abi2 live anti-banding stage=1") >= 0);
    CHECK(r.ops.logIndex("abi2 live anti-banding stage=2") > r.ops.logIndex("abi2 live anti-banding stage=1"));
    CHECK(res.exposure >= (rear ? 4288u : 2820u) / 4 && residual < 0.001);
    std::printf("lamp %uHz %s %s lines=%u gain=%u peak=%.6f\n", hz, rear ? "rear" : "front",
                pixel ? "pix" : "raw", res.exposure, res.gain, residual);
  }
}

static void testMeterInvalidation()
{
  for (bool live : {true, false}) {
    L3Rig r;
    r.b.framePadded = true;
    r.b.scene[0] = 20;
    r.ops.liveLimit = 8;
    StreamOptions opt;
    opt.pattern = false;
    opt.live = live;
    unsigned partial = 0, full = 0, last = 0;
    r.ops.invalidateHook = [&](const void *p, uint64_t bytes) {
      const auto offset = uintptr_t(p) - uintptr_t(r.b.mem.data());
      constexpr uintptr_t payload = 5104 * 3072, second = (payload + (256u << 10) + 4095u) & ~uintptr_t(4095);
      if (r.ops.steps.back() != kStepL3Stream || (offset >= payload && (!live || offset < second || offset >= second + payload))) return;
      if ((offset && offset != second) || bytes != payload) ++partial;
      else {
        CHECK(last != r.b.framesWritten);
        last = r.b.framesWritten;
        ++full;
      }
    };
    const auto res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && res.aeCount && !partial);
    CHECK(full == (live ? r.ops.liveFrames : res.aeCount));
  }
}

static void testPixStream()
{
  for (const Sensor which : {Sensor::rear, Sensor::front}) {
    const bool rear = which == Sensor::rear;
    const unsigned si = rear ? 0 : 1;
    L3Rig r;
    r.b.scene[si] = rear ? 20 : 3;
    r.b.pixTint[0] = 1536;   // a warm scene: red 1.5x, blue 0.7x of green before white balance
    r.b.pixTint[1] = 717;
    r.ops.liveLimit = 150;
    unsigned checked = 0;
    r.ops.pixHook = [&](const uint8_t *frame, const pix::Geometry &g, const StreamResult &) {
      CHECK(g.outW == 1920 && g.outH == 1080 && g.stride == 1920 && g.frameBytes == 3110400);
      // The whole frame is the model's last one: first and last luma, first and last chroma pair.
      CHECK(frame[0] == r.b.pixLast[0] && frame[g.yBytes - 1] == r.b.pixLast[0]);
      CHECK(frame[g.yBytes] == r.b.pixLast[1] && frame[g.yBytes + 1] == r.b.pixLast[2] && frame[g.frameBytes - 1] == r.b.pixLast[2]);
      ++checked;
    };
    const uint64_t before = r.b.now;
    const auto snapshot = l3Snapshot(r.b);
    const StreamResult res = r.run(which, pixOptions());
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(res.ok && res.pix && res.cleanOff && res.bufferFreed && r.b.allocs == r.b.frees && res.refusedStores == 0);
    CHECK(r.b.violations.empty() && r.b.smmuFaults == 0);
    CHECK(res.csidFullVersion == 0x90800000u && res.tfeFullVersion == 0x90800001u && res.pixSlots == 5);
    // Every sensor frame: none dropped for want of a target, none re-armed over, none missing between publications.
    CHECK(r.ops.pixFrames == 150 && checked == 150 && r.ops.pixMissing == 0 && r.ops.liveSkips == 0);
    CHECK(r.b.pixFramesDropped == 0 && r.b.pixRearmed == 0 && res.pixNoSlot == 0 && res.pixUnarmed == 0);
    CHECK(res.sof >= 150 && res.bufDone >= 150 && res.bufDone <= 151);
    // 150 frames in 5 s of stream (plus the power sequences): 30 a second, not 15.
    CHECK(res.streamUs >= 148 * 33333ull && res.streamUs <= 152 * 33333ull && r.b.now > before);
    if (res.streamUs > 152 * 33333ull || res.streamUs < 148 * 33333ull) std::printf("  pix stream %llu us for %u frames\n", (unsigned long long)res.streamUs, res.bufDone);
    // The slots rotate: each frame lands in the slot after the previous one's, all five in use.
    CHECK(r.b.pixTargets.size() >= 150);
    const uint32_t slot = pix::frameSlotBytes(pix::Geometry{0, 0, 0, 0, 0, 0, 1920, 1080, 1920, 2073600, 1036800, 3110400}) >> 8;
    for (size_t i = 1; i < r.b.pixTargets.size(); ++i) {
      const uint32_t a = (r.b.pixTargets[i - 1] - r.b.pixTargets[0] % slot) / slot, b = (r.b.pixTargets[i] - r.b.pixTargets[0] % slot) / slot;
      CHECK(b % 5 == (a + 1) % 5);
    }
    CHECK(r.b.pixTargets[0] == kIovaWindowBase >> 8);
    // Exposure settles near the target on the linear scale, white balance near the inverse of the tint.
    CHECK(res.aeCount >= 10 && res.aeVerdict != AeVerdict::failed && res.pixUpdates >= 2);
    CHECK(res.pixRed > 1024 * 1024 / 1536 * 90 / 100 && res.pixRed < 1024 * 1024 / 1536 * 112 / 100);
    CHECK(res.pixBlue > 1024 * 1024 / 717 * 90 / 100 && res.pixBlue < 1024 * 1024 / 717 * 112 / 100);
    pix::Linear lin;
    pix::linearTable(pix::kDefaultContrast, lin);
    const unsigned luma = lin.of[r.b.pixLast[0]] * 959u / 1023u;
    CHECK(luma >= 110 && luma <= 215);
    if (!(luma >= 110 && luma <= 215)) std::printf("  pix luma %u (Y %u) e=%u g=%u dgain=%u\n", luma, r.b.pixLast[0], res.exposure, res.gain, res.pixDigital);
    // The teardown: write masters, IPP, sensor, PHY, CSID reset; the TFE's domain collapsed after its clocks; CAMCC as found
    // (the TFE's PLL keeps its configuration words in standby, as PLL0 does).
    CHECK(r.b.lastEvent("pix wm off") >= 0 && r.b.lastEvent("pix wm off") < r.b.lastEvent("ipp stop"));
    CHECK(r.b.lastEvent("ipp stop") < r.b.lastEvent("phy off") && r.b.lastEvent("phy off") < r.b.lastEvent("pix csid reset"));
    CHECK(r.b.lastEvent("pix csid reset") < r.b.lastEvent("tfe gdsc off") && r.b.lastEvent("tfe gdsc off") < r.b.lastEvent("titan off"));
    auto after = withoutKept(l3Snapshot(r.b), res, r.plan, r.b);
    auto was = withoutKept(snapshot, res, r.plan, r.b);
    for (const pix::TfeFacts &t : pix::kTfe)
      for (uint32_t o = 0; o <= 0x30; o += 4) {
        after.erase(kCamCc + t.pll + o);
        was.erase(kCamCc + t.pll + o);
      }
    CHECK(same(was, after));
    CHECK(!r.b.pixPllRunning(si) && !r.b.pixGdscOn(si) && !r.b.pixWmEnabled());
    CHECK(r.ops.logIndex("abi2 live") >= 0 && r.ops.logIndex("pix frame sensor=") >= 0 && r.ops.logIndex("checkpoint step=330") >= 0);
    // The rear streams both flips (its mount) with the Bayer order that goes with them; the front has no flip.
    if (rear) CHECK(r.b.rearSlave.reg[0x0101] == 3);
  }
}

// Desk-tilted front selfie stream with an overhead ceiling LED lamp + green-saturated halo at (x=62%, y=22%, r=7%): portrait
// metering excludes the 0..30 % ceiling strip and rejects the saturated halo from AWB, converging face luma to aeTarget and WB
// to neutral instead of crushing the room dark.
static void testPixFrontCeilingLamp()
{
  pix::Linear lin;
  pix::linearTable(pix::kDefaultContrast, lin);

  // Without portrait metering, the overhead ceiling lamp inflates luma and triggers highlight cuts, crushing the face/room dark.
  L3Rig plainRig;
  plainRig.b.scene[1] = 3;
  plainRig.b.pixCeilingLamp = true;
  plainRig.b.pixTint[0] = 819;   // OV32D40 4000 K indoor raw balance: R = 0.80 G, B = 0.69 G
  plainRig.b.pixTint[1] = 706;
  plainRig.ops.liveLimit = 120;
  StreamOptions plainOpt = pixOptions();
  plainOpt.frontPortrait = false;
  plainOpt.awbNeutral = false;
  const StreamResult plainRes = plainRig.run(Sensor::front, plainOpt);
  CHECK(plainRes.ok && plainRes.cleanOff);
  const unsigned crushedLuma = lin.of[plainRig.b.pixLast[0]] * 959u / 1023u;
  CHECK(crushedLuma < 80);

  // With frontPortrait + awbNeutral (the shipped governed defaults), the face/room converges cleanly to aeTarget (110..215)
  // and neutral white balance (~1280 red, ~1450 blue).
  L3Rig portRig;
  portRig.b.scene[1] = 3;
  portRig.b.pixCeilingLamp = true;
  portRig.b.pixTint[0] = 819;
  portRig.b.pixTint[1] = 706;
  portRig.ops.liveLimit = 120;
  StreamOptions portOpt = pixOptions();
  portOpt.frontPortrait = true;
  portOpt.awbNeutral = true;
  const StreamResult portRes = portRig.run(Sensor::front, portOpt);
  CHECK(portRes.ok && portRes.cleanOff && portRig.b.violations.empty() && portRig.b.smmuFaults == 0);
  const unsigned faceLuma = lin.of[portRig.b.pixLast[0]] * 959u / 1023u;
  CHECK(faceLuma >= 110 && faceLuma <= 215 && faceLuma > crushedLuma * 2);
  CHECK(portRes.pixRed >= 1150 && portRes.pixRed <= 1420 && portRes.pixBlue >= 1320 && portRes.pixBlue <= 1600);
  CHECK(std::abs(int(portRig.b.pixLast[1]) - 128) <= 4 && std::abs(int(portRig.b.pixLast[2]) - 128) <= 4);
}

// Continuous autofocus on the pixel path (piano-camera-af): the actuator's init and rails as on the RAW path, the first search
// after exposure has settled, a lock at the lens model's in-focus code, exposure held during the search, no lens write while the
// scene is static, a new search when the scene's distance changes, the lens parked in steps at the end. Off: no actuator traffic.
static void testPixAf()
{
  StreamOptions opt = pixOptions();
  opt.af = opt.awbNeutral = opt.frontPortrait = true;
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.ops.liveLimit = 420;
    unsigned frames = 0, lockFrame = 0, writesAtLock = 0, writesBeforeChange = 0, relockFrame = 0;
    uint32_t eAtSearch = 0, gAtSearch = 0;
    bool exposureMoved = false;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &res) {
      ++frames;
      // (the frame is published before the search sees it: the lock's own frame still shows the search's exposure)
      const bool locked = r.ops.logIndex("af lock sensor=1 scan=1 ") >= 0;
      const bool searching = r.ops.logIndex("af sample sensor=1 scan=1 n=1 ") >= 0 && !locked;
      if (searching && !eAtSearch) {
        eAtSearch = res.exposure;
        gAtSearch = res.gain;
      }
      if (searching && (res.exposure != eAtSearch || res.gain != gAtSearch)) {
        if (!exposureMoved) std::printf("  af: exposure moved in the search at frame %u: e %u -> %u g %u -> %u\n", frames, eAtSearch, res.exposure, gAtSearch, res.gain);
        exposureMoved = true;
      }
      if (!lockFrame && locked) {
        lockFrame = frames;
        writesAtLock = unsigned(r.b.focusWrites.size());
      }
      if (frames == 250) {
        writesBeforeChange = unsigned(r.b.focusWrites.size());
        r.b.pixLensPeak = 800;   // the scene is now in focus at another code
      }
      if (!relockFrame && r.ops.logIndex("af lock sensor=1 scan=2 ") >= 0) relockFrame = frames;
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(res.ok && res.pix && res.cleanOff && res.bufferFreed && r.b.violations.empty() && r.b.smmuFaults == 0);
    CHECK(r.ops.pixFrames == 420 && res.pixNoSlot == 0 && res.pixUnarmed == 0 && r.b.pixFramesDropped == 0);
    // The first search: not before frame 15, locked within 2.2 s of its start, within a quarter step of the model's peak.
    CHECK(lockFrame >= 15 + 10 && lockFrame <= 15 + 12 + 66);
    CHECK(r.ops.logIndex("af: continuous autofocus on sensor=1") >= 0 && r.ops.logIndex("af stopped sensor=1 state=locked scans=2 locks=2 relocks=1") >= 0);
    CHECK(r.ops.logIndex("af change sensor=1 n=1 ") >= 0 && r.ops.logIndex("af relock sensor=1 scan=2 kind=full reason=sharpness") >= 0);
    CHECK(r.ops.afReports > 300 && r.ops.afLast.state == af::Continuous::locked && r.ops.afLast.scans == 2 && r.ops.afLast.fulls == 2);
    CHECK(r.ops.afLast.lockPos == int(res.afDac) && r.ops.afLastDac == res.afDac && r.ops.afLast.caf == 1);
    CHECK(!exposureMoved && eAtSearch != 0);
    // Static between the lock and the change: not one actuator write.
    CHECK(writesAtLock > 5 && writesBeforeChange == writesAtLock);
    // The change at frame 250: the change seen, the new scene steady for half a second, then the second search and its lock at
    // the new peak.
    CHECK(relockFrame > 250 + af::Continuous::kEnter + af::Continuous::kStable && relockFrame <= 250 + 20 + 80);
    if (!(relockFrame > 250 + 21 && relockFrame <= 350)) std::printf("  af: relock frame %u\n", relockFrame);
    CHECK(res.afScans == 2 && res.afLocks == 2 && res.afRelocks == 1 && res.afDac >= 800 - 20 && res.afDac <= 800 + 20);
    if (!(res.afDac >= 780 && res.afDac <= 820)) std::printf("  af: lock dac %u sharp %u lock frame %u relock frame %u\n", res.afDac, res.afSharp, lockFrame, relockFrame);
    // The actuator's own sequence: the four init bytes, the first DAC 0, then moves; at the end parked to 0 in steps of at most 16.
    const std::vector<std::vector<uint8_t>> init = {{0x02, 0}, {0x02, 2}, {0x06, 0x40}, {0x07, 0x73}, {0x03, 0, 0}};
    CHECK(r.b.focusWrites.size() > init.size() && std::equal(init.begin(), init.end(), r.b.focusWrites.begin()));
    CHECK(r.b.focusDac == 0);
    unsigned last = 0, parkFrom = 0;
    for (size_t i = r.b.focusWrites.size(); i-- > init.size();) {   // the tail that only descends is the park
      const unsigned code = unsigned(r.b.focusWrites[i][1]) * 256 + r.b.focusWrites[i][2];
      if (code < last) break;
      CHECK(code - last <= 16);
      last = code;
      parkFrom = code;
    }
    CHECK(parkFrom >= 780 && parkFrom <= 820);
    // White balance and exposure still work around the searches.
    CHECK(res.aeCount >= 10 && res.aeVerdict != AeVerdict::failed);
    // The administrator's control on this path: a DAC code holds the lens (no search), `scan` hands it back.
    L3Rig m;
    m.b.scene[0] = 20;
    m.b.pixLensPeak = 420;
    m.ops.liveLimit = 260;
    unsigned n = 0;
    m.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      ++n;
      if (n == 5) m.ops.focusRequest = 900;
      if (n == 120) {
        CHECK(m.b.focusDac == 900 && m.ops.logIndex("af sample") < 0);
        m.ops.focusRequest = kPianoCameraFocusScan;
      }
    };
    const StreamResult held = m.run(Sensor::rear, opt);
    CHECK(held.ok && held.cleanOff && m.b.violations.empty() && held.afLocks == 1 && held.afDac >= 400 && held.afDac <= 440);
    CHECK(m.ops.logIndex("af: held at the requested dac=900") >= 0 && m.ops.logIndex("af: a new search was requested") >= 0);
  }
  // The front camera has no actuator; af without the pixel path, and the pixel path without af: no actuator traffic at all.
  {
    L3Rig r;
    r.b.scene[1] = 3;
    r.ops.liveLimit = 90;
    const StreamResult front = r.run(Sensor::front, opt);
    CHECK(front.ok && front.cleanOff && r.b.focusTraffic == 0 && front.afScans == 0 && r.ops.logIndex("af:") < 0);
    // The front's portrait metering on a uniform scene settles where the plain meter does.
    pix::Linear lin;
    pix::linearTable(pix::kDefaultContrast, lin);
    const unsigned luma = lin.of[r.b.pixLast[0]] * 959u / 1023u;
    CHECK(r.ops.logIndex("pix 3a sensor=2: portrait metering") >= 0 && front.aeCount >= 5 && front.aeVerdict != AeVerdict::failed && luma >= 110 && luma <= 215);
    if (!(front.aeCount >= 5 && luma >= 110 && luma <= 215))
      std::printf("  front portrait: log=%ld ae=%u verdict=%u luma=%u\n", r.ops.logIndex("pix 3a sensor=2: portrait metering"), front.aeCount, unsigned(front.aeVerdict), luma);
    L3Rig off;
    off.b.scene[0] = 20;
    off.b.pixLensPeak = 420;
    off.ops.liveLimit = 40;
    const StreamResult plain = off.run(Sensor::rear, pixOptions());
    CHECK(plain.ok && plain.cleanOff && off.b.focusTraffic == 0 && plain.afScans == 0 && off.ops.logIndex("af") < 0);
    CHECK(off.ops.logIndex("pix 3a sensor=2: portrait metering") < 0);
    L3Rig raw;
    raw.ops.liveLimit = 6;
    StreamOptions rawOpt;
    rawOpt.live = rawOpt.af = true;
    rawOpt.pattern = false;
    const StreamResult rawRes = raw.run(Sensor::rear, rawOpt);
    CHECK(rawRes.ok && !rawRes.pix && rawRes.cleanOff && raw.b.focusTraffic == 0);
  }
  // The actuator fails (no acknowledge; a move that times out): the picture continues, autofocus is off for the stream.
  for (auto fault : {Board::FocusFault::nack, Board::FocusFault::moveTimeout}) {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.b.focusFault = fault;
    r.ops.liveLimit = 90;
    const StreamResult res = r.run(Sensor::rear, opt);
    for (auto &v : r.b.violations) std::printf("  violation (af fault): %s\n", v.c_str());
    CHECK(res.ok && res.cleanOff && res.bufferFreed && r.ops.pixFrames == 90 && r.b.violations.empty() && r.b.smmuFaults == 0);
    CHECK(res.afLocks == 0 && r.ops.logIndex("af: off for this stream") >= 0 && res.pixNoSlot == 0);
  }
}

// Continuous focus on the pixel path (CameraAf.h's watch over a lock, through the stream): twice the light (exposure moves, the
// picture is as sharp once it has settled) moves nothing; a small move of the subject is found by a short search; the live
// switch (machdep.piano_camera_caf) off keeps the lens through a change, on again finds the subject; off from the start still
// focuses once.
static void testPixCaf()
{
  StreamOptions opt = pixOptions();
  opt.af = opt.awbNeutral = opt.frontPortrait = true;
  const auto writes = [](const L3Rig &r) { return unsigned(r.b.focusWrites.size()); };
  const auto logged = [](const L3Rig &r, const char *text) {   // anywhere in a line (logIndex matches a line's start)
    for (const std::string &line : r.ops.log)
      if (line.find(text) != std::string::npos) return true;
    return false;
  };
  // twice the light at frame 200
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.ops.liveLimit = 420;
    unsigned frames = 0, atLight = 0, atEnd = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      ++frames;
      if (frames == 200) {
        atLight = writes(r);
        r.b.scene[0] = 40;
      }
      if (frames == 419) atEnd = writes(r);
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && res.afLocks == 1 && res.afScans == 1 && atLight > 5 && atEnd == atLight);
    CHECK(res.aeWrites > 0 && res.afExposureHeld > 0 && res.afRecoveries == res.afChanges);
    if (!(res.afScans == 1 && atEnd == atLight && res.afExposureHeld > 0))
      std::printf("  caf light: scans=%u changes=%u recovered=%u held=%u writes %u -> %u\n", res.afScans, res.afChanges, res.afRecoveries,
                  res.afExposureHeld, atLight, atEnd);
  }
  // the subject moves a little (420 -> 470) at frame 200: a short search
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.ops.liveLimit = 420;
    unsigned frames = 0, atMove = 0, atEnd = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      ++frames;
      if (frames == 200) {
        atMove = writes(r);
        r.b.pixLensPeak = 470;
      }
      if (frames == 419) atEnd = writes(r);
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && res.afScans == 2 && res.afLocals == 1 && res.afFulls == 1);
    CHECK(res.afEscalations == 0 && res.afRelocks == 1 && res.afDac >= 470 - 12 && res.afDac <= 470 + 12 && atEnd - atMove <= 8);
    CHECK(r.ops.logIndex("af relock sensor=1 scan=2 kind=local") >= 0 && logged(r, "full=1 local=1 esc=0"));
    if (!(res.afLocals == 1 && res.afDac >= 458 && res.afDac <= 482))
      std::printf("  caf small move: scans=%u local=%u full=%u esc=%u dac=%u moves=%u\n", res.afScans, res.afLocals, res.afFulls,
                  res.afEscalations, res.afDac, atEnd - atMove);
  }
  // The user taps the top left at frame 150, where another thing is, at 700: the lens goes there within two seconds, although
  // nothing changed in the picture, and stays. At frame 300 the scene changes there: back to the centre, at 420.
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.b.pixCornerPeak = 700;
    r.ops.liveLimit = 480;
    unsigned frames = 0, before = 0, tapped = 0, later = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      ++frames;
      if (frames == 150) {
        before = r.b.focusDac;
        r.ops.focusRequest = kPianoCameraFocusPoint | 30u << 8 | 30u;
      }
      if (frames == 210) tapped = r.b.focusDac;
      if (frames == 300) {
        later = r.b.focusDac;
        r.b.pixCornerPeak = 100;
      }
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && before >= 400 && before <= 440);
    CHECK(tapped >= 680 && tapped <= 720 && later == tapped && res.afDac >= 400 && res.afDac <= 440);
    CHECK(r.ops.logIndex("af: a new search at the tapped point 30,30") >= 0 && r.ops.logIndex("af: the scene changed, the tapped point") >= 0);
    if (!(tapped >= 680 && tapped <= 720 && later == tapped && res.afDac >= 400 && res.afDac <= 440))
      std::printf("  tap: before=%u tapped=%u later=%u end=%u\n", before, tapped, later, res.afDac);
  }
  // the switch: off at frame 150, the subject moves at 200 (nothing happens), on again at 300 (found)
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.ops.liveLimit = 420;
    unsigned frames = 0, atOff = 0, atOn = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      ++frames;
      if (frames == 150) {
        r.ops.caf = false;
        atOff = writes(r);
      }
      if (frames == 200) r.b.pixLensPeak = 800;
      if (frames == 300) {
        atOn = writes(r);
        r.ops.caf = true;
      }
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && atOff > 5 && atOn == atOff && res.afScans == 2 && res.afDac >= 780 && res.afDac <= 820);
    CHECK(r.ops.logIndex("af caf=0 sensor=1") >= 0 && r.ops.logIndex("af caf=1 sensor=1") >= 0 && logged(r, "reason=enabled"));
    if (!(atOn == atOff && res.afScans == 2 && res.afDac >= 780 && res.afDac <= 820))
      std::printf("  caf switch: scans=%u dac=%u writes off %u on %u\n", res.afScans, res.afDac, atOff, atOn);
  }
  // off from the start: one search, then the lens stays through a change
  {
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.ops.liveLimit = 300;
    r.ops.caf = false;
    unsigned frames = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      if (++frames == 150) r.b.pixLensPeak = 800;
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    CHECK(res.ok && res.cleanOff && res.afScans == 1 && res.afLocks == 1 && res.afDac >= 400 && res.afDac <= 440 && res.afChanges == 0);
    CHECK(logged(r, "caf=0 (machdep.piano_camera_caf") && r.ops.afLast.caf == 0);
  }
}

// W-601: the lens finds another subject, one with a small lamp in it, and the lamp clips as it comes into focus. The picture goes to
// its new brightness and stays there: it is never darker on the way than where it settles.
static void testPixFocusLampNoDip()
{
  for (const unsigned lamp : {600u, 640u, 680u}) {
    StreamOptions opt = pixOptions();
    opt.af = opt.awbNeutral = opt.frontPortrait = true;
    opt.antiBandingHz = 50;
    L3Rig r;
    r.b.scene[0] = 20;
    r.b.pixLensPeak = 420;
    r.b.pixLensAmp = 12;
    r.b.pixSpot = 500;
    r.ops.liveLimit = 420;
    unsigned frames = 0, before = 0, darkest = 255, settled = 0;
    r.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &) {
      if (++frames == 200) {
        before = r.b.pixLast[0];
        r.b.pixLensPeak = 800;
        r.b.pixSpot = lamp;
      }
      if (frames > 200) darkest = std::min<unsigned>(darkest, settled = r.b.pixLast[0]);
    };
    const StreamResult res = r.run(Sensor::rear, opt);
    std::printf("  lamp %u %%: luma %u before, %u at the darkest, %u settled\n", lamp, before, darkest, settled);
    CHECK(res.ok && res.cleanOff && r.b.violations.empty() && res.afLocks == 2 && res.afDac >= 780 && res.afDac <= 830);
    CHECK(settled < before);        // the lamp did make the exposure go down
    CHECK(darkest + 1 >= settled);  // (one code of rounding)
  }
}

// piano-camera-faststart (Stream::writeTables): the front's init and mode tables in sequential writes. On the model's sensor (its
// register address advances within a write) the registers at stream-on are those of the single writes, with a fraction of the
// transactions and of the bus time; the mode's longest run (0x3800-0x380f) read back from 0x3808; a sensor without the auto-increment,
// or one that refuses a fourth value, is caught and gets the single writes; the rear's sequence is word for word the same.
static void testFaststart()
{
  struct Run {
    StreamResult res;
    std::map<uint16_t, uint8_t> regs;   // the sensor's registers at stream-on
    unsigned starts = 0, stores = 0, quiet = 0, slaveWrites = 0;
    uint64_t tableModelUs = 0;
    std::vector<std::string> log;
  };
  const auto go = [](Sensor which, bool fast, int injection) {
    Run out;
    L3Rig r;
    Slave &sl = which == Sensor::rear ? r.b.rearSlave : r.b.frontSlave;
    sl.noAutoIncrement = injection == 1;
    sl.nackFourthValue = injection == 2;
    r.ops.liveLimit = 3;
    uint64_t at312 = 0;
    r.ops.stepHook = [&](int n) {
      if (n == kStepL3Sensor2) at312 = r.b.now;
      if (n == kStepL3Stream) {
        out.regs = sl.reg;
        out.starts = sl.starts;
        out.slaveWrites = sl.writes;
        out.stores = r.b.stores;
        out.quiet = r.b.quietStores;
        out.tableModelUs = r.b.now - at312;
      }
    };
    StreamOptions o = pixOptions();
    o.faststart = fast;
    out.res = r.run(which, o);
    for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
    CHECK(r.b.violations.empty() && out.res.ok && out.res.cleanOff && out.res.bufferFreed && r.ops.pixFrames == 3);
    out.log = r.ops.log;
    return out;
  };
  const auto has = [](const Run &run, const char *prefix) {
    for (const std::string &l : run.log)
      if (!l.compare(0, std::strlen(prefix), prefix)) return true;
    return false;
  };
  const Run single = go(Sensor::front, false, 0), fast = go(Sensor::front, true, 0);
  CHECK(!single.res.burst && single.res.tableRuns == 0 && !has(single, "faststart"));
  CHECK(fast.res.burst && !fast.res.burstFallback && fast.res.burstVerified == 8 && has(fast, "faststart sensor=2 tables"));
  CHECK(fast.regs == single.regs && fast.regs.size() > 800);
  CHECK(fast.res.tableWrites == single.res.tableWrites && fast.slaveWrites == single.slaveWrites);
  // 870 table writes in 204 transactions (the tables' runs of up to 16), the verify reads and the controls on top
  CHECK(fast.res.tableRuns >= 150 && fast.res.tableRuns <= 260);
  CHECK(fast.starts * 3 < single.starts);
  CHECK(fast.quiet * 2 < single.quiet);
  CHECK(fast.tableModelUs * 2 < single.tableModelUs);
  std::printf("  faststart (model): front tables %llu -> %llu us of line time, %u -> %u transactions, %u -> %u line stores\n",
              (unsigned long long)single.tableModelUs, (unsigned long long)fast.tableModelUs, single.starts, fast.starts, single.quiet,
              fast.quiet);
  // Injections: caught (the read-back, the refused second value), then the single writes: the same registers at stream-on.
  // (The model's sensor without the auto-increment also mangles the driver's own three-byte exposure write: compared with its single
  // writes, not with the real sensor's.)
  const Run noInc = go(Sensor::front, true, 1), noIncSingle = go(Sensor::front, false, 1), nack = go(Sensor::front, true, 2);
  CHECK(noInc.res.burstFallback && noInc.res.burstWhy && !std::strcmp(noInc.res.burstWhy, "a value did not read back"));
  CHECK(noInc.res.burstReg == 0x3808 && noInc.res.burstWrote == 0x0c && has(noInc, "faststart sensor=2 FALLBACK"));
  CHECK(noInc.regs == noIncSingle.regs && !noIncSingle.res.burst);
  CHECK(nack.res.burstFallback && nack.res.burstWhy && !std::strcmp(nack.res.burstWhy, "a sequential write failed"));
  CHECK(nack.regs == single.regs && nack.res.failedStep == 0);
  // The rear (CCI0): faststart changes nothing.
  const Run rearSingle = go(Sensor::rear, false, 0), rearFast = go(Sensor::rear, true, 0);
  CHECK(!rearFast.res.burst && rearFast.res.tableRuns == 0 && rearFast.regs == rearSingle.regs);
  CHECK(rearFast.stores == rearSingle.stores && rearFast.quiet == rearSingle.quiet && rearFast.log == rearSingle.log);
}

// pix asked for but not applicable (a bounded probe, the colour bars), or not asked for: the RAW path, word for word.
static void testPixNotApplied()
{
  L3Rig r;
  r.ops.liveLimit = 3;
  StreamOptions opt = pixOptions();
  opt.pix = false;
  opt.directRing = true;
  const StreamResult raw = r.run(Sensor::front, opt);
  CHECK(raw.ok && !raw.pix && r.ops.pixFrames == 0 && r.ops.liveFrames == 3 && r.b.pixFramesWritten == 0 && r.b.violations.empty());
  CHECK(r.b.lastEvent("tfe gdsc off") < 0 && raw.csidFullVersion == 0);
  L3Rig probe;
  opt.pix = true;
  opt.liveDiagnostics = true;
  opt.liveProbeFrames = 5;
  const StreamResult bounded = probe.run(Sensor::front, opt);
  CHECK(bounded.ok && !bounded.pix && bounded.bufDone == 5 && probe.b.pixFramesWritten == 0 && probe.b.violations.empty());
  // The allowlist follows: the pixel path's words are writable only on a pixel-path stream, and only this sensor's blocks.
  PowerOptions po;
  po.camss = po.votes = true;
  Session<TestOps> session(r.ops, po);
  Stream<TestOps> off(r.ops, session, StreamOptions());
  const uint64_t tfe0 = pix::kTfe[0].tfe, tfe1 = pix::kTfe[1].tfe, csid0 = pix::kTfe[0].csid, csid1 = pix::kTfe[1].csid;
  CHECK(!off.writable(tfe0 + pix::wm(7)) && !off.writable(csid0 + pix::kCsidIppCfg0) && !off.writable(kCamCc + pix::kTfe[0].gdsc));
  CHECK(!off.writable(kCamCc + pix::kTfe[0].pll) && !off.writable(kCamCc + pix::kTfe[0].rcg) && !off.writable(kCamCc + pix::kCsidRcg));
  Stream<TestOps> on(r.ops, session, pixOptions());   // a stream not yet run is the rear's
  CHECK(on.writable(tfe0 + pix::wm(7) + 4) && on.writable(tfe0 + pix::wm(8)) && on.writable(csid0 + pix::kCsidIppCfg0));
  CHECK(on.writable(tfe0 + pix::kWbGainR) && on.writable(tfe0 + pix::kGlutDmiData) && on.writable(tfe0 + pix::kBusCgcOverride));
  CHECK(on.writable(kCamCc + pix::kTfe[0].gdsc) && on.writable(kCamCc + pix::kTfe[0].pll + 0x10) && on.writable(kCamCc + pix::kTfe[0].rcg + 4));
  CHECK(on.writable(kCamCc + pix::kCsidBranch) && on.writable(kCamCc + pix::kCamnocRtTfeMain[2]));
  CHECK(!on.writable(tfe1 + pix::wm(7)) && !on.writable(csid1 + pix::kCsidIppCfg0) && !on.writable(kCamCc + pix::kTfe[1].gdsc));
  CHECK(!on.writable(kCamCc + pix::kTfe[1].pll) && !on.writable(tfe0 + pix::wm(6)) && !on.writable(tfe0 + pix::wm(9)));
  CHECK(!on.writable(tfe0 + 0x2000) && !on.writable(tfe0 + pix::kWbGainR + 1) && !on.writable(csid0 + pix::kCsidFullBytes));
  CHECK(!on.writable(pix::kTfe[0].tfe + 0x10000) && !on.writable(kBlocks[2].pa));
}

// The fallback: a pixel-path start that cannot work ends clean (everything off, the DMA lease back) with its failure, and the
// RAW path then streams on the same hardware. The kernel turns pix off for the rest of the boot on such a failure.
static void testPixFallback()
{
  struct Case {
    const char *name;
    void (*inject)(Board &);
    int step;
    StreamFailure failure;
  };
  const Case cases[] = {
    {"gdsc", [](Board &b) { b.pixGdscStuck = true; }, kStepL3Clocks, StreamFailure::branch},
    {"pll", [](Board &b) { b.pixPllNoLock = true; }, kStepL3Pll, StreamFailure::pll},
    {"csid reset", [](Board &b) { b.pixCsidResetStuck = true; }, kStepL3CsidReset, StreamFailure::csidReset},
    {"no frame", [](Board &b) { b.pixNoBufDone = true; }, kStepL3Stream, StreamFailure::noFrame},
  };
  for (const Case &k : cases) {
    L3Rig r;
    r.b.scene[0] = 20;
    k.inject(r.b);
    r.ops.liveLimit = 5;
    const StreamResult failed = r.run(Sensor::rear, pixOptions());
    const bool resetStuck = k.failure == StreamFailure::csidReset;
    if (!(failed.failedStep == -k.step && failed.failure == k.failure)) std::printf("  pix fallback %s: step %d\n", k.name, failed.failedStep);
    CHECK(!failed.ok && failed.pix && failed.failedStep == -k.step && failed.failure == k.failure && r.ops.pixFrames == 0);
    // (a failure before the frame memory's step never leased it)
    CHECK(failed.cleanOff && (failed.bufferFreed || k.step < kStepL3Memory) && r.b.allocs == r.b.frees);
    if (!failed.cleanOff)
      std::printf("  pix fallback %s: clean=%u freed=%u wmStopped=%u warnings=%u why=%s\n", k.name, failed.cleanOff, failed.bufferFreed,
                  failed.wmStopped, failed.offWarnings, failed.why ? failed.why : "-");
    for (auto &v : r.b.violations) std::printf("  violation (%s): %s\n", k.name, v.c_str());
    CHECK(r.b.violations.empty() && r.b.smmuFaults == 0 && !r.b.pixWmEnabled() && !r.b.pixGdscOn(0) && !r.b.pixPllRunning(0));
    (void)resetStuck;
    // The same rig, the fault still present, pix off: the RAW path is untouched by it.
    r.ops.liveFrames = 0;
    r.ops.liveSequence = r.ops.liveSOF = 0;
    StreamOptions raw = pixOptions();
    raw.pix = false;
    const StreamResult again = r.run(Sensor::rear, raw);
    CHECK(again.ok && again.cleanOff && again.bufferFreed && r.ops.liveFrames == 5 && r.ops.pixFrames == 0 && r.b.violations.empty());
  }
  // A cancel in the middle of a pixel-path stream, and one before its first frame: clean both times, and a restart works.
  L3Rig r;
  r.b.scene[1] = 3;
  for (const int step : {int(kStepL3Clocks), int(kStepL3Wm), int(kStepL3Csid), int(kStepL3Phy), 0}) {
    r.ops.cancelStep = step;
    r.ops.liveLimit = step ? 0 : 4;
    r.ops.liveFrames = r.ops.pixFrames = 0;
    r.ops.liveSequence = r.ops.liveSOF = 0;
    r.ops.steps.clear();
    const StreamResult res = r.run(Sensor::front, pixOptions());
    for (auto &v : r.b.violations) std::printf("  violation (cancel %d): %s\n", step, v.c_str());
    CHECK(res.cleanOff && (res.bufferFreed || (step && step < kStepL3Memory)) && r.b.allocs == r.b.frees && r.b.violations.empty() &&
          !r.b.pixWmEnabled());
    CHECK(step ? r.ops.pixFrames == 0 : (res.ok && r.ops.pixFrames == 4));
    if (!res.cleanOff)
      std::printf("  pix cancel %d: clean=%u freed=%u wmStopped=%u warnings=%u step=%d why=%s\n", step, res.cleanOff, res.bufferFreed,
                  res.wmStopped, res.offWarnings, res.failedStep, res.why ? res.why : "-");
  }
}

// One camera request is one batch of the kernel's RPMh transport (PianoRpmhVote.h; the transport's own test is
// tooling/k27/test-piano-suspend.py): full addresses, every word waited for, its answer the caller's.
static std::vector<piano_rpmh_cmd> gBatch;
static unsigned gBatches;
static int gKernReturn;
extern "C" int piano_rpmh_write_batch(uint32_t state, const piano_rpmh_cmd *cmds, uint32_t count)
{
  ++gBatches;
  CHECK(state == 0);
  gBatch.assign(cmds, cmds + count);
  return gKernReturn;
}
static void testRpmh()
{
  const VrmCmd rail[2] = {{0, 1800}, {4, 1}};
  CHECK(vrmSend(0x40100, rail, 2) == 0 && gBatches == 1 && gBatch.size() == 2);
  CHECK(gBatch[0].addr == 0x40100 && gBatch[0].data == 1800 && gBatch[0].wait && gBatch[1].addr == 0x40104 && gBatch[1].data == 1 &&
        gBatch[1].wait);
  const RpmhCmd arc[2] = {{0x30040, 4}, {0x50044, 0x60000001}};
  CHECK(rpmhSend(arc, 2) == 0 && gBatches == 2 && gBatch[0].addr == 0x30040 && gBatch[1].data == 0x60000001);
  gKernReturn = 49;
  CHECK(rpmhSend(arc, 2) == -60);
  gKernReturn = 6;
  CHECK(rpmhSend(arc, 1) == -16);
  gKernReturn = 0;
  const unsigned sent = gBatches;
  const RpmhCmd none = {0, 1};
  CHECK(vrmSend(0x40100, nullptr, 0) == -22 && vrmSend(0, rail, 1) == -22 && rpmhSend(nullptr, 1) == -22 && rpmhSend(&none, 1) == -22 &&
        gBatches == sent);
}

static void testPlan()
{
  const Plan p = parsePlan("c3rp,c2f,c3r,c3rs,c3f");
  CHECK(!p.error && p.count == 5 && p.level == 3);
  CHECK(!std::strcmp(p.item[0]->name, "c3rp") && p.item[0]->level == 3 && p.item[0]->sensor == 1 && p.item[0]->stop == 312);
  CHECK(p.item[1]->level == 2 && p.item[1]->sensor == 2 && p.item[1]->stop == 0);
  CHECK(parsePlan("c2fx").error == -1);   // answered on the tablet (2026-11-13): the minimal path is gone
  CHECK(p.item[2]->pattern == 1 && p.item[2]->frames == 2 && p.item[3]->pattern == 0 && p.item[3]->frames == 4);
  CHECK(p.item[4]->level == 3 && p.item[4]->sensor == 2);
  const Plan bad = parsePlan("c3r,c3x");
  CHECK(bad.error == -1 && bad.bad == 4 && bad.count == 0);
  CHECK(parsePlan("").error == -3 && parsePlan(nullptr).error == -3 && parsePlan("c3r,").error == -1 && parsePlan(",c3r").error == -1);
  CHECK(parsePlan("c3r,c3r,c3r,c3r,c3r,c3r,c3r,c3r").count == 8 && parsePlan("c3r,c3r,c3r,c3r,c3r,c3r,c3r,c3r,c3r").error == -2);
  CHECK(parsePlan("c2f").level == 2 && parsePlan("c1b").item[0]->stop == 203 && parsePlan("c2r24").item[0]->mclk24 == 1);
  CHECK(parsePlan("c2rg").item[0]->rearBus == 1 && parsePlan("c3r extra").count == 1);
  CHECK(planGoesOn(true, false) && !planGoesOn(false, false) && !planGoesOn(true, true));

  L3Rig r;
  const auto before = l3Snapshot(r.b);
  StreamResult last, first;   // the first level-3 run kept the found words this SMMU refuses; the later ones find its words
  bool haveFirst = false;
  for (unsigned i = 0; i < p.count; ++i) {
    const PlanItem &it = *p.item[i];
    const Sensor w = it.sensor == 2 ? Sensor::front : Sensor::rear;
    if (it.level == 3) {
      StreamOptions o;
      o.frames = it.frames;
      o.pattern = it.pattern != 0;
      o.stopAt = it.stop >= 300 ? it.stop : 0;
      PowerOptions po;
      po.stopAt = it.stop < 300 ? it.stop : 0;
      last = r.run(w, o, po);
      if (!haveFirst) {
        first = last;
        haveFirst = true;
        CHECK(first.release.s2crKept && first.release.cbarKept);
      } else {
        CHECK(!last.release.s2crKept && !last.release.cbarKept && !last.release.error);   // its found words are configurations
      }
      const bool ok = it.stop ? last.failure == StreamFailure::stopped && last.failedStep == -int(it.stop) : last.ok;
      if (!ok) std::printf("  plan %s: failure %s at %d\n", it.name, streamFailureName(last.failure), -last.failedStep);
      CHECK(ok && last.cleanOff && last.bufferFreed && planGoesOn(last.cleanOff, last.pa && !last.bufferFreed));
      CHECK(last.route == Route::window && r.plan.slot == 5 && r.plan.bank == 81);   // the same free group and bank each time
    } else {
      PowerOptions po;
      po.mclk24 = it.mclk24 != 0;
      po.rearCci = !it.rearBus;
      po.stopAt = it.stop;
      const SensorResult res = r.Rig::run(w, po);
      CHECK(res.idOk && res.cleanOff && planGoesOn(res.cleanOff, false));
    }
  }
  for (auto &v : r.b.violations) std::printf("  violation: %s\n", v.c_str());
  CHECK(r.b.violations.empty() && !r.b.mm1On && !r.b.mxcVoted && r.b.allocs == r.b.frees && r.b.smmuFaults == 0);
  CHECK(haveFirst && asFound(before, first, r.plan, r.b));
}

// ------------------------------------------------------------------------------------------------ the frame interrupt
// The streams on the CSIDs' interrupt (CameraIrq.h, Stream::onLoop, Stream::recover), for each line: the full CSIDs of both sensors
// and the lite one with both. The board raises edges only, so a status nobody clears silences the line, as on the hardware.
struct IrqCase {
  const char *name;
  Sensor which;
  bool pix;
  unsigned line;
};
static const IrqCase kIrqCases[] = {
  {"rear csid0", Sensor::rear, true, 0},
  {"front csid1", Sensor::front, true, 1},
  {"rear csid-lite0", Sensor::rear, false, kCsidIrqLite},
  {"front csid-lite0", Sensor::front, false, kCsidIrqLite},
};
static StreamResult irqRun(L3Rig &r, const IrqCase &k, unsigned frames)
{
  r.b.scene[0] = r.b.scene[1] = 20;
  r.ops.expectMissing = true;   // (the tests that lose none say so)
  r.ops.liveLimit = frames;
  StreamOptions o = pixOptions();
  o.pix = k.pix;
  const StreamResult res = r.run(k.which, o);
  for (auto &v : r.b.violations) std::printf("  violation (%s): %s\n", k.name, v.c_str());
  CHECK(r.b.violations.empty() && r.b.pixRearmed == 0 && r.b.smmuFaults == 0 && !r.ops.irq.armed() && r.ops.irqMasked == 7);
  return res;
}
static bool irqClean(const L3Rig &r, const StreamResult &res)
{
  return res.cleanOff && res.bufferFreed && !r.b.wmEnabled() && !r.b.pixWmEnabled() && r.b.allocs == r.b.frees;
}
// Runs `at` once, when the stream has delivered `frame` frames.
static void atFrame(L3Rig &r, unsigned frame, std::function<void()> at)
{
  auto once = [&r, frame, at](const StreamResult &) {
    if (r.ops.liveFrames == frame) at();
  };
  r.ops.liveHook = once;
  r.ops.pixHook = [once](const uint8_t *, const pix::Geometry &, const StreamResult &res) { once(res); };
}

static void testIrqFrames()
{
  for (const IrqCase &k : kIrqCases) {
    L3Rig r;
    const StreamResult res = irqRun(r, k, 40);
    CHECK(res.ok && irqClean(r, res) && r.ops.liveFrames == 40);
    // One buffer-done interrupt a frame, all delivered; nothing lost, late or stalled.
    CHECK(res.irq.done == res.bufDone + res.liveDrained + res.lateFrames && res.stalls == 0 && res.restarts == 0 && res.irqLost == 0);
    CHECK(res.irq.empty == 0 && res.irq.offClock == 0 && res.irq.dropped == 0 && res.errorFrames == 0 && res.badFrames == 0);
    CHECK(r.b.irqEdges[k.line] == res.irq.interrupts);
    for (unsigned n = 0; n < kCsidIrqCount; ++n) CHECK(n == k.line || r.b.irqEdges[n] == 0);
    // The work loop sleeps between frames: a few runs a frame (its lens steps included), where polling took 333.
    CHECK(r.ops.loopRuns <= 4 * res.bufDone);
    CHECK(r.b.now - r.ops.liveSOF < 400000);
    if (r.ops.loopRuns > 4 * res.bufDone) std::printf("  %s: %u loop runs for %u frames\n", k.name, r.ops.loopRuns, res.bufDone);
    CHECK(r.ops.pixMissing == 0);
    if (k.pix) {
      CHECK(res.pixNoSlot == 0 && res.pixUnarmed == 0);
      CHECK(res.sofUs[2] && res.bufUs[2] - res.sofUs[2] == Board::kReadoutUs);   // each stamped when it happened
    }
  }
  // The RAW path's start of frame: its end less the readout (the lite does not report it in time).
  L3Rig r;
  std::vector<std::pair<uint64_t, uint64_t>> at;
  r.ops.liveHook = [&](const StreamResult &) { at.emplace_back(r.ops.liveSOF, r.b.now); };
  CHECK(irqRun(r, kIrqCases[2], 5).ok && at.size() == 5);
  for (auto &[sof, now] : at) CHECK(now - sof >= 23000 && now - sof <= 25000);   // measured on the tablet: 24.3 ms (c3r)
}

// An edge that never arrives: the status stays set, the line high and silent. The stall detector names it, and the restart clears it.
static void testIrqLost()
{
  for (const IrqCase &k : kIrqCases) {
    L3Rig r;
    uint64_t lostAt = 0, resumed = 0;
    atFrame(r, 35, [&] {
      r.b.irqLose = 1;
      lostAt = r.b.now;
    });
    auto first = k.pix ? r.ops.pixHook : nullptr;
    const uint64_t seqBefore = 35;
    std::vector<uint64_t> seqs;
    const auto note = [&](const StreamResult &) {
      if (r.ops.liveFrames == 36) {
        resumed = r.b.now;
        seqs.push_back(r.ops.liveSequence);
      }
    };
    const auto raw = r.ops.liveHook;
    r.ops.liveHook = [&](const StreamResult &res) { raw(res), note(res); };
    if (k.pix) r.ops.pixHook = [&](const uint8_t *p, const pix::Geometry &g, const StreamResult &res) { first(p, g, res), note(res); };
    const StreamResult res = irqRun(r, k, 45);
    CHECK(res.ok && irqClean(r, res) && r.ops.liveFrames == 45);
    CHECK(res.stalls == 1 && res.restarts == 1 && res.irqLost == 1);
    CHECK(lostAt && resumed > lostAt + 200000 && resumed < lostAt + 1500000);
    CHECK(r.ops.logIndex("stream stall sensor=") > 0 && r.ops.logIndex("stream restarted sensor=") > r.ops.logIndex("stream stall sensor="));
    // The gap shows in the numbering: a client sees missing frames, not a frozen sequence.
    CHECK(seqs.size() == 1 && seqs[0] > seqBefore + 6 && r.ops.pixMissing >= 6);
  }
}

// The sensor stops: restarted; one that stops for good fails after two restarts, clean, and the next start works.
static void testIrqStall()
{
  for (const IrqCase &k : kIrqCases) {
    {
      L3Rig r;
      atFrame(r, 10, [&] { r.b.sensorMute = true; });
      r.ops.stepHook = [&](int step) {
        if (step == kStepL3Stop) r.b.sensorMute = false;
      };
      const StreamResult res = irqRun(r, k, 20);
      CHECK(res.ok && irqClean(r, res) && res.stalls == 1 && res.restarts == 1 && res.irqLost == 0 && r.ops.liveFrames == 20);
    }
    L3Rig r;
    atFrame(r, 10, [&] { r.b.sensorMute = true; });
    const StreamResult res = irqRun(r, k, 20);
    CHECK(!res.ok && res.failure == StreamFailure::frameTimeout && res.failedStep == -kStepL3Stream && irqClean(r, res));
    CHECK(res.stalls == 3 && res.restarts == 2 && res.irqLost == 0 && !pixelModeFailed(res, r.ops.liveFrames != 0));
    r.b.sensorMute = false;
    r.ops.liveHook = {};
    r.ops.pixHook = {};
    r.ops.liveFrames = 0;
    r.ops.liveSequence = r.ops.liveSOF = 0;
    CHECK(irqRun(r, k, 3).ok);
    // A guard changed while no frame came is found at the stall, before anything is restarted.
    L3Rig bad;
    auto damage = [&](const StreamResult &result) {
      if (bad.ops.liveFrames != 10) return;
      bad.b.sensorMute = true;
      bad.b.mem.at(result.frameBytes) = 0x19;
    };
    bad.ops.liveHook = damage;
    bad.ops.pixHook = [&](const uint8_t *, const pix::Geometry &, const StreamResult &res) { damage(res); };
    const StreamResult hurt = irqRun(bad, k, 20);
    CHECK(!hurt.ok && hurt.failure == StreamFailure::guard && hurt.restarts == 0 && !hurt.bufferFreed && bad.b.allocs == bad.b.frees + 1);
  }
}

// A line that never delivers: found at the reset, before any sensor streams; one that dies in a stream: the restart finds it.
static void testIrqDead()
{
  for (const IrqCase &k : kIrqCases) {
    L3Rig r;
    r.b.irqDead = true;
    const StreamResult res = irqRun(r, k, 5);
    CHECK(!res.ok && res.failure == StreamFailure::interrupt && res.failedStep == -kStepL3CsidReset && irqClean(r, res));
    CHECK(res.irqLost >= 1 && r.ops.liveFrames == 0 && r.b.framesWritten + r.b.pixFramesWritten == 0);
    L3Rig none;
    none.ops.irqRefuse = true;
    const StreamResult refused = irqRun(none, k, 5);
    CHECK(!refused.ok && refused.failure == StreamFailure::interrupt && irqClean(none, refused) && refused.irq.interrupts == 0);
    L3Rig dies;
    atFrame(dies, 5, [&] { dies.b.irqDead = true; });
    const StreamResult late = irqRun(dies, k, 10);
    CHECK(!late.ok && late.failure == StreamFailure::interrupt && irqClean(dies, late) && late.stalls == 1 && dies.ops.liveFrames == 5);
  }
}

// Interrupts at every moment of the teardown and after it, twenty times on one board: the handler touches a register only while the
// stream holds the block's clocks (the board reports any other access), and nothing is lost for the next start.
static void testIrqTeardown()
{
  for (const IrqCase &k : kIrqCases) {
    L3Rig r;
    r.ops.stepHook = [&](int step) { r.ops.strayIrqs = step >= kStepL3Stop || step < kStepL3Bus; };
    unsigned stray = 0;
    for (unsigned n = 0; n < 20; ++n) {
      r.ops.liveFrames = 0;
      r.ops.liveSequence = r.ops.liveSOF = 0;
      const StreamResult res = irqRun(r, k, 2);
      CHECK(res.ok && irqClean(r, res) && res.stalls == 0 && res.irqLost == 0 && res.irq.empty > 0);
      stray += r.ops.irq.counts().offClock;
    }
    CHECK(stray > 1000);   // arrived with the clocks going or gone, and refused
  }
}

// Path errors. The full CSID's fatal ones: the frame is not delivered, its slot goes back, the stream goes on (the reference returns
// such a buffer as an error and re-arms). Its other ones and the lite's are counted, the frame is delivered.
static void testIrqErrors()
{
  for (const IrqCase &k : kIrqCases) {
    const CsidIrqRegs &q = kCsidIrqs[k.line];
    for (uint32_t bits = q.errors; bits; bits &= bits - 1) {
      const uint32_t bit = bits & (0u - bits);
      const bool fatal = q.fatal & bit;
      L3Rig r;
      r.b.errorAt = 5;
      r.b.errorBits = bit;
      const StreamResult res = irqRun(r, k, 7);
      CHECK(res.ok && irqClean(r, res) && r.ops.liveFrames == 7 && res.stalls == 0);
      CHECK(res.errorFrames == 1 && res.badFrames == unsigned(fatal) && res.rdiErrFirst == bit && res.rdiErrFirstUs);
      CHECK(res.pixErrFirst == (fatal ? bit : 0));
      if (k.pix) CHECK(r.ops.pixMissing == unsigned(fatal) && res.bufDone >= 7 + unsigned(fatal) && res.pixNoSlot == 0);
      if (k.which == Sensor::rear && bits != q.errors) break;   // (the rear's large frames: two bits)
    }
  }
}

// The work loop held up for three seconds: the events queue up, the surplus is counted, and what is left is handled. Not a stall.
static void testIrqLateLoop()
{
  L3Rig r;
  bool held = false;
  r.ops.loopHook = [&] {
    if (held || r.ops.liveFrames != 5) return;
    held = true;
    r.ops.udelay(3000000);
  };
  const StreamResult res = irqRun(r, kIrqCases[1], 20);
  CHECK(held && res.ok && irqClean(r, res) && res.stalls == 0 && res.irq.dropped > 0 && r.ops.pixMissing >= 85 && r.ops.liveFrames == 20);
}

// Every test, in order. camera_host runs them all; `camera_host --part I/N` every N-th from the I-th (0..N-1) and leaves the rest to
// the other parts, `camera_host NAME...` those whose names contain one of the words (at least one test must match).
int main(int argc, char **argv)
{
  struct Test {
    const char *name;
    void (*run)();
  };
#define T(name) {#name, name}
  static const Test tests[] = {
  T(testInvalidWindow), T(testUnsafeDiagnosticStop), T(testRpmh), T(testModeLayouts), T(testStartUnwind), T(testSurvey),
  T(testRearCci), T(testRearGpio), T(testRearMclk24), T(testFront), T(testFrontCamss), T(testFailures), T(testTabletC1),
  T(testAllowlist), T(testCci), T(testCciWaitPastErrors), T(testCciAuxDeadline), T(testTables), T(testFrameStats), T(testL3Allowlist), T(testL3Rear),
  T(testL3Variants), T(testL3Failures), T(testL3Stops), T(testSmmuRules), T(testSmmuOasGate), T(testL3Teardown),
  T(testL3Diagnostics), T(testExposureLoop), T(testAeHighlightBoundary), T(testAeV2Highlights), T(testAeV2Damping),
  T(testAeV2Bounds), T(testAeV2Stream), T(testLiveShutterGrid), T(testLiveHighlightMeter), T(testExposureSwitchReset),
  T(testLiveExposureSteps), T(testFocusSweep), T(testLiveFocus), T(testFocusFailSoft), T(testFocusGuards), T(testIsp),
  T(testNativeRawTargets), T(testNativeRawFence), T(testLiveStream), T(testBoundedLiveStream), T(testCameraSmmuFaultModeReadback), T(testStreamDmaLifetime),
  T(testLiveReleaseTimeout), T(testLiveDmaFence), T(testPixRingGeometry), T(testPixDirectRing), T(testPixRingCopyFallback),
  T(testAntiBanding), T(testLiveControlFailure), T(testMainsReplay), T(testMeterInvalidation), T(testPllStandbyReopen), T(testPixStream), T(testPixFrontCeilingLamp), T(testPixAf), T(testPixCaf), T(testPixFocusLampNoDip), T(testPixNotApplied), T(testPixFallback), T(testFaststart), T(testPlan), T(testIrqFrames),
    T(testIrqLost), T(testIrqStall), T(testIrqDead), T(testIrqTeardown), T(testIrqErrors), T(testIrqLateLoop),
  };
#undef T
  constexpr unsigned count = sizeof tests / sizeof tests[0];
  unsigned part = 0, parts = 1, ran = 0;
  const bool split = argc == 3 && !std::strcmp(argv[1], "--part");
  if (split && (std::sscanf(argv[2], "%u/%u", &part, &parts) != 2 || !parts || part >= parts)) {
    std::fprintf(stderr, "usage: camera_host [--part I/N | NAME...]\n");
    return 2;
  }
  for (unsigned i = 0; i < count; ++i) {
    bool wanted = split ? i % parts == part : argc < 2;
    for (int a = 1; !split && a < argc; ++a) wanted = wanted || std::strstr(tests[i].name, argv[a]);
    if (!wanted) continue;
    const int before = failures;
    tests[i].run();
    ++ran;
    if (failures != before) std::printf("  %s: %d check(s) failed\n", tests[i].name, failures - before);
  }
  if (failures || !ran) {
    std::printf("camera_host: %u of %u tests, %d check(s) FAILED\n", ran, count, failures);
    return 1;
  }
  std::printf("camera_host: %u of %u tests, all checks passed\n", ran, count);
  return 0;
}
