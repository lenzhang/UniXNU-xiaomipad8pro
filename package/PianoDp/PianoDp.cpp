// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDp: USB-C DisplayPort Alt Mode for macOS 27 on piano (SM8750), native at EL1. Design, ladder and test plan:
// docs/drivers/displayport.md (B8). Facts and their sources: DpHw.h. Level 1 is read only:
//   piano-dp=1  D1, the survey (DpSurvey.h): PianoDpu's display gate, DISPCC's DP clocks, the DP controller's blocks each only with its
//               own clocks on (version, HPD and AUX state, link, stream), the QMP PHY's DP half only with the PHY's power domain and
//               clocks on (DP_COM mode and orientation, the DP PHY's revision, power-down, mode, status), the DPU's DP side (every CTL
//               and LM, MERGE_3D, INTF0/INTF3, the TOP words) and what of it is free for a DP path, the orientation and DIO4485 pins.
//               Every MMIO access is a load. Then D2, the port events: registered with PianoPower's client contract
//               (PianoAdspContract.h, piano_port_events), every USB-C port notification the DSP sends is decoded (DpPort.h) and its
//               changes logged per port: attach, detach, DisplayPort entry and exit, pin assignment, orientation, HPD up and down,
//               IRQ_HPD, with what a plug would program (logged, never written). Event-driven: the thread sleeps until PianoPower hands
//               it a notification (PianoPower must run at level 2 for any to come). The first HPD-high re-reads the survey's gates.
// Further arguments: piano-dp-survey=0 (no survey: no MMIO at all), piano-dp-raw=N (the bytes of the first N notifications, default
// 16), piano-dp-delay=S (wait S s before the survey, default 0). D6's arguments (piano-dp-fake*, DpFake.h) are NativeGopDisplay's; this
// kext only logs the configuration they make. The injectable AUX and combo-PHY engines are built as separate objects.
// The isolated Phase 2A profile also needs piano-dp-train=1 and piano-dp-live=1.
// Without piano-dp the driver declines in probe() and maps nothing.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <PianoAdspContract.h>
#include <PianoUsbcArbiter.h>
#include <PianoUsbcContract.h>
#include <PianoObserveSysctl.h>
#include "DpSurvey.h"
#include "DpPort.h"
#include "DpFake.h"
#include "DpAuxEngine.h"
#include "DpExternalModes.h"
#include "DpObserve.h"
#include "DpConnector.h"
#include "DpSm8750.h"
#include "DpSm8750Kernel.h"
#include "DpSession.h"
#include "DpSound.h"
#include "DpWay.h"
#include "gpl-2.0-only/DpTransport.h"
#include "../PianoDpu/DpuDpKernel.h"
#include "../PianoDpu/PianoDpuFlipClient.h"

using namespace pianodp;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_dp_stage = 0;
}

namespace {

struct Args {
  uint32_t level, survey, raw, delay, train;
  // The D1 survey reads DISPCC behind GCC's enabled and hardware-gated display AHB branch under PianoDpu's rule
  // (piano-dpu-ahb-vote=1, the level-2 default); the strict rule (else) reads nothing there.
  bool hwGatedAhb;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-dp", pianoboot::kDefaultDpLevel);
  gArgs.train = gArgs.level > 1 ? bootArg("piano-dp-train", 1) : 0;
  gArgs.survey = bootArg("piano-dp-survey", 1);
  gArgs.raw = bootArg("piano-dp-raw", 16);
  if (gArgs.raw > 1000) gArgs.raw = 1000;
  gArgs.delay = bootArg("piano-dp-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  const uint32_t dpu = bootArg("piano-dpu", pianoboot::kDefaultDpuLevel);
  gArgs.hwGatedAhb = bootArg("piano-dpu-ahb-vote", dpu >= 2 ? 1 : 0) == 1;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDp: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dp_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The DP engine's observation lines already carry their fields (route/session generation); note adds "PianoDp: ".
void observeLine(void *, const char *text)
{
  note("%s", text);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Explicit ldr, as PianoDpu does. This file has no store helper.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// PianoDpu's scheme: a page is mapped (device memory, uncached) the first time one of its words is loaded, and every page is unmapped
// after the pass. The survey touches about 40 pages: GCC, TCSR, DISPCC, the DP controller, the QMP PHY, the DPU's TOP/CTL/LM/MERGE_3D/
// INTF pages, three TLMM pins.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 48;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

uint32_t surveyLoad(uint64_t pa)
{
  using namespace pianodpu;
  using pianousbhost::kQmp;
  using pianousbhost::kQmpBytes;
  const auto in = [pa](uint64_t base, uint32_t size) { return pa >= base && pa - base < size; };
  if (in(kDispCc, 0x20000) && !displayBusReady(load, gArgs.hwGatedAhb)) return UINT32_MAX;
  if (in(kMdp, kMdpBytes) || in(kDpFirst, kDpEnd - kDpFirst)) {
    if (!displayCoreReady(load, gArgs.hwGatedAhb)) return UINT32_MAX;
    if (in(kDpFirst, kDpEnd - kDpFirst) && !branchOn(load(kDispCc + kCcDpAux))) return UINT32_MAX;
    if ((in(kDpLink, kDpEnd - kDpLink) || pa == kDpAhb + kAhbIntrStatus2) &&
        (!branchOn(load(kDispCc + kCcDpLink)) || !branchOn(load(kDispCc + kCcDpLinkIntf)))) return UINT32_MAX;
    if (in(kDpP0, kDpP0Bytes) && !branchOn(load(kDispCc + kCcDpPixel0))) return UINT32_MAX;
  }
  if (in(kQmp, kQmpBytes)) {
    const auto clocks = pianousbhost::surveyClocks(load);
    if (!clocks.phyOn || clocks.clkrefUsb3 == UINT32_MAX || !(clocks.clkrefUsb3 & 1u) ||
        (load(kGcc + pianousbhost::kGccUsb3PhyPrimBcr) & pianousbhost::kBcrReset) ||
        (load(kGcc + pianousbhost::kGccUsb3DpPhyPrimBcr) & pianousbhost::kBcrReset)) return UINT32_MAX;
  }
  return load(pa);
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

const char *onOff(uint32_t cbcr) { return pianodpu::branchOn(cbcr) ? "on" : "off"; }

// What a refused connect named (the DPU's answer, pianodpd::Result): the attended log's line per mode tried.
const char *scanoutResultName(pianodpd::Result result)
{
  using pianodpd::Result;
  switch (result) {
    case Result::offline: return "PianoDpu has no DP scanout (its arena is off this boot)";
    case Result::ok: return "accepted";
    case Result::stale: return "the generation retired during the connect";
    case Result::busy: return "the output is busy (the display's translation is not up yet, or another lease holds it)";
    case Result::mode: return "the timing takes more than two mixers";
    case Result::backend: return "the provider or the DPU failed while bringing it up";
    case Result::held: return "the previous lease is still held";
  }
  return "?";
}
constexpr unsigned kConnectTries = 4;   // connect attempts per trained link across the admitted modes
constexpr unsigned kConnectRetryMs = 500;

// ------------------------------------------------------------------------------------------------------------ the report
void reportGate(const Survey &s)
{
  const pianodpu::ClockGate &g = s.mdss;
  note("gate: %s (gcc disp ahb %08x, dispcc mdss gdsc %08x ahb %08x mdp %08x)", g.why, g.gccDispAhb, g.gdsc, g.ahb, g.mdp);
  if (!s.clocks.read) {
    note("dispcc dp clocks: not read (GCC's display AHB clock is off: DISPCC itself is not readable)");
    return;
  }
  const DpClocks &c = s.clocks;
  note("dispcc dp branches: aux %08x (%s) link %08x (%s) link_intf %08x (%s) pixel0 %08x (%s) pixel1 %08x (%s) crypto %08x (%s) "
       "usb_router_link_intf %08x (%s)", c.aux, onOff(c.aux), c.link, onOff(c.link), c.linkIntf, onOff(c.linkIntf), c.pixel0,
       onOff(c.pixel0), c.pixel1, onOff(c.pixel1), c.crypto, onOff(c.crypto), c.routerLinkIntf, onOff(c.routerLinkIntf));
  const Rcg aux = rcg(c.auxRcg[0], c.auxRcg[1]), link = rcg(c.linkRcg[0], c.linkRcg[1]), px0 = rcg(c.pixel0Rcg[0], c.pixel0Rcg[1]),
            px1 = rcg(c.pixel1Rcg[0], c.pixel1Rcg[1]);
  note("dispcc dp rcgs: aux %08x/%08x (%s, source %u, half-divider %u) link %08x/%08x (%s, source %u) pixel0 %08x/%08x (%s, source "
       "%u, mode %u, M %08x N %08x D %08x) pixel1 %08x/%08x (%s) link divider %08x", c.auxRcg[0], c.auxRcg[1],
       aux.on ? "root on" : "root off", aux.source, aux.halfDivider, c.linkRcg[0], c.linkRcg[1], link.on ? "root on" : "root off",
       link.source, c.pixel0Rcg[0], c.pixel0Rcg[1], px0.on ? "root on" : "root off", px0.source, px0.mode, c.pixel0Rcg[2],
       c.pixel0Rcg[3], c.pixel0Rcg[4], c.pixel1Rcg[0], c.pixel1Rcg[1], px1.on ? "root on" : "root off", c.linkDiv);
}

void reportCtrl(const Survey &s)
{
  const DpCtrl &d = s.ctrl;
  if (!d.core) {
    note("dp controller: %s", d.why);
    return;
  }
  const Version v = hwVersion(d.hwVersion);
  note("dp ahb: hw version %08x (%u.%u.%u), sw reset %08x, phy ctrl %08x, clk ctrl %08x active %08x, intr %08x %08x %08x %08x, mask4 %08x",
       d.hwVersion, v.major, v.minor, v.step, d.swReset, d.phyCtrl, d.clkCtrl, d.clkActive, d.intr[0], d.intr[1], d.intr[2], d.intr[3],
       d.intrMask4);
  note("dp aux: hpd ctrl %08x (detection %s), hpd int status %08x (state %s), mask %08x, reftimer %08x, event times %08x %08x; aux "
       "ctrl %08x (%s), trans ctrl %08x, timeout count %08x, limits %08x, status %08x", d.hpdCtrl, (d.hpdCtrl & 1u) ? "on" : "off",
       d.hpdIntStatus, hpdStateName(hpdState(d.hpdIntStatus)), d.hpdIntMask, d.hpdRefTimer, d.hpdEventTime[0], d.hpdEventTime[1],
       d.auxCtrl, (d.auxCtrl & 1u) ? "enabled" : "disabled", d.auxTransCtrl, d.auxTimeoutCount, d.auxLimits, d.auxStatus);
  if (d.link)
    note("dp link: mainlink ctrl %08x (%s), state ctrl %08x, configuration %08x (%u lanes), total %08x active %08x misc %08x, lane map "
         "%08x, mainlink ready %08x, levels %08x, tu %08x", d.mainlinkCtrl, (d.mainlinkCtrl & 1u) ? "enabled" : "off", d.stateCtrl,
         d.configCtrl, configuredLanes(d.configCtrl), d.totalHorVer, d.activeHorVer, d.misc, d.laneMap, d.mainlinkReady, d.levels, d.tu);
  if (d.stream)
    note("dp p0: bist %08x, timing engine %08x (%s), intf config %08x, hsync %08x, vsync period %08x, display hctl %08x, tpg %08x",
         d.p0Bist, d.p0TimingEn, (d.p0TimingEn & 1u) ? "on" : "off", d.p0IntfConfig, d.p0HsyncCtl, d.p0VsyncPeriod, d.p0DisplayHctl,
         d.p0Tpg);
  note("dp controller: %s", d.why);
}

void reportPhy(const Survey &s)
{
  const pianousbhost::Clocks &c = s.usb;
  if (!s.phy.read) {
    note("qmp: not read (the PHY's power domain or its aux/com_aux clock is off: usb3 phy gdsc %08x, aux %08x, com_aux %08x, pipe "
         "%08x, tcsr usb3 clkref %08x)", c.phyGdsc, c.aux, c.comAux, c.pipe, c.clkrefUsb3);
    return;
  }
  const DpPhy &p = s.phy;
  const pianousbhost::Qmp &q = p.com;
  const unsigned o = pianousbhost::qmpOrientation(q.typec);
  note("qmp dp_com: mode %08x (%s), sw reset %08x, power down %08x, swi %08x, typec %08x (%s), typec pwrdn %08x, reset ovrd %08x (dp "
       "reset %s, usb3 reset %s); usb3 pcs status %08x power down %08x start %08x", q.phyMode, pianousbhost::qmpModeName(q.phyMode),
       q.swReset, q.powerDown, q.swi, q.typec, o == 0 ? "lanes by the PHY's own CC input" : o == 1 ? "normal" : "reverse", q.typecPwrdn,
       q.resetOvrd, (q.resetOvrd & kOvrdDpReset) ? "held" : "released", (q.resetOvrd & kOvrdUsbReset) ? "held" : "released",
       q.pcsStatus1, q.pcsPowerDown, q.pcsStart);
  char pd[64];
  pdCtlText(p.pdCtl, pd, sizeof pd);
  note("qmp dp phy: revision %02x %02x %02x %02x, cfg %08x cfg_1 %08x, pd_ctl %08x (%s: %s), mode %08x, vco div %08x, status %08x "
       "(tsync %s, ready %s), aux int status %08x; dp serdes c_ready %08x (%s) cmn %08x (freq %s, pll %s)", p.revision[0] & 0xffu,
       p.revision[1] & 0xffu, p.revision[2] & 0xffu, p.revision[3] & 0xffu, p.cfg, p.cfg1, p.pdCtl, pd, pdCtlVerdict(p.pdCtl), p.mode,
       p.vcoDiv, p.status, (p.status & kPhyTsyncDone) ? "done" : "no", (p.status & kPhyReady) ? "yes" : "no", p.auxIntStatus,
       p.cReadyStatus, (p.cReadyStatus & kCReady) ? "ready" : "not ready", p.cmnStatus, (p.cmnStatus & kCmnFreqDone) ? "done" : "no",
       (p.cmnStatus & kCmnPllLocked) ? "locked" : "not locked");
  note("qmp dp phy aux_cfg0..9 as found: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", p.auxCfg[0] & 0xffu, p.auxCfg[1] & 0xffu,
       p.auxCfg[2] & 0xffu, p.auxCfg[3] & 0xffu, p.auxCfg[4] & 0xffu, p.auxCfg[5] & 0xffu, p.auxCfg[6] & 0xffu, p.auxCfg[7] & 0xffu,
       p.auxCfg[8] & 0xffu, p.auxCfg[9] & 0xffu);
}

void reportPath(const Survey &s, char *summary, size_t size)
{
  using namespace pianodpu;
  const SecondPath &p = s.path;
  if (!p.read) {
    note("dpu dp side: not read (the display gate is closed)");
    snprintf(summary, size, "dpu not read");
    return;
  }
  const PathView v = viewPath(p);
  if (!v.readable) {
    note("dpu dp side: resource snapshot incomplete");
    snprintf(summary, size, "dpu resource state unknown");
    return;
  }
  note("dpu top: intf sel %08x, dp phy intf sel %08x, intr en %08x (intf0 underrun %s vsync %s) status %08x", p.intfSel, p.dpPhyIntfSel,
       p.intrEn, ((p.intrEn >> kIntrIntfUnderrun[0]) & 1u) ? "on" : "off", ((p.intrEn >> kIntrIntfVsync[0]) & 1u) ? "on" : "off",
       p.intrStatus);
  for (unsigned i = 0; i < kCtlCount; ++i) {
    const CtlView c = viewCtl(p.ctls[i]);
    if (!((v.busyCtls >> i) & 1u) && i != 1) continue;   // the busy ones and CTL1 (the DP path's first choice)
    note("dpu ctl%u: top %08x (%s, group %u), intf %#x, lm %#x, pipes %#x fetch %#x, merge_3d %#x, dsc %#x, flush %08x%s", i,
         p.ctls[i].top, c.video ? "video" : "command", c.group, c.intfs, c.lms, c.pipes, c.fetch, c.merge3d, c.dsc, p.ctls[i].flush,
         (v.busyCtls >> i) & 1u ? "" : " (free)");
  }
  for (unsigned i = 0; i < kLmCount; ++i) {
    const LmView l = viewLm(p.lms[i]);
    if (!p.lms[i].outSize && !l.stagedPipes && !((v.busyLms >> i) & 1u)) continue;
    note("dpu lm%u: out %ux%u, op %08x%s, staged pipes %#x from stage %d%s", i, l.out.w, l.out.h, p.lms[i].opMode,
         l.right ? " (right of a pair)" : "", l.stagedPipes, l.firstStage, (v.busyLms >> i) & 1u ? "" : " (in no CTL: stale)");
  }
  note("dpu merge_3d: 0 %08x/%08x 1 %08x/%08x 2 %08x/%08x 3 %08x/%08x (mux/mode)", p.merge3d[0][0], p.merge3d[0][1], p.merge3d[1][0],
       p.merge3d[1][1], p.merge3d[2][0], p.merge3d[2][1], p.merge3d[3][0], p.merge3d[3][1]);
  for (unsigned k = 0; k < 2; ++k) {
    const IntfRegs &f = p.intf[k];
    const IntfTiming t = viewIntf(f);
    note("dpu intf%u (%s): en %08x (timing engine %s), config %08x config2 %08x, %ux%u (htotal %u vtotal %u), mux %08x, status %08x, "
         "frame count %08x, intr en %08x status %08x", k ? 3u : 0u, k ? "DP MST" : "DP", f.en, t.enabled ? "running" : "off", f.config,
         f.config2, t.hactive, t.vactive, t.htotal, t.vtotal, f.mux, f.status, f.frameCount, f.intrEn, f.intrStatus);
  }
  if (v.panelCtl >= 0)
    note("dpu: the panel's path is ctl%d (intf %#x, lm %#x, merge_3d %#x); busy: ctls %#x, lms %#x, merge_3d %#x, intfs %#x", v.panelCtl,
         v.panelIntfs, v.panelLms, v.panelMerge3d, v.busyCtls, v.busyLms, v.busyMerge3d, v.busyIntfs);
  else
    note("dpu: no CTL drives INTF1/INTF2 (the panel's path was not found); busy: ctls %#x, lms %#x", v.busyCtls, v.busyLms);
  if (v.fourK)
    note("dpu verdict: ctl%d, lm%d/lm%d, merge_3d 1 and intf0 appear idle in the snapshot",
         v.dpCtl, 2 * v.dpLmPair, 2 * v.dpLmPair + 1);
  else
    note("dpu verdict: DP path ctl %d, lm pair %d (lm%d/lm%d), merge_3d 1 %s, intf0 %s: %s", v.dpCtl, v.dpLmPair,
         v.dpLmPair >= 0 ? 2 * v.dpLmPair : -1, v.dpLmPair >= 0 ? 2 * v.dpLmPair + 1 : -1, v.merge3d1Free ? "free" : "taken",
         v.intf0Running ? "running" : v.intf0Free ? "free" : "taken",
         v.dpCtl >= 0 && v.dpLmPair >= 0 && v.intf0Free ? "narrow-path candidates appear idle" : "no idle DP path candidate");
  snprintf(summary, size, "panel ctl%d lm %#x; dp ctl%d lm pair %d merge_3d1 %s intf0 %s", v.panelCtl, v.panelLms, v.dpCtl, v.dpLmPair,
           v.merge3d1Free ? "free" : "taken", v.intf0Running ? "running" : v.intf0Free ? "free" : "taken");
}

void reportPins(const Survey &s)
{
  using namespace pianousbhost;
  const PinDecode o = decodePin(s.pins.orientation.cfg, s.pins.orientation.io), a = decodePin(s.pins.sda.cfg, s.pins.sda.io),
                  b = decodePin(s.pins.scl.cfg, s.pins.scl.io);
  note("pins: gpio%u (Type-C orientation) cfg %08x io %08x: in %u (%s), pull %s; gpio%u/gpio%u (DIO4485 I2C) function %u/%u, in %u/%u; "
       "the DIO4485 is not read (an I2C read takes the pins)", kGpioOrientation, s.pins.orientation.cfg, s.pins.orientation.io, o.in,
       o.in ? "reverse" : "normal or none", pullName(o.pull), kGpioMuxSda, kGpioMuxScl, a.function, b.function, a.in, b.in);
}

// One line for a re-read after a plug: the gates and the words that would change if anything lit the path.
void reportGatesAgain(const Survey &s, const char *why)
{
  note("%s: dispcc dp aux %s link %s pixel0 %s; dp controller %s; qmp %s%s%s; intf0 %s", why, s.clocks.read ? onOff(s.clocks.aux) : "?",
       s.clocks.read ? onOff(s.clocks.link) : "?", s.clocks.read ? onOff(s.clocks.pixel0) : "?", s.ctrl.core ? "clocked" : "not clocked",
       s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read", s.phy.read ? ", dp pd_ctl " : "",
       s.phy.read ? pdCtlVerdict(s.phy.pdCtl) : "", s.path.read ? (pianodpu::viewIntf(s.path.intf[0]).enabled ? "running" : "off") : "?");
}

void reportFake()
{
  FakeArgs a;
  a.dp = gArgs.level;
  a.plug = bootArg("piano-dp-fake", 0);
  a.boot = bootArg("piano-dp-fake-boot", 0);
  a.unplug = bootArg("piano-dp-fake-unplug", 0);
  a.cycles = bootArg("piano-dp-fake-cycles", 0);
  a.primary = bootArg("piano-dp-fake-primary", 0);
  char mode[32] = {}, mm[32] = {};
  if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof mode)) a.mode = mode;
  if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof mm)) a.mm = mm;
  const FakeConfig c = fakeConfig(a);
  if (!c.armed) {
    if (a.plug || a.boot) note("D6 fake display: off (%s)", c.note);
    return;
  }
  char when[96];
  if (c.atBoot) snprintf(when, sizeof when, "connected from its start");
  else snprintf(when, sizeof when, "hot-plugged %u s after its start", c.plugS);
  char cycle[96] = "";
  if (c.unplugS) snprintf(cycle, sizeof cycle, ", then unplugged and plugged every %u s, %u plugs in all, ending plugged", c.unplugS, c.cycles);
  note("D6 fake display (NativeGopDisplay's second instance, RAM-backed, no hardware): %ux%u@%u, %ux%u mm, primary %u; %s%s%s%s",
       c.width, c.height, c.hz, c.widthMm, c.heightMm, c.primary, when, cycle, *c.note ? "; " : "", c.note);
}

}  // namespace

// The external display's sound (DpSound.h): its own lock, because PianoAudio's threads ask while this one drains.
struct SoundEnv {
  IOLock *mutex = nullptr;
  void lock() { IOLockLock(mutex); }
  void unlock() { IOLockUnlock(mutex); }
  void sleep(unsigned ms) { IOSleep(ms); }
};
struct SoundLink {
  DpLink link{};
  bool soundOn() { return dpBoard().soundOn(link); }
  bool soundOff() { return dpBoard().soundOff(); }
};

// ------------------------------------------------------------------------------------------------------------ the service
class PianoDp : public IOService {
  OSDeclareDefaultStructors(PianoDp)

  // Port notifications from PianoPower's thread, for the log, drained by ours.
  static constexpr unsigned kRing = 16;
  IOSimpleLock *fLock = nullptr;
  PianoPortEvent fRing[kRing];
  // The display's way from the plug to its frames, for people (DpWay.h): machdep.piano_dp_state and a line per step. Under the port lock.
  DpWay fWay;
  uint32_t fTurn = 0;   // the way that the worker's route belongs to
  // The port owner's pass (PianoUsbcPort.h): its thread waits while ours works on the route. Under the port lock.
  DpConnector fConnector;
  PianoPortDisplay fPort{};
  PianoPortDisplay fSeenPort{}, fRoutePort{};   // the worker's: as the last pass showed it, and as the last route had it
  bool fPassWanted = false;
  bool fTrainingAvailable = false;
  pianodpd::Stream fStream = pianodpd::Stream::off;
  IOLock *fStreamLock = nullptr;
  IOService *fDpu = nullptr;
  DpAuxEngine *fAux = nullptr;
  StreamSession fSession;
  DpTrainingTicket fTicket;
  DpDiscovery fDiscovery;
  DpLink fLink{};
  pianodpd::Sink fSink;
  SoundEnv fSoundEnv;
  SoundLink fSoundLink;
  DpSoundPort<SoundEnv, SoundLink> fSound{fSoundEnv};
  bool fSoundUsable = false;
  DpExternalModes fModes;
  StreamPlan fPlans[DpExternalModes::kMaxModes]{};
  StreamPlan fSelected{};
  sm8750dp::DpDscSinkCaps fDscSink{};
  pianodpd::HeadMode fPublishedModes[pianodp::kMaxExternalTimingModes]{};
  pianodpd::HeadModes fHeadModes;
  uint32_t fCurrentTimingId = 0;
  uint32_t fPreferredTimingId = 0;   // the discovery's default mode when the client has chosen none
  uint32_t fChosenTimingId = 0;   // the mode the display's client chose, kept over its sleep and a retrain, until the unplug
  bool fDisplayOn = true;         // the display does not sleep; its client writes it from its own thread
  bool fAnnounced = false;        // the DPU still shows the head of a stream, dark between two of them
  uint64_t fNextConnect = 0;
  unsigned fConnectTries = 0;
  bool fStreamOnline = false;
  uint32_t fFrame = 0;
  uint64_t fLastFrameMs = 0, fFrameReportDue = 0;
  // Lane 2 stream observation: INTF_0 counter at enable and the +1 s reading, once per stream generation.
  uint64_t fStreamEnableMs = 0, fObserveDue = 0, fObserveGeneration = 0;
  uint32_t fFrameAtEnable = 0;
  bool fFrameAtEnableValid = false, fObservePending = false;
  unsigned fHead = 0, fCount = 0;
  uint32_t fDropped = 0, fDroppedLogged = 0;
  PortState fPorts[kPorts];
  uint32_t fEvents = 0, fInvalid = 0;
  bool fResurveyed = false, fResurvey = false;   // the first plug's re-read, and that it waits for a pass
  // The live switches (machdep.piano_usbc.dp/lanes, PianoUsbcArbiter.h).
  bool fRoute = false, fRefused = false;   // the port has a display; the switches exclude it
  // Work on the route that waits for a pass, asked for when it is due (ms since boot, 0: none).
  uint64_t fRestoreDue = 0, fRouteRetryDue = 0, fIrqRetryDue = 0;
  unsigned fRestoreRetries = 0, fRouteRetries = 0;
  const char *fRestoreLogged = nullptr;
  bool fLinkOver = false, fKicked = false;   // the stream ended without the port's doing; the pass is asked for
  static constexpr unsigned kRouteRetryMs = 250, kRouteRetries = 60;   // PianoDpu may still bring the display subsystem up
  static constexpr unsigned kRestoreRetries = 3, kRestoreRetryMs = 100;
  unsigned fAppliedLevel = 0;
  uint32_t fRouteGeneration = 0;
  uint32_t fAppliedKey = ~0u;
  int32_t fLanes = 0;
  const char *fLevelWhy = "";
  uint64_t fReportedEpoch = ~0ull;
  uint32_t fReported = ~0u;

  template <class F> void way(F f)
  {
    const uint64_t ms = nowMs();
    IOSimpleLockLock(fLock);
    f(fWay, fTurn, ms);
    IOSimpleLockUnlock(fLock);
  }
  void wayNews();
  static int waySysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);

  static void thread(void *self, wait_result_t);
  unsigned liveLevel();
  void reportPlan(const DpAuxEngine &aux, unsigned level);
  static void portEvent(void *context, const PianoPortEvent *event);
  static void portPass(void *context, const PianoPortDisplay *port);
  void run();
  void runSurvey(bool full);
  void handle(const PianoPortEvent &e);
  void trainLink(const PortEvent &e, DpAuxEngine &aux, const DpTrainingTicket &ticket);
  bool closeRoute(DpAuxEngine &aux);
  void passRoute(DpAuxEngine &aux);
  bool routeDue(const DpAuxEngine &aux);
  uint32_t policyKey(unsigned level) const { return level | uint32_t(fLanes) << 4; }
  void logRaw(const PianoPortEvent &e);
  void publishPort(unsigned port);
  void connectStream();
  pianodpd::Result connectMode(const pianodpu::dp::Connection &, pianodpd::Request &);
  void streamConnected(const pianodpu::dp::Connection &);
  IOReturn switchStreamMode(pianodpd::Request &);
  bool drainStream(bool switchingMode = false);
  bool serviceStream();
  bool displayOn() const { return __atomic_load_n(&fDisplayOn, __ATOMIC_ACQUIRE); }
  bool sinkHere();
  void withdrawDisplay();
  IOReturn scanout(pianodpd::Request &, const void *connection = nullptr, const void *data = nullptr);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};

OSDefineMetaClassAndStructors(PianoDp, IOService)

static PianoDp *gWayOwner;   // machdep.piano_dp_state reads its way

IOService *PianoDp::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoDp::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (dpTrainingEnabled(gArgs.level, gArgs.train))
    note("start: piano-dp=%u: D3 discovery requested, D1 survey %s, D2 port events need piano-power=2",
         gArgs.level, gArgs.survey ? "enabled" : "disabled");
  else
    note("start: piano-dp=%u%s: read only: %s the port events (D2: needs piano-power=2, whose DSP sends them); nothing is written", gArgs.level,
         gArgs.level > 1 ? " (training disarmed)" : "",
         gArgs.survey ? "the D1 survey (DP controller, QMP DP half, the DPU's DP side, each block behind its clock gate), then"
                      : "no survey (piano-dp-survey=0: no MMIO at all), only");
  reportFake();
  setProperty("piano-dp", gArgs.level, 32);
  fLock = IOSimpleLockAlloc();
  if (!fLock) {
    stage(-1, "no port lock");
    return true;
  }
  fStream = pianodpd::streamProfile(bootArg);
  if (fStream != pianodpd::Stream::off) {
    fStreamLock = IOLockAlloc();
    fSoundEnv.mutex = IOLockAlloc();
    if (!fStreamLock || !fSoundEnv.mutex) fStream = pianodpd::Stream::off;
  }
  thread_t t = nullptr;
  retain(); // The worker and its port-event registration live for the boot.
  if (kernel_thread_start(&PianoDp::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    IOSimpleLockFree(fLock);
    fLock = nullptr;
    if (fStreamLock) IOLockFree(fStreamLock);
    fStreamLock = nullptr;
    fStream = pianodpd::Stream::off;
    release();
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(t);
  gWayOwner = this;
  static struct sysctl_oid wayOid;
  pianoobserve::registerReadOnlyPublic(wayOid, "piano_dp_state", 0, waySysctl);
  if (fStream != pianodpd::Stream::off) registerService();
  return true;
}

void PianoDp::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dp");
  auto *service = static_cast<PianoDp *>(self);
  service->run();
  service->release();
}

// machdep.piano_dp_state: no register, no name or number of a display.
int PianoDp::waySysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  return pianoobserve::readPublic<DpWay::kText>(req, [](pianoobserve::Text &t) {
    PianoUsbcObservation port{};
    piano_usbc_observation(&port);
    DpWay now;
    gWayOwner->way([&now](DpWay &w, uint32_t, uint64_t) { now = w; });
    const uint64_t ms = nowMs();
    now.text(t, piano_usbc_observation_fresh(&port, ms) ? port.status : nullptr, ms);
  });
}

// PianoPower's thread: copy and wake ours (PianoAdspContract.h rule 2).
void PianoDp::portEvent(void *context, const PianoPortEvent *event)
{
  PianoDp *self = static_cast<PianoDp *>(context);
  const PortEvent decoded = decodePortEvent(event->data, event->length);
  const uint64_t ms = nowMs();
  IOSimpleLockLock(self->fLock);
  self->fWay.notified(decoded, ms);
  if (self->fCount < kRing) {
    const unsigned slot = (self->fHead + self->fCount) % kRing;
    self->fRing[slot] = *event;
    self->fCount++;
  } else {
    self->fDropped++;
  }
  IOSimpleLockUnlock(self->fLock);
  thread_wakeup((event_t)self);
}

// The port owner's thread. The route changes hands here: while this waits, ours may take the PHY, train, and give it back.
void PianoDp::portPass(void *context, const PianoPortDisplay *port)
{
  PianoDp *self = static_cast<PianoDp *>(context);
  IOSimpleLockLock(self->fLock);
  self->fPort = *port;
  self->fConnector.pass(*port);
  self->fPassWanted = true;
  IOSimpleLockUnlock(self->fLock);
  thread_wakeup((event_t)self);
  for (;;) {
    assert_wait((event_t)&self->fPassWanted, THREAD_UNINT);
    IOSimpleLockLock(self->fLock);
    const bool wanted = self->fPassWanted;
    IOSimpleLockUnlock(self->fLock);
    if (!wanted) break;
    thread_block(THREAD_CONTINUE_NULL);
  }
  clear_wait(current_thread(), THREAD_AWAKENED);
}

void PianoDp::runSurvey(bool full)
{
  // The snapshot of every block and the reports' own buffers are over 3 KiB together: the snapshot is not on the kernel stack.
  Survey *snapshot = new Survey;
  Survey &s = *snapshot;
  survey(s, surveyLoad, gArgs.hwGatedAhb);
  if (full) {
    reportGate(s);
    reportCtrl(s);
    reportPhy(s);
    char summary[160];
    reportPath(s, summary, sizeof summary);
    reportPins(s);
    char line[240];
    snprintf(line, sizeof line, "dp %s; qmp %s; %s", s.ctrl.core ? "clocked" : "not clocked",
             s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read", summary);
    setProperty("piano-dp-survey", line);
    note("summary: %s", line);
  } else {
    reportGatesAgain(s, "after the first HPD high, read again");
  }
  note("%s: %u MMIO loads, 0 stores; %u pages mapped, %u map failures", full ? "survey done" : "re-read done", s.loads, gPageCount,
       gMapFailures);
  delete snapshot;
  unmapAll();
}

void PianoDp::logRaw(const PianoPortEvent &e)
{
  const uint8_t *d = e.data;
  char hex[3 * PIANO_PORT_EVENT_MAX + 1];
  unsigned at = 0;
  const uint32_t n = e.length < PIANO_PORT_EVENT_MAX ? e.length : PIANO_PORT_EVENT_MAX;
  for (uint32_t i = 0; i < n && at + 4 < sizeof hex; ++i) {
    static const char digits[] = "0123456789abcdef";
    if (i && (i % 4) == 0) hex[at++] = ' ';
    hex[at++] = digits[d[i] >> 4];
    hex[at++] = digits[d[i] & 15];
  }
  hex[at] = 0;
  note("event #%u: %u bytes: %s", e.sequence, e.length, hex);
}

void PianoDp::publishPort(unsigned port)
{
  const PortState &s = fPorts[port];
  char key[20], value[120];
  snprintf(key, sizeof key, "piano-dp-port%u", port);
  snprintf(value, sizeof value, "%s, mux %u, %s, pin %c, HPD %s; %u events, %u plugs, %u unplugs, %u IRQ_HPD",
           s.attached ? (s.dp ? "DisplayPort" : "attached") : "detached", s.mux, orientationName(s.orientation),
           pinInfo(s.pin).letter, s.hpd ? "high" : "low", s.events, s.plugs, s.unplugs, s.irqs);
  setProperty(key, value);
}

IOReturn PianoDp::scanout(pianodpd::Request &request, const void *connection, const void *data)
{
  return fDpu->callPlatformFunction(pianodpd::kScanoutFunction, false, &request, const_cast<void *>(connection),
                                    const_cast<void *>(data), this);
}

IOReturn PianoDp::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  using namespace pianodpd;
  if (name && name->isEqualTo(kSoundFunction)) {
    const auto *client = static_cast<const DpSoundClient *>(p1);
    auto *ops = static_cast<DpSoundOps *>(p2);
    if (!client || !ops || client->size < sizeof *client || !client->changed) return kIOReturnBadArgument;
    if (fStream == Stream::off) return kIOReturnUnsupported;
    ops->context = this;
    ops->offer = [](void *c) { return static_cast<PianoDp *>(c)->fSound.offer(); };
    ops->claim = [](void *c, uint64_t generation) { return static_cast<PianoDp *>(c)->fSound.claim(generation); };
    ops->run = [](void *c, uint64_t generation, bool on) {
      const DpSoundRun r = static_cast<PianoDp *>(c)->fSound.run(generation, on);
      if (r == DpSoundPending) thread_wakeup((event_t)c);
      return r;
    };
    ops->release = [](void *c, uint64_t generation) { static_cast<PianoDp *>(c)->fSound.release(generation); };
    fSound.attach(*client);
    return kIOReturnSuccess;
  }
  if (!name || !name->isEqualTo(kSubmitFunction))
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
  auto *r = static_cast<Request *>(p1);
  if (!r || !valid(*r) || (r->action != pianodpd::Action::setMode && r->action != pianodpd::Action::power))
    return kIOReturnBadArgument;
  if (fStream != Stream::desktop) return kIOReturnUnsupported;
  if (r->action == pianodpd::Action::power) {
    __atomic_store_n(&fDisplayOn, r->on, __ATOMIC_RELEASE);
    thread_wakeup((event_t)this);
    r->result = Result::ok;
    return kIOReturnSuccess;
  }
  // Waits for the worker's pass or its look at the monitor: macOS takes any error as a mode the display refuses, and blanks it. The worker
  // never waits for the display's work loop, which stands here.
  IOLockLock(fStreamLock);
  r->result = Result::offline;
  const auto *target = r->timingId == fCurrentTimingId ? nullptr : fHeadModes.find(r->timingId);
  const IOReturn status = switchStreamMode(*r);
  if (target) {
    const char *const result = status == kIOReturnSuccess ? "taken"
      : fSession.generation() && !fStreamOnline ? "failed: the display engine still holds the old picture"
      : status == kIOReturnBusy ? "failed: the sound or the display engine was busy"
      : status == kIOReturnOffline ? "failed: the link went down" : "failed: the new mode did not start";
    const auto &timing = target->timing;
    way([&timing, result](DpWay &w, uint32_t, uint64_t ms) {
      w.chose(timing.horizontal.active, timing.vertical.active, (timing.refresh16_16 + 32768) >> 16, result, ms);
    });
  }
  IOLockUnlock(fStreamLock);
  return status;
}

void PianoDp::connectStream()
{
  using namespace pianodpd;
  using namespace pianodpu::dp;
  fNextConnect = 0;
  if (!fTicket.current()) return;
  // Only this worker changes fModes/fLink. While offline, submissions
  // cannot enter the backend. Drop the stream lock for the bounded search
  // and check cancellation between modes and before publishing anything.
  if (fStreamOnline || fSession.generation()) return;
  IOLockUnlock(fStreamLock);
  for (size_t i = 0; i < fModes.count && fTicket.current(); ++i) {
    pianodpu::external::DscConfig dsc{};
    if (fModes.modes[i].dsc) {
      const auto &m = fModes.modes[i];
      dsc = sm8750dp::dpDscConfig(m.horizontal.active, m.vertical.active, m.pixelHz / 1000, fDscSink);
    }
    if (!fPlans[i].matches(fLink, fModes.modes[i]) || fPlans[i].dsc != dsc) fPlans[i] = planStream(fLink, fModes.modes[i], dsc);
  }
  IOLockLock(fStreamLock);
  if (!fTicket.current()) return;
  if (!fDpu) {
    auto *dict = IOService::serviceMatching(kPianoDpuServiceClass);
    if (dict) {
      fDpu = IOService::copyMatchingService(dict);
      dict->release();
    }
  }
  Result reason = Result::busy;
  if (fDpu) {
    reason = Result::mode;
    size_t untriedFrom = 0;
    const char *untriedWhy = nullptr;
    // The supported modes, in fModes' order (the EDID's preferred timing first, then descending pixel clock). The true native
    // size comes from the EDID, not from whichever mode is driven now.
    fHeadModes = {fPublishedModes, 0, 0, fModes.nativeWidth, fModes.nativeHeight};
    for (size_t m = 0; m < fModes.count && fHeadModes.count < pianodp::kMaxExternalTimingModes; ++m) {
      const auto &timing = fModes.modes[m];
      if (!fPlans[m]) continue;
      fPublishedModes[fHeadModes.count++] = {timing, fModes.timingId(m)};
    }
    if (fHeadModes.nativeWidth && fHeadModes.nativeHeight) {
      for (uint32_t k = 0; k < fHeadModes.count; ++k) {
        const auto &timing = fPublishedModes[k].timing;
        if (timing.horizontal.active == fHeadModes.nativeWidth && timing.vertical.active == fHeadModes.nativeHeight) {
          fHeadModes.nativeIndex = k;
          break;
        }
      }
    }
    // The mode the client chose first, when the link still carries it; else the discovery's default.
    size_t chosen = 0;
    bool matched = false;
    for (size_t m = 0; m < fModes.count; ++m)
      if (fChosenTimingId && fModes.timingId(m) == fChosenTimingId) {
        chosen = m;
        matched = true;
      }
    if (!matched)
      for (size_t m = 0; m < fModes.count; ++m)
        if (fPreferredTimingId && fModes.timingId(m) == fPreferredTimingId) {
          chosen = m;
          break;
        }
    const auto at = [chosen](size_t n) { return n == 0 ? chosen : n <= chosen ? n - 1 : n; };
    size_t i = 0;
    for (; i < fModes.count; ++i) {
      if (!fTicket.current() || !fAux->trained()) {
        untriedFrom = i;
        untriedWhy = "route ticket no longer current";
        break;
      }
      const size_t modeIndex = at(i);
      const auto &timing = fModes.modes[modeIndex];
      Request request;
      const Connection connection{fSink, timing, fLink, fModes.timingId(modeIndex), fHeadModes, fPlans[modeIndex].dsc};
      reason = connectMode(connection, request);
      if (reason != Result::busy) ++fConnectTries;
      if (reason != Result::ok && reason != Result::busy)
        note("D5: %ux%u@%u refused: %s", timing.horizontal.active, timing.vertical.active,
             (timing.refresh16_16 + 32768) >> 16, scanoutResultName(reason));
      if (reason == Result::ok) {
        for (size_t j = i + 1; j < fModes.count; ++j) {
          const auto &later = fModes.modes[at(j)];
          note("D5 obs route %u gen %llu: %ux%u@%u not tried: an earlier candidate (%ux%u) was accepted", fTicket.generation,
               (unsigned long long)fSession.generation(), later.horizontal.active, later.vertical.active,
               (later.refresh16_16 + 32768) >> 16, timing.horizontal.active, timing.vertical.active);
        }
        return;
      }
      if (reason == Result::held) {
        untriedFrom = i + 1;
        untriedWhy = "loop stopped on held";
        break;
      }
      // A failure after the acquire (the provider or the stream) may still leave a narrower mode: the next one is tried, a bounded
      // number of times per trained link. A busy or a stale answer ends the pass.
      if (reason == Result::busy) {
        untriedFrom = i + 1;
        untriedWhy = "loop stopped on busy";
        break;
      }
      if (reason == Result::stale) {
        untriedFrom = i + 1;
        untriedWhy = "loop stopped on stale";
        break;
      }
      if (reason == Result::backend && fConnectTries >= kConnectTries) {
        untriedFrom = i + 1;
        untriedWhy = "loop stopped after kConnectTries backend attempts";
        break;
      }
    }
    if (untriedWhy) {
      for (size_t j = untriedFrom; j < fModes.count; ++j) {
        const auto &later = fModes.modes[at(j)];
        note("D5 obs route %u gen %llu: %ux%u@%u not tried: %s", fTicket.generation,
             (unsigned long long)fSession.generation(), later.horizontal.active, later.vertical.active,
             (later.refresh16_16 + 32768) >> 16, untriedWhy);
      }
    }
  }
  if (!fTicket.current()) return;
  const char *const refused = fModes.count ? scanoutResultName(reason) : "no mode that the link carries";
  way([refused](DpWay &w, uint32_t turn, uint64_t ms) { w.refused(turn, refused, ms); });
  if (reason == Result::busy) {
    // The DPU still builds its translation at boot, or the last head's clocks have not come down.
    fNextConnect = nowMs() + kConnectRetryMs;
  } else {
    note("DP stream refused: %s (%u mode(s) admitted, %u connect attempt(s))", scanoutResultName(reason), unsigned(fModes.count),
         fConnectTries);
  }
}

pianodpd::Result PianoDp::connectMode(const pianodpu::dp::Connection &connection, pianodpd::Request &request)
{
  using namespace pianodpd;
  using namespace pianodpu::dp;
  fSelected = {};
  for (size_t i = 0; i < fModes.count; ++i)
    if (connection.mode == fModes.modes[i]) { fSelected = fPlans[i]; break; }
  if (!fSelected) return Result::mode;
  const Source source{
    this,
    [](void *p, uint64_t gen) { return static_cast<PianoDp *>(p)->fSession.current(gen); },
    [](void *p) {
      auto *dp = static_cast<PianoDp *>(p);
      return dp->fTicket.current() && dpBoard().startStream(dp->fSelected);
    },
    [](void *p) {
      auto *dp = static_cast<PianoDp *>(p);
      return dp->fAux->sendVideo(dp->fSelected.dsc.slices != 0);
    },
    [](void *p) { return static_cast<PianoDp *>(p)->fAux->quiesceVideo(); },
    [](void *) { return dpBoard().stopStream(); },
  };
  fSession.begin(fTicket);
  note("D5 obs route %u gen %llu requested sync 1 misc 21 pixel %u kHz M/N %u/%u TU %x/%08x/%08x",
       fTicket.generation, (unsigned long long)fSession.generation(), connection.mode.pixelHz / 1000,
       fSelected.mn.m, fSelected.mn.n, fSelected.tu.tu, fSelected.tu.validBoundary, fSelected.tu.validBoundary2);
  request = {.action = pianodpd::Action::connect, .generation = fSession.generation()};
  const IOReturn status = scanout(request, &connection, &source);
  const Result result = status == kIOReturnBusy ? Result::busy :
                        status == kIOReturnSuccess ? request.result : Result::backend;
  if (result == Result::ok) {
    streamConnected(connection);
  } else {
    fSession.revoke();
    if (result != Result::held) fSession.drained();
  }
  return result;
}

void PianoDp::streamConnected(const pianodpu::dp::Connection &connection)
{
  const auto &timing = connection.mode;
  fCurrentTimingId = connection.timingId;
  fStreamOnline = fAnnounced = true;
  fLastFrameMs = nowMs();
  fFrameReportDue = fLastFrameMs + 1000;
  fFrame = 0;
  way([&timing](DpWay &w, uint32_t turn, uint64_t ms) {
    w.running(turn, timing.horizontal.active, timing.vertical.active, (timing.refresh16_16 + 32768) >> 16, ms);
  });
  setProperty("piano-dp-stream-generation", fSession.generation(), 64);
  note("D5: generation %llu, INTF_0 started %ux%u at %u kHz", fSession.generation(), timing.horizontal.active, timing.vertical.active, timing.pixelHz / 1000);
  // Lane 2 observation, once per stream generation: the source configuration written, the send-video state, the staged
  // INTF_0 words and the frame counter at enable. Read only; a failed read is logged and does not change the outcome.
  fAux->setSessionGeneration(fSession.generation());
  fStreamEnableMs = nowMs();
  const DpObsContext ctx{fTicket.generation, fSession.generation()};
  DpObsLine line;
  DpStreamSourceObs sourceObs;
  dpBoard().readStreamSource(sourceObs);
  line.clear();
  formatSourcePixelLine(line, ctx, sourceObs);
  note("%s", line.text);
  line.clear();
  formatSourceLinkLine(line, ctx, sourceObs);
  note("%s", line.text);
  line.clear();
  formatSourceMsaLine(line, ctx, sourceObs);
  note("%s", line.text);
  line.clear();
  formatSourceTuLine(line, ctx, sourceObs);
  note("%s", line.text);
  line.clear();
  formatVideoStateLine(line, ctx, fAux->videoState());
  note("%s", line.text);
  DpIntfWordsRequest intfReq;
  intfReq.generation = fSession.generation();
  const IOReturn observeStatus =
    fDpu ? fDpu->callPlatformFunction(pianodpd::kIntfWordsFunction, false, &intfReq, nullptr, nullptr, nullptr)
         : kIOReturnNotReady;
  if (observeStatus == kIOReturnSuccess) {
    line.clear();
    formatIntfTimingLine(line, ctx, intfReq.words);
    note("%s", line.text);
    line.clear();
    formatIntfConfigLine(line, ctx, intfReq.words);
    note("%s", line.text);
    fFrameAtEnable = intfReq.words.frameAtEnable;
    fFrameAtEnableValid = fFrameAtEnable != UINT32_MAX;
  } else {
    fFrameAtEnable = 0;
    fFrameAtEnableValid = false;
    note("D5 obs route %u gen %llu: INTF_0 read after connect failed (%d)", fTicket.generation,
         (unsigned long long)fSession.generation(), int(observeStatus));
  }
  fObserveDue = fStreamEnableMs + 1000;
  fObserveGeneration = fSession.generation();
  fObservePending = true;
  fSoundLink.link = fLink;
  fSound.announce(fSession.generation(), fSoundUsable, fSink);
}

IOReturn PianoDp::switchStreamMode(pianodpd::Request &selection)
{
  using namespace pianodpd;
  using pianodpu::dp::Connection;
  selection.head = {};
  if (!fStreamOnline || !fSession.current(selection.generation) || !fAux->trained())
    return kIOReturnOffline;
  const auto *target = fHeadModes.find(selection.timingId);
  const auto *previous = fHeadModes.find(fCurrentTimingId);
  if (!target || !previous) return kIOReturnBadArgument;
  if (target == previous) {
    Request query;
    const IOReturn status = scanout(query);
    selection.head = query.head;
    return status == kIOReturnSuccess && !query.head.generation ? kIOReturnOffline : status;
  }

  const auto configFor = [this](const DpExternalTiming &t) {
    if (!t.dsc) return pianodpu::external::DscConfig{};
    return sm8750dp::dpDscConfig(t.horizontal.active, t.vertical.active, t.pixelHz / 1000, fDscSink);
  };
  const pianodpu::external::DscConfig targetCfg = configFor(target->timing);
  if (target->timing.dsc && !targetCfg.slices) return kIOReturnBadArgument;
  const pianodpu::external::DscConfig prevCfg = configFor(previous->timing);
  const bool prevDsc = previous->timing.dsc;
  // Keep the trained link and its ticket. The source idles, the DPU stops and
  // the pixel clock goes; the connect then starts the new timing on black
  // behind a new stream generation.
  if (!drainStream(true)) return fStreamOnline ? kIOReturnBusy : kIOReturnIOError;
  if (!fTicket.current()) return kIOReturnOffline;
  const auto replan = [this, &configFor] {
    for (size_t i = 0; i < fModes.count; ++i) fPlans[i] = planStream(fLink, fModes.modes[i], configFor(fModes.modes[i]));
  };
  // The offered list is what the best link carries: a compressed mode, or one faster than the current link, trains again.
  const bool needRetrain = target->timing.dsc || prevDsc || !dpCarries(fLink, target->timing.pixelHz / 1000, false);
  if (needRetrain) {
    DpLink next{};
    if (!fAux->retrainFor(target->timing, targetCfg, next)) {
      DpLink back{};
      if (fAux->retrainFor(previous->timing, prevCfg, back)) {
        fLink = back;
        replan();
      }
      Request retry;
      if (connectMode({fSink, previous->timing, fLink, previous->id, fHeadModes, prevCfg}, retry) == Result::ok)
        selection.head = retry.head;
      else if (!fSession.generation() && fTicket.current()) {
        fConnectTries = 0;
        fNextConnect = nowMs() + kConnectRetryMs;
      }
      return kIOReturnAborted;
    }
    fLink = next;
    replan();
  } else {
    for (size_t i = 0; i < fModes.count; ++i)
      if (fModes.timingId(i) == target->id) fPlans[i] = planStream(fLink, target->timing, targetCfg);
  }
  Request attempt;
  const Result result = connectMode({fSink, target->timing, fLink, target->id, fHeadModes, targetCfg}, attempt);
  if (result == Result::ok) {
    fChosenTimingId = target->id;
    selection.head = attempt.head;
    return kIOReturnSuccess;
  }
  // A held DPU lease is still owned by the retirement path. Only reconnect
  // if the failed attempt completely released its resources.
  if (!fSession.generation() && fTicket.current()) {
    if (connectMode({fSink, previous->timing, fLink, previous->id, fHeadModes, prevCfg}, attempt) == Result::ok)
      selection.head = attempt.head;
    else if (!fSession.generation() && fTicket.current()) {
      fConnectTries = 0;
      fNextConnect = nowMs() + kConnectRetryMs;
    }
  }
  return result == Result::busy ? kIOReturnBusy : kIOReturnAborted;
}

bool PianoDp::drainStream(bool switchingMode)
{
  using namespace pianodpd;
  Request request{.action = pianodpd::Action::disconnect, .generation = fSession.generation()};
  // A contended mode change can leave the current head live. A route close
  // revokes it before attempting retirement, including on a contended DPU.
  // The display's sound ends first either way: the DSP feeds the link, and
  // the stream and its clocks stay until its graph is confirmed closed.
  IOReturn status = kIOReturnSuccess;
  if (switchingMode) {
    if (fSound.drain(fSoundLink, 500, true)) status = scanout(request);
    else status = kIOReturnBusy;
    if (status == kIOReturnBusy) {
      fSound.resume();
      return false;
    }
  }
  fNextConnect = 0;
  fStreamOnline = false;
  fObservePending = false;
  fObserveGeneration = 0;
  fSession.revoke();
  if (!switchingMode && !fSound.drain(fSoundLink, 500, sinkHere())) return false;
  if (!request.generation) return true;
  if (!switchingMode) status = scanout(request);
  if (status != kIOReturnSuccess || request.result != Result::ok) return false;
  setProperty("piano-dp-stream-generation", 0ULL, 64);
  removeProperty("piano-dp-stream-frame");
  note("DP stream: generation %llu retired before %s", fSession.generation(),
       switchingMode ? "mode change" : "link release");
  fSound.retire();
  fSession.drained();
  return true;
}

// Whether the port still has the sink of the route that ran, as its owner knows it: the system's sleep does not change that.
bool PianoDp::sinkHere()
{
  return samePlug(fSeenPort, fRoutePort);
}

// The display stays announced while its link may come back: it sleeps, the system does, or the link trains again. A port that lost
// the sink, or a link that did not come up, takes it away. The caller holds the stream lock.
void PianoDp::withdrawDisplay()
{
  using namespace pianodpd;
  if (!fAnnounced || fStreamOnline || !fSeenPort.awake) return;
  // The route comes and goes in the port's passes: one that is due, or follows a pass cut short, still has its say.
  const bool passOwed = fLinkOver || fRestoreDue || piano_port_stale() || policyKey(liveLevel()) != fAppliedKey;
  if (sinkHere() && (!displayOn() || fNextConnect || fRouteRetryDue || passOwed)) return;
  Request request{.action = pianodpd::Action::withdraw};
  if (scanout(request) != kIOReturnSuccess || request.result != Result::ok) return;   // the stream is still going down: the next pass
  fAnnounced = false;
  fChosenTimingId = 0;
  fSound.gone();
}

// False: the link is of no use any more, and the route is to be closed.
bool PianoDp::serviceStream()
{
  using namespace pianodpd;
  if (fNextConnect && nowMs() >= fNextConnect) connectStream();
  if (!fSession.generation()) return true;
  if (fStreamOnline) {
    fSound.service(fSoundLink);
    Request request;
    const IOReturn status = scanout(request);
    if (status == kIOReturnBusy) return true;
    if (status == kIOReturnSuccess && request.head.generation == fSession.generation() && !request.head.dark) {
      const uint64_t frameSampleMs = nowMs();
      if (request.head.frame != fFrame) {
        if (!fFrame) way([](DpWay &w, uint32_t turn, uint64_t ms) { w.frame(turn, ms); });
        fFrame = request.head.frame;
        fLastFrameMs = frameSampleMs;
        if (fLastFrameMs >= fFrameReportDue) {
          setProperty("piano-dp-stream-frame", fFrame, 32);
          fFrameReportDue = fLastFrameMs + 1000;
        }
      }
      if (fObservePending && fObserveGeneration == fSession.generation() && frameSampleMs >= fObserveDue) {
        // Lane 2 +1 s reading, once per stream generation (read only; a failed AUX read is logged).
        fObservePending = false;
        const DpObsContext ctx{fTicket.generation, fSession.generation()};
        DpObsLine line;
        formatOneSecondFrameLine(line, ctx, frameSampleMs - fStreamEnableMs, fFrameAtEnableValid, fFrameAtEnable, request.head.frame);
        note("%s", line.text);
        DpSinkStatusObs sink;
        fAux->readSinkStatus(sink);
        line.clear();
        formatSinkStatusLine(line, ctx, "+1s after stream start", sink, fAux->sinkRevision());
        note("%s", line.text);
      }
      // The AUX observation can block. Judge the frame at the time it was sampled.
      if (frameSampleMs - fLastFrameMs < 250) return true;
    }
    way([](DpWay &w, uint32_t turn, uint64_t ms) { w.ended(turn, "the display engine stopped: no frame for 250 ms, or dark", ms); });
  }
  return false;
}

// Gives the port owner's PHY back, or leaves a try for a later pass (the DPU can still hold the stream).
bool PianoDp::closeRoute(DpAuxEngine &aux)
{
  if (!aux.active() && !aux.restorePending()) {
    aux.forget();
    return true;
  }
  const bool pending = aux.restorePending();
  if (aux.close()) {
    aux.forget();
    if (pending) note("D3: shared route restored on retry%s", fRestoreLogged ? " (the display's PHY is off again)" : "");
    fRestoreDue = 0;
    fRestoreRetries = 0;
    fRestoreLogged = nullptr;
    return true;
  }
  if (!pending) fRestoreRetries = kRestoreRetries;
  else if (fRestoreRetries) --fRestoreRetries;
  if (!fRestoreRetries && aux.restoreFailure() != fRestoreLogged) {
    // Once per new checkpoint: the retry runs every second while the restore stays unverified.
    fRestoreLogged = aux.restoreFailure();
    note("D3: shared route restore still pending at: %s; retried every second", fRestoreLogged ? fRestoreLogged : "unknown");
  }
  fRestoreDue = nowMs() + (fRestoreRetries ? kRestoreRetryMs : 1000);
  return false;
}

void PianoDp::trainLink(const PortEvent &e, DpAuxEngine &aux, const DpTrainingTicket &ticket)
{
  // A mode the client chose survives its sleep and a retrain on the same display; discovery trains for it.
  bool preferred = false;
  if (fChosenTimingId)
    for (size_t m = 0; m < fModes.count && !preferred; ++m)
      if (fModes.timingId(m) == fChosenTimingId) {
        aux.preferTiming(fModes.modes[m]);
        preferred = true;
      }
  if (!preferred) aux.preferTiming({}, false);
  const auto status = aux.trainingEvent(gArgs.train, e, ticket, fDiscovery, nowMs());
  const auto &result = fDiscovery;
  way([&](DpWay &w, uint32_t turn, uint64_t ms) { w.discovered(turn, status, result, aux.routeFailure(), ms); });
  char caps[48] = "";
  if (result.capsRetries)
    snprintf(caps, sizeof caps, "; receiver caps after %u retr%s", unsigned(result.capsRetries), result.capsRetries == 1 ? "y" : "ies");
  if (status == DpDiscoveryStatus::Trained) {
    if (result.modes.count) fModes = result.modes;
    else buildDpExternalModes(result.edid, result.training.link, DpPixelFormat::Rgb8, fModes);
    fDscSink = result.dscSink;
    const size_t defaultMode = result.modes.count && result.chosenMode < fModes.count ? result.chosenMode : 0;
    fPreferredTimingId = fModes.timingId(defaultMode);
    note("D3: CR/EQ and alignment, %u lanes at %u kHz after %u attempts; DPCD %#x, EDID %u blocks, %u RGB8 timings, audio %s%s",
         result.training.link.lanes, result.training.link.rateKhz, result.training.attempts, result.caps.revision,
         1u + result.edid.extensionCount, unsigned(fModes.count),
         dpSoundUsable(result.edidRaw, 1u + result.edid.extensionCount) ? "yes" : "no", caps);
    if (fStream != pianodpd::Stream::off && fModes.count && fAppliedLevel >= 3) {
      fTicket = ticket.route();
      fLink = result.training.link;
      const auto sink = displaySink(result.edid);
      if (sink != fSink) fChosenTimingId = 0;
      fSink = sink;
      fSoundUsable = dpSoundUsable(result.edidRaw, 1u + result.edid.extensionCount);
      fConnectTries = 0;
      connectStream();
    } else {
      const char *const why = fStream == pianodpd::Stream::off ? "the boot arguments have no stream (piano-dp-stream)" :
                              fAppliedLevel < 3 ? "machdep.piano_usbc.dp allows no stream" : "no mode that the link carries";
      way([why](DpWay &w, uint32_t turn, uint64_t ms) { w.refused(turn, why, ms); });
    }
  } else if (status == DpDiscoveryStatus::Probed) {
    note("D3: probed at machdep.piano_usbc.dp=1: DPCD %#x, EDID %u blocks (no link training); route restored%s%s", result.caps.revision,
         1u + result.edid.extensionCount, result.restorePending ? " pending" : "", caps);
  } else if (status == DpDiscoveryStatus::Disconnected) {
    note("D3: mainlink and AUX stopped, shared route restored");
  } else if (status != DpDiscoveryStatus::Ignored) {
    const char *refused = status == DpDiscoveryStatus::RouteError ? aux.routeFailure() : nullptr;
    const char *held = result.restorePending ? aux.restoreFailure() : nullptr;
    note("D3: discovery %u (EDID read %u, parse %u, training %u, AUX %u, caps retries %u)%s%s%s%s%s", unsigned(status),
         unsigned(result.edidRead), unsigned(result.edidParse), unsigned(result.training.status),
         unsigned(result.training.auxStatus), unsigned(result.capsRetries), refused ? "; route refused at: " : "", refused ? refused : "",
         result.restorePending ? ", shared route restore pending" : "", held ? " at: " : "", held ? held : "");
  }
  // The route itself did not come up: once it does, nothing else would say so.
  if (status == DpDiscoveryStatus::RouteError && !aux.restorePending() && ticket.current() && fRouteRetries) {
    --fRouteRetries;
    fRouteRetryDue = nowMs() + kRouteRetryMs;
  }
}

// The route, in a pass of the port's owner: closed when the display is gone, the live switches exclude it or its stream is over; else
// trained, unless it already runs.
void PianoDp::passRoute(DpAuxEngine &aux)
{
  PortEvent event;
  DpTrainingTicket ticket;
  IOSimpleLockLock(fLock);
  const bool have = fConnector.take(event, ticket);
  const PianoPortDisplay port = fPort;
  fTurn = piano_port_stale() ? 0 : fWay.turn();   // stale: what this pass shows may be an older plug
  IOSimpleLockUnlock(fLock);
  const bool awake = port.awake;
  if (!have) return;
  fRoute = activeDpRoute(event) != 0;
  fSeenPort = port;
  if (fRoute && !sinkHere()) __atomic_store_n(&fDisplayOn, true, __ATOMIC_RELEASE);   // a new plug
  if (ticket.generation != fRouteGeneration) {
    fRouteGeneration = ticket.generation;
    fRouteRetries = kRouteRetries;
    fRouteRetryDue = 0;
    fLinkOver = false;
  }
  const uint64_t now = nowMs();
  const unsigned level = liveLevel();
  const uint32_t key = policyKey(level);
  const bool changed = key != fAppliedKey;
  const bool refuse = fRoute && (!level || !pianousbc::lanesAllowed(fLanes, event.pin));
  if (changed) note("D3: live dp level %u -> %u, lanes %d%s%s", fAppliedLevel, level, int(fLanes), level ? "" : ": ", level ? "" : fLevelWhy);
  fAppliedLevel = level;
  fAppliedKey = key;
  aux.setStage(level);
  if (refuse && !fRefused)
    note("D3: pin %c refused by the live policy: %s", pinInfo(event.pin).letter, level ? "machdep.piano_usbc.lanes excludes it" : fLevelWhy);
  fRefused = refuse;
  const char *const kept = !awake ? "the system sleeps" : !refuse ? nullptr : level ? "machdep.piano_usbc.lanes excludes the pin assignment" : fLevelWhy;
  way([kept](DpWay &w, uint32_t turn, uint64_t ms) { w.policy(turn, kept, ms); });

  if (fStreamLock) IOLockLock(fStreamLock);
  const bool over = fLinkOver;
  fLinkOver = false;
  if (changed && !refuse) way([](DpWay &w, uint32_t turn, uint64_t ms) { w.ended(turn, "a live switch changed (machdep.piano_usbc)", ms); });
  if ((changed || refuse || over || aux.restorePending()) && !closeRoute(aux)) {
    // As the port's owner lets the system sleep after this pass, the DPU gets the time it needs to let go.
    for (unsigned i = 0; !awake && i < kRestoreRetries; ++i) {
      IOSleep(kRestoreRetryMs);
      if (closeRoute(aux)) break;
    }
  } else if (!refuse && !over) {
    if (fIrqRetryDue && now >= fIrqRetryDue) event.irq = fRoute;
    if (fRouteRetryDue && now >= fRouteRetryDue) aux.forget();
    fIrqRetryDue = fRouteRetryDue = 0;
    trainLink(event, aux, ticket);
    if (!aux.restorePending() && fRoute && !aux.trained() && piano_port_stale()) (void)closeRoute(aux);   // cut short: the next pass begins anew
    if (aux.restorePending()) {
      fRestoreRetries = kRestoreRetries;
      fRestoreDue = nowMs() + kRestoreRetryMs;
      for (unsigned i = 0; !awake && i < kRestoreRetries; ++i) {
        IOSleep(kRestoreRetryMs);
        if (closeRoute(aux)) break;
      }
    }
  }
  if (fRoute) fRoutePort = port;
  if (fStreamLock) IOLockUnlock(fStreamLock);
}

// Whether the route needs a pass. fIrqRetryDue and the others are kept until one comes.
bool PianoDp::routeDue(const DpAuxEngine &aux)
{
  const uint64_t now = nowMs();
  if (!aux.irqRetryPending()) fIrqRetryDue = 0;
  else if (!fIrqRetryDue) fIrqRetryDue = now + 100;   // unavailable status samples: one more look per interval
  return fLinkOver || (fRestoreDue && now >= fRestoreDue) || (fRouteRetryDue && now >= fRouteRetryDue) ||
         (fIrqRetryDue && now >= fIrqRetryDue) || (fRoute && policyKey(liveLevel()) != fAppliedKey);
}

// What is new on the display's way, a line each (the problem report has these lines).
void PianoDp::wayNews()
{
  for (;;) {
    char line[200];
    bool more = false;
    way([&](DpWay &w, uint32_t, uint64_t) { more = w.news(line, sizeof line); });
    if (!more) return;
    note("display: %s", line);
  }
}

void PianoDp::handle(const PianoPortEvent &raw)
{
  fEvents++;
  if (fEvents <= gArgs.raw) logRaw(raw);
  const PortEvent e = decodePortEvent(raw.data, raw.length);
  if (!e.valid) {
    if (++fInvalid <= 16) note("event #%u: not decoded: %s", raw.sequence, e.why);
    return;
  }
  note("port %u: SVID %#06x %s, mux %u (%s), orientation %s, %s%c, HPD %s, IRQ_HPD %u (vid %#06x, payload svid %#06x, ext %02x)", e.port,
       e.svid, svidName(e.svid), e.mux, muxName(e.mux), orientationName(e.orientation), e.dp ? "pin " : "no pin", e.dp ? pinInfo(e.pin).letter : ' ',
       e.hpd ? "high" : "low", e.irq ? 1u : 0u, e.vid, e.svidPayload, e.ext);
  PortState &s = fPorts[e.port];
  const PortStep r = portStep(s, e);
  const uint32_t ch = r.changes;
  const PinInfo pin = pinInfo(s.pin);
  if (ch & kChAttach) note("port %u: attach (%s, %s)", e.port, muxName(e.mux), orientationName(e.orientation));
  if (ch & kChOrientation)
    note("port %u: orientation %s -> %s", e.port, orientationName(r.before.orientation), orientationName(r.after.orientation));
  if (ch & kChMux) note("port %u: mux %s -> %s", e.port, muxName(r.before.mux), muxName(r.after.mux));
  if (ch & kChDpEnter) note("port %u: DisplayPort alt mode entered: pin %c (%u lanes%s)", e.port, pin.letter, pin.lanes,
                            pin.usb3 ? " + USB 3" : ", USB 2 only");
  if (ch & kChPin) note("port %u: pin assignment %c -> %c (%u lanes%s)", e.port, pinInfo(r.before.pin).letter, pin.letter, pin.lanes,
                        pin.usb3 ? " + USB 3" : ", USB 2 only");
  if (ch & kChUnsupportedPin)
    note("port %u: pin %c is not driven (A and B are legacy: the DIO4485's driver refuses them; none: no pin assignment)", e.port, pin.letter);
  if (ch & kChPinMuxMismatch)
    note("port %u: pin %c (%u lanes) does not match mux %s", e.port, pin.letter, pin.lanes, muxName(e.mux));
  if (ch & (kChDpEnter | kChPin | kChOrientation)) {
    const PlugPlan p = plugPlan(s);
    if (p.drive) {
      char modes[96] = {};
      unsigned at = 0;
      for (unsigned i = 0; i < kStdModeCount && at + 16 < sizeof modes; ++i)
        if ((p.modes >> i) & 1u) at += unsigned(snprintf(modes + at, sizeof modes - at, "%s%s", at ? ", " : "", kStdModes[i].name));
      note("port %u: plan (live dp level %u, boot piano-dp=%u): DIO4485 enable %#04x select %#04x, "
           "QMP %s, DP %u lanes; at HBR2 8 bpc: %s", e.port, fAppliedLevel, gArgs.level, p.dioEnable, p.dioSelect, pianousbhost::qmpModeName(p.qmpMode),
           p.lanes, modes[0] ? modes : "no standard mode");
    }
  }
  if (ch & kChHpdUp) {
    if (fTrainingAvailable && e.port == 0) note("port %u: HPD high: a sink is there (plug %u)", e.port, s.plugs);
    else note("port %u: HPD high: a sink is there (plug %u); discovery disarmed", e.port, s.plugs);
    if (!fResurveyed && gArgs.survey) fResurveyed = fResurvey = true;
  }
  if (ch & kChIrqHpd) note("port %u: IRQ_HPD: the sink asks for attention", e.port);
  if (ch & kChIrqLow) note("port %u: IRQ_HPD with HPD low (not a DP event: ignored)", e.port);
  if (ch & kChHpdDown) note("port %u: HPD low: unplug %u", e.port, s.unplugs);
  if (ch & kChDpExit) note("port %u: DisplayPort alt mode left (%s)", e.port, s.attached ? muxName(s.mux) : "detached");
  if (ch & kChDetach) note("port %u: detach", e.port);
  if (ch & kChRepeat) note("port %u: no change (a repeat)", e.port);
  publishPort(e.port);
}

// The effective live dp level: 0 off (switch, dead-man or structure), 1 AUX+DPCD+EDID, 2 + training, 3 + stream.
unsigned PianoDp::liveLevel()
{
  fLevelWhy = "";
  if (!fTrainingAvailable) {
    fLevelWhy = "boot structure missing (piano-dp=2 piano-dp-train=1 piano-dp-live=1)";
    return 0;
  }
  PianoUsbcPolicy policy{};
  piano_usbc_policy(&policy);
  const int32_t boot = fStream != pianodpd::Stream::off ? 3 : 2;
  int32_t level = pianousbc::policyGet(policy, PIANO_USBC_SW_DP, boot);
  if (level >= 3 && fStream == pianodpd::Stream::off) level = 2;   // the stream needs its boot structure (piano-dp-stream)
  fLanes = pianousbc::policyGet(policy, PIANO_USBC_SW_LANES, 0);
  if (level <= 0) {
    fLevelWhy = policy.expired ? "dead-man timer" : "machdep.piano_usbc.dp=0";
    return 0;
  }
  if (!displayOn()) {
    fLevelWhy = "the display sleeps";
    return 0;
  }
  return unsigned(level);
}

void PianoDp::reportPlan(const DpAuxEngine &aux, unsigned level)
{
  PianoUsbcPlan plan{};
  piano_usbc_plan(&plan);
  const uint32_t state = !fTrainingAvailable ? PIANO_USBC_HOLDER_STRUCTURAL : aux.restorePending() ? PIANO_USBC_HOLDER_HELD :
                         aux.active() ? PIANO_USBC_HOLDER_RUNNING : !level ? (fRoute ? PIANO_USBC_HOLDER_REFUSED : PIANO_USBC_HOLDER_OFF) :
                         fRefused ? PIANO_USBC_HOLDER_REFUSED : PIANO_USBC_HOLDER_WAITING;
  const uint32_t word = state << 8 | level;
  if (word == fReported && plan.epoch == fReportedEpoch) return;
  fReported = word;
  fReportedEpoch = plan.epoch;
  piano_usbc_plan_report(PIANO_USBC_FN_DP, plan.epoch, state, level);
  setProperty("piano-usbc-dp-state", uint64_t(word), 32);
}

void PianoDp::run()
{
  if (gArgs.delay) {
    note("waiting %u s first (piano-dp-delay)", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  DpComboPhy *combo = nullptr;
  if (dpTrainingEnabled(gArgs.level, gArgs.train)) {
    const bool fake = bootArg("piano-dp-fake", 0) || bootArg("piano-dp-fake-boot", 0);
    if (dpLiveProfile(gArgs.level, gArgs.train, bootArg("piano-dp-live", 1), fake))
      combo = &dpBoardCombo();
    fTrainingAvailable = combo != nullptr;
    note("D3: SM8750 combo-PHY provider %s", combo ? "armed, on the port of PianoUsbHost" : "disarmed by the boot profile");
  }
  DpAuxEngine aux(gArgs.level, combo);
  aux.setObserver(observeLine, this, [](void *) { return nowMs(); }, [](void *p, DpStep s) {
    static_cast<PianoDp *>(p)->way([s](DpWay &w, uint32_t turn, uint64_t ms) { w.step(turn, s, ms); });
  });
  if (fStreamLock) {
    fAux = &aux;
    aux.beforeClose([](void *p) { return static_cast<PianoDp *>(p)->drainStream(); }, this);
  }
  static const PianoPortClient client = {&PianoDp::portEvent};
  const int slot = piano_port_events(&client, this);
  if (slot < 0)   // the log of the raw notifications only: the route comes with the passes
    note("port events: %s", slot == -1 ? "all of PianoPower's client slots are taken" : "refused");
  else
    note("port events: registered with PianoPower (slot %d); it has received %u port notifications so far (they come only with "
         "piano-power=2, once its charger link is up and the port owner answered the enable)", slot, piano_port_seen());
  // The passes begin here: the first one comes at once, or when the port's owner starts.
  piano_port_display(&PianoDp::portPass, this);
  bool surveyed = false;
  uint64_t statusDue = nowMs() + 180000;
  for (;;) {
    IOSimpleLockLock(fLock);
    const bool pass = fPassWanted, awake = fPort.awake, onAtStart = displayOn();
    const uint32_t dropped = fDropped;
    IOSimpleLockUnlock(fLock);
    // Read inside a pass of an awake system: the clocks cannot go away under it.
    if (pass && awake && !surveyed) {
      surveyed = true;
      if (gArgs.survey) {
        stage(1, gArgs.hwGatedAhb ? "D1 survey (read only; every block behind its clock gate; an enabled and hardware-gated GCC display AHB "
                                    "counts as on, PianoDpu's piano-dpu-ahb-vote=1 rule)"
                                  : "D1 survey (read only; every block behind its clock gate; strict: CLK_OFF must read clear)");
        runSurvey(true);
      } else {
        stage(1, "no survey (piano-dp-survey=0)");
      }
      stage(2, "D2 port events: waiting for the port's passes (event-driven)");
    }
    if (pass) {
      if (fTrainingAvailable) passRoute(aux);
      fKicked = false;
    }
    if (dropped != fDroppedLogged) {
      note("%u diagnostic port notifications dropped (the ring of %u was full)", dropped - fDroppedLogged, kRing);
      fDroppedLogged = dropped;
    }
    // After the route's work: the log never holds the link back. The one re-read it asks for still belongs to a pass.
    for (unsigned drained = 0; drained < kRing; ++drained) {
      PianoPortEvent e;
      IOSimpleLockLock(fLock);
      const bool have = fCount != 0;
      if (have) {
        e = fRing[fHead];
        fHead = (fHead + 1) % kRing;
        fCount--;
      }
      IOSimpleLockUnlock(fLock);
      if (!have) break;
      handle(e);
    }
    if (pass && awake && fResurvey) {
      fResurvey = false;
      runSurvey(false);
    }
    reportPlan(aux, fAppliedLevel);
    if (fStreamLock) IOLockLock(fStreamLock);
    if (fStreamLock && !aux.restorePending() && !fLinkOver && !serviceStream()) fLinkOver = true;
    if (fStreamLock) withdrawDisplay();
    wayNews();
    const bool streamPolling = fStreamOnline;
    const uint64_t nextConnect = fNextConnect;
    if (fStreamLock) IOLockUnlock(fStreamLock);
    if (pass) {
      IOSimpleLockLock(fLock);
      fPassWanted = false;
      IOSimpleLockUnlock(fLock);
      thread_wakeup((event_t)&fPassWanted);
    }
    if (fTrainingAvailable && !fKicked && routeDue(aux)) {
      fKicked = true;
      piano_port_kick();
    }
    // One status line 3 minutes in when nothing came.
    if (statusDue && nowMs() >= statusDue) {
      statusDue = 0;
      if (!fEvents) {
        PianoAdspHealth h = {};
        piano_adsp_health(&h);
        note("no port notification 3 minutes after the start (PianoPower stage %d, DSP %s, charger_pd %#x, %u seen): plug a DP "
             "monitor or dock (D2), with piano-power=2", h.stage, h.dsp_up ? "up" : "not up", h.charger_pd, piano_port_seen());
      }
    }
    uint64_t wakeDue = statusDue;
    const auto by = [&wakeDue](uint64_t due) {
      if (due && (!wakeDue || due < wakeDue)) wakeDue = due;
    };
    if (!fKicked) {
      by(fRestoreDue);
      by(fRouteRetryDue);
      by(fIrqRetryDue);
      if (fRoute) by(nowMs() + 1000);   // the live switches
    }
    by(nextConnect);
    if (streamPolling) by(nowMs() + 50);
    if (wakeDue) {
      const uint64_t now = nowMs();
      assert_wait_timeout((event_t)this, THREAD_UNINT, uint32_t(wakeDue > now ? wakeDue - now : 1), kMillisecondScale);
    } else {
      assert_wait((event_t)this, THREAD_UNINT);
    }
    IOSimpleLockLock(fLock);
    const bool pending = fCount != 0 || fPassWanted || displayOn() != onAtStart;
    IOSimpleLockUnlock(fLock);
    if (pending) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
}
