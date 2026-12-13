// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoUsbHost's level 5 (XhciHost.h) against a register model of the DWC3 core, its QSCRATCH glue, the GCC gates and
// an xHCI that executes a command ring and produces events into its event ring in the model's DMA memory:
//   - the gates: nothing stored with the core unclocked; no QSCRATCH store unless the glue clocks read on right before it (a clock
//     that drops mid-switch stops the switch before the glue store: K:7dffd78b342d); no xHCI store before PRTCAPDIR reads host;
//   - the switch order (device halted, glue, DCTL.CSFTRST, GCTL soft reset by the policy, SUSPHY off, PRTCAPDIR host) and the way back
//     (PRTCAPDIR device, the PHY words and the VBUS/session override as found);
//   - the xHCI: HCRST only while halted, CNR waited for, every 64-bit register high half first, the rings inside the region and aligned,
//     scratchpads handed over, no interrupt enabled, a No-Op completing with code 1 and its TRB's address, the command ring's link
//     after a wrap, event ring wrap and ERDP, a wrong completion code and a silent controller reported;
//   - the ports: power switched on, a connection seen, a USB 2 port reset to enabled + high speed, PED never stored as 1.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 xhcihost_host.cpp -o /tmp/xhcihost_host && /tmp/xhcihost_host
#include "XhciHost.h"
#include "AppleDmaReadback.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace pianousbhost;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

using namespace pianohw;

struct Model {
  // GCC gates
  bool gdsc = true, master = true, sleep = true, cfgNoc = true, aggre = true;
  int dropClockAfterStores = -1;   // the aggre clock goes off after this many stores (-1: never)
  // DWC3
  uint32_t gsnpsid = 0x33310000, gversion = 0x3230302a;   // DWC_usb31 2.00a: no GCTL soft reset by Linux's rule
  uint32_t gctl = kPrtcapDevice << kGctlPrtcapShift, gsts = 0, guctl = 0x0c808010, gusb2 = kGusb2PhySusphy | kGusb2PhyEnblslpm | 0x1400,
           gusb3 = kGusb3PipeSusphy | 0x0100000, gevntsiz = 0x1000, dctl = kDctlRunStop, dsts = 0;
  uint32_t guctl3 = 0x00010400;   // GUCTL3 (+0xc60c): read only by the switch
  uint32_t guctl1 = 0x81200000;   // two unrelated bits as Linux's core init leaves them; RESUME_OPMODE_HS_HOST clear
  bool guctl1Fault = false, guctl1ReadOnly = false;   // reads all ones (a bus fault); stores ignored
  uint32_t ghwparams0 = 0x00001202, ghwparams1 = 0x01002000 | 1u << 24;   // dual-role (MODE 2), power optimisation "clock"
  bool gctlDropDsbl = false, gctlForceDsbl = false;   // GCTL.DSBLCLKGTNG: stores dropped; reads set whatever is stored
  int csftrstReads = 0, haltReads = 0;
  bool deviceCanHalt = true, deviceRoleStuck = false;
  bool pipeClock = true;   // false: DCTL.CSFTRST never clears (no PIPE clock)
  uint32_t qsGeneral = 0, qsHs = kQsUtmiOtgVbusValid | kQsSwSessvldSel | 0x10, qsSs = kQsLane0PwrPresent;
  // xHCI
  uint32_t cap[8] = {0x01100020, 0x02000140, 0x0, 0x0, 0x0220fe6d, 0x480, 0x440, 0x0};   // 64 slots, 1 intr, 2 ports, PPC 1
  uint32_t usbcmd = 0, usbsts = kUsbStsHalted | kUsbStsCnr, pagesize = 1, config = 0, dnctrl = 0;
  int cnrReads = 3, hcrstReads = 0;
  bool resetCnrStuck = false;
  uint64_t crcr = 0, dcbaap = 0, erstba = 0, erdp = 0;
  uint32_t iman = 0, imod = 0, erstsz = 0;
  uint32_t portsc[2] = {0, 0};
  bool deviceOnPort1 = true;
  int prReads = 0;
  unsigned resetSpeed = 3;
  bool ignorePortReset = false, unplugOnReset = false;
  uint32_t completionCode = kCcSuccess;
  bool silent = false;   // the controller never answers a doorbell
  // command ring consumer and event ring producer
  uint64_t cmdDeq = 0;
  bool cmdCcs = true;
  uint64_t evtBase = 0;
  uint32_t evtSize = 0, evtEnq = 0;
  bool evtPcs = true;
  // the halves of 64-bit registers: the high half must come first
  std::map<uint64_t, bool> highWritten;
  // memory
  std::vector<uint8_t> mem;
  uint64_t bus = 0x0000000123450000ull;   // above 4 GiB: the high halves matter
  // records
  std::vector<std::string> violations;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  unsigned glueStores = 0, xhciStores = 0, doorbells = 0;
  uint64_t timeUs = 0;

  Model() : mem(0x4000 + 0x1000 * 4, 0) {}
  bool coreOn() const { return gdsc && master && cfgNoc && aggre; }
  bool glueOn() const { return coreOn() && sleep; }
  void violation(const std::string &s) { violations.push_back(s); }
  bool inMem(uint64_t a, uint64_t n) const { return a >= bus && a + n <= bus + mem.size(); }
  uint32_t mrd(uint64_t a)
  {
    if (!inMem(a, 4)) {
      violation("controller DMA read outside the region");
      return 0;
    }
    uint32_t v;
    std::memcpy(&v, &mem[a - bus], 4);
    return v;
  }
  void mwr(uint64_t a, uint32_t v)
  {
    if (!inMem(a, 4)) {
      violation("controller DMA write outside the region");
      return;
    }
    std::memcpy(&mem[a - bus], &v, 4);
  }
  uint64_t op() const { return kXhci + (cap[0] & 0xff); }
  uint64_t rt() const { return kXhci + (cap[6] & ~0x1fu); }
  uint64_t db() const { return kXhci + (cap[5] & ~3u); }
  uint32_t gccWord(uint32_t off) const
  {
    if (off == kGccUsb30Gdsc) return gdsc ? kGdscPwrOn : 0;
    const bool on = off == kGccUsb30Master ? master : off == kGccUsb30Sleep ? sleep : off == kGccCfgNocUsb3Axi ? cfgNoc
                    : off == kGccAggreUsb3Axi ? aggre : true;
    return on ? kCbcrClkEnable : kCbcrClkOff;
  }
  void postEvent(uint32_t d0, uint32_t d1, uint32_t d2, uint32_t control)
  {
    if (!evtSize) {
      violation("an event with no event ring");
      return;
    }
    const uint64_t at = evtBase + 16ull * evtEnq;
    mwr(at, d0);
    mwr(at + 4, d1);
    mwr(at + 8, d2);
    mwr(at + 12, (control & ~kTrbCycle) | (evtPcs ? kTrbCycle : 0));
    if (++evtEnq == evtSize) {
      evtEnq = 0;
      evtPcs = !evtPcs;
    }
    usbsts |= kUsbStsEint;
    iman |= kImanIp;
  }
  void doorbell()
  {
    ++doorbells;
    if (silent) return;
    if (usbsts & kUsbStsHalted) {
      violation("a doorbell while halted");
      return;
    }
    for (unsigned guard = 0; guard < 300; ++guard) {
      const uint32_t control = mrd(cmdDeq + 12);
      if (((control & kTrbCycle) != 0) != cmdCcs) return;
      const uint32_t type = trbType(control);
      if (type == kTrbLink) {
        const uint64_t next = uint64_t(mrd(cmdDeq)) | uint64_t(mrd(cmdDeq + 4)) << 32;
        if (control & kTrbToggle) cmdCcs = !cmdCcs;
        cmdDeq = next & ~0xfull;
        continue;
      }
      if (type == kTrbNoopCmd) postEvent(uint32_t(cmdDeq), uint32_t(cmdDeq >> 32), completionCode << 24, trbTypeField(kTrbCmdCompletion));
      else postEvent(uint32_t(cmdDeq), uint32_t(cmdDeq >> 32), uint32_t(kCcTrbError) << 24, trbTypeField(kTrbCmdCompletion));
      cmdDeq += 16;
    }
    violation("the command ring never ends");
  }
  void run()
  {
    if (!dcbaap || !evtSize || !cmdDeq) {
      usbsts |= kUsbStsHce;
      violation("RS with the data structures not set");
      return;
    }
    const uint32_t sp = hcsScratchpads(cap[2]);
    if (sp) {
      const uint64_t array = uint64_t(mrd(dcbaap)) | uint64_t(mrd(dcbaap + 4)) << 32;
      if (!inMem(array, 8ull * sp) || (array & 63)) violation("scratchpad array");
      for (uint32_t i = 0; i < sp; ++i) {
        const uint64_t page = uint64_t(mrd(array + 8 * i)) | uint64_t(mrd(array + 8 * i + 4)) << 32;
        if (!inMem(page, 0x1000) || (page & 0xfff)) violation("scratchpad page");
      }
    }
    usbsts &= ~kUsbStsHalted;
    // A device on port 1 shows its connection once the controller runs and the port has power.
    if (deviceOnPort1 && (portsc[0] & kPortPp) && !(portsc[0] & kPortCcs)) {
      portsc[0] |= kPortCcs | kPortCsc;
      postEvent(1u << 24, 0, kCcSuccess << 24, trbTypeField(kTrbPortStatusChange));
    }
  }
  uint32_t stuckErstsz = 0;
  void hcrst()
  {
    if (!(usbsts & kUsbStsHalted)) violation("HCRST while running");
    usbcmd = kUsbCmdHcrst;
    hcrstReads = 2;
    cnrReads = 2;
    usbsts |= kUsbStsCnr;
    crcr = dcbaap = erstba = erdp = 0;
    evtSize = 0;
    cmdDeq = 0;
    config = 0;
    iman = 0;
    erstsz = stuckErstsz;
    portsc[0] = deviceOnPort1 ? 0 : 0;
    portsc[1] = 0;
  }
  void write64(uint64_t base, uint64_t pa, uint32_t v, uint64_t &reg)
  {
    if (pa == base + 4) {
      highWritten[base] = true;
      reg = (reg & 0xffffffffull) | uint64_t(v) << 32;
      return;
    }
    if (!highWritten[base]) violation("a 64-bit register's low half before its high half");
    highWritten[base] = false;
    reg = (reg & ~0xffffffffull) | v;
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
    if (pa == kDwc3 + 0xc60c) return guctl3;
    if (pa == kDwc3 + 0xc140) return ghwparams0;
    if (pa == kDwc3 + 0xc144) return ghwparams1;
    if (pa == kDwc3 + kDctl) {
      if ((dctl & kDctlCsftrst) && pipeClock && --csftrstReads <= 0) dctl &= ~kDctlCsftrst;
      return dctl;
    }
    if (pa == kDwc3 + kDsts) {
      if (deviceCanHalt && !(dctl & kDctlRunStop) && --haltReads <= 0) dsts |= kDstsDevCtrlHlt;
      return dsts;
    }
    if (pa == kQscratch + kQsGeneralCfg) return qsGeneral;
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
    if (pa == o + kOpPageSize) return pagesize;
    if (pa == o + kOpConfig) return config;
    if (pa == o + kOpDnCtrl) return dnctrl;
    if (pa == o + kOpCrcr) return uint32_t(crcr & kCrcrCrr);   // the pointer reads as 0
    if (pa == o + kOpCrcr + 4) return 0;
    if (pa == o + kOpDcbaap) return uint32_t(dcbaap);
    if (pa == o + kOpDcbaap + 4) return uint32_t(dcbaap >> 32);
    for (unsigned i = 0; i < 2; ++i)
      if (pa == o + kOpPortBase + kOpPortStride * i) {
        if ((portsc[i] & kPortPr) && --prReads <= 0) {
          if (unplugOnReset) portsc[i] = kPortPp | kPortCsc;
          else portsc[i] = (portsc[i] & ~kPortPr & ~kPortSpeedMask) | kPortPrc | kPortPed | resetSpeed << 10;
          postEvent((i + 1) << 24, 0, kCcSuccess << 24, trbTypeField(kTrbPortStatusChange));
        }
        return portsc[i];
      }
    if (pa == r + kRtIr0 + kIrIman) return iman;
    if (pa == r + kRtIr0 + kIrImod) return imod;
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
    if (pa >= kQscratch && pa < kQscratch + 0x100) {
      ++glueStores;
      if (!glueOn()) violation("a QSCRATCH store with the glue clocks off (K:7dffd78b342d)");
      if (pa == kQscratch + kQsGeneralCfg) qsGeneral = v;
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
      const uint64_t o = op(), r = rt();
      if (pa == o + kOpUsbCmd) {
        if (v & (kUsbCmdInte | kUsbCmdHsee)) violation("an interrupt enabled");
        if (v & kUsbCmdHcrst) {
          hcrst();
          return;
        }
        const bool start = (v & kUsbCmdRun) && !(usbcmd & kUsbCmdRun);
        usbcmd = v;
        if (start) run();
        if (!(v & kUsbCmdRun)) usbsts |= kUsbStsHalted;
        return;
      }
      if (pa == o + kOpConfig) { config = v; return; }
      if (pa == o + kOpCrcr || pa == o + kOpCrcr + 4) {
        write64(o + kOpCrcr, pa, v, crcr);
        if (pa == o + kOpCrcr) {
          cmdDeq = crcr & ~0x3full;
          cmdCcs = crcr & kCrcrRcs;
          if (cmdDeq & 63) violation("command ring not 64-byte aligned");
        }
        return;
      }
      if (pa == o + kOpDcbaap || pa == o + kOpDcbaap + 4) {
        write64(o + kOpDcbaap, pa, v, dcbaap);
        if (pa == o + kOpDcbaap && (dcbaap & 63)) violation("DCBAA not 64-byte aligned");
        return;
      }
      for (unsigned i = 0; i < 2; ++i)
        if (pa == o + kOpPortBase + kOpPortStride * i) {
          if (v & kPortPed) violation("PORTSC stored with PED (disables the port)");
          portsc[i] &= ~(v & kPortChangeBits);
          if (v & kPortPp) portsc[i] |= kPortPp;
          if ((v & kPortPr) && !ignorePortReset) {
            portsc[i] |= kPortPr;
            prReads = 3;
          }
          return;
        }
      if (pa == r + kRtIr0 + kIrIman) {
        if (v & kImanIe) violation("IMAN.IE set");
        iman &= ~(v & kImanIp);
        return;
      }
      if (pa == r + kRtIr0 + kIrImod) { imod = v; return; }
      if (pa == r + kRtIr0 + kIrErstsz) { erstsz = v; return; }
      if (pa == r + kRtIr0 + kIrErstba || pa == r + kRtIr0 + kIrErstba + 4) {
        write64(r + kRtIr0 + kIrErstba, pa, v, erstba);
        if (pa == r + kRtIr0 + kIrErstba) {
          if (erstba & 63) violation("ERST not 64-byte aligned");
          if (!erstsz) violation("ERSTBA before ERSTSZ");
          evtBase = uint64_t(mrd(erstba)) | uint64_t(mrd(erstba + 4)) << 32;
          evtSize = mrd(erstba + 8) & 0xffff;
          evtEnq = 0;
          evtPcs = true;
          if (evtSize < 16 || (evtBase & 63) || !inMem(evtBase, 16ull * evtSize)) violation("event ring segment");
          if ((evtBase >> 16) != ((evtBase + 16ull * evtSize - 1) >> 16)) violation("event ring crosses 64 KiB");
        }
        return;
      }
      if (pa == r + kRtIr0 + kIrErdp || pa == r + kRtIr0 + kIrErdp + 4) {
        const uint64_t before = erdp;
        write64(r + kRtIr0 + kIrErdp, pa, v, erdp);
        if (pa == r + kRtIr0 + kIrErdp) erdp &= ~uint64_t(kErdpEhb);
        (void)before;
        return;
      }
      if (pa == db()) {
        if (v != 0) violation("doorbell 0 with a target");
        doorbell();
        return;
      }
      return;
    }
    violation("a store outside the core, the glue and the xHCI");
  }
};

struct TestHal {
  Model &m;
  uint32_t rd(uint64_t pa) { return m.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { m.wr(pa, v); }
  void delayUs(uint32_t us) { m.timeUs += us; }
  void sleepMs(uint32_t ms) { m.timeUs += 1000ull * ms; }
  bool glueClocked()
  {
    if (m.dropClockAfterStores >= 0 && int(m.stores.size()) >= m.dropClockAfterStores) m.aggre = false;
    const uint32_t g = m.rd(kGcc + kGccUsb30Gdsc);
    return (g & kGdscPwrOn) && !(m.rd(kGcc + kGccUsb30Master) & kCbcrClkOff) && !(m.rd(kGcc + kGccUsb30Sleep) & kCbcrClkOff) &&
           !(m.rd(kGcc + kGccCfgNocUsb3Axi) & kCbcrClkOff) && !(m.rd(kGcc + kGccAggreUsb3Axi) & kCbcrClkOff);
  }
  uint32_t memRd(uint32_t off)
  {
    if (off + 4 > m.mem.size()) {
      m.violation("CPU read outside the region");
      return 0;
    }
    uint32_t v;
    std::memcpy(&v, &m.mem[off], 4);
    return v;
  }
  void memWr(uint32_t off, uint32_t v)
  {
    if (off + 4 > m.mem.size()) {
      m.violation("CPU write outside the region");
      return;
    }
    std::memcpy(&m.mem[off], &v, 4);
  }
  void memBarrier() {}
  uint64_t dmaBus() const { return m.bus; }
};

bool clean(const Model &m)
{
  for (const std::string &v : m.violations) std::printf("  violation: %s\n", v.c_str());
  return m.violations.empty();
}

// How many of the model's stores from index `from` on went to pa.
size_t storesTo(const Model &m, uint64_t pa, size_t from = 0)
{
  size_t n = 0;
  for (size_t i = from; i < m.stores.size(); ++i) n += m.stores[i].first == pa;
  return n;
}

// The whole level 5 path on a model; returns the pieces for the checks.
struct Run {
  SwitchResult sw;
  Xhci x;
  RingLayout l;
  ResetResult reset;
  InitResult init;
  RunResult run;
  NoopResult noop;
  PortsResult ports;
};
Run bringUp(Model &m, const HostPolicy &policy = {})
{
  TestHal h{m};
  Run r;
  r.sw = hostSwitch(h, policy);
  if (!r.sw.ok) return r;
  r.x = readCaps(h);
  r.l = ringLayout(r.x, 8);
  Rings rings;
  rings.l = r.l;
  rings.bus = m.bus;
  if (r.l.error || r.l.bytes > m.mem.size()) return r;
  r.reset = xhciReset(h, r.x);
  if (!r.reset.ok) return r;
  r.init = xhciInit(h, r.x, rings);
  if (!r.init.ok) return r;
  r.ports = portsUp(h, r.x);
  r.run = xhciRun(h, r.x);
  if (!r.run.ok) return r;
  r.noop = noop(h, r.x, rings);
  return r;
}

void testSwitch()
{
  // The firmware's device mode (RUN_STOP set, override on, SUSPHY set): to host.
  Model m;
  TestHal h{m};
  const SwitchResult sw = hostSwitch(h, HostPolicy{});
  CHECK(sw.ok);
  CHECK(sw.wasRunning && sw.devHalted && sw.csftrst && !sw.gctlReset && sw.ssOverrideCleared && sw.hsOverrideCleared && sw.utmiSelected && sw.hostMode);
  CHECK(prtcap(m.gctl) == kPrtcapHost && (m.gsts & 3) == 1);
  CHECK(!(m.gusb2 & (kGusb2PhySusphy | kGusb2PhyEnblslpm)) && (m.gusb2 & 0x1400) && !(m.gusb3 & kGusb3PipeSusphy));
  CHECK(m.guctl & kGuctlHstInAutoRetry);
  CHECK(m.guctl1 == (0x81200000u | kGuctl1ResumeOpmodeHsHost) && sw.resumeHsSet && sw.found.guctl1 == 0x81200000);
  CHECK(sw.clkGatingRule && sw.clkGatingSet && (m.gctl & kGctlDsblClkGtng));
  CHECK(!(m.qsHs & kOverrideHs) && (m.qsHs & 0x10) && !(m.qsSs & kOverrideSs));
  CHECK(utmiAsPipeBits(m.qsGeneral) && !(m.qsGeneral & kQsPipeUtmiClkDis));
  CHECK(m.gevntsiz & kGevntSizIntMask);
  CHECK(!(m.dctl & kDctlRunStop));
  CHECK(m.glueStores == 5 && sw.glueStores == 5);
  CHECK(m.xhciStores == 0);
  CHECK(clean(m));
  // Order: the glue before the device soft reset, PRTCAPDIR last among the core words but GUCTL and the loan's GUCTL1 bit.
  int glue = -1, csftrst = -1, prtcapAt = -1, guctl1At = -1;
  for (size_t i = 0; i < m.stores.size(); ++i) {
    const auto &s = m.stores[i];
    if (s.first >= kQscratch && s.first < kQscratch + 0x100 && glue < 0) glue = int(i);
    if (s.first == kDwc3 + kDctl && (s.second & kDctlCsftrst)) csftrst = int(i);
    if (s.first == kDwc3 + kGctl && prtcap(s.second) == kPrtcapHost) prtcapAt = int(i);
    if (s.first == kDwc3 + kGuctl1) guctl1At = int(i);
  }
  CHECK(glue >= 0 && csftrst > glue && prtcapAt > csftrst && guctl1At > prtcapAt);
  // One GCTL store, the host role with the loan's clock-gating bit in the same word.
  CHECK(storesTo(m, kDwc3 + kGctl) == 1 && (m.stores[size_t(prtcapAt)].second & kGctlDsblClkGtng));

  // Back to device: PRTCAPDIR device, the PHY words, GUCTL, the loan's GUCTL1 bit and the override as found.
  const BackResult b = backToDevice(h, sw, HostPolicy{});
  CHECK(b.ok && b.overrideRestored && !b.gctlReset && b.hostBitsRestored);
  CHECK(prtcap(m.gctl) == kPrtcapDevice && m.gusb2 == sw.found.gusb2 && m.gusb3 == sw.found.gusb3 && m.guctl == sw.found.guctl);
  CHECK(m.guctl1 == sw.found.guctl1 && (m.gctl & kGctlDsblClkGtng) == (sw.found.gctl & kGctlDsblClkGtng));
  CHECK((m.qsHs & kOverrideHs) == kOverrideHs && (m.qsSs & kOverrideSs));
  CHECK(clean(m));

  // DWC_usb31 1.80a: the GCTL soft reset by Linux's rule, there and back; policy 0 never, 1 always. A core reset gives GUCTL1
  // its reset value, so the loan's bit is stored after it at the switch, and the return writes the word as found (the reset on
  // the way back would else take the firmware's other bits with it).
  Model o;
  o.gversion = 0x3138302a;
  TestHal ho{o};
  const SwitchResult so = hostSwitch(ho, HostPolicy{});
  CHECK(so.ok && so.gctlReset && o.timeUs >= 150000 && so.resumeHsSet && (o.guctl1 & kGuctl1ResumeOpmodeHsHost));
  int coreReset = -1, bitStore = -1;
  for (size_t i = 0; i < o.stores.size(); ++i) {
    if (o.stores[i].first == kDwc3 + kGctl && (o.stores[i].second & kGctlCoreSoftReset)) coreReset = int(i);
    if (o.stores[i].first == kDwc3 + kGuctl1) bitStore = int(i);
  }
  CHECK(coreReset >= 0 && bitStore > coreReset);
  const size_t backFrom = o.stores.size();
  const BackResult bo = backToDevice(ho, so, HostPolicy{});
  CHECK(bo.gctlReset && bo.hostBitsRestored && o.guctl1 == so.found.guctl1 && storesTo(o, kDwc3 + kGuctl1, backFrom) == 1);
  Model p;
  p.gversion = 0x3138302a;
  TestHal hp{p};
  HostPolicy never;
  never.coreSoftReset = 0;
  CHECK(hostSwitch(hp, never).ok && !hostSwitch(hp, never).gctlReset);
  Model a;
  TestHal ha{a};
  HostPolicy always;
  always.coreSoftReset = 1;
  CHECK(hostSwitch(ha, always).gctlReset);
  CHECK(needsGctlSoftReset(0x5533290a, 0) && needsGctlSoftReset(0x33310000, 0x3138302a) && !needsGctlSoftReset(0x33310000, 0x3139302a) &&
        !needsGctlSoftReset(0x33320000, 0));
  // UTMI-as-PIPE already selected: no glue store for it; policy off: none either.
  Model u;
  u.qsGeneral = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
  TestHal hu{u};
  CHECK(hostSwitch(hu, HostPolicy{}).ok && u.glueStores == 2);
  Model v;
  TestHal hv{v};
  HostPolicy noUtmi;
  noUtmi.utmiAsPipe = false;
  CHECK(hostSwitch(hv, noUtmi).ok && v.glueStores == 2 && !v.qsGeneral);
  // The firmware left the device controller stopped: no RUN_STOP store, the soft reset still.
  Model s;
  s.dctl = 0;
  s.dsts = kDstsDevCtrlHlt;
  TestHal hs{s};
  const SwitchResult ss = hostSwitch(hs, HostPolicy{});
  CHECK(ss.ok && !ss.wasRunning && ss.devHalted && ss.csftrst);
  CHECK(clean(s));
}

// GUCTL1.RESUME_OPMODE_HS_HOST: the loan's bit (Linux's snps,resume-hs-terminations rule for this board), stored at the switch
// and as found again at the return; a setting, never a gate.
void testResumeHs()
{
  // The register and the bit as Linux names them (GUCTL1 0xc11c, RESUME_OPMODE_HS_HOST bit 10).
  CHECK(kGuctl1 == 0xc11c && kGuctl1ResumeOpmodeHsHost == 0x400u);
  // Set as found (the firmware, or Linux before us, left it): no GUCTL1 store there or back; the unrelated bits stay.
  Model kept;
  kept.guctl1 = 0x81200000u | kGuctl1ResumeOpmodeHsHost;
  TestHal hk{kept};
  const SwitchResult sk = hostSwitch(hk, HostPolicy{});
  const BackResult bk = backToDevice(hk, sk, HostPolicy{});
  CHECK(sk.ok && !sk.resumeHsSet && bk.ok && bk.hostBitsRestored);
  CHECK(kept.guctl1 == (0x81200000u | kGuctl1ResumeOpmodeHsHost) && storesTo(kept, kDwc3 + kGuctl1) == 0);
  CHECK(clean(kept));

  // The policy off: the switch leaves GUCTL1 alone.
  Model off;
  TestHal ho{off};
  HostPolicy noBit;
  noBit.resumeHsTerminations = false;
  const SwitchResult so = hostSwitch(ho, noBit);
  CHECK(so.ok && !so.resumeHsSet && off.guctl1 == 0x81200000 && storesTo(off, kDwc3 + kGuctl1) == 0);
  CHECK(backToDevice(ho, so, noBit).hostBitsRestored);

  // A bus fault (GUCTL1 reads all ones): nothing stored there or back, nothing owed; the switch still reaches host mode.
  Model fault;
  fault.guctl1Fault = true;
  TestHal hf{fault};
  const SwitchResult sf = hostSwitch(hf, HostPolicy{});
  CHECK(sf.ok && !sf.resumeHsSet && sf.found.guctl1 == ~0u && storesTo(fault, kDwc3 + kGuctl1) == 0);
  const BackResult bf = backToDevice(hf, sf, HostPolicy{});
  CHECK(bf.ok && bf.hostBitsRestored && storesTo(fault, kDwc3 + kGuctl1) == 0);
  CHECK(clean(fault));

  // One store at the switch, the last one, carrying nothing but the bit: the two unrelated bits read as found.
  Model one;
  TestHal hn{one};
  const SwitchResult sn = hostSwitch(hn, HostPolicy{});
  CHECK(sn.ok && storesTo(one, kDwc3 + kGuctl1) == 1 && one.stores.back().first == kDwc3 + kGuctl1);
  CHECK(one.stores.back().second == (0x81200000u | kGuctl1ResumeOpmodeHsHost));

  // The return writes the word as the switch found it (the GUCTL rule), one store, whatever GUCTL1 reads then: a bit that changed
  // during the loan, a register that ignores the store (reported: the device role is not refused), one that cannot be read.
  Model other;
  TestHal hr{other};
  const SwitchResult sr = hostSwitch(hr, HostPolicy{});
  other.guctl1 |= 1u << 16;
  const size_t backFrom = other.stores.size();
  const BackResult br = backToDevice(hr, sr, HostPolicy{});
  CHECK(br.ok && br.hostBitsRestored && storesTo(other, kDwc3 + kGuctl1, backFrom) == 1 && other.guctl1 == sr.found.guctl1);
  CHECK(other.stores[backFrom + 4].first == kDwc3 + kGuctl1 && other.stores[backFrom + 4].second == sr.found.guctl1);

  Model stuck;
  TestHal hs{stuck};
  const SwitchResult st = hostSwitch(hs, HostPolicy{});
  stuck.guctl1ReadOnly = true;
  const BackResult bs = backToDevice(hs, st, HostPolicy{});
  CHECK(bs.ok && !bs.hostBitsRestored && storesTo(stuck, kDwc3 + kGuctl1) == 2 && (stuck.guctl1 & kGuctl1ResumeOpmodeHsHost));
  Model blind;
  TestHal hb{blind};
  const SwitchResult sb = hostSwitch(hb, HostPolicy{});
  blind.guctl1Fault = true;
  const BackResult bb = backToDevice(hb, sb, HostPolicy{});
  CHECK(bb.ok && !bb.hostBitsRestored && storesTo(blind, kDwc3 + kGuctl1) == 2);
  blind.guctl1Fault = false;
  CHECK(blind.guctl1 == sb.found.guctl1);
  CHECK(clean(stuck) && clean(blind));
}

// GUCTL1[23:21] := 1 (Android dwc3-msm host value, REA-android-usbhost-dock-1213.md): the read-modify-write (w & 0xff1fffff) | 0x200000
// behind Android's gate (DWC_usb31, GVERSION > 0x31373029), in the same single GUCTL1 store as the loan's bit, as found at the return;
// GUCTL3 (+0xc60c) is only read.
void testHostField()
{
  CHECK(kGuctl3 == 0xc60c && kGuctl1HostFieldMask == 0x00e00000u && kGuctl1HostFieldValue == 0x00200000u && kDwc31Version170a == 0x31373029u);
  // The word: other bits untouched from several starting words.
  const uint32_t starts[] = {0x00000000, 0xffffffff, 0x81000000, 0x00e00000, 0x00400000, 0x00800000, 0x00200000, 0x7f1fffff, 0x12345678};
  for (uint32_t w : starts) {
    const uint32_t got = guctl1HostWord(w, false, true);
    CHECK(got == ((w & 0xff1fffffu) | 0x200000u));
    CHECK((got & ~kGuctl1HostFieldMask) == (w & ~kGuctl1HostFieldMask));
    CHECK(guctl1HostWord(w, true, true) == (got | kGuctl1ResumeOpmodeHsHost));
    CHECK(guctl1HostWord(w, true, false) == (w | kGuctl1ResumeOpmodeHsHost));
    CHECK(guctl1HostWord(w, false, false) == w);
  }
  // The gate: DWC_usb31 above 1.70a only (ours, 2.00a, passes; 1.70a itself, older, another family do not).
  CHECK(needsGuctl1HostField(0x33310000, 0x3230302a) && needsGuctl1HostField(0x33310000, 0x3139302a) && needsGuctl1HostField(0x33310000, 0x3137302a));
  CHECK(!needsGuctl1HostField(0x33310000, 0x31373029) && !needsGuctl1HostField(0x33310000, 0x3130302a));
  CHECK(!needsGuctl1HostField(0x55330000, 0x3230302a) && !needsGuctl1HostField(0x33320000, 0x3230302a));

  // At the switch: the field is 1, the other bits as found, RESUME_OPMODE_HS_HOST set; one GUCTL1 store; GUCTL3 untouched and read.
  Model m;
  m.guctl1 = 0x81c00000u | 0x3ff;   // field 6 (bits 22:21 set), unrelated bits around it
  TestHal h{m};
  const SwitchResult sw = hostSwitch(h, HostPolicy{});
  CHECK(sw.ok && sw.hostFieldRule && sw.hostFieldSet && sw.resumeHsSet);
  CHECK(m.guctl1 == ((0x81c003ffu & 0xff1fffffu) | 0x200000u | kGuctl1ResumeOpmodeHsHost) && storesTo(m, kDwc3 + kGuctl1) == 1);
  CHECK(sw.now.guctl3 == 0x00010400 && storesTo(m, kDwc3 + kGuctl3) == 0 && sw.found.guctl3 == 0x00010400);   // the dump line's word
  // The return: the whole word as found, one store.
  const size_t from = m.stores.size();
  const BackResult b = backToDevice(h, sw, HostPolicy{});
  CHECK(b.ok && b.hostBitsRestored && m.guctl1 == 0x81c003ffu && storesTo(m, kDwc3 + kGuctl1, from) == 1);
  CHECK(clean(m));

  // Field only (the loan's bit already set as found): one store, field only; restored at the return.
  Model f;
  f.guctl1 = 0x81000000u | kGuctl1ResumeOpmodeHsHost;
  TestHal hf{f};
  const SwitchResult sf = hostSwitch(hf, HostPolicy{});
  CHECK(sf.ok && sf.hostFieldSet && !sf.resumeHsSet && f.guctl1 == (0x81200000u | kGuctl1ResumeOpmodeHsHost) && storesTo(f, kDwc3 + kGuctl1) == 1);
  CHECK(backToDevice(hf, sf, HostPolicy{}).hostBitsRestored && f.guctl1 == (0x81000000u | kGuctl1ResumeOpmodeHsHost));

  // Already 1 as found: nothing stored for it (and nothing owed at the return).
  Model k;
  k.guctl1 = 0x81200000u | kGuctl1ResumeOpmodeHsHost;
  TestHal hk{k};
  const SwitchResult sk = hostSwitch(hk, HostPolicy{});
  CHECK(sk.ok && sk.hostFieldRule && !sk.hostFieldSet && storesTo(k, kDwc3 + kGuctl1) == 0);
  CHECK(backToDevice(hk, sk, HostPolicy{}).ok && storesTo(k, kDwc3 + kGuctl1) == 0);

  // The gate closed: another family or an older version: no field write, the loan's bit as before.
  Model fam;
  fam.gsnpsid = 0x55330000;
  fam.guctl1 = 0x81000000u;
  TestHal hm{fam};
  const SwitchResult sm = hostSwitch(hm, HostPolicy{});
  CHECK(sm.ok && !sm.hostFieldRule && !sm.hostFieldSet && fam.guctl1 == kGuctl1ResumeOpmodeHsHost);   // these versions get the GCTL soft reset: the model's core reset leaves GUCTL1 at 0
  Model old;
  old.gversion = 0x31373029;
  old.guctl1 = 0x81000000u;
  TestHal ho{old};
  const SwitchResult so = hostSwitch(ho, HostPolicy{});
  CHECK(so.ok && !so.hostFieldRule && !so.hostFieldSet && old.guctl1 == kGuctl1ResumeOpmodeHsHost);
  // The policy off: no field write.
  Model off;
  off.guctl1 = 0x81000000u;
  TestHal hp{off};
  HostPolicy noField;
  noField.hostField = false;
  const SwitchResult sp = hostSwitch(hp, noField);
  CHECK(sp.ok && !sp.hostFieldSet && off.guctl1 == (0x81000000u | kGuctl1ResumeOpmodeHsHost));
  // A bus fault: nothing stored.
  Model fault;
  fault.guctl1Fault = true;
  TestHal hz{fault};
  const SwitchResult sz = hostSwitch(hz, HostPolicy{});
  CHECK(sz.ok && !sz.hostFieldSet && storesTo(fault, kDwc3 + kGuctl1) == 0);
  CHECK(clean(fam) && clean(old) && clean(off) && clean(fault) && clean(f) && clean(k));
}

// GCTL.DSBLCLKGTNG: Linux's STAR 4846132 rule (a DWC_usb31 at 2.00a with a power optimisation, not a gadget-only core), read from
// the core's own words; the bit rides in the role store there and in the role store back. A setting, never a gate.
void testClkGating()
{
  // The words as Linux names them: GHWPARAMS0 0xc140, GHWPARAMS1 0xc144, GCTL.DSBLCLKGTNG bit 0, version 2.00a = "200*".
  CHECK(kGhwparams0 == 0xc140 && kGhwparams1 == 0xc144 && kGctlDsblClkGtng == 1u && kDwc31Version200a == 0x3230302a);
  CHECK(needsDsblClkGtng(0x3331ffff, 0x3230302a, 2, 1u << 24));
  CHECK(needsDsblClkGtng(0x3331ffff, 0x3230302a, 1, 2u << 24));   // hibernation is a power optimisation too
  // Not by the rule: another version, the DWC_usb3 or the DWC_usb32 IP, no power optimisation, a gadget-only core.
  CHECK(!needsDsblClkGtng(0x3331ffff, 0x3139302a, 2, 1u << 24) && !needsDsblClkGtng(0x3331ffff, 0x3231302a, 2, 1u << 24));
  CHECK(!needsDsblClkGtng(0x5533ffff, 0x3230302a, 2, 1u << 24) && !needsDsblClkGtng(0x3332ffff, 0x3230302a, 2, 1u << 24));
  CHECK(!needsDsblClkGtng(0x3331ffff, 0x3230302a, 2, 0) && !needsDsblClkGtng(0x3331ffff, 0x3230302a, 0, 1u << 24));
  // The fields are MODE 1:0 and EN_PWROPT 25:24: a bit outside them is not a mode or a power optimisation.
  CHECK(!needsDsblClkGtng(0x3331ffff, 0x3230302a, 4, 1u << 24) && !needsDsblClkGtng(0x3331ffff, 0x3230302a, 0x10, 1u << 24));
  CHECK(!needsDsblClkGtng(0x3331ffff, 0x3230302a, 2, 1u << 26) && !needsDsblClkGtng(0x3331ffff, 0x3230302a, 2, 1u << 23));

  // The model's core (2.00a, dual-role, clock gating): one GCTL store at the switch (the host role and the bit in the same word),
  // one at the return (the device role, the bit as found).
  Model m;
  TestHal h{m};
  const SwitchResult sw = hostSwitch(h, HostPolicy{});
  CHECK(sw.ok && sw.clkGatingRule && sw.clkGatingSet && (m.gctl & kGctlDsblClkGtng));
  CHECK(sw.ghwparams0 == m.ghwparams0 && sw.ghwparams1 == m.ghwparams1 && storesTo(m, kDwc3 + kGctl) == 1);
  const size_t backFrom = m.stores.size();
  const BackResult b = backToDevice(h, sw, HostPolicy{});
  CHECK(b.ok && b.hostBitsRestored && !(m.gctl & kGctlDsblClkGtng));
  CHECK(storesTo(m, kDwc3 + kGctl, backFrom) == 1 && prtcap(m.stores[backFrom].second) == kPrtcapDevice &&
        !(m.stores[backFrom].second & kGctlDsblClkGtng));
  CHECK(clean(m));

  // Each word of the rule decides on a real switch: no GCTL store there or back carries the bit.
  const auto withBit = [](const Model &w) {
    size_t n = 0;
    for (const auto &s : w.stores) n += s.first == kDwc3 + kGctl && (s.second & kGctlDsblClkGtng);
    return n;
  };
  struct Off { uint32_t gsnpsid, gversion, p0, p1; };
  const Off off[] = {
      {0x33310000, 0x3139302a, 0x1202, 1u << 24}, {0x33310000, 0x3231302a, 0x1202, 1u << 24},
      {0x33310000, 0x3230302a, 0x1202, 0},        {0x33310000, 0x3230302a, 0x1200, 1u << 24},
      {0x55330000, 0x3230302a, 0x1202, 1u << 24}, {0x33320000, 0x3230302a, 0x1202, 1u << 24}};
  for (const Off &c : off) {
    Model w;
    w.gsnpsid = c.gsnpsid;
    w.gversion = c.gversion;
    w.ghwparams0 = c.p0;
    w.ghwparams1 = c.p1;
    TestHal hw{w};
    const SwitchResult s = hostSwitch(hw, HostPolicy{});
    CHECK(s.ok && !s.clkGatingRule && !s.clkGatingSet && !(w.gctl & kGctlDsblClkGtng) && withBit(w) == 0);
    CHECK(backToDevice(hw, s, HostPolicy{}).hostBitsRestored && !(w.gctl & kGctlDsblClkGtng) && withBit(w) == 0);
    CHECK(clean(w));
  }
  // The policy off: the rule holds, the bit is not stored.
  Model policy;
  TestHal hp{policy};
  HostPolicy offPolicy;
  offPolicy.clockGatingOff = false;
  const SwitchResult sp = hostSwitch(hp, offPolicy);
  CHECK(sp.ok && sp.clkGatingRule && !sp.clkGatingSet && !(policy.gctl & kGctlDsblClkGtng));
  // Set as found (the firmware left it): kept for the loan, nothing to give back; still two role stores only.
  Model kept;
  kept.gctl |= kGctlDsblClkGtng;
  TestHal hk{kept};
  const SwitchResult sk = hostSwitch(hk, HostPolicy{});
  const BackResult bk = backToDevice(hk, sk, HostPolicy{});
  CHECK(sk.ok && sk.clkGatingRule && !sk.clkGatingSet && bk.ok && bk.hostBitsRestored);
  CHECK((kept.gctl & kGctlDsblClkGtng) && storesTo(kept, kDwc3 + kGctl) == 2);

  // A core reset on the way (the policy says always) takes a bit the firmware had set: the rule holds, so the role store sets
  // it for the loan again, and the return's role store gives the firmware's bit back after the return's own reset.
  Model reset;
  reset.gctl |= kGctlDsblClkGtng;
  TestHal hr{reset};
  HostPolicy always;
  always.coreSoftReset = 1;
  const SwitchResult sr = hostSwitch(hr, always);
  CHECK(sr.ok && sr.gctlReset && sr.clkGatingSet && (reset.gctl & kGctlDsblClkGtng));
  const BackResult br = backToDevice(hr, sr, always);
  CHECK(br.ok && br.gctlReset && br.hostBitsRestored && (reset.gctl & kGctlDsblClkGtng));

  // The bit does not read back (the core drops it): reported; host mode and the device role are not refused.
  Model drop;
  drop.gctlDropDsbl = true;
  TestHal hd{drop};
  const SwitchResult sd = hostSwitch(hd, HostPolicy{});
  const BackResult bd = backToDevice(hd, sd, HostPolicy{});
  CHECK(sd.ok && sd.clkGatingSet && !(sd.now.gctl & kGctlDsblClkGtng) && bd.ok && bd.hostBitsRestored);
  // Stuck set at the return: the device role is still given, the miss reported.
  Model stuck;
  TestHal hs{stuck};
  const SwitchResult ss = hostSwitch(hs, HostPolicy{});
  stuck.gctlForceDsbl = true;
  const BackResult bs = backToDevice(hs, ss, HostPolicy{});
  CHECK(bs.ok && !bs.hostBitsRestored && (stuck.gctl & kGctlDsblClkGtng));
  CHECK(clean(drop) && clean(stuck));
}

void testGates()
{
  // The core unclocked: nothing stored, nothing of the core loaded.
  Model m;
  m.master = false;
  TestHal h{m};
  const SwitchResult sw = hostSwitch(h, HostPolicy{});
  CHECK(!sw.ok && m.stores.empty() && std::strstr(sw.why, "not powered") != nullptr);
  CHECK(clean(m));
  // The sleep clock off (the glue's): the whole switch refuses (the gate reads all four branches).
  Model s;
  s.sleep = false;
  TestHal hs{s};
  CHECK(!hostSwitch(hs, HostPolicy{}).ok && s.stores.empty());
  // A clock that drops after the first stores: the switch stops before the glue store; the model sees no glue store off-clock.
  Model d;
  d.dropClockAfterStores = 2;   // GEVNTSIZ, DCTL (RUN_STOP off): then aggre off
  TestHal hd{d};
  const SwitchResult sd = hostSwitch(hd, HostPolicy{});
  CHECK(!sd.ok && std::strstr(sd.why, "K:7dffd78b342d") != nullptr);
  CHECK(d.glueStores == 0);
  bool offClockStore = false;
  for (const auto &v : d.violations) offClockStore |= v.find("QSCRATCH") != std::string::npos;
  CHECK(!offClockStore);
  // Losing the clock between the SS and HS writes leaves a partial override to restore.
  Model partial;
  partial.dropClockAfterStores = 3;
  TestHal hp{partial};
  const SwitchResult sp = hostSwitch(hp, HostPolicy{});
  CHECK(!sp.ok && partial.glueStores == 1 && !(partial.qsSs & kOverrideSs));
  partial.dropClockAfterStores = -1;
  partial.aggre = true;
  CHECK(backToDevice(hp, sp, HostPolicy{}).ok);
  CHECK(partial.qsSs == sp.found.qsSs && partial.qsHs == sp.found.qsHs);
  // Clock loss after disabling PIPE must not leave it disabled at device reclaim.
  Model pipe;
  pipe.dropClockAfterStores = 5;
  TestHal hpipe{pipe};
  const auto pipeSwitch = hostSwitch(hpipe, HostPolicy{});
  CHECK(!pipeSwitch.ok && (pipe.qsGeneral & kQsPipeUtmiClkDis));
  pipe.dropClockAfterStores = -1;
  pipe.aggre = true;
  CHECK(backToDevice(hpipe, pipeSwitch, HostPolicy{}).ok && pipe.qsGeneral == pipeSwitch.found.qsGeneral);
  // A written PRTCAPDIR is insufficient while the controller still reports host mode.
  Model role;
  TestHal hrole{role};
  const auto roleSwitch = hostSwitch(hrole, HostPolicy{});
  CHECK(roleSwitch.ok);
  role.deviceRoleStuck = true;
  const auto back = backToDevice(hrole, roleSwitch, HostPolicy{});
  CHECK(!back.ok && !back.glueStores && !(role.qsHs & kOverrideHs) && !(role.qsSs & kOverrideSs));
  // An unknown IP: nothing stored.
  Model i;
  i.gsnpsid = 0x12345678;
  TestHal hi{i};
  CHECK(!hostSwitch(hi, HostPolicy{}).ok && i.stores.empty());
  // No PIPE clock: the device soft reset never clears; reported, PRTCAPDIR not touched.
  Model n;
  n.pipeClock = false;
  TestHal hn{n};
  HostPolicy noUtmi;
  noUtmi.utmiAsPipe = false;
  const SwitchResult sn = hostSwitch(hn, noUtmi);
  CHECK(!sn.ok && std::strstr(sn.why, "CSFTRST") != nullptr && prtcap(n.gctl) == kPrtcapDevice && n.xhciStores == 0);
  // The back path with the clocks off: nothing.
  Model b;
  TestHal hb{b};
  const SwitchResult sb = hostSwitch(hb, HostPolicy{});
  b.cfgNoc = false;
  const size_t before = b.stores.size();
  CHECK(!backToDevice(hb, sb, HostPolicy{}).ok && b.stores.size() == before);
}

void testXhci()
{
  Model m;
  const Run r = bringUp(m);
  CHECK(r.sw.ok && r.x.sane && !r.l.error);
  CHECK(r.l.slots == 8 && r.l.scratchpads == 0 && r.l.bytes == 0x4000);
  CHECK(r.reset.ok && r.init.ok && r.run.ok);
  CHECK(r.init.dcbaap == m.bus && (r.init.config & 0xff) == 8 && r.init.erstba == m.bus + 0x3000);
  CHECK(r.noop.ok);
  CHECK(r.noop.trb == m.bus + 0x1000 && r.noop.completion.pointer() == r.noop.trb && r.noop.completion.code() == kCcSuccess);
  CHECK(r.noop.completion.type() == kTrbCmdCompletion);
  // The port status change of the device on port 1 came in before the completion.
  CHECK(r.noop.other == 1 && (r.noop.portEvents & 2));
  CHECK(r.ports.powered == 2 && (r.ports.after[0] & kPortPp) && (r.ports.after[1] & kPortPp));
  CHECK(m.erdp == m.bus + 0x2000 + 2 * 16);   // ERDP after the two events
  CHECK(m.doorbells == 1);
  CHECK(clean(m));

  // A USB 2 port reset on port 1 (the walk's protocol table: port 1 USB 2, port 2 USB 3).
  TestHal h{m};
  Xhci x = r.x;
  x.protocolCount = 2;
  x.protocols[0] = {2, 0, 1, 1, 0x20425355, 0, {}};
  x.protocols[1] = {3, 0x10, 2, 1, 0x20425355, 0, {}};
  CHECK(m.portsc[0] & kPortCcs);
  const PortResetResult pr = portReset(h, x, 1);
  CHECK(pr.ok && (pr.after & kPortPed) && portSpeed(pr.after) == 3);
  CHECK(!(m.portsc[0] & kPortPrc));   // acknowledged
  CHECK(!portReset(h, x, 2).ok);      // nothing connected / USB 3
  CHECK(portMajor(x, 1) == 2 && portMajor(x, 2) == 3 && portMajor(x, 3) == 0);
  Rings rings;
  rings.l = r.l;
  rings.bus = m.bus;
  rings.evtDeq = 2;
  uint32_t ports = 0;
  CHECK(drainEvents(h, x, rings, &ports) == 1 && (ports & 2));   // the reset's port status change
  CHECK(clean(m));
  // Stop: halted and reset; then back to device.
  const StopResult st = xhciStop(h, x);
  CHECK(st.ok && (st.usbsts & (kUsbStsHalted | kUsbStsCnr)) == kUsbStsHalted && !m.dcbaap);
  CHECK(backToDevice(h, r.sw, HostPolicy{}).ok && prtcap(m.gctl) == kPrtcapDevice);
  CHECK(clean(m));
}

void testXhciEdges()
{
  Model liveRings;
  const Run live = bringUp(liveRings);
  liveRings.stuckErstsz = 1;
  TestHal ringsHal{liveRings};
  CHECK(!xhciStop(ringsHal, live.x).ok);
  Model clockLoss;
  const Run powered = bringUp(clockLoss);
  TestHal clockHal{clockLoss};
  clockLoss.dropClockAfterStores = int(clockLoss.stores.size()) + 1;
  CHECK(!xhciStop(clockHal, powered.x).ok && !(clockLoss.usbcmd & kUsbCmdHcrst));
  CHECK(clean(clockLoss));
  // Scratchpads: the array and the pages handed over through DCBAA[0].
  Model s;
  s.cap[2] = 2u << 27;   // two scratchpad buffers (Lo)
  const Run rs = bringUp(s);
  CHECK(rs.l.scratchpads == 2 && rs.l.bytes == 0x6000 && rs.noop.ok);
  CHECK(clean(s));
  // Too many scratchpads: refused before anything is allocated.
  Xhci many = rs.x;
  many.cap[2] = 0x1fu << 21 | 0x1fu << 27;
  CHECK(ringLayout(many, 8).error != nullptr);
  // A wrong completion code, a silent controller.
  Model c;
  c.completionCode = kCcTrbError;
  const Run rc = bringUp(c);
  CHECK(!rc.noop.ok && rc.noop.completion.code() == kCcTrbError && std::strstr(rc.noop.why, "code") != nullptr);
  Model q;
  q.silent = true;
  const Run rq = bringUp(q);
  CHECK(!rq.noop.ok && std::strstr(rq.noop.why, "no command completion") != nullptr && rq.noop.waitedUs >= 100000);
  // A controller running when the probe starts: halted before HCRST (the model flags HCRST while running).
  Model g;
  TestHal hg{g};
  CHECK(hostSwitch(hg, HostPolicy{}).ok);
  g.usbsts = 0;
  g.cnrReads = 0;
  g.usbcmd = kUsbCmdRun;
  const Xhci xg = readCaps(hg);
  const ResetResult rg = xhciReset(hg, xg);
  CHECK(rg.ok && rg.wasRunning);
  CHECK(clean(g));
  // CNR that never clears.
  Model n;
  TestHal hn{n};
  CHECK(hostSwitch(hn, HostPolicy{}).ok);
  n.cnrReads = 1 << 30;
  const ResetResult rn = xhciReset(hn, readCaps(hn));
  CHECK(!rn.ok && std::strstr(rn.why, "CNR") != nullptr && n.xhciStores == 0);
  // A reset command can clear before the controller is safe to hand back.
  Model stalled;
  const Run running = bringUp(stalled);
  CHECK(running.run.ok);
  TestHal hstalled{stalled};
  stalled.resetCnrStuck = true;
  const auto stopped = xhciStop(hstalled, running.x);
  CHECK(!stopped.ok && (stopped.usbsts & kUsbStsCnr) && !(stalled.usbcmd & kUsbCmdHcrst));
  // No 4 KiB page size; a region not 64 KiB aligned.
  Model p;
  p.pagesize = 2;
  const Run rp = bringUp(p);
  CHECK(rp.reset.ok && !rp.init.ok && std::strstr(rp.init.why, "4 KiB") != nullptr);
  Model a;
  a.bus += 0x1000;
  const Run ra = bringUp(a);
  CHECK(!ra.init.ok && std::strstr(ra.init.why, "aligned") != nullptr);
  // Insane capability words: no layout, nothing stored in the xHCI.
  Model z;
  for (uint32_t &w : z.cap) w = 0xffffffffu;
  const Run rz = bringUp(z);
  CHECK(rz.sw.ok && !rz.x.sane && rz.l.error && z.xhciStores == 0);
}

void testPortResetBoundaries()
{
  Model m;
  TestHal h{m};
  Xhci x = bringUp(m).x;
  x.protocolCount = 2;
  x.protocols[0] = {2, 0, 1, 1, 0x20425355, 0, {}};
  x.protocols[1] = {3, 0x10, 2, 1, 0x20425355, 0, {}};
  const size_t before = m.stores.size();
  for (unsigned port : {0u, 2u, 3u}) CHECK(!portReset(h, x, port).ok);
  m.portsc[0] = kPortCcs | kPortPp | kPortOca;
  CHECK(!portReset(h, x, 1).ok && m.stores.size() == before);

  m.portsc[0] = kPortCcs | kPortPp | kPortPed | kPortPrc | kPortCsc | 3u << 10;
  m.ignorePortReset = true;
  const auto timeout = portReset(h, x, 1, 17);
  CHECK(!timeout.ok && timeout.waitedMs == 17);
  CHECK((m.portsc[0] & kPortCsc) && !(m.portsc[0] & kPortPrc));
  m.ignorePortReset = false;
  m.unplugOnReset = true;
  CHECK(!portReset(h, x, 1).ok && (m.portsc[0] & kPortCsc));
  m.unplugOnReset = false;

  for (unsigned speed : {0u, 1u, 2u, 3u}) {
    m.portsc[0] = kPortCcs | kPortPp;
    m.resetSpeed = speed;
    const auto r = portReset(h, x, 1);
    CHECK(r.ok == (speed != 0) && portSpeed(r.after) == speed);
  }
  CHECK(clean(m));
}

void testRings()
{
  // 70 No-Ops: the command ring wraps through its link TRB (63 usable entries), the consumer follows; the event ring's dequeue
  // index and cycle advance.
  Model m;
  m.deviceOnPort1 = false;
  TestHal h{m};
  CHECK(hostSwitch(h, HostPolicy{}).ok);
  const Xhci x = readCaps(h);
  Rings r;
  r.l = ringLayout(x, 8);
  r.bus = m.bus;
  CHECK(xhciReset(h, x).ok && xhciInit(h, x, r).ok && xhciRun(h, x).ok);
  bool all = true;
  for (unsigned i = 0; i < 70; ++i) all &= noop(h, x, r).ok;
  CHECK(all);
  CHECK(r.cmdEnq == 70 - 63 && !r.cmdCycle);
  CHECK(r.evtDeq == 70 && r.evtCycle);
  // 300 events wrap the event ring (256 entries): the consumer's cycle toggles.
  for (unsigned i = 0; i < 230; ++i) all &= noop(h, x, r).ok;
  CHECK(all && r.evtDeq == 300 - 256 && !r.evtCycle);
  CHECK(m.erdp == m.bus + 0x2000 + 16ull * r.evtDeq);
  CHECK(clean(m));
}

void testNeutral()
{
  // The PORTSC write-back mask: change bits, PED and PR/WPR never carried over.
  const uint32_t v = kPortCcs | kPortPed | kPortPp | 3u << 10 | 5u << 5 | kPortCsc | kPortPrc | kPortPr | kPortWpr | kPortWce;
  const uint32_t n = portNeutral(v);
  CHECK((n & kPortCcs) && (n & kPortPp) && (n & kPortWce) && portSpeed(n) == 3 && portLinkState(n) == 5);
  CHECK(!(n & (kPortPed | kPortCsc | kPortPrc | kPortPr | kPortWpr)));
  CHECK(hcsScratchpads(0x1fu << 27) == 31 && hcsScratchpads(1u << 21) == 32 && hcsErstMax(0x20) == 4);
}

void testAppleDmaReadback()
{
  // Regression: a real command executes in this register/DMA model while
  // CRCR's pointer reads zero (xHCI 5.4.5), just as on usb-a2c. The old
  // predicate rejects that working controller. Readable DMA pointers still
  // must be present and in the identity window, including their high halves.
  Model m;
  m.deviceOnPort1 = false;
  TestHal h{m};
  const Run r = bringUp(m);
  CHECK(r.noop.ok && m.cmdDeq > m.bus && m.doorbells != 0);
  AppleDmaReadback dma = appleDmaReadback(h, r.x);
  CHECK(dma.dcbaap == m.dcbaap && dma.erstba == m.erstba && dma.erdp == m.erdp);
  CHECK((dma.crcr & ~0x3full) == 0 && !identityRange(dma.crcr & ~0x3full, 64));
  CHECK(dma.failure(r.x) == nullptr);
  m.crcr |= kCrcrCrr;
  CHECK(appleDmaReadback(h, r.x).crcr == kCrcrCrr);
  CHECK(appleDmaReadback(h, r.x).failure(r.x) == nullptr);
  const uint64_t good = m.dcbaap;
  for (uint64_t bad : {0ull, (2ull << 30) - 64, 1ull << 36}) {
    m.dcbaap = bad;
    CHECK(std::strcmp(appleDmaReadback(h, r.x).failure(r.x), "apple-dma-dcbaap") == 0);
    m.dcbaap = good;
    m.erstba = bad;
    CHECK(std::strcmp(appleDmaReadback(h, r.x).failure(r.x), "apple-dma-erstba") == 0);
    m.erstba = dma.erstba;
    m.erdp = bad;
    CHECK(std::strcmp(appleDmaReadback(h, r.x).failure(r.x), "apple-dma-erdp") == 0);
    m.erdp = dma.erdp;
  }
  CHECK(appleDmaReadback(h, r.x).failure(r.x) == nullptr && clean(m));
  // The first 64 bytes fit, but the complete 9-entry DCBAA straddles the aperture.
  m.dcbaap = (1ull << 36) - 64;
  CHECK(std::strcmp(appleDmaReadback(h, r.x).failure(r.x), "apple-dma-dcbaap") == 0);
  m.dcbaap = good;
  Xhci multiSegment = r.x;
  multiSegment.cap[2] |= 0x30; // eight ERST entries supported
  m.erstba = (1ull << 36) - 64;
  m.erstsz = 4;
  CHECK(appleDmaReadback(h, multiSegment).failure(multiSegment) == nullptr);
  m.erstsz = 5;
  CHECK(std::strcmp(appleDmaReadback(h, multiSegment).failure(multiSegment), "apple-dma-erstba") == 0);
}

}  // namespace

int main()
{
  {
    Model m;
    m.deviceCanHalt = false;
    TestHal h{m};
    const SwitchResult sw = hostSwitch(h, HostPolicy());
    CHECK(!sw.ok && !sw.devHalted && m.glueStores == 0);
    CHECK(prtcap(m.gctl) == kPrtcapDevice && m.xhciStores == 0);
  }

  testSwitch();
  testResumeHs();
  testHostField();
  testClkGating();
  testGates();
  testXhci();
  testXhciEdges();
  testPortResetBoundaries();
  testRings();
  testNeutral();
  testAppleDmaReadback();
  if (failures) {
    std::printf("xhcihost_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("xhcihost_host: all passed\n");
  return 0;
}
