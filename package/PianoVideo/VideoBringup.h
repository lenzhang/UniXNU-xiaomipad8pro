// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Power, firmware and HFI startup for native PianoVideo sessions. MMIO waits are bounded.
// Failed native startup quarantines the core with its DMA and available dependencies. A core that fails after it came up is
// stopped in one ordered, proven sequence (controlledStop) and may be started once more; VideoLifecycle.h has the states.
//
// The Hw (a duck type: the kernel's in PianoVideo.cpp, the model in tests/bringup_host.cpp): VideoOps.h's rd/wr/delayUs/sleepMs/
// nowUs/note/stage, VideoRpmh.h's rpmhVote, VideoFirmware.h's firmware, carveout and secure-call members, and:
//   const uint8_t *cmdDb(uint32_t *bytes)   the AOP command database (a snapshot, kCmdDbBytes; nullptr when not readable)
//   bool dmaAlloc(Dma &d) / void dmaFree(Dma &d)   V3's memory (below); zeroed, the tables cleaned by cleanToPoc
//   bool arenaAlloc(SessionArena &a, const Dma &core, uint32_t bytes, const session::Layout &layout) / void arenaFree(SessionArena &a, bool decay)
//                  one session's arena backing (VideoSession.h), allocated and freed per session; core is the live Dma, layout
//                  the session's (the kernel's backing takes the CPU views of its buffers, VideoArena.h)
// The includer declares snprintf (libkern/libkern.h in the kernel, <stdio.h> on the host).
#pragma once
#include "VideoDecodeControls.h"
#include <stdint.h>
#include "VideoFirmware.h"
#include "VideoHfi.h"
#include "VideoPower.h"
#include "VideoSmmu.h"
#include "VideoArena.h"
#include "VideoSession.h"
#include "VideoEncode.h"
#include "VideoLifecycle.h"

namespace pianovideo {

// V3's memory, the owner's: the UC region (kUcBytes) as 4 KiB physical pages and a write-combined CPU view; one zeroed scratch page;
// contiguous SMMU tables and their cacheable CPU view. It stays resident between sessions. A session's arena is not here: every
// session owns its backing (SessionMemory, VideoSession.h) and maps it through these tables (VideoArena.h), so one session's
// arena is retired while the UC region, the tables and every other session stay untouched.
struct Dma {
  volatile uint32_t *uc = nullptr;
  uint64_t pages[vsmmu::kUcPages] = {};
  uint64_t scratch = 0;
  uint64_t *tables = nullptr;
  uint64_t tablesPa = 0;
  // Pages of the core's table the owner allocated (PianoVideo.cpp dmaAlloc): kTablePages, today's kHighOnlyTablePages after a
  // refused larger allocation, or all kMaxSessionTablePages. The arena IOVA handed out follows it (VideoArena.h ArenaIova).
  uint32_t tablePages = vsmmu::kTablePages;
  bool session = false;   // the tables were sized for session arenas with the first session: core state
  bool wantPixel = false;
  vsmmu::Tables pixel;
};

struct Report {
  int error = kOk, failedStep = 0;
  uint64_t handshakeUs = 0;
  uint32_t ctrlStatus = 0, fsr = 0, debugLines = 0;
  uint32_t primaryFsr = 0, pixelFsr = 0;
  bool version = false;
  char versionText[kHfiVersionChars] = {};
  unsigned collapses = 0;
};

template <class Hw>
class Bringup {
 public:
  explicit Bringup(Hw &hw) : hw(hw), ops(hw, log), power(ops, res, votes, pst), firmware(ops, fst) {}
  Hw &hw;
  WriteLog log;
  Ops<Hw> ops;
  rpmh::Resources res;
  rpmh::Votes votes;
  PowerState pst;
  Power<Ops<Hw>> power;
  FwState fst;
  Firmware<Ops<Hw>> firmware;
  vsmmu::Plan plan;
  vsmmu::Routed routed;
  vsmmu::Plan pixelPlan;
  vsmmu::Routed pixelRouted;
  vsmmu::Tables tables;
  Dma dma;
  bool dmaHeld = false;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  Report rep;
  unsigned doorbells = 0, txEvents = 0, rxEvents = 0, dbgChecks = 0, dbgErrors = 0, msgDrops = 0, watchdogSamples = 0;
  // Retain the last debug-queue lines for a failed boot or session, in arrival order.
  static constexpr unsigned kFwLines = 32, kFwLineBytes = 120;
  char fwLines[kFwLines][kFwLineBytes] = {};
  unsigned fwLineCount = 0;
  template <class Log> void printFwLines(Log &sink) const
  {
    const unsigned count = fwLineCount < kFwLines ? fwLineCount : kFwLines;
    for (unsigned i = 0; i < count; ++i) sink.note("fw: %s", fwLines[(fwLineCount - count + i) % kFwLines]);
  }
  uint32_t watchdogSeen = 0;
  int teardownRc = kOk;
  int quarantineReason = kOk; // native safety latch; only a proven controlled stop clears it, else dependencies live until boot reset
  CoreLifecycle life;
  // Video multi-session: the same failure seen as a fault of the CORE. quarantineReason is the no-reopen latch whatever a failed
  // session's error was (as before); coreFault is set only when the failure is the core's (fault bits, the watchdog, a firmware
  // system error, an SMMU/TLB failure, a failed cold bring-up). A healthy session closing beside a sibling that merely had a
  // session-local error is not charged that error: its close chain and retireArena read coreFault, never the latch alone.
  int coreFault = kOk;
  static bool coreGlobal(int rc) { return rc == kErrFault || rc == kErrWatchdog || rc == kErrSysError || rc == kErrSmmu; }
  // Latch a failed session's error; a core-global one is the core's fault from here on for every live session.
  void quarantine(int rc)
  {
    if (rc && !quarantineReason) __atomic_store_n(&quarantineReason, rc, __ATOMIC_RELEASE);
    if (rc && coreGlobal(rc) && !coreFault) coreFault = rc;
  }
  bool firstHfi = false;
  // The core is off for a system sleep and its firmware stays in the carveout (suspendResident).
  bool residentCollapsed = false;
  // No session lives in the core: the layout and the arena of the session being served are its caller's (SessionMemory).
  session::ArenaIova arenaIova;
  // The session arenas mapped through this core's tables (their IOVA ranges): leased by prepareSession, released by
  // retireArena or a full teardown. A quarantine releases none: every entry stays held, so no sibling's pages go under a
  // possible DMA; and a fault's FAR is attributed to the entry whose range contains it. Values only: a quarantined owner's
  // SessionMemory may itself be gone while its pages stay mapped.
  // A session is one entry whatever its run count (E6): the second run (base2, bytes2) is empty for a one-run layout.
  struct LiveArena {
    uint32_t base, bytes, base2, bytes2;
    bool pixelBank;
    unsigned encoderSlots;
    uint32_t encoderId;
    struct Region {
      uint32_t start, capacity;
      uint8_t type, index, port;
      bool pixel;
    } encoder[enc::kLayoutSlots];
  };
  LiveArena liveArenas[stream::kMaxNativeSessions] = {};
  void arenaLeased(const SessionMemory &s)
  {
    const auto &l = s.layout;
    for (auto &a : liveArenas)
      if (!a.base) {
        a.base = l.runBase(0);
        a.bytes = l.runBytes(0);
        a.base2 = l.base2;
        a.bytes2 = l.split ? l.runBytes(1) : 0u;
        a.pixelBank = l.pixelBank;
        if (s.encoding) {
          a.encoderId = s.encoderId;
          for (unsigned i = 0; i < l.used && i < enc::kLayoutSlots; ++i) {
            const auto &b = l.buf[i];
            a.encoder[a.encoderSlots++] = {b.iova(), b.capacity, uint8_t(b.type), uint8_t(b.index), uint8_t(b.port),
                                           l.pixelBank && b.runOff != 0};
          }
        }
        return;
      }
  }
  void arenaReleased(uint32_t base)
  {
    for (auto &a : liveArenas)
      if (a.base == base) { a = {}; return; }
  }
  unsigned arenasLive() const { unsigned n = 0; for (const auto &a : liveArenas) n += a.base != 0; return n; }
  const LiveArena *arenaAt(uint64_t far, bool pixel = false) const
  {
    for (const auto &a : liveArenas)
      if (a.base && ((!pixel && far >= a.base && far < uint64_t(a.base) + a.bytes) ||
                     (pixel == a.pixelBank && a.base2 && far >= a.base2 && far < uint64_t(a.base2) + a.bytes2))) return &a;
    return nullptr;
  }
  // The owner of an SMMU fault's address, for the fault lines: the live session arena whose range contains it, or none.
  void faultArenaNote(uint64_t far, bool pixel) const
  {
    const LiveArena *a = arenaAt(far, pixel);
    // Numeric IOVAs can overlap across banks. Attribute the fault in its
    // own bank first. An opposite-bank match is diagnostic only.
    const LiveArena *other = a ? nullptr : arenaAt(far, !pixel);
    const LiveArena *match = a ? a : other;
    if (match && match->encoderSlots) {
      const bool mappedPixel = a ? pixel : !pixel;
      const char *bank = pixel ? "pixel" : "primary";
      const char *where = a ? "same-bank" : "other-bank";
      for (unsigned i = 0; i < match->encoderSlots; ++i) {
        const auto &b = match->encoder[i];
        if (b.pixel != mappedPixel || far < b.start) continue;
        const uint64_t offset = far - b.start;
        const uint32_t guard = enc::align(b.capacity, 16384);
        if (offset >= guard + 16384) continue;
        const char *region = offset < b.capacity ? "payload" : offset < enc::align(b.capacity, 4096) ? "page-tail" :
                             offset < guard ? "alignment-gap" : "guard";
        hw.note("smmu: fault address %08llx bank %s %s encoder %08x %s[%u] port %u %s +%#x buffer [%08x,%08x) (%u live)",
                (unsigned long long)far, bank, where, match->encoderId, enc::bufferName(b.type), unsigned(b.index),
                unsigned(b.port), region, unsigned(offset), b.start, b.start + b.capacity, arenasLive());
        return;
      }
      hw.note("smmu: fault address %08llx bank %s %s encoder %08x run padding (%u live)",
              (unsigned long long)far, bank, where, match->encoderId, arenasLive());
      return;
    }
    if (a && a->base2) hw.note("smmu: fault address %08llx is inside a live two-run session arena [%08x,%08x) + [%08x,%08x) (%u live)", (unsigned long long)far, a->base, a->base + a->bytes, a->base2, a->base2 + a->bytes2, arenasLive());
    else if (a) hw.note("smmu: fault address %08llx is inside a live session arena [%08x,%08x) (%u live)", (unsigned long long)far, a->base, a->base + a->bytes, arenasLive());
    else hw.note("smmu: fault address %08llx is outside every live session arena (%u live)", (unsigned long long)far, arenasLive());
  }
  bool sessionRefused = false; // allocation/layout refused before any session hardware side effects
  bool iovaRefused = false;
  unsigned lifecycleEvent = 0;
  void phase(const char *name, int rc) { ++lifecycleEvent; if (rc || frameLogging()) hw.note("V3 lifecycle %u %s result %d", lifecycleEvent, name, rc); }
  bool domainPowerReady() const { return pst.on && pst.railsUp && pst.busOn && pst.axi0 && power.codecReadable(); }
  void powerTrace()
  {
    hw.note("V3 power ready %u rails %u bus %u controller %u codec %u AXI %u/%u PLL %u RCG %u", unsigned(domainPowerReady()),
            unsigned(pst.railsUp), unsigned(pst.busOn), unsigned(power.controllerReadable()), unsigned(power.codecReadable()),
            unsigned(pst.axi0), unsigned(pst.axi1), unsigned(pst.pll), unsigned(pst.rcg));
    if (!domainPowerReady()) return;
    hw.note("V3 power raw GCC ahb %08x axi0 %08x axi1 %08x PLL %08x RCG %08x", ops.rd(kGcc + kGccVideoAhb),
            ops.rd(kGcc + kGccVideoAxi0), ops.rd(kGcc + kGccVideoAxi1), ops.rd(kVideoCc + kCcPll0),
            ops.rd(kVideoCc + kCcMvs0Rcg));
    hw.note("V3 power raw GDSC %08x/%08x branches ctrl %08x/%08x codec %08x/%08x (HWCG idle permitted)",
            ops.rd(kVideoCc + kCcMvs0cGdsc), ops.rd(kVideoCc + kCcMvs0Gdsc), ops.rd(kVideoCc + kCcMvs0cClk),
            ops.rd(kVideoCc + kCcMvs0cFreerun), ops.rd(kVideoCc + kCcMvs0Clk), ops.rd(kVideoCc + kCcMvs0Freerun));
  }

  // V3 evidence is independent of the deduplicated MMIO write log. No IRQ-clear or new power/PAS sequence here.
  void bankTrace(const char *when)
  {
    if (plan.error || plan.bank == ~0u) return;
    const uint64_t cb = kSmmu + plan.cb();
    for (unsigned k = 0; k < 2; ++k)
      hw.note("V3 bank %s group %u sid %#x smr %08x s2cr %08x", when, plan.group[k], vsmmu::kStreams[k],
              ops.rd(kSmmu + vsmmu::smrOffset(plan.group[k])), ops.rd(kSmmu + vsmmu::s2crOffset(plan.group[k])));
    hw.note("V3 bank %s bank %u sctlr %08x cbar %08x cba2r %08x tcr %08x tcr2 %08x", when,
            plan.bank, ops.rd(cb + vsmmu::kSctlr), ops.rd(kSmmu + vsmmu::cbarOffset(plan.bank)),
            ops.rd(kSmmu + vsmmu::cba2rOffset(plan.bank)), ops.rd(cb + vsmmu::kTcr), ops.rd(cb + vsmmu::kTcr2));
    hw.note("V3 bank %s TTBR0 %08x%08x TTBR1 %08x%08x ASID %u mair %08x/%08x", when,
            ops.rd(cb + vsmmu::kTtbr0Hi), ops.rd(cb + vsmmu::kTtbr0Lo), ops.rd(cb + vsmmu::kTtbr1Hi),
            ops.rd(cb + vsmmu::kTtbr1Lo), plan.asid, ops.rd(cb + vsmmu::kMair0), ops.rd(cb + vsmmu::kMair1));
    const vsmmu::Fault f = vsmmu::fault(plan, ops);
    hw.note("V3 bank %s FSR raw %08x fault-bits %08x format %u valid %u FAR %08x%08x FSYNR %08x (invalid is stale)", when,
            f.fsr, f.fsr & vsmmu::kFsrFaults, (f.fsr >> 9) & 3, unsigned((f.fsr & vsmmu::kFsrFaults) != 0), f.farHi, f.farLo, f.fsynr0);
  }
  void queueTrace(const char *when)
  {
    if (!mem.uc) return;
    hw.barrier();
    for (unsigned q = 0; q < hfi::kNumQ; ++q) {
      const uint32_t h = hfi::qhdr(q);
      hw.note("V3 queue %s q%u read %u write %u drop %u rxreq %u txreq %u", when, q, mem.ld(h + hfi::kQRead),
              mem.ld(h + hfi::kQWrite), mem.ld(h + hfi::kQDrop), mem.ld(h + hfi::kQRxReq), mem.ld(h + hfi::kQTxReq));
    }
  }
  void coreTrace(const char *when, bool failed = false)
  {
    if (!power.controllerReadable()) {
      hw.note("V3 core %s: MMIO skipped (controller not readable)", when);
      return;
    }
    const uint32_t irq = ops.rd(kIris + kWrapperIntrStatus);
    watchdogSeen |= irq & (1u << 3);
    ++watchdogSamples;
    if (watchdogSeen) {
      hw.note("V9c core %s watchdog observed irq %08x no-further-trace-MMIO 1",when,irq);
      return;
    }
    if (failed || frameLogging()) hw.note("V3 core %s us %llu ctrl %08x tz %08x irq %08x mask %08x watchdog %u cpu-noc %08x/%08x video-noc %08x/%08x", when,
            (unsigned long long)hw.nowUs(), ops.rd(kIris + kCtrlStatus), ops.rd(kIris + kTzCpuStatus), irq,
            ops.rd(kIris + kWrapperIntrMask), unsigned(watchdogSeen != 0), ops.rd(kIris + kCpuNocLpiCtl),
            ops.rd(kIris + kCpuNocLpiStatus), ops.rd(kIris + kAonVideoCtlNocLpiCtl), ops.rd(kIris + kAonVideoCtlNocLpiStatus));
  }
  void sfrTrace(const char *when)
  {
    if (!mem.uc) return;
    char sfr[160];
    hw.barrier();
    hfi::sfrText(mem, sfr, sizeof sfr);
    hw.note("V3 SFR %s size %u text [%s]", when, mem.ld(kSfrOffset), sfr);
  }
  // Bounds checked before indexing even for a malformed RX; called before the response parser.
  void packetTrace(const char *direction, unsigned seq, const uint32_t *buf, uint32_t bytes)
  {
    // Native sessions retain binary TX/RX history and parsed error evidence.
    // The ladder's duplicate packet dump must not serialize first-picture work.
    if (hfi::validFraming(buf, bytes)) return;
    if (bytes < kHfiHeaderBytes) {
      hw.note("V3 %s %u short header bytes %u word0 %08x", direction, seq, bytes, bytes >= 4 ? buf[0] : 0);
      return;
    }
    hw.note("V3 %s %u header bytes %u size %u session %u id %u reserved %08x/%08x/%08x/%08x packets %u", direction, seq, bytes,
            buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
    uint32_t at = kHfiHeaderBytes;
    for (unsigned p = 0; p < buf[7] && at <= bytes && bytes - at >= kHfiPacketBytes; ++p) {
      const uint32_t *w = buf + at / 4, size = w[0];
      const bool valid = size >= kHfiPacketBytes && !(size & 3) && size <= bytes - at;
      hw.note("V3 %s %u packet %u size %u type %08x flags %08x payload %u port %u id %u reserved %08x/%08x valid %u payload0 %08x",
              direction, seq, p, size, w[1], w[2], w[3], w[4], w[5], w[6], w[7], unsigned(valid), valid && size > kHfiPacketBytes ? w[8] : 0);
      if (!valid) break;
      at += size;
    }
  }

  // ------------------------------------------------------------------------------------------------------------------- run
  int run(uint32_t mmcxFloor, SessionMemory &session)
  {
    rep = Report{};
    fwLineCount = 0;
    sessionRefused = false;
    // The boot framebuffer owns the display rail until a native display voter exists.  Keep
    // the guard in the portable bring-up too, so a caller cannot bypass the boot-arg clamp.
    votes.floorVlvl = mmcxFloor < kMmcxDisplayFloor ? kMmcxDisplayFloor : mmcxFloor;
    if (votes.floorVlvl != mmcxFloor)
      hw.note("rpmh: MMCX floor %#x raised to display floor %#x (boot-display guard)", mmcxFloor, votes.floorVlvl);
    uint32_t bytes = 0;
    const uint8_t *db = hw.cmdDb(&bytes);
    res = rpmh::resources(db, bytes);
    if (res.error) {
      sessionRefused = true;
      hw.note("rpmh: cmd-db %s: %s (error %d): nothing powered", db ? "read" : "not readable", res.missing ? res.missing : "-", res.error);
      return finish(kStepRails, kErrRpmh);
    }
    if (frameLogging()) hw.note("rpmh: mxc.lvl %#x (%u levels, top vlvl %#x), mmcx.lvl %#x (%u levels), MM1 %#x; MMCX floor %#x", res.mxc.addr,
            res.mxc.count, res.mxc.vlvl[res.mxc.count - 1], res.mmcx.addr, res.mmcx.count, res.mm1, votes.floorVlvl);
    const int rc = bootSession(session);
    return finish(rc ? failedStep() : kStepDone, rc);
  }

  int failedStep() const
  {
    return pst.error ? pst.failedStep : fst.error ? fst.failedStep : rep.failedStep;
  }
  int finish(int stepNo, int rc)
  {
    rep.error = rc;
    rep.failedStep = rc ? stepNo : 0;
    if (rc) hw.stage(-stepNo, errorName(rc));
    else hw.stage(kStepDone, "done");
    return rc;
  }
  int on()
  {
    if (frameLogging()) hw.note("V9c power-on reason level-6 lifecycle %u already-on %u", lifecycleEvent, unsigned(pst.on));
    return power.on();
  }
  int off()
  {
    if (frameLogging()) hw.note("V9c power-off reason level-6 lifecycle %u watchdog %u", lifecycleEvent, unsigned(watchdogSeen != 0));
    return power.off();
  }

  // Keep a bounded, safe snapshot beside SMMU setup failures.  The snapshot is taken before
  // teardown while the domains that are readable are still clocked; early file/SMMU failures
  // explicitly say that no core MMIO was read.
  void failureRaw(int stepNo, int rc)
  {
    hw.note("failure raw: stage %d rc %d", stepNo, rc);
    if (stepNo >= kStepSmmuPlan && stepNo <= kStepSmmuRoute)
      hw.note("failure raw: smmu idr0 %08x idr1 %08x idr2 %08x scr0 %08x", plan.idr0, plan.idr1, plan.idr2, plan.scr0);
    bool any = false;
    if (power.ccReadable()) {
      any = true;
      hw.note("failure raw: gcc ahb %08x axi0 %08x axi1 %08x; videocc mvs0c-gdsc %08x mvs0-gdsc %08x mvs0c %08x mvs0c-fr %08x mvs0 %08x mvs0-fr %08x",
              ops.rd(kGcc + kGccVideoAhb), ops.rd(kGcc + kGccVideoAxi0), ops.rd(kGcc + kGccVideoAxi1),
              ops.rd(kVideoCc + kCcMvs0cGdsc), ops.rd(kVideoCc + kCcMvs0Gdsc), ops.rd(kVideoCc + kCcMvs0cClk),
              ops.rd(kVideoCc + kCcMvs0cFreerun), ops.rd(kVideoCc + kCcMvs0Clk), ops.rd(kVideoCc + kCcMvs0Freerun));
    }
    if (power.controllerReadable()) {
      any = true;
      hw.note("failure raw: iris ctrl-init %08x ctrl-status %08x core-power %08x core-clock %08x cpu-lpi %08x video-lpi %08x",
              ops.rd(kIris + kCtrlInit), ops.rd(kIris + kCtrlStatus), ops.rd(kIris + kCorePowerStatus), ops.rd(kIris + kCoreClockConfig),
              ops.rd(kIris + kCpuNocLpiStatus), ops.rd(kIris + kAonVideoCtlNocLpiStatus));
    }
    if (power.codecReadable()) {
      any = true;
      hw.note("failure raw: iris codec-power %08x tz-cpu %08x idle0 %08x idle1 %08x idle2 %08x idle3 %08x",
              ops.rd(kIris + kCorePowerStatus), ops.rd(kIris + kTzCpuStatus), ops.rd(kIris + kVcodecIdleStatus),
              ops.rd(kIris + kVcodecIdleStatus + 4), ops.rd(kIris + kVcodecIdleStatus + 8), ops.rd(kIris + kVcodecIdleStatus + 12));
    }
    if (routed.bank) {
      any = true;
      const vsmmu::Fault f = vsmmu::fault(plan, ops);
      hw.note("failure raw: smmu fsr %08x far %08x%08x fsynr0 %08x", f.fsr, f.farHi, f.farLo, f.fsynr0);
    }
    if (!any && stepNo < kStepSmmuPlan) hw.note("failure raw: no powered core MMIO was read at this stage");
  }
  int fail(int stepNo, int rc)
  {
    rep.failedStep = stepNo;
    pst.error = kOk;   // the step is ours, not the power sequence's
    fst.error = kOk;
    return rc;
  }

  // Domain lifetime: resume a collapsed firmware for PAS shutdown, stop DMA, detach with the c5 dependencies still held,
  // synchronize, then drop power and free memory. A failure retains DMA (and any available dependencies), never reports unloaded.
  // session is the session whose arena is live on this core, when there is one: it is released with the core, or held under quarantine.
  // This is the release of a healthy core. A failed one is stopped by controlledStop below.
  int teardown(SessionMemory *session = nullptr)
  {
    // A native firmware/session failure is not an ordinary idle transition.
    // Do not touch failed hardware again (including diagnostic MMIO), collapse
    // a NoC with unconfirmed work, or free its DMA on this path.
    if (quarantineReason || watchdogSeen || rep.fsr) {
      teardownRc = quarantineReason ? quarantineReason : watchdogSeen ? kErrWatchdog : kErrFault;
      __atomic_store_n(&quarantineReason, teardownRc, __ATOMIC_RELEASE);
      if (coreGlobal(teardownRc) && !coreFault) coreFault = teardownRc;
      hw.note("V9c quarantine reason %d watchdog %u fault %08x dma-held %u power-held %u no-cleanup-MMIO 1 reboot-required 1",
              teardownRc,unsigned(watchdogSeen != 0),rep.fsr,unsigned(dmaHeld),unsigned(pst.on));
      phase("native-quarantine",teardownRc);
      if (session && session->arena)
        hw.note("session arena quarantined: %u MiB of VM pages, CPU view and tables held", session->arena.arenaBytes >> 20);
      // Video multi-session: every other live session's arena is held with it, its pages still mapped: nothing is
      // unmapped or freed under a possible DMA, and no MMIO is written under a sibling.
      const unsigned own = session && session->arena ? 1u : 0u;
      const unsigned others = arenasLive() > own ? arenasLive() - own : 0u;
      if (others)
        hw.note("V9c quarantine holds %u more live session arena(s): nothing unmapped, nothing freed, no cleanup MMIO", others);
      return teardownRc;
    }
    // Keep the core and DMA intact when teardown would run under a sibling session.
    const unsigned held = arenasLive();
    const unsigned own = session && session->arena ? 1u : 0u;
    const unsigned legacy = session ? 0u : (held ? 1u : 0u);   // the core's own arena, counted as the caller's
    if (held > own + legacy) {
      teardownRc = kErrSmmu;
      hw.note("V9c teardown deferred: %u live session arena(s); power, routes, DMA and every arena held", held - own - legacy);
      phase("teardown-deferred",teardownRc);
      return teardownRc;
    }
    phase("release-begin", kOk);
    int un = kOk, faultRc = kOk, offRc = kOk;
    const bool hadPas = fst.loaded || fst.initDone;
    if (hadPas && !pst.on) {
      // Do not repeat HFI/queue commands just to stop the processor. Power and secure resume suffice for PAS shutdown.
      un = on();
      if (!un) un = hw.scmRemoteState(kRemoteStateResume) ? kErrScm : kOk;
      phase("release-resume", un);
    }
    coreTrace("before-teardown");
    if (watchdogSeen) {
      quarantine(kErrWatchdog);
      return teardown(session);
    }
    if (frameLogging()) queueTrace("before-teardown");
    if (frameLogging()) sfrTrace("before-teardown");
    if (routed.bank) faultRc = checkFault();
    if (faultRc) {
      quarantine(faultRc);
      return teardown(session); // the guard above logs without further hardware access
    }
    if (!un && hadPas) {
      if (domainPowerReady()) un = firmware.unload();
      else un = kErrScm;
    }
    if (un || frameLogging()) hw.note("V3 teardown PAS %s result %d loaded %u init %u", hadPas ? "performed" : "skipped-never-started", un,
            unsigned(fst.loaded), unsigned(fst.initDone));
    phase("device-quiesced", un);
    const bool touched = routed.bank || routed.group[0] || routed.group[1] || pixelRouted.bank || pixelRouted.group[1];
    bool detached = !touched;
    if (!un && touched && domainPowerReady()) {
      hw.stage(kStepSmmuTeardown, "video routes invalid, legal S1 release while power/NoC held");
      const bool pixelDetached = vsmmu::teardown(pixelPlan, ops, pixelRouted);
      const bool primaryDetached = vsmmu::teardown(plan, ops, routed);
      detached = pixelDetached && primaryDetached;
      if (frameLogging()) bankTrace("released");
    }
    phase("domain-release", detached ? kOk : kErrSmmu);
    // No TLB operation after off(). Do not withdraw the buses after an unconfirmed detach or quiesce.
    if (!un && detached) {
      offRc = off();
      if (!offRc && pst.offWarnings) offRc = kErrOffCheck;
      phase("power-off", offRc);
      if (offRc || frameLogging()) hw.note("V3 teardown power result %d warnings %u rails %u bus %u controller %u codec %u", offRc, pst.offWarnings,
              unsigned(pst.railsUp), unsigned(pst.busOn), unsigned(pst.ctrlGdsc), unsigned(pst.codecGdsc));
      if (!offRc && dmaHeld) {
        if (session && session->arena) {
          arenaIova.releaseLayout(session->layout);
          hw.arenaFree(session->arena, false);
          arenaReleased(session->layout.base);
        }
        hw.dmaFree(dma);
        dmaHeld = false;
        mem.uc = nullptr;
        life.released();
      }
    } else hw.note("V3 teardown dependencies held: PAS %d detached %u power-ready %u", un, unsigned(detached), unsigned(domainPowerReady()));
    phase(dmaHeld ? "DMA-held" : "DMA-freed", dmaHeld ? kErrSmmu : kOk);
    teardownRc = un ? un : !detached ? kErrSmmu : offRc ? offRc : faultRc ? faultRc : watchdogSeen ? kErrWatchdog : kOk;
    if (teardownRc || frameLogging()) hw.note("V3 teardown result %d PAS %d power %d smmu %u dma-held %u watchdog %u samples %u", teardownRc, un, offRc,
            unsigned(detached), unsigned(dmaHeld), unsigned(watchdogSeen != 0), watchdogSamples);
    phase("release-end", teardownRc);
    return teardownRc;
  }
  // The restart after a failure is adapted from yzddmr6/onepluspad-2pro-macos 0d74c15e (BSD-2-Clause-Patent, Copyright (c) 2026
  // yzddmr6 and contributors; UPSTREAM lists the changes).
  // The controlled stop of a core that came up and then failed with `cause`. The caller holds the core-operation lock and
  // never gives it up in here. The latches stay set from the first line to the proof: they are what keeps opens out and other
  // sessions fenced meanwhile, and a step that fails simply leaves them. Unlike teardown it takes the failure as given: no
  // trace MMIO, no fault check, no queue read; the only core registers touched are the power sequence's own, and only while
  // the power state says they answer.
  // quiesce(cause) masks and drains the interrupt and fences every session (VideoLifecycle.h fenceOwners); false when the
  // handler did not leave. Returns kOk only when the stop is proven: then no route reaches the tables, no session's arena is
  // mapped any more, and each session's memory waits for its own close (releaseStopped).
  template <class Quiesce> int controlledStop(int cause, Quiesce quiesce)
  {
    if (!life.beginStop(cause)) return heldStop(CoreStep::ColdStart, cause);   // never came up, or held already
    quarantine(cause);
    if (!coreFault) coreFault = cause;
    hw.note("V9c controlled stop generation %u cause %d watchdog %u fault %08x live-arenas %u", life.generation, cause,
            unsigned(watchdogSeen != 0), rep.fsr, arenasLive());
    if (!quiesce(cause)) return heldStop(CoreStep::Interrupt, kErrHfiTimeout);
    if (!firstHfi || !fst.loaded || !dmaHeld || !routed.bank) return heldStop(CoreStep::Dependencies, kErrHfi);
    if (!pst.on) {
      // Only a domain this driver itself read collapsed may be brought back for the secure shutdown.
      int rc = pst.offVerified && !pst.railsUp && !pst.busOn ? on() : kErrOffCheck;
      if (!rc && hw.scmRemoteState(kRemoteStateResume)) rc = kErrScm;
      if (rc) return heldStop(CoreStep::Resume, rc);
    }
    if (!domainPowerReady()) return heldStop(CoreStep::Dependencies, kErrOffCheck);
    if ((life.pasRc = firmware.unload())) return heldStop(CoreStep::Pas, life.pasRc);
    // Both routes with power and bus still held. Each is tried, whatever the other gave: a stream that is detached is one less
    // that could reach memory, and the record names the one that was not.
    life.pixelRc = vsmmu::teardown(pixelPlan, ops, pixelRouted) ? kOk : kErrSmmu;
    life.primaryRc = vsmmu::teardown(plan, ops, routed) ? kOk : kErrSmmu;
    if (life.pixelRc || life.primaryRc) return heldStop(CoreStep::Detach, kErrSmmu);
    const uint32_t warnings = pst.offWarnings;
    life.offRc = off();
    if (!life.offRc && !pst.offVerified) life.offRc = kErrOffCheck;
    // An idle or low-power handshake that timed out is reported, as on every power-off (a core whose firmware died does not
    // answer it); the collapsed GDSCs and the dropped votes are the proof.
    life.offWarnings = pst.offWarnings - warnings;
    if (life.offRc) return heldStop(CoreStep::PowerOff, life.offRc);

    // Proven: nothing translates or runs. Forget what the failed generation observed and mapped, and only then the latches.
    for (auto &a : liveArenas) a = {};
    arenaIova.clear();
    plan = pixelPlan = vsmmu::Plan{};
    rep = Report{};
    firstHfi = residentCollapsed = false;
    watchdogSeen = 0;
    life.stopped();
    hw.note("V9c controlled stop proven generation %u state %s PAS %d pixel %d primary %d off %d warnings %u", life.generation,
            coreStateName(life.state), life.pasRc, life.pixelRc, life.primaryRc, life.offRc, life.offWarnings);
    if (!life.mayStart()) {
      hw.dmaFree(dma);   // no later generation will use the UC region and the tables
      dmaHeld = false;
      mem.uc = nullptr;
      teardownRc = cause;
      hw.note("V9c quarantine reason %d after a restart without output: memory released, reboot-required 1", cause);
      return kOk;
    }
    teardownRc = coreFault = kOk;
    __atomic_store_n(&quarantineReason, kOk, __ATOMIC_RELEASE);
    return kOk;
  }
  // A step that is not proven: whatever is still held stays held, for this boot.
  int heldStop(CoreStep step, int rc)
  {
    quarantine(rc);
    if (life.state != CoreState::Quarantined) {
      life.hold(step, rc);
      hw.note("V9c controlled stop held at %s result %d PAS %d pixel %d primary %d", coreStepName(step), rc, life.pasRc,
              life.pixelRc, life.primaryRc);
    }
    if (!teardownRc) teardown();   // the guard: one line and no hardware access
    return rc;
  }
  // A session of a generation that is proven off gives its backing back. Nothing maps it: its table leaves and IOVA runs went
  // with its generation, and those there now may already be a newer session's, so neither is touched.
  int releaseStopped(SessionMemory &s)
  {
    if (!s.arena) return kOk;
    if (!life.provenOff(s.generation)) return kErrSmmu;
    hw.arenaFree(s.arena, true);
    return kOk;
  }
  int v3fail(int stepNo, int rc, SessionMemory *session = nullptr)
  {
    life.hold(CoreStep::ColdStart, rc);
    __atomic_store_n(&quarantineReason, rc, __ATOMIC_RELEASE);
    coreFault = rc;   // a failed cold bring-up: the core never came up for anyone
    printFwLines(hw);
    hw.note("V3: %s at step %d: retaining native backing, watchdog %u fault-bits %08x",
            errorName(rc), stepNo, unsigned(watchdogSeen != 0), rep.fsr);
    hw.note("V3 evidence: first-HFI %s version %u teardown pending; error %d step %d", firstHfi ? "passed" : "not passed",
            unsigned(rep.version), rc, stepNo);
    hw.note("V3 version error %d stage %d received %u (see CTRL/RX/SFR evidence)", rc, stepNo, unsigned(rep.version));
    teardown(session);
    hw.note("V3 outcome first-HFI %s first-error %d stage %d teardown %d dma-held %u", firstHfi ? "PASS" : "FAIL", rc, stepNo,
            teardownRc, unsigned(dmaHeld));
    return fail(stepNo, rc);
  }

  int smmuFail(int stepNo, int rc)
  {
    rep.failedStep = stepNo;
    failureRaw(stepNo, rc);
    return rc;
  }
  // Build the layout from this session's codec selection.
  bool prepareLayout(SessionMemory &s)
  {
    if (s.encoding) return enc::buildLayout(s.layout, *s.encoding);
    const auto &k = s.selection;
    s.layout.decoderInputs = k.inputs;
    s.layout.minDpb = k.minDpb;
    s.layout.rawSlots = k.rawSlots;
    return k.av1 ? s.layout.initAv1(k.avcWidth, k.avcHeight, k.bitdepth) :
           k.vp9 ? s.layout.initVp9(k.avcWidth, k.avcHeight, k.bitdepth) :
           k.hevc ? s.layout.initHevc(k.avcWidth, k.avcHeight, k.bitdepth) :
           k.avcWidth ? s.layout.init(k.avcWidth, k.avcHeight) : s.layout.init();
  }
  bool mapArena(const SessionMemory &s)
  {
    const auto &layout = s.layout;
    unsigned mapped = 0;
    if (!s.arena || s.arena.arenaBytes != layout.backedBytes()) {
      hw.note("V4 arena map refused: reason %s index %u pa %#llx arena-bytes %u layout-bytes %u", "backing", 0u, 0ull,
              s.arena ? unsigned(s.arena.arenaBytes) : 0u, unsigned(layout.arenaBytes()));
      return false;
    }
    session::ArenaMapFail why;
    if (!session::buildArena(tables, layout, s.arena.arenaPages, &mapped, &why, &dma.pixel)) {
      hw.note("V4 arena map refused: reason %s index %u pa %#llx arena-bytes %u layout-bytes %u", session::ArenaMapFail::name(why.reason),
              why.index, (unsigned long long)why.pa, unsigned(s.arena.arenaBytes), unsigned(layout.arenaBytes()));
      if (why.reason == session::ArenaMapFail::Unmanaged)
        hw.note("managed-check: dram-top %#llx", (unsigned long long)dramTop());
      return false;
    }
    if (!frameLogging()) return true;
    const uint32_t span = layout.arenaBytes();
    hw.note("V4 mapping arena [%08x,%08x) layout %u pages mapped %u guards-invalid %u tables %u full-walk PASS",
            layout.base, layout.base + layout.runBytes(0), layout.bytes, mapped, span / 4096 - mapped, tables.pageCount);
    if (layout.split)
      hw.note("V4 mapping arena run 1 [%08x,%08x): two runs, non-pixel %u MiB then pixel %u MiB (layout offset %u MiB)",
              layout.base2, layout.base2 + layout.runBytes(1), layout.runBytes(0) >> 20, layout.runBytes(1) >> 20, layout.split >> 20);
    for (unsigned i = 0; i < layout.used; ++i) {
      const session::Buffer &b = layout.buf[i];
      if (b.surfaceOnly) continue;   // mapped on arm, when the client's pages are wired
      hw.note("V4 mapping type %u index %u port %u capacity %u IOVA [%08x,%08x) PA-first %llx PA-last %llx",
              b.type,b.index,b.port,b.capacity,b.iova(),b.iova()+b.capacity,
              (unsigned long long)s.arena.arenaPages[b.off/4096],
              (unsigned long long)s.arena.arenaPages[(b.off+b.capacity-1)/4096]);
    }
    return true;
  }
  bool prepareSession(SessionMemory &s)
  {
    sessionRefused = true;
    iovaRefused = false;
    if (!prepareLayout(s)) return false;
    return leaseLayout(s);
  }
  // The cold core allocates its tables before choosing the aperture. Reserve the IOVA
  // runs before asking for session backing, and keep resident tables on a refusal.
  bool leaseLayout(SessionMemory &s)
  {
    sessionRefused = true;
    iovaRefused = false;
    auto &layout = s.layout;
    const bool newCore = !dmaHeld;
    dma.session = true;
    bool reclaimed = false;
    if (newCore && !(dmaHeld = hw.dmaAlloc(dma))) {
      hw.reclaimArenaMemory(layout.backedBytes());
      reclaimed = true;
      if (!(dmaHeld = hw.dmaAlloc(dma))) return false;
    }
    arenaIova.tables(dma.tablePages);
    if (!dma.pixel.cpu || layout.splitBanks(!s.arena.copyOut && !s.encoding)) {
      if (arenaIova.placeLayout(layout)) {
        const uint32_t bytes = layout.backedBytes();
        bool allocated = hw.arenaAlloc(s.arena, dma, bytes, layout);
        if (!allocated && !reclaimed) {
          hw.reclaimArenaMemory(bytes);
          allocated = hw.arenaAlloc(s.arena, dma, bytes, layout);
        }
        if (allocated) {
          sessionRefused = false;
          s.generation = life.generation;
          arenaLeased(s);
          return true;
        }
        arenaIova.releaseLayout(layout);
      } else {
        iovaRefused = true;
        hw.noteRefusedIova(layout.arenaBytes());
      }
    }
    if (newCore) {
      hw.dmaFree(dma);
      dmaHeld = false;
    }
    return false;
  }
  bool syncArena(const session::Layout &layout)
  {
    for (unsigned r = 0; r < layout.runs(); ++r)
      session::cleanArenaTables(hw, r && layout.pixelBank ? dma.pixel : tables, layout.runBase(r), layout.runBytes(r));
    if (!vsmmu::tlbSync(ops, plan.cb())) return false;
    if (layout.pixelBank && !vsmmu::tlbSync(ops, pixelPlan.cb())) return false;
    return vsmmu::globalSync(ops);
  }
  // Call only after CLOSE has fenced firmware DMA and all RAW loans are
  // returned. Keep the backing if translations could still reach it.
  int retireArena(SessionMemory &s)
  {
    auto &layout = s.layout;
    if (!s.arena) return kOk;
    if (s.generation != life.generation) return kErrSmmu;   // its leaves and IOVA runs are not in these tables
    // The core's own faults hold every arena (fault bits, the watchdog, a core-global failure). A sibling's session-local error
    // does not: its latch refuses new opens, and this healthy session's pages go exactly as with one session.
    if (coreFault || watchdogSeen || rep.fsr || !routed.bank || !domainPowerReady())
      return kErrSmmu;
    if ((layout.pixelBank && !pixelRouted.bank) || !session::unmapLayout(tables, layout, &dma.pixel))
      return kErrSmmu;
    if (!syncArena(layout)) return kErrSmmu;
    if (const int rc = checkFault()) return rc;
    if (!arenaIova.releaseLayout(layout)) return kErrSmmu;
    hw.arenaFree(s.arena, true);
    arenaReleased(layout.base);
    return kOk;
  }
  int prepareResidentSession(SessionMemory &s)
  {
    sessionRefused = false;
    if (!firstHfi || !fst.loaded || !dmaHeld) return kErrHfi;
    if (const int rc = resumeResident()) {
      if (residentCollapsed && !quarantineReason && !arenasLive()) sessionRefused = true;
      return rc;
    }
    if (!domainPowerReady()) {
      if (!arenasLive() && !pst.on && pst.offVerified && !pst.railsUp && !pst.busOn) sessionRefused = true;
      return kErrHfi;
    }
    if (s.arena) return kErrSmmu;
    if (!prepareSession(s)) return kErrNoMemory;
    watchdogSeen |= ops.rd(kIris + kWrapperIntrStatus) & (1u << 3);
    ++watchdogSamples;
    if (watchdogSeen) return kErrWatchdog;
    if (const int rc = checkFault()) return rc;
    // The previous CLOSE ack fences arena DMA. Keep the live UC/queues
    // intact and synchronize changed arena leaves before the next OPEN.
    if (!mapArena(s)) return kErrSmmu;
    if (!syncArena(s.layout)) return kErrSmmu;
    return checkFault();
  }
  int smmuPlan(bool wantPixel)
  {
    hw.stage(kStepSmmuPlan, "SMMU: two free groups and context banks for 0x1940/0x1947");
    pixelPlan = vsmmu::Plan{};
    plan = vsmmu::plan([this](uint32_t off) { return ops.rd(kSmmu + off); },
                       [this](const char *line) { if (frameLogging()) hw.note("%s", line); }, wantPixel ? &pixelPlan : nullptr);
    if (plan.error || frameLogging()) hw.note("smmu: idr0 %08x idr1 %08x idr2 %08x scr0 %08x: %u groups (%u free), %u banks; groups %d/%d bank %d PASize %u%s%s", plan.idr0,
            plan.idr1, plan.idr2, plan.scr0, plan.groups, plan.freeGroups, plan.banks, int(plan.group[0]), int(plan.group[1]),
            int(plan.bank), plan.pasize, plan.error ? ": " : "", plan.error ? plan.error : "");
    if (plan.error) return smmuFail(kStepSmmuPlan, kErrSmmu);
    dma.wantPixel = pixelPlan.bank != ~0u;
    if (wantPixel && !dma.wantPixel) hw.note("smmu: no spare pixel context bank; both streams share the primary bank");
    if (frameLogging()) bankTrace("planned");
    return kOk;
  }
  int smmuSetup(SessionMemory *session = nullptr)
  {
    if (plan.bank == ~0u)
      if (const int rc = smmuPlan(false)) return rc;
    hw.stage(kStepSmmuTables, "the UC region's memory and our table");
    if (!dmaHeld) {
      if (!hw.dmaAlloc(dma)) return smmuFail(kStepSmmuTables, kErrNoMemory);
      dmaHeld = true;
    }
    tables.cpu = dma.tables;
    tables.pa = dma.tablesPa;
    tables.pageCount = dma.tablePages;
    vsmmu::BuildFail buildWhy;
    if (!vsmmu::build(tables, dma.pages, vsmmu::kUcPages, dma.scratch, &buildWhy)) {
      hw.note("smmu: a page of the UC region or the table is not a 4 KiB page of XNU's RAM: reason %s index %u pa %#llx top %#llx",
              vsmmu::buildFailName(buildWhy.reason), buildWhy.index, (unsigned long long)buildWhy.pa,
              (unsigned long long)buildWhy.top);
      return smmuFail(kStepSmmuTables, kErrSmmu);
    }
    if (dma.pixel.cpu) {
      if (!vsmmu::build(dma.pixel, nullptr, 0, 0)) return smmuFail(kStepSmmuTables, kErrSmmu);
      plan.streamMask = 1;
    }
    if (session && !mapArena(*session)) return smmuFail(kStepSmmuTables, kErrSmmu);
    hw.cleanToPoc(tables.cpu, tables.pageCount * 4096);
    if (dma.pixel.cpu) hw.cleanToPoc(dma.pixel.cpu, dma.pixel.pageCount * 4096);
    for (unsigned i = 0; i < vsmmu::kWindowPages; ++i) {   // the self-check: every page of the window as the SMMU will walk it
      const uint64_t want = i < vsmmu::kUcPages ? dma.pages[i] : dma.scratch;
      if (vsmmu::walk(tables, kIovaBase + 4096 * i + 0x10) != want + 0x10) {
        hw.note("smmu: the table's walk of IOVA %#x does not give its page", kIovaBase + 4096 * i);
        return smmuFail(kStepSmmuTables, kErrSmmu);
      }
    }
    if (frameLogging()) hw.note("smmu: table at %#llx maps IOVA %#x + %#x (%u pages of the UC region, the rest on scratch %#llx)",
            (unsigned long long)tables.pa, kIovaBase, kUcRegionBytes, vsmmu::kUcPages, (unsigned long long)dma.scratch);
    if (frameLogging()) hw.note("V3 memory: walk %u/%u ok UC physical first %#llx last %#llx table [%#llx,%#llx) scratch %#llx alias [%#x,%#x)",
            vsmmu::kWindowPages, vsmmu::kWindowPages, (unsigned long long)dma.pages[0],
            (unsigned long long)dma.pages[vsmmu::kUcPages - 1], (unsigned long long)tables.pa,
            (unsigned long long)(tables.pa + vsmmu::kTablePages * 4096), (unsigned long long)dma.scratch,
            kIovaBase + kUcBytes, kIovaBase + kUcRegionBytes);
    hw.stage(kStepQueues, "the queue table, three queues and the SFR");
    mem.uc = dma.uc;
    mem.iova = kIovaBase;
    hfi::initQueues(mem);
    hw.barrier();
    if (!frameLogging()) return kOk;
    hw.note("V3 layout: version %u table %u qhdr0 %u qhdr-size %u queues %u active %u cookie %08x%08x name iris-hfi-queues",
            mem.ld(hfi::kTblVersion), mem.ld(hfi::kTblSize), mem.ld(hfi::kTblQhdr0Offset), mem.ld(hfi::kTblQhdrSize),
            mem.ld(hfi::kTblNumQ), mem.ld(hfi::kTblNumActiveQ), mem.ld(hfi::kTblDeviceAddr + 4), mem.ld(hfi::kTblDeviceAddr));
    for (unsigned q = 0; q < hfi::kNumQ; ++q) {
      const uint32_t h = hfi::qhdr(q);
      hw.note("V3 layout: q%u [%#x,%#x) status %u type %08x size-words %u packet %u drop %u wm %u/%u req %u/%u irq %u/%u read %u write %u",
              q, mem.ld(h + hfi::kQStart), mem.ld(h + hfi::kQStart) + kHfiQueueBytes, mem.ld(h + hfi::kQStatus), mem.ld(h + hfi::kQType),
              mem.ld(h + hfi::kQSize), mem.ld(h + hfi::kQPktSize), mem.ld(h + hfi::kQDrop), mem.ld(h + hfi::kQRxWm), mem.ld(h + hfi::kQTxWm),
              mem.ld(h + hfi::kQRxReq), mem.ld(h + hfi::kQTxReq), mem.ld(h + hfi::kQRxIrq), mem.ld(h + hfi::kQTxIrq),
              mem.ld(h + hfi::kQRead), mem.ld(h + hfi::kQWrite));
    }
    hw.note("V3 layout: SFR [%#x,%#x) size %u valid-pages %u padding-alias-pages %u", kIovaBase + kSfrOffset,
            kIovaBase + kSfrOffset + kSfrBytes, mem.ld(kSfrOffset), vsmmu::kUcPages, vsmmu::kWindowPages - vsmmu::kUcPages);
    return kOk;
  }

  int smmuApply()
  {
    if (!domainPowerReady()) return smmuFail(kStepSmmuRoute, kErrSmmu);
    hw.stage(kStepSmmuRoute, "SMMU: the bank, then the two streams through it");
    if (frameLogging()) bankTrace("before-apply");
    if (const char *why = vsmmu::apply(plan, tables.pa, ops, routed)) {
      hw.note("smmu: %s", why);
      return smmuFail(kStepSmmuRoute, kErrSmmu);
    }
    if (dma.pixel.cpu) {
      if (const char *why = vsmmu::apply(pixelPlan, dma.pixel.pa, ops, pixelRouted)) {
        hw.note("smmu: pixel context setup failed: %s", why);
        return smmuFail(kStepSmmuRoute, kErrSmmu);
      }
      if (frameLogging()) hw.note("smmu: SID %04x bank %u, SID %04x pixel bank %u", unsigned(kStreamFirst), plan.bank,
              unsigned(kStreamSecond), pixelPlan.bank);
    }
    if (frameLogging()) bankTrace("applied");
    if (checkFault()) return smmuFail(kStepSmmuRoute, kErrFault);
    phase("routes-effective", kOk);
    return kOk;
  }

  void ring()
  {
    ops.wr(kIris + kCpuIcSoftInt, kSoftIntH2a, "IC_SOFTINT: doorbell");
    ++doorbells;
  }
  int send(uint32_t bytes, const char *what)
  {
    const unsigned seq = ++txEvents;
    const uint32_t h = hfi::qhdr(hfi::kCmdq);
    const bool trace = frameLogging();
    const uint32_t beforeR = trace ? mem.ld(h + hfi::kQRead) : 0, beforeW = trace ? mem.ld(h + hfi::kQWrite) : 0;
    if (trace) packetTrace("TX", seq, tx, bytes);
    const int rc = hfi::write(mem, hfi::kCmdq, tx, bytes, [this] { hw.barrier(); });
    if (rc) {
      if (!trace) packetTrace("TX", seq, tx, bytes);
      hw.note("hfi: %s: %u bytes, header %u, %u packet(s)%s", what, bytes, tx[2], tx[7], rc ? ": the command queue has no room" : "");
      if (!trace) hw.note("V3 TX %u %s result %d cmd read %u write %u", seq, what, rc, mem.ld(h + hfi::kQRead), mem.ld(h + hfi::kQWrite));
      else hw.note("V3 TX %u %s result %d cmd read %u->%u write %u->%u", seq, what, rc, beforeR, mem.ld(h + hfi::kQRead), beforeW, mem.ld(h + hfi::kQWrite));
    }
    if (rc) return kErrHfi;
    ring();
    return kOk;
  }
  void drainDebug()
  {
    uint32_t bytes = 0;
    char line[kFwLineBytes];
    for (unsigned n = 0; n < 64; ++n) {
      ++dbgChecks;
      const int rc = hfi::read(mem, hfi::kDbgq, rx, sizeof rx, &bytes, [this] { hw.barrier(); });
      if (rc == 1) return;
      const bool trace = frameLogging() || (bytes >= 8 && (rx[1] & 0x18)); // HFI ERROR/FATAL
      const bool valid = !rc && hfi::debugText(rx, bytes, line, sizeof line);
      if (!valid || trace) hw.note("V3 DBG read result %d bytes %u size %u level %08x", rc, bytes, bytes >= 4 ? rx[0] : 0, bytes >= 8 ? rx[1] : 0);
      if (!valid) { ++dbgErrors; continue; }
      ++rep.debugLines;
      char *kept = fwLines[fwLineCount++ % kFwLines];
      for (unsigned i = 0; i < kFwLineBytes && (kept[i] = line[i]); ++i) {}
      if (trace) hw.note("fw: %s", line);
    }
  }
  // Keep partial INIT/version evidence even when the other answer never arrives.
  int waitFor(bool wantInit, bool wantVersion, hfi::Reply &r, uint32_t ms)
  {
    const uint64_t start = hw.nowUs();
    const uint32_t target = mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQWrite);
    unsigned checks = 0;
    bool seenInit = false, seenVersion = false, seenReply = false;
    int result = kErrHfiTimeout;
    for (;;) {
      ++checks;
      uint32_t bytes = 0;
      for (unsigned n = 0; n < 64; ++n) {
        const uint32_t h = hfi::qhdr(hfi::kMsgq), beforeR = mem.ld(h + hfi::kQRead), beforeW = mem.ld(h + hfi::kQWrite);
        const int rc = hfi::read(mem, hfi::kMsgq, rx, sizeof rx, &bytes, [this] { hw.barrier(); });
        if (rc == 1) break;
        if (!seenReply) {
          seenReply = true;
          if (frameLogging()) hw.note("V3 RX first elapsed %llu us", (unsigned long long)(hw.nowUs() - start));
        }
        ++rxEvents;
        if (rc || frameLogging()) hw.note("V3 RX %u result %d bytes %u msg read %u->%u write %u->%u", rxEvents, rc, bytes, beforeR,
                mem.ld(h + hfi::kQRead), beforeW, mem.ld(h + hfi::kQWrite));
        if (rc == -2) { ++msgDrops; continue; }
        if (!rc) packetTrace("RX", rxEvents, rx, bytes);
        if (rc || !hfi::parse(rx, bytes, r)) {
          hw.note("hfi: a malformed message (read %d, %u bytes, word 0 %08x)", rc, bytes, rx[0]);
          result = kErrHfi;
          break;
        }
        if (r.initDone && !seenInit) {
          seenInit = true;
          if (frameLogging()) hw.note("V3 INIT success elapsed %llu us", (unsigned long long)(hw.nowUs() - start));
        }
        if (r.version && !seenVersion) {
          seenVersion = true;
          if (frameLogging()) hw.note("V3 version received elapsed %llu us", (unsigned long long)(hw.nowUs() - start));
          noteVersion(r);
        }
      }
      drainDebug();
      const uint32_t irq = ops.rd(kIris + kWrapperIntrStatus);
      ++watchdogSamples;
      watchdogSeen |= irq & (1u << 3);
      if (watchdogSeen) { result = kErrWatchdog; break; }
      if (result == kErrHfi) break;
      if (r.sysError) {
        hw.note("hfi: system error %08x (flags %08x)", r.errorType, r.errorFlags);
        result = kErrSysError;
        break;
      }
      if (r.initFailed || r.malformed) { result = kErrHfi; break; }
      const bool consumed = mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQRead) == target;
      if ((!wantInit || r.initDone) && (!wantVersion || r.version) && consumed) { result = kOk; break; }
      if (hw.nowUs() - start >= uint64_t(ms) * 1000) break;
      hw.sleepMs(1);
    }
    if (result || frameLogging()) hw.note("V3 wait result %d elapsed %llu us checks %u init %u init-failed %u version %u headers %u packets %u session %u malformed %u drops %u",
            result, (unsigned long long)(hw.nowUs() - start), checks, unsigned(r.initDone), unsigned(r.initFailed), unsigned(r.version),
            r.headers, r.packets, r.sessionHeaders, r.malformed, msgDrops);
    if (dbgErrors || watchdogSeen || frameLogging()) hw.note("V3 DBG summary checks %u lines %u errors %u watchdog %u samples %u", dbgChecks, rep.debugLines, dbgErrors,
            unsigned(watchdogSeen != 0), watchdogSamples);
    if (result || frameLogging()) queueTrace("after-wait");
    coreTrace("after-wait", result != 0);
    if (result || frameLogging()) sfrTrace("after-wait");
    return result;
  }
  void noteVersion(const hfi::Reply &r)
  {
    unsigned n = 0;
    while (n < sizeof rep.versionText - 1 && r.text[n]) {
      rep.versionText[n] = r.text[n];
      ++n;
    }
    while (n && rep.versionText[n - 1] == ' ') --n;
    rep.versionText[n] = 0;
    rep.version = true;
    if (frameLogging()) hw.note("hfi: firmware version: %s", rep.versionText);
  }
  void checkBankFault(const vsmmu::Plan &bank, uint32_t &seen, bool pixel, bool verbose, uint32_t sid)
  {
    if (!verbose && !(ops.rd(kSmmu + bank.cb() + vsmmu::kFsr) & vsmmu::kFsrFaults & ~seen)) return;
    const vsmmu::Fault f = vsmmu::fault(bank, ops);
    const uint32_t bits = f.fsr & vsmmu::kFsrFaults;
    seen |= bits;
    rep.fsr |= bits;
    if (!bits) return;
    hw.note("V3 fault snapshot bank %u raw %08x fault-bits %08x format %u valid %u far %08x%08x fsynr0 %08x", bank.bank, f.fsr,
            f.fsr & vsmmu::kFsrFaults, (f.fsr >> 9) & 3, unsigned((f.fsr & vsmmu::kFsrFaults) != 0), f.farHi, f.farLo, f.fsynr0);
    hw.note("V3 fault syndrome %s CBFRSYNRA %08x SID %04x (FSYNR0 is not SID)", (f.fsr & vsmmu::kFsrFaults) ? "valid" : "stale",
            f.cbfrsynra, f.cbfrsynra & 0xffffu);
    hw.note("smmu: FAULT on video bank %u seen by session %08x: fsr %08x far %08x%08x fsynr0 %08x",
            bank.bank, sid, f.fsr, f.farHi, f.farLo, f.fsynr0);
    faultArenaNote((uint64_t(f.farHi) << 32) | f.farLo, pixel);
  }
  int checkFault(bool verbose = true, uint32_t sid = 0)
  {
    checkBankFault(plan, rep.primaryFsr, false, verbose, sid);
    if (pixelRouted.bank) checkBankFault(pixelPlan, rep.pixelFsr, true, verbose, sid);
    return rep.fsr ? kErrFault : kOk;
  }
  // The boot words and hardware mode (iris_core_init / iris_hfi_pm_resume after the power-on).
  int bootCore()
  {
    hw.stage(kStepBoot, "the boot words: UC region, queue table, SFR, SPARE_0, CTRL_INIT");
    coreTrace("before-CTRL_INIT");
    if (watchdogSeen) return kErrWatchdog;
    uint32_t status = 0;
    const int rc = hfi::boot(ops, kIovaBase, &status);
    hw.stage(kStepCtrlStatus, "CTRL_STATUS");
    rep.ctrlStatus = status;
    if (rc || frameLogging()) hw.note("hfi: CTRL_STATUS %08x: %s", status,
            rc == kOk ? "init done"
            : (status & kCtrlStatusErrorMask) == kCtrlStatusErrorUcRegion ? "error 0x4: the UC region is refused"
            : status ? "nonzero status failed the init/error rule" : "no answer in the bounded 100 ms poll");
    coreTrace("after-CTRL_STATUS", rc != 0);
    if (watchdogSeen) return kErrWatchdog;
    if (rc) return rc;
    hw.stage(kStepHwMode, "MVS0 GDSC to hardware mode");
    power.hardwareMode();
    const uint32_t gdsc = ops.rd(kVideoCc + kCcMvs0Gdsc);
    if (!(gdsc & kGdscHwControl) || frameLogging()) hw.note("V3 hardware-mode result %u mvs0-gdsc %08x", unsigned((gdsc & kGdscHwControl) != 0), gdsc);
    if (!(gdsc & kGdscHwControl)) return kErrGdsc;
    return checkFault();
  }
  // The system sleep's collapse and resume come from yzddmr6/onepluspad-2pro-macos 0be515d5 (drivers/soc/video/VideoBringup.h,
  // BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors; UPSTREAM lists the changes).
  // iris_vpu_prepare_pc + SET_REMOTE_STATE(0) + the power-off: the firmware stays.
  int collapse()
  {
    hw.stage(kStepPcPrep, "prepare power collapse");
    bool ready = false;
    for (unsigned attempt = 0; attempt < 10 && !ready; ++attempt) {
      const uint32_t s = ops.rd(kIris + kCtrlStatus);
      const uint32_t wfi = ops.rd(kIris + kTzCpuStatus) & 1u;
      if (s & kCtrlStatusPcReady) {
        ready = true;
        break;
      }
      if (!wfi || !(s & kCtrlStatusIdle)) {   // Linux: "skip power collapse" (-EAGAIN), tried again later
        hw.note("hfi: not idle yet (ctrl %08x, wfi %u): collapse tried again in 100 ms", s, wfi);
        hw.sleepMs(100);
        continue;
      }
      if (send(hfi::pcPrep(tx, ids), "SYS_PC_PREP")) return kErrHfi;
      uint32_t ctrl = 0, tz = 0;
      const uint64_t start = hw.nowUs();
      const bool pc = ops.poll(kIris + kCtrlStatus, kCtrlStatusPcReady, kCtrlStatusPcReady, kPcPollUs, kPcStepUs, &ctrl);
      const bool asleep = pc && ops.poll(kIris + kTzCpuStatus, 1, 1, kPcPollUs, kPcStepUs, &tz);
      ready = pc && asleep;
      if (!ready) {   // the register values are the evidence of kErrPc
        hw.note("hfi: no power collapse: PC_READY %u WFI %u ctrl %08x tz %08x elapsed %llu us", unsigned(pc), unsigned(asleep),
                ctrl, tz, (unsigned long long)(hw.nowUs() - start));
        break;
      }
    }
    if (!ready) return kErrPc;
    coreTrace("PC-ready");   // samples the watchdog bit
    if (const int rc = checkFault()) return rc;
    if (watchdogSeen) return kErrWatchdog;
    hw.stage(kStepRemoteSuspend, "SET_REMOTE_STATE(0, 0)");
    if (hw.scmRemoteState(kRemoteStateSuspend)) return kErrScm;
    hw.stage(kStepCollapsed, "power off (the firmware stays in the carveout)");
    if (const int rc = off()) return rc;
    ++rep.collapses;
    return kOk;
  }
  // iris_hfi_pm_resume: on, SET_REMOTE_STATE(1), the boot words, hardware mode, interframe power collapse.
  int resume(bool *powerOnly = nullptr)
  {
    if (powerOnly) *powerOnly = true;
    hw.stage(kStepResume, "resume: power on");
    if (const int rc = on()) return rc;
    if (powerOnly) *powerOnly = false;
    hw.stage(kStepRemoteResume, "SET_REMOTE_STATE(1, 0)");
    if (hw.scmRemoteState(kRemoteStateResume)) return kErrScm;
    hw.stage(kStepReboot, "the boot words again (no PAS: the firmware stayed)");
    if (const int rc = bootCore()) return rc;
    return send(hfi::interframePowerCollapse(tx, ids), "INTRA_FRAME_POWER_COLLAPSE");
  }
  // kErrPc: the firmware is busy and the core was left as it was (Linux -EAGAIN). Any other error is the core's failure, and
  // the caller stops it (controlledStop).
  int suspendResident()
  {
    if (!firstHfi || !fst.loaded || residentCollapsed || quarantineReason || !life.serves(life.generation)) return kOk;
    const int rc = collapse();
    residentCollapsed = rc == kOk;
    return rc;
  }
  int resumeResident()
  {
    if (!residentCollapsed) return kOk;
    bool powerOnly = false;
    int rc = resume(&powerOnly);
    if (!rc) {
      // No translation of before the collapse survives in either context bank.
      hw.barrier();
      if (!vsmmu::tlbSync(ops, plan.cb()) || (pixelRouted.bank && !vsmmu::tlbSync(ops, pixelPlan.cb()))) rc = kErrSmmu;
    }
    if (rc) {   // the core's failure, unless power-on refused before remote resume on an idle collapsed core
      if (powerOnly && !arenasLive() && !pst.on && pst.offVerified && !pst.railsUp && !pst.busOn) return rc;
      quarantine(rc);
      if (!coreFault) coreFault = rc;
      return rc;
    }
    residentCollapsed = false;
    return kOk;
  }
  int bootSession(SessionMemory &session)
  {
    sessionRefused = iovaRefused = false;
    if (!life.mayStart()) {
      sessionRefused = true;
      return quarantineReason ? quarantineReason : kErrHfi;
    }
    if (const int rc = smmuPlan(true)) return v3fail(kStepSmmuPlan, rc, &session);
    // After a stop the UC region and the tables are still here and serve again. Not when they were made for two banks and this
    // plan found only one: smmuSetup takes the pixel table's presence as the two-bank arrangement.
    if (dmaHeld && dma.pixel.cpu && !dma.wantPixel) {
      hw.dmaFree(dma);
      dmaHeld = false;
      mem.uc = nullptr;
    }
    if (!prepareSession(session)) {
      rep.failedStep = kStepSmmuTables;
      return kErrNoMemory;
    }
    if (frameLogging()) hw.note("V3 evidence contract vid-v3b: S1 lifecycle; c5 power/PAS and HFI unchanged");
    power.traceOff = true;
    int rc = smmuSetup(&session);
    phase("memory-prepared", rc);
    if (rc) return v3fail(rep.failedStep, rc, &session);
    rc = on();
    phase("power-on", rc);
    if (rc || frameLogging()) powerTrace();
    if (rc) {
      if (!routed.bank && !routed.group[0] && !routed.group[1] && !pixelRouted.bank && !pixelRouted.group[1] &&
          !fst.loaded && !fst.initDone && !pst.on && (!pst.ccConfigured || pst.offVerified) && !pst.railsUp && !pst.busOn) {
        (void)session::unmapLayout(tables, session.layout, &dma.pixel);
        arenaIova.releaseLayout(session.layout);
        hw.arenaFree(session.arena, true);
        arenaReleased(session.layout.base);
        plan = pixelPlan = vsmmu::Plan{};
        sessionRefused = true;
        return fail(pst.failedStep, rc);
      }
      return v3fail(pst.failedStep, rc, &session);
    }
    coreTrace("after-power");
    if (watchdogSeen) return v3fail(kStepBoot, kErrWatchdog, &session);
    rc = smmuApply();
    phase("S1-apply", rc);
    if (rc) return v3fail(rep.failedStep, rc, &session);
    if ((rc = firmware.load())) return v3fail(fst.failedStep, rc);
    coreTrace("after-PAS");
    if (watchdogSeen) return v3fail(kStepBoot, kErrWatchdog, &session);
    if ((rc = bootCore())) return v3fail(kStepCtrlStatus, rc, &session);
    hw.stage(kStepHfiSend, "SYS_INIT, IMAGE_VERSION, INTRA_FRAME_POWER_COLLAPSE");
    const uint64_t t0 = hw.nowUs();
    if ((rc = send(hfi::sysInit(tx, ids), "SYS_INIT (+7 UBWC properties)")) || (rc = send(hfi::imageVersion(tx, ids), "IMAGE_VERSION")) ||
        (rc = send(hfi::interframePowerCollapse(tx, ids), "INTRA_FRAME_POWER_COLLAPSE")))
      return v3fail(kStepHfiSend, rc, &session);
    hw.stage(kStepHfiWait, "the answers (1 s)");
    hfi::Reply r;
    if ((rc = waitFor(true, true, r, kHfiResponseMs))) return v3fail(kStepHfiWait, rc, &session);
    rep.handshakeUs = hw.nowUs() - t0;
    if (frameLogging()) hw.note("hfi: INIT answered with success after %llu us (%u messages, %u packets)", (unsigned long long)rep.handshakeUs, r.headers,
            r.packets);
    if ((rc = checkFault())) return v3fail(kStepHfiWait, rc, &session);
    firstHfi = true;
    life.started();
    if (frameLogging()) hw.note("V3 first-HFI PASS: INIT success version received cmd-consumed %u doorbells %u fsr %08x watchdog %u",
            mem.ld(hfi::qhdr(hfi::kCmdq) + hfi::kQRead), doorbells, rep.fsr, unsigned(watchdogSeen != 0));
    hw.note("V5 native core ready: firmware %s", rep.versionText);
    return kOk;
  }
};

}  // namespace pianovideo
