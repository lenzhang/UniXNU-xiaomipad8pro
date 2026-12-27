// SPDX-License-Identifier: GPL-2.0-or-later
// The DWC3 core, its glue and its xHCI as a register model for the host tests: what the role switch and the xHCI stop load and store,
// with the rules a store breaks collected as violations.
#pragma once
#include "XhciHost.h"
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace coremodel {
constexpr uint32_t kGuctl = 0xc12c;   // bit 14, HSTINAUTORETRY: nothing here writes it

using namespace pianousbhost;
using namespace pianohw;

struct Model {
  // GCC gates
  bool gdsc = true, master = true, sleep = true, cfgNoc = true, aggre = true;
  int dropClockAfterStores = -1;   // the aggre clock goes off after this many stores (-1: never)
  // DWC3
  uint32_t gsnpsid = 0x33310000, gversion = 0x3230302a;   // DWC_usb31 2.00a: no GCTL soft reset by Linux's rule
  uint32_t gctl = kPrtcapDevice << kGctlPrtcapShift, gsts = 0, guctl = 0x0c808010, gusb2 = kGusb2PhySusphy | kGusb2PhyEnblslpm | 0x1400,
           gusb3 = kGusb3PipeSusphy | 0x0100000, gevntsiz = 0x1000, dctl = kDctlRunStop, dsts = 0;
  uint32_t guctl1 = 0x81200000;   // two unrelated bits as Linux's core init leaves them; RESUME_OPMODE_HS_HOST clear
  bool guctl1Fault = false, guctl1ReadOnly = false;   // reads all ones (a bus fault); stores ignored
  uint32_t ghwparams0 = 0x00001202, ghwparams1 = 0x01002000 | 1u << 24;   // dual-role (MODE 2), power optimisation "clock"
  bool gctlDropDsbl = false, gctlForceDsbl = false;   // GCTL.DSBLCLKGTNG: stores dropped; reads set whatever is stored
  int csftrstReads = 0, haltReads = 0;
  bool deviceCanHalt = true, deviceRoleStuck = false;
  bool phyClock = false;   // the USB 3 PHY runs: the PIPE clock with the UTMI clock not selected in its place
  bool pipeClock() const { return !(qsGeneral & kQsPipeUtmiClkDis) && (phyClock || utmiAsPipeBits(qsGeneral)); }
  uint32_t qsGeneral = 0, qsExtra = 0, qsHs = kQsUtmiOtgVbusValid | kQsSwSessvldSel | 0x10, qsSs = kQsLane0PwrPresent;
  // xHCI
  uint32_t cap[8] = {0x01100020, 0x02000140, 0x0, 0x0, 0x0220fe6d, 0x480, 0x440, 0x0};   // 64 slots, 1 intr, 2 ports, PPC 1
  uint32_t usbcmd = 0, usbsts = kUsbStsHalted | kUsbStsCnr, config = 0;
  int cnrReads = 3, hcrstReads = 0;
  bool resetCnrStuck = false;
  bool running = false;   // Apple's driver has it: its own start and root ports are modelled too
  uint32_t portsc[2] = {kPortPp, kPortPp};
  uint64_t crcr = 0, dcbaap = 0, erstba = 0, erdp = 0;
  uint32_t iman = 0, erstsz = 0;
  // records
  std::vector<std::string> violations;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  unsigned glueStores = 0, xhciStores = 0;
  uint64_t timeUs = 0;

  bool coreOn() const { return gdsc && master && cfgNoc && aggre; }
  bool glueOn() const { return coreOn() && sleep; }
  void violation(const std::string &s) { violations.push_back(s); }
  uint64_t op() const { return kXhci + (cap[0] & 0xff); }
  uint64_t rt() const { return kXhci + (cap[6] & ~0x1fu); }
  uint32_t gccWord(uint32_t off) const
  {
    if (off == kGccUsb30Gdsc) return gdsc ? kGdscPwrOn : 0;
    const bool on = off == kGccUsb30Master ? master : off == kGccUsb30Sleep ? sleep : off == kGccCfgNocUsb3Axi ? cfgNoc
                    : off == kGccAggreUsb3Axi ? aggre : true;
    return on ? kCbcrClkEnable : kCbcrClkOff;
  }
  uint32_t stuckErstsz = 0;
  void hcrst()
  {
    if (!(usbsts & kUsbStsHalted)) violation("HCRST while running");
    usbcmd = kUsbCmdHcrst;
    running = false;
    hcrstReads = 2;
    cnrReads = 2;
    usbsts |= kUsbStsCnr;
    crcr = dcbaap = erstba = erdp = 0;
    config = 0;
    iman = 0;
    erstsz = stuckErstsz;
  }
  uint32_t rd(uint64_t pa)
  {
    if (pa >= kGcc && pa < kGcc + 0x100000) return gccWord(uint32_t(pa - kGcc));
    if (!coreOn()) violation("a core load with the core unclocked");
    if (pa == kDwc3 + kGsnpsid) return gsnpsid;
    if (pa == kDwc3 + kGversion) return gversion;
    if (pa == kDwc3 + kGctl) return gctl;
    if (pa == kDwc3 + kGsts) return gsts;
    if (pa == kDwc3 + kGuctl) return guctl;
    if (pa == kDwc3 + kGusb2PhyCfg) return gusb2;
    if (pa == kDwc3 + kGusb3PipeCtl) return gusb3;
    if (pa == kDwc3 + kGevntSiz) return gevntsiz;
    // GUCTL1 and the two GHWPARAMS at their addresses in the core (literal: the constants under test must name these).
    if (pa == kDwc3 + 0xc11c) return guctl1Fault ? ~0u : guctl1;
    if (pa == kDwc3 + 0xc140) return ghwparams0;
    if (pa == kDwc3 + 0xc144) return ghwparams1;
    if (pa == kDwc3 + kDctl) {
      if ((dctl & kDctlCsftrst) && pipeClock() && --csftrstReads <= 0) dctl &= ~kDctlCsftrst;
      return dctl;
    }
    if (pa == kDwc3 + kDsts) {
      if (deviceCanHalt && !(dctl & kDctlRunStop) && --haltReads <= 0) dsts |= kDstsDevCtrlHlt;
      return dsts;
    }
    if (pa == kQscratch + kQsGeneralCfg) return qsGeneral;
    if (pa == kQscratch + kQscratchExtraInp) return qsExtra;
    if (pa == kQscratch + kQsHsPhyCtrl) return qsHs;
    if (pa == kQscratch + kQsSsPhyCtrl) return qsSs;
    if (pa >= kXhci && pa < kXhci + 0x20) return cap[(pa - kXhci) / 4];
    const uint64_t o = op(), r = rt();
    if (pa == o + kOpUsbCmd) {
      if ((usbcmd & kUsbCmdHcrst) && --hcrstReads <= 0) usbcmd &= ~kUsbCmdHcrst;
      return usbcmd;
    }
    if (pa == o + kOpUsbSts) {
      if ((usbsts & kUsbStsCnr) && !(usbcmd & kUsbCmdHcrst) && !resetCnrStuck && --cnrReads <= 0) usbsts &= ~kUsbStsCnr;
      return usbsts;
    }
    for (unsigned i = 0; i < 2; ++i)
      if (pa == o + kOpPortBase + i * kOpPortStride) return portsc[i];
    if (pa == o + kOpConfig) return config;
    if (pa == o + kOpCrcr) return uint32_t(crcr & kCrcrCrr);   // the pointer reads as 0
    if (pa == o + kOpCrcr + 4) return 0;
    if (pa == o + kOpDcbaap) return uint32_t(dcbaap);
    if (pa == o + kOpDcbaap + 4) return uint32_t(dcbaap >> 32);
    if (pa == r + kRtIr0 + kIrIman) return iman;
    if (pa == r + kRtIr0 + kIrErstsz) return erstsz;
    if (pa == r + kRtIr0 + kIrErstba) return uint32_t(erstba);
    if (pa == r + kRtIr0 + kIrErstba + 4) return uint32_t(erstba >> 32);
    if (pa == r + kRtIr0 + kIrErdp) return uint32_t(erdp);
    if (pa == r + kRtIr0 + kIrErdp + 4) return uint32_t(erdp >> 32);
    return 0;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    stores.push_back({pa, v});
    if (!coreOn()) {
      violation("a store with the core unclocked");
      return;
    }
    if (pa >= kQscratch && pa < kQscratch + 0x200) {
      ++glueStores;
      if (!glueOn()) violation("a QSCRATCH store with the glue clocks off (K:7dffd78b342d)");
      if (pa == kQscratch + kQsGeneralCfg) qsGeneral = v;
      else if (pa == kQscratch + kQscratchExtraInp) qsExtra = v;
      else if (pa == kQscratch + kQsHsPhyCtrl) qsHs = v;
      else if (pa == kQscratch + kQsSsPhyCtrl) qsSs = v;
      return;
    }
    if (pa == kDwc3 + kGctl) {
      if (v & kGctlCoreSoftReset) {
        guctl1 = 0;   // the core reset gives GUCTL1 its reset value
        v &= ~kGctlDsblClkGtng;   // and GCTL's DSBLCLKGTNG (reset value 0)
      }
      if (gctlDropDsbl) v &= ~kGctlDsblClkGtng;
      if (gctlForceDsbl) v |= kGctlDsblClkGtng;
      gctl = v;
      gsts = (gsts & ~kGstsCurmodMask) | (prtcap(v) == kPrtcapHost || deviceRoleStuck ? 1u : 0u);
      return;
    }
    if (pa == kDwc3 + kGuctl) { guctl = v; return; }
    if (pa == kDwc3 + 0xc11c) {
      if (!guctl1ReadOnly) guctl1 = v;
      return;
    }
    if (pa == kDwc3 + kGusb2PhyCfg) { gusb2 = v; return; }
    if (pa == kDwc3 + kGusb3PipeCtl) { gusb3 = v; return; }
    if (pa == kDwc3 + kGevntSiz) { gevntsiz = v; return; }
    if (pa == kDwc3 + kDctl) {
      if (v & kDctlUlstChngReqMask) violation("DCTL stored with a link state change request");
      if ((dctl & kDctlRunStop) && !(v & kDctlRunStop)) haltReads = 2;
      if (v & kDctlCsftrst) csftrstReads = 3;
      dctl = v;
      return;
    }
    if (pa >= kXhci && pa < kXhci + 0x8000) {
      ++xhciStores;
      if (prtcap(gctl) != kPrtcapHost) violation("an xHCI store with the core not in host mode");
      const uint64_t o = op();
      if (pa == o + kOpUsbCmd) {
        if (!running && (v & (kUsbCmdRun | kUsbCmdInte))) violation("xHCI restarted while retiring");
        if (v & kUsbCmdHcrst) {
          hcrst();
          return;
        }
        usbcmd = v;
        if (!(v & kUsbCmdRun)) usbsts |= kUsbStsHalted;
        return;
      }
      violation("a store outside USBCMD while retiring");
      return;
    }
    violation("a store outside the core, the glue and the xHCI");
  }
};

}  // namespace coremodel
