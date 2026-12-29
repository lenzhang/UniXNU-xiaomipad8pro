// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// Upstream portions and adaptations are recorded in UPSTREAM.hardening-1228.
// XhciHost.h: the DWC3 role switch there and back and the xHCI's stop, against CoreModel.h.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 -I../../include xhcihost_host.cpp -o /tmp/xhcihost_host && /tmp/xhcihost_host
#include "CoreModel.h"
#include <cstring>

using namespace coremodel;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

struct TestHal {
  Model &m;
  unsigned qsReads = 0, loseClockAfterRead = 0;
  uint32_t rd(uint64_t pa)
  {
    const uint32_t word = m.rd(pa);
    if (pa >= kQscratch && pa < kQscratch + 0x200 && ++qsReads == loseClockAfterRead) m.aggre = false;
    return word;
  }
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

int indexOf(const Model &m, uint64_t pa, uint32_t bits, bool last = false)
{
  int at = -1;
  for (size_t i = 0; i < m.stores.size(); ++i)
    if (m.stores[i].first == pa && (m.stores[i].second & bits) == bits && (at < 0 || last)) at = int(i);
  return at;
}

// The firmware's device mode (RUN_STOP set, override on, SUSPHY set) to host and back, at high speed and with USB 3.
void testSwitch(bool usb3)
{
  Model m;
  m.phyClock = usb3;
  if (usb3) m.qsGeneral = kUtmiAsPipe, m.qsExtra = kQscratchSsDisable;   // PianoDwc3's choice: undone for USB 3
  TestHal h{m};
  const SwitchResult sw = hostSwitch(h, usb3);
  CHECK(sw.ok && sw.wasRunning && sw.devHalted && sw.csftrst && !sw.gctlReset && sw.ssOverrideCleared && sw.hsOverrideCleared && sw.hostMode);
  CHECK(prtcap(m.gctl) == kPrtcapHost && (m.gsts & 3) == 1);
  // QMP USB 3 adds UX_EXIT_IN_PX and DISRXDETINP3; high speed keeps dwc3_ss_phy_setup's word (both clear).
  const uint32_t qmp3 = usb3 ? (kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3) : 0;
  CHECK(!(m.gusb2 & (kGusb2PhySusphy | kGusb2PhyEnblslpm)) && (m.gusb2 & 0x1400) && !(m.gusb3 & kGusb3PipeSusphy) &&
        (m.gusb3 & (kGusb3PipeUxExitPx | kGusb3PipeDisRxDetInP3)) == qmp3);
  CHECK(m.guctl == 0x0c808010);   // HSTINAUTORETRY as found: a retry the xHCI cannot see leaves the endpoint stuck
  CHECK(m.guctl1 == ((0x81200000u | kGuctl1ResumeOpmodeHsHost) | (usb3 ? kGuctl1ParkmodeDisableSs : 0)) &&
        sw.clockGatingOff && (m.gctl & kGctlDsblClkGtng));
  CHECK(!(m.qsHs & kOverrideHs) && (m.qsHs & 0x10) && !(m.qsSs & kOverrideSs));
  CHECK(utmiAsPipeBits(m.qsGeneral) != usb3 && !(m.qsGeneral & kQsPipeUtmiClkDis) && !(m.qsExtra & kQscratchSsDisable) == usb3);
  CHECK((m.gevntsiz & kGevntSizIntMask) && !(m.dctl & kDctlRunStop) && m.xhciStores == 0 && sw.glueStores == m.glueStores);
  CHECK(clean(m));
  // The glue before the device soft reset, which needs a PIPE clock; PRTCAPDIR after it, GUCTL1 last.
  const int pipe = indexOf(m, kQscratch + kQsGeneralCfg, 0, true), reset = indexOf(m, kDwc3 + kDctl, kDctlCsftrst),
            role = indexOf(m, kDwc3 + kGctl, kPrtcapHost << kGctlPrtcapShift), guctl1 = indexOf(m, kDwc3 + kGuctl1, 0);
  CHECK(pipe >= 0 && reset > pipe && role > reset && guctl1 > role);
  CHECK(storesTo(m, kDwc3 + kGctl) == 1);   // the host role and the clock-gating bit in one word

  m.phyClock = usb3;
  const BackResult b = backToDevice(h, sw);
  CHECK(b.ok && b.overrideRestored && !b.gctlReset);
  CHECK(prtcap(m.gctl) == kPrtcapDevice && !(m.gctl & kGctlDsblClkGtng) && m.gusb2 == sw.found.gusb2 && m.gusb3 == sw.found.gusb3 &&
        m.guctl1 == sw.found.guctl1);
  CHECK((m.qsHs & kOverrideHs) == kOverrideHs && (m.qsSs & kOverrideSs));
  CHECK(utmiAsPipeBits(m.qsGeneral) && (m.qsExtra & kQscratchSsDisable));   // so the USB 3 PHY may stop after this
  m.phyClock = false;
  CHECK(m.pipeClock() && clean(m));
}

// The core's version decides about the GCTL soft reset (which takes GUCTL1 and the clock gating with it).
void testCoreReset()
{
  Model o;
  o.gversion = 0x3138302a;   // DWC_usb31 1.80a
  TestHal h{o};
  const SwitchResult sw = hostSwitch(h, false);
  CHECK(sw.ok && sw.gctlReset && o.timeUs >= 150000 && (o.guctl1 & kGuctl1ResumeOpmodeHsHost));
  CHECK(indexOf(o, kDwc3 + kGuctl1, 0) > indexOf(o, kDwc3 + kGctl, kGctlCoreSoftReset));
  const BackResult b = backToDevice(h, sw);
  CHECK(b.ok && b.gctlReset && o.guctl1 == sw.found.guctl1 && clean(o));
  CHECK(needsGctlSoftReset(0x5533290a, 0) && needsGctlSoftReset(0x33310000, 0x3138302a) && !needsGctlSoftReset(0x33310000, 0x3139302a) &&
        !needsGctlSoftReset(0x33320000, 0));
}

// GUCTL1: RESUME_OPMODE_HS_HOST always, [23:21] := 1 on a DWC_usb31 above 1.70a; every other bit as read.
void testHostWords()
{
  CHECK(kGuctl1 == 0xc11c && kGuctl1ResumeOpmodeHsHost == 0x400u && kGuctl1HostFieldMask == 0x00e00000u && kGuctl1HostFieldValue == 0x00200000u);
  for (const uint32_t w : {0x00000000u, 0xffffffffu, 0x81000000u, 0x00e00000u, 0x00400000u, 0x7f1fffffu, 0x12345678u}) {
    CHECK(guctl1HostWord(w, true) == ((w & 0xff1fffffu) | 0x200400u));
    CHECK(guctl1HostWord(w, false) == (w | 0x400u));
  }
  CHECK(needsGuctl1HostField(0x33310000, 0x3230302a) && needsGuctl1HostField(0x33310000, 0x3137302a) &&
        !needsGuctl1HostField(0x33310000, 0x31373029) && !needsGuctl1HostField(0x55330000, 0x3230302a) && !needsGuctl1HostField(0x33320000, 0x3230302a));
  // GCTL.DSBLCLKGTNG by Linux's STAR 4846132 rule, each word of it on a real switch.
  CHECK(kGhwparams0 == 0xc140 && kGhwparams1 == 0xc144 && kGctlDsblClkGtng == 1u && kDwc31Version200a == 0x3230302a);
  struct Case { uint32_t gsnpsid, gversion, p0, p1; bool gatingOff; };
  const Case cases[] = {
      {0x33310000, 0x3230302a, 0x1202, 1u << 24, true},  {0x33310000, 0x3230302a, 0x1201, 2u << 24, true},
      {0x33310000, 0x3139302a, 0x1202, 1u << 24, false}, {0x33310000, 0x3231302a, 0x1202, 1u << 24, false},
      {0x33310000, 0x3230302a, 0x1202, 1u << 26, false}, {0x33310000, 0x3230302a, 0x1204, 1u << 24, false},
      {0x33320000, 0x3230302a, 0x1202, 1u << 24, false}};
  for (const Case &c : cases) {
    Model w;
    w.gsnpsid = c.gsnpsid, w.gversion = c.gversion, w.ghwparams0 = c.p0, w.ghwparams1 = c.p1;
    TestHal h{w};
    const SwitchResult s = hostSwitch(h, false);
    CHECK(s.ok && s.clockGatingOff == c.gatingOff && bool(w.gctl & kGctlDsblClkGtng) == c.gatingOff);
    CHECK(backToDevice(h, s).ok && !(w.gctl & kGctlDsblClkGtng) && clean(w));
  }
  Model kept;   // the firmware's own bit stays
  kept.gctl |= kGctlDsblClkGtng;
  TestHal h{kept};
  const SwitchResult s = hostSwitch(h, false);
  CHECK(s.ok && !s.clockGatingOff && backToDevice(h, s).ok && (kept.gctl & kGctlDsblClkGtng));
}

void testGates()
{
  // The core, or only the glue's sleep clock, unclocked: nothing stored, nothing of the core loaded.
  for (bool Model::*clock : {&Model::master, &Model::sleep}) {
    Model m;
    m.*clock = false;
    TestHal h{m};
    const SwitchResult sw = hostSwitch(h, false);
    CHECK(!sw.ok && m.stores.empty() && std::strstr(sw.why, "not powered") && clean(m));
  }
  // The clocks drop at every point of the switch: no QSCRATCH store comes after it, and the way back repairs what was begun.
  for (const bool usb3 : {false, true})
    for (int at = 0; at < 9; ++at) {
      Model d;
      d.phyClock = usb3;
      if (usb3) d.qsGeneral = kUtmiAsPipe;
      d.dropClockAfterStores = at;
      TestHal h{d};
      const SwitchResult sw = hostSwitch(h, usb3);
      CHECK(clean(d));
      if (sw.ok) continue;
      d.dropClockAfterStores = -1;
      d.aggre = true;
      d.phyClock = false;
      const BackResult b = backToDevice(h, sw);
      CHECK(b.ok || !sw.gsnpsid);
      if (b.ok) CHECK(d.qsSs == sw.found.qsSs && d.qsHs == sw.found.qsHs && d.pipeClock() && clean(d));
    }
  // The device controller does not halt, an unknown IP, no PIPE clock behind a USB 3 switch: not a host.
  Model stuck;
  stuck.deviceCanHalt = false;
  TestHal hs{stuck};
  CHECK(!hostSwitch(hs, false).ok && !stuck.glueStores && prtcap(stuck.gctl) == kPrtcapDevice);
  Model other;
  other.gsnpsid = 0x12345678;
  TestHal ho{other};
  CHECK(!hostSwitch(ho, false).ok && other.stores.empty());
  Model dead;
  TestHal hd{dead};
  const SwitchResult sd = hostSwitch(hd, true);
  CHECK(!sd.ok && std::strstr(sd.why, "CSFTRST") && prtcap(dead.gctl) == kPrtcapDevice);
  // Back: the role register alone is not the role, and nothing without the clocks.
  Model role;
  TestHal hr{role};
  const SwitchResult sr = hostSwitch(hr, false);
  role.deviceRoleStuck = true;
  CHECK(sr.ok && !backToDevice(hr, sr).ok && !(role.qsHs & kOverrideHs) && !(role.qsSs & kOverrideSs));
  Model cold;
  TestHal hc{cold};
  const SwitchResult sc = hostSwitch(hc, false);
  cold.cfgNoc = false;
  const size_t before = cold.stores.size();
  CHECK(sc.ok && !backToDevice(hc, sc).ok && cold.stores.size() == before);
}

void testGlueReads()
{
  Model off;
  off.sleep = false;
  TestHal h{off};
  unsigned stores = 0, glue = 0;
  CHECK(!selectPipeClock(h, false, stores, glue) && !h.qsReads && off.stores.empty());
  for (bool usb3 : {false, true}) {
    Model disabled;
    disabled.phyClock = usb3;
    disabled.qsGeneral = (usb3 ? 0 : kUtmiAsPipe) | kQsPipeUtmiClkDis;
    TestHal pipe{disabled};
    CHECK(selectPipeClock(pipe, usb3, stores, glue) && disabled.pipeClock() && clean(disabled));

    // Drop the clock after each QSCRATCH read in turn, including readbacks, override RMWs and EXTRA_INP.
    for (bool reverse : {false, true}) {
      unsigned reads = 0;
      for (unsigned drop = 0; drop <= reads; ++drop) {
        Model m;
        m.phyClock = usb3;
        if (usb3) m.qsGeneral = kUtmiAsPipe, m.qsExtra = kQscratchSsDisable;
        TestHal hal{m};
        SwitchResult sw;
        if (reverse) {
          sw = hostSwitch(hal, usb3);
          CHECK(sw.ok);
          hal.qsReads = 0;
        }
        hal.loseClockAfterRead = drop;
        const bool ok = reverse ? backToDevice(hal, sw).ok : hostSwitch(hal, usb3).ok;
        if (!drop) reads = hal.qsReads;
        CHECK(ok == !drop && clean(m));
        CHECK(drop ? hal.qsReads == drop : reads > 0);
      }
    }
  }
}

// Model the running controller after Apple sets up its DMA registers.
Xhci appleRunning(TestHal &h)
{
  CHECK(hostSwitch(h, false).ok);
  h.m.usbcmd = kUsbCmdRun | kUsbCmdInte;
  h.m.usbsts = 0;
  h.m.config = 8;
  h.m.iman = kImanIe;
  h.m.erstsz = 1;
  h.m.dcbaap = 5ull << 30;
  h.m.erdp = h.m.dcbaap + 0x2000;
  h.m.erstba = h.m.dcbaap + 0x3000;
  return readCaps(h);
}

void testXhciStop()
{
  Model m;
  TestHal h{m};
  const Xhci x = appleRunning(h);
  CHECK(x.sane && xhciStop(h, x).ok && !m.dcbaap);
  CHECK(clean(m));

  Model liveRings;
  TestHal ringsHal{liveRings};
  const Xhci live = appleRunning(ringsHal);
  liveRings.stuckErstsz = 1;
  CHECK(!xhciStop(ringsHal, live).ok);

  Model clockLoss;
  TestHal clockHal{clockLoss};
  const Xhci powered = appleRunning(clockHal);
  clockLoss.dropClockAfterStores = int(clockLoss.stores.size()) + 1;
  CHECK(!xhciStop(clockHal, powered).ok && !(clockLoss.usbcmd & kUsbCmdHcrst));
  CHECK(clean(clockLoss));

  // HCRST can clear before the controller is safe to hand back.
  Model stalled;
  TestHal hstalled{stalled};
  const Xhci running = appleRunning(hstalled);
  stalled.resetCnrStuck = true;
  const auto stopped = xhciStop(hstalled, running);
  CHECK(!stopped.ok && (stopped.usbsts & kUsbStsCnr) && !(stalled.usbcmd & kUsbCmdHcrst));

  Model unready;
  TestHal hunready{unready};
  const Xhci notReady = appleRunning(hunready);
  unready.usbsts = kUsbStsCnr;
  unready.cnrReads = 1 << 30;
  CHECK(!xhciStop(hunready, notReady).ok && unready.xhciStores == 0);

  Model invalid;
  TestHal hinvalid{invalid};
  CHECK(hostSwitch(hinvalid, false).ok);
  for (uint32_t &w : invalid.cap) w = UINT32_MAX;
  const Xhci unavailable = readCaps(hinvalid);
  CHECK(!unavailable.sane && !xhciStop(hinvalid, unavailable).ok && invalid.xhciStores == 0);
}

}  // namespace

int main()
{
  testSwitch(false);
  testSwitch(true);
  testCoreReset();
  testHostWords();
  testGates();
  testGlueReads();
  testXhciStop();
  if (failures) {
    std::printf("xhcihost_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("xhcihost_host: all passed\n");
  return 0;
}
