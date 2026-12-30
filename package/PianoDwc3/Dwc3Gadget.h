// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// Upstream portions and adaptations are recorded in UPSTREAM.hardening-1228.
// A minimal DWC3 device-mode (gadget) core for the piano debug channel: one event buffer, EP0 control transfers (chapter 9 and
// the CDC-ACM class requests), and one bulk IN + one bulk OUT transfer in flight per ACM port; optionally a CDC-NCM network
// function (NCM class requests, its alternate setting, notifications, multi-slot NTB16 rings). Polled, single-threaded:
// every method runs on the caller's one USB thread. Written for UniXNU-piano from the DWC3 programming model (Dwc3Regs.h); the
// takeover order and the piano-specific quirks follow Project-SunUEFI's piano driver (BSD-2-Clause-Patent, see UPSTREAM).
//
// Portable and header-only: the kernel (PianoDwc3.cpp) and the host test (tests/usb_gadget_host.cpp) instantiate it with their
// own Hal:
//   uint32_t rd(uint32_t off); void wr(uint32_t off, uint32_t v);   core registers (offsets of Dwc3Regs.h)
//   void barrier();                                                 complete DMA-memory stores/loads against MMIO (dsb sy)
//   void udelay(unsigned us);
//   uint64_t nowUs();                                               a monotonic clock (the EP0 and NTB IN watchdogs, snapshots)
//   uint8_t *dma(); uint64_t dmaPhys();                             the DMA region of Layout (CPU / device view)
//   void dmaPublish(uint32_t off, uint32_t len);                    clean CPU stores before device ownership
//   void dmaAcquire(uint32_t off, uint32_t len);                    invalidate before CPU consumption (or before a device write)
//   unsigned txFill(unsigned port, uint8_t *dst, unsigned cap);     bytes to send on the port's bulk IN (0: nothing)
//   unsigned rxSpace(unsigned port);                                room for bulk OUT data
//   void rxData(unsigned port, const uint8_t *src, unsigned len);
//   void lineState(unsigned port, uint16_t state);                  SET_CONTROL_LINE_STATE (bit 0 DTR, bit 1 RTS)
//   void note(const char *fmt, ...);                                diagnostics
// and for the network function (bind(..., net = true); never called without it):
//   unsigned netTxNext(uint8_t *dst, unsigned room);                the next frame to the host into dst if it has at most room
//                                                                   bytes (it stays queued otherwise); its length, 0 for none
//   unsigned netRxSpace();                                          room for frames from the host (reserve one NTB per posted OUT)
//   bool netRxFrame(const uint8_t *src, unsigned len);              one frame from the host (false: no room, dropped)
//   void netRxDone();                                               after the frames of one NTB
//   void netLink(bool up, uint32_t bitsPerSecond);                  the host selected the data interface's alternate 1 (or left it)
#pragma once
#include "DmaCache.h"
#include "Dwc3Regs.h"
#include "UsbDescriptors.h"
#include "Ncm.h"
#include "TxFifoPlan.h"

namespace pianousb {

// EP0 OUT/IN, then per port and for the network function (the fifth slot): (unused OUT), notify IN, bulk OUT, bulk IN.
constexpr unsigned kPhys = 2 + 4 * (kPorts + 1);
constexpr unsigned kNetNotifyPhys = physOf(kNetNotifyEp, true), kNetOutPhys = physOf(kNetBulkEp, false),
                   kNetInPhys = physOf(kNetBulkEp, true);
static_assert(kNetInPhys < kPhys, "physical endpoints");
// The network function's IN endpoints (7, 8) are the highest: a core needs this many IN endpoints for it.
constexpr unsigned kNetInEndpoints = kNetBulkEp + 1u;

// One physically contiguous arena. A connected NCM ring has eight segments.
// Each holds a data TRB, optional ZLP, and a Link TRB to the next segment.
// Up to four 64 KiB NTBs can be queued per direction. The remaining segments
// keep descriptor reuse away from the controller's current position.
struct Layout {
  static constexpr uint32_t kEvents = 0x0000, kEventBytes = 0x1000;
  static constexpr uint32_t kTrbs = kEvents + kEventBytes, kTrbBytes = 16;
  static constexpr uint32_t kEpTrbs = 16, kEpTrbBytes = kEpTrbs * kTrbBytes;
  static constexpr unsigned kNetSlots = 4, kNetSegments = 8;
  static constexpr uint32_t kNetRingBytes = kNetSegments * kDmaIsolation;
  static constexpr uint32_t kNetOutRing = kTrbs + kPhys * kEpTrbBytes;
  static constexpr uint32_t kNetInRing = kNetOutRing + kNetRingBytes;
  static constexpr uint32_t kSetup = 0x3000, kZero = kSetup + kDmaIsolation;
  static constexpr uint32_t kEp0 = 0x4000, kEp0Bytes = 0x1000;
  static constexpr uint32_t kPortBase = kEp0 + kEp0Bytes, kPortStride = 0x6000;
  static constexpr uint32_t kInOff = 0, kInBytes = 0x4000;
  static constexpr uint32_t kOutOff = kInBytes, kOutBytes = 0x1000;
  static constexpr uint32_t kNetNotify = kPortBase + kPorts * kPortStride;
  static constexpr uint32_t kNetIn = kNetNotify + 0x1000, kNetOut = kNetIn + kNetSlots * ncm::kNtbMax;
  static constexpr uint32_t kBytes = kNetOut + kNetSlots * ncm::kNtbMax;

  static constexpr uint32_t portOff(unsigned p) { return kPortBase + p * kPortStride; }
  static constexpr uint32_t epTrb(unsigned phys) { return kTrbs + kEpTrbBytes * phys; }
  static constexpr uint32_t netTrb(unsigned phys, unsigned segment = 0)
  {
    return (phys == kNetInPhys ? kNetInRing : kNetOutRing) + segment * kDmaIsolation;
  }
  static constexpr uint32_t netBuffer(unsigned phys, unsigned segment)
  {
    return (phys == kNetInPhys ? kNetIn : kNetOut) + (segment % kNetSlots) * ncm::kNtbMax;
  }
};
static_assert(Layout::kNetInRing + Layout::kNetRingBytes <= Layout::kSetup &&
              Layout::kZero + kDmaIsolation <= Layout::kEp0 &&
              Layout::kOutOff + Layout::kOutBytes <= Layout::kPortStride, "disjoint DMA regions");
static_assert((Layout::kEventBytes | Layout::kEpTrbBytes | Layout::kSetup | Layout::kEp0 |
               Layout::kPortStride | Layout::kInBytes | Layout::kOutBytes | Layout::kNetNotify |
               Layout::kNetIn | ncm::kNtbMax) % kDmaIsolation == 0, "DMA cache line isolation");
static_assert(ncm::kFrameQueueBytes >= Layout::kNetSlots * ncm::kNtbMax, "space to reserve every OUT slot");
static_assert(ncm::kNtbMax % 1024 == 0 && Layout::kBytes % 4096 == 0, "NTB OUT and arena alignment");
static_assert(Layout::kNetSegments >= 2 * Layout::kNetSlots && Layout::kNetSegments % Layout::kNetSlots == 0,
              "descriptor and buffer ring alignment");

struct GadgetStats {
  uint32_t events, deviceEvents, resets, connects, disconnects, linkChanges, erratic, overflows, unknown;
  uint32_t setups, stalls, cmdErrors, cmdTimeouts, startErrors, stale, ep0Timeouts, reconnects;
  uint32_t inTransfers, outTransfers;
  uint64_t inBytes, outBytes;
  uint32_t lastSetupLo, lastSetupHi, lastCmdFailure;
  uint8_t speed, address, configuration, linkState;
  // EP0 back to its SETUP phase the controller's way (USB-WEDGE.md): SET STALL for a stage the core still owes; commands not issued
  // while the gadget is wedged; the controller recoveries (RUN_STOP off, DCTL.CSFTRST, device side again) and the wedges behind them.
  uint32_t ep0Resyncs, cmdSkipped, wedges, recoveries;
  // tick()'s reconnect of a suspended link that never configured (REA-pad2-dwc3-nohost): attempts, those whose soft disconnect/connect
  // did not go through (the USB thread then recovers the controller), and the attempts after which the host did configure the device.
  uint32_t suspReconnects, suspReconnectFailed, suspRecovered;
  // The NTB IN watchdog (netPump): transfers to the host it ended because the host completed none for kNetInStuckUs on a live link,
  // and CDC-NCM carrier pulses queued after consecutive timeouts to wake a host bulk IN poller that stopped submitting IN tokens.
  uint32_t netInTimeouts, netInLinkPulses;
  // The watchdog's last step (netInReconnect): soft disconnects and connects because the pulses brought no completed NTB IN, and those
  // after which the host completed one.
  uint32_t netInReconnects, netInRecovered;
};

template <class Hal>
class Gadget {
public:
  GadgetStats stats;
  ncm::NetStats netStats;   // the network function's counters (kept across bus resets)
  uint16_t lineState[kPorts];
  uint8_t lineCoding[kPorts][7];

  // traceEvents: how many events after each bus reset are logged one by one (with the EP0 state), 0 for none. net: the CDC-NCM
  // function after the ports (piano-usb-net=1); without it the device is the ACM-only one, descriptors and behaviour unchanged.
  void bind(Hal *hal, unsigned ports, uint16_t product, uint32_t traceEvents = 0, bool net = false)
  {
    h = hal;
    portCount = ports < 1 ? 1 : ports > kPorts ? kPorts : ports;
    productId = product;
    traceLimit = traceEvents;
    netOn = net;
    ringReady = false;
    wedged_ = false;
    wedgeWhy = "";
    wedgeInfo = 0;
    noProgress = 0;
    setupPending = false;
    fifoPlan = TxFifoPlan{};
    netStats = ncm::NetStats{};
    netStats.ntbInSize = ncm::kNtbMax;
    netAlt = 0;
    netReconnectForget();   // a takeover (a wake's too) starts the counters over: no attempt of before is theirs
    for (unsigned p = 0; p < kPorts; ++p) {
      static const uint8_t k115200[7] = {0x00, 0xc2, 0x01, 0x00, 0, 0, 8};   // 115200 8N1 (only reported, never used)
      for (unsigned i = 0; i < 7; ++i) lineCoding[p][i] = k115200[i];
      lineState[p] = 0;
    }
  }
  unsigned ports() const { return portCount; }
  bool net() const { return netOn; }
  bool configured() const { return stats.configuration == 1; }
  bool netLinkUp() const { return netOn && configured() && netAlt == 1; }
  unsigned interfaces() const { return 2 * portCount + (netOn ? 2 : 0); }
  // TX FIFO sizes written by initDevice() (the network function's; planTxFifos), before the core runs.
  void setTxFifoPlan(const TxFifoPlan &plan) { fifoPlan = plan; }

  // GCTL reads the device role. Every method that touches a device register (DCTL, DSTS, DCFG, the endpoint commands) asks first
  // and touches nothing when it does not: the role switch is the caller's (UsbCold.h's toDevice: the xHCI halted, PRTCAPDIR, then
  // the device side's soft reset). A device soft reset or an endpoint started in the host role is what hung C6
  // (docs/forensics-2026-11-11.md section 7.6).
  bool deviceRole() { return dwc3::roleOf(h->rd(dwc3::GCTL)) == dwc3::ROLE_DEVICE; }

  // DCTL.CSFTRST with both PHY interfaces awake (a soft reset needs their clocks; the firmware's USB shutdown can leave the
  // UTMI side in suspend). dwc31: DWC_usb31/32 (GSNPSID 0x3331/0x3332): 20 ms steps up to 200 ms, then 50 ms settling. Only in the
  // device role (false, nothing written, otherwise).
  bool softReset(bool dwc31, uint32_t *waitedUs)
  {
    using namespace dwc3;
    *waitedUs = 0;
    if (!deviceRole()) {
      h->note("soft reset refused: GCTL %08x is not the device role (no device register is touched)", h->rd(GCTL));
      return false;
    }
    wakePhy();
    h->udelay(1000);
    const uint32_t dctl = h->rd(DCTL);
    if (!(dctl & DCTL_CSFTRST)) h->wr(DCTL, (dctl & ~(DCTL_RUN_STOP | DCTL_ULSTCHNGREQ_MASK)) | DCTL_CSFTRST);
    const uint32_t step = dwc31 ? 20000 : 10, limit = dwc31 ? 200000 : 100000;
    uint32_t waited = 0;
    while (h->rd(DCTL) & DCTL_CSFTRST) {
      if (waited >= limit) { *waitedUs = waited; return false; }
      h->udelay(step);
      waited += step;
    }
    if (dwc31) h->udelay(50000);
    wakePhy();
    *waitedUs = waited;
    return true;
  }

  // Device mode, high (or full) speed only: event buffer, EP0 and the transfer resources. The core must be halted.
  bool init()
  {
    using namespace dwc3;
    if (!deviceRole()) return false;
    wedged_ = false;   // after a core soft reset (the takeover, recover()): no command of before is active any more
    uint8_t *m = h->dma();
    __builtin_memset(m + Layout::kEvents, 0, Layout::kEventBytes);
    __builtin_memset(m + Layout::kTrbs, 0, Layout::kSetup - Layout::kTrbs);
    h->dmaPublish(Layout::kEvents, Layout::kSetup - Layout::kEvents);
    const uint64_t ring = h->dmaPhys() + Layout::kEvents;
    h->barrier();
    h->wr(GEVNTADRLO, uint32_t(ring));
    h->wr(GEVNTADRHI, uint32_t(ring >> 32));
    h->wr(GEVNTSIZ, GEVNTSIZ_INTMASK | Layout::kEventBytes);   // polled: the line stays quiet, events are still written
    const uint32_t count = h->rd(GEVNTCOUNT) & GEVNTCOUNT_BYTES;
    if (count) h->wr(GEVNTCOUNT, count);
    ringPos = 0;
    ringReady = true;
    return initDevice();
  }

  // The device side again (speed, EP0, transfer resources) with the event buffer as it is: after init(), and for a reconnect (the
  // core keeps its event write position, as Linux relies on when it toggles RUN_STOP). The core must already be in the device
  // role (false, no device register touched, otherwise): switching it here, after the soft reset, left C6's host state in place.
  bool initDevice()
  {
    using namespace dwc3;
    const uint32_t gctl = h->rd(GCTL);
    if (roleOf(gctl) != ROLE_DEVICE) {
      h->note("device init refused: GCTL %08x is not the device role (no device register is touched)", gctl);
      return false;
    }
    h->wr(GCTL, gctl | GCTL_DSBLCLKGTNG);
    h->wr(DCFG, (h->rd(DCFG) & ~(DCFG_DEVSPD_MASK | DCFG_DEVADDR_MASK | DCFG_NUMP_MASK | DCFG_LPM_CAP)) | DCFG_SPEED_HS | dcfgNump(16));
    for (unsigned i = 0; i < kPhys; ++i) ep[i] = EpState{};
    for (NetRing &ring : netRing) ring = {};
    netAlt = netAltNew = 0;
    netNotifyPending = 0;
    netWatchStart();
    reconnectCut = false;
    pendNetAlt = false;
    phase = kIdle;
    setupPending = false;
    ep0Paused = false;
    noProgress = 0;
    resyncNotes = 0;
    ep0Mps = 64;
    highSpeed = true;
    setupNotes = 0;
    stats = GadgetStats{};
    traceBudget = traceLimit;
    recentPos = 0;
    ep0Since = lastSetupUs = h->nowUs();
    lastSnapshot = 0;
    snapshots = 0;
    if (!cmd(0, CMD_DEPSTARTCFG, 0, 0, 0, nullptr)) return false;
    for (unsigned phys = 0; phys < 2; ++phys)
      if (!configureEp(phys, EP_CONTROL, ep0Mps, DEPCFG_ACTION_INIT, 0) || !cmd(phys, CMD_SETTRANSFRESOURCE, 1, 0, 0, nullptr)) return false;
    for (unsigned phys = 2; phys < 2 + 4 * portCount; ++phys)
      if (!cmd(phys, CMD_SETTRANSFRESOURCE, 1, 0, 0, nullptr)) return false;
    if (netOn)
      for (unsigned phys = kNetNotifyPhys; phys <= kNetInPhys; ++phys)
        if (!cmd(phys, CMD_SETTRANSFRESOURCE, 1, 0, 0, nullptr)) return false;
    for (unsigned n = 1; n < fifoPlan.fifos; ++n)   // the core is halted and no IN endpoint is enabled
      if (fifoPlan.value[n]) h->wr(GTXFIFOSIZ0 + 4 * n, fifoPlan.value[n]);
    h->wr(DALEPENA, 3);
    h->wr(DEVTEN, DEVTEN_DISCONN | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG | DEVTEN_WAKEUP | DEVTEN_ERRTICERR |
                      DEVTEN_OVERFLOW);
    return true;
  }

  // Arm the first SETUP, then RUN_STOP (only in the device role). waitMs bounds the wait for DSTS.DEVCTRLHLT to clear.
  bool run(unsigned waitMs)
  {
    using namespace dwc3;
    if (!deviceRole()) {
      h->note("run refused: GCTL %08x is not the device role (no device register is touched)", h->rd(GCTL));
      return false;
    }
    if (!armSetup()) return false;
    h->wr(DCTL, (h->rd(DCTL) & ~(DCTL_U1U2_MASK | DCTL_ULSTCHNGREQ_MASK | DCTL_TSTCTRL_MASK)) | DCTL_RUN_STOP);
    for (unsigned i = 0; i < waitMs * 10; ++i) {
      if (!(h->rd(DSTS) & DSTS_DEVCTRLHLT)) return true;
      h->udelay(100);
    }
    return !(h->rd(DSTS) & DSTS_DEVCTRLHLT);
  }

  // RUN_STOP off, then wait for the halt (true when halted). Outside the device role nothing is touched (false).
  bool halt(unsigned waitMs)
  {
    using namespace dwc3;
    if (!deviceRole()) return false;
    const uint32_t dctl = h->rd(DCTL);
    if (dctl & DCTL_CSFTRST) return false;
    h->wr(DCTL, dctl & ~DCTL_RUN_STOP);
    for (unsigned i = 0; i < waitMs * 10; ++i) {
      // The controller can wait for software to acknowledge events before halting. While quiesce() stops a running device they are
      // served too: EP0 stays in service up to the halt (Linux dwc3_gadget_soft_disconnect).
      drainEvents(stopping);
      if (h->rd(DSTS) & DSTS_DEVCTRLHLT) return true;
      h->udelay(100);
    }
    return (h->rd(DSTS) & DSTS_DEVCTRLHLT) != 0;
  }

  // Process the pending events. Only halt or soft reset can consume bytes after a fault.
  unsigned poll() { return ringReady && !wedged_ ? drainEvents(true) : 0; }

  // Keep one bulk OUT and one bulk IN transfer queued per port while configured.
  void pump()
  {
    if (!configured() || wedged_) return;
    if (busSuspended()) {
      netPaused = true;
      return;
    }
    for (unsigned p = 0; p < portCount; ++p) {
      const unsigned out = physOf(bulkEp(p), false), in = physOf(bulkEp(p), true);
      // One packet per OUT transfer, as Linux drivers/usb/gadget/function/u_serial.c: the host's cdc_acm sends no zero-length packet
      // after a write that ends on a packet boundary, so a longer transfer would hold those bytes until the host's next write.
      if (!ep[out].busy && ep[out].configured && h->rxSpace(p) >= ep[out].mps)
        startXfer(out, Layout::portOff(p) + Layout::kOutOff, ep[out].mps, dwc3::TRBCTL_NORMAL, false);
      if (wedged_) return;
      if (!ep[in].busy && ep[in].configured) {
        const unsigned n = h->txFill(p, h->dma() + Layout::portOff(p) + Layout::kInOff, Layout::kInBytes);
        // A transfer ending on a packet boundary gets a zero-length packet, so the host's read completes now.
        if (n) startXfer(in, Layout::portOff(p) + Layout::kInOff, n, dwc3::TRBCTL_NORMAL, n % ep[in].mps == 0);
      }
      if (wedged_) return;
    }
    if (netOn) netPump();
  }

  bool inBusy(unsigned port) const { return ep[physOf(bulkEp(port), true)].busy; }
  // The port's bulk IN bytes that may not have reached the host: the transfer in flight now, plus those a bus reset or an
  // unconfigure ended unfinished since the last call (which clears them). PianoDwc3's console resumes behind them.
  unsigned takeInUnconfirmed(unsigned port)
  {
    const unsigned in = physOf(bulkEp(port), true);
    const unsigned n = inEnded[port] + (ep[in].busy ? ep[in].posted : 0u);
    inEnded[port] = 0;
    return n;
  }
  // A control transfer past its SETUP (data or status stage): the host is waiting for us (UsbIdle.h keeps the loop fast).
  bool ep0Active() const { return phase == kData || phase == kWaitStatus || phase == kStatus; }

  // Call from the poll loop. EP0 watchdog: a control transfer that has not moved for 1 s (no event for its data or status
  // stage; a host that gave up on it, typically a request it sent while the system was frozen with the gadget kept) is logged
  // with the whole EP0 state and left the controller's way: its TRB ended, SET STALL on EP0, SETUP armed (restartControl), so the
  // core's own control state machine is back in its SETUP phase and the host's next request lands. Arming SETUP alone left the
  // core owing that stage: no SETUP completed any more (energy-e4 after wake 2, USB-WEDGE.md). While a host is attached but has
  // not configured the device: a snapshot every 2 s (at most 30 per bus reset). Nothing while wedged (the USB thread recovers).
  //
  // reconnectOk false: the controller is not the gadget's to touch now (system sleep kept, a hand-off), so the suspended-link
  // reconnect below does not run. A halted core (RUN_STOP off) never gets one either.
  void tick(bool reconnectOk = true) { tick(reconnectOk, [] { return true; }); }

  template <class BeforeReconnect> void tick(bool reconnectOk, BeforeReconnect beforeReconnect)
  {
    tick(reconnectOk, beforeReconnect, [] { return false; });
  }

  // pause: a system sleep asks for this thread now (asked between a reconnect's stages, as in recover()).
  template <class BeforeReconnect, class Pause> void tick(bool reconnectOk, BeforeReconnect beforeReconnect, Pause pause)
  {
    if (reconnectCut && !wedged_) {   // the sleep that cut a reconnect was overtaken by a wake: the core is halted still
      if (reconnectOk && beforeReconnect()) reconnectHalted(pause);
      return;
    }
    if (!stats.connects || wedged_ || phase == kIdle) return;
    const uint64_t now = h->nowUs();
    if (suspOutstanding && configured()) {   // the host enumerated again after one of the reconnects below
      suspOutstanding = false;
      suspRetries = 0;
      ++stats.suspRecovered;
      h->note("suspended link: the host configured the device after the reconnect (%u attempts, %u recovered)", stats.suspReconnects,
              stats.suspRecovered);
    }
    if (busSuspended()) {
      ep0Paused = true;
      suspendedReconnect(now, reconnectOk, beforeReconnect, pause);
      return;
    }
    suspNotConfigured = false;
    if (ep0Paused) {
      ep0Since = lastSetupUs = now;
      ep0Paused = false;
    }
    if (ep0Active() && now - ep0Since > 1000000) {
      ++stats.ep0Timeouts;
      snapshot("EP0 stuck 1 s: stall and SETUP again");
      restartControl();
      if (++noProgress >= kNoProgressMax)
        markWedged("EP0: no control transfer completed across several recoveries (a silent wedge)", noProgress);
      return;
    } else if (phase == kSetup && !ep[0].busy && now - ep0Since > 100000) {
      snapshot("SETUP not armed: arming");
      armSetup();
    }
    if (!configured() && snapshots < 30 && now - lastSnapshot > 2000000) {
      lastSnapshot = now;
      ++snapshots;
      snapshot("not configured yet");
    }
    // A host that asked for something, then nothing for 10 s, and never configured us: disconnect and connect again (at
    // most 3 times), so it enumerates once more and the trace shows whether it stops at the same request.
    if (reconnectOk && stats.setups && !configured() && phase == kSetup && ep[0].busy && now - lastSetupUs > 10000000 &&
        reconnects < 3 && beforeReconnect()) {
      ++reconnects;
      stats.reconnects = reconnects;
      snapshot("no request for 10 s and not configured: soft disconnect, connect again");
      reconnect(pause);
    }
    // The NTB IN watchdog asked (netPump). Only on a session a host drives (configured, the link ON) with EP0 between control
    // transfers, so never inside a SET_CONFIGURATION or SET_INTERFACE; the ask waits for EP0.
    if (reconnectOk && netReconnectReady() && beforeReconnect()) {
      const unsigned late = poll();   // what the core reported up to the drain: a completed NTB IN or a control request ends the ask
      if (netReconnectReady()) netInReconnect(pause);
      else if (late) pump();   // their events are taken: no interrupt comes for them any more
    }
  }

  // A host on the bus: a bus reset or a connection since the last disconnect.
  bool hostThere() const { return stats.connects && phase != kIdle; }
  // When tick() or the NTB IN watchdog has something to do by the clock alone (nowUs()'s time, 0: never): everything else follows an
  // event. Asked after a pass. From onepluspad-2pro-macos a5be2fe9 (BSD-2-Clause-Patent), with this gadget's two reconnects.
  uint64_t tickDueUs()
  {
    if (reconnectCut && !wedged_) return h->nowUs() + 1;
    if (!hostThere() || wedged_) return 0;
    uint64_t due = 0;
    const auto earliest = [&due](uint64_t t) { if (!due || t < due) due = t; };
    if (busSuspended()) {
      if (!suspNotConfigured) return 0;
      due = suspNotConfiguredSince + kSuspNotConfiguredUs;
      if (due < suspNextUs) due = suspNextUs;
      if (suspTimes >= kSuspMaxPerMinute && due < suspTime[suspTimePos] + kSuspWindowUs) due = suspTime[suspTimePos] + kSuspWindowUs;
      return due;
    }
    if (netAlt == 1 && ringFor(kNetInPhys).count) earliest(netInArmedUs + kNetInStuckUs);
    if (ep0Active()) earliest(ep0Since + 1000001);
    if (phase == kSetup && !ep[0].busy) earliest(ep0Since + 100001);
    if (!configured() && snapshots < 30) earliest(lastSnapshot + 2000001);
    if (stats.setups && !configured() && phase == kSetup && ep[0].busy && reconnects < 3) earliest(lastSetupUs + 10000001);
    return due;
  }

  // A host drives the bus now: the device role, RUN_STOP on, the device configured and the link ON (L0). A host that is gone leaves
  // no such link: without SOFs the core suspends within 3 ms (state 3), the VBUS/session override held or not. UsbcPresence.h's
  // follower never ends a session for which this holds (a stale USB-C detach).
  bool sessionLive()
  {
    using namespace dwc3;
    if (!configured() || wedged_ || !deviceRole()) return false;
    return (h->rd(DCTL) & DCTL_RUN_STOP) && dstsLinkState(h->rd(DSTS)) == 0;
  }
  // For the USB-C follower: sessionLive(), or the gap the NTB IN watchdog's own reconnect made in such a session. A detach report held
  // back because a host drove the bus is no truer for our having dropped that host's configuration. The host has the time a host that
  // stops asking has (kEnumerateUs); a port that is really empty is acted on after it.
  bool hostDrives()
  {
    if (sessionLive() || reconnectCut) return true;
    return netInAwaitRead && !configured() && !wedged_ && phase != kIdle && h->nowUs() - restartedUs < kEnumerateUs;
  }

  // A USB-C detach UCSI confirmed is over (UsbcPresence.h; onepluspad-2pro-macos 3a7ddf2 followPort, BSD-2-Clause-Patent): the
  // reconnect watchdog starts over, its budget and its 10 s, so a partner that spent it does not leave the next one without it, and
  // it does not act on the session that ended. Nothing of the core is touched.
  void portDetached()
  {
    reconnects = 0;
    netReconnectForget();
    lastSetupUs = h->nowUs();
  }

  // RUN_STOP off, the endpoints and the event buffer set up again, RUN_STOP on (the counters are kept). False: it did not go through
  // (the USB thread takes the soft-reset recovery path). Linux drivers/usb/dwc3/gadget.c, dwc3_gadget_soft_disconnect: the active
  // transfers ended, dwc3_gadget_run_stop(0) (RUN_STOP cleared, DSTS.DEVCTRLHLT awaited while the events are taken); then
  // dwc3_gadget_soft_connect: DCTL.CSFTRST (DWC_usb31 programming guide 4.1.9), the event buffer, EP0, RUN_STOP set. Linux waits for the
  // halt up to 2000 polls of 1 ms; here a halt not seen in 100 ms goes to recover(), whose soft reset does not need it, because a
  // system sleep waits 500 ms for this thread. For the same reason pause() is asked through the gap and around the soft reset: true
  // leaves the core halted, not wedged, for sleepDisconnect(); tick() finishes the reconnect if a wake overtakes that sleep.
  template <class Pause> bool reconnect(Pause pause) { return quiesce() && reconnectHalted(pause); }
  template <class Pause> bool reconnectHalted(Pause pause)
  {
    constexpr uint32_t kGapUs = 300000, kStepUs = 20000;   // long enough for the host to see the detach; the soft reset's own step
    reconnectCut = true;
    for (uint32_t us = 0; us < kGapUs; us += kStepUs) {
      if (pause()) return true;
      h->udelay(kStepUs);
    }
    return sleepConnect(pause);   // initDevice() clears reconnectCut
  }

  // A link in U3/L2 (the host suspended the bus or left its port disabled) with the device NOT configured has no way out by itself:
  // the SETUP-based reconnect in tick() needs a live link, and the pull-up stays asserted for a host that no longer looks (pad2,
  // REA-pad2-dwc3-nohost.md). After kSuspNotConfiguredUs of it, the same bounded reconnect() runs: a soft disconnect and connect, so the
  // host's port detects the device afresh. Bounds: never configured (a configured link in U3 is the host's selective suspend, and the
  // host's resume signalling brings it back); a back-off between attempts (10 s, doubling to 60 s, from the end of the last attempt;
  // the count starts over when the host configures the device); at most kSuspMaxPerMinute attempts in any 60 s. One note per attempt.
  static constexpr uint64_t kSuspNotConfiguredUs = 10000000, kSuspBackoffBaseUs = 10000000, kSuspBackoffMaxUs = 60000000,
                            kSuspWindowUs = 60000000;
  static constexpr unsigned kSuspMaxPerMinute = 3;
  template <class BeforeReconnect, class Pause>
  void suspendedReconnect(uint64_t now, bool reconnectOk, BeforeReconnect beforeReconnect, Pause pause)
  {
    using namespace dwc3;
    if (configured() || !reconnectOk || (h->rd(DSTS) & DSTS_DEVCTRLHLT)) {
      suspNotConfigured = false;
      return;
    }
    if (!suspNotConfigured) {
      suspNotConfigured = true;
      suspNotConfiguredSince = now;
    }
    if (now - suspNotConfiguredSince < kSuspNotConfiguredUs || now < suspNextUs) return;
    // Once N attempts are on record, the oldest of them is the slot the next one replaces.
    if (suspTimes >= kSuspMaxPerMinute && now - suspTime[suspTimePos] < kSuspWindowUs) return;
    if (!beforeReconnect()) return;
    suspTime[suspTimePos] = now;
    suspTimePos = (suspTimePos + 1) % kSuspMaxPerMinute;
    if (suspTimes < kSuspMaxPerMinute) ++suspTimes;
    ++stats.suspReconnects;
    h->note("suspended link, not configured for %u s: soft disconnect, connect again (attempt %u, %u recovered, %u failed; next not "
            "before %u s)", unsigned((now - suspNotConfiguredSince) / 1000000), stats.suspReconnects, stats.suspRecovered,
            stats.suspReconnectFailed, unsigned(suspBackoffUs() / 1000000));
    suspOutstanding = true;
    const bool ok = reconnect(pause);
    if (!ok) ++stats.suspReconnectFailed;
    const uint64_t after = h->nowUs();   // reconnect() waits 300 ms
    suspNextUs = after + suspBackoffUs();
    if (suspRetries < 8) ++suspRetries;
    suspNotConfiguredSince = after;   // and suspNotConfigured stays true: the threshold counts from the attempt
  }

  // The NTB IN watchdog (netPump). When the host completes no queued NTB for kNetInStuckUs on a live link, end the ring and arm
  // fresh NTBs in the same pass (pad2, REA-tx-after-busreset.md): after the Mac's port reset and its re-select of alternate 1
  // its NCM poller stopped reading bulk IN, the armed transfer never completed, busy stayed set and netPump returned on it forever:
  // TX idle, and with it the stall/restart of the frame queue (a restart needs the ring drained, the drain needs a pass past that
  // gate), while RX, gated on its own, went on. Frames in the ended ring are lost. The watch starts over after a
  // suspended link: the host polls only on a live one.
  static constexpr uint64_t kNetInStuckUs = 2000000;
  static constexpr uint32_t kNetLinkPulseMaxStreak = 32;   // streak 2, 4, 8, 16, 32, then at most once every 32 timeouts (64 s)
  // The host that answers neither the fresh NTBs nor the pulses (pad2, 2026-12-30: 256 timeouts in 57 minutes, frames from the Mac
  // still arriving, over only at a reboot): reconnect(), so it enumerates the device again, the console and the user pipe with it.
  // At the ladder's step after the pulses of streak 2 and 4 (that day timeout 8 came 30 s after the first), then after twice as many
  // timeouts each time (8, 16, 32). They count since the last completed NTB IN or enumeration: a host that answers a pulse with
  // SET_INTERFACE 0, 1 and still does not read starts the pulses over, not this. At most kNetReconnectMax in a row, Linux's bound for
  // controller recoveries (DWC3_ERR_RECOVERY_MAX, drivers/usb/dwc3/core.h): a host may select alternate 1 and never read (Linux
  // cdc_ncm with its interface down). After the last one the restarts and the pulses go on. The attempts come back:
  //  - when the host has read, with no timeout between, for as long as it had not before the last attempt (one NTB read after each
  //    enumeration is not that);
  //  - at a USB-C detach, and at a takeover (a wake), whose counters start over;
  //  - at a bus reset, as Linux's count (dwc3_gadget_reset_interrupt), so a new host has them without UCSI. Not one in the kEnumerateUs
  //    after a restart of ours: that is the host's answer to the restart. (Linux's count returns there too, as err_state is NONE
  //    again by then; here a host that never reads would be enumerated again for ever.)
  static constexpr uint32_t kNetReconnectStreak = 8;   // the pulse ladder's third step
  static constexpr unsigned kNetReconnectMax = 3;
  bool netInReconnectDue() const
  {
    return netInReconnectTries < kNetReconnectMax && netInUnread >= kNetReconnectStreak << netInReconnectTries;
  }
  static constexpr uint64_t kEnumerateUs = 10000000;   // tick()'s wait for a host's next request while not configured
  bool netReconnectReady() { return netReconnectAsk && phase == kSetup && ep[0].busy && sessionLive(); }
  void netReconnectForget()
  {
    netInReconnectTries = 0;
    netInAwaitRead = false;
  }
  // The NTB IN watch from its start: a new enumeration.
  void netWatchStart()
  {
    netInTimeoutStreak = netInUnread = 0;
    netReconnectAsk = false;
    netInReadSinceUs = 0;
  }
  template <class Pause> void netInReconnect(Pause pause)
  {
    netReconnectAsk = false;
    netInAwaitRead = true;
    ++netInReconnectTries;
    ++stats.netInReconnects;
    h->note("net: %u NTB IN timeouts in a row, the link pulses did not help: soft disconnect, connect again (attempt %u of %u, %u so far, "
            "%u recovered)", netInUnread, netInReconnectTries, kNetReconnectMax, stats.netInReconnects, stats.netInRecovered);
    reconnect(pause);   // one that does not go through is a wedge: the USB thread recovers the controller
  }

  // A system sleep (UsbSleep.h): RUN_STOP off (the host sees a detach), the endpoints and the address
  // forgotten, the counters kept. sleepConnect() after the wake: what the halt produced drained, the device side set up again,
  // RUN_STOP on (the host enumerates afresh). Together what reconnect() does, without its 300 ms wait (the sleep is the gap).
  // The PHYs are awake and the device's events off before it halts (Linux dwc3_gadget_soft_disconnect, dwc3_gadget_run_stop).
  bool sleepDisconnect()
  {
    if (deviceRole()) {
      wakePhy();
      h->wr(dwc3::DEVTEN, 0);
    }
    return quiesce(250);
  }
  bool sleepConnect() { return sleepConnect([] { return false; }); }
  template <class Pause> bool sleepConnect(Pause pause)
  {
    using namespace dwc3;
    if (!deviceRole()) {
      markWedged("the core did not return to the device role", 0);
      return false;
    }
    if (wedged_) return false;
    if (!(h->rd(DSTS) & DSTS_DEVCTRLHLT)) {
      markWedged("device was not halted at reconnect", h->rd(DSTS));
      return false;
    }
    drainEvents(false);   // old events belong to endpoints that sleepDisconnect() tore down
    if (wedged_) return false;
    const GadgetStats kept = stats;
    const unsigned ip = h->rd(GSNPSID) >> 16;
    uint32_t waited = 0;
    if (reconnectCut && pause()) return true;
    // Every core, as Linux dwc3_gadget_soft_connect: EP0's SETUP transfer, left armed up to the halt, ends here.
    if (!softReset(ip == 0x3331 || ip == 0x3332, &waited)) {
      markWedged("device soft reset timed out at reconnect", waited);
      return false;
    }
    if (reconnectCut && pause()) return true;
    return restartDevice(kept, init());
  }

  // The owner may lend the controller only after its transfers and events retire.
  bool quiesceForHandoff() { return quiesce(); }

  // ------------------------------------------------------------------------------------------- wedged: the controller recovery
  // Wedged: an endpoint command whose CMDACT did not clear (the core still owns it; more commands on top of it are undefined, and
  // with a SETUP waiting for a TRB the core takes no END TRANSFER of any endpoint, so they pile up: energy-e4 after the replug), or
  // EP0 recovered kNoProgressMax times with no control transfer completed in between. From then on no endpoint command is issued;
  // the USB thread runs recover(). The reference's error recovery (Linux dwc3_err_recovery_work: soft disconnect, then soft connect
  // with DCTL.CSFTRST) retires hardware ownership before the gadget can run again.
  static constexpr unsigned kNoProgressMax = 4;
  static constexpr uint32_t kSetupNotes = 48;   // SETUP packets logged one by one after a bus reset
  bool wedged() const { return wedged_; }
  const char *wedgeReason() const { return wedgeWhy; }
  void markWedged(const char *why, uint32_t info)
  {
    if (wedged_) return;
    wedged_ = true;
    wedgeWhy = why;
    wedgeInfo = info;
    ++stats.wedges;
    h->note("wedge %u: %s (%#x): no further endpoint command; the USB thread must reset the controller", stats.wedges, why, info);
  }
  // The recovery (the reference's soft disconnect + soft connect): the software state forgotten as after a disconnect (lines dropped,
  // the link down, the console's unconfirmed bytes counted) without one endpoint command (the soft reset ends every transfer), RUN_STOP
  // off with the events taken while it halts, DCTL.CSFTRST, the event buffer and the device side again, RUN_STOP on: the host sees a
  // detach and enumerates afresh. The counters are kept. False: the soft reset or the restart did not go through (still wedged).
  bool recover(bool dwc31, uint32_t *waitedUs)
  {
    return recover(dwc31, waitedUs, [] { return false; });
  }

  template <class Pause> bool recover(bool dwc31, uint32_t *waitedUs, Pause pause)
  {
    using namespace dwc3;
    *waitedUs = 0;
    if (!deviceRole()) return false;
    wedged_ = true;   // abandon() and the halt issue no command
    abandon();
    halt(100);   // allow the soft reset to retire ownership even if the halt timed out
    const GadgetStats kept = stats;
    // Let system sleep take over between stages, each with its own finite timeout.
    if (pause() || !softReset(dwc31, waitedUs) || pause()) return false;
    const bool ok = init();   // clears wedged_; DEPSTARTCFG, EP0, the transfer resources, the TX FIFO plan
    const bool running = restartDevice(kept, ok && !pause());
    if (running) ++stats.recoveries;
    return running;
  }

  // End the software session before the clock/role-sensitive cold restart.
  void abandonSession() { abandon(); }
  // After a wake (the gadget kept across the freeze): a fresh budget for the event trace and the SETUP notes, so the requests the host
  // sent while the system was frozen (answered late) and their recovery show in the log.
  void traceMore(uint32_t events, uint32_t setups)
  {
    if (traceLimit && traceBudget < events) traceBudget = events < traceLimit ? events : traceLimit;
    if (setupNotes > kSetupNotes - setups) setupNotes = setups > kSetupNotes ? 0 : kSetupNotes - setups;
  }

  void snapshot(const char *why)
  {
    using namespace dwc3;
    const volatile uint32_t *t0 = acquireTrb(0), *t1 = acquireTrb(1);
    h->note("%s: phase %s (%s, status on %u) busy %u/%u since %llu ms; trb0 %08x %08x %08x %08x trb1 %08x %08x %08x %08x;"
            " DEPCMD0 %08x DEPCMD1 %08x DSTS %08x DCFG %08x DALEPENA %08x GEVNTCOUNT %08x; events %u setups %u stalls %u stale %u;"
            " last events %08x %08x %08x %08x %08x %08x",
            why, phaseName(), threeStage ? "3-stage" : "2-stage", statusPhys, ep[0].busy, ep[1].busy,
            (unsigned long long)((h->nowUs() - ep0Since) / 1000), t0[0], t0[1], t0[2], t0[3], t1[0], t1[1], t1[2], t1[3],
            h->rd(depcmdBase(0) + 12), h->rd(depcmdBase(1) + 12), h->rd(DSTS), h->rd(DCFG), h->rd(DALEPENA), h->rd(GEVNTCOUNT),
            stats.events, stats.setups, stats.stalls, stats.stale, recent[(recentPos - 6) & 7], recent[(recentPos - 5) & 7],
            recent[(recentPos - 4) & 7], recent[(recentPos - 3) & 7], recent[(recentPos - 2) & 7], recent[(recentPos - 1) & 7]);
  }

private:
  enum Phase : uint8_t { kIdle, kSetup, kData, kWaitStatus, kStatus };
  enum Kind : uint8_t { kStall, kNoData, kIn, kOut };
  struct Reply { Kind kind; uint16_t len; };
  struct EpState { bool busy, configured, zlp; uint8_t resource; uint16_t mps; uint32_t posted; };
  struct NetSlot { uint32_t length; bool zlp; };
  struct NetRing {
    NetSlot slot[Layout::kNetSegments];
    unsigned head, count;
    bool running;
    unsigned tail() const { return (head + count) % Layout::kNetSegments; }
  };

  Hal *h;
  unsigned portCount;
  uint16_t productId;
  uint32_t ringPos;
  bool ringReady = false;            // the DMA ring belongs to this gadget after init()
  uint32_t traceLimit, traceBudget;   // events still logged one by one since the last bus reset
  uint32_t recent[8] = {};            // the last events, for snapshots
  uint32_t recentPos;
  uint64_t ep0Since, lastSnapshot;    // EP0's last progress; the last periodic snapshot
  uint64_t lastSetupUs;               // the last SETUP packet
  uint32_t snapshots, reconnects = 0;
  bool suspNotConfigured = false;        // the link is suspended with no configuration, since suspNotConfiguredSince (the last attempt, if later)
  uint64_t suspNotConfiguredSince = 0;
  uint64_t suspNextUs = 0;               // the back-off: no suspended-link reconnect before this
  uint64_t suspTime[kSuspMaxPerMinute] = {};   // the last attempts (a ring), for the per-minute bound
  unsigned suspTimes = 0, suspTimePos = 0, suspRetries = 0;
  bool suspOutstanding = false;          // an attempt was made and the host has not configured the device since
  bool wedged_ = false;               // markWedged(): no endpoint command until recover()
  const char *wedgeWhy = "";
  uint32_t wedgeInfo = 0;
  uint32_t noProgress = 0;            // EP0 recoveries (watchdog, a stage the core owed) since the last completed control transfer
  bool setupPending = false;          // a data stage completed with TRBSTS SETUP_PENDING: stall and restart at its status stage
  bool ep0Paused = false;             // restart the control and enumeration watchdog intervals on host resume
  uint32_t resyncNotes = 0;
  EpState ep[kPhys];
  uint32_t inEnded[kPorts] = {};   // takeInUnconfirmed(): bulk IN bytes ended unfinished
  Phase phase;
  bool threeStage, highSpeed;
  uint8_t statusPhys, dataPhys;
  uint16_t ep0Mps;
  uint32_t setupNotes;
  // applied when the status stage completes
  bool pendAddress, pendConfig;
  uint8_t newAddress, newConfig;
  int pendLinePort;
  uint16_t pendLineValue;
  // OUT data stage target (kNetSlot: a network function request)
  int outPort;
  uint8_t outRequest;
  // the network function
  bool netOn;
  NetRing netRing[2] = {};
  TxFifoPlan fifoPlan;
  uint8_t netAlt, netAltNew;   // the data interface's alternate setting; the one SET_INTERFACE asked for (after its status stage)
  bool pendNetAlt;
  uint8_t netNotifyPending;    // kNotifyDisconnect / kNotifySpeed / kNotifyConnect still to send
  uint16_t netSeq;             // wSequence of the next NTB to the host
  uint64_t netInArmedUs = 0;   // the NTB IN watchdog: when the transfer in flight was armed (or when its watch started over)
  uint32_t netInTimeoutStreak = 0;   // consecutive NTB IN timeouts with no bulk IN completion since the last reset/alt/completion
  uint32_t netInUnread = 0;          // NTB IN timeouts since the last completed one or enumeration: SET_INTERFACE does not clear it
  bool netPaused = false;      //   the link was suspended since the last netPump: the watch starts over
  unsigned netInReconnectTries = 0;   // netInReconnect() in a row (netReconnectForget() and netComplete() give them back); kept across a new enumeration
  bool netReconnectAsk = false;       // a timeout reached netInReconnectDue(): for tick(), until it may, the host reads or asks for an alternate
  bool netInAwaitRead = false;        // no NTB IN completed since the last netInReconnect()
  uint64_t netInReadSinceUs = 0;      // the first NTB IN completed since the last timeout or enumeration (0: none)
  bool stopping = false;              // quiesce() of a running device: SETUPs are refused (Linux dwc->connected false)
  bool reconnectCut = false;          // a reconnect between its halt and its restart
  uint64_t restartedUs = 0;           // the last restart of ours (restartDevice)
  enum : uint8_t { kNotifyDisconnect = 1, kNotifySpeed = 2, kNotifyConnect = 4 };

  void wakePhy()
  {
    using namespace dwc3;
    h->wr(GUSB2PHYCFG, h->rd(GUSB2PHYCFG) & ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM));
    h->wr(GUSB3PIPECTL, h->rd(GUSB3PIPECTL) & ~GUSB3PIPECTL_SUSPHY);
  }

  static bool netBulk(unsigned phys) { return phys == kNetOutPhys || phys == kNetInPhys; }
  NetRing &ringFor(unsigned phys) { return netRing[phys == kNetInPhys]; }
  volatile uint32_t *trbAt(uint32_t off) { return reinterpret_cast<volatile uint32_t *>(h->dma() + off); }
  volatile uint32_t *acquireTrb(unsigned phys)
  {
    const uint32_t off = Layout::epTrb(phys);
    h->dmaAcquire(off, 2 * Layout::kTrbBytes);
    return trbAt(off);
  }

  static void writeTrb(volatile uint32_t *trb, uint64_t buffer, uint32_t len, uint32_t ctrl)
  {
    trb[0] = uint32_t(buffer);
    trb[1] = uint32_t(buffer >> 32);
    trb[2] = len;
    trb[3] = ctrl;
  }
  uint64_t suspBackoffUs() const
  {
    const uint64_t b = kSuspBackoffBaseUs << (suspRetries < 3 ? suspRetries : 3);
    return b < kSuspBackoffMaxUs ? b : kSuspBackoffMaxUs;
  }
  bool busSuspended() { return dwc3::linkSuspended(dwc3::dstsLinkState(h->rd(dwc3::DSTS))); }

  bool quiesce(unsigned haltMs = 100)
  {
    using namespace dwc3;
    if (!deviceRole()) {
      markWedged("device role lost during quiescence", 0);
      abandon();
      return false;
    }
    if (h->rd(DCTL) & DCTL_CSFTRST) {
      markWedged("device reset still active during quiescence", 0);
      abandon();
      return false;
    }
    h->wr(GEVNTSIZ, GEVNTSIZ_INTMASK | Layout::kEventBytes);
    h->barrier();
    // Linux dwc3_gadget_soft_disconnect: from here no request is served (connected = false), EP0 is brought to its SETUP phase, the
    // data endpoints' transfers end, and EP0 stays armed and its events handled until the halt: with a SETUP that finds no TRB the core
    // takes no END TRANSFER of any endpoint (dwc3_stop_active_transfer). EP0's TRBs retire after the halt, without a command.
    stopping = true;
    drainEvents(true);   // validate pending events before issuing any endpoint commands
    if (!wedged_ && phase != kIdle) busReset(true);
    const bool halted = halt(haltMs);
    stopping = false;
    drainEvents(false);
    if (!halted || (h->rd(GEVNTCOUNT) & 0xffffu))
      markWedged("device quiescence unconfirmed", h->rd(DSTS));
    if (wedged_) {
      abandon();
      return false;
    }
    retireXfer(0);
    retireXfer(1);
    busReset(false);   // no transfer is left: the session's state
    return true;
  }

  bool restartDevice(const GadgetStats &kept, bool initialized)
  {
    const bool ok = initialized && run(50);
    const GadgetStats attempts = stats;
    stats = kept;
    stats.cmdErrors += attempts.cmdErrors;
    stats.cmdTimeouts += attempts.cmdTimeouts;
    stats.startErrors += attempts.startErrors;
    stats.cmdSkipped += attempts.cmdSkipped;
    stats.wedges += attempts.wedges;
    if (attempts.lastCmdFailure) stats.lastCmdFailure = attempts.lastCmdFailure;
    if (!ok) markWedged("device restart failed", 0);
    restartedUs = h->nowUs();
    return ok;
  }

  bool cmd(unsigned phys, uint32_t command, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *result)
  {
    using namespace dwc3;
    if (wedged_) {   // a command of before is still active in the core: nothing on top of it (recover() resets the core)
      ++stats.cmdSkipped;
      return false;
    }
    const uint32_t base = depcmdBase(phys);
    h->wr(base + 0, p2);
    h->wr(base + 4, p1);
    h->wr(base + 8, p0);
    h->barrier();
    h->wr(base + 12, command | DEPCMD_CMDACT);
    for (unsigned i = 0; i < 1000; ++i) {
      const uint32_t v = h->rd(base + 12);
      if (!(v & DEPCMD_CMDACT)) {
        if (result) *result = v;
        if (depcmdStatus(v)) {
          ++stats.cmdErrors;
          stats.lastCmdFailure = phys << 24 | (command & 0xf) << 16 | depcmdStatus(v);
          h->note("ep %u command %#x: status %u (%08x)", phys, command, depcmdStatus(v), v);
          return false;
        }
        return true;
      }
      h->udelay(10);
    }
    ++stats.cmdTimeouts;
    stats.lastCmdFailure = phys << 24 | (command & 0xf) << 16 | 0xffff;
    h->note("ep %u command %#x: timeout", phys, command);
    markWedged("an endpoint command did not complete (CMDACT still set)", phys << 16 | (command & 0xffffu));
    return false;
  }

  bool configureEp(unsigned phys, unsigned type, unsigned mps, uint32_t action, unsigned intervalM1)
  {
    using namespace dwc3;
    uint32_t p0 = depcfgType(type) | depcfgMps(mps) | action;
    if ((phys & 1) && type != EP_CONTROL) p0 |= depcfgFifo(phys >> 1);   // IN endpoint n uses TX FIFO n
    uint32_t p1 = DEPCFG_XFER_COMPLETE_EN | depcfgEpNumber(phys);
    if (type == EP_CONTROL) p1 |= DEPCFG_XFER_NOT_READY_EN;
    if (netBulk(phys)) p1 |= DEPCFG_XFER_IN_PROGRESS_EN;
    if (type == EP_INTERRUPT) p1 |= depcfgInterval(intervalM1);
    if (!cmd(phys, CMD_SETEPCONFIG, p0, p1, 0, nullptr)) return false;
    ep[phys].mps = uint16_t(mps);
    return true;
  }

  bool startXfer(unsigned phys, uint32_t off, uint32_t len, unsigned ctl, bool zlp)
  {
    using namespace dwc3;
    if (wedged_) { ++stats.cmdSkipped; return false; }
    const uint32_t trbOff = Layout::epTrb(phys);
    volatile uint32_t *t = trbAt(trbOff);
    const uint64_t buffer = h->dmaPhys() + off, zero = h->dmaPhys() + Layout::kZero;
    if (phys & 1) h->dmaPublish(off, len);
    else h->dmaAcquire(off, len);   // EP0 can reuse a buffer the CPU previously wrote
    const uint32_t terminal = TRB_HWO | TRB_LST | TRB_IOC | TRB_ISP_IMI | trbCtl(ctl);
    if (zlp) writeTrb(t + 4, zero, 0, terminal);
    else t[7] = 0;
    writeTrb(t, buffer, len, zlp ? TRB_HWO | TRB_CHN | trbCtl(ctl) : terminal);
    h->dmaPublish(trbOff, 2 * Layout::kTrbBytes);
    const uint64_t at = h->dmaPhys() + trbOff;
    uint32_t v = 0;
    ep[phys].busy = true;
    ep[phys].posted = len;
    ep[phys].zlp = zlp;
    if (!cmd(phys, CMD_STARTTRANSFER, uint32_t(at >> 32), uint32_t(at), 0, &v)) {
      ++stats.startErrors;
      // A timeout leaves DMA ownership unknown. A completed rejection has
      // assigned no resource, so only the CPU's TRB state needs retiring.
      if (!wedged_) retireXfer(phys);
      return false;
    }
    ep[phys].resource = uint8_t(depcmdResource(v));
    return true;
  }

  void retireXfer(unsigned phys)
  {
    using namespace dwc3;
    for (unsigned p = 0; p < kPorts; ++p)   // a port's bulk IN ended unfinished: its bytes may not have reached the host
      if (phys == physOf(bulkEp(p), true)) inEnded[p] += ep[phys].posted;
    ep[phys].busy = false;
    volatile uint32_t *t = acquireTrb(phys);
    t[3] = 0;
    t[7] = 0;
    h->dmaPublish(Layout::epTrb(phys), 2 * Layout::kTrbBytes);
  }

  // END TRANSFER without the completion event: wait 1 ms before reusing the TRB.
  void endXfer(unsigned phys)
  {
    using namespace dwc3;
    if (wedged_) return;
    if (netBulk(phys)) { endNetRing(phys); return; }
    if (!ep[phys].busy) return;
    const volatile uint32_t *t = acquireTrb(phys);
    if (!(t[3] & TRB_HWO) && (!ep[phys].zlp || !(t[7] & TRB_HWO))) {
      // The terminal TRB has completed and only its event is outstanding.
      ep[phys].busy = false;
      return;
    }
    if (!cmd(phys, CMD_ENDTRANSFER | DEPCMD_FORCERM | depcmdParam(ep[phys].resource), 0, 0, 0, nullptr)) {
      markWedged("END TRANSFER refused", phys);
      return;   // only the soft reset can now release the slot
    }
    h->udelay(1000);
    retireXfer(phys);
  }

  bool armSetup()
  {
    if (wedged_) return false;
    phase = kSetup;
    ep0Paused = false;
    ep0Since = h->nowUs();
    volatile uint8_t *s = h->dma() + Layout::kSetup;
    for (unsigned i = 0; i < 8; ++i) s[i] = 0;
    if (startXfer(0, Layout::kSetup, 8, dwc3::TRBCTL_CONTROL_SETUP, false)) return true;
    h->note("SETUP could not be armed (DEPCMD0 %08x); tick() retries", h->rd(dwc3::depcmdBase(0) + 12));
    return false;
  }

  void stallRestart()
  {
    ++stats.stalls;
    restartControl();
  }
  // The control transfer left the controller's way (the reference's dwc3_ep0_reset_state / dwc3_ep0_stall_and_restart): the data or
  // status TRB still owned by the core ended, SET STALL on EP0 (the core's control state machine goes back to its SETUP phase; the core
  // clears the stall with the next SETUP), SETUP armed. Used for a request we refuse, a stage in the wrong direction, the watchdog, a
  // SETUP_PENDING data stage and a bus reset in the middle of a transfer.
  void restartControl()
  {
    if (wedged_) return;   // only the controller reset can retire the pending control transfer
    endXfer(0);
    endXfer(1);
    cmd(0, dwc3::CMD_SETSTALL, 0, 0, 0, nullptr);
    pendAddress = pendConfig = pendNetAlt = false;
    pendLinePort = outPort = -1;
    setupPending = false;
    armSetup();
  }

  void closePorts()
  {
    for (unsigned p = 0; p < portCount; ++p) {
      lineState[p] = 0;
      h->lineState(p, 0);
    }
  }
  // The software state as after a disconnect, without one endpoint command (recover(): the core soft reset ends every transfer). The
  // console's bulk IN bytes still in flight are counted as not delivered (takeInUnconfirmed), as endXfer would.
  void abandon()
  {
    for (unsigned phys = 0; phys < kPhys; ++phys) {
      for (unsigned p = 0; p < kPorts; ++p)
        if (phys == physOf(bulkEp(p), true) && ep[phys].busy) inEnded[p] += ep[phys].posted;
      ep[phys].busy = false;
      ep[phys].configured = false;
    }
    for (NetRing &ring : netRing) ring = {};
    stats.address = stats.configuration = 0;
    pendAddress = pendConfig = pendNetAlt = false;
    pendLinePort = outPort = -1;
    netDown();
    closePorts();
    phase = kIdle;
    setupPending = false;
    noProgress = 0;
  }

  const char *phaseName() const
  {
    static const char *const names[] = {"idle", "setup", "data", "wait-status", "status"};
    return phase <= kStatus ? names[phase] : "?";
  }

  // One line per event while traceBudget lasts: the raw word, what it is, and the EP0 state it arrives in (before handling).
  void trace(uint32_t e)
  {
    using namespace dwc3;
    if (!traceBudget) return;
    --traceBudget;
    if (e & 1) {
      static const char *const names[] = {"disconnect", "reset", "connect-done", "link-change", "wakeup", "hibernation", "suspend",
                                          "sof", "?", "erratic", "command-complete", "overflow", "vendor-test", "?", "?", "?"};
      h->note("ev %08x device %s info %x (DSTS %08x)", e, names[devEventType(e)], devEventInfo(e), h->rd(DSTS));
      return;
    }
    static const char *const types[] = {"?", "xfer-complete", "in-progress", "not-ready", "?", "?", "stream", "command-complete",
                                        "?", "?", "?", "?", "?", "?", "?", "?"};
    const unsigned phys = epEventPhys(e), type = epEventType(e), status = epEventStatus(e);
    if (phys < kPhys && !netBulk(phys) && (type == EPT_XFER_COMPLETE || type == EPT_CMD_COMPLETE)) {
      const volatile uint32_t *t = acquireTrb(phys);
      h->note("ev %08x ep %u %s status %x | phase %s busy %u/%u | trb %08x %08x (posted %u)", e, phys, types[type], status,
              phaseName(), ep[0].busy, ep[1].busy, t[2], t[3], ep[phys].posted);
    } else if (type == EPT_XFER_NOT_READY) {
      h->note("ev %08x ep %u not-ready %s%s | phase %s busy %u/%u", e, phys, (status & 3) == EP0_NOTREADY_STATUS ? "status" :
              (status & 3) == EP0_NOTREADY_DATA ? "data" : "-", status & 8 ? " (transfer active)" : "", phaseName(), ep[0].busy,
              ep[1].busy);
    } else {
      h->note("ev %08x ep %u %s status %x | phase %s", e, phys, types[type], status, phaseName());
    }
  }

  unsigned drainEvents(bool dispatch)
  {
    using namespace dwc3;
    const uint32_t raw = h->rd(GEVNTCOUNT) & 0xffffu, count = raw & GEVNTCOUNT_BYTES;
    if (raw != count || count > Layout::kEventBytes)
      markWedged("event count out of range; event ring lost synchronization", raw);
    if (!count) return 0;
    if (ringReady && !wedged_) {
      h->barrier();   // observe the MMIO event count before acquiring the DMA entries
      const uint32_t first = count < Layout::kEventBytes - ringPos ? count : Layout::kEventBytes - ringPos;
      h->dmaAcquire(Layout::kEvents + ringPos, first);
      h->dmaAcquire(Layout::kEvents, count - first);
      const volatile uint32_t *ring = reinterpret_cast<const volatile uint32_t *>(h->dma() + Layout::kEvents);
      // Overflow invalidates the entire batch, including events before the overflow marker.
      for (uint32_t n = 0; n < count; n += 4) {
        const uint32_t e = ring[((ringPos + n) % Layout::kEventBytes) / 4];
        if (eventIsDevice(e) && devEventType(e) == DEVT_OVERFLOW) {
          ++stats.overflows;
          markWedged("event buffer overflow; completions may be lost", e);
          break;
        }
      }
      if (!wedged_ && dispatch)
        for (uint32_t n = 0; n < count && !wedged_; n += 4)
          handle(ring[((ringPos + n) % Layout::kEventBytes) / 4]);
      ringPos = (ringPos + count) % Layout::kEventBytes;
    }
    h->wr(GEVNTCOUNT, count);
    return wedged_ ? 0 : count / 4;
  }

  void handle(uint32_t e)
  {
    using namespace dwc3;
    if (wedged_) return;
    ++stats.events;
    recent[recentPos++ & 7] = e;
    trace(e);
    if (e & 1) {
      if (eventIsDevice(e)) deviceEvent(e);
      else { ++stats.unknown; h->note("event %08x ignored", e); }
      return;
    }
    const unsigned phys = epEventPhys(e), type = epEventType(e), status = epEventStatus(e);
    if (phys >= kPhys) { ++stats.unknown; h->note("event %08x for endpoint %u ignored", e, phys); return; }
    if (phys < 2) { ep0Event(phys, type, status); return; }
    if (netBulk(phys)) {
      if (ringFor(phys).running && (type == EPT_XFER_IN_PROGRESS || type == EPT_XFER_COMPLETE) && (status & EP_EVENT_BUSERR))
        markWedged("NCM transfer DMA bus error", e);
      else if (type == EPT_XFER_IN_PROGRESS) netComplete(phys);
      else if (type == EPT_XFER_COMPLETE) ++stats.stale;
    } else if (type == EPT_XFER_COMPLETE) bulkComplete(phys);
  }

  void deviceEvent(uint32_t e)
  {
    using namespace dwc3;
    ++stats.deviceEvents;
    switch (devEventType(e)) {
    case DEVT_DISCONNECT:
      ++stats.disconnects;
      h->note("disconnect");
      if (!stopping) busReset(false);   // quiesce() ends the session itself, EP0 last
      break;
    case DEVT_RESET:
      ++stats.resets;
      h->note("bus reset (DSTS %08x)", h->rd(DSTS));
      if (h->nowUs() - restartedUs >= kEnumerateUs) netReconnectForget();
      busReset(true);
      break;
    case DEVT_CONNECT_DONE: {
      ++stats.connects;
      const uint32_t speed = h->rd(DSTS) & DSTS_CONNECTSPD_MASK;
      stats.speed = uint8_t(speed);
      highSpeed = speed == SPEED_HS;
      ep0Mps = speed == SPEED_SS ? 512 : 64;
      h->note("connected: %s", speed == SPEED_HS ? "high speed" : speed == SPEED_SS ? "super speed" : "full speed");
      configureEp(0, EP_CONTROL, ep0Mps, DEPCFG_ACTION_MODIFY, 0);
      configureEp(1, EP_CONTROL, ep0Mps, DEPCFG_ACTION_MODIFY, 0);
      if (!ep[0].busy && !ep[1].busy) armSetup();
      break;
    }
    case DEVT_LINK_CHANGE:
      ++stats.linkChanges;
      stats.linkState = uint8_t(devEventInfo(e) & 0xf);
      break;
    case DEVT_ERRATIC:
      ++stats.erratic;
      h->note("erratic error (DSTS %08x)", h->rd(DSTS));
      break;
    default:
      break;
    }
  }

  // A bus reset (rearm) or a disconnect. A bus reset takes EP0 first, as the reference does (dwc3_gadget_reset_interrupt): an armed
  // SETUP TRB is kept (a SETUP may already be in it: ending and re-arming it lost the host's SET_ADDRESS in chg-fix1 and left the core
  // owing its status stage), a transfer in progress is stalled and restarted; only then END TRANSFER for the other endpoints (the core
  // takes none while a SETUP waits for a TRB). A disconnect ends EP0's transfers too and leaves SETUP to the next bus reset.
  void busReset(bool rearm)
  {
    using namespace dwc3;
    const bool keepSetup = rearm && phase == kSetup && ep[0].busy && !ep[1].busy;
    if (rearm && !keepSetup) {
      if (phase == kData || phase == kWaitStatus || phase == kStatus) restartControl();
      else {
        endXfer(0);
        endXfer(1);
        armSetup();
      }
    }
    if (!rearm) {
      endXfer(0);
      endXfer(1);
    }
    for (unsigned phys = 2; phys < kPhys; ++phys) {
      endXfer(phys);
      ep[phys].configured = false;
    }
    h->wr(DALEPENA, 3);
    if (!stopping) h->wr(DCFG, h->rd(DCFG) & ~DCFG_DEVADDR_MASK);   // the host's requests still get their STALL
    stats.address = stats.configuration = 0;
    pendAddress = pendConfig = pendNetAlt = false;
    pendLinePort = outPort = -1;
    netDown();
    setupNotes = 0;
    snapshots = 0;
    ep0Paused = false;
    if (stats.resets + stats.disconnects <= 8) traceBudget = traceLimit;   // a host that resets in a loop does not flood the log
    closePorts();
    noProgress = 0;
    if (!rearm) {
      phase = kIdle;
      setupPending = false;
    }
  }

  void ep0Event(unsigned phys, unsigned type, unsigned status)
  {
    using namespace dwc3;
    if (type == EPT_XFER_COMPLETE) {
      if (!ep[phys].busy) { ++stats.stale; return; }
      const volatile uint32_t *t = acquireTrb(phys);
      if ((t[3] & TRB_HWO) || (ep[phys].zlp && (t[7] & TRB_HWO))) { ++stats.stale; return; }
      ep[phys].busy = false;
      ep0Since = h->nowUs();
      const uint32_t residual = trbResidual(t[2]), trbsts = trbStatus(t[2]);
      setupPending = false;
      switch (phase) {
      case kSetup:
        if (phys == 0) {
          h->dmaAcquire(Layout::kSetup, 8);
          setup();
        }
        else ++stats.stale;
        return;
      case kData:
        // The host sent a new SETUP instead of this data stage: the core still wants the status stage before its SETUP phase (the
        // reference: complete_data sets setup_packet_pending, xfernotready(STATUS) then stalls and restarts). Arming SETUP at once
        // left the core owing that stage.
        if (trbsts == TRBSTS_SETUP_PENDING) {
          setupPending = true;
          phase = kWaitStatus;
          return;
        }
        if (phys != dataPhys) { ++stats.stale; return; }
        if (phys == 0 && outPort >= 0) {
          const uint32_t got = residual <= ep[0].posted ? ep[0].posted - residual : 0;
          h->dmaAcquire(Layout::kEp0, got);
          dataOut(got);
        }
        phase = kWaitStatus;
        return;
      case kStatus:
        if (phys != statusPhys) { ++stats.stale; return; }
        armSetup();
        statusDone();
        return;
      default:
        ++stats.stale;
        return;
      }
    }
    if (type != EPT_XFER_NOT_READY) return;
    // The core waits for a data or status stage (no transfer active for it) while the software is in its SETUP phase with the SETUP TRB
    // armed: a request the software never saw (its SETUP lost, chg-fix1) or one it left without telling the core. In that state no SETUP
    // completes (chg-fix1's three failed enumerations). SET STALL on EP0 only, the armed SETUP TRB stays (the reference's stall and
    // restart with a SETUP already started): the core's state machine goes back to its SETUP phase and the host's retry lands.
    if (phase == kSetup && ep[0].busy && !(status & 8) &&
        ((status & 3) == EP0_NOTREADY_STATUS || (status & 3) == EP0_NOTREADY_DATA)) {
      ++stats.ep0Resyncs;
      if (resyncNotes < 8) {
        ++resyncNotes;
        h->note("EP0: the core waits for the %s stage of a request not seen here (ep %u, phase setup, SETUP armed): SET STALL on EP0, the "
                "SETUP stays armed (%u so far)", (status & 3) == EP0_NOTREADY_STATUS ? "status" : "data", phys, stats.ep0Resyncs);
      }
      cmd(0, CMD_SETSTALL, 0, 0, 0, nullptr);
      if (++noProgress >= kNoProgressMax)
        markWedged("EP0: no control transfer completed across several recoveries (a silent wedge)", noProgress);
      return;
    }
    if ((status & 3) == EP0_NOTREADY_DATA && phase == kData && phys != dataPhys) {
      h->note("data stage in the other direction (ep %u, expected %u): stall", phys, dataPhys);
      stallRestart();
      return;
    }
    if ((status & 3) == EP0_NOTREADY_STATUS && setupPending && phase == kWaitStatus) {   // the reference's setup_packet_pending
      ep0Since = h->nowUs();
      h->note("EP0: a SETUP came during the data stage (SETUP_PENDING): stall and SETUP again");
      restartControl();
      return;
    }
    if ((status & 3) == EP0_NOTREADY_STATUS && (phase == kWaitStatus || phase == kData)) {
      ep0Since = h->nowUs();
      if (phys != statusPhys) { h->note("status stage on the wrong direction (ep %u, expected %u)", phys, statusPhys); stallRestart(); return; }
      if (phase == kData) endXfer(dataPhys);   // the host moved on: a short data stage
      phase = kStatus;
      if (!startXfer(phys, Layout::kZero, 0, threeStage ? TRBCTL_CONTROL_STATUS3 : TRBCTL_CONTROL_STATUS2, false)) stallRestart();
    }
  }

  void setup()
  {
    using namespace dwc3;
    const volatile uint8_t *s = h->dma() + Layout::kSetup;
    uint8_t u[8];
    for (unsigned i = 0; i < 8; ++i) u[i] = s[i];
    ++stats.setups;
    lastSetupUs = h->nowUs();
    stats.lastSetupLo = uint32_t(u[0]) | uint32_t(u[1]) << 8 | uint32_t(u[2]) << 16 | uint32_t(u[3]) << 24;
    stats.lastSetupHi = uint32_t(u[4]) | uint32_t(u[5]) << 8 | uint32_t(u[6]) << 16 | uint32_t(u[7]) << 24;
    const uint16_t length = uint16_t(u[6] | u[7] << 8);
    pendAddress = pendConfig = pendNetAlt = false;
    pendLinePort = outPort = -1;
    if (stopping) {   // Linux dwc3_ep0_inspect_setup, not connected: stall and restart
      stallRestart();
      return;
    }
    const Reply r = dispatch(u);
    // What goes on the wire: an IN data stage is the reply cut to wLength (+ a zero-length packet when it ends short of
    // wLength on a packet boundary); an OUT data stage is received into whole packets.
    const uint16_t n = r.len < length ? r.len : length;
    const bool zlp = r.kind == kIn && n < length && n && n % ep0Mps == 0;
    const uint32_t outSize = (uint32_t(length) + ep0Mps - 1) / ep0Mps * ep0Mps;
    if (setupNotes < kSetupNotes) {
      ++setupNotes;
      if (r.kind == kIn)
        h->note("setup %02x %02x %04x %04x %u -> in %u of %u bytes%s (%u packets of %u)", u[0], u[1], u[2] | u[3] << 8,
                u[4] | u[5] << 8, length, n, r.len, zlp ? " + zero-length packet" : "", (n + ep0Mps - 1) / ep0Mps, ep0Mps);
      else
        h->note("setup %02x %02x %04x %04x %u -> %s", u[0], u[1], u[2] | u[3] << 8, u[4] | u[5] << 8, length,
                r.kind == kStall ? "stall" : r.kind == kNoData ? "status only" : "out");
    }
    switch (r.kind) {
    case kStall:
      stallRestart();
      return;
    case kNoData:
      threeStage = false;
      statusPhys = 1;
      phase = kWaitStatus;
      return;
    case kIn:
      threeStage = true;
      dataPhys = 1;
      statusPhys = 0;
      phase = kData;
      if (!startXfer(1, Layout::kEp0, n, TRBCTL_CONTROL_DATA, zlp)) stallRestart();
      return;
    case kOut:
      threeStage = true;
      dataPhys = 0;
      statusPhys = 1;
      phase = kData;
      if (!startXfer(0, Layout::kEp0, outSize, TRBCTL_CONTROL_DATA, false)) stallRestart();
      return;
    }
  }

  // Bulk/interrupt endpoint number -> physical endpoint of this gadget (or kPhys when not ours).
  unsigned physFromAddress(uint16_t address) const
  {
    const unsigned number = address & 0x0f, in = (address & 0x80) != 0;
    for (unsigned p = 0; p < portCount; ++p) {
      if (number == notifyEp(p) && in) return physOf(notifyEp(p), true);
      if (number == bulkEp(p)) return physOf(bulkEp(p), in);
    }
    if (netOn && number == kNetNotifyEp && in) return kNetNotifyPhys;
    if (netOn && number == kNetBulkEp) return physOf(kNetBulkEp, in);
    return number == 0 ? in : kPhys;
  }

  Reply dispatch(const uint8_t *u)
  {
    using namespace dwc3;
    const uint8_t type = u[0], request = u[1];
    const uint16_t value = uint16_t(u[2] | u[3] << 8), index = uint16_t(u[4] | u[5] << 8), length = uint16_t(u[6] | u[7] << 8);
    uint8_t *data = h->dma() + Layout::kEp0;
    const unsigned cap = Layout::kEp0Bytes;
    const Reply stall = {kStall, 0}, none = {kNoData, 0};
    if ((type & 0x60) == 0x00) {   // standard
      const unsigned recipient = type & 0x1f;
      if (recipient > 2) return stall;   // this device serves device, interface and endpoint recipients
      const bool in = type & 0x80;
      switch (request) {
      case 0x00:   // GET_STATUS
        if (!in || length < 2) return stall;
        data[0] = recipient == 0 ? 1 : 0;   // self powered
        data[1] = 0;
        if (recipient == 2 && physFromAddress(index) >= kPhys) return stall;
        return {kIn, 2};
      case 0x01:   // CLEAR_FEATURE
      case 0x03:   // SET_FEATURE
        if (in || length) return stall;
        if (recipient == 2 && value == 0) {   // ENDPOINT_HALT
          const unsigned phys = physFromAddress(index);
          if (phys >= kPhys || (phys >= 2 && !ep[phys].configured)) return stall;
          // The network function's endpoints: no stall command under a queued transfer (a host's driver may clear the halt of
          // the bulk pair right after selecting alternate 1); the transfer ends, pump() queues the next.
          if (phys >= kNetNotifyPhys) endXfer(phys);
          if (phys >= 2) cmd(phys, request == 0x01 ? CMD_CLEARSTALL : CMD_SETSTALL, 0, 0, 0, nullptr);
          return none;
        }
        if (recipient == 0 && value == 1) return none;   // DEVICE_REMOTE_WAKEUP: accepted, never used
        return stall;
      case 0x05:   // SET_ADDRESS: DCFG before the status stage (the core switches address after it)
        if (in || length || recipient || value > 127) return stall;
        h->wr(DCFG, (h->rd(DCFG) & ~DCFG_DEVADDR_MASK) | dcfgAddress(value));
        pendAddress = true;
        newAddress = uint8_t(value);
        return none;
      case 0x06: {   // GET_DESCRIPTOR
        if (!in) return stall;
        if (!length) return none;
        const uint8_t kind = uint8_t(value >> 8), which = uint8_t(value);
        unsigned n = 0;
        switch (kind) {
        case 1: n = which ? 0 : deviceDescriptor(data, cap, productId); break;
        case 2: n = which ? 0 : configDescriptor(data, cap, 2, highSpeed, portCount, netOn); break;
        case 3: n = stringDescriptor(data, cap, which, netOn ? kStringCount : kStringCountAcm); break;
        case 6: n = which ? 0 : qualifierDescriptor(data, cap); break;
        case 7: n = which ? 0 : configDescriptor(data, cap, 7, !highSpeed, portCount, netOn); break;
        default: n = 0; break;   // BOS (USB 2.0 device) and the rest: stall
        }
        if (!n || n > cap) return stall;
        return {kIn, uint16_t(n)};
      }
      case 0x08:   // GET_CONFIGURATION
        if (!in || length < 1) return stall;
        data[0] = stats.configuration;
        return {kIn, 1};
      case 0x09:   // SET_CONFIGURATION: endpoints now, the bulk transfers once the status stage is done
        if (in || length || value > 1 || !stats.address) return stall;
        unconfigure();
        if (value == 1 && !configure()) return stall;
        pendConfig = true;
        newConfig = uint8_t(value);
        return none;
      case 0x0a:   // GET_INTERFACE
        if (!in || length < 1 || index >= interfaces() || !stats.configuration) return stall;
        data[0] = netOn && index == netData() ? netAlt : 0;
        return {kIn, 1};
      case 0x0b:   // SET_INTERFACE: one alternate setting each, but the network data interface's two (endpoints now, as
                   // SET_CONFIGURATION; the transfers and the link once the status stage is done)
        if (in || length || index >= interfaces() || !stats.configuration) return stall;
        if (netOn && index == netData()) {
          if (value > 1 || !netSetAlt(uint8_t(value))) return stall;
          pendNetAlt = true;
          return none;
        }
        return value ? stall : none;
      default:
        return stall;
      }
    }
    if ((type & 0x7f) == 0x21 && netOn && index == netComm()) return netRequest(type, request, value, length, data);
    if ((type & 0x7f) == 0x21) {   // class, interface: CDC-ACM (PSTN) requests
      if (index >= 2 * portCount) return stall;
      const unsigned port = index / 2;
      switch (request) {
      case 0x20:   // SET_LINE_CODING
        if ((type & 0x80) || length < 7 || length > 64) return stall;
        outPort = int(port);
        outRequest = request;
        return {kOut, length};
      case 0x21:   // GET_LINE_CODING
        if (!(type & 0x80) || !length) return stall;
        for (unsigned i = 0; i < 7; ++i) data[i] = lineCoding[port][i];
        return {kIn, 7};
      case 0x22:   // SET_CONTROL_LINE_STATE
        if ((type & 0x80) || length) return stall;
        pendLinePort = int(port);
        pendLineValue = value;
        return none;
      case 0x23:   // SEND_BREAK
        if ((type & 0x80) || length) return stall;
        return none;
      default:
        return stall;
      }
    }
    return stall;
  }

  void dataOut(uint32_t got)
  {
    const volatile uint8_t *d = h->dma() + Layout::kEp0;
    if (outPort == int(kNetSlot)) {
      // SET_NTB_INPUT_SIZE: zero and undersized values select dwNtbInMaxSize (6.2.7); oversized values are capped there.
      if (outRequest == ncm::SET_NTB_INPUT_SIZE && got >= 4) {
        const uint32_t size = uint32_t(d[0]) | uint32_t(d[1]) << 8 | uint32_t(d[2]) << 16 | uint32_t(d[3]) << 24;
        netStats.ntbInSize = size < ncm::kNtbMinIn ? ncm::kNtbMax : size > ncm::kNtbMax ? ncm::kNtbMax : size;
      }
      outPort = -1;   // SET_MAX_DATAGRAM_SIZE, SET_NET_ADDRESS, the multicast filters: taken, not applied
      return;
    }
    if (outRequest == 0x20 && outPort >= 0 && got >= 7)
      for (unsigned i = 0; i < 7; ++i) lineCoding[outPort][i] = d[i];
    outPort = -1;
  }

  void statusDone()
  {
    noProgress = 0;   // a control transfer went through
    if (pendAddress) stats.address = newAddress;
    if (pendConfig) stats.configuration = newConfig;
    if (pendLinePort >= 0) {
      const unsigned port = unsigned(pendLinePort);
      const bool closing = (lineState[port] & 1) && !(pendLineValue & 1);
      if (!(lineState[port] & 1) && (pendLineValue & 1)) inEnded[port] = 0;
      if (closing) {
        endXfer(physOf(bulkEp(port), false));
        endXfer(physOf(bulkEp(port), true));
      }
      lineState[port] = pendLineValue;
      h->lineState(port, pendLineValue);
    }
    if (pendNetAlt) netAltDone();
    pendAddress = pendConfig = pendNetAlt = false;
    pendLinePort = -1;
  }

  // ------------------------------------------------------------------------------------------------ the network function
  unsigned netComm() const { return 2 * portCount; }
  unsigned netData() const { return 2 * portCount + 1; }
  uint32_t netBitrate() const { return highSpeed ? 480000000u : 12000000u; }

  // The NCM requests (6.2) to the communications interface. NTB16 only, no CRC; the optional ones the host may still send are
  // taken and ignored rather than stalled.
  Reply netRequest(uint8_t type, uint8_t request, uint16_t value, uint16_t length, uint8_t *data)
  {
    using namespace ncm;
    const bool in = type & 0x80;
    const Reply stall = {kStall, 0}, none = {kNoData, 0};
    switch (request) {
    case GET_NTB_PARAMETERS:
      if (!in) return stall;
      return {kIn, uint16_t(ntbParameters(data, kNtbMax, kNtbMax))};
    case GET_NTB_FORMAT:
      if (!in) return stall;
      wr16(data, 0);   // NTB16
      return {kIn, 2};
    case SET_NTB_FORMAT:
      return in || length || value ? stall : none;
    case GET_NTB_INPUT_SIZE:
      if (!in) return stall;
      wr32(data, netStats.ntbInSize);
      return {kIn, 4};
    case GET_MAX_DATAGRAM_SIZE:
      if (!in) return stall;
      wr16(data, kNetMaxSegment);
      return {kIn, 2};
    case GET_CRC_MODE:
      if (!in) return stall;
      wr16(data, 0);
      return {kIn, 2};
    case SET_CRC_MODE:
      return in || length || value ? stall : none;
    case GET_NET_ADDRESS:
      if (!in) return stall;
      for (unsigned i = 0; i < 6; ++i) data[i] = unitIdentity().netHostMac[i];
      return {kIn, 6};
    case SET_ETHERNET_PACKET_FILTER:
      if (in || length) return stall;
      netStats.filter = value;
      return none;
    case SET_NTB_INPUT_SIZE:
    case SET_MAX_DATAGRAM_SIZE:
    case SET_NET_ADDRESS:
    case SET_ETHERNET_MULTICAST_FILTERS:
      if (in || length > Layout::kEp0Bytes || (request == SET_NTB_INPUT_SIZE && length != 4 && length != 8)) return stall;
      if (!length) return none;
      outPort = int(kNetSlot);
      outRequest = request;
      return {kOut, length};
    default:
      return stall;   // encapsulated commands, statistics, power filters
    }
  }

  // SET_INTERFACE on the data interface, SETUP stage: alternate 1 has the bulk pair (configured afresh, so their sequence starts
  // over), alternate 0 none. Selecting alternate 0 resets the function (7.2): NTB input size, sequence number.
  bool netSetAlt(uint8_t alt)
  {
    using namespace dwc3;
    // Once the bulk pair is torn down, an abandoned status stage must
    // leave carrier down. Keep the negotiated NTB input size on alt 1.
    if (netAlt == 1) h->netLink(false, 0);
    netStats.alt = netAlt = 0;
    endXfer(kNetOutPhys);
    endXfer(kNetInPhys);
    endXfer(kNetNotifyPhys);
    if (wedged_) return false;
    ep[kNetOutPhys].configured = ep[kNetInPhys].configured = false;
    uint32_t enable = h->rd(DALEPENA) & ~(1u << kNetOutPhys | 1u << kNetInPhys);
    bool ok = true;
    if (alt == 1) {
      const unsigned mps = highSpeed ? 512 : 64;
      ok = configureEp(kNetOutPhys, EP_BULK, mps, DEPCFG_ACTION_INIT, 0) && configureEp(kNetInPhys, EP_BULK, mps, DEPCFG_ACTION_INIT, 0);
      if (ok) {
        ep[kNetOutPhys].configured = ep[kNetInPhys].configured = true;
        enable |= 1u << kNetOutPhys | 1u << kNetInPhys;
      }
    } else netStats.ntbInSize = ncm::kNtbMax;
    h->wr(DALEPENA, enable);
    netSeq = 0;
    netInTimeoutStreak = 0;
    netReconnectAsk = false;   // the host's own move: it has until the next timeout
    netAltNew = alt;
    netNotifyPending = 0;   // alternate 1 asks for them again once its status stage is done
    return ok;
  }

  // The status stage of SET_INTERFACE is done: the link follows the alternate setting; with alternate 1 the host is told the
  // speed, then that the network is connected (6.3, in that order).
  void netAltDone()
  {
    netAlt = netAltNew;
    netStats.alt = netAlt;
    ++netStats.altChanges;
    if (netAlt == 1) {
      netNotifyPending = kNotifySpeed | kNotifyConnect;
      h->netLink(true, netBitrate());
    } else netNotifyPending = 0;
  }

  // Configuration gone (SET_CONFIGURATION, bus reset, disconnect): the link is down and the function back at alternate 0.
  void netDown()
  {
    if (!netOn) return;
    const bool was = netAlt == 1;
    netAlt = netAltNew = 0;
    netStats.alt = 0;
    netNotifyPending = 0;
    netWatchStart();
    netSeq = 0;
    netStats.ntbInSize = ncm::kNtbMax;
    netStats.filter = 0;
    if (was) h->netLink(false, 0);
  }

  void netNotify()
  {
    using namespace ncm;
    uint8_t *n = h->dma() + Layout::kNetNotify;
    uint32_t length = 8;
    const uint8_t sending = netNotifyPending & kNotifyDisconnect ? kNotifyDisconnect
                          : netNotifyPending & kNotifySpeed      ? kNotifySpeed
                                                                 : kNotifyConnect;
    n[0] = 0xa1;
    wr16(n + 4, netComm());
    if (sending == kNotifySpeed) {   // ConnectionSpeedChange: downstream and upstream bit rates
      n[1] = kSpeedChange;
      wr16(n + 2, 0);
      wr16(n + 6, 8);
      wr32(n + 8, netBitrate());
      wr32(n + 12, netBitrate());
      length = 16;
    } else {                         // NetworkConnection: disconnected (0) or connected (1)
      n[1] = kNetworkConnection;
      wr16(n + 2, sending == kNotifyDisconnect ? 0 : 1);
      wr16(n + 6, 0);
    }
    if (startXfer(kNetNotifyPhys, Layout::kNetNotify, length, dwc3::TRBCTL_NORMAL, false)) {
      netNotifyPending &= uint8_t(~sending);
      ++netStats.notifications;
    }
  }

  // A stream has one hardware transfer resource, kept across NTBs. IOC
  // marks each NTB boundary; CSP lets a short OUT finish one NTB and keeps
  // the following receive armed. LST would end the resource at each NTB.
  bool queueNet(unsigned phys, uint32_t len, bool zlp)
  {
    using namespace dwc3;
    NetRing &ring = ringFor(phys);
    const unsigned slot = ring.tail(), next = (slot + 1) % Layout::kNetSegments;
    const uint32_t off = Layout::netTrb(phys, slot), buffer = Layout::netBuffer(phys, slot);
    const uint64_t base = h->dmaPhys(), at = base + off;
    volatile uint32_t *t = trbAt(off);
    const bool in = phys == kNetInPhys;
    if (in) h->dmaPublish(buffer, len);
    // The OUT NTB buffers are CPU-read-only after the arena is initialized.
    // The other entries in this segment precede the publication of its head.
    const uint32_t normal = trbCtl(TRBCTL_NORMAL);
    const uint32_t terminal = TRB_IOC | (in ? 0 : TRB_CSP);
    const uint32_t ctrl = normal | (zlp ? TRB_CHN : terminal);
    writeTrb(t, base + buffer, len, ctrl);
    if (zlp) writeTrb(t + 4, base + Layout::kZero, 0, TRB_HWO | terminal | normal);
    writeTrb(t + (zlp ? 8 : 4), base + Layout::netTrb(phys, next), 0, TRB_HWO | trbCtl(TRBCTL_LINK));
    h->dmaPublish(off, 3 * Layout::kTrbBytes);
    t[3] = ctrl | TRB_HWO;
    h->dmaPublish(off, Layout::kTrbBytes);

    if (ring.running) {
      // Non-isochronous No Response Update Transfer. The core can already
      // see HWO, and UPDATE makes it resume fetches if it found HWO clear.
      h->wr(depcmdBase(phys) + 12, CMD_UPDATETRANSFER | depcmdParam(ep[phys].resource));
    } else {
      uint32_t v = 0;
      if (!cmd(phys, CMD_STARTTRANSFER, uint32_t(at >> 32), uint32_t(at), 0, &v)) {
        ++stats.startErrors;
        if (!wedged_) clearNetRing(phys);
        return false;
      }
      ep[phys].resource = uint8_t(depcmdResource(v));
      ring.running = true;
    }
    ring.slot[slot] = {len, zlp};
    ++ring.count;
    return true;
  }

  void clearNetRing(unsigned phys)
  {
    const uint32_t off = Layout::netTrb(phys);
    __builtin_memset(h->dma() + off, 0, Layout::kNetRingBytes);
    h->dmaPublish(off, Layout::kNetRingBytes);
    ringFor(phys) = {};
  }

  void endNetRing(unsigned phys)
  {
    using namespace dwc3;
    if (!ringFor(phys).running) return;
    if (!cmd(phys, CMD_ENDTRANSFER | DEPCMD_FORCERM | depcmdParam(ep[phys].resource), 0, 0, 0, nullptr)) {
      markWedged("NCM END TRANSFER refused", phys);
      return;
    }
    h->udelay(1000);
    clearNetRing(phys);
  }

  void netComplete(unsigned phys)
  {
    using namespace dwc3;
    NetRing &ring = ringFor(phys);
    if (!ring.count) { ++stats.stale; return; }
    const unsigned slot = ring.head;
    const NetSlot posted = ring.slot[slot];
    const uint32_t trbOff = Layout::netTrb(phys, slot);
    h->dmaAcquire(trbOff, (posted.zlp ? 2 : 1) * Layout::kTrbBytes);
    const volatile uint32_t *t = trbAt(trbOff);
    if ((t[3] & TRB_HWO) || (posted.zlp && (t[7] & TRB_HWO))) { ++stats.stale; return; }
    ring.head = (slot + 1) % Layout::kNetSegments;
    --ring.count;
    if (phys == kNetInPhys) {
      netInArmedUs = h->nowUs();   // progress on the oldest outstanding NTB
      netInTimeoutStreak = netInUnread = 0;
      netReconnectAsk = false;
      if (!netInReadSinceUs) netInReadSinceUs = netInArmedUs;
      if (netInAwaitRead) {
        netInAwaitRead = false;
        ++stats.netInRecovered;
        h->note("net: the host reads NTB IN again after the reconnect (attempt %u)", netInReconnectTries);
      }
      if (netInReconnectTries &&
          netInArmedUs - netInReadSinceUs >= (uint64_t(kNetReconnectStreak) << (netInReconnectTries - 1)) * kNetInStuckUs)
        netInReconnectTries = 0;
    } else {
      const uint32_t residual = trbResidual(t[2]);
      const uint32_t got = residual <= posted.length ? posted.length - residual : 0;
      const uint32_t off = Layout::netBuffer(phys, slot);
      h->dmaAcquire(off, got);
      netReceived(h->dma() + off, got);
    }
  }

  void netPump()
  {
    if (netNotifyPending && !ep[kNetNotifyPhys].busy && ep[kNetNotifyPhys].configured) netNotify();
    if (netAlt != 1 || wedged_) return;
    NetRing &out = ringFor(kNetOutPhys), &in = ringFor(kNetInPhys);
    const unsigned room = h->netRxSpace();
    while (ep[kNetOutPhys].configured && out.count < Layout::kNetSlots &&
           room >= (out.count + 1) * ncm::kNtbMax)
      if (!queueNet(kNetOutPhys, ncm::kNtbMax, false)) break;
    if (wedged_ || !ep[kNetInPhys].configured) return;
    const uint64_t now = h->nowUs();
    if (netPaused) {   // the host could not poll
      netInArmedUs = now;
      netReconnectAsk = false;
    }
    netPaused = false;
    if (in.count && now - netInArmedUs >= kNetInStuckUs) {
      const uint64_t stuckUs = now - netInArmedUs;
      ++stats.netInTimeouts;
      ++netInTimeoutStreak;
      ++netInUnread;
      netInReadSinceUs = 0;
      endNetRing(kNetInPhys);
      if (wedged_) return;
      netReconnectAsk = netInReconnectDue();
      bool pulsed = false;
      if (!netReconnectAsk && netInTimeoutStreak >= 2 &&
          ((netInTimeoutStreak & (netInTimeoutStreak - 1)) == 0 || !(netInTimeoutStreak % kNetLinkPulseMaxStreak)) &&
          !netNotifyPending && !ep[kNetNotifyPhys].busy && ep[kNetNotifyPhys].configured) {
        netNotifyPending = kNotifyDisconnect | kNotifySpeed | kNotifyConnect;
        ++stats.netInLinkPulses;
        pulsed = true;
        netNotify();
        if (wedged_) return;
      }
      if (stats.netInTimeouts <= 8 || !(stats.netInTimeouts % 128))
        h->note("net: the host has not completed NTB IN for %u s on a live link: restarted TX%s (%u so far, streak %u, pulses %u)",
                unsigned(stuckUs / 1000000), pulsed ? " and pulsed CDC-NCM link" : "",
                stats.netInTimeouts, netInTimeoutStreak, stats.netInLinkPulses);
    }
    while (in.count < Layout::kNetSlots && fillNetIn(in)) {}
  }

  bool fillNetIn(const NetRing &in)
  {
    uint8_t *const buffer = h->dma() + Layout::netBuffer(kNetInPhys, in.tail());
    ncm::NtbWriter w;
    w.begin(buffer, netStats.ntbInSize);
    uint32_t frames = 0, bytes = 0;
    while (const uint32_t room = w.room()) {
      const unsigned n = h->netTxNext(buffer + w.offset(), room);
      if (!n) break;
      w.add(n);
      ++frames;
      bytes += n;
    }
    const uint32_t total = w.finish(netSeq);
    if (!total) return false;
    // A full-size NTB needs no ZLP. Shorter packet-aligned NTBs still do.
    const bool zlp = total % ep[kNetInPhys].mps == 0 && total < netStats.ntbInSize;
    const bool wasEmpty = in.count == 0;
    if (!queueNet(kNetInPhys, total, zlp)) {
      // Retry a completed START rejection once with exactly the same bytes.
      if (wedged_ || !queueNet(kNetInPhys, total, zlp)) {
        netStats.txStartDrops += frames;
        return false;
      }
    }
    if (wasEmpty) netInArmedUs = h->nowUs();
    ++netSeq;
    ++netStats.txNtbs;
    netStats.txFrames += frames;
    netStats.txBytes += bytes;
    netStats.zlps += zlp;
    return true;
  }

  // A bulk OUT completion may contain adjacent NTBs. Each block's offsets are relative to its own NTH16.
  void netReceived(const uint8_t *b, uint32_t got)
  {
    if (!got) return;   // a zero-length packet after a block that ended on a packet boundary
    bool datagrams = false;
    do {
      ++netStats.rxNtbs;
      const ncm::NtbResult r = ncm::parseNtb16(b, got, [&](uint32_t at, uint32_t n) {
        if (h->netRxFrame(b + at, n)) { ++netStats.rxFrames; netStats.rxBytes += n; }
        else ++netStats.rxDrops;
      });
      netStats.badDatagrams += r.bad;
      datagrams |= r.datagrams != 0;
      if (r.error) {
        netStats.lastError = r.error;
        if (++netStats.ntbErrors <= 5) h->note("net: NTB from the host refused (%s), %u bytes; %u so far", r.error, got, netStats.ntbErrors);
        break;
      }
      b += r.blockBytes;
      got -= r.blockBytes;
      // A host can pad the transfer past wBlockLength. Only a following NTH16 starts another block.
    } while (got >= sizeof(uint32_t) && ncm::rd32(b) == ncm::kNth16);
    if (datagrams) h->netRxDone();
  }

  bool configure()
  {
    using namespace dwc3;
    const unsigned mps = highSpeed ? 512 : 64;
    uint32_t enable = 3;
    for (unsigned p = 0; p < portCount; ++p) {
      const unsigned notify = physOf(notifyEp(p), true), out = physOf(bulkEp(p), false), in = physOf(bulkEp(p), true);
      if (!configureEp(notify, EP_INTERRUPT, kNotifyMps, DEPCFG_ACTION_INIT, highSpeed ? kNotifyIntervalHs - 1 : 0) ||
          !configureEp(out, EP_BULK, mps, DEPCFG_ACTION_INIT, 0) || !configureEp(in, EP_BULK, mps, DEPCFG_ACTION_INIT, 0))
        return false;
      ep[notify].configured = ep[out].configured = ep[in].configured = true;
      enable |= 1u << notify | 1u << out | 1u << in;
    }
    // The network function: its notification endpoint; the data interface starts at alternate 0 (no bulk endpoints).
    if (netOn) {
      if (!configureEp(kNetNotifyPhys, EP_INTERRUPT, kNotifyMps, DEPCFG_ACTION_INIT, highSpeed ? kNotifyIntervalHs - 1 : 0)) return false;
      ep[kNetNotifyPhys].configured = true;
      enable |= 1u << kNetNotifyPhys;
    }
    h->wr(DALEPENA, enable);
    return true;
  }

  void unconfigure()
  {
    for (unsigned phys = 2; phys < kPhys; ++phys) {
      endXfer(phys);
      ep[phys].configured = false;
    }
    h->wr(dwc3::DALEPENA, 3);
    stats.configuration = 0;   // the next configuration becomes active only on its status stage
    closePorts();
    netDown();
  }

  void bulkComplete(unsigned phys)
  {
    EpState &e = ep[phys];
    if (!e.busy) { ++stats.stale; return; }
    const volatile uint32_t *t = acquireTrb(phys);
    if ((t[3] & dwc3::TRB_HWO) || (e.zlp && (t[7] & dwc3::TRB_HWO))) { ++stats.stale; return; }
    e.busy = false;
    if (phys == kNetNotifyPhys) return;
    if (phys < 3) return;
    const unsigned port = (phys - 3) / 4;
    if (port >= portCount || phys == physOf(notifyEp(port), true)) return;
    if (phys & 1) {
      ++stats.inTransfers;
      stats.inBytes += e.posted;
      return;
    }
    const uint32_t residual = dwc3::trbResidual(t[2]), got = residual <= e.posted ? e.posted - residual : 0;
    ++stats.outTransfers;
    stats.outBytes += got;
    if (got) {
      const uint32_t off = Layout::portOff(port) + Layout::kOutOff;
      h->dmaAcquire(off, got);
      h->rxData(port, h->dma() + off, got);
    }
  }
};

}  // namespace pianousb
