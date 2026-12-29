// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// Upstream portions and adaptations are recorded in UPSTREAM.hardening-1228.
// The DWC3 from its device role to host mode and back, and the xHCI's capability words and stop. Portable (host tests in
// tests/xhcihost_host.cpp against a register model of the core, the glue and the xHCI): every access goes through the Hal.
// The specification is behaviour only: Linux drivers/usb/dwc3/{core.c,drd.c,host.c,dwc3-qcom.c} and drivers/usb/host/xhci*.c
// (GPL-2.0, read, nothing copied) and the xHCI 1.2 specification's programming model.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 387a5fbac7e0f191c4e71a40f6877f4610c178c8 (USB 3 on the PHY the port shares
// with the display), as it stands at 8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/usb/host/Sm8750UsbHost/XhciHost.h;
// BSD-2-Clause-Patent. Piano's own: the two clock-gating words of Linux's STAR 4846132 rule, Android's GUCTL1[23:21] host value,
// QSCRATCH EXTRA_INP's SuperSpeed disable, the device role and the override read back, and the xHCI stop that confirms its DMA
// registers reset.
//
// The Hal (the kext's KernelHal, the tests' model):
//   uint32_t rd(uint64_t pa); void wr(uint64_t pa, uint32_t v)   32-bit MMIO; the kernel's wr is followed by a dsb
//   void delayUs(uint32_t us); void sleepMs(uint32_t ms)
//   bool glueClocked()     the USB30 GDSC and its four branch clocks (master, sleep, cfg_noc AXI, aggre AXI) re-read, all on: the
//                          gate of every QSCRATCH access (Ubuntu's K:7dffd78b342d: a VBUS-override store with the glue clocks off
//                          reset the SoC) and of the whole switch
//
// Rules this file keeps (and the tests check): nothing is stored unless glueClocked() read true first; a QSCRATCH store only right
// after glueClocked() read true again; no xHCI register is stored before GCTL.PRTCAPDIR reads host; HCRST only while halted.
#pragma once
#include <stdint.h>
#include "UsbHostSurvey.h"   // gdscOn, branchOn

namespace pianousbhost {

// ------------------------------------------------------------------------------------------------------------- helpers
template <class Hal> uint64_t rd64(Hal &h, uint64_t pa)
{
  const uint32_t low = h.rd(pa);
  const uint32_t high = h.rd(pa + 4);
  return uint64_t(low) | uint64_t(high) << 32;
}
// Poll pa until (value & mask) == want, every stepUs, for at most timeoutUs; *waited gets the time spent. True when it matched.
template <class Hal> bool waitBits(Hal &h, uint64_t pa, uint32_t mask, uint32_t want, uint32_t timeoutUs, uint32_t stepUs, uint32_t *waited)
{
  uint32_t t = 0;
  for (;;) {
    if ((h.rd(pa) & mask) == want) {
      if (waited) *waited = t;
      return true;
    }
    if (t >= timeoutUs) break;
    if (stepUs >= 1000) h.sleepMs(stepUs / 1000);
    else h.delayUs(stepUs);
    t += stepUs;
  }
  if (waited) *waited = t;
  return false;
}
inline uint32_t prtcap(uint32_t gctl) { return (gctl & kGctlPrtcapMask) >> kGctlPrtcapShift; }
// The UTMI clock stands in for the PIPE clock: high speed only, no SuperSpeed PHY needed.
constexpr uint32_t kUtmiAsPipe = pianohw::kQsPipeUtmiClkSel | pianohw::kQsPipe3PhystatusSw;
inline bool utmiAsPipeBits(uint32_t general) { return (general & kUtmiAsPipe) == kUtmiAsPipe; }

// ---------------------------------------------------------------------------------------------- DWC3: device -> host -> device
inline bool needsGctlSoftReset(uint32_t gsnpsid, uint32_t gversion)
{
  const uint32_t ip = gsnpsid >> 16;
  return ip == kIpDwc3 || (ip == kIpDwc31 && gversion < kDwc31Version190a);
}
// Linux's STAR 4846132 rule, from the words the core answers: GHWPARAMS1.EN_PWROPT not "none", GHWPARAMS0.MODE not "gadget only",
// a DWC_usb31 (GSNPSID[31:16]) at version 2.00a (GVERSION).
inline bool needsDsblClkGtng(uint32_t gsnpsid, uint32_t gversion, uint32_t ghwparams0, uint32_t ghwparams1)
{
  return (ghwparams1 & kGhwparams1PwrOptMask) != 0 && (ghwparams0 & kGhwparams0ModeMask) != kGhwparams0ModeGadget &&
         (gsnpsid >> 16) == kIpDwc31 && gversion == kDwc31Version200a;
}
// Android's gate for the GUCTL1 host-field write: GSNPSID family DWC_usb31 and GVERSION above 1.70a (0x31373029).
inline bool needsGuctl1HostField(uint32_t gsnpsid, uint32_t gversion)
{
  return (gsnpsid >> 16) == kIpDwc31 && gversion > kDwc31Version170a;
}
// The word the host switch stores into GUCTL1: RESUME_OPMODE_HS_HOST, and GUCTL1[23:21] := 1 when the gate holds; every other bit as
// read.
inline uint32_t guctl1HostWord(uint32_t before, bool hostField)
{
  uint32_t v = before | kGuctl1ResumeOpmodeHsHost;
  if (hostField) v = (v & ~kGuctl1HostFieldMask) | kGuctl1HostFieldValue;
  return v;
}
inline bool knownIp(uint32_t gsnpsid)
{
  const uint32_t ip = gsnpsid >> 16;
  return ip == kIpDwc3 || ip == kIpDwc31 || ip == kIpDwc32;
}

struct CoreWords {
  uint32_t gctl = 0, gsts = 0, guctl1 = 0, gusb2 = 0, gusb3 = 0, gevntsiz = 0, dctl = 0, dsts = 0, qsGeneral = 0, qsHs = 0, qsSs = 0,
           qsExtra = 0;
};
template <class Hal> bool glueRead(Hal &h, uint32_t off, uint32_t &value)
{
  if (!h.glueClocked()) return false;
  value = h.rd(pianohw::kQscratch + off);
  return true;
}
template <class Hal> bool readCoreWords(Hal &h, CoreWords &w)
{
  using namespace pianohw;
  if (!h.glueClocked()) return false;
  w.gctl = h.rd(kDwc3 + kGctl);
  w.gsts = h.rd(kDwc3 + kGsts);
  w.guctl1 = h.rd(kDwc3 + kGuctl1);
  w.gusb2 = h.rd(kDwc3 + kGusb2PhyCfg);
  w.gusb3 = h.rd(kDwc3 + kGusb3PipeCtl);
  w.gevntsiz = h.rd(kDwc3 + kGevntSiz);
  w.dctl = h.rd(kDwc3 + kDctl);
  w.dsts = h.rd(kDwc3 + kDsts);
  return glueRead(h, kQsGeneralCfg, w.qsGeneral) && glueRead(h, kQsHsPhyCtrl, w.qsHs) &&
         glueRead(h, kQsSsPhyCtrl, w.qsSs) && glueRead(h, kQscratchExtraInp, w.qsExtra) && h.glueClocked();
}
constexpr uint32_t kOverrideHs = pianohw::kQsUtmiOtgVbusValid | pianohw::kQsSwSessvldSel, kOverrideSs = pianohw::kQsLane0PwrPresent;

struct SwitchResult {
  bool ok = false;
  const char *why = "";
  uint32_t gsnpsid = 0, gversion = 0;
  CoreWords found, now;
  bool wasRunning = false, devHalted = false, csftrst = false, gctlReset = false, hostMode = false;
  bool ssOverrideCleared = false, hsOverrideCleared = false;
  bool clockGatingOff = false;   // GCTL.DSBLCLKGTNG set by the switch (it was found clear)
  uint32_t haltUs = 0, csftrstUs = 0, curmodUs = 0;
  unsigned stores = 0, glueStores = 0;
};

// A QSCRATCH store behind its gate: the clocks re-read on right before it, or nothing is stored.
template <class Hal> bool glueStore(Hal &h, uint32_t off, uint32_t v, unsigned &stores, unsigned &glueStores)
{
  if (!h.glueClocked()) return false;
  h.wr(pianohw::kQscratch + off, v);
  ++stores;
  ++glueStores;
  return true;
}
// The clock may disappear between the load and the store. Check both sides of the update.
template <class Hal> bool glueModify(Hal &h, uint32_t off, uint32_t clear, uint32_t set, unsigned &stores, unsigned &glueStores)
{
  uint32_t word;
  return glueRead(h, off, word) && glueStore(h, off, (word & ~clear) | set, stores, glueStores);
}
// The core's PIPE clock: the USB 3 PHY's, or the UTMI clock in its place (dwc3-qcom's sequence: the PIPE clock off, both selects, the
// PIPE clock on, 100 us each), with SuperSpeed training stopped while there is no USB 3 PHY behind it.
template <class Hal> bool selectPipeClock(Hal &h, bool usb3, unsigned &stores, unsigned &glueStores)
{
  using namespace pianohw;
  uint32_t cfg, extra;
  const uint32_t selects = usb3 ? 0 : kUtmiAsPipe, training = usb3 ? 0 : kQscratchSsDisable;
  if (!glueRead(h, kQsGeneralCfg, cfg)) return false;
  if ((cfg & (kUtmiAsPipe | kQsPipeUtmiClkDis)) != selects) {
    if (!glueStore(h, kQsGeneralCfg, cfg | kQsPipeUtmiClkDis, stores, glueStores)) return false;
    h.delayUs(100);
    if (!glueModify(h, kQsGeneralCfg, kUtmiAsPipe, selects, stores, glueStores)) return false;
    h.delayUs(100);
    if (!glueModify(h, kQsGeneralCfg, kQsPipeUtmiClkDis, 0, stores, glueStores)) return false;
  }
  if (!glueRead(h, kQscratchExtraInp, extra)) return false;
  if ((extra & kQscratchSsDisable) == training) return h.glueClocked();
  return glueStore(h, kQscratchExtraInp, (extra & ~kQscratchSsDisable) | training, stores, glueStores);
}

// Device (the firmware's, or PianoDwc3's before a timed hand-off) -> host. Order: the device controller stopped and its event
// interrupt masked; the glue (VBUS/session override off: the host role; the PIPE clock, from the USB 3 PHY when it runs, before the
// soft reset, which needs it); the device-side soft reset (DCTL.CSFTRST, as Linux's core init from a non-host role); GCTL.CORESOFTRESET
// by Linux's rule; the PHY suspend bits off (with the QMP USB 3 PIPE clock, plus UX_EXIT_IN_PX, DISRXDETINP3 and GUCTL1's
// PARKMODE_DISABLE_SS for SuperSpeed hubs and storage); PRTCAPDIR = host (with the clock gating off where Linux's STAR 4846132 rule
// holds) and GUCTL1's host words; GSTS.CURMOD read back as host. GUCTL.HSTINAUTORETRY stays as it is: Linux took it out of its
// host setup (734ae15ab95a), a retry the xHCI cannot see leaves the endpoint stuck.
template <class Hal> SwitchResult hostSwitch(Hal &h, bool usb3)
{
  using namespace pianohw;
  SwitchResult r;
  auto rd = [&](uint32_t off) { return h.rd(kDwc3 + off); };
  auto wr = [&](uint32_t off, uint32_t v) {
    h.wr(kDwc3 + off, v);
    ++r.stores;
  };
  if (!h.glueClocked()) {
    r.why = "the core is not powered/clocked: nothing written";
    return r;
  }
  r.gsnpsid = rd(kGsnpsid);
  r.gversion = rd(kGversion);
  if (!knownIp(r.gsnpsid)) {
    r.why = "GSNPSID is not a DWC_usb3x core's: nothing written";
    return r;
  }
  if (!readCoreWords(h, r.found)) {
    r.why = "glue clocks lost while reading the initial role";
    return r;
  }
  const uint32_t mode = prtcap(r.found.gctl);
  if (mode != kPrtcapHost) {
    wr(kGevntSiz, r.found.gevntsiz | kGevntSizIntMask);
    const uint32_t dctl = r.found.dctl & ~kDctlUlstChngReqMask;
    r.wasRunning = (dctl & kDctlRunStop) != 0;
    if (r.wasRunning) {
      wr(kDctl, dctl & ~kDctlRunStop);
      r.devHalted = waitBits(h, kDwc3 + kDsts, kDstsDevCtrlHlt, kDstsDevCtrlHlt, 100000, 100, &r.haltUs);   // Linux goes on regardless
    } else {
      r.devHalted = (rd(kDsts) & kDstsDevCtrlHlt) != 0;
    }
  }
  if (mode != kPrtcapHost && !r.devHalted) {
    r.why = "device halt unconfirmed: host switch refused";
    readCoreWords(h, r.now);
    return r;
  }
  auto clearOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool &cleared) {
    if (!(found & mask)) return true;
    cleared = glueModify(h, reg, mask, 0, r.stores, r.glueStores);
    return cleared;
  };
  if (!clearOverride(kQsSsPhyCtrl, kOverrideSs, r.found.qsSs, r.ssOverrideCleared) ||
      !clearOverride(kQsHsPhyCtrl, kOverrideHs, r.found.qsHs, r.hsOverrideCleared)) {
    r.why = "the glue clocks read off before a QSCRATCH access: not written (K:7dffd78b342d)";
    return r;
  }
  if (!selectPipeClock(h, usb3, r.stores, r.glueStores)) {
    r.why = "the glue clocks read off before a QSCRATCH access: not written (K:7dffd78b342d)";
    return r;
  }
  if (mode != kPrtcapHost) {
    wr(kDctl, (rd(kDctl) & ~(kDctlRunStop | kDctlUlstChngReqMask)) | kDctlCsftrst);
    r.csftrst = waitBits(h, kDwc3 + kDctl, kDctlCsftrst, 0, 250000, 1000, &r.csftrstUs);
    if (!r.csftrst) {
      r.why = "DCTL.CSFTRST did not clear within 250 ms (no PIPE clock?)";
      readCoreWords(h, r.now);
      return r;
    }
    h.sleepMs(50);   // the PHY-domain synchronisation DWC_usb31 1.80a and before need after the soft reset; harmless later
  }
  if (mode != kPrtcapHost && needsGctlSoftReset(r.gsnpsid, r.gversion)) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    r.gctlReset = true;
  }
  wr(kGusb2PhyCfg, rd(kGusb2PhyCfg) & ~(kGusb2PhySusphy | kGusb2PhyEnblslpm));
  // On the QMP USB 3 PIPE clock the SM8750 host needs UX_EXIT_IN_PX (leave U1/U2/U3 by LFPS in Px) and DISRXDETINP3 (P3 before
  // RxDetect): the SuperSpeed hubs and storage devices that enumerate at 10 Gbps with them. High speed keeps dwc3_ss_phy_setup's
  // word. Source: Snapdragon8Elite-Hackintosh UsbHostPinDPolicy.h (Dwc3HostQuirks), verified on piano with UASP NVMe.
  uint32_t gusb3 = rd(kGusb3PipeCtl) & ~(kGusb3PipeSusphy | kGusb3PipeUxExitPx);
  if (usb3) gusb3 |= kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3;
  wr(kGusb3PipeCtl, gusb3);
  const uint32_t gating = needsDsblClkGtng(r.gsnpsid, r.gversion, rd(kGhwparams0), rd(kGhwparams1)) ? kGctlDsblClkGtng : 0;
  r.clockGatingOff = gating && !(rd(kGctl) & kGctlDsblClkGtng);
  wr(kGctl, (rd(kGctl) & ~kGctlPrtcapMask) | kPrtcapHost << kGctlPrtcapShift | gating);
  uint32_t guctl1 = guctl1HostWord(rd(kGuctl1), needsGuctl1HostField(r.gsnpsid, r.gversion));
  if (usb3) guctl1 |= kGuctl1ParkmodeDisableSs;
  wr(kGuctl1, guctl1);
  r.hostMode = waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 1, 10000, 100, &r.curmodUs);
  if (!readCoreWords(h, r.now)) {
    r.why = "glue clocks lost during role readback";
    return r;
  }
  if (prtcap(r.now.gctl) != kPrtcapHost) {
    r.why = "GCTL.PRTCAPDIR does not read host";
    return r;
  }
  if (!r.hostMode) {
    r.why = "GSTS.CURMOD does not read host within 10 ms";
    return r;
  }
  r.ok = true;
  return r;
}

struct BackResult {
  bool ok = false;
  const char *why = "";
  bool gctlReset = false, overrideRestored = false;
  CoreWords now;
  unsigned stores = 0, glueStores = 0;
};
// Host -> device, the xHCI halted first (xhciStop): GCTL.CORESOFTRESET by Linux's rule, PRTCAPDIR = device, the PHY and GUCTL words,
// the clock gating and the VBUS/session override as the switch found them (the glue store behind its gate). First the UTMI clock as the
// PIPE clock, PianoDwc3's choice too: the USB 3 PHY may stop after this, and the core's registers read 0 without either.
// PianoDwc3's takeover then resets and programs the device side itself.
template <class Hal> BackResult backToDevice(Hal &h, const SwitchResult &sw)
{
  using namespace pianohw;
  BackResult b;
  auto rd = [&](uint32_t off) { return h.rd(kDwc3 + off); };
  auto wr = [&](uint32_t off, uint32_t v) {
    h.wr(kDwc3 + off, v);
    ++b.stores;
  };
  if (!h.glueClocked()) {
    b.why = "the core is not powered/clocked: nothing written";
    return b;
  }
  if (!selectPipeClock(h, false, b.stores, b.glueStores)) {
    b.why = "the glue clocks read off before a QSCRATCH access: not written (K:7dffd78b342d)";
    return b;
  }
  if (needsGctlSoftReset(sw.gsnpsid, sw.gversion)) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    b.gctlReset = true;
  }
  wr(kGctl, (rd(kGctl) & ~kGctlPrtcapMask) | kPrtcapDevice << kGctlPrtcapShift);
  wr(kGusb2PhyCfg, sw.found.gusb2);
  wr(kGusb3PipeCtl, sw.found.gusb3);
  wr(kGuctl1, sw.found.guctl1);
  if (sw.clockGatingOff) wr(kGctl, rd(kGctl) & ~kGctlDsblClkGtng);   // as found, once the core no longer reads host
  if (prtcap(rd(kGctl)) != kPrtcapDevice || !waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 0, 10000, 100, nullptr)) {
    b.why = "GCTL.PRTCAPDIR or GSTS.CURMOD does not read the device role";
    readCoreWords(h, b.now);
    return b;
  }
  auto restoreOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool cleared) {
    if (!cleared) return true;
    return glueModify(h, reg, mask, found & mask, b.stores, b.glueStores);
  };
  if (!restoreOverride(kQsSsPhyCtrl, kOverrideSs, sw.found.qsSs, sw.ssOverrideCleared) ||
      !restoreOverride(kQsHsPhyCtrl, kOverrideHs, sw.found.qsHs, sw.hsOverrideCleared)) {
    b.why = "the glue clocks read off before a QSCRATCH access: the override is not restored (K:7dffd78b342d)";
    return b;
  }
  if (!readCoreWords(h, b.now)) {
    b.why = "glue clocks lost during role readback";
    return b;
  }
  if (((b.now.qsSs ^ sw.found.qsSs) & kOverrideSs) || ((b.now.qsHs ^ sw.found.qsHs) & kOverrideHs)) {
    b.why = "the VBUS/session override did not read back";
    return b;
  }
  b.overrideRestored = sw.ssOverrideCleared || sw.hsOverrideCleared;
  b.ok = true;
  return b;
}

// ------------------------------------------------------------------------------------------------------------------ the xHCI
struct Xhci {
  bool sane = false;
  uint32_t cap[8] = {};
  uint32_t capLength = 0, hciVersion = 0, maxPorts = 0, dbOff = 0, rtsOff = 0;
  bool ppc = false;   // port power control: a root port has power only when PORTSC.PP says so
};
// The capability words are checked before an offset in them is followed (a window full of zeroes or ones is not an xHCI).
template <class Hal> Xhci readCaps(Hal &h)
{
  Xhci x;
  for (unsigned i = 0; i < 8; ++i) x.cap[i] = h.rd(kXhci + 4 * i);
  x.capLength = x.cap[0] & 0xffu;
  x.hciVersion = x.cap[0] >> 16;
  x.maxPorts = x.cap[1] >> 24;
  x.ppc = (x.cap[4] >> 3) & 1u;
  x.dbOff = x.cap[5] & ~3u;
  x.rtsOff = x.cap[6] & ~0x1fu;
  x.sane = x.capLength >= 0x20 && !(x.capLength & 3) && x.hciVersion >= 0x0090 && x.hciVersion <= 0x0120 && x.maxPorts >= 1 &&
           x.maxPorts <= 16 && x.dbOff && x.dbOff < kXhciBytes && x.rtsOff && x.rtsOff < kXhciBytes;
  return x;
}
inline uint64_t opAt(const Xhci &x) { return kXhci + x.capLength; }
inline uint64_t portscAt(const Xhci &x, unsigned port /* 1-based */) { return opAt(x) + kOpPortBase + kOpPortStride * (port - 1); }

struct XhciAt {
  uint64_t op = 0, rt = 0;
};
inline XhciAt xhciAt(const Xhci &x) { return {opAt(x), kXhci + x.rtsOff}; }
struct StopResult {
  bool ok = false;
  const char *why = "";
  uint32_t usbsts = 0;
};
// RS = 0, HCHalted, then HCRST: the controller forgets the rings before the region could be reused.
template <class Hal> StopResult xhciStop(Hal &h, const Xhci &x)
{
  StopResult s;
  const XhciAt at = xhciAt(x);
  const auto waitClocked = [&h, &s, at](uint64_t reg, uint32_t mask, uint32_t bits, uint32_t timeoutUs, uint32_t stepUs) {
    for (uint32_t elapsed = 0; h.glueClocked(); elapsed += stepUs) {
      const uint32_t value = h.rd(reg);
      if (reg == at.op + kOpUsbSts) s.usbsts = value;
      if (value != UINT32_MAX && (value & mask) == bits) return true;
      if (elapsed >= timeoutUs) break;
      if (stepUs >= 1000) h.sleepMs(stepUs / 1000);
      else h.delayUs(stepUs);
    }
    return false;
  };
  if (!x.sane || !h.glueClocked()) {
    s.why = "xHCI capability or clock state unavailable";
    return s;
  }
  if (!waitClocked(at.op + kOpUsbSts, kUsbStsCnr, 0, 1000000, 1000)) {
    s.why = "USBSTS.CNR or clocks unconfirmed before stop";
    return s;
  }
  const uint32_t command = h.rd(at.op + kOpUsbCmd);
  if (command == UINT32_MAX || !h.glueClocked()) {
    s.why = "USBCMD or clocks unconfirmed before stop";
    return s;
  }
  h.wr(at.op + kOpUsbCmd, command & ~(kUsbCmdRun | kUsbCmdInte));
  if (!waitClocked(at.op + kOpUsbSts, kUsbStsHalted | kUsbStsCnr, kUsbStsHalted, 100000, 100)) {
    s.why = "the controller does not halt within 100 ms";
    return s;
  }
  if (!h.glueClocked() || (h.rd(at.op + kOpUsbCmd) & kUsbCmdRun)) {
    s.why = "clocks or halted RUN state unconfirmed before HCRST";
    return s;
  }
  h.wr(at.op + kOpUsbCmd, kUsbCmdHcrst);
  h.delayUs(1000);
  if (!waitClocked(at.op + kOpUsbCmd, kUsbCmdHcrst | kUsbCmdRun, 0, 1000000, 1000)) {
    s.why = "USBCMD.HCRST or RUN does not clear within 1 s";
    return s;
  }
  const bool halted = waitClocked(at.op + kOpUsbSts, kUsbStsHalted | kUsbStsCnr, kUsbStsHalted, 1000000, 1000);
  if (!halted || !h.glueClocked()) {
    s.why = "USBSTS does not read halted and ready after HCRST";
    return s;
  }
  s.usbsts = h.rd(at.op + kOpUsbSts);
  s.ok = (s.usbsts & (kUsbStsHalted | kUsbStsCnr)) == kUsbStsHalted;
  if (!s.ok) {
    s.why = "USBSTS does not read halted and ready after HCRST";
    return s;
  }
  // CRCR's address reads as zero. Check its running bit and the readable DMA pointers.
  const uint64_t ir = at.rt + kRtIr0;
  s.ok = h.glueClocked() && !(h.rd(at.op + kOpConfig) & 0xffu) && !(h.rd(ir + kIrIman) & kImanIe) &&
         !(h.rd(ir + kIrErstsz) & 0xffffu) && !(h.rd(at.op + kOpCrcr) & kCrcrCrr) &&
         !(rd64(h, at.op + kOpDcbaap) & ~0x3full) && !(rd64(h, ir + kIrErstba) & ~0x3full) &&
         !(rd64(h, ir + kIrErdp) & ~0xfull);
  if (!s.ok) s.why = "xHCI DMA registers did not reset";
  return s;
}

}  // namespace pianousbhost
