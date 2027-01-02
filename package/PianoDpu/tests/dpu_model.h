// SPDX-License-Identifier: GPL-2.0-or-later
// A timed register model of piano's panel path for the B1c/B1d/B1e host tests (dpu_refresh_host.cpp, dpu_pcc_host.cpp,
// dpu_panel_host.cpp): the Io of DpuSlices.h over simulated time. What it models, from the facts in DpuHw.h / DpuSlices.h:
//   - INTF1/INTF2 timing engines: frame length and line time at a fixed pixel clock, frame and line counters, INTF_STATUS;
//     INTF1 gates INTF2 while bonded. A handed-off slave latches EN = 0 at its own frame end.
//     VSYNC_PERIOD_F0 is a shadow taken at a CTL INTF flush;
//   - the CTL: FLUSH bits latch at INTF1's frame start. A stopped CTL consumes a route change after SW_RESET and START.
//   - the DSPPs' PCC words: shadows taken at a CTL DSPP flush (CTL_DSPP_n_FLUSH bit 4);
//   - the pipes' UCSC words: shadows taken at a CTL flush with the pipe's bit;
//   - each DSI controller's video TOTAL with its timing shadow (DB mode + 0x1e8, flush + 0x1e4), latched at
//     its INTF's frame start; a frame whose DSI and INTF totals differ, or a TOTAL that changes inside a frame, is a glitch and sets
//     the INTF's underrun bit in DPU TOP0 (cleared by INTR_CLEAR);
//   - each DSI controller's command DMA from its FIFO: TRIG_DMA sends the FIFO's packet in the next vertical blanking (or at once when
//     the engine is stopped), sets INTR_CTRL bit 0; the panel halves follow the DCS commands they receive;
//   - the store guard: a store DpuSlices.h does not allow is refused and recorded;
//   - the MDP core clock: the RCG and PLL0 words the boot stages leave, and the Taycan ELU rate-change hardware (latch input,
//     acknowledgement, lock detector) per DpuMdpClock.h; the MMCX level the transaction reads before it (read only: the model counts reads and sees no write).
// Fault injection: a DMA that never finishes, an engine that does not stop or start, a flush that never latches, counters off,
// a PLL latch that is never acknowledged or a release that never locks.
#pragma once
#include "DpuSlices.h"
#include "DpuMdpClock.h"
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

namespace model {
using namespace pianodpu;
using namespace pianodpu::slices;

constexpr uint32_t kHtotal = 576;

struct Store {
  uint64_t ns, pa;
  uint32_t v;
  uint32_t frame, line;   // INTF1's at the store
};
struct Dcs {
  uint64_t ns;
  unsigned link;
  uint8_t command;
  bool lowPower;
  uint8_t parameter;
};
struct LongPacket {
  uint64_t ns;
  unsigned link;
  std::vector<uint8_t> bytes;   // the payload: a DCS long write's command + parameters, or the PPS's 128 bytes
};

struct Dpu {
  // ---- configuration (set before use)
  bool blockDma = true;                 // TRIG_CTRL bit 12 as the boot stages left it
  bool dmaHang[2] = {false, false};     // a link's command DMA never finishes
  bool retainBusyVideo[2] = {};         // losing the INTF input can strand the host video FSM
  int dmaBudget[2] = {-1, -1};          // >= 0: this many more transfers finish, then the link hangs
  bool engineStuck[2] = {false, false}; // EN = 0 does not stop INTF1 / INTF2
  bool engineDead[2] = {false, false};  // EN = 1 does not start it
  bool flushStuck = false;              // CTL_FLUSH never latches
  uint32_t flushHeld = 0;               // CTL_FLUSH bits that never clear
  unsigned timingFlushDelay = 0;       // skip this many master edges before the timing CTL latch
  unsigned dsiTimingDelay[2] = {};     // skip this many local edges before each DSI timing latch
  bool modeWrites = false;              // M3's extra INTF timing registers are writable
  uint64_t dropStore = 0;               // an accepted store whose hardware read-back does not change
  uint32_t dropValue = 0;
  unsigned dropCount = 0;
  unsigned underrunAfterDma = 0;       // inject one underrun after this many bonded commands
  uint32_t minFetchLineNs = 0;          // inject recurring SSPP starvation below this line-time budget
  bool bandwidthVoteFails = false;
  uint32_t votedMinFetchLineNs = 0;    // model's service limit after a successful vote
  bool handleUnderrunIrq = false;
  uint32_t irqUnderruns = 0;
  bool resetPccOnTimingChange = false;   // the DSPPs' PCC and the pipes' UCSC lose their words
  uint32_t oversleepUs = 0;             // every blocking sleep ends this much late (IOSleep's own latency)
  uint64_t porchHiddenUntil = 0;        // until then no read of INTF1's line counter falls in the front porch (every window missed)
  unsigned lateDmas = 0;               // delay this many DMA completions past a short front porch
  unsigned ackErrors = 0;              // DSI1 reports an error for this many transfers
  bool countEnableIgnored[2] = {false, false};   // COUNT_EN writes do not change the readback or live counters
  bool ctlResetStuck = false;
  // The M5 dark wake (private M5-WAKE.md): a CTL_SW_RESET drops the latched pixel path (the mixers' blend stages, the pipes, DSC);
  // only a flush with CTL_FLUSH_MASK_CTL, the active LMs' and pipes' bits and DSC (with CTL_DSC_FLUSH) latches it again. Until then
  // both mixers send their black background: lit() is false although timing, DSI and the panel run.
  bool resetClearsPixels = true;
  bool pixelsAtFrame = false;           // the non-INTF bits latch only at a frame start (not at a stopped CTL's START)
  bool pixelBitsStuck = false;          // the non-INTF bits never latch
  bool readHang = false;                // a DCS read (BTA) never finishes
  unsigned hangLongAt[2] = {0, 0};      // hang this link's DMA on its Nth long packet (0: never; the wake replay's fault injection)
  unsigned longsSeen[2] = {0, 0};
  // PLL0 faults (DpuMdpClock.h): counted down by the latch input write and the release write respectively.
  unsigned pllAckFailures = 0;          // this many latch inputs are never acknowledged
  unsigned pllLockFailures = 0;         // this many latch releases leave the PLL unlocked (the lock wait then times out)
  // ---- state
  uint64_t ns = 0;
  std::map<uint64_t, uint32_t> regs;
  std::vector<Store> stores;
  std::vector<uint64_t> refused;
  std::vector<Dcs> dcs;
  std::vector<LongPacket> longWrites, ppsPackets;   // DCS long writes (0x39) and PPS packets (0x0A) the panel took
  std::vector<size_t> bandwidthVotes; // store log position when the request completed
  // The live MMCX level the transaction reads before the 575 MHz step: the vlvl the rail stands at (boot: NOM_L1, 0x140), or a read
  // error. PianoDpu writes nothing on the rail, so there is nothing to count but the reads and where in the store log they happened.
  uint32_t mmcxVlvl = 0x140;
  bool mmcxReadFails = false;
  std::vector<size_t> mmcxReads;                         // store log position of each MMCX read
  std::vector<mdpclock::Step> clockSteps;                // the MDP clock steps, as mdpclock::step answered them
  unsigned glitches = 0, midFrameTotal = 0, commandsInFrame = 0, desync = 0, irqDepth = 0;
  struct Intf {
    bool on = true, stopPending = false, counting = true;
    uint64_t start = 0;
    uint32_t frames = 1000, period = 2310 * kHtotal, shadow = 2310 * kHtotal, cur = 2310 * kHtotal;
    uint32_t htotal = kHtotal;
    uint32_t fetch = 0;
    uint64_t underrunAt = UINT64_MAX;
  } intf[3];
  struct Dsi {
    uint32_t total = 2309u << 16 | 575, shadow = 2309u << 16 | 575;
    bool db = false, armed = false;
    std::vector<uint32_t> fifo;
    bool dmaPending = false;
    bool videoStuck = false;
    uint64_t dmaAt = 0;
    uint32_t intr = 0x00000002;   // the DMA done enable bit on, status clear
  } dsi[2];
  uint32_t ctlFlush = 0, ctlIntfFlush = 0, dsppFlush[4] = {0, 0, 0, 0}, ctlDscFlush = 0;
  bool pixelsLatched = true;
  unsigned maxReturn = 0, reads = 0;
  uint32_t latchedMaster = kDsiIntfMaster;
  uint64_t ctlResetDoneNs = 0;
  uint32_t pccShadow[4][13] = {}, pccActive[4][13] = {};
  uint32_t ucscActive[kPipeCount][kUcscWords] = {};
  uint32_t topStatus = 0;
  struct Half {
    bool displayOn = true, sleeping = false;
    uint8_t page = 0x10, b2 = 0x91, b3 = 0x40;
    bool unlocked = true;
  } half[2];
  uint64_t startNs[3] = {0, 0, 0};

  Dpu()
  {
    regs[kGcc + kGccDispAhb] = 1;
    regs[kDispCc + kCcMdssGdsc] = 0x80000000u;
    regs[kDispCc + kCcAhb] = 1;
    regs[kDispCc + kCcMdp] = 1;
    regs[ctlReg(0, kCtlTop)] = 0xf0000000u;
    regs[ctlReg(0, kCtlIntfActive)] = 0x6;
    regs[ctlReg(0, kCtlIntfMaster)] = 0x2;
    regs[ctlReg(0, kCtlLayerActive)] = 0x3;
    regs[ctlReg(0, kCtlPipeActive)] = 0x30000;    // VIG0 + VIG1 (fetch_tbl bits 16/17), as m5ab1's snapshot
    regs[ctlReg(0, kCtlFetchActive)] = 0x30000;
    regs[ctlReg(0, kCtlDscActive)] = 0x3;
    for (unsigned i = 1; i <= 2; ++i) {
      regs[intfReg(i, kIntfEn)] = 1;
      regs[intfReg(i, kIntfHsyncCtl)] = kHtotal << 16 | 16;
      regs[intfReg(i, kIntfCountEn)] = 3;
      regs[intfReg(i, kIntfConfig2)] = 0x1011;
    }
    for (unsigned l = 0; l < 2; ++l) {
      regs[dsiReg(l, kDsiCtrl)] = 0x1f3;
      regs[dsiReg(l, kDsiCmdDmaCtrl)] = kDmaLowPowerFact | 0x10000000u;
      regs[dsiReg(l, kDsiDmaCtrl1)] = 0x2;
      regs[dsiReg(l, kDsiDmaLength)] = 0;
      regs[dsiReg(l, kDsiClkCtrl)] = 0x33fu;
    }
    // What the fixed-120 qualification console read: the MDP RCG CMD 0, CFG 0x00100105 (source 1 = PLL0, HID 5 = divide by 3),
    // and PLL0 locked and running at 1596 MHz (L 0x53, ALPHA 0x2000) — the inherited 532 MHz core (DpuMdpClock.h).
    regs[kDispCc + kCcMdpRcg] = 0;
    regs[kDispCc + kCcMdpRcg + 4] = 0x00100105u;
    regs[mdpclock::kMode] = 0x80000001u;
    regs[mdpclock::kMode + 4] = 1;      // OPMODE: the PLL is on
    regs[mdpclock::kMode + 8] = 0;      // STATUS
    regs[mdpclock::kL] = mdpclock::kInherited.l;
    regs[mdpclock::kAlpha] = mdpclock::kInherited.alpha;
  }
  static constexpr uint32_t kDmaLowPowerFact = 1u << 26;

  // ---- time
  uint64_t frameNs(unsigned i) const { return uint64_t(intf[i].cur) * kLineNs / kHtotal; }
  uint32_t vtotal(unsigned i) const { return intf[i].cur / intf[i].htotal; }
  uint32_t line(unsigned i) const
  {
    return intf[i].on ? uint32_t((ns - intf[i].start) * kHtotal / (intf[i].htotal * kLineNs)) : 0;
  }
  uint32_t pixelBits() const
  {
    const uint32_t lms = regs.count(ctlReg(0, kCtlLayerActive)) ? regs.at(ctlReg(0, kCtlLayerActive)) & 0xffu : 0;
    uint32_t m = lms ? kFlushCtlMask : 0;
    for (unsigned lm = 0; lm < 8; ++lm)
      if ((lms >> lm) & 1u) m |= 1u << kLmFlushBit[lm];
    const auto pipes = regs.find(ctlReg(0, kCtlPipeActive));
    if (pipes != regs.end()) m |= flipFlushMask(pipeBits(pipes->second));
    const auto dsc = regs.find(ctlReg(0, kCtlDscActive));
    if (dsc != regs.end() && dsc->second) m |= kFlushDsc;
    return m;
  }
  bool lit() const
  {
    return pixelsLatched && intf[1].on && intf[2].on && half[0].displayOn && half[1].displayOn && !half[0].sleeping && !half[1].sleeping;
  }
  void loseUcsc()
  {
    for (unsigned p = 0; p < kPipeCount; ++p)
      for (unsigned k = 0; k < kUcscWords; ++k) regs[ucscReg(p, k)] = ucscActive[p][k] = 0;
  }
  // The panel's base pair shows these UCSC words, and the cursor's pipe holds them for the flush that shows it.
  bool tinted(const uint32_t (&want)[kUcscWords]) const
  {
    for (unsigned k = 0; k < kUcscWords; ++k) {
      const auto cursor = regs.find(ucscReg(kUcscPipes[2], k));
      if (ucscActive[0][k] != want[k] || ucscActive[1][k] != want[k] || (cursor == regs.end() ? 0 : cursor->second) != want[k]) return false;
    }
    return true;
  }
  void latchCtl(bool atStart = false)
  {
    if (!ctlFlush || flushStuck) return;
    const uint32_t others = ctlFlush & ~kFlushIntf;
    if (others && (pixelBitsStuck || (atStart && pixelsAtFrame))) {   // INTF's bit alone this time
      const uint32_t keep = others, keepDsc = ctlDscFlush;
      ctlFlush &= kFlushIntf;
      if (ctlFlush) latchCtl(atStart);
      ctlFlush = keep;
      ctlDscFlush = keepDsc;
      return;
    }
    const uint32_t need = pixelBits();
    const auto dsc = regs.find(ctlReg(0, kCtlDscActive));
    const uint32_t dscActive = dsc == regs.end() ? 0 : dsc->second & 0xffu;
    if (need && (ctlFlush & need) == need && (!(need & kFlushDsc) || ctlDscFlush == dscActive)) pixelsLatched = true;
    ctlDscFlush = 0;
    if ((ctlFlush & kFlushIntf) && timingFlushDelay) {
      --timingFlushDelay;
      return;
    }
    bool timingChanged = false;
    if (ctlFlush & kFlushIntf)
      for (unsigned i = 1; i <= 2; ++i)
        if ((ctlIntfFlush >> i) & 1u) {
          timingChanged |= intf[i].period != intf[i].shadow || intf[i].htotal != (regs[intfReg(i, kIntfHsyncCtl)] >> 16);
          intf[i].period = intf[i].shadow;
          intf[i].htotal = regs[intfReg(i, kIntfHsyncCtl)] >> 16;
          intf[i].fetch = regs[intfReg(i, kIntfProgFetch)];
          // The hosts take a mode's words on the line of the front porch the fetch starts on, or an engine runs a frame without them.
          if (timingChanged && modeWrites &&
              ((regs[intfReg(i, kIntfConfig2)] & kIntfDynamicRefresh) != kIntfDynamicRefresh ||
               regs[intfReg(i, kIntfProgDrStart)] != (intf[i].fetch - 1) / intf[i].htotal))
            ++glitches;
        }
    if (timingChanged && resetPccOnTimingChange) {
      for (unsigned d = 0; d < 2; ++d)
        for (unsigned k = 0; k < 13; ++k) pccActive[d][k] = pccShadow[d][k] = 0;
      loseUcsc();
    }
    if (ctlFlush & kFlushDspp)
      for (unsigned d = 0; d < 4; ++d)
        if (dsppFlush[d] & kDsppFlushPcc)
          for (unsigned k = 0; k < 13; ++k) pccActive[d][k] = pccShadow[d][k];
    for (unsigned p = 0; p < kPipeCount; ++p)
      if ((ctlFlush >> kPipes[p].flushBit) & 1u)
        for (unsigned k = 0; k < kUcscWords; ++k) ucscActive[p][k] = regs[ucscReg(p, k)];
    ctlFlush &= flushHeld;
    ctlIntfFlush = 0;
    for (unsigned &f : dsppFlush) f = 0;
  }
  void checkFrame(unsigned i)
  {
    const Dsi &d = dsi[i - 1];
    const auto &f = intf[i];
    const bool fetchOn = (regs[intfReg(i, kIntfConfig)] & kIntfConfigProgFetch) != 0;
    const bool fetchInBlank = f.fetch > kVActiveEnd * f.htotal && f.fetch <= f.cur;
    if ((d.total >> 16) + 1 != vtotal(i) || (d.total & 0xffffu) + 1 != f.htotal || (fetchOn && !fetchInBlank)) {
      ++glitches;
      topStatus |= 1u << kIntrIntfUnderrun[i];
    }
  }
  void advanceTo(uint64_t t)
  {
    for (;;) {
      uint64_t next = UINT64_MAX;
      for (unsigned i = 1; i <= 2; ++i)
        if (intf[i].on && intf[i].start + frameNs(i) < next) next = intf[i].start + frameNs(i);
      for (unsigned i = 1; i <= 2; ++i)
        if (intf[i].underrunAt < next) next = intf[i].underrunAt;
      for (unsigned l = 0; l < 2; ++l)
        if (dsi[l].dmaPending && dsi[l].dmaAt < next) next = dsi[l].dmaAt;
      if (next > t) break;
      ns = next;
      for (unsigned i = 1; i <= 2; ++i) {
        if (intf[i].underrunAt != next) continue;
        intf[i].underrunAt = UINT64_MAX;
        const uint32_t bit = 1u << kIntrIntfUnderrun[i];
        if (handleUnderrunIrq) irqUnderruns |= bit;
        else topStatus |= bit;
      }
      for (unsigned l = 0; l < 2; ++l)
        if (dsi[l].dmaPending && dsi[l].dmaAt == next) finishDma(l);
      bool started[3] = {false, false, false};
      for (unsigned i = 1; i <= 2; ++i) {
        if (!intf[i].on || intf[i].start + frameNs(i) != next) continue;
        if (intf[i].stopPending) {
          intf[i].on = false;
          dsi[i - 1].videoStuck |= retainBusyVideo[i - 1];
          intf[i].stopPending = false;
          if (i == 1 && latchedMaster == kDsiIntfMaster) {
            intf[2].on = false;
            dsi[1].videoStuck |= retainBusyVideo[1];
            intf[2].stopPending = false;
          }
          continue;
        }
        if (intf[i].counting) ++intf[i].frames;
        intf[i].start = next;
        started[i] = true;
      }
      if (started[1]) latchCtl();
      for (unsigned i = 1; i <= 2; ++i) {
        if (!started[i]) continue;
        intf[i].cur = intf[i].period;
        Dsi &d = dsi[i - 1];
        if (d.armed && dsiTimingDelay[i - 1]) {
          --dsiTimingDelay[i - 1];
        } else if (d.armed) {
          d.total = d.shadow;
          d.armed = false;
        }
        checkFrame(i);
        const uint64_t lineNs = uint64_t(intf[i].htotal) * kLineNs / kHtotal;
        if (lineNs < minFetchLineNs)
          intf[i].underrunAt = next + (kVActiveEnd - 1) * lineNs;
      }
    }
    ns = t;
  }
  void tick(uint64_t dns) { advanceTo(ns + dns); }

  bool voteModeBandwidth(const Mode &)
  {
    bandwidthVotes.push_back(stores.size());
    if (bandwidthVoteFails) return false;
    if (votedMinFetchLineNs) minFetchLineNs = votedMinFetchLineNs;
    return true;
  }

  // ---- the MDP core clock and the rail around it (DpuModeSwitch.h's hooks, on DpuMdpClock.h; the rail is only read)
  bool mmcxAtNomL1()
  {
    mmcxReads.push_back(stores.size());
    return !mmcxReadFails && mmcxVlvl >= 0x140;
  }

  // The Hal of DpuMdpClock.h on this model: the PLL stores already carry their own guard and hardware above.
  struct MdpHal {
    Dpu &io;
    uint32_t rd(uint64_t pa) { return io.rd(pa); }
    bool wr(uint64_t pa, uint32_t v) { return io.wr(pa, v); }
    void delayUs(uint32_t us) { io.delayUs(us); }
    uint64_t nowUs() { return io.nowUs(); }
  };
  mdpclock::Step stepMdpClock(uint64_t mdpHz)
  {
    MdpHal hal{*this};
    clockSteps.push_back(mdpclock::step(hal, mdpHz));
    return clockSteps.back();
  }

  // ---- the DSI command DMA
  void finishDma(unsigned l)
  {
    Dsi &d = dsi[l];
    d.dmaPending = false;
    // A long packet (0x39 DCS long write, 0x0A the DSC PPS): the header word's word count (little-endian bits 15:0,
    // msm dsi_cmd_dma_add / the boot loader's descriptor), then the payload little-endian. DMA_LENGTH is the FIFO
    // fetch amount (word-padded); the wire payload is the count the header carries. The panel halves follow the
    // page/rate writes like the short ones; the PPS is recorded.
    if (d.fifo.size()) {
      const uint8_t type = uint8_t((d.fifo[0] >> 16) & 0x3fu);
      if (type == 0x39 || type == 0x0a) {
        const unsigned payloadBytes = d.fifo[0] & 0xffffu;
        const unsigned words = 1 + (payloadBytes + 3) / 4;
        LongPacket p{ns, l, {}};
        for (unsigned index = 1; index < words && index < d.fifo.size() && p.bytes.size() < payloadBytes; ++index)
          for (unsigned shift = 0; shift < 32 && p.bytes.size() < payloadBytes; shift += 8)
            p.bytes.push_back(uint8_t(d.fifo[index] >> shift));
        Half &h = half[l];
        const bool lp = (regs[dsiReg(l, kDsiCmdDmaCtrl)] & kDmaLowPowerFact) != 0;
        if (type == 0x39) {
          longWrites.push_back(p);
          dcs.push_back({ns, l, p.bytes.empty() ? uint8_t(0) : p.bytes[0], lp, p.bytes.size() > 1 ? p.bytes[1] : uint8_t(0)});
          for (unsigned i = 0; i + 1 < p.bytes.size(); i += 2) {   // the page/rate writes are single-parameter
            const uint8_t command = p.bytes[i], parameter = p.bytes[i + 1];
            if (command == 0xff) { h.page = parameter; h.unlocked = false; }
            if (command == 0xfb && parameter == 1) h.unlocked = true;
            if (h.page == 0x10 && h.unlocked && command == 0xb2) h.b2 = parameter;
            if (h.page == 0x10 && h.unlocked && command == 0xb3) h.b3 = parameter;
          }
        } else {
          ppsPackets.push_back(p);
        }
      }
    }
    const unsigned words = regs[dsiReg(l, kDsiDmaLength)] / 4;
    for (unsigned index = 0; index < words && index < d.fifo.size(); ++index) {
      const uint32_t w = d.fifo[index];
      const uint8_t type = uint8_t((w >> 16) & 0x3fu), command = uint8_t(w & 0xffu);
      const uint8_t parameter = uint8_t(w >> 8);
      Half &h = half[l];
      const bool lp = (regs[dsiReg(l, kDsiCmdDmaCtrl)] & kDmaLowPowerFact) != 0;
      if (type == 0x05) {
        dcs.push_back({ns, l, command, lp, 0});
        if (command == 0x28) h.displayOn = false;
        if (command == 0x29) h.displayOn = true;
        if (command == 0x10) h.sleeping = true;
        if (command == 0x11) h.sleeping = false;
      }
      if (type == 0x37) maxReturn = (w & 0xffffu);
      if (type == 0x06 && (w & (1u << 29)) && command == 0x0a && maxReturn) {   // DCS get_power_mode, answered on this link
        ++reads;
        const uint8_t mode = uint8_t(0x08u | (h.sleeping ? 0u : 0x90u) | (h.displayOn ? 0x04u : 0u));
        regs[dsiReg(l, kDsiRdbkData0)] = 0x21u << 24 | uint32_t(mode) << 16 | 0x1cu;
      }
      if (type == 0x15) {
        dcs.push_back({ns, l, command, lp, parameter});
        if (command == 0xff) { h.page = parameter; h.unlocked = false; }
        if (command == 0xfb && parameter == 1) h.unlocked = true;
        if (h.page == 0x10 && h.unlocked && command == 0xb2) h.b2 = parameter;
        if (h.page == 0x10 && h.unlocked && command == 0xb3) h.b3 = parameter;
      }
      if (w & (1u << 31)) break;
    }
    if (l == 1 && underrunAfterDma && --underrunAfterDma == 0) {
      if (handleUnderrunIrq) irqUnderruns |= kUnderrunBits;
      else topStatus |= kUnderrunBits;
    }
    d.fifo.clear();
    d.intr |= 1u;
    if (l == 1 && ackErrors) {
      regs[dsiReg(l, kDsiAckErr)] |= 1u << --ackErrors;
    }
  }
  void trigger(unsigned l)
  {
    Dsi &d = dsi[l];
    const uint32_t ctrl = regs[dsiReg(l, kDsiCtrl)], tpg = regs[dsiReg(l, kDsiTpgCtrl)], dma = regs[dsiReg(l, kDsiCmdDmaCtrl)];
    if (!(ctrl & 1u) || !(ctrl & 4u) || tpg != 0x30006u || !(dma & (1u << 28)) || !regs[dsiReg(l, kDsiDmaLength)] || d.fifo.empty() ||
        d.fifo.size() % 2)   // the FIFO is 64 bits wide: an odd word count is not a whole transfer
      return;   // not a FIFO transfer the engine takes: nothing happens
    const uint8_t firstType = uint8_t((d.fifo[0] >> 16) & 0x3fu);
    if ((firstType == 0x39 || firstType == 0x0a) && hangLongAt[l] && ++longsSeen[l] >= hangLongAt[l]) {
      d.dmaPending = true;   // the fault injection: this long packet never finishes
      d.dmaAt = UINT64_MAX;
      return;
    }
    if (dmaBudget[l] == 0) dmaHang[l] = true;
    if (readHang && (d.fifo[0] & (1u << 29))) {   // the BTA never comes back
      d.dmaPending = true;
      d.dmaAt = UINT64_MAX;
      return;
    }
    if (dmaBudget[l] > 0) --dmaBudget[l];
    if (dmaHang[l] || d.videoStuck) {   // the engine took it and cannot finish without a reset
      d.dmaPending = true;
      d.dmaAt = UINT64_MAX;
      return;
    }
    const unsigned i = l + 1;
    const uint64_t duration = lateDmas ? 300000 : 20000;
    if (lateDmas) --lateDmas;
    d.dmaPending = true;
    if (!intf[i].on) {
      d.dmaAt = ns + duration;
      return;
    }
    const uint32_t ln = line(i);
    if (blockDma) {
      d.dmaAt = ln >= kVActiveEnd ? ns + duration
                                 : intf[i].start + uint64_t(kVActiveEnd + 1) * intf[i].htotal * kLineNs / kHtotal;
    } else {
      if (ln < kVActiveEnd) ++commandsInFrame;   // a command inside the active frame: the picture tears
      d.dmaAt = ns + duration;
    }
  }

  // ---- the Io
  uint32_t rd(uint64_t pa)
  {
    tick(150);
    for (unsigned i = 1; i <= 2; ++i) {
      if (pa == intfReg(i, kIntfStatus)) return intf[i].on ? 1u : 0u;
      if (pa == intfReg(i, kIntfFrameCount)) return intf[i].frames;
      if (pa == intfReg(i, kIntfLineCount)) {
        if (i == 1 && ns < porchHiddenUntil && line(i) >= kVActiveEnd) return kVActiveEnd - 1;
        return intf[i].counting ? line(i) : 0;
      }
      if (pa == intfReg(i, kIntfVsyncPeriod)) return intf[i].shadow;
      if (pa == intfReg(i, kIntfEn)) return regs[pa];
    }
    if (pa == ctlReg(0, kCtlFlush)) return ctlFlush;
    if (pa == ctlReg(0, kCtlIntfFlush)) return ctlIntfFlush;
    if (pa == ctlReg(0, kCtlDscFlush)) return ctlDscFlush;
    if (pa == ctlReg(0, kCtlSwReset)) return ns < ctlResetDoneNs ? 1 : 0;
    for (unsigned d = 0; d < 4; ++d) {
      if (pa == ctlReg(0, kCtlDspp0Flush + 4 * d)) return dsppFlush[d];
      if (pa >= pccReg(d, 0) && pa <= pccReg(d, 0x30)) return pccShadow[d][(pa - pccReg(d, 0)) / 4];
    }
    if (pa == kMdp + kTopIntrStatus) return topStatus;
    for (unsigned l = 0; l < 2; ++l) {
      if (pa == dsiReg(l, kDsiTotal)) return dsi[l].db ? dsi[l].shadow : dsi[l].total;
      if (pa == dsiReg(l, kDsiIntrCtrl)) return dsi[l].intr;
      if (pa == dsiReg(l, kDsiStatus0)) {
        const bool video = (regs[dsiReg(l, kDsiCtrl)] & 2u) && intf[l + 1].on;
        return (dsi[l].dmaPending ? 2u : 0u) | (video || dsi[l].videoStuck ? 8u : 0u);
      }
      if (pa == dsiReg(l, kDsiTrigCtrl)) return 4u | (blockDma ? 1u << 12 : 0u);
      if (pa == dsiReg(l, kDsiTimingDb)) return dsi[l].db ? 1u : 0u;
    }
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  bool wr(uint64_t pa, uint32_t v, int panelCtl = -1)
  {
    tick(150);
    // PLL0 is not a register of the slices: its stores are gated by the step's own list (mdpclock::storeAllowed, as the kernel's
    // MdpClockHal does) and drive the ELU hardware — a rate input write drops the lock detector, a latch input write is
    // acknowledged, a latch release locks unless a fault is injected.
    if (pa == mdpclock::kL || pa == mdpclock::kAlpha || pa == mdpclock::kMode) {
      if (!mdpclock::storeAllowed(pa, v, regs[mdpclock::kMode], regs[mdpclock::kL])) {
        refused.push_back(pa);
        return false;
      }
      stores.push_back({ns, pa, v, intf[1].frames, line(1)});
      if (dropCount && pa == dropStore && v == dropValue) {
        --dropCount;
        return true;   // accepted, hardware read-back unchanged
      }
      const uint32_t previous = regs[pa];
      regs[pa] = v;
      if (pa != mdpclock::kMode) {
        regs[mdpclock::kMode] &= ~mdpclock::kLockDet;   // the rate input moved: the lock detector drops
      } else if (v & mdpclock::kLatchInput) {
        if (pllAckFailures) --pllAckFailures;
        else regs[pa] |= mdpclock::kAckLatch;           // the PLL acknowledges the latch
      } else if (!(previous & mdpclock::kAckLatch)) {
        // a latch input cleared without an acknowledgement: no release, so no lock
      } else if (pllLockFailures) {
        --pllLockFailures;                              // this release does not lock
      } else {
        regs[pa] |= mdpclock::kLockDet;                 // the PLL locks at the new rate
      }
      return true;
    }
    if (!storeAllowed(pa, v, modeWrites, panelCtl)) {
      refused.push_back(pa);
      return false;
    }
    stores.push_back({ns, pa, v, intf[1].frames, line(1)});
    if (dropCount && pa == dropStore && v == dropValue) {
      --dropCount;
      return true;
    }
    for (unsigned i = 1; i <= 2; ++i) {
      if (pa == intfReg(i, kIntfVsyncPeriod)) {
        intf[i].shadow = v;
        return true;
      }
      if (pa == intfReg(i, kIntfCountEn)) {
        if (!countEnableIgnored[i - 1]) {
          regs[pa] = v;
          intf[i].counting = (v & 3u) == 3u;
        }
        return true;
      }
      if (pa == intfReg(i, kIntfEn)) {
        regs[pa] = v;
        const bool gatedSlave = i == 2 && latchedMaster == kDsiIntfMaster;
        if (!v && intf[i].on && !engineStuck[i - 1] && !gatedSlave) intf[i].stopPending = true;
        if (v && !intf[i].on && !engineDead[i - 1]) {
          intf[i].on = true;
          intf[i].stopPending = false;
          intf[i].start = ns;
          startNs[i] = ns;
          const unsigned other = 3 - i;
          if (intf[other].on) {   // started beside a running engine: in phase with its frame start, or the halves tear
            const uint64_t phase = (ns - intf[other].start) % frameNs(other);
            if (phase > 4 * kLineNs && phase + 4 * kLineNs < frameNs(other)) ++desync;
            if (i == 2 && ns - intf[1].start < 4 * kLineNs) {   // the pair started together: one frame start, one latch
              latchCtl();
              for (unsigned k = 1; k <= 2; ++k) intf[k].cur = intf[k].period;
              intf[2].start = intf[1].start;
            }
          }
        }
        if (v) intf[i].stopPending = false;
        return true;
      }
    }
    if (pa == ctlReg(0, kCtlSwReset)) {
      if (intf[1].on || intf[2].on || ctlFlush) ++glitches;
      if (resetClearsPixels) pixelsLatched = false;
      ctlResetDoneNs = ctlResetStuck ? UINT64_MAX : ns + 30000;
      return true;
    }
    if (pa == ctlReg(0, kCtlStart)) {
      if (!ctlResetDoneNs || ns < ctlResetDoneNs || !ctlFlush || flushStuck) return true;
      ctlResetDoneNs = 0;
      const uint32_t active = regs[ctlReg(0, kCtlIntfActive)];
      latchedMaster = regs[ctlReg(0, kCtlIntfMaster)];
      latchCtl(true);
      if (active == kDsiIntfSlave && !latchedMaster && regs[intfReg(2, kIntfEn)]) {
        intf[2].on = true;
        intf[2].start = ns;
      }
      return true;
    }
    if (pa == ctlReg(0, kCtlFlush)) {
      ctlFlush |= v;
      return true;
    }
    if (pa == ctlReg(0, kCtlIntfFlush)) {
      ctlIntfFlush = v;
      return true;
    }
    if (pa == ctlReg(0, kCtlDscFlush)) {
      ctlDscFlush = v;
      return true;
    }
    for (unsigned d = 0; d < 4; ++d) {
      if (pa == ctlReg(0, kCtlDspp0Flush + 4 * d)) {
        dsppFlush[d] = v;
        return true;
      }
      if (pa >= pccReg(d, 0) && pa <= pccReg(d, 0x30)) {
        pccShadow[d][(pa - pccReg(d, 0)) / 4] = v;
        return true;
      }
    }
    if (pa == kMdp + kTopIntrClear) {
      topStatus &= ~v;
      return true;
    }
    for (unsigned l = 0; l < 2; ++l) {
      Dsi &d = dsi[l];
      const unsigned i = l + 1;
      if (pa == dsiReg(l, kDsiSwReset) && v) {
        if (intf[1].on || intf[2].on || (regs[dsiReg(l, kDsiCtrl)] & 7u) ||
            (regs[dsiReg(l, kDsiClkCtrl)] & kDsiResetClocks) != kDsiResetClocks) {
          ++glitches;
          return true;
        }
        d.dmaPending = d.videoStuck = false;
        d.fifo.clear();
        d.intr &= ~1u;
      }
      if (pa == dsiReg(l, kDsiTotal)) {
        if (d.db) {
          d.shadow = v;
        } else {
          if (v != d.total && intf[i].on) {   // the video timing changes inside a frame
            ++midFrameTotal;
            topStatus |= 1u << kIntrIntfUnderrun[i];
          }
          d.total = d.shadow = v;
        }
        return true;
      }
      if (pa == dsiReg(l, kDsiTimingDb)) {
        if (!v && d.armed) ++glitches;   // DB mode dropped before the latch
        d.db = v & 1u;
        return true;
      }
      if (pa == dsiReg(l, kDsiTimingFlush)) {
        if (v & 1u && d.db) d.armed = true;
        return true;
      }
      if (pa == dsiReg(l, kDsiIntrCtrl)) {
        d.intr = (d.intr & ~(v & 1u)) | (v & ~1u);
        return true;
      }
      if (pa == dsiReg(l, kDsiRdbkCtrl) && (v & 1u)) regs[dsiReg(l, kDsiRdbkData0)] = 0;
      if (pa == dsiReg(l, kDsiTpgFifo)) {
        if (regs[dsiReg(l, kDsiTpgCtrl)] == 0x30006u) d.fifo.push_back(v);
        return true;
      }
      if (pa == dsiReg(l, kDsiTrigDma)) {
        if (v & 1u) trigger(l);
        return true;
      }
      if (pa == dsiReg(l, kDsiFifoReset)) {   // held: the FIFO takes no command
        if (v & 1u) d.fifo.clear();
        regs[pa] = v;
        return true;
      }
    }
    regs[pa] = v;
    return true;
  }
  void delayUs(uint32_t us) { tick(uint64_t(us) * 1000); }
  void sleepMs(uint32_t ms) { tick(uint64_t(ms) * 1000000 + (ms ? uint64_t(oversleepUs) * 1000 : 0)); }
  // K11 #6: the slices' Io::waitEdge — one wait of the vsync (the next INTF1 frame start) within us. True: the model
  // reached the edge (the frame counter moved); false: the budget ran out first (or no engine runs): the caller's spin.
  bool waitEdge(uint32_t us)
  {
    if (!intf[1].on) {
      tick(uint64_t(us) * 1000);
      return false;
    }
    const uint64_t budget = ns + uint64_t(us) * 1000;
    uint64_t edge = intf[1].start + frameNs(1);
    while (edge <= ns) edge += frameNs(1);
    if (edge > budget) {
      tick(budget - ns);
      return false;
    }
    advanceTo(edge);
    return true;
  }
  uint64_t pollDeadline(uint32_t us) const { return ns + uint64_t(us) * 1000; }
  void pollWait(uint64_t deadline, bool) { if (deadline > ns) tick(deadline - ns); }
  uint32_t modeUnderruns() { return (rd(kMdp + kTopIntrStatus) & kUnderrunBits) | irqUnderruns; }
  bool clearModeUnderruns()
  {
    irqUnderruns = 0;
    return wr(kMdp + kTopIntrClear, kUnderrunBits);
  }
  uint64_t nowUs() { return ns / 1000; }
  uintptr_t irqOff() { return irqDepth++; }
  void irqRestore(uintptr_t) { --irqDepth; }

  // ---- helpers for the tests
  unsigned storesTo(uint64_t pa) const
  {
    unsigned n = 0;
    for (const Store &s : stores) n += s.pa == pa;
    return n;
  }
  int firstStore(uint64_t pa, uint32_t v) const
  {
    for (size_t k = 0; k < stores.size(); ++k)
      if (stores[k].pa == pa && stores[k].v == v) return int(k);
    return -1;
  }
  const Dcs *firstDcs(uint8_t command, unsigned link) const
  {
    for (const Dcs &d : dcs)
      if (d.command == command && d.link == link) return &d;
    return nullptr;
  }
  bool anyStoreIn(uint64_t base, uint64_t bytes) const
  {
    for (const Store &s : stores)
      if (s.pa >= base && s.pa < base + bytes) return true;
    return false;
  }
};

// The inherited 120 Hz scanout with programmable fetch and the idle DSI command path.
inline Dpu modeSwitchFixture()
{
  Dpu io;
  io.modeWrites = true;
  io.blockDma = false;
  for (unsigned l = 0; l < 2; ++l) {
    const unsigned i = l + 1;
    io.regs[intfReg(i, kIntfConfig)] = 0x80800000;
    io.regs[intfReg(i, kIntfVsyncWidth)] = 0x480;
    io.regs[intfReg(i, kIntfDispVStart)] = 0xee80;
    io.regs[intfReg(i, kIntfDispVEnd)] = 0x13b47f;
    io.regs[intfReg(i, kIntfDispHctl)] = 0x01ca0020;
    io.intf[i].fetch = io.regs[intfReg(i, kIntfProgFetch)] = 0x13b6c1;
    io.intf[i].counting = false;
    io.regs[intfReg(i, kIntfCountEn)] = 0;
    io.regs[dsiReg(l, kDsiActiveH)] = 0x01cb0020;
    io.regs[dsiReg(l, kDsiActiveV)] = 0x08c2006a;
    io.regs[dsiReg(l, kDsiCtrl)] = 0x000001f7;
    io.regs[dsiReg(l, kDsiCmdDmaCtrl)] = 0x14000000;
    io.regs[dsiReg(l, kDsiDmaCtrl1)] = 0;
    io.dsi[l].intr = 0x00010000;
  }
  return io;
}

}  // namespace model
