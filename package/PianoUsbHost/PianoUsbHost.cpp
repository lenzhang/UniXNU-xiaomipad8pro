// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent AND GPL-2.0-only
// PianoUsbHost: the one owner of piano's USB-C port, and the port's USB host mode (SM8750: the DWC3 at usb@a600000 as an xHCI), native
// at EL1. One thread follows the DSP's port notifications and connector status, sets the DIO4485 (what the SBU pair carries), runs the
// external display's pass (PianoUsbcPort.h), and borrows the controller from PianoDwc3 while the partner is a peripheral, a hub or a
// dock: switched to host mode, our subclass of Apple's AppleUSBXHCI (PianoXhciHost) runs it on PianoUsbHostNub: usb-host0, the core's
// first 32 KiB, interrupt source 0 over SPI 133, with the SMMU stream 0x40 on PianoDwc3's identity map. USB 3 and the display share the
// QMP combo PHY through gpl-2.0-only/ComboPhy.h. docs/drivers/usb-host.md has the design and the tests.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/soc/usb/host/Sm8750UsbHost/Sm8750UsbHost.cpp, BSD-2-Clause-Patent: the port's thread, the session, the hand-off, the nub,
// the two long waits and the sleep acknowledgement, in the revisions package/PianoUsbHost/UPSTREAM lists. Piano's own (GPL-2.0-or-later):
// the DIO4485 on its I2C bus, the eUSB2 repeater's board tuning, the port power holds, the combo PHY's supplies read and not voted,
// the completion line borrowed as a UsbCompletionLine, and the connector status through PianoUsbcContract.h.
#include "../include/PianoHaltTrace.h"
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "gpl-2.0-only/ComboPhy.h"
#include "Dio4485.h"
#include "Eusb2Repeater.h"
#include "HostTrace.h"
#include "NubInterrupt.h"
#include "NubPower.h"
#include "PortNotification.h"
#include "PortPowerHold.h"        // why Apple's ports suspend under their devices here, and the hold against it
#include "PortRole.h"
#include "SpmiObserver.h"
#include "../common/LogLine.h"
#include "../common/UsbCompletionIrq.h"
#include "UsbDomain.h"
#include "UsbHandoff.h"           // PianoDwc3's side of the hand-off
#include "UsbPoll.h"
#include "XhciHost.h"
#include <Mmio.h>
#include <PianoPowerContract.h>
#include <PianoUsbcContract.h>   // PianoPower's connector status
#include <PianoUsbcPort.h>
#include <PianoAdspContract.h>   // and the DSP's port notifications

using namespace pianousbhost;
using pianopower::Window;

extern "C" volatile uint32_t sm8750_gcc_vote_owner;   // PianoA830's: who changes the GCC vote words now

// This kext's one SPMI lock, on the shared words with its tag (PianoSpmi.h).
constinit PianoSpmiLock piano_spmi_kext_lock = piano_spmi_kext_lock_init();

namespace {

// One log line, in pieces where it is longer than the serial console keeps (LogLine.h).
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  pianolog::vlogf("PianoUsbHost: ", fmt, ap);
  va_end(ap);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount;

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
  return va ? rd32(va + uintptr_t(pa & 0xfff)) : 0xffffffffu;
}
// Each store followed by a dsb.
void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) return;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

// ------------------------------------------------------------------------------------- SPMI (the repeater, and the PHY's supplies)
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written.
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }
const pianopower::Io gIo = {nullptr, ioRd, ioWr, ioDelay};

bool spmiByte(int apid, uint8_t reg, uint8_t &value)
{
  return pianopower::spmiRead(gIo, apid, reg, &value, 1) == pianopower::ReadResult::ok;
}

bool spmiMapWindows()
{
  using namespace pianopower;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map");
    return false;
  }
  return true;
}

// The eUSB2 repeater between the high-speed PHY and the connector (Eusb2Repeater.h), written only during a loan.
struct RepeaterSpmi {
  Region channel = {};
  int apid = -1;

  bool open()
  {
    using namespace pianopower;
    if (!spmiMapWindows()) return false;
    const auto arbiter = spmiArbiter(gIo);
    if (!arbiter.v7) return false;
    const auto found = spmiFindApid(gIo, arbiter, uint16_t(pianohw::kRepeaterPpid));
    if (found.apid < 0 || found.owner != 0) return false;
    apid = found.apid;
    return mapRegion(channel, pianohw::kSpmiChnl + uint64_t(pianohw::kSpmiChnlStride) * unsigned(apid), 0x20);
  }
  bool read(uint8_t reg, uint8_t &value) { return spmiByte(apid, reg, value); }
  bool write(uint8_t reg, uint8_t value)
  {
    return pianospmi::write([this](uint32_t off) { return rd32(channel.va + off); },
                            [this](uint32_t off, uint32_t v) { wr32(channel.va + off, v); },
                            [](unsigned us) { IODelay(us); }, reg, &value, 1) == pianospmi::Result::ok;
  }
  void close()
  {
    unmapRegion(channel);
    apid = -1;
  }
};

// The combo PHY's supplies, Linux's vdda-pll and vdda-phy: shared with the M31 and DSI PHYs, whose drivers vote them. Read, not voted: an
// LDO (type 4) that is on, at 0.88 V and at 1.2 V, on either PMIC the board may have them on.
bool phySupplies()
{
  using namespace pianopower;
  if (!spmiMapWindows()) return false;
  const Arbiter arbiter = spmiArbiter(gIo);
  const auto ready = [&arbiter](uint16_t ppid, unsigned low, unsigned high) {
    const auto apid = spmiFindApid(gIo, arbiter, ppid).apid;
    uint8_t type = 0, status = 0, setpoint[7] = {};
    if (!spmiByte(apid, 4, type) || type != 4 || !spmiByte(apid, 8, status) ||
        spmiRead(gIo, apid, 0x40, setpoint, sizeof setpoint) != ReadResult::ok) return false;
    const unsigned mv = setpoint[0] | unsigned(setpoint[1]) << 8;
    return (status & setpoint[6] & 0x80) && mv >= low && mv <= high;
  };
  return arbiter.v7 && (ready(0x3c2, 880, 912) || ready(0x341, 880, 912)) && (ready(0x6c3, 1200, 1256) || ready(0x642, 1200, 1256));
}

// XhciHost.h's Hal, with ComboPhy.h's rails() and Dio4485.h's lock.
struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  // The USB30 GDSC and the four branch clocks of the core and its glue, re-read now (the QSCRATCH store gate, K:7dffd78b342d).
  bool glueClocked()
  {
    using namespace pianohw;
    return gdscOn(load(kGcc + kGccUsb30Gdsc)) && branchOn(load(kGcc + kGccUsb30Master)) && branchOn(load(kGcc + kGccUsb30Sleep)) &&
           branchOn(load(kGcc + kGccCfgNocUsb3Axi)) && branchOn(load(kGcc + kGccAggreUsb3Axi));
  }
  bool rails() { return phySupplies(); }
  // GCC's vote words: one writer at a time across the drivers.
  bool gccLock()
  {
    for (unsigned i = 0; i < 500; ++i) {
      uint32_t none = 0;
      if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &none, 0x55534248u /* USBH */, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
      IODelay(10);
    }
    return false;
  }
  void gccUnlock() { __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE); }
};
KernelHal gHal;
ComboPhy<KernelHal> gPhy(gHal);
dio4485::Switch<KernelHal> gSbu(gHal);

bool hostSwitchLogged(SwitchResult &sw, bool usb3)
{
  sw = hostSwitch(gHal, usb3);
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, PIPE clock from %s; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & pianohw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & pianohw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & pianohw::kQsLane0PwrPresent) != 0),
       utmiAsPipeBits(n.qsGeneral) ? "UTMI" : "the USB 3 PHY", sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  note("host switch: GCTL clock gating %s%s, GUCTL1 %08x (RESUME_OPMODE_HS_HOST %u), GUSB2PHYCFG SUSPHY %u ENBLSLPM %u",
       (n.gctl & kGctlDsblClkGtng) ? "off" : "ON", sw.clockGatingOff ? " (turned off here)" : "", n.guctl1,
       (n.guctl1 & kGuctl1ResumeOpmodeHsHost) != 0, (n.gusb2 & kGusb2PhySusphy) != 0, (n.gusb2 & kGusb2PhyEnblslpm) != 0);
  return sw.ok;
}

// The core back in the device role, for PianoDwc3's takeover.
void deviceRole(const SwitchResult &sw)
{
  const BackResult b = backToDevice(gHal, sw);
  note("back: GCTL %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL1 %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, b.now.gusb2, b.now.gusb3, b.now.guctl1, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (PianoDwc3's takeover programs the rest)" : b.why);
}

}  // namespace

// -------------------------------------------------------------------------------------------------------------- PianoUsbHostNub
// The provider the xHCI driver gets instead of a PCI device, after QcomDwc3's QcomDwc3Nub (BSD-2-Clause-Patent; facts and
// shape, written anew): the core's first 32 KiB as device memory 0, the name usb-host0, a 4-byte bus-number 0, and interrupt
// source 0 in the IOService terms an IOInterruptEventSource uses (type, register, enable, disable). The line is SPI 133, lent by
// PianoDwc3 with the controller (UsbCompletionIrq.h); enable/disable are the distributor's set-enable / clear-enable bits. When the
// line is not to be had, or after a storm (20000 entries in 100 ms: the line off for good), a thread calls the handler while the
// source is enabled, with interrupts off as a primary handler would run, and is parked otherwise. UsbPoll.h sets its cadence: 1 ms
// with a pending interrupt or a connected port, 25 ms after 50 idle polls with an empty port, 4 ms after 250 idle polls with a
// connected one. The source itself (register, unregister, enable, disable, the deliveries in flight) is NubInterrupt.h.
class PianoUsbHostNub : public IOService {
  OSDeclareDefaultStructors(PianoUsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
};
OSDefineMetaClassAndStructors(PianoUsbHostNub, IOService)

namespace {

constexpr const char *kStackGate = "PianoUsbHostStack";   // the IOResources gate of the stack's resource personalities
struct NubIrq {
  pianousbhost::NubSource<IOInterruptAction, OSObject, IOService> src;
  volatile bool polled, pollThread;
  pianousb::UsbCompletionLine *volatile line;   // PianoDwc3's, while its entries come here
  volatile bool stormed;
  pianoirq::StormGuard storm;
  pianoirq::Waiter pollWake;
  volatile uint64_t entries, strays, polls;
  unsigned logged;   // registrations logged (the first few of a boot)
};
NubIrq gNubIrq;
Region gPollXhci;   // the xHCI registers as the poll thread reads them (mapped once, read only)
constexpr unsigned kPollMaxPorts = 16;

struct PollActivity {
  bool anyIrq = true;            // a pending xHCI interrupt, or nothing readable: keep the 1 ms cadence
  bool hasConnectedPort = true;  // a root port with CCS or CSC: empty-port backoff does not apply
};
// What the poll thread's delivery is for: a pending interrupt (USBSTS.EINT, IMAN.IP or ERDP.EHB) and whether any root port
// reports a device or a change. Reads only; an unreadable controller counts as busy so the cadence never slows on a fault.
PollActivity pollActivity()
{
  PollActivity a;
  if (!mapRegion(gPollXhci, kXhci, kXhciBytes)) return a;
  const uintptr_t base = gPollXhci.va;
  const uint32_t capLength = rd32(base + kCapLength) & 0xffu;
  if (capLength < 0x20u || capLength > 0x100u) return a;
  const uintptr_t op = base + capLength;
  a.anyIrq = (rd32(op + kOpUsbSts) & kUsbStsEint) != 0;
  const uint32_t rts = rd32(base + kRtsOff) & ~0x1fu;
  if (rts >= 0x20u && rts <= kXhciBytes - 0x80u) {
    const uintptr_t ir = base + rts + kRtIr0;
    if ((rd32(ir + kIrIman) & kImanIp) != 0 || (rd32(ir + kIrErdp) & kErdpEhb) != 0) a.anyIrq = true;
  } else {
    a.anyIrq = true;
  }
  const unsigned ports = (rd32(base + kHcsParams1) >> 24) & 0xffu;
  if (ports > 0 && ports <= kPollMaxPorts) {
    a.hasConnectedPort = false;
    for (unsigned p = 0; p < ports; ++p)
      if (rd32(op + kOpPortBase + p * kOpPortStride) & (kPortCcs | kPortCsc)) {
        a.hasConnectedPort = true;
        break;
      }
  }
  return a;
}

void nubPrimary();
// The distributor's enable bit as the source stands: read under the line's lock, so that the last of two calls wins with the truth.
void lineSync()
{
  if (pianousb::UsbCompletionLine *line = gNubIrq.line) line->update(nubPrimary, [] { return !gNubIrq.stormed && gNubIrq.src.live(); });
}
// For a handler that is about to come or go.
void lineOff()
{
  if (pianousb::UsbCompletionLine *line = gNubIrq.line) line->update(nubPrimary, [] { return false; });
}
void nubSleep(unsigned ms) { IOSleep(ms); }
// The session closed (enables are refused until appleUp opens the next one), nothing in flight, the line masked and PianoDwc3's
// again. Apple's own unregisterInterrupt never closes it: its work loop registers source 0 again within the same session.
bool nubClose()
{
  NubIrq &q = gNubIrq;
  const bool idle = q.src.close(nubSleep, 1000);
  pianousb::UsbCompletionLine *line = q.line;
  if (!line) return idle;
  const auto now = [] { return nowMs(); };
  const bool back = pianousb::waitForCompletionDrain([line] { return line->drain(nubPrimary); }, now, [] { IOSleep(1); }, 1000);
  q.line = nullptr;
  return idle && back;
}

// Primary interrupt context (ArmCpu's handler, before the EOI): Apple's filter runs here and disables the source until its work
// loop has run (IOFilterInterruptEventSource's disableInterruptOccurred calls disableInterrupt below).
void nubPrimary()
{
  NubIrq &q = gNubIrq;
  pianoirq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    // A line that does not stop: off at the distributor for good (on every entry, in case an enable re-enabled it while the guard
    // tripped), and the poll thread takes the source over.
    const bool first = !q.stormed;
    q.stormed = true;
    lineSync();
    if (first) {
      q.polled = true;
      q.pollWake.kick();
    }
    return;
  }
  if (!q.src.deliver()) {
    pianoirq::bump(q.strays);
    lineSync();
  }
}
void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost-poll");
  NubIrq &q = gNubIrq;
  usbpoll::Window cadence;
  for (;;) {
    const uint32_t seen = q.pollWake.now();
    if (!q.polled || !q.src.live()) {   // parked until an enable (or the storm fallback) kicks it
      q.pollWake.wait(seen);
      continue;
    }
    const PollActivity activity = pollActivity();
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    const bool ran = q.src.deliver();
    ml_set_interrupts_enabled(was);
    if (ran) pianoirq::bump(q.polls);
    IOSleep(cadence.rest(false, false, activity.anyIrq, activity.hasConnectedPort));
  }
}
void startPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  } else {
    note("nub: no poll thread: a polled source would never be delivered");
  }
}
const char *nubPath()
{
  const NubIrq &q = gNubIrq;
  return !q.polled ? "SPI 133" : q.stormed ? "polled (SPI 133 stormed)" : "polled (no SPI 133)";
}

IOService *gDwc3;   // PianoDwc3, once dwc3Find() saw it
// The line's entries come here from now on, masked until enableInterrupt.
bool takeLine()
{
  pianousb::CompletionHandler handler = nubPrimary;
  pianousb::UsbCompletionLine *line = nullptr;
  if (gDwc3) gDwc3->callPlatformFunction(pianousb::kUsbCompletionIrqFunction, false, &handler, &line, nullptr, nullptr);
  gNubIrq.line = line;
  return line != nullptr;
}

}  // namespace

IOReturn PianoUsbHostNub::getInterruptType(int source, int *interruptType)
{
  if (source != 0 || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = kIOInterruptTypeLevel;
  return kIOReturnSuccess;
}

// IOInterruptController's rule: a source starts disabled; enableInterrupt delivers. Called at every IOInterruptEventSource creation
// and every time one is added to a work loop again.
IOReturn PianoUsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source != 0 || !handler) return kIOReturnNoInterrupt;
  if (q.src.registered()) return kIOReturnNoResources;
  if (!q.line) {
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = pianoirq::stormGuard(window, 20000);
    if (!takeLine()) note("nub: SPI %u not to be had: polled (1 ms active, 25 ms empty)", pianoirq::kSpiDwc3);
  }
  lineOff();   // registered disabled: until enableInterrupt
  q.polled = !q.line || q.stormed;
  startPollThread();
  if (!q.src.install(target, handler, refCon, this)) return kIOReturnNoResources;
  if (q.logged < 8) {
    q.logged++;
    note("nub: interrupt 0 registered (%llu, %llu unregistered) by %s: %s", (unsigned long long)q.src.registers,
         (unsigned long long)q.src.unregisters, target ? target->getMetaClass()->getClassName() : "?", nubPath());
  }
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;   // an earlier session's event source, freed late
  lineOff();
  return q.src.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn PianoUsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (!q.src.enable(this)) return q.src.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  if (q.polled) q.pollWake.kick();
  else lineSync();
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (q.src.foreign(this)) return kIOReturnSuccess;
  q.src.disable(this);
  lineSync();
  return kIOReturnSuccess;
}

// The power child that keeps one port of Apple's host stack On (PortPowerHold.h has the whole reasoning): this platform's expert
// registers every power child at the root domain, so an IOUSBHostDevice is not its port's power child, the port idles to Suspended
// right after the reset and the device is enumerated on a link in U3. One of these per AppleUSBHostPort below our controller
// stands in for the missing edge: PMinit, port->addPowerChild, registerPowerDriver, a request for On - the order and the input
// requirement (kIOPMPowerOn) of IOUSBHostDevice's own registration. It owns no hardware: every state change is acknowledged at
// once (the family's forcePower(Off) waits at most 1 s for the port, and the port waits for its children first).
class PianoUsbPortHold : public IOService {
  OSDeclareDefaultStructors(PianoUsbPortHold)

 public:
  IOReturn setPowerState(unsigned long, IOService *) override { return kIOPMAckImplied; }
  IOReturn hold(IOService *port)
  {
    PMinit();
    IOReturn r = port->addPowerChild(this);
    if (r == kIOReturnSuccess) r = registerPowerDriver(this, pianopower::powerStates(), pianopower::kStateCount);
    if (r == kIOReturnSuccess) r = changePowerStateToPriv(pianopower::kOn);
    if (r != kIOReturnSuccess) PMstop();
    return r;
  }
};
OSDefineMetaClassAndStructors(PianoUsbPortHold, IOService)

namespace {

PianoUsbHostNub *gNub;
IOService *gAppleXhci;   // retained once seen
pianoucsi::ConnectorStatus gPortStatus;   // the last fresh connector status the port thread read
bool gNubUsb3;                            // the session is on the QMP USB 3 half

// The holds of the running loan. The publish notification of AppleUSBHostPort (root ports and hub ports are its subclasses; the
// port's own registerService has done its PMinit before IOKit publishes it) adds one per port below our nub, 100 ms or more
// before the port's first reset; a port that went away (a hub unplugged: its PMstop cut the hold loose) is reaped at the next
// publication; the end of the loan drops them all BEFORE the nub is terminated, so that a stopping port lowers as freely as on
// Apple's hardware, where its devices are gone by then.
struct PortHolds {
  IOLock *lock = nullptr;
  IONotifier *notifier = nullptr;
  bool open = false;
  pianousbhost::PortHoldTable<IOService *, PianoUsbPortHold *> table;
} gPortHolds;

void portHoldDrop(IOService *port, PianoUsbPortHold *hold)
{
  hold->PMstop();
  hold->release();
  port->release();
}

// Under the lock.
void portHoldAdd(IOService *port)
{
  auto &t = gPortHolds.table;
  t.release([](IOService *, PianoUsbPortHold *hold) { return hold->getParentEntry(gIOPowerPlane) == nullptr; }, portHoldDrop);
  auto *slot = t.reserve(port);
  if (!slot) {
    if (!t.has(port)) note("port power hold: no room for %s (%u held): this port may suspend under its device", port->getName(), t.held);
    return;
  }
  PianoUsbPortHold *hold = OSTypeAlloc(PianoUsbPortHold);
  if (!hold || !hold->init()) {
    OSSafeReleaseNULL(hold);
    note("port power hold: no hold object for %s", port->getName());
    return;
  }
  hold->setName("usb-port-hold");
  const IOReturn r = hold->hold(port);
  if (r != kIOReturnSuccess) {
    note("port power hold: %s refused its power child (%#x): this port may suspend under its device", port->getName(), r);
    hold->release();
    return;
  }
  port->retain();
  t.commit(slot, port, hold);
  note("port power hold: %s (%s) kept On by a power child, %u held", port->getName(),
       port->getMetaClass()->getClassName(), t.held);
}

bool portPublished(void *, void *, IOService *port, IONotifier *)
{
  IOLockLock(gPortHolds.lock);
  bool ours = false;
  for (IORegistryEntry *e = port; gPortHolds.open && gNub && e && !ours; e = e->getParentEntry(gIOServicePlane)) ours = e == gNub;
  if (ours) portHoldAdd(port);
  IOLockUnlock(gPortHolds.lock);
  return true;
}

// Before the nub is registered (Apple's controller creates its root ports while it starts).
void portHoldBegin()
{
  auto &h = gPortHolds;
  if (!h.lock && !(h.lock = IOLockAlloc())) {
    note("port power hold: no lock: ports are not held");
    return;
  }
  IOLockLock(h.lock);
  h.open = true;
  const bool armed = h.notifier != nullptr;
  IOLockUnlock(h.lock);
  if (armed) return;
  OSDictionary *match = IOService::serviceMatching("AppleUSBHostPort");
  IONotifier *notifier = match ? IOService::addMatchingNotification(gIOPublishNotification, match, portPublished, nullptr, nullptr, 0) : nullptr;
  OSSafeReleaseNULL(match);
  IOLockLock(h.lock);
  h.notifier = notifier;
  IOLockUnlock(h.lock);
  note("port power hold: %s (every AppleUSBHostPort below the nub gets a power child that keeps it On)",
       notifier ? "armed" : "NOT armed: no notification");
}

// Before the nub is terminated, and again when the stack is down (idempotent).
void portHoldEnd()
{
  auto &h = gPortHolds;
  if (!h.lock) return;
  IOLockLock(h.lock);
  h.open = false;
  IONotifier *notifier = h.notifier;
  h.notifier = nullptr;
  IOLockUnlock(h.lock);
  if (notifier) notifier->remove();   // waits for a running handler, which finds the table closed
  IOLockLock(h.lock);
  const unsigned total = h.table.total, refused = h.table.refused;
  const unsigned dropped = h.table.release([](IOService *, PianoUsbPortHold *) { return true; }, portHoldDrop);
  h.table.total = h.table.refused = 0;
  IOLockUnlock(h.lock);
  if (total || refused) note("port power hold: released %u (%u ports held in this session, %u without room)", dropped, total, refused);
}

// The nub, attached to the platform expert as QcomDwc3 does (the provider chain Apple's family sees above a PCI controller ends
// at the platform too). Not registered yet.
PianoUsbHostNub *makeNub()
{
  PianoUsbHostNub *nub = OSTypeAlloc(PianoUsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  const uint8_t builtInByte = 0;
  OSData *builtIn = OSData::withBytes(&builtInByte, sizeof builtInByte);
  bool ok = nub && nub->init() && ranges && zero && builtIn;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    // The port's power budget as Apple's IOUSBHostFamily nub expects it (NubPower.h): an OTG source is capped by the SC8541,
    // a dock supplies the port, SuperSpeed uses the 900 mA tier; U1/U2 initiation off.
    UsbPowerInputs input;
    input.vbusDirection = gPortStatus.connected ? (gPortStatus.provider ? 1 : 0) : -1;
    input.externalPowerPresent = gPortStatus.connected && !gPortStatus.provider;
    input.superSpeedActive = gNubUsb3;
    const NubPowerProfile power = selectNubPowerProfile(input);
    nub->setProperty("built-in", builtIn);
    nub->setProperty("AAPL,current-available", uint64_t(power.currentAvailableMa), 32);
    nub->setProperty("AAPL,current-extra", uint64_t(power.currentExtraMa), 32);
    nub->setProperty("AAPL,max-port-current", uint64_t(power.maxCurrentPerPortMa), 32);
    nub->setProperty("AAPL,current-in-sleep", uint64_t(power.sleepCurrentAvailableMa), 32);
    nub->setProperty("AAPL,current-available-in-sleep", uint64_t(power.sleepCurrentAvailableMa), 32);
    nub->setProperty("AAPL,max-port-current-in-sleep", uint64_t(power.sleepMaxPortCurrentMa), 32);
    nub->setProperty("u1-init-disable", uint64_t(power.disableU1Init), 32);
    nub->setProperty("u2-init-disable", uint64_t(power.disableU2Init), 32);
    note("nub: power src %u avail %u mA extra %u mA max %u mA u1_dis %u u2_dis %u", unsigned(power.source),
         power.currentAvailableMa, power.currentExtraMa, power.maxCurrentPerPortMa, unsigned(power.disableU1Init),
         unsigned(power.disableU2Init));
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(builtIn);
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

// What Apple's stack enumerated: how many IOUSBHostDevice services, the last one's vendor and product (QcomDwc3's hostStats).
unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

// ---- the hand-off's steps and their times (HostTrace.h), for the registry
trace::Trace gTrace;
uint64_t gTraceFastUntil;   // root ports sampled every 20 ms until a device enumerated or this time
void traceStep(trace::Step s) { gTrace.advance(s, nowMs()); }
// The loan just ended: its steps with their times, why it ended and how it came back, in the registry, where a reader finds them after
// the return (the log has lost the loan's first lines by then).
void publishLoan(IOService *self, const char *end, const char *result)
{
  char line[512];
  const size_t n = trace::loanLine(line, sizeof line, gTrace);
  snprintf(line + n, sizeof line - n, "; END %s; RETURN %s", end, result);
  self->setProperty("piano-usbhost-last-loan", line);
}
// What Apple's driver does with the attached device, from our side: the root ports' state and the enumerated devices (reads only).
void traceSample(const Xhci &x)
{
  using namespace trace;
  const uint64_t now = nowMs();
  for (unsigned i = 1; i <= x.maxPorts && i <= 16; ++i) {
    const uint32_t v = gHal.rd(portscAt(x, i));
    if (v & kPortCcs) gTrace.advance((v & kPortPr) ? kPortReset : (v & kPortPed) ? kPortEnabled : kPortConnect, now);
  }
  uint32_t vidPid = 0;
  if ((gTrace.step) >= kPortEnabled && usbDevices(&vidPid)) gTrace.advance(kDevice, now);
}

// The driver on the nub, in the collection and loaded at boot. Whether its class is there: a missing one must not cost the gadget.
constexpr const char *kControllerClass = "PianoXhciHost", *kControllerKext = "com.unixnu.driver.PianoXhciHost";
bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(kControllerKext);
  const OSSymbol *name = OSSymbol::withCString(kControllerClass);
  const bool present = name && OSMetaClass::getMetaClassWithName(name);
  OSSafeReleaseNULL(name);
  if (!present) note("%s: kext load %#x, class NOT registered", kControllerClass, loaded);
  return present;
}

// The controller as Apple's stack runs it, from our side: registers, interrupt counts, the devices it enumerated (reads only).
void appleLine(const Xhci &x, const char *when)
{
  const NubIrq &q = gNubIrq;
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x PORTSC %08x %08x; power state %d; USB devices %u (last %04x:%04x); interrupt %s: %llu "
       "entries %llu strays %llu delivered, %llu registered",
       when, load(opAt(x) + kOpUsbCmd), load(opAt(x) + kOpUsbSts), load(portscAt(x, 1)), x.maxPorts > 1 ? load(portscAt(x, 2)) : 0,
       gAppleXhci ? int(gAppleXhci->getPowerState()) : -1, devices, vidPid >> 16, vidPid & 0xffff,
       q.src.registers ? nubPath() : "not registered", (unsigned long long)q.entries, (unsigned long long)q.strays,
       (unsigned long long)q.src.delivered, (unsigned long long)q.src.registers);
}

// The host stack's resource gate, the nub, and the driver on it.
bool appleUp()
{
  gNubIrq.src.open();
  IOService::publishResource(kStackGate);
  // AppleUSBHostResources and AppleUSBHostResourcesTypeC share one match category on IOResources: one of them starts.
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  if (!resources) {
    note("stack: AppleUSBHostResources not up within 11 s");
    return false;
  }
  OSSafeReleaseNULL(resources);
  gNub = makeNub();
  if (!gNub) {
    note("nub: could not be made or attached");
    return false;
  }
  // sm8750.dtsi snps,usb2-lpm-disable (XHCI_HW_LPM_DISABLE): keep AppleUSBXHCI off USB 2.0 hardware LPM.
  gNub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
  portHoldBegin();
  gNub->registerService();
  for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
    IOSleep(100);
    gAppleXhci = copyClient(gNub);
  }
  const char *client = gAppleXhci ? gAppleXhci->getMetaClass()->getClassName() : "none within 10 s";
  note("nub: client %s", client);
  return !strcmp(client, kControllerClass);
}

PortPins portSwitch();   // with the port, below: the two long waits of a session go on serving the firmware

volatile uint32_t gAppleStarted;
void appleStartThread(void *, wait_result_t)
{
  const bool ok = appleUp();
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}
// appleUp() with the root ports traced meanwhile: Apple's driver resets and enumerates an attached device as soon as it runs. It is
// waited for to its own end (its two waits take 21 s at most): a start left behind would put Apple's driver on a returned controller.
bool appleUpTraced(const Xhci &x)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, nullptr, &t) != KERN_SUCCESS) return false;
  thread_deallocate(t);
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE)) {
    IOSleep(10);
    traceSample(x);
    portSwitch();
  }
  return __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) == 1;
}

// The end of Apple's session: the nub terminated (Apple's family stops its devices and the controller), then halted and reset.
volatile uint32_t gAppleTerminated;
// How long Apple's stack gets to let its devices go; neither the gadget nor a display is served meanwhile. A choice: no stop took it.
constexpr uint32_t kAppleStopMs = 5000;
void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<PianoUsbHostNub *>(arg);
  portHoldEnd();   // a stopping port lowers as freely as with its devices gone
  const bool ok = nub->terminate(kIOServiceSynchronous);
  __atomic_store_n(&gAppleTerminated, ok ? 1u : 2u, __ATOMIC_RELEASE);
  nub->release();
}
// Whether Apple's stack let the last session's nub go; no session starts before it did.
bool appleGone()
{
  if (!gNub) return true;
  if (__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) != 1) return false;
  OSSafeReleaseNULL(gAppleXhci);
  OSSafeReleaseNULL(gNub);
  return true;
}
// Apple's driver is stopped with its interrupt still delivered (a device's slots and endpoints are torn down with commands whose
// completions are events), and the session's delivery is closed after it. The controller is halted and reset whatever Apple's stack
// answers: the port goes back to the device role in any case.
void appleDown(const Xhci &x)
{
  if (gNub) {
    __atomic_store_n(&gAppleTerminated, 0u, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    gNub->retain();
    if (kernel_thread_start(appleTerminate, gNub, &thread) == KERN_SUCCESS) {
      thread_deallocate(thread);
      const uint64_t end = nowMs() + kAppleStopMs;
      while (!__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) && nowMs() < end) {
        IOSleep(10);
        portSwitch();
      }
    } else {
      gNub->release();
    }
    note("usb-a2b Apple's stack %s", appleGone() ? "stopped" : "did NOT stop: the controller is taken from it");
  }
  if (!nubClose()) note("usb-a2b interrupt delivery drain unconfirmed");
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
}

// --------------------------------------------------------------------------------------------------------------- the port
struct Port {
  IOSimpleLock *lock;
  PortPins pins;               // under the lock, as the next three
  uint32_t answer;             // the notification whose switches the firmware waits for; 0: none
  bool asleep, sleepPending;   // sleepPending: the power tree waits for the thread's answer
  volatile bool stale;         // the port changed since the pass began
  pianoirq::Waiter wake;
  void (*display)(void *context, const PianoPortDisplay *port);
  void *displayContext;
};
Port gPort;

void portKick(bool stale)
{
  if (stale) __atomic_store_n(&gPort.stale, true, __ATOMIC_RELEASE);
  gPort.wake.kick();
}

// PianoPower's port notifications (PianoAdspContract.h), on its thread. An interrupt alone moves no switch; anything else is claimed,
// so the firmware gets its answer once the switch stands.
void portEvent(void *, const PianoPortEvent *event)
{
  PortNotification n;
  if (!decodePort(event->data, event->length, n)) return;
  IOSimpleLockLock(gPort.lock);
  const bool changed = gPort.pins.take(n);
  if (changed) {
    gPort.answer = event->sequence;
    piano_port_route_claim(event->sequence);
  }
  IOSimpleLockUnlock(gPort.lock);
  portKick(changed);
}

// The connector status PianoPower commits, as the presence word (UsbcPresence.h): counted here, at the commit, so that an unplug counts
// however long the port's thread is in a session's start or stop.
IOLock *gPresenceLock;
pianousb::UsbcPort *gPresence;   // on IOResources for the rest of the boot
void presenceUpdate()
{
  IOLockLock(gPresenceLock);
  PianoUsbcObservation observed = {};
  piano_usbc_observation(&observed);
  gPresence->publish(presenceNext(gPresence->read(), observed, nowMs()));
  IOLockUnlock(gPresenceLock);
}
void usbcWake()
{
  presenceUpdate();
  portKick(false);
}
bool presencePublish()
{
  const pianousb::UsbcPort empty = {};
  OSData *data = OSData::withBytes(&empty, sizeof empty);
  if (!data) return false;
  gPresence = static_cast<pianousb::UsbcPort *>(const_cast<void *>(data->getBytesNoCopy()));
  IOService::publishResource(pianousb::UsbcPresence::kResource, data);
  data->release();   // IOResources holds it
  return true;
}

// The port's facts, with the SBU switch set to them and the firmware answered: its port state machine stands until then. The boot leaves
// the pair open, which is what a port without a display needs: the first notification sets the switch.
PortPins portSwitch()
{
  using dio4485::Aux;
  static bool routed;   // sbu is what the switch has
  static Aux sbu;
  IOSimpleLockLock(gPort.lock);
  const PortPins pins = gPort.pins;
  const uint32_t answer = gPort.answer;
  gPort.answer = 0;
  IOSimpleLockUnlock(gPort.lock);
  const PianoPortDisplay shown = pins.display(true);
  const Aux aux = !shown.lanes ? Aux::off : shown.orientation ? Aux::reverse : Aux::normal;
  if ((!routed && answer) || aux != sbu) {
    const char *failure = gSbu.route(aux);
    if (failure) note("the SBU switch: %s", failure);
    routed = !failure;
    sbu = aux;
  }
  if (answer) piano_port_route_done(answer, routed);
  return pins;
}

// Sleeps until woken or the deadline (ms since boot; 0: none), and ten minutes at most: nothing is lost by looking again.
void portWait(uint32_t seen, uint64_t deadline)
{
  constexpr uint64_t kMost = 600000;
  const uint64_t now = nowMs();
  gPort.wake.wait(seen, uint32_t(!deadline || deadline > now + kMost ? kMost : deadline > now ? deadline - now : 1));
}

// ---- PianoDwc3 (UsbHandoff.h)
// The ask's answer: PianoDwc3's state (kHoOff when it is not there or the switch is off on its side).
void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("PianoDwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}
uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return pianousb::kHoOff;
  uint32_t state = pianousb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(pianousb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), nullptr);
  return r == kIOReturnSuccess ? state : uint32_t(pianousb::kHoOff);
}

bool sharedDomain()
{
  dwc3Find();
  pianousb::DomainInfo info;
  const bool ok = gDwc3 && gDwc3->callPlatformFunction(pianousb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  if (!ok) note("the SMMU domain of PianoDwc3 is not ready (bank %u ASID %u fault %08x)", info.bank, info.asid, info.fsr);
  return ok;
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  bool usb3 = false;   // on the combo PHY's USB 3 half as well
  Eusb2Repeater repeater;
  RepeaterSpmi repeaterBus;
  SwitchResult sw;
  Xhci x;
  uint64_t start = 0;
  unsigned sessions = 0;
  bool returned = true;   // the last one's controller runs the gadget again
};
LiveHost gLive;

// The eUSB2 repeater as the board's host mode has it (Linux's tuning for piano, and its clock forced), and as found after the session.
// A session without it still enumerates full and high speed devices with a shorter eye: no reason to have none.
void repeaterHost(LiveHost &h, bool host)
{
  const char *failure = nullptr;
  if (!host && !h.repeater.pending()) return h.repeaterBus.close();
  if (!h.repeaterBus.open()) failure = "its bus";
  else if (!host) failure = h.repeater.restore(h.repeaterBus) ? nullptr : "not as found";
  else if (!h.repeater.enter(true, h.repeaterBus)) failure = "its clock";
  else if (!h.repeater.tune(h.repeaterBus)) failure = "its tuning";
  if (failure) note("eUSB2 repeater, %s: %s", host ? "host" : "back", failure);
  h.repeaterBus.close();
}

// The core in the device role on the UTMI clock, and then nothing needs the USB 3 PHY.
void liveBack(LiveHost &h)
{
  if (h.sw.stores) deviceRole(h.sw);
  gPhy.off(kPhyUsb3);
  h.usb3 = false;
  repeaterHost(h, false);
}

// Host mode now: the PHY, the switch, then Apple's xHCI on the nub. Null, or what did not work; the controller is stopped then.
// orientation: the plug's when USB 3 may have two lanes; -1 without. High speed needs no PHY of ours, so it remains when that fails.
const char *liveUp(LiveHost &h, int orientation)
{
  h.sessions++;
  h.usb3 = orientation >= 0 && gPhy.on(kPhyUsb3, false, orientation == 1);
  gNubUsb3 = h.usb3;
  note("host session %u: %s%s", h.sessions, h.usb3 ? orientation ? "USB 3, reverse" : "USB 3, normal" : "high speed: ",
       h.usb3 ? "" : orientation < 0 ? "no lanes for USB 3" : gPhy.failure);
  traceStep(trace::kSwitch);
  repeaterHost(h, true);
  if (!hostSwitchLogged(h.sw, h.usb3)) {
    liveBack(h);
    return "the role switch";
  }
  const char *failure = nullptr;
  h.x = readCaps(gHal);
  if (!h.x.sane) {
    failure = "the capability words are not an xHCI's";
  } else {
    traceStep(trace::kApple);
    if (!appleUpTraced(h.x)) failure = "Apple's driver did not start";
    // Up to 5 s for AppleUSBXHCI to leave its halted state: after a system wake IOPMrootDomain queues the new power child behind
    // the display and Wi-Fi transitions for over 1 s (source: Snapdragon8Elite-Hackintosh USB-001, measured on piano).
    constexpr uint32_t kAppleStartReadyMs = 5000;
    const uint64_t op = opAt(h.x), readyEnd = nowMs() + kAppleStartReadyMs;
    while (!failure && (gHal.rd(op + kOpUsbSts) & kUsbStsHalted) && nowMs() < readyEnd) IOSleep(10);
    bool powered = true;
    for (unsigned i = 1; i <= h.x.maxPorts && !failure; ++i) powered &= !h.x.ppc || (gHal.rd(portscAt(h.x, i)) & kPortPp);
    if (!failure && (gHal.rd(op + kOpUsbSts) & kUsbStsHalted)) failure = "the controller does not run";
    if (!failure && !powered) failure = "a root port has no power";
    appleLine(h.x, failure ? "not ready" : "ready");
    if (failure) appleDown(h.x);
  }
  if (failure) {
    liveBack(h);
    return failure;
  }
  traceStep(trace::kAppleUp);
  gTraceFastUntil = nowMs() + 10000;
  h.active = true;
  h.start = nowMs();
  return nullptr;
}

void liveDown(LiveHost &h)
{
  if (!h.active) return;
  h.active = false;
  traceStep(trace::kReturn);
  note("host session %u ends after %llu s", h.sessions, (unsigned long long)((nowMs() - h.start) / 1000));
  appleLine(h.x, "at the end");
  appleDown(h.x);
  liveBack(h);
}

// The controller given back to PianoDwc3. Whether the gadget runs again.
bool giveBack()
{
  gLive.returned = dwc3Ask(pianousb::kAskReclaim, 5000) == pianousb::kHoDevice;
  if (gLive.returned) gTrace.end();
  return gLive.returned;
}

// The controller borrowed from PianoDwc3 and run as a host.
enum class Start : uint8_t { host, failed, busy };   // failed: not again on this connection; busy: ask again
Start hostStart(IOService *self, int orientation)
{
  using namespace pianousb;
  if (!sharedDomain() || !appleGone()) return Start::busy;   // XNU ends a terminate after 15 s at most
  gTrace.begin(nowMs());
  gTraceFastUntil = 0;
  traceStep(trace::kRelease);
  uint32_t st = dwc3Ask(kAskRelease, 2000);
  // Not done in time: cancelled. A release the USB thread already took is waited out, and a released controller is lent (or reclaimed
  // below when the start fails), never left parked.
  if (st == kHoDevice || st == kHoReleasing) st = dwc3Ask(kAskCancel, 5000);
  if (st == kHoDevice || st == kHoStarting || st == kHoReclaiming) {
    gTrace.end();
    note("no host session yet: %s", handoffStateName(st));
    return Start::busy;
  }
  const bool lent = handoffCoreFree(true, st);
  const char *failure = lent ? nullptr : handoffStateName(st);
  if (!failure) {
    traceStep(trace::kReleased);
    failure = liveUp(gLive, orientation);
  }
  if (!failure) return Start::host;
  const char *role = giveBack() ? "device" : "no role";
  note("host session %u FAILED: %s; %s", gLive.sessions, failure, role);
  publishLoan(self, "failed", role);
  // Never lent: PianoDwc3 itself had failed, which the return has just repaired.
  return !lent && gLive.returned ? Start::busy : Start::failed;
}

bool hostStop(IOService *self, const char *end)
{
  liveDown(gLive);
  const char *role = giveBack() ? "device" : "no role";
  note("host session %u: END %s, %s", gLive.sessions, end, role);
  publishLoan(self, end, role);
  return gLive.returned;
}

// The plug's side for USB 3's two lanes: 0, 1, or -1 when a display has all four or nobody knows. The firmware tells it with an
// alternate mode only; the orientation line says it for any plug.
int usb3Orientation(const PortPins &pins)
{
  const uint8_t lanes = pins.displayLanes();
  if (lanes) return lanes == 4 ? -1 : pins.now.orientation;
  const uint32_t level = load(tlmmIo(kGpioOrientation));
  return level == UINT32_MAX ? -1 : int(level & 1);
}

// What the port's facts say, in the log and the registry when it changed.
void portLine(IOService *self, const pianoucsi::ConnectorStatus *s, const PortPins &pins, bool hosting)
{
  using namespace pianoucsi;
  static char last[240];
  if (!s && last[0]) return;   // the status is being read again after a notification: the next pass has it
  char line[sizeof last], partner[96] = "status not known", display[48] = "";
  if (s && !s->connected) strlcpy(partner, "empty", sizeof partner);
  else if (s)
    snprintf(partner, sizeof partner, "%s%s%s, %s, %s", partnerTypeName(s->partnerType), s->partnerFlags & kPartnerFlagUsb ? " (USB)" : "",
             s->partnerFlags & kPartnerFlagAltMode ? " (alt mode)" : "", s->provider ? "we source" : "we sink", powerModeName(s->powerMode));
  if (pins.now.pin) snprintf(display, sizeof display, ", DisplayPort pin %c%s", '@' + (pins.now.pin & 7), pins.hpd ? ", HPD" : "");
  snprintf(line, sizeof line, "%s; pins: %s%s%s; controller: %s", partner, muxName(pins.now.mux),
           pins.now.orientation == 0 ? ", normal" : pins.now.orientation == 1 ? ", reverse" : "", display,
           !hosting ? "device" : gLive.usb3 ? "USB 3 host" : "high-speed host");
  if (!strcmp(line, last)) return;
  strlcpy(last, line, sizeof last);
  note("port: %s", line);
  self->setProperty("piano-usbhost-port", line);
}

// Runs for the rest of the boot. A pass takes the facts, then sets the switch, then the display, then the USB session, whose start and
// stop take seconds: a display never waits for one that has not begun.
void portThread(IOService *self)
{
  static const PianoPortClient client = {portEvent};
  if (piano_port_events(&client, nullptr) < 0) note("no port notifications: PianoPower has no slot left");
  piano_usbc_watch_host(usbcWake);
  presenceUpdate();
  // Resolved while the gadget still runs: a missing class must never cost it.
  const bool hostable = controllerClassPresent();
  PortSession session;
  for (;;) {
    const uint32_t seen = gPort.wake.now();
    __atomic_store_n(&gPort.stale, false, __ATOMIC_RELEASE);
    IOSimpleLockLock(gPort.lock);
    const bool asleep = gPort.asleep, sleeping = gPort.sleepPending;
    gPort.sleepPending = false;
    IOSimpleLockUnlock(gPort.lock);

    const PortPins pins = portSwitch();
    const PianoPortDisplay shown = pins.display(!asleep);
    // A display on lanes a USB 3 session has, or on the other side of the plug: the session ends first, and begins again without them.
    if (gLive.usb3 && shown.awake && shown.lanes && !gPhy.fits(shown.lanes == 4, shown.orientation == 1)) {
      session.done(PortSession::Step::stop, hostStop(self, "the display's lanes"));
      session.later(nowMs());
    }
    if (const auto display = __atomic_load_n(&gPort.display, __ATOMIC_ACQUIRE)) display(gPort.displayContext, &shown);
    if (sleeping) {
      session.barred = false;   // a start that failed on the way to sleep says nothing about the connection
      self->acknowledgeSetPowerState();
    }

    if (!asleep && !piano_port_stale()) {
      const uint64_t now = nowMs();
      PianoUsbcObservation observed = {};
      piano_usbc_observation(&observed);
      const pianoucsi::ConnectorStatus read = pianoucsi::decodeStatus(observed.status, observed.status_bytes);
      const pianoucsi::ConnectorStatus *status = piano_usbc_observation_fresh(&observed, now) ? &read : nullptr;
      if (status) gPortStatus = read;
      const uint32_t presence = gPresence->read();
      const PortSession::Step step = hostable ? session.step(status, &presence, now) : PortSession::Step::none;
      if (step == PortSession::Step::start) {
        const Start started = hostStart(self, usb3Orientation(pins));
        if (started == Start::busy) session.later(nowMs() + 2000);
        else session.done(step, started == Start::host);
      } else if (step == PortSession::Step::stop) {
        session.done(step, hostStop(self, session.ended ? "unplug" : "role"));
      } else if (session.ended && !gLive.returned) {
        note("the controller asked back again: %s", giveBack() ? "device" : "no role");
      }
      portLine(self, status, pins, session.hosting);
    }

    // The start of an attached device, sampled for the trace.
    while (gLive.active && gPort.wake.now() == seen && nowMs() < gTraceFastUntil && gTrace.step < trace::kDevice) {
      traceSample(gLive.x);
      gPort.wake.wait(seen, 20);
    }
    portWait(seen, asleep ? 0 : session.deadline());
  }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoUsbHost : public IOService {
  OSDeclareDefaultStructors(PianoUsbHost)
  static void thread(void *self, wait_result_t);
  static bool usbPublished(void *self, void *, IOService *usb, IONotifier *);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoUsbHost, IOService)

void piano_port_display(void (*pass)(void *context, const PianoPortDisplay *port), void *context)
{
  gPort.displayContext = context;
  __atomic_store_n(&gPort.display, pass, __ATOMIC_RELEASE);
  portKick(false);
}
void piano_port_kick() { portKick(false); }
bool piano_port_stale() { return __atomic_load_n(&gPort.stale, __ATOMIC_ACQUIRE); }
bool piano_port_phy(bool on, uint8_t lanes, uint8_t orientation)
{
  if (!on) gPhy.off(kPhyDisplay);
  else if (!gPhy.on(kPhyDisplay, lanes == 4, orientation == 1)) note("the display's PHY: %s", gPhy.failure);
  else return true;
  return !on;
}

// An orderly restart or power-off while the port is in host mode: the mark in the reset's trace (PianoHaltTrace.h).
IOReturn hostHalting(void *, void *, UInt32 message, IOService *, void *, vm_size_t)
{
  if (message == kIOMessageSystemWillRestart || message == kIOMessageSystemWillPowerOff) piano_halt_stage(PH_USBHOST);
  return kIOReturnSuccess;
}

IOService *PianoUsbHost::probe(IOService *provider, SInt32 *score)
{
  uint32_t on = pianoboot::kDefaultUsbHostLevel;
  (void)PE_parse_boot_argn("piano-usbhost", &on, sizeof on);
  if (!on || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoUsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  gPort.lock = IOSimpleLockAlloc();
  gPresenceLock = IOLockAlloc();
  if (!gPort.lock || !gPresenceLock || !presencePublish()) return false;
  (void)registerPrioritySleepWakeInterest(hostHalting, this);
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoUsbHost::thread, this, &t) != KERN_SUCCESS) return false;
  thread_deallocate(t);
  pianopower::join(this);
  if (OSDictionary *usb = serviceMatching("PianoDwc3")) {
    addMatchingNotification(gIOPublishNotification, usb, usbPublished, this);
    usb->release();
  }
  registerService();
  return true;
}

// PianoDwc3 gates the PHY's clocks when the system sleeps: a power child has acknowledged its own way down before that.
bool PianoUsbHost::usbPublished(void *self, void *, IOService *usb, IONotifier *)
{
  usb->addPowerChild(static_cast<PianoUsbHost *>(self));
  return true;
}

// The display lets go of the port's PHY before the system sleeps. The thread may be in a session's start or stop.
IOReturn PianoUsbHost::setPowerState(unsigned long state, IOService *)
{
  constexpr IOReturn kWorstUs = 30000000;
  const bool asleep = state == pianopower::kOff;
  IOSimpleLockLock(gPort.lock);
  const bool changed = asleep != gPort.asleep;
  gPort.asleep = asleep;
  if (changed) gPort.sleepPending = asleep;
  IOSimpleLockUnlock(gPort.lock);
  if (changed) portKick(true);
  return changed && asleep ? kWorstUs : pianopower::kAckNow;
}

void PianoUsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost");
  portThread(static_cast<PianoUsbHost *>(self));
}
