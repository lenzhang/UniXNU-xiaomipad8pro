// SPDX-License-Identifier: GPL-2.0-or-later
// DWC3 role switch and confirmed xHCI shutdown. The portable register model
// in tests/xhcihost_host.cpp checks the glue clock and DMA retirement guards.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "UsbHostSurvey.h"

namespace pianousbhost {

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

template <class Hal> uint64_t rd64(Hal &h, uint64_t pa)
{
  const uint32_t low = h.rd(pa);
  const uint32_t high = h.rd(pa + 4);
  return uint64_t(low) | uint64_t(high) << 32;
}
inline bool utmiAsPipeBits(uint32_t general)
{
  return (general & pianohw::kQsPipeUtmiClkSel) && (general & pianohw::kQsPipe3PhystatusSw);
}

// ---------------------------------------------------------------------------------------------- DWC3: device -> host -> device
struct HostPolicy {
  unsigned coreSoftReset = 2;   // GCTL.CORESOFTRESET on the role change: 0 never, 1 always, 2 as Linux (DWC_usb3, DWC_usb31 < 1.90a)
  bool utmiAsPipe = true;       // QSCRATCH: the UTMI clock as the PIPE clock (high speed only; the QMP PHY stays off: H7)
  bool autoRetry = true;        // GUCTL.HSTINAUTORETRY (SUN's host session, after mainline dwc3's host/OTG init)
  bool resumeHsTerminations = true;   // GUCTL1.RESUME_OPMODE_HS_HOST for the loan (the board's snps,resume-hs-terminations)
  bool hostField = true;              // GUCTL1[23:21] := 1 for the loan (Android dwc3-msm host value), for a DWC_usb31 above 1.70a
  bool clockGatingOff = true;         // GCTL.DSBLCLKGTNG for the loan when Linux's STAR 4846132 rule holds for this core
};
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
// The word the host switch stores into GUCTL1: the loan's RESUME_OPMODE_HS_HOST bit when wanted, and GUCTL1[23:21] := 1 when the
// gate holds; every other bit as read.
inline uint32_t guctl1HostWord(uint32_t before, bool resumeBit, bool hostField)
{
  uint32_t v = before;
  if (resumeBit) v |= kGuctl1ResumeOpmodeHsHost;
  if (hostField) v = (v & ~kGuctl1HostFieldMask) | kGuctl1HostFieldValue;
  return v;
}
inline bool knownIp(uint32_t gsnpsid)
{
  const uint32_t ip = gsnpsid >> 16;
  return ip == kIpDwc3 || ip == kIpDwc31 || ip == kIpDwc32;
}

// A bit of a global register that a host loan wants set. The loan stores it only when it reads clear (a word that reads all
// ones, a bus fault, has it set: nothing is stored). It is a setting, not a gate: a bit that does not read back is reported by
// the caller, never a reason to refuse a role. The return writes the word as the switch found it (the GUCTL rule next to it).
template <class Hal> bool setLoanBit(Hal &h, uint32_t off, uint32_t bit, unsigned &stores)
{
  const uint32_t before = h.rd(pianohw::kDwc3 + off);
  if (before & bit) return false;
  h.wr(pianohw::kDwc3 + off, before | bit);
  ++stores;
  return true;
}

struct CoreWords {
  uint32_t gctl = 0, gsts = 0, guctl = 0, gusb2 = 0, gusb3 = 0, gevntsiz = 0, dctl = 0, dsts = 0, qsGeneral = 0, qsHs = 0, qsSs = 0;
  uint32_t guctl1 = 0, guctl3 = 0;
};
template <class Hal> CoreWords readCoreWords(Hal &h)
{
  using namespace pianohw;
  CoreWords w;
  w.gctl = h.rd(kDwc3 + kGctl);
  w.gsts = h.rd(kDwc3 + kGsts);
  w.guctl = h.rd(kDwc3 + kGuctl);
  w.guctl1 = h.rd(kDwc3 + kGuctl1);
  w.guctl3 = h.rd(kDwc3 + kGuctl3);
  w.gusb2 = h.rd(kDwc3 + kGusb2PhyCfg);
  w.gusb3 = h.rd(kDwc3 + kGusb3PipeCtl);
  w.gevntsiz = h.rd(kDwc3 + kGevntSiz);
  w.dctl = h.rd(kDwc3 + kDctl);
  w.dsts = h.rd(kDwc3 + kDsts);
  w.qsGeneral = h.rd(kQscratch + kQsGeneralCfg);
  w.qsHs = h.rd(kQscratch + kQsHsPhyCtrl);
  w.qsSs = h.rd(kQscratch + kQsSsPhyCtrl);
  return w;
}
constexpr uint32_t kOverrideHs = pianohw::kQsUtmiOtgVbusValid | pianohw::kQsSwSessvldSel, kOverrideSs = pianohw::kQsLane0PwrPresent;

struct SwitchResult {
  bool ok = false;
  const char *why = "";
  uint32_t gsnpsid = 0, gversion = 0;
  CoreWords found, now;
  bool wasRunning = false, devHalted = false, csftrst = false, gctlReset = false, hostMode = false;
  bool ssOverrideCleared = false, hsOverrideCleared = false, utmiSelected = false, utmiPartial = false;
  bool resumeHsSet = false;      // GUCTL1.RESUME_OPMODE_HS_HOST read clear as found and was stored for the loan
  bool hostFieldRule = false;    // GUCTL1[23:21]: Android's gate (DWC_usb31, GVERSION > 1.70a) holds for the words this core answered
  bool hostFieldSet = false;     // ... and the switch stored the field (the return gives the whole word as found)
  bool clkGatingRule = false;    // GCTL.DSBLCLKGTNG: Linux's STAR 4846132 rule holds for the words this core answered
  bool clkGatingSet = false;     // ... and the switch stored the bit with the host role (the return gives the bit as found)
  uint32_t ghwparams0 = 0, ghwparams1 = 0;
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
// The UTMI clock as the PIPE clock (dwc3-qcom's sequence: the PIPE clock off, both selects, the PIPE clock on, 100 us each).
template <class Hal> bool selectUtmiAsPipe(Hal &h, unsigned &stores, unsigned &glueStores)
{
  using namespace pianohw;
  const uint64_t cfg = kQscratch + kQsGeneralCfg;
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) | kQsPipeUtmiClkDis, stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw, stores, glueStores)) return false;
  h.delayUs(100);
  if (!glueStore(h, kQsGeneralCfg, h.rd(cfg) & ~kQsPipeUtmiClkDis, stores, glueStores)) return false;
  return true;
}

// Device (the firmware's, or PianoDwc3's before a timed hand-off) -> host. Order: the device controller stopped and its event
// interrupt masked; the glue (VBUS/session override off: the host role; the UTMI clock as PIPE clock, before the soft reset so the
// PIPE domain has a clock); the device-side soft reset (DCTL.CSFTRST, as Linux's core init from a non-host role); GCTL.CORESOFTRESET
// by the policy; the PHY suspend bits off; PRTCAPDIR = host (one GCTL write, with GCTL.DSBLCLKGTNG when Linux's STAR 4846132 rule
// holds for this core: clear again at the return, where Linux's stays set for both roles) and HSTINAUTORETRY; GUCTL1.
// RESUME_OPMODE_HS_HOST (the loan's bit, the same) and GUCTL1[23:21] := 1 (Android's host value; one GUCTL1 store); GSTS.CURMOD read back as host.
template <class Hal> SwitchResult hostSwitch(Hal &h, const HostPolicy &policy)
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
  r.found = readCoreWords(h);
  // The words of the clock-gating rule (STAR 4846132): static parameters of the core, read once.
  r.ghwparams0 = rd(kGhwparams0);
  r.ghwparams1 = rd(kGhwparams1);
  r.clkGatingRule = needsDsblClkGtng(r.gsnpsid, r.gversion, r.ghwparams0, r.ghwparams1);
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
    r.now = readCoreWords(h);
    return r;
  }
  auto clearOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool &cleared) {
    if (!(found & mask)) return true;
    cleared = glueStore(h, reg, h.rd(kQscratch + reg) & ~mask, r.stores, r.glueStores);
    return cleared;
  };
  if (!clearOverride(kQsSsPhyCtrl, kOverrideSs, r.found.qsSs, r.ssOverrideCleared) ||
      !clearOverride(kQsHsPhyCtrl, kOverrideHs, r.found.qsHs, r.hsOverrideCleared)) {
    r.why = "the glue clocks read off before a QSCRATCH store: not written (K:7dffd78b342d)";
    r.now = readCoreWords(h);
    return r;
  }
  if (policy.utmiAsPipe && (!utmiAsPipeBits(r.found.qsGeneral) || (r.found.qsGeneral & kQsPipeUtmiClkDis))) {
    const unsigned before = r.glueStores;
    if (!selectUtmiAsPipe(h, r.stores, r.glueStores)) {
      r.utmiPartial = r.glueStores != before;
      r.why = "the glue clocks read off before a QSCRATCH store: not written (K:7dffd78b342d)";
      r.now = readCoreWords(h);
      return r;
    }
    r.utmiSelected = true;
  }
  if (mode != kPrtcapHost) {
    wr(kDctl, (rd(kDctl) & ~(kDctlRunStop | kDctlUlstChngReqMask)) | kDctlCsftrst);
    r.csftrst = waitBits(h, kDwc3 + kDctl, kDctlCsftrst, 0, 250000, 1000, &r.csftrstUs);
    if (!r.csftrst) {
      r.why = "DCTL.CSFTRST did not clear within 250 ms (no PIPE clock?)";
      r.now = readCoreWords(h);
      return r;
    }
    h.sleepMs(50);   // the PHY-domain synchronisation DWC_usb31 1.80a and before need after the soft reset; harmless later
  }
  if (policy.coreSoftReset == 1 || (policy.coreSoftReset == 2 && mode != kPrtcapHost && needsGctlSoftReset(r.gsnpsid, r.gversion))) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    r.gctlReset = true;
  }
  wr(kGusb2PhyCfg, rd(kGusb2PhyCfg) & ~(kGusb2PhySusphy | kGusb2PhyEnblslpm));
  wr(kGusb3PipeCtl, rd(kGusb3PipeCtl) & ~kGusb3PipeSusphy);
  // GCTL: the host role, and in the same write the clock-gating bit the loan wants when the rule holds and it reads clear now
  // (a core reset above may have taken a bit the firmware had set).
  const uint32_t gctl = rd(kGctl);
  r.clkGatingSet = r.clkGatingRule && policy.clockGatingOff && !(gctl & kGctlDsblClkGtng);
  wr(kGctl, (gctl & ~kGctlPrtcapMask) | kPrtcapHost << kGctlPrtcapShift | (r.clkGatingSet ? kGctlDsblClkGtng : 0));
  if (policy.autoRetry) wr(kGuctl, rd(kGuctl) | kGuctlHstInAutoRetry);
  // After both soft resets (a core reset gives GUCTL1 its reset value) and with the core in the host role. One store carries the
  // loan's RESUME_OPMODE_HS_HOST bit and Android's GUCTL1[23:21] := 1 (a word that reads all ones, a bus fault, is never stored).
  r.hostFieldRule = needsGuctl1HostField(r.gsnpsid, r.gversion);
  {
    const uint32_t before = rd(kGuctl1);
    if (before != ~0u) {
      const bool wantBit = policy.resumeHsTerminations && !(before & kGuctl1ResumeOpmodeHsHost);
      const bool wantField = policy.hostField && r.hostFieldRule && (before & kGuctl1HostFieldMask) != kGuctl1HostFieldValue;
      if (wantBit || wantField) {
        wr(kGuctl1, guctl1HostWord(before, wantBit, wantField));
        r.resumeHsSet = wantBit;
        r.hostFieldSet = wantField;
      }
    }
  }
  r.hostMode = waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 1, 10000, 100, &r.curmodUs);
  r.now = readCoreWords(h);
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
  bool hostBitsRestored = false;   // the loan's GUCTL1 word and GCTL.DSBLCLKGTNG read as the switch found them (a miss is reported, not fatal)
  CoreWords now;
  unsigned stores = 0, glueStores = 0;
};
// Host -> device, the xHCI halted first (xhciStop): GCTL.CORESOFTRESET by the policy, PRTCAPDIR = device (in the same GCTL write
// the loan's DSBLCLKGTNG bit as found), the PHY and GUCTL words and the VBUS/session override as the switch found them (the glue
// store behind its gate), GUCTL1 as found. The UTMI-as-PIPE selection stays (PianoDwc3 selects it for its device mode too).
// PianoDwc3's takeover then resets and programs the device side itself.
template <class Hal> BackResult backToDevice(Hal &h, const SwitchResult &sw, const HostPolicy &policy)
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
  if (sw.utmiPartial) {
    constexpr uint32_t mask = kQsPipeUtmiClkDis | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
    const uint32_t cfg = h.rd(kQscratch + kQsGeneralCfg);
    if (!glueStore(h, kQsGeneralCfg, (cfg & ~mask) | (sw.found.qsGeneral & mask), b.stores, b.glueStores) ||
        ((h.rd(kQscratch + kQsGeneralCfg) ^ sw.found.qsGeneral) & mask)) {
      b.why = "the PIPE clock configuration was not restored";
      return b;
    }
  }
  if (policy.coreSoftReset == 1 || (policy.coreSoftReset == 2 && needsGctlSoftReset(sw.gsnpsid, sw.gversion))) {
    wr(kGctl, rd(kGctl) | kGctlCoreSoftReset);
    h.sleepMs(100);
    wr(kGctl, rd(kGctl) & ~kGctlCoreSoftReset);
    b.gctlReset = true;
  }
  // GCTL: the device role, and in the same write the loan's clock-gating bit as found (clock gating stays off while the core
  // is a host: STAR 4846132).
  uint32_t gctl = rd(kGctl) & ~kGctlPrtcapMask;
  if (sw.clkGatingSet) gctl = (gctl & ~kGctlDsblClkGtng) | (sw.found.gctl & kGctlDsblClkGtng);
  wr(kGctl, gctl | kPrtcapDevice << kGctlPrtcapShift);
  wr(kGusb2PhyCfg, sw.found.gusb2);
  wr(kGusb3PipeCtl, sw.found.gusb3);
  wr(kGuctl, sw.found.guctl);
  if (sw.resumeHsSet || sw.hostFieldSet) wr(kGuctl1, sw.found.guctl1);
  if (prtcap(rd(kGctl)) != kPrtcapDevice || !waitBits(h, kDwc3 + kGsts, kGstsCurmodMask, 0, 10000, 100, nullptr)) {
    b.why = "GCTL.PRTCAPDIR or GSTS.CURMOD does not read the device role";
    b.now = readCoreWords(h);
    return b;
  }
  auto restoreOverride = [&](uint32_t reg, uint32_t mask, uint32_t found, bool cleared) {
    if (!cleared) return true;
    const uint32_t cfg = h.rd(kQscratch + reg);
    return glueStore(h, reg, (cfg & ~mask) | (found & mask), b.stores, b.glueStores);
  };
  if (!restoreOverride(kQsSsPhyCtrl, kOverrideSs, sw.found.qsSs, sw.ssOverrideCleared) ||
      !restoreOverride(kQsHsPhyCtrl, kOverrideHs, sw.found.qsHs, sw.hsOverrideCleared)) {
    b.why = "the glue clocks read off before a QSCRATCH store: the override is not restored (K:7dffd78b342d)";
    b.now = readCoreWords(h);
    return b;
  }
  b.now = readCoreWords(h);
  if (((b.now.qsSs ^ sw.found.qsSs) & kOverrideSs) || ((b.now.qsHs ^ sw.found.qsHs) & kOverrideHs)) {
    b.why = "the VBUS/session override did not read back";
    return b;
  }
  b.overrideRestored = sw.ssOverrideCleared || sw.hsOverrideCleared;
  // The loan's two bits read as the switch found them (GUCTL1 as a whole word: the return wrote it; all ones never matches).
  b.hostBitsRestored = b.now.guctl1 == sw.found.guctl1 && ((b.now.gctl ^ sw.found.gctl) & kGctlDsblClkGtng) == 0;
  b.ok = true;
  return b;
}

// ---------------------------------------------------------------------------------------------------------- xHCI registers
struct XhciAt {
  uint64_t op = 0, rt = 0, db = 0;
};
inline XhciAt xhciAt(const Xhci &x) { return {kXhci + x.capLength, kXhci + x.rtsOff, kXhci + x.dbOff}; }

// The capability words, loaded and checked (the survey's decoder).
template <class Hal> Xhci readCaps(Hal &h)
{
  Xhci x;
  for (unsigned i = 0; i < 8; ++i) x.cap[i] = h.rd(kXhci + 4 * i);
  x.caps = true;
  decodeCaps(x);
  return x;
}

inline uint64_t portscAt(const Xhci &x, unsigned port /* 1-based */) { return xhciAt(x).op + kOpPortBase + kOpPortStride * (port - 1); }
// The protocol of a port from the survey's walk (0 unknown, else the major revision).
inline unsigned portMajor(const Xhci &x, unsigned port)
{
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    if (p.portCount && port >= p.portOffset && port < unsigned(p.portOffset) + p.portCount) return p.major;
  }
  return 0;
}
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
