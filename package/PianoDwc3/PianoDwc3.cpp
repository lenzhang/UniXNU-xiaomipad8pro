// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDwc3: a USB device-mode debug channel for native macOS on piano (SM8750) over the single USB-C port.
//
// The DWC3 core that the UEFI's debug fastboot used is taken over in device mode (no cold PHY bring-up: the firmware's
// power, clocks and PHY are assumed to still be on, and checked first) and enumerates as a composite device with two CDC-ACM
// functions, which the Mac's own CDC-ACM driver turns into /dev/cu.usbmodem* nodes:
//   port 0: the kernel console (the pstore-console ring of k27 0055/0058, else the message buffer) streamed live, with the
//           whole retained boot log replayed when the Mac opens the port, and a line-based kernel monitor (help, ioreg,
//           reset, ...; peek and panic with piano-usb-shell=1);
//   port 1: a byte pipe to user space, /dev/pianousb (piano-usb-shell=1), for a shell or `log stream` (docs);
//   with piano-usb-hid=1 a third port, input from the Mac into two HID devices; with piano-usb-net=1 a CDC-NCM network function
//   after the ports, whose macOS side is PianoUsbNet.cpp's IOEthernetController (an Ethernet link to the Mac).
// Apple's own device stack (IOUSBDeviceFamily, AppleUSBDeviceNCM) is not used: the macOS 27.0.1 VM kernel collection has no
// XDCI controller class to put under it (docs/drivers/usb-device-debug.md section 3).
//
// Default off. piano-usb=1 only reads (power, clocks, core, PHY, SMMU, repeater state into the console log); 2 takes the
// controller over; 3 also switches on GDSC/branch clocks it finds off. Every step is logged as "PianoDwc3: ...".
// The USB thread sleeps between passes until the core's interrupt (SPI 133) or a producer's kick (UsbIdle.h).
// System sleep (docs/power.md 4, UsbSleep.h): at piano-usb=2 the service is in the power tree. Off is a soft disconnect and
// the USB clocks off; on brings power, clocks, rails, repeater and PHY back and takes the core over again (the Mac enumerates afresh).
// Every QSCRATCH write (the VBUS/session override, the UTMI clock select, a monitor poke into it) goes to the
// glue only while awake with its clocks on, else it is recorded and written after the wake (Ubuntu's K:7dffd78b342d: such a write
// with the glue unclocked never completes and resets the SoC).
// piano-usb-handoff=1 (default): PianoUsbHost may borrow the controller for host mode and give it back (UsbHandoff.h,
// docs/drivers/usb-host.md H3): released between passes on its ask (only while awake), the takeover run again on its reclaim.
// The cold start (UsbCold.h, docs/drivers/usb-device-debug.md section 17; piano-usb-cold=0|1|auto, default auto): before the takeover
// the USB thread reads the inherited state and, when it is not a running device controller (the normal power-on path, no ABL
// fastboot), brings the GDSC, clocks, rails (RPMh, through the kernel), the eUSB2 repeater and the M31 PHY up from
// this driver's own tables; after RUN_STOP a link watch runs the cold start when a computer or a charger is on the port and no host
// resets the device within piano-usb-cold-wait seconds (at most 3 cold starts a boot). piano-usb-cold-sim=MASK first leaves the
// hardware as the normal path may (a test from ABL fastboot); the monitor's `usb cold [sim MASK]` does the same live.
// The role rule (C6, docs/forensics-2026-11-11.md section 7.6): no device register while GCTL reads another role, no xHCI register
// outside the host role. c2 and the takeover's gate leave the core in the device role (the xHCI halted, PRTCAPDIR, then the device
// soft reset; the block reset when that is not shown done); the gadget refuses outside the device role; coreRd/coreWr refuse too.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <PianoGpuBoost.h>   // boost342: each report handed to macOS asks PianoA830 for its input boost (50 ms apart)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>   // gIODTPlane (the /chosen piano-hw-serial read)
#include <IOKit/IOBSD.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/libkern.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <IOKit/IOMessage.h>
#include <sys/fcntl.h>
#include <sys/select.h>
#include <sys/msgbuf.h>
#include <miscfs/devfs/devfs.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <stdarg.h>
#include "PianoUsbHw.h"
#include "PianoPstoreConsole.h"   // package/include: the SoC-fixed pstore-console mailbox (args governance 2026-12-01)
#include "Dwc3Gadget.h"
#include "UsbcPresence.h"     // the USB-C port as UCSI confirms it (PianoUsbHost publishes it): the VBUS/session override follows it
#include "SmmuStream.h"
#include "ByteRing.h"
#include "HidInput.h"
#include "HidDescriptors.h"   // package/PianoKeyboard: the keyboard (+ consumer) and pointer report descriptors, shared
#include "UsbNet.h"           // the network function's macOS side (PianoUsbNet.cpp)
#include "PianoBacklightClient.h"   // package/PianoBacklight: brightness keys to the backlight (piano-backlight-keys=1)
#include "UsbIdle.h"          // the USB thread's waits
#include "UsbSleep.h"         // a system sleep's steps and the QSCRATCH guard
#include "UsbDomain.h"
#include "../PianoUsbHost/SmmuIdentity.h"
#include "DramStage1.h"        // what stream 0x40 may reach: the memory XNU manages
#include "UsbHandoff.h"       // the controller hand-off to PianoUsbHost (piano-usb-handoff=1)
#include "UsbCold.h"          // the cold start (piano-usb-cold)
#include "LogCursor.h"        // the console's reader of the kernel log ring
#include "BtRpmh.h"           // package/PianoBluetooth: one VRM request through the kernel (and PianoKeyboard's CmdDb.h lookup)
#include "ChargerPmic.h"      // package/PianoPower: the PMIC's Type-C block, found read only (only where no other kext reads it)
#include "../common/LogLine.h"
#include "../common/UsbCompletionIrq.h"
#include <PianoPowerContract.h>
#include <PianoPerfInput.h>   // the input boost's event to PianoThermal (2026-11-22)
#include <PianoHidActivity.h>   // the user-activity tickle after a report macOS took: HIDIdleTime, the display's sleep clock (ledger 25)
namespace { pianoperf::InputNotifier gPerfInput; }   // PianoThermal's input boost (PianoPerfInput.h)
#include <PianoHaltTrace.h>
#include <PianoWaits.h>   // k27 0177: piano_print_waits, the kernel side of "waits"
#include <PianoSpmi.h>   // the SPMI lock and the transactions every kext shares
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <PianoBootFlagSdam.h>
#include "../../firmware/bootmenu/guard/CallerPrivilege.h"
#include "../../firmware/bootmenu/guard/PianoMailbox.h"   // the Android/macOS boot flag and the SDAM survey (T-16)
#include <PianoBootGuardSdam.h>  // pre-XNU anti-bootloop guard SDAM 0x7100[0x4A]

using namespace pianousb;

extern "C" {
// Post-mortem breadcrumbs (also in the console log): the last takeover stage reached, negative when it failed there; the last cold
// start step (1..5 = c1..c5, 6 done), negative where its hard part failed.
volatile int32_t piano_dwc3_stage = 0;
volatile int32_t piano_dwc3_cold = 0;
// PianoA830's lock word (Sm8750GpuPower.c: the GCC branch/PLL vote words): PianoA830 links before
// PianoDwc3 (configs/k27-native-kexts.txt) and is a library of PianoDwc3.json, so the KC resolves it to A830's single copy, as for
// PianoTouch, PianoKeyboard, PianoWifi and PianoBluetooth. The protocol is A830's: 0 free, else the holder's tag, compare-exchange.
extern volatile uint32_t sm8750_gcc_vote_owner;
// sys/conf.h's KERNEL_PRIVATE declaration (bsd_stubs.c, exported by the kernel): /dev/pianousb's cdevsw marked kqueue-capable.
int cdevsw_setkqueueok(int, const struct cdevsw *, int);
// The kernel's sysctl by name (bsd/kern/kern_newsysctl.c), as PianoPolicy uses it: k27 0069's machdep.piano_restart_started, by name,
// so this kext still links and runs with a kernel that lacks it.
int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
// k27 0171: the kernel owns the shared wait word. Log publications from the selected ring are coalesced before they kick it.
extern uint32_t piano_usb_wake_generation;
bool piano_usb_log_select(bool live, bool msgbuf);
}

class PianoUsbHID;   // the HID input devices (piano-usb-hid=1), below

SYSCTL_DECL(_machdep);

namespace {

// ---------------------------------------------------------------------------------------------------------------- boot args
struct Args {
  uint32_t level;     // piano-usb
  uint32_t phy;       // piano-usb-phy=1: rerun the M31 eUSB2 PHY init before the core reset
  uint32_t smmu;      // piano-usb-smmu: 2 identity bank, 1 bypass, 0 leave the SMMU alone
  bool cachedDma;     // piano-usb-cached-dma=0 rolls back to the WC view
  uint32_t utmi;      // piano-usb-utmi: 1 (default) the UTMI clock as PIPE clock (high-speed-only operation)
  uint32_t delay;     // piano-usb-delay=<s> before the takeover
  uint32_t shell;     // piano-usb-shell=1, for development: /dev/pianousb on port 1; the monitor reads memory and panics
  uint32_t poke;      // piano-usb-poke=1: the monitor may write physical addresses
  uint32_t replay;    // piano-usb-replay: 1 (default) the first open replays the retained log, a later one resumes where the last
                      // session stopped; 2 every open replays it; 0 every session starts from now
  uint32_t phyread;   // piano-usb-phyread: 1 (default) read the M31 PHY in the probe
  uint32_t spmi;      // piano-usb-spmi: 1 (default) read the repeater over SPMI in the probe
  uint32_t pid;       // piano-usb-pid: USB product ID
  uint32_t trace;     // piano-usb-trace: events logged one by one after each bus reset (default 400, 0 off)
  uint32_t hid;       // piano-usb-hid=1: a keyboard and a pointer for macOS, driven from the Mac over a third port (piano input)
  uint32_t hidHold;   // piano-usb-hid-hold=MS: keys/buttons still down this long after the last command are released (default 3000)
  uint32_t net;       // piano-usb-net=1: a CDC-NCM network function after the ports, an Ethernet interface for macOS (PianoUsbNet)
  uint32_t netTxFlow; // piano-usb-net-txflow=1: stall and retry TX when the frame ring fills (governed default absent 1; =0 the plain TX)
  uint32_t netFifo;   // piano-usb-net-fifo: 1 (default) the TX FIFO plan for the endpoints in use, 0 keep the sizes the reset left
  uint32_t handoff;   // piano-usb-handoff=1: PianoUsbHost may borrow the controller for host mode (UsbHandoff.h; 0 disables)
  cold::Mode cold;    // piano-usb-cold=0|1|auto: the inherited state only, always the cold start, or by the inherited state (default)
  bool coldKnown;     // false: piano-usb-cold had a value other than 0, 1, auto (then auto)
  uint32_t coldSteps; // piano-usb-cold-steps=MASK: the cold start's optional parts (UsbCold.h kStep*, default 0x17)
  uint32_t coldSim;   // piano-usb-cold-sim=MASK: the test hook, before the decision (UsbCold.h kSim*, default 0)
  uint32_t coldWait;  // piano-usb-cold-wait=S: no bus reset this long after RUN_STOP: a cold start (default 15, 0: no link watch)
  uint32_t ucsiDetach; // piano-usb-ucsi-detach: 1 (default) the VBUS/session override follows what UCSI says is on the USB-C port
                      // (UsbcPresence.h; on without PianoUsbHost's word); 0 it is always on
  uint32_t wedgeSim;  // piano-usb-wedge-sim=N: the test hook of the controller recovery: 5 s after wake N the gadget is marked wedged
                      // as a timed-out endpoint command would mark it (USB-WEDGE.md; default 0, never in the daily arguments)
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
  gArgs.level = bootArg("piano-usb", pianoboot::kDefaultUsbLevel);
  gArgs.phy = bootArg("piano-usb-phy", 0);
  gArgs.handoff = bootArg("piano-usb-handoff", 1);
  gArgs.smmu = bootArg("piano-usb-smmu", pianousb::defaultSmmu(gArgs.handoff != 0));
  gArgs.cachedDma = bootArg("piano-usb-cached-dma", gArgs.smmu == 2) != 0;
  gArgs.utmi = bootArg("piano-usb-utmi", 1);
  gArgs.delay = bootArg("piano-usb-delay", 0);
  gArgs.shell = bootArg("piano-usb-shell", 0);
  gArgs.poke = bootArg("piano-usb-poke", 0);
  gArgs.replay = bootArg("piano-usb-replay", 1);
  gArgs.phyread = bootArg("piano-usb-phyread", 1);
  gArgs.spmi = bootArg("piano-usb-spmi", 1);
  gArgs.pid = bootArg("piano-usb-pid", kProduct) & 0xffff;
  gArgs.trace = bootArg("piano-usb-trace", 400);
  gArgs.hid = bootArg("piano-usb-hid", 1);   // governed default: absent = 1, the installed line's HID input; =0 the two-port device
  gArgs.hidHold = bootArg("piano-usb-hid-hold", 3000);
  gArgs.net = bootArg("piano-usb-net", 1);   // governed default: absent = 1, the installed line's network function; =0 the ACM-only device
  gArgs.netTxFlow = bootArg("piano-usb-net-txflow", 1);   // governed default: absent = 1, the daily stall-and-retry TX contract; =0 the plain TX
  gArgs.netFifo = bootArg("piano-usb-net-fifo", 1);
  char text[16] = {};
  const bool given = PE_parse_boot_arg_str("piano-usb-cold", text, sizeof text);
  gArgs.cold = cold::parseMode(text, given, &gArgs.coldKnown);
  gArgs.coldSteps = bootArg("piano-usb-cold-steps", cold::kStepsDefault) & cold::kStepsAll;
  gArgs.coldSim = bootArg("piano-usb-cold-sim", 0) & cold::kSimAll;
  gArgs.coldWait = bootArg("piano-usb-cold-wait", cold::kWatchDefaultS);
  if (gArgs.coldWait > 3600) gArgs.coldWait = 3600;
  gArgs.wedgeSim = bootArg("piano-usb-wedge-sim", 0);
  gArgs.ucsiDetach = bootArg("piano-usb-ucsi-detach", 1) != 0;
}

// -------------------------------------------------------------------------------------------------------------------- MMIO
// Explicit ldr/str: every store comes from a general register, never wzr (Qualcomm's trapped SMMU registers need that).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes, IOOptionBits cache = kIOMapInhibitCache)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  pianolog::vlogf("PianoDwc3: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_dwc3_stage = value;
  note("%s %s", value < 0 ? "FAILED at" : "stage", what);
}

uint64_t nowNs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns;
}

// ------------------------------------------------------------------------------------------------------------------- state
Region gGccUsb, gGccQusb, gGccPhy, gGccPll, gGccVote, gTcsrUsb2, gTcsrUsb3, gDwc, gQs, gM31, gSmmu, gSpmiCore, gSpmiCnfg, gSpmiObs, gTlmm61;
bool gCoreClocked;
uint32_t gSnpsId;
IOBufferMemoryDescriptor *gDma;
IOMemoryMap *gDmaMap;
uint8_t *gDmaVa;
uint64_t gDmaPa;
uint32_t gDmaCacheLine;
bool gDmaCached;
IOLock *gLock;

// The role rule at the lowest level (UsbCold.h; C6, docs/forensics-2026-11-11.md section 7.6): GCTL.PRTCAPDIR as this driver last
// read or wrote it (0xff: not known, as at the start and after a hand-off's release). A device register (dwc3::isDeviceReg) is
// touched only while that is the device role, an xHCI register only while it is the host role: otherwise a read answers 0 and a
// write is dropped, both counted (the first offset kept for `usb`). Every path reads GCTL before its first device register (the
// probe, the inspection, c2, the takeover's gate), so a stale value can only refuse, never let an access through. Every core access
// of this driver goes through coreRd/coreWr (the gadget's Hal and the cold start's) except the interrupt's GEVNTSIZ/GEVNTCOUNT
// (global registers).
volatile uint32_t gRoleSeen = 0xffu, gRoleRefused, gRoleRefusedFirst;
bool roleAllows(uint32_t off)
{
  const uint32_t role = __atomic_load_n(&gRoleSeen, __ATOMIC_RELAXED);
  if ((dwc3::isDeviceReg(off) && role != dwc3::ROLE_DEVICE) || (dwc3::isXhciReg(off) && role != dwc3::ROLE_HOST)) {
    if (__atomic_fetch_add(&gRoleRefused, 1u, __ATOMIC_RELAXED) == 0) gRoleRefusedFirst = off;
    return false;
  }
  return true;
}
uint32_t coreRd(uint32_t off)
{
  if (!roleAllows(off)) return 0;
  const uint32_t v = rd32(gDwc.va + off);
  if (off == dwc3::GCTL) __atomic_store_n(&gRoleSeen, dwc3::roleOf(v), __ATOMIC_RELAXED);
  return v;
}
void coreWr(uint32_t off, uint32_t v)
{
  if (!roleAllows(off)) return;
  wr32(gDwc.va + off, v);
  if (off == dwc3::GCTL) __atomic_store_n(&gRoleSeen, dwc3::roleOf(v), __ATOMIC_RELAXED);
}

// USB events and queues kick immediately. Kernel log writers advance the same word from their coalesced timer.
struct {
  uint32_t now() const { return pianoirq::generation(&piano_usb_wake_generation); }
  void kick() { pianoirq::kick(&piano_usb_wake_generation); }
  bool wait(uint32_t seen, uint32_t ms, bool coalesce = true)
  {
    return pianoirq::waitFor(&piano_usb_wake_generation, seen, ms, true, coalesce);
  }
  void wait(uint32_t seen) { pianoirq::waitFor(&piano_usb_wake_generation, seen, 0, false); }
} gWake;
void usbKick() { gWake.kick(); }
// The core's interrupt (below, at the USB thread) and the wait's state, for the monitor's `usb` command too.
UsbCompletionLine gCompletionLine;
pianoirq::StormGuard gDeviceStorm;   // reset while the device route is closed
volatile uint64_t gIrqStrays;
volatile uint32_t gIrqLate;   // events only the backstop found: interrupts that did not arrive
volatile uint32_t gIrqTaken;   // entries that masked events: the thread tells an interrupt from a kick by it

// System sleep (UsbSleep.h): setPowerState asks, the USB thread carries it out (the gadget is the thread's); gSleepLock guards the
// state machine and the request. QSCRATCH writes ask it too (qsWrite).
IOLock *gSleepLock;
UsbSleep gSleep;
enum : uint32_t { kAskNone = 0, kAskOff = 1, kAskOn = 2 };
uint32_t gSleepAsk = kAskNone, gSleepSeq, gSleepDone;
// The last off left no USB30 clock running: the core halted and its clocks off, or none was on.
bool gSleepGated;
bool qsWrite(uint32_t offset, uint32_t value);
// The monitor's `usb cold [sim MASK]` for the USB thread (UsbCold.h): bit 31 pending, bits 4:0 the test hook's mask; due at gColdAskAtMs.
volatile uint32_t gColdAsk;
uint64_t gColdAskAtMs;

ByteRing gTx[kPorts], gRx1, gRx2, gNotes;   // gRx2: the input port's command bytes (piano-usb-hid=1)
bool gHidReleaseWanted;                 // under gLock: the input port closed or the bus reset
uint64_t gHidSession;                   // under gLock: invalidate input already taken by the HID thread
PianoUsbHID *gHidDevice[2];             // keyboard, pointer (piano-usb-hid=1)
struct HidCounters {                    // counts only: what was typed is never kept or logged
  uint32_t commands, keyboard, consumer, pointer, releases, autoReleases, errors, sendErrors;
};
HidCounters gHid;
uint16_t gLines[kPorts];
bool gLive = true, gEcho = true;
volatile bool gAbort;

bool ringAlloc(ByteRing &r, uint32_t size)
{
  r.buf = static_cast<uint8_t *>(IOMallocData(size));
  r.size = size;
  r.head = r.tail = 0;
  r.dropped = 0;
  return r.buf != nullptr;
}

// Notes of the USB thread go through a ring to their own thread: with -v, IOLog draws on the 3200x2136 console and can take
// milliseconds, longer than the host allows for parts of a control transfer (SET_ADDRESS: 50 ms).
void noteLater(const char *line)
{
  if (!gNotes.buf) { pianolog::logLine("PianoDwc3: ", line); return; }
  const uint32_t n = uint32_t(strlen(line));
  IOLockLock(gLock);
  if (gNotes.space() > n) {
    gNotes.put(reinterpret_cast<const uint8_t *>(line), n);
    gNotes.put(reinterpret_cast<const uint8_t *>("\n"), 1);
  } else {
    gNotes.dropped += n + 1;
  }
  IOLockWakeup(gLock, &gNotes, false);
  IOLockUnlock(gLock);
}

void noteThread(void *, wait_result_t)
{
  for (;;) {
    char line[640];
    uint32_t n = 0;
    IOLockLock(gLock);
    while (!gNotes.used()) IOLockSleep(gLock, &gNotes, THREAD_UNINT);
    uint8_t c = 0;
    while (gNotes.used() && gNotes.get(&c, 1) && c != '\n')
      if (n + 1 < sizeof line) line[n++] = char(c);
    IOLockUnlock(gLock);
    line[n] = 0;
    pianolog::logLine("PianoDwc3: ", line);
  }
}

// Console output (port 0): '\n' -> "\r\n". The monitor may wait up to 2 s for room and kicks the USB thread as it queues bytes.
// The USB thread's own writes are picked up by gGadget.pump() in the same pass.
void consoleWrite(const char *s, size_t n, bool wait)
{
  uint8_t chunk[256];
  size_t i = 0;
  const uint64_t deadline = nowNs() + 2000000000ull;
  while (i < n) {
    uint32_t c = 0;
    while (i < n && c + 2 <= sizeof chunk) {
      if (s[i] == '\n') chunk[c++] = '\r';
      chunk[c++] = uint8_t(s[i++]);
    }
    IOLockLock(gLock);
    while (wait && gTx[0].space() < c && (gLines[0] & 1) && nowNs() < deadline) {
      IOLockUnlock(gLock);
      IOSleep(2);
      IOLockLock(gLock);
    }
    const bool open = gLines[0] & 1;
    if (open) gTx[0].put(chunk, c);
    IOLockUnlock(gLock);
    if (open && wait) usbKick();
  }
}

__attribute__((format(printf, 2, 0))) void cvprintf(bool wait, const char *fmt, va_list ap)
{
  char line[512];
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  if (n > 0) consoleWrite(line, size_t(n) < sizeof line ? size_t(n) : sizeof line - 1, wait);
}
// cprintf: from the monitor thread, may wait for room. cnotice: from the USB thread, never waits (it drains the ring).
void cprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cprintf(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  cvprintf(true, fmt, ap);
  va_end(ap);
}
void cnotice(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cnotice(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  cvprintf(false, fmt, ap);
  va_end(ap);
}

// ------------------------------------------------------------------------------------------------------ the kernel log tail
// k27 0055/0058 pstore-console: header then the ring stored 11 times; copy 0 is read live. "DBGR" (0058): {start, size} at
// words 4/5, data at +256, capacity (bytes - 256) / 11. "DBGB" (0055 alone): words 1/2, data at +12, (bytes - 16) / 11.
// Without the boot argument: the kernel's message buffer. The header's start can step back (0055's writers are lock-free, each
// stores it from its own end): LogCursor.h keeps the reader's and the writer's positions (desk1, usb-device-debug.md section 18).
struct LogTail {
  Region map;
  const volatile uint32_t *hdr;
  const volatile uint8_t *data;
  uint32_t cap, startWord, sizeWord;
  bool ok, msgbuf;
  LogCursor cur;
  uint64_t lostShown;   // cur.lost as last reported on the console

  uint32_t start() const
  {
    if (msgbuf) return msgbufp ? uint32_t(msgbufp->msg_bufx) % cap : 0;
    return hdr[startWord] % cap;
  }
  uint32_t size() const
  {
    if (msgbuf) return cap;
    const uint32_t s = hdr[sizeWord];
    return s > cap ? cap : s;
  }
  uint8_t at(uint32_t i) const { return msgbuf ? uint8_t(msgbufp->msg_bufc[i]) : data[i]; }
};
LogTail gLog;
int gRewindRequest;   // 1 replay, 2 from now: exchanged between the monitor and the USB thread (the tail's only user)

void logInit()
{
  // Args governance 2026-12-01: the mailbox's place is SoC-fixed (cvp@9cb00000, the whole region; the kernel
  // patch 0055 has the same compiled default) - the arguments stay as overrides, =0 keeps the message buffer.
  uint64_t base = pianopstore::kConsoleBase, bytes = pianopstore::kConsoleBytes;
  const bool given = PE_parse_boot_argn("pstore-console", &base, sizeof base);
  if (base) {
    (void)PE_parse_boot_argn("pstore-console-size", &bytes, sizeof bytes);
    if (bytes >= 0x10000 && bytes <= 0x1000000 && mapRegion(gLog.map, base, bytes, kIOMapWriteCombineCache)) {
      gLog.hdr = reinterpret_cast<const volatile uint32_t *>(gLog.map.va);
      const uint32_t sig = gLog.hdr[0];
      if (sig == 0x52474244u) {   // "DBGR"
        gLog.data = reinterpret_cast<const volatile uint8_t *>(gLog.map.va + 256);
        gLog.cap = uint32_t((bytes - 256) / 11);
        gLog.startWord = 4;
        gLog.sizeWord = 5;
        gLog.ok = true;
      } else if (sig == 0x42474244u) {   // "DBGB"
        gLog.data = reinterpret_cast<const volatile uint8_t *>(gLog.map.va + 12);
        gLog.cap = uint32_t((bytes - 16) / 11);
        gLog.startWord = 1;
        gLog.sizeWord = 2;
        gLog.ok = true;
      }
      note("log source: pstore-console %#llx (+%#llx) signature %08x capacity %u source=%s: %s", base, bytes, sig, gLog.cap,
           given ? "arg" : "default", gLog.ok ? "used" : "unknown layout");
    }
  }
  if (!gLog.ok && msgbufp && msgbufp->msg_size > 0 && msgbufp->msg_bufc) {
    gLog.msgbuf = true;
    gLog.cap = uint32_t(msgbufp->msg_size);
    gLog.ok = true;
    note("log source: the kernel message buffer (%u bytes)", gLog.cap);
  }
  if (gLog.ok) gLog.cur.init(gLog.cap, gLog.start(), gLog.size(), nowNs() / 1000);
  piano_usb_log_select(false, gLog.msgbuf);
}

void consoleClosed();   // below the gadget

// The writer's position taken (LogCursor::sync): every pass, and once a second through piano-usb-delay.
void logSync()
{
  if (gLog.ok) gLog.cur.sync(gLog.start(), gLog.size(), nowNs() / 1000);
}

// Follow the writer every pass. Subscribe before sampling the live ring so writes after the scan schedule another pass. True while
// bytes wait that no interrupt will announce: the next pass comes in 1 ms.
bool logPump()
{
  if (!gLog.ok) return false;
  const bool live = (gLines[0] & 1) && __atomic_load_n(&gLive, __ATOMIC_ACQUIRE);
  piano_usb_log_select(live, gLog.msgbuf);
  logSync();
  if (const int request = __atomic_exchange_n(&gRewindRequest, 0, __ATOMIC_ACQ_REL)) {
    gLog.cur.rewind(request == 1);
  }
  if (!live) return false;
  char chunk[512];
  for (unsigned round = 0;; ++round) {
    const uint32_t avail = gLog.cur.readable();   // a reader the writer overtook skips to the oldest byte first (counted)
    if (gLog.cur.lost > gLog.lostShown) {
      cnotice("\n[PianoDwc3: %llu bytes of the log were overwritten before the console could send them]\n",
              (unsigned long long)(gLog.cur.lost - gLog.lostShown));
      gLog.lostShown = gLog.cur.lost;
    }
    if (!avail) return gLog.cur.unsettled();
    if (round == 32) return true;
    IOLockLock(gLock);
    const uint32_t room = gTx[0].space();
    IOLockUnlock(gLock);
    if (room < 2 * sizeof chunk) return false;   // the IN completion gives us room, including for '\r'
    uint32_t n = 0, taken = 0;
    while (taken < avail && n < sizeof chunk) {
      const uint8_t c = gLog.at(gLog.cur.index(gLog.cur.sent + taken));
      ++taken;
      if (c) chunk[n++] = char(c);   // the message buffer starts zero-filled
    }
    gLog.cur.consume(taken);
    consoleWrite(chunk, n, false);
  }
}

// ------------------------------------------------------------------------------------------------------------ the monitor
char gLine[256], gEdit[256];
uint32_t gEditLen;
bool gLineReady;

bool parseNumber(const char *&s, uint64_t *out)
{
  while (*s == ' ') ++s;
  uint64_t v = 0;
  unsigned base = 10, digits = 0;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
  for (;; ++s) {
    unsigned d;
    if (*s >= '0' && *s <= '9') d = unsigned(*s - '0');
    else if (base == 16 && *s >= 'a' && *s <= 'f') d = unsigned(*s - 'a' + 10);
    else if (base == 16 && *s >= 'A' && *s <= 'F') d = unsigned(*s - 'A' + 10);
    else break;
    v = v * base + d;
    ++digits;
  }
  *out = v;
  return digits > 0;
}

bool word(const char *&s, const char *w)
{
  while (*s == ' ') ++s;
  size_t n = strlen(w);
  if (strncmp(s, w, n) || (s[n] && s[n] != ' ')) return false;
  s += n;
  return true;
}

void dumpEntry(IORegistryEntry *e, unsigned depth, unsigned max)
{
  if (gAbort) return;
  char indent[66];
  unsigned n = depth * 2 < sizeof indent - 2 ? depth * 2 : sizeof indent - 2;
  for (unsigned i = 0; i < n; ++i) indent[i] = ' ';
  indent[n] = 0;
  IOService *service = OSDynamicCast(IOService, e);
  cprintf("%s+-o %s  <class %s%s>\n", indent, e->getName(gIOServicePlane), e->getMetaClass()->getClassName(),
          service && service->getBusyState() ? ", busy" : "");
  if (depth >= max) return;
  OSIterator *children = e->getChildIterator(gIOServicePlane);
  if (!children) return;
  while (OSObject *o = children->getNextObject()) {
    if (IORegistryEntry *c = OSDynamicCast(IORegistryEntry, o)) dumpEntry(c, depth + 1, max);
    if (gAbort) break;
  }
  children->release();
}

void peek(uint64_t pa, uint64_t count)
{
  if (pa & 3) { cprintf("peek: address must be 4-byte aligned\n"); return; }
  if (!count) count = 4;
  if (count > 256) count = 256;
  Region r = {};
  if (!mapRegion(r, pa, count * 4)) { cprintf("peek: cannot map %#llx\n", pa); return; }
  for (uint64_t i = 0; i < count; ++i) {
    if (!(i % 4)) cprintf("%s%010llx:", i ? "\n" : "", pa + 4 * i);
    cprintf(" %08x", rd32(r.va + uintptr_t(4 * i)));
  }
  cprintf("\n");
  r.map->release();
}

// ABL boots the installed OS after a reset unless the PMIC restart reason says otherwise: byte 0x48 of the SID 0 SDAM
// (PPID 0x071), bits 1-7 (2 = bootloader), bit 0 kept. The same SPMI arbiter v7 access as k27 0057's piano-reset-to, here
// for one reset on request, so an installed system (no piano-reset-to) can be sent to ABL fastboot from the Mac.
int setRestartReason(uint8_t reason)
{
  constexpr uint64_t kCore = 0x0C400000, kCnfg = 0x0C42D000, kObsv = 0x0C440000, kChnl = 0x0C500000;
  constexpr uint32_t kPpid = 0x071, kOffset = 0x48;
  Region core = {}, cnfg = {}, obsv = {}, chnl = {};
  int err = 0;
  uint32_t apid = 0, count = 0;
  if (!mapRegion(core, kCore, 0x3000) || !mapRegion(cnfg, kCnfg, 0x1000)) {
    err = -1;
  } else if (count = rd32(core.va + 4) & 0x7ff, (rd32(core.va) >> 28) != 7 || !count || count > 1024) {
    err = -2;
  } else {
    for (apid = 0; apid < count; apid++) {
      const uint32_t map = rd32(core.va + 0x2000 + 4 * apid);
      if (map && ((map >> 8) & 0xfff) == kPpid && (rd32(cnfg.va + 4 * apid) & 7) == 0) break;
    }
    if (apid == count) err = -3;
    else if (!mapRegion(obsv, kObsv + 0x20ull * apid, 0x20) || !mapRegion(chnl, kChnl + 0x1000ull * apid, 0x20)) err = -4;
  }
  // The three transactions (read, write, read back) are PianoSpmi.h's, each under the SPMI lock every kext shares.
  const uintptr_t o = obsv.va, c = chnl.va;
  auto obsRd = [o](uint32_t off) { return rd32(o + off); };
  auto obsWr = [o](uint32_t off, uint32_t v) { wr32(o + off, v); };
  auto chnRd = [c](uint32_t off) { return rd32(c + off); };
  auto chnWr = [c](uint32_t off, uint32_t v) {
    wr32(c + off, v);
    if (off == pianospmi::kCmd) dsb();
  };
  auto spin = [](unsigned us) { IODelay(us); };
  uint8_t old = 0;
  if (!err && pianospmi::read(obsRd, obsWr, spin, uint8_t(kOffset), &old, 1) != pianospmi::Result::ok) err = -5;
  if (!err) {
    const uint8_t value = uint8_t((old & 1) | uint8_t(reason << 1));
    if (pianospmi::write(chnRd, chnWr, spin, uint8_t(kOffset), &value, 1) != pianospmi::Result::ok) err = -6;
    uint8_t now = 0;
    (void)pianospmi::read(obsRd, obsWr, spin, uint8_t(kOffset), &now, 1);
    cprintf("SDAM restart reason %#04x -> %#04x (APID %u)\n", old, now, apid);
  }
  Region *all[] = {&core, &cnfg, &obsv, &chnl};
  for (Region *r : all)
    if (r->map) r->map->release();
  return err;
}

// -------------------------------------------------------------------------------- the Android/macOS boot flag (T-16, switch/sel1)
// machdep.piano_sdam_survey (root, read only): SDAM 0x7100 bytes 0x40..0xbf through EE 0's observer channel, never a write; the survey
// before the flag byte 0x49 may be used (private evidence notes section 2).
// machdep.piano_bootflag (root): reads the flag byte (-1 when unreadable); a write is a request of firmware/selector/bootflag.h v2 (1 once
// Android, 2 once macOS, 3 clear the one-shot, 4 default Android, 5 default macOS, 6 reset, 7 once Ubuntu, 8 default Ubuntu, 11 once the
// maintenance Linux; 9/10
// once-/default-Windows are reserved for the coming Windows picker: they pass the range gate and piano_bootflag_apply refuses them,
// which the kext surfaces as badRequest -> EINVAL), refused with EPERM unless the boot argument piano-bootflag-write=1 (default 0),
// and refused when the byte is not ours. The byte is the v2 encoding: the 0xE0 family holds the ONCE field (bits 1:0: none, Android,
// macOS, Ubuntu) and the DEFAULT field (bits 3:2: macOS, Android, Ubuntu, Windows reserved); the frozen legacy 0xA0 family stays
// honoured as input and a writer stores 0x00 or the 0xE0 family. Package/include/PianoBootFlagSdam.h does the work.
uint32_t gBootflagWrite;
IOLock *gBootflagLock;
struct SdamChannels {
  Region core{}, cnfg{}, obsv{}, chnl{};
  int apid = -1;
  bool ee0 = false;
};

bool sdamOpen(SdamChannels &s, bool needOwner)
{
  constexpr uint64_t kCore = 0x0C400000, kCnfg = 0x0C42D000, kObsv = 0x0C440000, kChnl = 0x0C500000;
  if (!mapRegion(s.core, kCore, 0x3000) || !mapRegion(s.cnfg, kCnfg, 0x1000)) return false;
  const uint32_t count = rd32(s.core.va + 4) & 0x7ff;
  if ((rd32(s.core.va) >> 28) != 7 || !count || count > 1024) return false;
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t map = rd32(s.core.va + 0x2000 + 4 * i);
    if (!map || ((map >> 8) & 0xfff) != pianobootflag::kSdamPpid) continue;
    const bool ee0 = (rd32(s.cnfg.va + 4 * i) & 7) == 0;
    if (s.apid < 0 || (ee0 && !s.ee0)) { s.apid = int(i); s.ee0 = ee0; }
  }
  if (s.apid < 0 || !mapRegion(s.obsv, kObsv + 0x20ull * uint32_t(s.apid), 0x20)) return false;
  return !needOwner || !s.ee0 || mapRegion(s.chnl, kChnl + 0x1000ull * uint32_t(s.apid), 0x20);
}

void sdamClose(SdamChannels &s)
{
  Region *all[] = {&s.core, &s.cnfg, &s.obsv, &s.chnl};
  for (Region *r : all)
    if (r->map) { r->map->release(); r->map = nullptr; r->va = 0; }
}

int sysctlSdamSurvey(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr) return EPERM;
  char text[640];
  if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof text);
  uint8_t bytes[pianobootflag::kSurveyBytes] = {};
  unsigned got = 0;
  SdamChannels s;
  IOLockLock(gBootflagLock);
  if (sdamOpen(s, false)) {
    const uintptr_t o = s.obsv.va;
    got = pianobootflag::survey([o](uint32_t off) { return rd32(o + off); }, [o](uint32_t off, uint32_t v) { wr32(o + off, v); },
                                [](unsigned us) { IODelay(us); }, bytes);
  }
  sdamClose(s);
  IOLockUnlock(gBootflagLock);
  pianobootflag::formatSurvey(text, sizeof text, bytes, got);
  return SYSCTL_OUT(req, text, strlen(text) + 1);
}

PianoMailbox gMailbox;

int journalRequest(int op)
{
  auto *resources = IOService::getResourceService();
  auto *obj = resources ? resources->copyProperty(PIANO_BOOT_STORE) : nullptr;
  auto *store = OSDynamicCast(IOService, obj);
  int err = ENODEV;
  if (store) {
    err = store->callPlatformFunction(PIANO_BOOT_STORE, true, &op, nullptr, nullptr, nullptr)
          == kIOReturnSuccess ? 0 : EIO;
  }
  if (obj) obj->release();
  return err;
}

int writeFlagLocked(int r)
{
  if (gBootflagWrite != 1) { note("bootflag: request %d refused: piano-bootflag-write=0", r); return EPERM; }
  pianobootflag::Outcome out;
  SdamChannels s;
  if (!sdamOpen(s, true)) {
    out.status = pianobootflag::Status::readFailed;
  } else {
    const uintptr_t o = s.obsv.va, c = s.chnl.va;
    out = pianobootflag::request([o](uint32_t off) { return rd32(o + off); }, [o](uint32_t off, uint32_t x) { wr32(o + off, x); },
                                 [c](uint32_t off) { return rd32(c + off); },
                                 [c](uint32_t off, uint32_t x) { wr32(c + off, x); if (off == pianospmi::kCmd) dsb(); },
                                 [](unsigned us) { IODelay(us); }, r, s.ee0 && c, true);
  }
  sdamClose(s);
  note("bootflag: request %d: %s, 0x49 %#04x -> %#04x (APID %d%s)", r, pianobootflag::statusName(out.status), out.before, out.after,
       s.apid, s.ee0 ? "" : ", not EE 0's");
  switch (out.status) {
    case pianobootflag::Status::ok:
    case pianobootflag::Status::unchanged: return 0;
    case pianobootflag::Status::badRequest: return EINVAL;
    case pianobootflag::Status::notOurs:
    case pianobootflag::Status::notOwner:
    case pianobootflag::Status::writeDisabled: return EPERM;
    default: return EIO;
  }
}

int sysctlInstalled(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(gMailbox.installed);
  return sysctl_handle_int(oidp, &value, 0, req);
}

int sysctlNextBoot(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (callerPrivilege(current_task()) == CallerPrivilege::None) return EPERM;
  IOLockLock(gBootflagLock);
  int id = int(gMailbox.pending);
  IOLockUnlock(gBootflagLock);
  int err = sysctl_handle_int(oidp, &id, 0, req);
  if (err || !req->newptr) return err;
  IOLockLock(gBootflagLock);
  err = gMailbox.next(id, journalRequest, writeFlagLocked);
  IOLockUnlock(gBootflagLock);
  return err;
}

int sysctlBootflag(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  int v = -1;
  SdamChannels s;
  IOLockLock(gBootflagLock);
  if (sdamOpen(s, false)) {
    const uintptr_t o = s.obsv.va;
    uint8_t b = 0;
    if (pianospmi::read([o](uint32_t off) { return rd32(o + off); }, [o](uint32_t off, uint32_t x) { wr32(o + off, x); },
                        [](unsigned us) { IODelay(us); }, pianobootflag::kFlagOffset, &b, 1) == pianospmi::Result::ok)
      v = b;
  }
  sdamClose(s);
  IOLockUnlock(gBootflagLock);
  int r = v;
  int err = sysctl_handle_int(oidp, &r, 0, req);
  if (err || !req->newptr) return err;
  IOLockLock(gBootflagLock);
  err = gMailbox.apply(r, 0, journalRequest, writeFlagLocked);
  IOLockUnlock(gBootflagLock);
  return err;
}

// -------------------------------------------------------------------------------- pre-XNU anti-bootloop guard (SDAM 0x7100[0x4A])
// machdep.piano_bootguard_sdam (root, read only): reads SDAM 0x7100[0x4A] through EE 0's observer channel (-1 if unreadable), never
// writes. Safe for the mandatory A0 read-only survey.
// machdep.piano_bootguard_clear (root): reads whether clear is enabled (piano-bootguard-clear=1); writing 1 clears 0x7100[0x4A] to
// 0x00 ONLY when piano-bootguard-clear=1 and piano_bootguard_ours(old) is true. When piano-bootguard-clear=1 and
// piano-bootguard-clear-s > 0 (default 60 s), a one-shot kernel thread also clears 0x4A after that uptime. So does an orderly restart.
uint32_t gBootguardClear;
uint32_t gBootguardClearSecs;

pianobootguard::Outcome bootguardClearOnce(const char *why)
{
  pianobootguard::Outcome out;
  SdamChannels s;
  if (gBootguardClear != 1) {
    out.status = pianobootguard::Status::writeDisabled;
    note("bootguard: %s refused: piano-bootguard-clear=0", why);
    return out;
  }
  IOLockLock(gBootflagLock);
  if (!sdamOpen(s, true)) {
    out.status = pianobootguard::Status::readFailed;
  } else {
    const uintptr_t o = s.obsv.va, c = s.chnl.va;
    out = pianobootguard::clear([o](uint32_t off) { return rd32(o + off); }, [o](uint32_t off, uint32_t x) { wr32(o + off, x); },
                                [c](uint32_t off) { return rd32(c + off); },
                                [c](uint32_t off, uint32_t x) { wr32(c + off, x); if (off == pianospmi::kCmd) dsb(); },
                                [](unsigned us) { IODelay(us); }, s.ee0 && c, true);
  }
  sdamClose(s);
  IOLockUnlock(gBootflagLock);
  note("bootguard: %s: %s, 0x4a %#04x -> %#04x (APID %d%s)", why, pianobootguard::statusName(out.status), out.before, out.after,
       s.apid, s.ee0 ? "" : ", not EE 0's");
  return out;
}

void bootguardHealthyThread(void *, wait_result_t)
{
  const uint32_t secs = gBootguardClearSecs;
  for (uint32_t elapsed = 0; elapsed < secs; ++elapsed) IOSleep(1000);
  (void)bootguardClearOnce("healthy-timer");
}

int sysctlBootguardSdam(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr) return EPERM;
  int v = -1;
  SdamChannels s;
  IOLockLock(gBootflagLock);
  if (sdamOpen(s, false)) {
    const uintptr_t o = s.obsv.va;
    uint8_t b = 0;
    if (pianobootguard::readByte([o](uint32_t off) { return rd32(o + off); }, [o](uint32_t off, uint32_t x) { wr32(o + off, x); },
                                 [](unsigned us) { IODelay(us); }, &b))
      v = b;
  }
  sdamClose(s);
  IOLockUnlock(gBootflagLock);
  return sysctl_handle_int(oidp, &v, 0, req);
}

int sysctlBootguardClear(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  int r = int(gBootguardClear);
  int err = sysctl_handle_int(oidp, &r, 0, req);
  if (err || !req->newptr) return err;
  if (r != 1) return EINVAL;
  const pianobootguard::Outcome out = bootguardClearOnce("sysctl-clear");
  switch (out.status) {
    case pianobootguard::Status::ok:
    case pianobootguard::Status::unchanged: return 0;
    case pianobootguard::Status::notOurs:
    case pianobootguard::Status::notOwner:
    case pianobootguard::Status::writeDisabled: return EPERM;
    default: return EIO;
  }
}

// Filled at run time (arm64e signs the parent and handler pointers), as PianoPolicy's.
struct sysctl_oid gOidNext, gOidInstalled, gOidSdamSurvey, gOidBootflag, gOidBootguardSdam, gOidBootguardClear;

void fillBootflagOid(struct sysctl_oid &o, const char *name, uint32_t kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                     const char *fmt, const char *descr)
{
  o.oid_parent = &sysctl__machdep_children;
  o.oid_number = OID_AUTO;
  o.oid_kind = int(kind | CTLFLAG_OID2);
  o.oid_arg1 = nullptr;
  o.oid_arg2 = 0;
  o.oid_name = name;
  o.oid_handler = handler;
  o.oid_fmt = fmt;
  o.oid_descr = descr;
  o.oid_version = SYSCTL_OID_VERSION;
  o.oid_refcnt = 0;
}

void bootflagStart()
{
  gBootflagWrite = bootArg("piano-bootflag-write", 1);
  gBootguardClear = bootArg("piano-bootguard-clear", 0);
  gBootguardClearSecs = bootArg("piano-bootguard-clear-s", 60);
  gBootflagLock = IOLockAlloc();
  if (!gBootflagLock) return;
  auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (chosen) {
    auto *os = OSDynamicCast(OSData, chosen->getProperty("piano,installed-os"));
    auto *tmp = OSDynamicCast(OSData, chosen->getProperty("piano,temporary"));
    if (os) erhai_boot_decode_installed_os(static_cast<const uint8_t *>(os->getBytesNoCopy()),
                                         os->getLength(), &gMailbox.installed);
    gMailbox.temporary = tmp && tmp->getLength() == 4 &&
                         boot_guard_get32(static_cast<const uint8_t *>(tmp->getBytesNoCopy()));
    chosen->release();
  }
  fillBootflagOid(gOidNext, "piano_next_boot", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  sysctlNextBoot, "I", "Next boot ID, 0 cancels, -1 acknowledges startup");
  fillBootflagOid(gOidInstalled, "piano_installed_os", CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
                  sysctlInstalled, "I", "Installed OS bitmap from the boot menu");
  sysctl_register_oid(&gOidNext);
  sysctl_register_oid(&gOidInstalled);
  fillBootflagOid(gOidSdamSurvey, "piano_sdam_survey", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, sysctlSdamSurvey, "A",
                  "SDAM 0x7100 0x40..0xbf, observer reads only (root)");
  fillBootflagOid(gOidBootflag, "piano_bootflag", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlBootflag, "I",
                  "boot flag byte (read); a request 1..8 or 11, 9/10 reserved (write, piano-bootflag-write=1, root)");
  fillBootflagOid(gOidBootguardSdam, "piano_bootguard_sdam", CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, sysctlBootguardSdam, "I",
                  "pre-XNU bootloop guard SDAM 0x7100[0x4a] byte, read only (root)");
  fillBootflagOid(gOidBootguardClear, "piano_bootguard_clear", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlBootguardClear, "I",
                  "pre-XNU bootloop guard clear (write 1 to clear 0x7100[0x4a] to 0x00 when piano-bootguard-clear=1, root)");
  sysctl_register_oid(&gOidSdamSurvey);
  sysctl_register_oid(&gOidBootflag);
  sysctl_register_oid(&gOidBootguardSdam);
  sysctl_register_oid(&gOidBootguardClear);
  note("bootflag: machdep.piano_sdam_survey (read only) and machdep.piano_bootflag (writes %s) registered",
       gBootflagWrite == 1 ? "on: piano-bootflag-write=1" : "off");
  note("bootguard: machdep.piano_bootguard_sdam (read only) and machdep.piano_bootguard_clear (clear %s) registered",
       gBootguardClear == 1 ? "on: piano-bootguard-clear=1" : "off");
  if (gBootguardClear == 1 && gBootguardClearSecs > 0) {
    thread_t bgThread = nullptr;
    if (kernel_thread_start(bootguardHealthyThread, nullptr, &bgThread) == KERN_SUCCESS) {
      thread_deallocate(bgThread);
      note("bootguard: healthy-boot auto-clear scheduled in %u s (piano-bootguard-clear-s)", gBootguardClearSecs);
    }
  }
}

void usbStatus();

// "waits": one line of k27 0177's piano_print_waits (the kernel calls this with none of its locks held); nonzero stops it.
static int waitsLine(const char *line, void *)   // line NULL: past the output cap, only "stop?"
{
  if (line) cprintf("%s\n", line);
  return gAbort ? 1 : 0;
}

__attribute__((noinline)) static void waits(const char *s)   // its frame stays out of the monitor thread's
{
  char name[32];   // a process-name prefix; trailing blanks dropped
  size_t n = 0;
  while (*s == ' ') ++s;
  while (s[n] && n + 1 < sizeof name) { name[n] = s[n]; ++n; }
  while (n && name[n - 1] == ' ') --n;
  name[n] = 0;
  piano_print_waits(n ? name : nullptr, waitsLine, nullptr);
}

void execute(const char *line)
{
  const char *s = line;
  gAbort = false;
  uint64_t a = 0, b = 0;
  if (word(s, "help") || word(s, "?")) {
    cprintf("PianoDwc3 kernel monitor. Commands:\n"
            "  log            replay the retained console log from its oldest byte\n"
            "  live on|off    the live log stream on this port (output of commands is always sent)\n"
            "  echo on|off    echo typed characters\n"
            "  usb            controller and channel state\n"
            "  usb cold [sim M]  a cold start of the controller now (piano-usb-cold), after the test hook M (piano-usb-cold-sim)\n"
            "  spmi           the SPMI lock every kext shares: its owner now, every kext's counts, this kext's\n"
            "  ioreg [depth]  the IOService plane (default and limit: depth 32); Ctrl-C stops it\n"
            "  args           kernel boot arguments\n"
            "  uptime         time since boot\n"
            "  waits [name]   every user thread's kernel wait, folded (name: a process-name prefix); Ctrl-C stops it\n"
            "  reset          restart through PSCI (with piano-reset-to, back to ABL fastboot)\n"
            "  reset fastboot restart into ABL fastboot (sets the PMIC restart reason first)\n"
            "  reset [fastboot] force  restart immediately, bypassing orderly shutdown\n");
    if (gArgs.shell)
      cprintf("  peek PA [n]    n 32-bit words at physical address PA (uncached mapping)\n"
              "  poke PA V      write V at PA (needs piano-usb-poke=1)\n"
              "  panic          panic on purpose\n");
  } else if (word(s, "log")) {
    __atomic_store_n(&gRewindRequest, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&gLive, true, __ATOMIC_RELEASE);
    usbKick();
  } else if (word(s, "live")) {
    const bool live = !word(s, "off");
    if (live) __atomic_store_n(&gRewindRequest, 2, __ATOMIC_RELEASE);
    __atomic_store_n(&gLive, live, __ATOMIC_RELEASE);
    usbKick();
    cprintf("live log %s\n", live ? "on" : "off");
  } else if (word(s, "echo")) {
    gEcho = !word(s, "off");
  } else if (word(s, "usb")) {
    if (word(s, "cold")) {   // the USB thread does it in 0.5 s, after this reply went out; the link drops and the Mac enumerates again
      uint64_t mask = 0;
      if (word(s, "sim") && (!parseNumber(s, &mask) || mask > cold::kSimAll)) { cprintf("usb cold [sim MASK]: MASK 0..%#x\n", cold::kSimAll); return; }
      __atomic_store_n(&gColdAskAtMs, nowNs() / 1000000 + 500, __ATOMIC_RELAXED);
      __atomic_store_n(&gColdAsk, 0x80000000u | uint32_t(mask), __ATOMIC_RELEASE);
      usbKick();
      cprintf("cold restart in 0.5 s (test hook %#llx): the link drops now; usb-console.py reconnects once the Mac enumerates again\n",
              (unsigned long long)mask);
      return;
    }
    usbStatus();
  } else if (word(s, "spmi")) {   // PianoSpmi.h: the shared words (every kext's counts) and this kext's own
    char spmiLine[300], owner[5];
    piano_spmi_tag_text(__atomic_load_n(&piano_spmi_words.owner, __ATOMIC_ACQUIRE), owner);
    cprintf("SPMI lock: owner now %s, depth %u\n", owner, piano_spmi_words.depth);
    pianospmi::format(spmiLine, sizeof spmiLine, PianoSpmiLineAll);
    cprintf("%s\n", spmiLine);
    pianospmi::format(spmiLine, sizeof spmiLine, PianoSpmiLineOurs);
    cprintf("PianoDwc3's: %s\n", spmiLine);
  } else if (word(s, "ioreg")) {
    if (!parseNumber(s, &a) || a > 32) a = 32;
    dumpEntry(IORegistryEntry::getRegistryRoot(), 0, unsigned(a));
  } else if (gArgs.shell && word(s, "peek")) {
    if (!parseNumber(s, &a)) { cprintf("peek PA [count]\n"); return; }
    if (!parseNumber(s, &b)) b = 4;
    peek(a, b);
  } else if (word(s, "poke")) {
    if (!gArgs.poke) { cprintf("poke: boot with piano-usb-poke=1\n"); return; }
    if (!parseNumber(s, &a) || !parseNumber(s, &b) || (a & 3)) { cprintf("poke PA VALUE (PA 4-byte aligned)\n"); return; }
    if (a >= pianohw::kQscratch && a < pianohw::kQscratch + 0x100 && gQs.va) {   // the glue: through the sleep guard
      const bool now = qsWrite(uint32_t(a - pianohw::kQscratch), uint32_t(b));
      cprintf("%010llx <- %08x %s, reads %08x\n", a, uint32_t(b), now ? "written" : "recorded for the wake (asleep or unclocked)",
              rd32(gQs.va + uintptr_t(a - pianohw::kQscratch)));
      return;
    }
    Region r = {};
    if (!mapRegion(r, a, 4)) { cprintf("poke: cannot map %#llx\n", a); return; }
    wr32(r.va, uint32_t(b));
    dsb();
    cprintf("%010llx <- %08x, reads %08x\n", a, uint32_t(b), rd32(r.va));
    r.map->release();
  } else if (word(s, "args")) {
    cprintf("%s\n", PE_boot_args());
  } else if (word(s, "waits")) {
    waits(s);
  } else if (word(s, "uptime")) {
    const uint64_t ns = nowNs();
    cprintf("%llu.%03llu s\n", ns / 1000000000ull, ns / 1000000ull % 1000);
  } else if (word(s, "reset")) {
    // k27 0069: the restart begins here, before any reason is written: the boot guard's health decision (machine_routines.c) then
    // never writes the restart reason again, even if it falls in the restart (on 2026-11-14 one at 180 s set normal under a
    // "reset fastboot" sent at 170 s). The kernel waits for a guard write already in flight. Older kernels: ENOENT, as before.
    const bool fastboot = word(s, "fastboot");
    const bool force = word(s, "force");
    const unsigned owner = fastboot ? PH_CONSOLE_FASTBOOT : PH_CONSOLE;
    const bool claimed = piano_halt_claim(owner);
    if (!claimed) {
      if (!force) { cprintf("shutdown already in progress\n"); return; }
      cprintf("reset force: overriding active shutdown\n");
    }
    piano_halt_stage(fastboot ? PH_USB_FASTBOOT : PH_USB);
    int one = 1;
    const int marked = kernel_sysctlbyname("machdep.piano_restart_started", nullptr, nullptr, &one, sizeof one);
    if (marked) cprintf("reset: no machdep.piano_restart_started (%d): the boot guard may still rewrite the restart reason\n", marked);
    if (fastboot) {
      const int err = setRestartReason(2);
      if (err) {
        if (claimed) piano_halt_release(owner);
        cprintf("reset fastboot: SDAM write failed (%d); not restarting\n", err);
        return;
      }
      cprintf("restart reason: bootloader (ABL fastboot after this reset)\n");
    }
    cprintf("restarting\n");
    IOSleep(200);
    if (force) {
      // PEHaltRestart still runs IOKit shutdown notifications during an orderly shutdown.
      // Go straight to the platform's PSCI handler and keep any pre-existing halt owner.
      if (PE_halt_restart) {
        piano_halt_stage(PH_FINAL);
        const int rc = PE_halt_restart(kPERestartCPU);
        cprintf("reset force: PE_halt_restart returned %d without resetting\n", rc);
      } else {
        cprintf("reset force: no platform restart handler\n");
      }
      if (claimed) piano_halt_release(owner);
      return;
    }
    // Every reboot of the 27.3 line ends in IOPlatformExpert's "Halt/Restart Timed Out" panic 30 s later, and PianoWifi's halt
    // watch saw no driver and no power change holding it: whether PEHaltRestart returns at all (the notifications done and the
    // platform's restart not taken) or stays inside them is what this line tells.
    const uint64_t began = nowNs();
    const int rc = PEHaltRestart(kPERestartCPU);
    piano_halt_release(owner);
    IOLog("PianoDwc3: reset: PEHaltRestart returned %d after %llu ms: the shutdown notifications are done and the platform did "
          "not restart\n", rc, (unsigned long long)((nowNs() - began) / 1000000ull));
  } else if (gArgs.shell && word(s, "panic")) {
    if (!piano_halt_claim(PH_EMERGENCY)) { cprintf("shutdown already in progress\n"); return; }
    piano_halt_stage(PH_USB_PANIC);
    panic("PianoDwc3: panic requested on the USB console");
  } else if (*s) {
    cprintf("unknown command: %s (help lists them)\n", s);
  }
}

void monitorThread(void *, wait_result_t)
{
  for (;;) {
    IOLockLock(gLock);
    while (!gLineReady) IOLockSleep(gLock, &gLineReady, THREAD_UNINT);
    char line[sizeof gLine];
    memcpy(line, gLine, sizeof line);
    gLineReady = false;
    IOLockUnlock(gLock);
    execute(line);
    consoleWrite("piano> ", 7, true);
  }
}

// Bytes typed on port 0 (the USB thread): line editing, echo, Ctrl-C.
void consoleInput(const uint8_t *s, unsigned n)
{
  for (unsigned i = 0; i < n; ++i) {
    const char c = char(s[i]);
    if (c == 3) { gAbort = true; gEditLen = 0; consoleWrite("^C\n", 3, false); continue; }
    if (c == '\r' || c == '\n') {
      if (gEcho) consoleWrite("\n", 1, false);
      gEdit[gEditLen] = 0;
      IOLockLock(gLock);
      if (!gLineReady) {
        memcpy(gLine, gEdit, gEditLen + 1);
        gLineReady = true;
        IOLockWakeup(gLock, &gLineReady, false);
      }
      IOLockUnlock(gLock);
      gEditLen = 0;
      continue;
    }
    if (c == 0x7f || c == 0x08) {
      if (gEditLen) { --gEditLen; if (gEcho) consoleWrite("\b \b", 3, false); }
      continue;
    }
    if (uint8_t(c) < 0x20 || gEditLen + 1 >= sizeof gEdit) continue;
    gEdit[gEditLen++] = c;
    if (gEcho) consoleWrite(&c, 1, false);
  }
}

// ----------------------------------------------------------------------------------------------- /dev/pianousb (port 1)
struct selinfo gSelRead, gSelWrite;
bool gUserOpen, gPipeWriter;
uint64_t gPipeSession;  // under gLock: a short read or a sleeping writer cannot span two DTR sessions
int gMajor = -1;
void *gDevNode;

int puOpen(dev_t, int, int, struct proc *)
{
  IOLockLock(gLock);
  const bool busy = gUserOpen;
  gUserOpen = true;
  IOLockUnlock(gLock);
  return busy ? EBUSY : 0;
}

int puClose(dev_t, int, int, struct proc *)
{
  IOLockLock(gLock);
  gUserOpen = false;
  gRx1.clear();
  IOLockUnlock(gLock);
  usbKick();
  return 0;
}

int puRead(dev_t, struct uio *uio, int ioflag)
{
  if (!uio_resid(uio)) return 0;
  int error = 0;
  IOLockLock(gLock);
  while (!gRx1.used()) {
    if (ioflag & IO_NDELAY) { IOLockUnlock(gLock); return EWOULDBLOCK; }
    error = msleep(&gRx1, IOLockGetMachLock(gLock), PZERO | PCATCH, "pianousb", nullptr);
    if (error) { IOLockUnlock(gLock); return error; }
  }
  const uint64_t session = gPipeSession;
  while (!error && uio_resid(uio) > 0 && gRx1.used() && session == gPipeSession) {
    uint8_t tmp[512];
    const uint32_t want = uio_resid(uio) < user_ssize_t(sizeof tmp) ? uint32_t(uio_resid(uio)) : uint32_t(sizeof tmp);
    const uint32_t n = gRx1.get(tmp, want);
    IOLockUnlock(gLock);
    error = uiomove(reinterpret_cast<char *>(tmp), int(n), uio);
    IOLockLock(gLock);
  }
  IOLockUnlock(gLock);
  usbKick();   // room for the next bulk OUT transfer
  return error;
}

// Data written while the Mac does not have port 1 open is dropped (a `log stream` never blocks).
int puWrite(dev_t, struct uio *uio, int ioflag)
{
  if (!uio_resid(uio)) return 0;
  int error = 0;
  const bool nonblocking = ioflag & IO_NDELAY;
  const auto initial = uio_resid(uio);
  IOLockLock(gLock);
  const uint64_t session = gPipeSession;
  while (gPipeWriter) {
    if (nonblocking) { IOLockUnlock(gLock); return EWOULDBLOCK; }
    error = msleep(&gPipeWriter, IOLockGetMachLock(gLock), PZERO | PCATCH, "pianousb", nullptr);
    if (error) { IOLockUnlock(gLock); return error; }
  }
  gPipeWriter = true;
  while (!error && uio_resid(uio) > 0) {
    uint8_t tmp[512];
    const bool active = (gLines[kPortPipe] & 1) && session == gPipeSession;
    const uint32_t room = active ? gTx[kPortPipe].space() : uint32_t(sizeof tmp);
    if (!room) {
      if (nonblocking) {
        if (uio_resid(uio) == initial) error = EWOULDBLOCK;
        break;
      }
      error = msleep(&gTx[kPortPipe], IOLockGetMachLock(gLock), PZERO | PCATCH, "pianousb", nullptr);
      continue;
    }
    const uint32_t cap = room < sizeof tmp ? room : uint32_t(sizeof tmp);
    const auto residue = uio_resid(uio);
    const uint32_t n = residue < user_ssize_t(cap) ? uint32_t(residue) : cap;
    // The writer slot reserves the space even if copying faults. The USB
    // thread may drain or invalidate the session while the lock is open.
    IOLockUnlock(gLock);
    error = uiomove(reinterpret_cast<char *>(tmp), int(n), uio);
    IOLockLock(gLock);
    const uint32_t copied = uint32_t(residue - uio_resid(uio));
    if (!active || session != gPipeSession) gTx[kPortPipe].dropped += copied;
    else if (copied) { gTx[kPortPipe].put(tmp, copied); usbKick(); }
  }
  gPipeWriter = false;
  IOLockUnlock(gLock);
  wakeup(&gPipeWriter);
  selwakeup(&gSelWrite);
  return error;
}

// select() and (the cdevsw being kqueue-capable, shellThread) poll() and kevent: the bytes ready (to read; room to write, a full ring
// when the Mac's end is closed, since writes are then dropped), or 0 with the selinfo recorded. kevent's data is this count.
int puSelect(dev_t, int which, void *wql, struct proc *p)
{
  int ready = 0;
  IOLockLock(gLock);
  if (which == FREAD) {
    if (gRx1.used()) ready = int(gRx1.used()); else selrecord(p, &gSelRead, wql);
  } else if (which == FWRITE) {
    if (!gPipeWriter && !(gLines[kPortPipe] & 1)) ready = int(gTx[kPortPipe].size);
    else if (!gPipeWriter && gTx[kPortPipe].space()) ready = int(gTx[kPortPipe].space());
    else selrecord(p, &gSelWrite, wql);
  }
  IOLockUnlock(gLock);
  return ready;
}

int puIoctl(dev_t, u_long, caddr_t, int, struct proc *) { return ENOTTY; }

const struct cdevsw gCdev = {
  puOpen, puClose, puRead, puWrite, puIoctl, eno_stop, eno_reset, nullptr, puSelect, eno_mmap, eno_strat, eno_getc, eno_putc, 0,
};

void shellThread(void *, wait_result_t)
{
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *bsd = IOService::waitForMatchingService(matching)) bsd->release();
    matching->release();
  }
  gMajor = cdevsw_add(-1, &gCdev);
  if (gMajor < 0) { note("/dev/pianousb: cdevsw_add failed"); return; }
  // poll() is kqueue in XNU, and a character device's knote attaches only when its cdevsw is marked kqueue-capable (spec_kqfilter,
  // filt_specattach: EINVAL, so poll() answers POLLNVAL at once): unmarked, pianousb-shell's poll() loop spun and never read
  // (desk-dev, 2026-11-12). puSelect keeps the contract (a count when ready, selrecord otherwise). The helper uses select() anyway.
  const int kq = cdevsw_setkqueueok(gMajor, &gCdev, 0);
  gDevNode = devfs_make_node(makedev(uint32_t(gMajor), 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "pianousb");
  note("/dev/pianousb %s (major %d): port 1 is the user pipe; select%s", gDevNode ? "created" : "NOT created", gMajor,
       kq == 0 ? ", poll and kqueue" : " only (cdevsw_setkqueueok refused)");
}

struct DmaCacheOps {
  void cacheLine(CacheOp op, uintptr_t at)
  {
    if (op == CacheOp::clean) __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    else __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
  }
  void cacheBarrier() { __asm__ volatile("dsb ish" ::: "memory"); }
  void uncachedBarrier() { dsb(); }
};

uint32_t dmaCacheLine()
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  return 4u << ((ctr >> 16) & 15);
}

// ------------------------------------------------------------------------------------------------------- the gadget's Hal
struct KernelHal {
  uint32_t rd(uint32_t off) { return coreRd(off); }
  void wr(uint32_t off, uint32_t v) { coreWr(off, v); }
  void barrier() { dsb(); }
  void udelay(unsigned us)
  {
    if (us >= 1000) IOSleep(us / 1000);
    else IODelay(us);
  }
  uint64_t nowUs() { return nowNs() / 1000; }
  uint8_t *dma() { return gDmaVa; }
  uint64_t dmaPhys() { return gDmaPa; }
  void dmaPublish(uint32_t off, uint32_t len)
  {
    DmaCacheOps ops;
    syncDma(ops, CacheOp::clean, uintptr_t(gDmaVa) + off, len, gDmaCacheLine, gDmaCached);
  }
  void dmaAcquire(uint32_t off, uint32_t len)
  {
    DmaCacheOps ops;
    syncDma(ops, CacheOp::cleanInvalidate, uintptr_t(gDmaVa) + off, len, gDmaCacheLine, gDmaCached);
  }
  unsigned txFill(unsigned port, uint8_t *dst, unsigned cap)
  {
    unsigned total = 0;
    IOLockLock(gLock);
    if (gDmaCached) {
      total = gTx[port].get(dst, cap);
    } else {
      uint8_t tmp[512];
      while (total < cap && gTx[port].used()) {
        const uint32_t n = gTx[port].get(tmp, cap - total < sizeof tmp ? cap - total : uint32_t(sizeof tmp));
        for (uint32_t i = 0; i < n; ++i) dst[total + i] = tmp[i];
        total += n;
      }
    }
    IOLockUnlock(gLock);
    if (port == 1 && total) {
      wakeup(&gTx[1]);
      selwakeup(&gSelWrite);
    }
    return total;
  }
  unsigned rxSpace(unsigned port)
  {
    if (port == kPortConsole) return 1u << 20;
    IOLockLock(gLock);
    const unsigned n = port == kPortInput ? gRx2.space() : gRx1.space();
    IOLockUnlock(gLock);
    return n;
  }
  void rxData(unsigned port, const uint8_t *src, unsigned len)
  {
    if (gDmaCached) {
      deliverRx(port, src, len);
    } else {
      for (unsigned at = 0; at < len;) {
        uint8_t tmp[512];
        const unsigned n = len - at < sizeof tmp ? len - at : unsigned(sizeof tmp);
        for (unsigned i = 0; i < n; ++i) tmp[i] = src[at + i];
        at += n;
        deliverRx(port, tmp, n);
      }
    }
    if (port == kPortPipe) {
      wakeup(&gRx1);
      selwakeup(&gSelRead);
    }
  }
  void deliverRx(unsigned port, const uint8_t *src, unsigned len)
  {
    if (port == kPortConsole) { consoleInput(src, len); return; }
    IOLockLock(gLock);
    if (port == kPortInput && (gLines[port] & 1)) {
      gRx2.put(src, len);
      IOLockWakeup(gLock, &gRx2, false);
    } else if (port == kPortPipe && gUserOpen && (gLines[port] & 1)) {
      gRx1.put(src, len);
    }
    IOLockUnlock(gLock);
  }
  void lineState(unsigned port, uint16_t state)
  {
    const uint16_t previous = gLines[port];
    const bool opened = (state & 1) && !(previous & 1), closed = !(state & 1) && (previous & 1);
    IOLockLock(gLock);
    if (port == kPortConsole && closed) consoleClosed();   // before the queue is dropped: its bytes are sent again next time
    gLines[port] = state;
    if (port == kPortPipe && opened) ++gPipeSession;
    if (opened || !(state & 1)) gTx[port].clear();
    if (!(state & 1)) {
      if (port == kPortConsole) {
        gEditLen = 0;
        gLineReady = false;
      } else if (port == kPortPipe) {
        ++gPipeSession;
        gRx1.clear();
      } else if (closed) {
        ++gHidSession;
        gRx2.clear();
        gHidReleaseWanted = true;
        IOLockWakeup(gLock, &gRx2, false);
      }
    }
    IOLockUnlock(gLock);
    if (state != previous) note("port %u %s (DTR/RTS %x)", port, state & 1 ? "opened" : "closed", state);
    if (port == kPortConsole && opened) {
      // The boot's first session replays the retained log (piano-usb-replay=1, the default; 2: every session does); a later one
      // resumes where the last stopped, so a host that reconnects gets each line once (desk1, usb-device-debug.md section 18).
      const LogCursor::Start how = gLog.ok ? gLog.cur.open(gArgs.replay != 0, gArgs.replay == 2) : LogCursor::Start::now;
      if (how == LogCursor::Start::resume)
        cnotice("\nPianoDwc3: piano kernel console on USB (piano-usb=%u), session %u: the log resumes where the last session stopped "
                "(%llu bytes; a few lines may repeat). Type 'help'.\n", gArgs.level, gLog.cur.sessions,
                (unsigned long long)gLog.cur.behind());
      else
        cnotice("\nPianoDwc3: piano kernel console on USB (piano-usb=%u)%s. Type 'help'.\n", gArgs.level,
                how == LogCursor::Start::replay ? "; the retained boot log follows" : "");
      __atomic_store_n(&gLive, true, __ATOMIC_RELEASE);
    }
    if (port == kPortPipe) {
      wakeup(&gTx[1]);
      selwakeup(&gSelWrite);
      if (opened && !gArgs.shell) {
        static const char msg[] = "PianoDwc3: port 1 is the user pipe; boot with piano-usb-shell=1 to get /dev/pianousb\r\n";
        IOLockLock(gLock);
        gTx[1].put(reinterpret_cast<const uint8_t *>(msg), sizeof msg - 1);
        IOLockUnlock(gLock);
      }
    }
  }
  // The network function (piano-usb-net=1): PianoUsbNet.cpp's queues and link.
  unsigned netTxNext(uint8_t *dst, unsigned room) { return pianonet::txNext(dst, room); }
  unsigned netRxSpace() { return pianonet::rxSpace(); }
  bool netRxFrame(const uint8_t *src, unsigned len) { return pianonet::rxFrame(src, len); }
  void netRxDone() { pianonet::rxDone(); }
  void netLink(bool up, uint32_t bitsPerSecond)
  {
    pianonet::link(up, bitsPerSecond);
    note("net: the Mac %s the NCM data interface", up ? "selected" : "left");
  }
  __attribute__((format(printf, 2, 3))) void note(const char *fmt, ...)
  {
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    noteLater(line);
  }
};
KernelHal gHal;
Gadget<KernelHal> gGadget;
bool gRunning;

// Port 0 closed (the host closed it, a bus reset, a cold restart): what had not reached the host (queued for the port, or in its
// bulk IN) is sent again when it opens next; '\r's and the monitor's own lines in the queue make it a little more, never less.
// Called on the USB thread with gLock held.
void consoleClosed()
{
  if (!gLog.ok) return;
  piano_usb_log_select(false, gLog.msgbuf);
  gLog.cur.close(uint64_t(gTx[0].used()) + gGadget.takeInUnconfirmed(kPortConsole));
}

// ------------------------------------------------------------------------------------------------------- hardware: probe
// The GCC pages this driver reads: the USB block 0x39000, the USB3 PHY's 0x50000, the M31's BCR 0x12000, GPLL0 at 0 and the vote
// words at 0x52000 (the cold start; the vote word only under PianoA830's lock, UsbCold.h).
uint32_t gcc(uint32_t off)
{
  if (off >= 0x39000 && off < 0x3a000) return rd32(gGccUsb.va + (off - 0x39000));
  if (off >= 0x50000 && off < 0x51000) return rd32(gGccPhy.va + (off - 0x50000));
  if (off >= 0x12000 && off < 0x13000) return rd32(gGccQusb.va + (off - 0x12000));
  if (off < 0x1000 && gGccPll.va) return rd32(gGccPll.va + off);
  if (off >= 0x52000 && off < 0x53000 && gGccVote.va) return rd32(gGccVote.va + (off - 0x52000));
  return 0xdeadbeef;
}
void gccWrite(uint32_t off, uint32_t v)
{
  if (off >= 0x39000 && off < 0x3a000) wr32(gGccUsb.va + (off - 0x39000), v);
  else if (off >= 0x50000 && off < 0x51000) wr32(gGccPhy.va + (off - 0x50000), v);
  else if (off >= 0x12000 && off < 0x13000) wr32(gGccQusb.va + (off - 0x12000), v);
  else if (off >= 0x52000 && off < 0x53000 && gGccVote.va) wr32(gGccVote.va + (off - 0x52000), v);
  dsb();
}

bool clocksOn(uint32_t gdsc, uint32_t master, uint32_t cfgNoc, uint32_t aggre)
{
  using namespace pianohw;
  return (gdsc & kGdscPwrOn) && !(master & kCbcrClkOff) && !(cfgNoc & kCbcrClkOff) && !(aggre & kCbcrClkOff);
}

// The glue's clocks as GCC reads them now (GCC is always readable): the GDSC on and the master and AXI branches running.
bool glueClocked()
{
  using namespace pianohw;
  return clocksOn(gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master), gcc(kGccCfgNocUsb3Axi), gcc(kGccAggreUsb3Axi));
}

// Every QSCRATCH write: to the glue only while awake with its clocks on (UsbSleep.h), else recorded (the last value per register)
// and written after the wake. True when written now.
bool qsWrite(uint32_t offset, uint32_t value)
{
  const bool clocked = glueClocked();
  IOLockLock(gSleepLock);
  const bool now = gSleep.qscratchWrite(offset, value, clocked);
  IOLockUnlock(gSleepLock);
  if (now) {
    wr32(gQs.va + offset, value);
    dsb();
  } else {
    note("QSCRATCH %#x = %08x not written now (%s, glue %s): recorded for the wake", offset, value, sleepStateName(gSleep.state()),
         clocked ? "clocked" : "NOT clocked");
  }
  return now;
}

bool probeClocks()
{
  using namespace pianohw;
  if (!mapRegion(gGccUsb, kGcc + 0x39000, 0x1000) || !mapRegion(gGccPhy, kGcc + 0x50000, 0x1000) ||
      !mapRegion(gGccQusb, kGcc + 0x12000, 0x1000) || !mapRegion(gGccPll, kGcc, 0x1000) || !mapRegion(gGccVote, kGcc + 0x52000, 0x1000) ||
      !mapRegion(gTcsrUsb2, kTcsrUsb2ClkRef, 4) || !mapRegion(gTcsrUsb3, kTcsrUsb3ClkRef, 4)) {
    note("cannot map GCC/TCSR");
    return false;
  }
  const uint32_t gdsc = gcc(kGccUsb30Gdsc), master = gcc(kGccUsb30Master), cfgNoc = gcc(kGccCfgNocUsb3Axi), aggre = gcc(kGccAggreUsb3Axi);
  note("GCC usb30 gdsc %08x bcr %08x master %08x (rcg %08x %08x) sleep %08x mock_utmi %08x (rcg %08x %08x) cfg_noc_axi %08x aggre_axi %08x",
       gdsc, gcc(kGccUsb30Bcr), master, gcc(kGccUsb30MasterRcg), gcc(kGccUsb30MasterRcg + 4), gcc(kGccUsb30Sleep), gcc(kGccUsb30MockUtmi),
       gcc(kGccUsb30MockUtmiRcg), gcc(kGccUsb30MockUtmiRcg + 4), cfgNoc, aggre);
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x qusb2phy bcr %08x; TCSR clkref usb2 %08x usb3 %08x",
       gcc(kGccUsb3PhyGdsc), gcc(kGccUsb3PhyAux), gcc(kGccUsb3PhyComAux), gcc(kGccUsb3PhyPipe), gcc(kGccQusb2PhyBcr), rd32(gTcsrUsb2.va),
       rd32(gTcsrUsb3.va));
  gCoreClocked = clocksOn(gdsc, master, cfgNoc, aggre);
  note("USB core %s", gCoreClocked ? "powered and clocked: registers readable" : "NOT powered/clocked: its registers are not touched");
  return true;
}

void probeCore()
{
  using namespace dwc3;
  using namespace pianohw;
  if (!mapRegion(gDwc, kDwc3, kDwc3Bytes) || !mapRegion(gQs, kQscratch, 0x100)) { note("cannot map the core"); return; }
  auto r = [](uint32_t off) { return coreRd(off); };
  gSnpsId = r(GSNPSID);
  const uint32_t gctl = r(GCTL);   // first: the role rule (coreRd) needs the role before any device register
  note("core GSNPSID %08x GVERSION %08x GVERTYPE %08x GCTL %08x GSTS %08x GUCTL %08x GUCTL1 %08x GSBUSCFG0 %08x GSBUSCFG1 %08x",
       gSnpsId, r(GVERSION), r(GVERTYPE), gctl, r(GSTS), r(GUCTL), r(GUCTL1), r(GSBUSCFG0), r(GSBUSCFG1));
  note("core GHWPARAMS0 %08x 1 %08x 3 %08x 6 %08x 7 %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GDBGLTSSM %08x", r(GHWPARAMS0),
       r(GHWPARAMS1), r(GHWPARAMS3), r(GHWPARAMS6), r(GHWPARAMS7), r(GUSB2PHYCFG), r(GUSB3PIPECTL), r(GDBGLTSSM));
  if (roleOf(gctl) == ROLE_DEVICE)
    note("device DCFG %08x DCTL %08x DSTS %08x (link state %u) DEVTEN %08x DALEPENA %08x GEVNTADR %08x%08x GEVNTSIZ %08x GEVNTCOUNT %08x",
         r(DCFG), r(DCTL), r(DSTS), dstsLinkState(r(DSTS)), r(DEVTEN), r(DALEPENA), r(GEVNTADRHI), r(GEVNTADRLO), r(GEVNTSIZ), r(GEVNTCOUNT));
  else
    note("device registers not read: the core is in the %s role (GCTL %08x); GEVNTADR %08x%08x GEVNTSIZ %08x GEVNTCOUNT %08x",
         cold::roleName(roleOf(gctl)), gctl, r(GEVNTADRHI), r(GEVNTADRLO), r(GEVNTSIZ), r(GEVNTCOUNT));
  note("TX FIFOs %08x %08x %08x %08x %08x, RX FIFO %08x; QSCRATCH general %08x hs_phy %08x ss_phy %08x", r(GTXFIFOSIZ0),
       r(GTXFIFOSIZ0 + 4), r(GTXFIFOSIZ0 + 8), r(GTXFIFOSIZ0 + 12), r(GTXFIFOSIZ0 + 16), r(GRXFIFOSIZ0), rd32(gQs.va + kQsGeneralCfg),
       rd32(gQs.va + kQsHsPhyCtrl), rd32(gQs.va + kQsSsPhyCtrl));
}

void probePhy()
{
  using namespace pianohw;
  if (!mapRegion(gM31, kM31, 0x1000)) return;
  note("M31 eUSB2 PHY [3c] %08x [50 por] %08x [54 common0] %08x [64 hs_ctrl2] %08x [94 override] %08x", rd32(gM31.va + kM31UtmiCtrl0),
       rd32(gM31.va + kM31Por), rd32(gM31.va + kM31Common0), rd32(gM31.va + kM31HsCtrl2), rd32(gM31.va + kM31Override));
}

int spmiApid(uint32_t ppid)
{
  const uint32_t version = rd32(gSpmiCore.va), count = rd32(gSpmiCore.va + 4) & 0x7ffu;
  if (version < 0x70000000u || version >= 0x80000000u || !count || count > 1024) {
    note("SPMI arbiter version %08x, %u peripherals: not the v7 layout, not read", version, count);
    return -1;
  }
  int found = -1;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t map = rd32(gSpmiCore.va + 0x2000 + 4 * i);
    if (((map >> 8) & 0xfffu) == ppid && (found < 0 || (rd32(gSpmiCnfg.va + 4 * i) & 7u) == 0)) found = int(i);
  }
  return found;
}

// One byte over EE 0's observer channel of `apid` (extended read): PianoSpmi.h's transaction under the SPMI lock every kext shares,
// tried again after a failure as SpmiObserver.h's spmiRead.
bool spmiRead(int apid, uint8_t offset, uint8_t *value)
{
  if (apid < 0 || apid >= 1024) return false;
  const uintptr_t ch = gSpmiObs.va + 0x20u * uint32_t(apid);
  return pianospmi::read([ch](uint32_t off) { return rd32(ch + off); }, [ch](uint32_t off, uint32_t v) { wr32(ch + off, v); },
                         [](unsigned us) { IODelay(us); }, offset, value, 1) == pianospmi::Result::ok;
}

void probeRepeater()
{
  using namespace pianohw;
  if (!mapRegion(gSpmiCore, kSpmiCore, 0x3000) || !mapRegion(gSpmiCnfg, kSpmiCnfg, 0x1000) || !mapRegion(gSpmiObs, kSpmiObs, 0x8000)) return;
  const int apid = spmiApid(kRepeaterPpid);
  uint8_t status = 0, enable = 0;
  if (apid < 0 || !spmiRead(apid, kRepeaterStatus, &status) || !spmiRead(apid, kRepeaterEnable, &enable)) {
    note("eUSB2 repeater (SID 7, 0xfd00): not read (APID %d)", apid);
    return;
  }
  note("eUSB2 repeater (SID 7 APID %d): status [fd08] %02x enable [fd46] %02x (%s)", apid, status, enable,
       (status & 0x80) && (enable & 0x80) ? "ready and enabled" : "NOT ready/enabled");
}

uint32_t smmuRead(uint32_t off) { return rd32(gSmmu.va + off); }

SmmuPlan probeSmmu()
{
  using namespace pianohw;
  SmmuPlan p;
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) { p.error = "cannot map the SMMU"; return p; }
  p = planSmmuStream(kUsbStream, kSmmuBytes, smmuRead);
  note("SMMU stream %#x: groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x; bank sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       kUsbStream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar, p.cba2r,
       p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
  return p;
}

// Only this kext initializes SID 0x40 when the shared-domain experiment is on.
// Host borrowers cannot request initialization or a bypass replacement.
pianousb::DomainOwner gDomain;
uint32_t gHandoffReleases, gHandoffReclaims;
pianousbhost::IdentityPlan gIdentity;
pianousbhost::IdentityTxn gIdentityTx;
IOBufferMemoryDescriptor *gIdentityTable;
smmudram::Map gDram;   // what the table maps: the memory XNU manages
uint64_t gIdentityPa;
bool gIdentityQuiesced;
volatile uint32_t gDomainConfigured, gDomainNet;
void identityAudit(uint32_t off, uint32_t want, uint32_t got, uint32_t mask)
{
  note("usb-a2b S1 off %x want %08x got %08x mask %08x mismatch %08x", off, want, got, mask, (want ^ got) & mask);
}
bool identityVerify()
{
  using namespace pianousbhost;
  if (!gDomain.borrow()) return false;
  bool ok = verifySmmuIdentity(gIdentity, gIdentityPa, smmuRead, [](uint32_t, uint32_t, uint32_t, uint32_t) {});
  ok &= smmuRead(0x800 + 4 * gIdentity.slot) == (0x80000000u | pianohw::kUsbStream);
  ok &= (smmuRead(0xc00 + 4 * gIdentity.slot) & kS2crFields) == gIdentity.bank;
  uint64_t stamp = 0;
  if (!ok || identityOwners(gIdentity, smmuRead, stamp)) return false;
  return !(smmuRead(gIdentity.cb() + kCbFsr) & kFsrFaults);
}
// A DMA fault while the controller was lent: reported and cleared as Linux's arm_smmu_context_fault does
// (drivers/iommu/arm/arm-smmu/arm-smmu.c), so the domain verifies again for the device role.
void clearLoanFault()
{
  using namespace pianousbhost;
  if (!gDomain.borrow()) return;
  const uint32_t cb = gIdentity.cb(), fsr = smmuRead(cb + kCbFsr);
  if (!(fsr & kFsrFaults)) return;
  note("hand-off: reclaim %u: SMMU context fault during the loan: FSR %08x FAR %08x%08x FSYNR0 %08x (cleared)", gHandoffReclaims, fsr,
       smmuRead(cb + kCbFar + 4), smmuRead(cb + kCbFar), smmuRead(cb + kCbFsynr0));
  clearSmmuContextFault(cb, fsr, [](uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); });
}
bool identitySetup()
{
  using namespace pianousbhost;
  if (!gDomain.begin()) return gDomain.borrow();
  const auto fail = [] { gDomain.finish(false, gIdentityTx.held); return false; };
  // CPU MMIO and TLB maintenance need the same powered bus window as takeover.
  if (!gCoreClocked || !gDwc.va || !glueClocked() || !mapRegion(gSmmu, pianohw::kSmmu, pianohw::kSmmuBytes)) return fail();
  if (((rd32(gDwc.va + dwc3::GCTL) >> 12) & 3) != 2) return fail();
  wr32(gDwc.va + dwc3::DCTL, rd32(gDwc.va + dwc3::DCTL) & ~(dwc3::DCTL_RUN_STOP | dwc3::DCTL_ULSTCHNGREQ_MASK));
  dsb();
  unsigned waited = 0;
  while (!(rd32(gDwc.va + dwc3::DSTS) & dwc3::DSTS_DEVCTRLHLT) && waited++ < 1000) IODelay(100);
  if (!(rd32(gDwc.va + dwc3::DSTS) & dwc3::DSTS_DEVCTRLHLT)) { note("usb-a2b domain: device halt failed; no SMMU writes"); return fail(); }
  gIdentityQuiesced = true;
  gIdentity = planSmmuIdentity(pianohw::kUsbStream, pianohw::kSmmuBytes, smmuRead);
  note("usb-a2b domain: owner PianoDwc3 idr %08x/%08x/%08x scr0 %08x slot %u bank %u ASID %u old %08x/%08x",
       gIdentity.idr0, gIdentity.idr1, gIdentity.idr2, gIdentity.scr0, gIdentity.slot, gIdentity.bank, gIdentity.asid, gIdentity.smr, gIdentity.s2cr);
  if (gIdentity.error) { note("usb-a2b domain: %s", gIdentity.error); return fail(); }
  for (unsigned i = 0; i < 12; ++i) note("usb-a2b baseline off %x value %08x", identityWord(gIdentity, i), gIdentity.baseline[i]);
  smmudram::collectXnu(gDram);
  const unsigned pages = smmudram::buildTables(gDram, nullptr, 0, ~0u);
  if (!pages) { note("usb-a2b domain: no stage-1 tables for the memory map (%u runs, overflow %u)", gDram.count, gDram.overflow); return fail(); }
  const IOByteCount bytes = pages * smmudram::kPage;
  gIdentityTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
      IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x0000000ffffff000ull);
  if (!gIdentityTable || gIdentityTable->prepare() != kIOReturnSuccess) return fail();
  IOByteCount contiguous = 0;
  gIdentityPa = gIdentityTable->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  auto *table = static_cast<uint64_t *>(gIdentityTable->getBytesNoCopy());
  if (!table || contiguous < bytes || (gIdentityPa & 4095) || smmudram::buildTables(gDram, table, gIdentityPa, pages) != pages) return fail();
  for (unsigned off = 0; off < bytes; off += 64) __asm__ volatile("dc civac, %0" :: "r"(reinterpret_cast<uint8_t *>(table) + off) : "memory");
  dsb();
  const auto wr = [](uint32_t o, uint32_t v) { wr32(gSmmu.va + o, v); dsb(); };
  const uint64_t start = nowNs();
  const char *failure = applySmmuIdentity(gIdentity, pianohw::kUsbStream, gIdentityPa, smmuRead, wr,
      [start] { return nowNs() - start >= 100000000ull; }, gIdentityTx, identityAudit);
  if (failure) {
    const uint64_t end = nowNs() + 100000000ull;
    const bool safe = unwindSmmuIdentity(gIdentity, smmuRead, wr, [end] { return nowNs() >= end; }, gIdentityTx);
    note("usb-a2b domain FAILED: %s unwind %u DMA pinned %u", failure, safe, gIdentityTx.held);
    // Retain even an unused table until reboot: no DMA-after-free on uncertain teardown.
    return fail();
  }
  gDomain.finish(true, false);
  const uint32_t fsr = smmuRead(gIdentity.cb() + kCbFsr);
  note("usb-a2b domain READY owner PianoDwc3 table %#llx pages %u mapped-mib %llu runs %u ASID %u PASize 36 sync-us %llu fsr %08x fault_bits %08x",
       gIdentityPa, pages, gDram.bytes() >> 20, gDram.count, gIdentity.asid, (nowNs() - start) / 1000, fsr, fsr & kFsrFaults);
  if (identityVerify()) return true;
  const uint64_t end = nowNs() + 100000000ull;
  const bool safe = unwindSmmuIdentity(gIdentity, smmuRead, wr, [end] { return nowNs() >= end; }, gIdentityTx);
  note("usb-a2b domain post-commit validation failed unwind %u", safe);
  return fail();
}

bool smmuSetup()
{
  const SmmuPlan p = probeSmmu();
  if (p.error) return false;
  const uint64_t deadline = nowNs() + 100000000ull;
  const char *failure = applySmmuStream(p, pianohw::kUsbStream, smmuRead,
                                        [](uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); },
                                        [deadline] { return nowNs() >= deadline; });
  note("SMMU stream %#x: %s (slot %u: smr %08x s2cr %08x)", pianohw::kUsbStream, failure ? failure : p.keep ? "left as it was" : "bypass set",
       p.slot, smmuRead(0x800 + 4 * p.slot), smmuRead(0xc00 + 4 * p.slot));
  return failure == nullptr;
}

// ---------------------------------------------------------------------------------------------------- hardware: takeover
bool waitGcc(uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
  for (unsigned i = 0; i < us / 10; ++i) {
    if ((gcc(off) & mask) == want) return true;
    IODelay(10);
  }
  return (gcc(off) & mask) == want;
}

// piano-usb=3: the controller's power domain and branch clocks, as the firmware leaves them for its own use (no RCG change).
bool enableClocks()
{
  using namespace pianohw;
  uint32_t v = gcc(kGccUsb30Gdsc);
  if (!(v & kGdscPwrOn)) {
    gccWrite(kGccUsb30Gdsc, (v & ~kGdscSwCollapse) | 1u << 11);   // SW_COLLAPSE off, RETAIN_FF on
    if (!waitGcc(kGccUsb30Gdsc, kGdscPwrOn, kGdscPwrOn, 100000)) { note("usb30 GDSC does not power on (%08x)", gcc(kGccUsb30Gdsc)); return false; }
  }
  static const uint32_t branches[] = {kGccCfgNocUsb3Axi, kGccAggreUsb3Axi, kGccUsb30Master, kGccUsb30Sleep, kGccUsb30MockUtmi};
  for (uint32_t b : branches) {
    v = gcc(b);
    if (!(v & kCbcrClkOff)) continue;
    gccWrite(b, v | kCbcrClkEnable);
    if (!waitGcc(b, kCbcrClkOff, 0, 10000)) { note("GCC branch %#x stays off (%08x)", b, gcc(b)); return false; }
  }
  if (!(rd32(gTcsrUsb2.va) & 1u)) { wr32(gTcsrUsb2.va, rd32(gTcsrUsb2.va) | 1u); dsb(); }
  note("clocks: GDSC %08x master %08x cfg_noc %08x aggre %08x tcsr usb2 %08x", gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master),
       gcc(kGccCfgNocUsb3Axi), gcc(kGccAggreUsb3Axi), rd32(gTcsrUsb2.va));
  return clocksOn(gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master), gcc(kGccCfgNocUsb3Axi), gcc(kGccAggreUsb3Axi));
}

// piano-usb-phy=1: the eUSB2 PHY reset and Project-SunUEFI's piano init sequence (the controller is halted).
void phyInit()
{
  using namespace pianohw;
  if (!mapRegion(gM31, kM31, 0x1000)) return;
  gccWrite(kGccQusb2PhyBcr, gcc(kGccQusb2PhyBcr) | 1u);
  IODelay(10);
  gccWrite(kGccQusb2PhyBcr, gcc(kGccQusb2PhyBcr) & ~1u);
  IODelay(10);
  for (const RegWrite &w : kM31Init) {
    if (w.offset == kDelay) { IODelay(w.value); continue; }
    wr32(gM31.va + w.offset, w.value);
    dsb();
  }
  probePhy();
}

// dwc3-qcom's UTMI-as-PIPE clock selection (QSCRATCH GENERAL_CFG): the core no longer needs the QMP PHY's PIPE clock.
void selectUtmi()
{
  using namespace pianohw;
  const uintptr_t cfg = gQs.va + kQsGeneralCfg;
  qsWrite(kQsGeneralCfg, rd32(cfg) | kQsPipeUtmiClkDis);
  IODelay(100);
  qsWrite(kQsGeneralCfg, rd32(cfg) | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw);
  IODelay(100);
  qsWrite(kQsGeneralCfg, rd32(cfg) & ~kQsPipeUtmiClkDis);
  note("QSCRATCH general %08x: UTMI clock as PIPE clock", rd32(cfg));
}

// The Qualcomm glue's VBUS/session override: without it the core sees no attach (Project-SunUEFI test 65 on piano). It follows the
// USB-C port (UsbcPresence.h UsbcFollow): written by every takeover and at each change, SS then HS.
bool sessionValid(bool on)
{
  using namespace pianohw;
  static_assert(kSessionHsBits == (kQsUtmiOtgVbusValid | kQsSwSessvldSel) && kSessionSsBits == kQsLane0PwrPresent, "the override bits");
  const uintptr_t hs = gQs.va + kQsHsPhyCtrl, ss = gQs.va + kQsSsPhyCtrl;
  const SessionWords want = sessionWords(rd32(hs), rd32(ss), on);
  qsWrite(kQsSsPhyCtrl, want.ss);
  qsWrite(kQsHsPhyCtrl, want.hs);
  note("QSCRATCH session%s: hs_phy %08x ss_phy %08x", on ? "" : " off", rd32(hs), rd32(ss));
  return rd32(hs) == want.hs && rd32(ss) == want.ss;
}

bool dmaAlloc()
{
  if (gDmaVa) return true;
  auto *dma = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
      IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
      IOOptionBits(kIOMemoryMapperNone), Layout::kBytes, 0x1000);
  if (!dma) return false;
  IOByteCount contiguous = 0;
  const uint64_t pa = dma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  auto *initial = static_cast<uint8_t *>(dma->getBytesNoCopy());
  if (!pa || (pa & 0xfff) || contiguous < Layout::kBytes || !initial ||
      (gArgs.smmu == 2 && (!identityVerify() || !gDram.covers(pa, Layout::kBytes)))) {
    dma->release();
    return false;
  }

  const uint32_t line = dmaCacheLine();
  bool cached = useCachedDma(gArgs.smmu, gArgs.cachedDma, line);
  IOMemoryMap *map = cached ? dma->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache) : nullptr;
  if (map && (!map->getVirtualAddress() || (map->getVirtualAddress() & (kDmaIsolation - 1)))) {
    map->release();
    map = nullptr;
  }
  DmaCacheOps ops;
  if (map) {
    const uintptr_t va = map->getVirtualAddress();
    bzero(reinterpret_cast<void *>(va), Layout::kBytes);
    syncDma(ops, CacheOp::clean, va, Layout::kBytes, line, true);
  } else {
    cached = false;
    // Drop the original cacheable alias before the WC mapping takes over.
    bzero(initial, Layout::kBytes);
    syncDma(ops, CacheOp::cleanInvalidate, uintptr_t(initial), Layout::kBytes, line, true);
    map = dma->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
  }
  if (!map || !map->getVirtualAddress()) {
    if (map) map->release();
    dma->release();
    return false;
  }
  gDma = dma;   // the arena stays pinned across resets, sleep and host loans
  gDmaMap = map;
  gDmaPa = pa;
  gDmaVa = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
  gDmaCacheLine = line;
  gDmaCached = cached;
  note("DMA region %#llx (+%#x), %s CPU mapping %p (cache line %u bytes)", pa, Layout::kBytes,
       cached ? "cacheable" : "write-combine", gDmaVa, line);
  return true;
}

// ------------------------------------------------------------------------------------ the cold start's kernel side (UsbCold.h)
// The lock words are PianoA830's (above); this kext's tag in both is "DWC3". The GCC vote lock: 10 us steps, at most 50 ms, a holder
// that keeps it longer does not stop the vote (the bit is only ever set; PianoTouch's and PianoWifi's rule). The DRV-2 lock: 10 us
// steps, at most 2 s, then nothing is sent (PianoKeyboard's and PianoBluetooth's rule).
constexpr uint32_t kLockTag = 0x44574333;   // "DWC3"
bool lockTake(volatile uint32_t *word, uint32_t steps, uint32_t *waits)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kLockTag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(10);
  }
}
void lockGive(volatile uint32_t *word)
{
  uint32_t expected = kLockTag;
  __atomic_compare_exchange_n(word, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The rails' RPMh addresses (cmd-db, read once); one VRM request a vote through the kernel (PianoBluetooth's vrmSend, BtRpmh.h).
uint32_t gRailAddr[cold::kRails];
bool gCmdDbTried, gCmdDbOk;

bool coldCmdDb()
{
  using namespace pianohw;
  if (gCmdDbTried) return gCmdDbOk;
  gCmdDbTried = true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  Region db = {};
  if (!copy || !mapRegion(db, kCmdDb, kCmdDbBytes)) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cold: cmd-db: cannot map %#llx or allocate its copy: no rail can be voted", (unsigned long long)kCmdDb);
    return false;
  }
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(db.va + i);
    memcpy(copy + i, &w, 4);
  }
  db.map->release();
  gCmdDbOk = true;
  char line[200];
  size_t n = 0;
  for (unsigned i = 0; i < cold::kRails && n < sizeof line; ++i) {
    const int rc = pianokeyboard::cmdDbFind(copy, kCmdDbBytes, cold::kRailTable[i].cmdDb, &gRailAddr[i]);
    if (rc) gRailAddr[i] = 0;
    gCmdDbOk = gCmdDbOk && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", cold::kRailTable[i].cmdDb, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", cold::kRailTable[i].cmdDb, gRailAddr[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cold: cmd-db: %s", line);
  return gCmdDbOk;
}

// One rail: enable = mode 7 (high power), the set point, enable 1 (PianoKeyboard's order); else enable 0 only (the test hook).
int coldRailVote(unsigned i, uint16_t mv, bool enable)
{
  if (i >= cold::kRails) return -22;
  if (!coldCmdDb() && !gRailAddr[i]) return -19;
  if (!gRailAddr[i]) return -19;
  const PianoWcnVrmCmd on[3] = {{PianoWcnVrmMode, PianoWcnVrmModeNpm}, {PianoWcnVrmVoltage, mv}, {PianoWcnVrmEnable, 1}};
  const PianoWcnVrmCmd off[1] = {{PianoWcnVrmEnable, 0}};
  const int rc = pianobt::vrmSend(gRailAddr[i], enable ? on : off, enable ? 3 : 1);
  note("cold: rsc: %s (%#x) %s: %s (%d)", cold::kRailTable[i].cmdDb, gRailAddr[i],
       enable ? "mode 7, set point, enable 1" : "enable 0", pianoRpmhResult(rc), rc);
  return rc;
}

// SPMI for the cold start: the APIDs found once (EE 0's entry preferred), reads through the observer channel (spmiRead above), one
// write channel (the repeater's) mapped on first use. piano-usb-spmi=0: nothing (-2).
struct ApidEntry { uint16_t ppid; int apid; };
ApidEntry gApids[12];
unsigned gApidCount;
Region gChnl;
int gChnlApid = -1;

bool coldSpmiMapped()
{
  using namespace pianohw;
  return mapRegion(gSpmiCore, kSpmiCore, 0x3000) && mapRegion(gSpmiCnfg, kSpmiCnfg, 0x1000) && mapRegion(gSpmiObs, kSpmiObs, 0x8000);
}
int coldApid(uint16_t ppid)
{
  for (unsigned i = 0; i < gApidCount; ++i)
    if (gApids[i].ppid == ppid) return gApids[i].apid;
  if (!coldSpmiMapped()) return -19;
  const uint32_t version = rd32(gSpmiCore.va), count = rd32(gSpmiCore.va + 4) & 0x7ffu;
  int found = -1;
  if (version >= 0x70000000u && version < 0x80000000u && count && count <= 1024)
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t map = rd32(gSpmiCore.va + 0x2000 + 4 * i);
      if (map && ((map >> 8) & 0xfffu) == ppid && (found < 0 || (rd32(gSpmiCnfg.va + 4 * i) & 7u) == 0)) found = int(i);
    }
  if (gApidCount < sizeof gApids / sizeof gApids[0]) gApids[gApidCount++] = {ppid, found};
  return found;
}
int coldSpmiRead(uint16_t ppid, uint8_t reg, uint8_t *v)
{
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  if (apid < 0) return -19;
  return spmiRead(apid, reg, v) ? 0 : -5;
}
int coldSpmiOwner(uint16_t ppid)
{
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  return apid < 0 ? -1 : int(rd32(gSpmiCnfg.va + 4 * uint32_t(apid)) & 7u);
}
int coldSpmiWrite(uint16_t ppid, uint8_t reg, uint8_t v)
{
  using namespace pianohw;
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  if (apid < 0) return -19;
  if (coldSpmiOwner(ppid) != 0) return -1;
  if (gChnlApid != apid) {
    if (gChnl.map) gChnl.map->release();
    gChnl = {};
    gChnlApid = -1;
    if (!mapRegion(gChnl, kSpmiChnl + uint64_t(kSpmiChnlStride) * uint32_t(apid), 0x20)) return -12;
    gChnlApid = apid;
  }
  // One byte (opcode 0, extended write): PianoSpmi.h's transaction under the SPMI lock every kext shares.
  const uintptr_t c = gChnl.va;
  const pianospmi::Result r = pianospmi::write([c](uint32_t off) { return rd32(c + off); },
                                               [c](uint32_t off, uint32_t value) {
                                                 wr32(c + off, value);
                                                 if (off == pianospmi::kCmd) dsb();
                                               },
                                               [](unsigned us) { IODelay(us); }, reg, &v, 1);
  return r == pianospmi::Result::ok ? 0 : r == pianospmi::Result::error ? -5 : -60;
}

// The PMIC's Type-C block (ChargerPmic.h's discovery), read only, and only where no other kext reads it: one observer channel serves
// one reader at a time, and PianoPower (any level) and PianoUsbHost read this block themselves.
uint32_t coldIoRd(void *, pianopower::Window w, uint32_t off)
{
  return rd32((w == pianopower::Window::core ? gSpmiCore.va : w == pianopower::Window::cnfg ? gSpmiCnfg.va : gSpmiObs.va) + off);
}
void coldIoWr(void *, pianopower::Window w, uint32_t off, uint32_t v)
{
  if (w == pianopower::Window::obsv) wr32(gSpmiObs.va + off, v);
}
void coldIoDelay(void *, unsigned us) { IODelay(us); }

cold::TypeC coldTypec()
{
  cold::TypeC t;
  if (!gArgs.spmi || bootArg("piano-power", pianoboot::kDefaultPowerLevel) || bootArg("piano-usbhost", pianoboot::kDefaultUsbHostLevel) || !coldSpmiMapped()) return t;
  const pianopower::Io io = {nullptr, coldIoRd, coldIoWr, coldIoDelay};
  const pianopower::Arbiter a = pianopower::spmiArbiter(io);
  if (!a.v7) return t;
  const pianopower::ChargerLayout l = pianopower::discoverCharger(io, a);
  uint8_t v[6] = {};
  if (!l.found || pianopower::spmiRead(io, l.typec.apid, 0x06, v, 6) != pianopower::ReadResult::ok) return t;
  t.snk = v[0];
  t.src = v[2];
  t.misc = v[5];
  (void)pianopower::spmiRead(io, l.typec.apid, 0x44, &t.mode, 1);
  t.read = true;
  return t;
}

// UsbCold.h's Hal. Before RUN_STOP its lines go straight to IOLog (as the takeover's); the USB thread is the only caller (and start()
// at piano-usb=1, read only).
using ColdTypeC = cold::TypeC;
struct ColdHal {
  uint32_t gcc(uint32_t off) { return ::gcc(off); }
  void gccWrite(uint32_t off, uint32_t v) { ::gccWrite(off, v); }
  uint32_t tcsr() { return rd32(gTcsrUsb2.va); }
  void tcsrWrite(uint32_t v)
  {
    wr32(gTcsrUsb2.va, v);
    dsb();
  }
  uint32_t core(uint32_t off) { return coreRd(off); }
  void coreWrite(uint32_t off, uint32_t v)
  {
    coreWr(off, v);
    dsb();
  }
  uint32_t m31(uint32_t off) { return rd32(gM31.va + off); }
  void m31Write(uint32_t off, uint32_t v)
  {
    wr32(gM31.va + off, v);
    dsb();
  }
  uint32_t qs(uint32_t off) { return rd32(gQs.va + off); }
  bool qsWrite(uint32_t off, uint32_t v) { return ::qsWrite(off, v); }
  int spmiRead(uint16_t ppid, uint8_t reg, uint8_t *v) { return coldSpmiRead(ppid, reg, v); }
  int spmiWrite(uint16_t ppid, uint8_t reg, uint8_t v) { return coldSpmiWrite(ppid, reg, v); }
  int spmiOwner(uint16_t ppid) { return coldSpmiOwner(ppid); }
  int railVote(unsigned rail, uint16_t mv, bool enable) { return coldRailVote(rail, mv, enable); }
  bool voteLock(bool take)
  {
    if (!take) {
      lockGive(&sm8750_gcc_vote_owner);
      return true;
    }
    uint32_t waits = 0;
    if (lockTake(&sm8750_gcc_vote_owner, 5000, &waits)) return true;
    note("cold: the GCC vote lock stayed held by %#x for 50 ms: GPLL0's vote bit is set anyway (only ever set)",
         __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
    return false;
  }
  bool gpio61(uint32_t *cfg, uint32_t *io)
  {
    if (!mapRegion(gTlmm61, pianohw::kTlmmGpio61, 8)) return false;
    *cfg = rd32(gTlmm61.va);
    *io = rd32(gTlmm61.va + 4);
    return true;
  }
  ColdTypeC typec() { return coldTypec(); }
  void udelay(unsigned us)
  {
    if (us >= 1000) IOSleep(us / 1000);
    else IODelay(us);
  }
  void cold(int step) { piano_dwc3_cold = step; }
  __attribute__((format(printf, 2, 3))) void note(const char *fmt, ...)
  {
    va_list ap;
    va_start(ap, fmt);
    pianolog::vlogf("PianoDwc3: ", fmt, ap);
    va_end(ap);
  }
};

// Every register block the cold start and its inspection may touch, mapped (mapping touches nothing).
bool coldMap()
{
  using namespace pianohw;
  return gGccUsb.va && gTcsrUsb2.va && mapRegion(gDwc, kDwc3, kDwc3Bytes) && mapRegion(gQs, kQscratch, 0x100) && mapRegion(gM31, kM31, 0x1000);
}

// What the cold start saw and did this boot (the monitor's `usb`).
cold::Watch gWatch;
cold::Result gColdLast;
uint32_t gColdReasons;
bool gColdRan;

// The test hook (if any), the inherited state read and reported, the decision: true = the cold start.
bool coldDecide(uint32_t sim)
{
  ColdHal h;
  if (!coldMap()) {
    note("cold: cannot map the USB blocks: the inherited state is taken as it is");
    return false;
  }
  if (sim) cold::simulate(h, sim);
  const cold::Inherited s = cold::inspect(h, gArgs.spmi != 0, (sim & cold::kSimRails) != 0);
  gColdReasons = cold::report(h, s, gArgs.cold, gArgs.spmi != 0);
  return gArgs.cold == cold::Mode::always || (gArgs.cold == cold::Mode::automatic && gColdReasons);
}

uint32_t gLastDsts = ~0u;

// The USB thread owns the recovery budget. The monitor reports it alongside the gadget counters.
UsbRecovery gRecovery;

// ------------------------------------------------------------------------- the USB-C port as UCSI confirms it (UsbcPresence.h)
// PianoUsbHost, the port's owner, publishes the word on IOResources and wakes the USB thread at each change; this kext only reads it.
// Until it is published, and without PianoUsbHost, nothing is known and the override is on. The USB thread alone runs the follower,
// between passes, while the gadget owns the controller, and in the takeover (which start() may run before that thread).
UsbcFollow gFollow;

// The port's word, with this thread's wake-up word registered for its next change. False: nothing published.
bool portWord(uint32_t *word)
{
  UsbcPort *const port = UsbcPort::find();
  if (port) port->follow(&piano_usb_wake_generation);
  *word = port ? port->read() : 0;
  return port != nullptr;
}

void followBudgets(uint32_t word, const char *why)
{
  gGadget.portDetached();
  gRecovery.clear();
  gHal.note("USB-C detach %u (UCSI) %s: the reconnect and the controller recovery budgets back", UsbcPresence::detaches(word), why);
}

// One step of the follower. writable: awake, the glue clocked, the controller the gadget's (the caller's pass).
void followPort(bool writable)
{
  if (!gFollow.enabled) return;
  uint32_t word = 0;
  const bool current = portWord(&word);
  // The bus is read (DCTL, DSTS) only when the port's word could end the session now.
  const bool mayEnd = gFollow.on && current &&
      (UsbcPresence::state(word) == UsbcPresence::kEmpty || UsbcPresence::state(word) == UsbcPresence::kPeripheral);
  const bool live = mayEnd && writable && gGadget.hostDrives();
  const uint32_t deferredBefore = gFollow.deferred;
  bool budgets = false;
  const FollowDo d = gFollow.step(current, word, live, writable, nowNs() / 1000, &budgets);
  if (budgets) followBudgets(word, "seen after the port was in use again (or not known): the session is left as it is");
  if (gFollow.deferred != deferredBefore)
    gHal.note("USB-C port %s (UCSI) while a host drives the bus (configured, link ON): not this session's; the override stays",
              UsbcPresence::stateName(word));
  if (d == FollowDo::none) return;
  const bool readback = sessionValid(d == FollowDo::set);
  gFollow.done(d, word, true, &budgets);
  if (d == FollowDo::clear) {
    gHal.note("USB-C port %s (UCSI, detach %u): VBUS/session override cleared (RUN_STOP, events and endpoints left as they are)%s",
              UsbcPresence::stateName(word), UsbcPresence::detaches(word), readback ? "" : "; QSCRATCH readback differs");
    if (budgets) followBudgets(word, "ended the session");
  } else {
    gHal.note("USB-C port %s (UCSI): VBUS/session override set again%s", current ? UsbcPresence::stateName(word) : "not known",
              readback ? "" : "; QSCRATCH readback differs");
  }
}

// The override a takeover writes: by the port too, so that an empty one is not fed again after a wake or a cold start.
bool takeoverSession()
{
  uint32_t word = 0;
  const bool current = gFollow.enabled && portWord(&word);
  const bool on = gFollow.takeOver(current, word, nowNs() / 1000);
  note("USB-C port %s: VBUS/session override %s", UsbcPresence::stateName(word), on ? "on" : "off (no computer or charger on it)");
  return sessionValid(on);
}
unsigned gWedgeTotal;
uint64_t gWedgeSimAtMs;

// coldStart: UsbCold.h's c1..c5 first (power, stop, rails, repeater, M31 PHY), instead of trusting what the firmware left. prepared:
// start() already ran c1 and c2 before the shared identity domain (UsbCold.h prepareIdentityAtBoot): c3..c5 only, while the glue
// still reads clocked (else the whole cold start again).
// restored: the wake brought power, rails, repeater and PHY back already (sleepStep).
bool takeover(bool coldStart, bool prepared = false, bool restored = false)
{
  using namespace dwc3;
  using namespace pianohw;
  stage(10, "takeover: power and clocks");
  if (coldStart) {
    stage(11, "takeover: cold start (piano-usb-cold: power, stop, rails, repeater, M31 PHY)");
    ColdHal h;
    gColdRan = true;
    ++gWatch.colds;
    if (prepared && gColdLast.ok() && coldMap() && glueClocked()) cold::finishColdStart(h, gArgs.coldSteps, gColdLast);
    else gColdLast = coldMap() ? cold::coldStart(h, gArgs.coldSteps) : cold::Result{};
    if (!gColdLast.ok() || !coldMap()) { stage(-11, "takeover: the cold start (its 'cold cN FAILED' line names the step)"); return false; }
    gCoreClocked = true;
    gSnpsId = 0;   // read again below
  } else {
    // The glue's clocks as GCC reads them now (a test hook or a hand-off may have changed them since the probe).
    gCoreClocked = glueClocked();
    if (!gCoreClocked && gArgs.level >= 3) gCoreClocked = enableClocks();
  }
  if (!gCoreClocked) { stage(-10, "takeover: the core is not powered/clocked (piano-usb=3 switches GDSC and clocks on)"); return false; }
  if (!gSnpsId) probeCore();
  const uint32_t ip = gSnpsId >> 16;
  if (ip != 0x5533 && ip != 0x3331 && ip != 0x3332) { stage(-11, "takeover: GSNPSID is not a DWC_usb3x core"); return false; }
  const bool dwc31 = ip != 0x5533;
  // Port p uses IN endpoints 2p+1 and 2p+2 (EP0 IN is the first): two ports need 5, the input port 7. The network function uses 7
  // and 8 whatever the port count: 9 (piano: 16).
  const uint32_t inEps = (gHal.rd(GHWPARAMS3) >> 18) & 0x1fu;
  const unsigned wanted = gArgs.hid ? 3 : 2, ports = inEps >= 2 * wanted + 1 ? wanted : inEps >= 5 ? 2 : 1;
  bool net = gArgs.net != 0 && inEps >= kNetInEndpoints;
  note("core %s, %u IN endpoints: %u ACM port(s)%s%s", dwc31 ? "DWC_usb31/32" : "DWC_usb3", inEps, ports,
       gArgs.hid && ports < 3 ? " (no input port: it needs 7 IN endpoints)" : gArgs.hid ? " (port 2: piano input)" : "",
       net ? " + the CDC-NCM network function (interfaces after the ports, endpoints 7 and 8)" :
       gArgs.net ? " (no network function: it needs 9 IN endpoints)" : "");
  stage(12, "takeover: halt");
  {   // The role rule's gate (UsbCold.h ensureDevice), before the first device register, in every mode: a core that does not read
      // the device role (a boot path that ran it as a host, a hand-off not given back, piano-usb-cold=0) gets the xHCI halted and
      // the switch first; one that still does not is left alone (C6's order hung the system).
    ColdHal h;
    cold::RoleSwitch rs;
    if (!coldMap() || !cold::ensureDevice(h, rs)) {
      stage(-12, "takeover: the device role (the 'takeover: role:' line says why; no device register was touched)");
      return false;
    }
  }
  if (gHal.rd(DCTL) & DCTL_RUN_STOP) note("the firmware left RUN_STOP set (DSTS %08x)", gHal.rd(DSTS));
  gGadget.bind(&gHal, ports, uint16_t(gArgs.pid), gArgs.trace, net);
  if (!gGadget.halt(100)) note("no halt within 100 ms (DSTS %08x): continuing with the soft reset", gHal.rd(DSTS));
  stage(13, "takeover: DMA memory");
  if (!dmaAlloc()) { stage(-13, "takeover: DMA memory"); return false; }
  if (gArgs.phy && !coldStart && !restored) {   // the cold start's c5 did it
    stage(14, "takeover: M31 eUSB2 PHY init");
    phyInit();
  }
  if (gArgs.utmi) {
    stage(15, "takeover: UTMI clock select");
    selectUtmi();
  }
  stage(16, "takeover: core soft reset");
  uint32_t waited = 0;
  if (!gGadget.softReset(dwc31, &waited)) {
    note("DCTL %08x after %u us", gHal.rd(DCTL), waited);
    stage(-16, "takeover: core soft reset");
    return false;
  }
  note("soft reset done in %u us: GCTL %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x DSTS %08x", waited, gHal.rd(GCTL), gHal.rd(GUSB2PHYCFG),
       gHal.rd(GUSB3PIPECTL), gHal.rd(DSTS));
  // IN endpoint n sends from TX FIFO n: their sizes after the reset (the input port's endpoints 5 and 6 use FIFOs 5 and 6).
  note("TX FIFOs after the reset: %08x %08x %08x %08x %08x %08x %08x %08x", gHal.rd(GTXFIFOSIZ0), gHal.rd(GTXFIFOSIZ0 + 4),
       gHal.rd(GTXFIFOSIZ0 + 8), gHal.rd(GTXFIFOSIZ0 + 12), gHal.rd(GTXFIFOSIZ0 + 16), gHal.rd(GTXFIFOSIZ0 + 20), gHal.rd(GTXFIFOSIZ0 + 24),
       gHal.rd(GTXFIFOSIZ0 + 28));
  // The network function: its IN endpoints' TX FIFOs (7, 8) and the ports' are laid out after EP0's (TxFifoPlan.h), as the reset
  // values of FIFOs past the firmware's own are not known. Without piano-usb-net no FIFO is written; piano-usb-net-fifo=0 keeps the
  // reset's sizes (a first-run experiment: is it the plan or the function).
  if (net && !gArgs.netFifo) note("net: piano-usb-net-fifo=0: the TX FIFOs stay as the reset left them");
  if (net && gArgs.netFifo) {
    uint8_t packets[TxFifoPlan::kMax] = {};
    for (unsigned p = 0; p < ports; ++p) {
      packets[notifyEp(p)] = 1;
      packets[bulkEp(p)] = 4;
    }
    packets[kNetNotifyEp] = 1;
    packets[kNetBulkEp] = 12;
    const uint32_t fifo0 = gHal.rd(GTXFIFOSIZ0);
    const TxFifoPlan plan = planTxFifos(packets, TxFifoPlan::kMax, fifo0,
                                        txFifoRamWords(gHal.rd(GHWPARAMS1), gHal.rd(GHWPARAMS6), gHal.rd(GHWPARAMS7)),
                                        txFifoWordBytes(gHal.rd(GHWPARAMS0), gHal.rd(GHWPARAMS6), ip == 0x3332), dwc31);
    if (plan.error) {
      note("net: TX FIFO plan: %s (FIFO 0 %08x, RAM %u words of %u bytes): the network function is left out", plan.error, fifo0, plan.ram,
           plan.wordBytes);
      net = false;
      gGadget.bind(&gHal, ports, uint16_t(gArgs.pid), gArgs.trace, false);
    } else {
      gGadget.setTxFifoPlan(plan);
      note("net: TX FIFO plan: words %u..%u of %u (%u bytes each): 1 %08x 2 %08x 3 %08x 4 %08x 5 %08x 6 %08x 7 %08x 8 %08x", plan.begin, plan.end,
           plan.ram, plan.wordBytes, plan.value[1], plan.value[2], plan.value[3], plan.value[4], plan.value[5], plan.value[6], plan.value[7],
           plan.value[8]);
    }
  }
  stage(17, "takeover: device mode, event buffer, EP0");
  if (!gGadget.init()) { stage(-17, "takeover: endpoint commands"); return false; }
  if (net)
    note("net: TX FIFOs now: %08x %08x %08x %08x %08x %08x %08x %08x %08x", gHal.rd(GTXFIFOSIZ0), gHal.rd(GTXFIFOSIZ0 + 4), gHal.rd(GTXFIFOSIZ0 + 8),
         gHal.rd(GTXFIFOSIZ0 + 12), gHal.rd(GTXFIFOSIZ0 + 16), gHal.rd(GTXFIFOSIZ0 + 20), gHal.rd(GTXFIFOSIZ0 + 24), gHal.rd(GTXFIFOSIZ0 + 28),
         gHal.rd(GTXFIFOSIZ0 + 32));
  stage(18, "takeover: VBUS/session override");
  if (!takeoverSession()) note("QSCRATCH readback differs (continuing)");
  stage(19, "takeover: run");
  // From here on the host may be enumerating: notes only through the note thread.
  if (!gGadget.run(50)) {
    gHal.note("DSTS %08x: the core did not restart within 50 ms", gHal.rd(DSTS));
    stage(-19, "takeover: device restart");
    return false;
  }
  piano_dwc3_stage = 20;
  gHal.note("stage 20 running: DCFG %08x DCTL %08x DSTS %08x GEVNTCOUNT %08x; waiting for the Mac (VID:PID %04x:%04x)", gHal.rd(DCFG),
            gHal.rd(DCTL), gHal.rd(DSTS), gHal.rd(GEVNTCOUNT), kVendor, gArgs.pid);
  if (gRoleRefused)
    gHal.note("role rule: %u core accesses refused so far (the first at %#x): a path reached a device register outside the device role "
              "(or the xHCI outside the host role); report this line", gRoleRefused, gRoleRefusedFirst);
  return true;
}

void coreInterrupt();
struct CoreWords { uint32_t gctl, dctl, dsts, dcfg, events; };
bool coreWords(CoreWords *w);

void usbStatus()
{
  using namespace dwc3;
  const GadgetStats &s = gGadget.stats;
  CoreWords w{};
  const bool read = coreWords(&w);
  const uint32_t gctl = w.gctl;
  if (read && roleOf(gctl) == ROLE_DEVICE)
    cprintf("piano-usb=%u stage %d; core %08x DCTL %08x DSTS %08x (link %u) DCFG %08x GEVNTCOUNT %08x\n", gArgs.level, piano_dwc3_stage,
            gSnpsId, w.dctl, w.dsts, dstsLinkState(w.dsts), w.dcfg, w.events);
  else if (read)
    cprintf("piano-usb=%u stage %d; core %08x GCTL %08x: the %s role, the device registers are not read\n", gArgs.level, piano_dwc3_stage,
            gSnpsId, gctl, cold::roleName(roleOf(gctl)));
  else
    cprintf("piano-usb=%u stage %d; the glue is NOT clocked or a system sleep has it: the core is not read\n", gArgs.level, piano_dwc3_stage);
  const cold::RoleSwitch &rs = gColdLast.role;
  if (gColdRan)
    cprintf("role: the last cold start's c2 found role %u (%s), xHCI %d, soft switch %s, block reset %s; role rule: %u accesses refused "
            "(the first at %#x)\n", rs.found, cold::roleName(rs.found), rs.xhci, !rs.soft ? "not tried" : rs.proven ? "proven" : "NOT proven",
            rs.blockReset ? rs.bcrWhy : "not taken", gRoleRefused, gRoleRefusedFirst);
  else
    cprintf("role: no cold start this boot; role rule: %u accesses refused (the first at %#x)\n", gRoleRefused, gRoleRefusedFirst);
  char why[480];
  cold::whyText(gColdReasons, why, sizeof why);
  cprintf("cold: piano-usb-cold=%s steps %#x sim %#x wait %u s; at the takeover the inherited state had: %s; cold starts %u (at most %u), "
          "breadcrumb %d, last soft failures %#x; link watch %s\n", cold::modeName(gArgs.cold), gArgs.coldSteps, gArgs.coldSim, gArgs.coldWait,
          why, gWatch.colds, cold::kColdTries, piano_dwc3_cold, gColdLast.soft, gWatch.armed ? "armed" : gWatch.hostSeen ? "done (a host came)" :
          "off");
  cprintf("speed %u address %u configuration %u; events %u (device %u): resets %u connects %u disconnects %u erratic %u overflows %u\n",
          s.speed, s.address, s.configuration, s.events, s.deviceEvents, s.resets, s.connects, s.disconnects, s.erratic, s.overflows);
  cprintf("suspended-link reconnects %u failed %u recovered %u; setups %u stalls %u EP0 timeouts %u resyncs %u NTB IN timeouts %u (link pulses %u, reconnects %u, recovered %u); command errors %u timeouts %u (last %08x) skipped %u start errors %u stale %u; "
          "notes dropped %llu\n", s.suspReconnects, s.suspReconnectFailed, s.suspRecovered, s.setups, s.stalls, s.ep0Timeouts, s.ep0Resyncs, s.netInTimeouts, s.netInLinkPulses,
          s.netInReconnects, s.netInRecovered, s.cmdErrors, s.cmdTimeouts, s.lastCmdFailure, s.cmdSkipped,
          s.startErrors, s.stale, gNotes.dropped);
  {
    uint32_t word = 0;
    const UsbcPort *const port = UsbcPort::find();
    if (port) word = port->read();
    cprintf("USB-C presence (UCSI, PianoUsbHost): %s; detaches %u, acted on %u; override %s; sessions ended %u, late "
            "detaches %u, deferred for a live host %u, override set again %u; piano-usb-ucsi-detach=%u\n",
            port ? UsbcPresence::stateName(word) : "no word published",
            UsbcPresence::detaches(word), gFollow.seen, gFollow.on ? "on" : "OFF", gFollow.ended, gFollow.stale,
            gFollow.deferred, gFollow.rearmed, gArgs.ucsiDetach);
  }
  cprintf("wedge: %s; wedges %u, controller recoveries %u (%u in a row, at most %u; %s); piano-usb-wedge-sim=%u\n",
          gGadget.wedged() ? gGadget.wedgeReason() : "no", s.wedges, s.recoveries, gRecovery.attempts(), UsbRecovery::kTries,
          gRecovery.exhausted() ? "budget spent" : "armed", gArgs.wedgeSim);
  cprintf("bulk in %u transfers %llu bytes, out %u transfers %llu bytes; ports DTR %x/%x; tx0 %u dropped %llu, tx1 %u dropped %llu\n",
          s.inTransfers, s.inBytes, s.outTransfers, s.outBytes, gLines[0], gLines[1], gTx[0].used(), gTx[0].dropped, gTx[1].used(),
          gTx[1].dropped);
  const LogCursor &lc = gLog.cur;
  cprintf("log: %s capacity %u; written %llu sent %llu (behind %llu), session %u, %llu bytes lost to an overtaking writer (%u times), "
          "%u header steps back ignored; /dev/pianousb %s\n", !gLog.ok ? "none" : gLog.msgbuf ? "msgbuf" : "pstore", gLog.cap,
          (unsigned long long)lc.written, (unsigned long long)lc.sent, (unsigned long long)lc.behind(), lc.sessions,
          (unsigned long long)lc.lost, lc.laps, lc.backSteps, gDevNode ? "present" : "absent");
  cprintf("sleep: %s; %u sleeps, %u wakes; QSCRATCH writes recorded %u (lost %u)\n", sleepStateName(gSleep.state()), gSleep.sleeps(), gSleep.wakes(), gSleep.deferred(), gSleep.lost());
  cprintf("SPI 133: %s, %llu handled, %llu strays, %u late\n",
          gCompletionLine.live(coreInterrupt) ? "attached" : "awaiting recovery", (unsigned long long)__atomic_load_n(&gIrqTaken, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&gIrqStrays, __ATOMIC_RELAXED), __atomic_load_n(&gIrqLate, __ATOMIC_RELAXED));
  if (gArgs.hid)
    cprintf("hid: keyboard %s pointer %s; port 2 DTR %x; %u commands (keyboard %u consumer %u pointer %u), %u releases, %u auto-releases, "
            "%u bad lines, %u send errors\n", gHidDevice[0] ? "up" : "absent", gHidDevice[1] ? "up" : "absent", gLines[kPortInput],
            gHid.commands, gHid.keyboard, gHid.consumer, gHid.pointer, gHid.releases, gHid.autoReleases, gHid.errors, gHid.sendErrors);
  if (gGadget.net()) {
    const ncm::NetStats &n = gGadget.netStats;
    char line[512];
    pianonet::status(line, sizeof line);
    cprintf("net: %s\n", line);
    cprintf("net: alternate %u, NTB input size %u, filter %#x, %u notifications, %u zero-length packets, %u alternate changes\n", n.alt,
            n.ntbInSize, n.filter, n.notifications, n.zlps, n.altChanges);
  } else if (gArgs.net) {
    cprintf("net: piano-usb-net=1 but the network function is left out (see the takeover's notes)\n");
  }
}

// SPI 133 is level-high. Mask the device source in primary context, then
// let the gadget thread consume the ring and rearm it.
void coreInterrupt()
{
  using namespace dwc3;
  bool trip = false, storm = false, events = false;
  gCompletionLine.whileArmed(coreInterrupt, [&] {
    if (!glueClocked()) {
      trip = true;
      return;
    }
    const uint32_t count = rd32(gDwc.va + GEVNTCOUNT), size = rd32(gDwc.va + GEVNTSIZ);
    if (dwc3IrqAction(count, size) == IrqAction::stray) {
      pianoirq::bump(gIrqStrays);
      storm = gDeviceStorm.stray(mach_absolute_time());
      return;
    }
    gDeviceStorm.count = 0;
    wr32(gDwc.va + GEVNTSIZ, size | GEVNTSIZ_INTMASK);
    dsb();
    __atomic_add_fetch(&gIrqTaken, 1, __ATOMIC_RELEASE);
    events = true;
  });
  if (storm) gCompletionLine.tripStorm(coreInterrupt, nowNs() / 1000000);
  else if (trip) gCompletionLine.trip(coreInterrupt);
  if (events || trip || storm) gWake.kick();
}

void startDeviceIrq()
{
  uint64_t window = 0;
  nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &window);
  gDeviceStorm = pianoirq::stormGuard(window, 2000);
  const bool attached = gCompletionLine.attach() && gCompletionLine.bind(coreInterrupt, [] { return true; });
  gHal.note("irq: SPI 133 device %s, attach %#x readback %#x",
            attached ? "attached (level, events wake the USB thread)" : "unavailable; the backstop polls the events",
            gCompletionLine.result(), gCompletionLine.readback());
}

void maskDeviceEvents()
{
  if (glueClocked()) gHal.wr(dwc3::GEVNTSIZ, dwc3::GEVNTSIZ_INTMASK | Layout::kEventBytes);
  gHal.barrier();
}

bool drainDeviceIrq()
{
  return gCompletionLine.drain(coreInterrupt);
}

bool quiesceDeviceIrq(uint32_t timeoutMs)
{
  const auto quiesce = [] { return gCompletionLine.quiesce(coreInterrupt); };
  quiesce();
  maskDeviceEvents();
  return waitForCompletionDrain(quiesce, [] { return nowNs() / 1000000; }, [] { IOSleep(1); }, timeoutMs);
}

// The backstop came and the line does not reach the driver: after a storm it goes on again once quiet, an attach that failed is tried
// again.
void retryDeviceIrq(uint64_t now)
{
  if (gCompletionLine.live(coreInterrupt)) return;
  const uint32_t parked = gCompletionLine.recover(coreInterrupt, now, [] { return false; }, [] {
    gDeviceStorm.count = 0;
    gDeviceStorm.tripped = false;
  });
  if (parked) gHal.note("irq: SPI 133 device storm, %u trips; the backstop polls until the line is quiet", parked);
  if (!gCompletionLine.live(coreInterrupt) && gCompletionLine.attach() && gCompletionLine.bind(coreInterrupt, [] { return true; }))
    gHal.note("irq: SPI 133 device attached after retry, readback %#x", gCompletionLine.readback());
}

// Pair the two masks with the wait. A wake already published by a producer
// keeps the source closed, even if the waiter has yet to look at the word.
bool armDeviceEvents(uint32_t seen)
{
  bool armed = false;
  IOLockLock(gSleepLock);
  if (gWake.now() == seen && gSleepAsk != kAskOff && glueClocked() && gCompletionLine.live(coreInterrupt)) {
    gHal.wr(dwc3::GEVNTSIZ, Layout::kEventBytes);
    gHal.barrier();
    armed = gCompletionLine.update(coreInterrupt, [] { return true; });
  }
  IOLockUnlock(gSleepLock);
  return armed;
}

void clearDomainSession()
{
  __atomic_store_n(&gDomainConfigured, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gDomainNet, 0u, __ATOMIC_RELEASE);
}

// QSCRATCH writes recorded while asleep or unclocked (a takeover cut by a sleep): written once awake with the glue clocked.
void replayQscratch()
{
  uint32_t offset[UsbSleep::kRecorded], value[UsbSleep::kRecorded];
  unsigned replay = 0;
  IOLockLock(gSleepLock);
  if (gSleep.state() == SleepState::awake && gSleep.recorded() && glueClocked()) {
    replay = gSleep.recorded();
    for (unsigned i = 0; i < replay; ++i) {
      offset[i] = gSleep.recordedOffset(i);
      value[i] = gSleep.recordedValue(i);
    }
    gSleep.replayed();
  }
  IOLockUnlock(gSleepLock);
  for (unsigned i = 0; i < replay; ++i) {
    wr32(gQs.va + offset[i], value[i]);
    dsb();
    gHal.note("QSCRATCH %#x = %08x written (recorded while asleep or unclocked), reads %08x", offset[i], value[i], rd32(gQs.va + offset[i]));
  }
}

struct SleepPowerHal {
  uint32_t gcc(uint32_t off) { return ::gcc(off); }
  void gccWrite(uint32_t off, uint32_t v) { ::gccWrite(off, v); }
  uint32_t tcsrUsb2() { return rd32(gTcsrUsb2.va); }
  void tcsrUsb2Write(uint32_t v) { wr32(gTcsrUsb2.va, v); dsb(); }
  uint32_t tcsrUsb3() { return rd32(gTcsrUsb3.va); }
  void tcsrUsb3Write(uint32_t v) { wr32(gTcsrUsb3.va, v); dsb(); }
  void udelay(unsigned us) { IODelay(us); }
};

// Power, clocks, rails, repeater and PHY as a cold start brings them up, the SMMU domain and the DMA memory of before, then the
// takeover. True: the core runs again.
bool sleepRestore()
{
  SleepPowerHal power;
  const SleepWakeResult wake = sleepPowerUp(power);
  ColdHal h;
  const cold::Result restored = wake.ok() && coldMap() ?
      cold::coldStart(h, gArgs.coldSteps | (wake.usb30WasCollapsed ? uint32_t(cold::kStepBcr) : 0u)) : cold::Result{};
  const bool powered = restored.ok() && restored.rptInit && restored.phyInit && glueClocked();
  IOLockLock(gSleepLock);
  const SleepOn o = gSleep.on(powered);
  const uint32_t n = gSleep.wakes();
  IOLockUnlock(gSleepLock);
  gSnpsId = 0;
  const bool domain = o.touch && (!gArgs.smmu || (gArgs.smmu == 2 ? identityVerify() : smmuSetup()));
  bool ready = false;
  if (domain) {
    replayQscratch();
    ready = takeover(false, false, true);
  }
  if (!ready) {
    IOLockLock(gSleepLock);
    gSleep.restoreFailed();
    IOLockUnlock(gSleepLock);
  }
  gHal.note("wake %u: USB restore %s (GDSCs %u clocks %u, repeater %u PHY %u, SMMU %u; cold start: step %d failed, soft failures %#x)",
            n, ready ? "ready" : "FAILED, tried again at the next wake", wake.gdscOn, wake.clocksOn, restored.rptInit, restored.phyInit,
            domain, restored.failed, restored.soft);
  if (ready && gArgs.wedgeSim == n) {
    gWedgeSimAtMs = nowNs() / 1000000 + 5000;
    gHal.note("wake %u: piano-usb-wedge-sim=%u: the gadget is marked wedged in 5 s (the controller recovery's test hook)", n, gArgs.wedgeSim);
  }
  return ready;
}

// The core's words for another thread (the monitor's `usb`). sleepStep() leaves the awake state under gSleepLock before it stops a clock,
// so the clocks seen on here stay on until the lock is given back. False: asleep or unclocked, nothing read.
bool coreWords(CoreWords *w)
{
  using namespace dwc3;
  IOLockLock(gSleepLock);
  const bool usable = gDwc.va && gSleep.coreUsable() && glueClocked();
  if (usable) {
    w->gctl = gHal.rd(GCTL);   // first: the role rule
    if (roleOf(w->gctl) == ROLE_DEVICE) {
      w->dctl = gHal.rd(DCTL);
      w->dsts = gHal.rd(DSTS);
      w->dcfg = gHal.rd(DCFG);
      w->events = gHal.rd(GEVNTCOUNT);
    }
  }
  IOLockUnlock(gSleepLock);
  return usable;
}

// The USB thread's side of a system sleep, at the top of each pass: carries out an off or an on asked by setPowerState (UsbSleep.h)
// and writes what QSCRATCH writes were recorded once awake and clocked. Returns whether the pass may touch the core.
bool sleepStep()
{
  using namespace dwc3;
  IOLockLock(gSleepLock);
  const uint32_t ask = gSleepAsk, seq = gSleepSeq;
  gSleepAsk = kAskNone;
  if (ask == kAskOff) {
    gSleepGated = false;
    const bool halt = gSleep.off(true);
    const uint32_t n = gSleep.sleeps();
    IOLockUnlock(gSleepLock);
    const bool drained = quiesceDeviceIrq(250), clocked = glueClocked();
    bool halted = false;
    SleepPowerResult down;
    if (drained && (halt || clocked)) {   // clocked without a halt due: a restore that failed after the clocks came back
      gRecovery.clear();
      if (!clocked) {
        gGadget.markWedged("glue unclocked at sleep", 0);
        gGadget.abandonSession();
      }
      halted = clocked && gGadget.sleepDisconnect();
      clearDomainSession();
      if (halted) {
        dsb();
        SleepPowerHal power;
        down = sleepPowerDown(power);
      }
      gHal.note("sleep %u: disconnected (RUN_STOP off, %s); the USB clocks %s", n, halted ? "halted" : "NOT halted within 250 ms",
                down.ok() ? "are off" : down.rolledBack ? "did not all stop: on again" : "stay on");
    }
    IOLockLock(gSleepLock);
    if (drained) {
      gSleepGated = !clocked || down.ok();
      gSleepDone = seq;
      IOLockWakeup(gSleepLock, &gSleepDone, false);
    } else {
      gSleep.offRefused();
    }
  } else if (ask == kAskOn) {
    IOLockUnlock(gSleepLock);
    sleepRestore();
    IOLockLock(gSleepLock);
  }
  const bool usable = gSleep.coreUsable();
  IOLockUnlock(gSleepLock);
  if (usable) replayQscratch();
  return usable;
}

// Before the takeover: a system sleep that came first (piano-usb-delay) is waited out.
void waitAwake(bool starting = false)
{
  IOLockLock(gSleepLock);
  if (!gSleep.takeoverMayRun()) note("takeover: waiting for the wake (a system sleep came first)");
  while (!gSleep.takeoverMayRun()) IOLockSleep(gSleepLock, &gSleep, THREAD_UNINT);
  if (starting) gRunning = true;
  IOLockUnlock(gSleepLock);
}

void parkPowerState()
{
  IOLockLock(gSleepLock);
  gRunning = false;
  if (gSleepAsk == kAskOff) gSleep.off(false);
  gSleepAsk = kAskNone;
  gSleepDone = gSleepSeq;
  IOLockWakeup(gSleepLock, &gSleepDone, false);
  IOLockUnlock(gSleepLock);
}

bool controllerAwake()
{
  IOLockLock(gSleepLock);
  const bool awake = gSleep.takeoverMayRun() && gSleepAsk != kAskOff;
  IOLockUnlock(gSleepLock);
  return awake;
}

// ------------------------------------------------------------------------------- the hand-off to PianoUsbHost (piano-usb-handoff=1)
// PianoUsbHost asks through callPlatformFunction (UsbHandoff.h); the USB thread acts between passes: a release stops the device
// controller, retires the gadget's transfers, masks its event interrupt and parks the thread until a reclaim; a reclaim re-reads the
// core's power domain and clocks and, only when they read on, runs the whole takeover again (PianoUsbHost has put the core back in
// device mode first). Without piano-usb-handoff nothing of this runs and the platform function answers unsupported.
volatile uint32_t gHandoffState = kHoOff, gHandoffAsk = kAskState;

void handoffSet(uint32_t state)
{
  __atomic_store_n(&gHandoffState, state, __ATOMIC_RELEASE);
  thread_wakeup((event_t)&gHandoffState);
}

uint32_t handoffTake() { return __atomic_exchange_n(&gHandoffAsk, uint32_t(kAskState), __ATOMIC_ACQ_REL); }

bool handoffRelease()
{
  using namespace dwc3;
  if (!quiesceDeviceIrq(250) || !controllerAwake() || !glueClocked() || !gGadget.quiesceForHandoff()) {
    note("usb-a2b release deferred: device quiescence unconfirmed; continuing device service");
    return false;
  }
  clearDomainSession();
  drainDeviceIrq();   // quiesced above, with no new selector able to enter
  gHandoffReleases++;
  gHal.note("hand-off: released to PianoUsbHost (%u): DCTL %08x DSTS %08x (halted); the console keeps its log for the replay",
            gHandoffReleases, gHal.rd(DCTL), gHal.rd(DSTS));
  parkPowerState();
  __atomic_store_n(&gRoleSeen, 0xffu, __ATOMIC_RELAXED);   // PianoUsbHost changes the role: not known until GCTL is read again
  handoffSet(kHoReleased);
  return true;
}

// A takeover that failed: more cold starts (piano-usb-cold=1|auto), kRetryMs apart, while the boot's budget (kColdTries) lasts. True
// once one went through.
bool takeoverRetry(bool coldStart, bool prepared = false)
{
  bool ok = takeover(coldStart, prepared);
  while (!ok && gArgs.cold != cold::Mode::inherited && gWatch.colds < cold::kColdTries) {
    note("takeover failed: a cold start in %u ms (cold start %u of at most %u this boot)", cold::kRetryMs, gWatch.colds + 1, cold::kColdTries);
    IOSleep(cold::kRetryMs);
    waitAwake();
    ok = takeover(true);
  }
  return ok;
}

// Parked (released, or a takeover that failed): waits for a reclaim; returns once a takeover after one went through. gRunning is
// false meanwhile, so a system sleep is answered by setPowerState itself without touching the core (UsbSleep.h's early state).
void handoffPark()
{
  piano_usb_log_select(false, gLog.msgbuf);
  for (;;) {
    const uint32_t seen = gWake.now();
    const uint32_t ask = handoffTake();
    if (handoffDecide(__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE), ask) == HandoffDo::reclaim) {
      gHandoffReclaims++;
      waitAwake(true);   // a new sleep request now waits for takeover or parking
      const bool clocked = glueClocked();
      note("hand-off: reclaim %u: the core is back from PianoUsbHost%s", gHandoffReclaims, clocked ? "" : ", unclocked: a cold start");
      gCoreClocked = clocked;
      gWatch.disarm();   // the controller has two users now: no cold start behind PianoUsbHost's back
      gWatch.colds = 0;  // a boot without a computer on the port spent them on looking for one
      if (gArgs.smmu == 2) clearLoanFault();
      if ((gArgs.smmu != 2 || identityVerify()) && takeoverRetry(!clocked)) {
        if (glueClocked()) {
          using namespace dwc3;
          gHal.note("hand-off: reclaim %u completed ask %u state device: GCTL %08x GSTS %08x DCTL %08x DSTS %08x "
                    "GEVNTADR %08x%08x GEVNTSIZ %08x GEVNTCOUNT %08x",
                    gHandoffReclaims, ask, gHal.rd(GCTL), gHal.rd(GSTS), gHal.rd(DCTL), gHal.rd(DSTS),
                    gHal.rd(GEVNTADRHI), gHal.rd(GEVNTADRLO), gHal.rd(GEVNTSIZ), gHal.rd(GEVNTCOUNT));
        }
        startDeviceIrq();
        handoffSet(kHoDevice);
        return;
      }
      note("hand-off: the takeover after the reclaim failed: idle until asked again");
      parkPowerState();
      handoffSet(kHoFailed);
      continue;
    }
    gWake.wait(seen);   // the reclaim request kicks this generation
  }
}

// The link watch's or the monitor's cold start, on the USB thread between passes (awake, not lent): the device controller stopped (a
// host sees a detach), the test hook if asked, the state read and reported, the cold start and the takeover.
cold::RestartResult coldRestart(uint32_t sim, const char *why)
{
  const auto result = cold::restartAfterIrqDrain([] { return quiesceDeviceIrq(1000) && controllerAwake(); }, [&] {
    note("cold restart (%s): stopping the device, then%s the cold start and the takeover", why, sim ? " the test hook," : "");
    if (glueClocked()) gGadget.halt(100);
    gGadget.abandonSession();
    (void)coldDecide(sim);
    if (takeoverRetry(true)) return true;
    drainDeviceIrq();
    return false;
  });
  if (result == cold::RestartResult::deferred)
    note("cold restart (%s) deferred: IRQ drain or awake state unconfirmed; keeping the gadget intact", why);
  gWatch.restarted(nowNs() / 1000000);
  return result;
}

// A single attempt, with the glue clocked and the USB thread awake.
void wedgeRecover()
{
  using namespace dwc3;
  ++gWedgeTotal;
  const bool dwc31 = (gSnpsId >> 16) != 0x5533;
  gHal.note("wedge recovery %u (%u in a row, at most %u): %s: RUN_STOP off, DCTL.CSFTRST, the device side again, RUN_STOP on; the Mac sees a "
            "detach and enumerates afresh", gWedgeTotal, gRecovery.attempts() + 1, UsbRecovery::kTries, gGadget.wedgeReason());
  uint32_t waited = 0;
  const bool ok = gGadget.recover(dwc31, &waited, [] { return !controllerAwake() || !glueClocked(); });
  gRecovery.attempted(nowNs() / 1000000, ok);
  const char *result = ok ? "soft reset done, running: waiting for the Mac" : gRecovery.exhausted() ? "restart failed; budget spent"
                                                                                                  : "restart incomplete; retry in 1 s";
  gHal.note("wedge recovery %u: %s (soft reset %u us; recoveries %u, wedges %u)", gWedgeTotal, result, waited,
            gGadget.stats.recoveries, gGadget.stats.wedges);
}

// The monitor's ask, once its reply had time to go out (0.5 s). True with the mask when it is due.
bool coldAskDue(uint64_t nowMs, uint32_t *sim)
{
  const uint32_t ask = __atomic_load_n(&gColdAsk, __ATOMIC_ACQUIRE);
  if (!(ask & 0x80000000u) || nowMs < __atomic_load_n(&gColdAskAtMs, __ATOMIC_RELAXED)) return false;
  __atomic_store_n(&gColdAsk, 0u, __ATOMIC_RELEASE);
  *sim = ask & cold::kSimAll;
  return true;
}

void usbThread(void *prepared, wait_result_t)
{
  if (gArgs.handoff) handoffSet(kHoStarting);
  if (gArgs.delay) {
    note("waiting %u s (piano-usb-delay)", gArgs.delay);
    for (uint32_t s = 0; s < gArgs.delay; ++s) {   // the log cursor follows the writer meanwhile (a step < cap - 64 KiB a sync)
      IOSleep(1000);
      logSync();
    }
  }
  waitAwake();
  // The inherited state read (after the test hook, piano-usb-cold-sim) and the decision (piano-usb-cold), then the takeover. A cold
  // start start() prepared (c1, c2 before the shared identity domain) is finished instead, unless the test hook asks for its own.
  const bool finishPrepared = prepared && !gArgs.coldSim;
  if (!takeoverRetry(finishPrepared || coldDecide(gArgs.coldSim), finishPrepared)) {
    if (!gArgs.handoff) {
      note("takeover failed; the controller is left as it is. Rebuild the RAM image without piano-usb to drop this driver.");
      return;
    }
    note("takeover failed; the controller is left as it is; parked for a hand-off (piano-usb-handoff=1)");
    handoffSet(kHoFailed);
    handoffPark();
  } else {
    startDeviceIrq();
    if (gArgs.handoff) handoffSet(kHoDevice);
  }
  waitAwake(true);
  if (gArgs.cold == cold::Mode::inherited || !gArgs.coldWait) {
    gHal.note("cold: no link watch (%s)", gArgs.cold == cold::Mode::inherited ? "piano-usb-cold=0" : "piano-usb-cold-wait=0");
  } else {
    gWatch.arm(gArgs.coldWait * 1000, nowNs() / 1000000);
    gHal.note("cold: link watch: no bus reset within %u s of a computer or a charger on the port: a cold start (the wait doubles; at most "
              "%u cold starts this boot, %u so far)", gArgs.coldWait, cold::kColdTries, gWatch.colds);
  }
  uint64_t lastReport = nowNs();
  pianoirq::WakeStats wakes = pianoirq::wakeStats(pianoirq::wakeLogMs());
  uint32_t taken = __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE);
  bool faultParked = false, timedOut = false;
  for (;;) {
    const uint32_t seen = gWake.now();   // before the pass: a kick during it ends the wait at once
    if (!sleepStep()) {
      piano_usb_log_select(false, gLog.msgbuf);
      gWake.wait(seen);
      continue;
    }
    const bool clocked = glueClocked();
    // The USB-C port as UCSI confirms it (UsbcPresence.h): before the link watch, which counts from the override, and before the wedge's
    // early return, so that a detach gives the recovery its budget back.
    followPort(clocked && controllerAwake());
    // The monitor's `usb cold` and the link watch (piano-usb-cold=1|auto): a cold start, only while awake. A host seen once ends the
    // watch for the boot; a cold start that does not go through leaves the core alone from then on (parked, as a failed takeover).
    if (gSleep.state() == SleepState::awake) {
      const uint64_t ms = nowNs() / 1000000;
      uint32_t sim = 0;
      const char *why = nullptr;
      if (coldAskDue(ms, &sim)) {
        why = "asked on the console";
      } else if (clocked && gWatch.armed) {
        const cold::WatchDo d = gWatch.step(ms, gGadget.stats.resets != 0 || gGadget.stats.connects != 0, gFollow.session());
        if (d == cold::WatchDo::coldStart) why = "no bus reset from a host since the last run (the link watch)";
        if (d == cold::WatchDo::giveUp)
          gHal.note("cold: link watch: still no host after %u cold starts: given up for this boot (DSTS %08x)", gWatch.colds, gHal.rd(dwc3::DSTS));
        if (!gWatch.armed && gWatch.hostSeen && d == cold::WatchDo::nothing)
          gHal.note("cold: link watch: a host reset the device: the watch ends (%u cold starts this boot)", gWatch.colds);
      }
      if (why) {
        const auto result = coldRestart(sim, why);
        if (result == cold::RestartResult::deferred) continue;
        gRecovery.clear();
        faultParked = false;
        lastReport = nowNs();
        if (result == cold::RestartResult::takeoverFailed) {
          parkPowerState();
          if (!gArgs.handoff) {
            note("cold restart: no takeover went through; the controller is left as it is for the rest of the boot");
            return;
          }
          note("cold restart: no takeover went through; parked for a hand-off (piano-usb-handoff=1)");
          handoffSet(kHoFailed);
          handoffPark();
        }
        continue;
      }
    }
    // The hand-off (piano-usb-handoff=1): a release only while awake (not in a sleep's kept state); an ask it cannot act on is dropped.
    if (gArgs.handoff && handoffReplaceAsk(gHandoffAsk, kAskRelease, kReleaseInFlight)) {
      const bool releasing = controllerAwake() &&
          handoffDecide(__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE), kAskRelease) == HandoffDo::release;
      const bool released = releasing && handoffRelease();
      handoffReplaceAsk(gHandoffAsk, kReleaseInFlight, kAskState);
      if (released) {
        gRecovery.clear();
        faultParked = false;
        handoffPark();
        lastReport = nowNs();
        continue;
      }
    }
    // Kicks and housekeeping never consume the ring with the level source open.
    gCompletionLine.quiesce(coreInterrupt);
    if (clocked) maskDeviceEvents();
    else gGadget.markWedged("glue clocks off", 0);
    const unsigned events = clocked && !gGadget.wedged() ? gGadget.poll() : 0;
    if (timedOut) {
      if (events && __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE) == taken) {
        const uint32_t late = __atomic_add_fetch(&gIrqLate, 1, __ATOMIC_RELAXED);
        // Log the first one and increasing totals if a broken route persists.
        if (!(late & (late - 1))) gHal.note("irq: SPI 133 did not announce %u device events (%u times so far)", events, late);
      }
      retryDeviceIrq(nowNs() / 1000000);
      timedOut = false;
    }
    // A real SET_CONFIGURATION ends the previous run of recovery attempts.
    if (gRecovery.attempts() && !gGadget.wedged() && gGadget.configured()) {
      gHal.note("wedge: the Mac configured the device again after recovery %u (%u this boot): the count starts over", gWedgeTotal,
                gGadget.stats.recoveries);
      gRecovery.clear();
    }
    const bool logAgain = !gGadget.wedged() && logPump();
    gGadget.pump();
    gGadget.tick(clocked && controllerAwake(), [] { return quiesceDeviceIrq(0) && controllerAwake() && glueClocked(); },
                 [] { return !controllerAwake() || !glueClocked(); });
    if (gWedgeSimAtMs && nowNs() / 1000000 >= gWedgeSimAtMs) {
      gWedgeSimAtMs = 0;
      gGadget.markWedged("simulated: piano-usb-wedge-sim, as a timed-out endpoint command", gArgs.wedgeSim);
    }
    if (gGadget.wedged()) {
      const bool drained = quiesceDeviceIrq(0);
      if (!faultParked) {
        gGadget.abandonSession();   // drops carrier and flushes the TX/RX queues without touching DMA
        clearDomainSession();
        faultParked = true;
      }
      if (!drained) {
        gWake.wait(seen, 20);
        continue;
      }
      if (clocked && gRecovery.exhausted() && gGadget.deviceRole())
        gRecovery.observeLink(dwc3::dstsLinkState(gHal.rd(dwc3::DSTS)));
      if (const uint32_t wait = gRecovery.waitMs(nowNs() / 1000000, clocked)) {
        gWake.wait(seen, wait);
        continue;
      }
      if (controllerAwake() && glueClocked()) wedgeRecover();
      faultParked = gGadget.wedged();
      lastReport = nowNs();
      continue;
    }
    faultParked = false;
    const uint32_t configured = gGadget.configured() ? 1u : 0u;
    const uint32_t net = gGadget.netLinkUp() ? 1u : 0u;
    const uint32_t old = __atomic_exchange_n(&gDomainConfigured, configured, __ATOMIC_ACQ_REL);
    const uint32_t oldNet = __atomic_exchange_n(&gDomainNet, net, __ATOMIC_ACQ_REL);
    if (gArgs.smmu == 2 && (configured != old || net != oldNet))
      note("usb-a2b gadget CDC configured %u network %u reclaim %u domain-valid %u", configured, net, gHandoffReclaims, identityVerify());
    const uint64_t ns = nowNs();
    if (ns - lastReport > 1000000000ull) {   // DSTS once a second while it changes (link state before the first reset)
      lastReport = ns;
      const uint32_t dsts = gHal.rd(dwc3::DSTS);
      // Ignore the frame number and COREIDLE: COREIDLE follows the console's own traffic, so it made a line a second, and with it
      // more traffic, for as long as the console streamed (desk1: 5000 of these lines in 20 minutes).
      constexpr uint32_t kNoise = 0x3fff8u | dwc3::DSTS_COREIDLE;
      if ((dsts & ~kNoise) != (gLastDsts & ~kNoise))
        gHal.note("DSTS %08x (link state %u, connected speed %u), %u events so far", dsts, dwc3::dstsLinkState(dsts), dsts & 7u,
             gGadget.stats.events);
      gLastDsts = dsts;
    }
    const uint64_t now = ns / 1000000;
    const uint32_t link = dwc3::dstsLinkState(gHal.rd(dwc3::DSTS));
    Earliest due;
    if (needsBackstop(gGadget.hostThere(), link, gCompletionLine.live(coreInterrupt))) due.add(now + kBackstopMs);
    if (logAgain && !dwc3::linkSuspended(link)) due.add(now + 1);
    if (const uint64_t tick = gGadget.tickDueUs()) due.add(tick / 1000 + 1);
    due.add(gWatch.dueMs());
    if (const uint64_t follow = gFollow.dueUs()) due.add(follow / 1000 + 1);
    due.add(gWedgeSimAtMs);
    if (__atomic_load_n(&gColdAsk, __ATOMIC_ACQUIRE)) due.add(__atomic_load_n(&gColdAskAtMs, __ATOMIC_RELAXED));
    taken = __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE);
    timedOut = !waitForDeviceWork(gWake, seen, due, now, armDeviceEvents);
    const bool byIrq = __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE) != taken;
    wakes.count(byIrq ? pianoirq::Woke::irq : timedOut ? pianoirq::Woke::timeout : pianoirq::Woke::kick);
    pianoirq::WakeStats::Window w;
    if (wakes.due(nowNs() / 1000000, &w)) {
      gHal.note("idle: %u wakeups in %u s, irq %u (kick %u, timer %u; link state %u, configuration %u; suspended-link reconnects %u failed "
                "%u recovered %u; SPI 133 count %llu, late %u%s)", w.wakeups, w.seconds, w.irqs, w.kicks, w.timeouts, link,
                gGadget.stats.configuration, gGadget.stats.suspReconnects, gGadget.stats.suspReconnectFailed, gGadget.stats.suspRecovered,
                (unsigned long long)__atomic_load_n(&gIrqTaken, __ATOMIC_RELAXED), __atomic_load_n(&gIrqLate, __ATOMIC_RELAXED),
                gCompletionLine.live(coreInterrupt) ? "" : "; the line is off");
    }
  }
}

}  // namespace

// This kext's one SPMI lock, on the shared words with its tag (PianoSpmi.h declares it: under -fapple-kext the header's `inline`
// variable was a private copy in every translation unit, so the kext's counts would have been split between them). At file scope,
// after the anonymous namespace the SPMI helpers above live in.
constinit PianoSpmiLock piano_spmi_kext_lock = piano_spmi_kext_lock_init();

// UsbNet.h: PianoUsbNet.cpp's queues wake the USB thread.
void pianonet::usbKick() { gWake.kick(); }

// ---------------------------------------------------------------------------------------------- HID input (piano-usb-hid=1)
// A keyboard (+ consumer keys) and a relative pointer for macOS, fed by the Mac's commands on port 2 (HidInput.h). The class is the
// pattern of PianoInput's PianoHIDDevice and PianoKeyboard's PianoKeyboardHID (the IOHIDDevice subclass proven on this kernel
// collection, vtable checked at link time; UPSTREAM); the report descriptors are PianoKeyboard's (HidDescriptors.h: kind 0 the
// keyboard, 1 the pointer), so the reports are the cover's. Own product ID and names; nothing typed is ever logged, only counts.
namespace {
constexpr uint32_t kHidProductId = 0x5055;   // 'PU'; vendor 0x1AF4 as PianoInput/PianoKeyboard (tooling/k27/kext/PianoDwc3.json)
const char *const kHidProducts[2] = {"Piano USB Keyboard", "Piano USB Pointer"};
inline const pianokeyboard::DeviceInfo &hidShape(uint8_t kind) { return pianokeyboard::deviceInfo(pianokeyboard::Kind(kind)); }
}  // namespace

class PianoUsbHID : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoUsbHID)

public:
  uint8_t fKind = 0;
  // A pointer report macOS took was the user's doing: hidSend tickles IOHIDSystem through this (PianoHidActivity.h).
  pianohid::SystemUserActivity fActivity;

  bool publishProperties(IOService *provider) override
  {
    // IOHIDDevice::publishProperties clears Built-In on a USB-transport IOHIDDevice whose provider lacks Built-In.
    // Re-assert Built-In before start() creates IOHIDInterface / IOHIDEventDriver and registers the service.
    return IOHIDDevice::publishProperties(provider) && setProperty(kIOHIDBuiltInKey, true);
  }
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override
  {
    *descriptor = IOBufferMemoryDescriptor::withBytes(hidShape(fKind).descriptor, hidShape(fKind).descriptorBytes, kIODirectionNone);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
  }
  OSString *newTransportString() const override { return OSString::withCString("USB"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString(kHidProducts[fKind]); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(pianokeyboard::kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kHidProductId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x50550000u | fKind, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(hidShape(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(hidShape(fKind).usage, 32); }
  // The keyboard's LED report (Caps Lock and the rest): taken and dropped, so macOS sees no error.
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override
  {
    return report && reportType == kIOHIDReportTypeOutput && fKind == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
  }
};

OSDefineMetaClassAndStructors(PianoUsbHID, IOHIDDevice)

namespace {
IONotifier *gHidPublished;

static pianogpuboost::InputBoostSender gGpuBoost;   // zero-initialised: PianoA830's piano-gpu-boost (PianoGpuBoost.h)

bool hidSend(uint8_t kind, const uint8_t *bytes, unsigned length)
{
  PianoUsbHID *hid = gHidDevice[kind];
  if (!hid) return false;
  gPerfInput.notify(kind == 0 ? pianoperf::kKeyboard : pianoperf::kPointer);
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  const IOReturn rc = report ? hid->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  if (rc == kIOReturnSuccess) {
    gGpuBoost.note();
    // The pointer's report is user activity for IOHIDSystem (ledger 25): a move is not counted without this, a key is.
    if (kind != 0) hid->fActivity.tickle(hid);
  }
  if (rc != kIOReturnSuccess && ++gHid.sendErrors <= 5) {
    char line[96];
    snprintf(line, sizeof line, "hid: %s handleReport %#x", kHidProducts[kind], rc);
    noteLater(line);
  }
  return rc == kIOReturnSuccess;
}

void hidReleaseAll()
{
  const uint8_t keyboard[kKeyboardReportBytes] = {kReportKeyboard}, consumer[kConsumerReportBytes] = {kReportConsumer};
  const uint8_t pointer[kPointerReportBytes] = {};
  hidSend(0, keyboard, sizeof keyboard);
  hidSend(0, consumer, sizeof consumer);
  hidSend(1, pointer, sizeof pointer);
}

// One reply line to the Mac (port 2), dropped while the Mac does not have the port open. Never carries what was sent.
void hidReply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void hidReply(const char *fmt, ...)
{
  char line[96];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > int(sizeof line) - 2) n = int(sizeof line) - 2;
  line[n++] = '\n';
  IOLockLock(gLock);
  if (gLines[kPortInput] & 1) gTx[kPortInput].put(reinterpret_cast<const uint8_t *>(line), uint32_t(n));
  IOLockUnlock(gLock);
  usbKick();
}

void hidCounts(const char *why)
{
  char line[200];
  snprintf(line, sizeof line, "hid: %s: %u commands (keyboard %u, consumer %u, pointer %u), %u releases, %u auto-releases, %u bad lines, "
           "%u send errors", why, gHid.commands, gHid.keyboard, gHid.consumer, gHid.pointer, gHid.releases, gHid.autoReleases, gHid.errors,
           gHid.sendErrors);
  noteLater(line);
}

// The commands, off the USB thread: what handleReport costs never delays EP0 or the console.
void hidThread(void *, wait_result_t)
{
  LineAssembler lines;
  pianobacklight::KeyWatch brightness;
  bool keys = false, consumer = false, buttons = false;
  uint64_t last = nowNs(), reported = 0;
  uint32_t reportedCommands = 0;
  for (;;) {
    uint8_t buf[256];
    IOLockLock(gLock);
    if (!gRx2.used() && !gHidReleaseWanted) {
      // 100 ms only while something is held (the auto-release); commands and a closed port wake the thread themselves, so
      // otherwise it sleeps (it used to wake 10 times a second for nothing; docs/power-irq.md).
      const uint32_t waitMs = keys || consumer || buttons ? 100 : gHid.commands != reportedCommands ? 1000 : 0;
      if (waitMs) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
        IOLockSleepDeadline(gLock, &gRx2, deadline, THREAD_UNINT);
      } else {
        IOLockSleep(gLock, &gRx2, THREAD_UNINT);
      }
    }
    const uint32_t n = gRx2.get(buf, sizeof buf);
    const uint64_t session = gHidSession;
    const bool release = gHidReleaseWanted;
    gHidReleaseWanted = false;
    IOLockUnlock(gLock);
    if (n) usbKick();   // room for the input port's next bulk OUT transfer
    if (release) {
      if (keys || consumer || buttons) { hidReleaseAll(); ++gHid.releases; }
      keys = consumer = buttons = false;
      lines = LineAssembler();
      brightness = pianobacklight::KeyWatch();
      hidCounts("port closed");
    }
    for (uint32_t i = 0; i < n; ++i) {
      const int r = lines.push(char(buf[i]));
      if (r < 0) { ++gHid.errors; hidReply("err long"); }
      if (r <= 0) continue;
      IOLockLock(gLock);
      const bool current = session == gHidSession;
      IOLockUnlock(gLock);
      if (!current) break;
      const HidCommand c = parseHidCommand(lines.line());
      last = nowNs();
      bool sent = true;
      switch (c.op) {
      case HidOp::keyboard: sent = hidSend(0, c.report, c.bytes); keys = c.keysDown; ++gHid.keyboard; break;
      case HidOp::consumer: sent = hidSend(0, c.report, c.bytes); consumer = c.keysDown; ++gHid.consumer; break;
      case HidOp::pointer: sent = hidSend(1, c.report, c.bytes); buttons = c.keysDown; ++gHid.pointer; break;
      case HidOp::release: hidReleaseAll(); keys = consumer = buttons = false; ++gHid.releases; break;
      case HidOp::status:
        hidReply("status keyboard %u pointer %u commands %u errors %u", gHidDevice[0] != nullptr, gHidDevice[1] != nullptr, gHid.commands,
                 gHid.errors + gHid.sendErrors);
        continue;
      default:
        ++gHid.errors;
        hidReply("err %s", c.error ? c.error : "?");
        continue;
      }
      // piano-backlight-keys=1: the brightness usages and Right Ctrl + 1/2 also step the panel backlight (PianoBacklightClient.h);
      // the reports went to macOS as always.
      if (pianobacklight::keysEnabled()) {
        if (c.op == HidOp::release) brightness = pianobacklight::KeyWatch();
        pianobacklight::step(c.op == HidOp::consumer ? brightness.consumer(uint16_t(c.report[1] | c.report[2] << 8))
                             : c.op == HidOp::keyboard ? brightness.keyboard(c.report) : 0, "the Mac's keyboard (PianoDwc3 HID)");
      }
      ++gHid.commands;
      if (sent) hidReply("ok %u", gHid.commands);
      else hidReply("err hid");
    }
    const uint64_t now = nowNs();
    if ((keys || consumer || buttons) && now - last > uint64_t(gArgs.hidHold) * 1000000ull) {
      hidReleaseAll();
      keys = consumer = buttons = false;
      ++gHid.autoReleases;
      hidCounts("held past piano-usb-hid-hold, released");
    }
    if (gHid.commands != reportedCommands && now - reported > 10000000000ull) {   // counts only, at most every 10 s
      reported = now;
      reportedCommands = gHid.commands;
      hidCounts("activity");
    }
  }
}

bool hidEventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (PianoUsbHID *hid = OSDynamicCast(PianoUsbHID, provider)) {
      note("hid: event service %s published on %s: macOS has it", service->getMetaClass()->getClassName(), kHidProducts[hid->fKind]);
      break;
    }
  return true;
}

// Both devices under the PianoDwc3 service, as PianoInput and PianoKeyboard attach and start theirs.
bool publishHid(IOService *owner)
{
  for (uint8_t k = 0; k < 2; ++k) {
    PianoUsbHID *hid = OSTypeAlloc(PianoUsbHID);
    if (hid) hid->fKind = k;
    if (!hid || !hid->init(nullptr)) {
      OSSafeReleaseNULL(hid);
      note("hid: %s: init failed", kHidProducts[k]);
      return false;
    }
    hid->setProperty(kIOHIDBuiltInKey, true);
    if (!hid->attach(owner)) {
      OSSafeReleaseNULL(hid);
      note("hid: %s: attach failed", kHidProducts[k]);
      return false;
    }
    if (!hid->start(owner)) {
      hid->detach(owner);
      OSSafeReleaseNULL(hid);
      note("hid: %s: IOHIDDevice::start failed", kHidProducts[k]);
      return false;
    }
    gHidDevice[k] = hid;
    note("hid: %s: vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor (PianoKeyboard's), registry ID %#llx", kHidProducts[k],
         pianokeyboard::kVendorId, kHidProductId, hidShape(k).usagePage, hidShape(k).usage, hidShape(k).descriptorBytes,
         hid->getRegistryEntryID());
  }
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    gHidPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, hidEventServicePublished, nullptr, nullptr);
    matching->release();
  }
  return true;
}
}  // namespace

// ------------------------------------------------------------------------------------------------------------- the service
class PianoDwc3 : public IOService {
  OSDeclareDefaultStructors(PianoDwc3)
public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void systemWillShutdown(IOOptionBits message) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(PianoDwc3, IOService)

// "piano-usb-handoff" (UsbHandoff.h): param1 the ask, param2 uint32_t * for the state after, param3 the wait in ms (at most 5000).
// Unsupported without piano-usb-handoff=1 (the controller stays PianoDwc3's).
IOReturn PianoDwc3::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                         void *param4)
{
  if (functionName && functionName->isEqualTo(kUsbCompletionIrqFunction)) {
    auto *handler = static_cast<CompletionHandler *>(param1);
    auto **line = static_cast<UsbCompletionLine **>(param2);
    if (!handler || !line || !gArgs.handoff ||
        __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE) != kHoReleased) return kIOReturnNotReady;
    if (!gCompletionLine.bind(*handler, [] {
          return __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE) == kHoReleased;
        })) return kIOReturnNotReady;
    *line = &gCompletionLine;
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kDomainFunction)) {
    auto *info = static_cast<DomainInfo *>(param1);
    if (!info || info->version != 1 || gArgs.smmu != 2) return kIOReturnUnsupported;
    info->state = uint32_t(gDomain.state);
    if (gDomain.borrow()) info->fsr = smmuRead(gIdentity.cb() + pianousbhost::kCbFsr);
    info->slot = gIdentity.slot; info->bank = gIdentity.bank; info->asid = gIdentity.asid; info->table = gIdentityPa;
    info->configured = __atomic_load_n(&gDomainConfigured, __ATOMIC_ACQUIRE) != 0;
    info->net = __atomic_load_n(&gDomainNet, __ATOMIC_ACQUIRE) != 0;
    return identityVerify() ? kIOReturnSuccess : kIOReturnNotReady;
  }
  if (!functionName || !functionName->isEqualTo(kHandoffFunction))
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
  uint32_t *state = static_cast<uint32_t *>(param2);
  if (!gArgs.handoff || gArgs.level < 2) {
    if (state) *state = kHoOff;
    return kIOReturnUnsupported;
  }
  const uint32_t ask = uint32_t(uintptr_t(param1));
  uint32_t waitMs = uint32_t(uintptr_t(param3));
  if (waitMs > 5000) waitMs = 5000;
  // Only an ask the thread can act on now is left for it: a release asked while the takeover still runs, or during a system sleep,
  // is not kept for later (the caller may have changed its mind by then, and nobody would reclaim). "state" and "cancel" withdraw a
  // pending ask; a release the thread already took is waited out on a cancel, so the caller sees released or device and acts on it.
  if (ask == kAskState || ask == kAskCancel) handoffReplaceAsk(gHandoffAsk, kAskRelease, kAskState);
  const uint32_t current = handoffReportedState(gHandoffAsk, gHandoffState);
  if (ask == kAskRelease && controllerAwake() && handoffDecide(current, ask) == HandoffDo::release &&
      handoffReplaceAsk(gHandoffAsk, kAskState, kAskRelease)) {
    gWake.kick();
  } else if (handoffClaimReclaim(gHandoffState, current, ask)) {
    __atomic_store_n(&gHandoffAsk, ask, __ATOMIC_RELEASE);
    gWake.kick();
  } else if (!(current == kHoReclaiming && ask == kAskReclaim) && !(current == kHoReleasing && ask == kAskCancel)) {
    if (state) *state = handoffReportedState(gHandoffAsk, gHandoffState);
    return kIOReturnSuccess;
  }
  const uint64_t until = nowNs() + uint64_t(waitMs) * 1000000ull;
  for (;;) {
    const uint32_t s = __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE);
    if (handoffSettled(ask, handoffReportedState(gHandoffAsk, gHandoffState)) || nowNs() >= until) break;
    assert_wait_timeout((event_t)&gHandoffState, THREAD_UNINT, 10, kMillisecondScale);
    if (__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE) != s) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
  if (state) *state = handoffReportedState(gHandoffAsk, gHandoffState);
  return kIOReturnSuccess;
}

// PianoUsbHost's USB-C port word is there: the USB thread's next pass follows it.
bool usbcPublished(void *, void *, IOService *, IONotifier *)
{
  usbKick();
  return true;
}

IOService *PianoDwc3::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

void PianoDwc3::systemWillShutdown(IOOptionBits message)
{
  if (message == kIOMessageSystemWillPowerOff && gBootflagLock) {
    IOLockLock(gBootflagLock);
    if (erhai_boot_clear_on_poweroff(gMailbox.pending))
      (void)gMailbox.next(0, journalRequest, writeFlagLocked);
    IOLockUnlock(gBootflagLock);
  }
  // An orderly restart is no failed start, however early it comes: the counter still held this start until the desktop was there or
  // 60 s were over, and the next start stopped in fastboot (W-450). A hang, a panic and a forced power-off do not come through here.
  if ((message == kIOMessageSystemWillRestart || message == kIOMessageSystemWillPowerOff) && gBootflagLock && gBootguardClear == 1)
    (void)bootguardClearOnce("orderly restart or shutdown");
  IOService::systemWillShutdown(message);
}

bool PianoDwc3::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-usb=%u phy=%u smmu=%u utmi=%u delay=%u shell=%u hid=%u net=%u (DWC3 %#llx, SMMU stream %#x, %s)",
       gArgs.level, gArgs.phy, gArgs.smmu, gArgs.utmi, gArgs.delay, gArgs.shell, gArgs.hid, gArgs.net,
       pianohw::kDwc3, pianohw::kUsbStream, "controller interrupt");
  // The unit's own gadget identity (docs/drivers/usb-device-debug.md multi-unit section): ADT /chosen piano-hw-serial
  // (make-piano-adt.py --hw-serial, the unit's 8-hex ABL fastboot serial). Without the property (VM, older ADT) the legacy
  // constants stand: iSerialNumber "PIANODBG", MACs 02:50:49:41:4e:02/03 — the device as it has always shown itself. The
  // property's value is hardware identity already exposed by fastboot; it is never logged.
  {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *d = chosen ? OSDynamicCast(OSData, chosen->getProperty("piano-hw-serial")) : nullptr;
    const bool ok = d && setUnitHwSerial(d->getBytesNoCopy(), d->getLength());
    if (chosen) chosen->release();
    const UnitIdentity &id = unitIdentity();
    note("start: unit identity %s (USB serial %s, net MACs %02x:%02x:%02x:%02x:%02x:%02x / %02x:%02x:%02x:%02x:%02x:%02x)",
         ok ? "from the ADT's piano-hw-serial" : "the legacy constants (no piano-hw-serial in the ADT)", id.serial,
         id.netDeviceMac[0], id.netDeviceMac[1], id.netDeviceMac[2], id.netDeviceMac[3], id.netDeviceMac[4], id.netDeviceMac[5],
         id.netHostMac[0], id.netHostMac[1], id.netHostMac[2], id.netHostMac[3], id.netHostMac[4], id.netHostMac[5]);
  }
  note("start: controller recovery (USB-WEDGE.md): EP0 left with SET STALL; a command that does not complete -> RUN_STOP off, DCTL.CSFTRST, "
       "the device side again (at most %u in a row); piano-usb-wedge-sim=%u", UsbRecovery::kTries, gArgs.wedgeSim);
  note("start: piano-usb-cold=%s%s steps=%#x sim=%#x wait=%u s (the cold start, UsbCold.h: %s)", cold::modeName(gArgs.cold),
       gArgs.coldKnown ? "" : " (an unknown value: auto)", gArgs.coldSteps, gArgs.coldSim, gArgs.coldWait,
       gArgs.cold == cold::Mode::inherited ? "never; the inherited state only, as before" : gArgs.cold == cold::Mode::always ? "always" :
       "when the inherited state is not a running device controller, or no host comes");
  if (gArgs.coldSim && gArgs.level < 2) note("piano-usb-cold-sim needs piano-usb=2: no test hook");
  if (gArgs.hid && gArgs.level < 2) note("piano-usb-hid needs piano-usb=2: no HID input");
  if (gArgs.net && gArgs.level < 2) note("piano-usb-net needs piano-usb=2: no network function");
  setProperty("piano-usb", gArgs.level, 32);
  bootflagStart();   // machdep.piano_sdam_survey / machdep.piano_bootflag, at every piano-usb level (T-16)
  gLock = IOLockAlloc();
  gSleepLock = IOLockAlloc();   // the sleep guard: QSCRATCH writes (the takeover, a monitor poke) and setPowerState
  gFollow.enabled = gArgs.ucsiDetach != 0;
  note("start: piano-usb-ucsi-detach=%u: %s", gArgs.ucsiDetach, gArgs.ucsiDetach ?
       "the VBUS/session override follows the USB-C presence (PianoUsbHost's word): on for a computer or a charger, off for an empty "
       "port and for a device of ours, on until the first answer and after 15 s without one; never off while a host drives the bus" :
       "the override is always on");
  if (!gLock || !gSleepLock) return false;
  stage(1, "probe: GCC and TCSR (read only)");
  if (!probeClocks()) { stage(-1, "probe: GCC map"); return true; }
  if (gCoreClocked) {
    stage(2, "probe: DWC3 core and QSCRATCH (read only)");
    probeCore();
    if (gArgs.phyread) {
      IOSleep(20);
      stage(3, "probe: M31 PHY (read only)");
      probePhy();
    }
  }
  if (gArgs.spmi) {
    IOSleep(20);
    stage(4, "probe: eUSB2 repeater over SPMI (read only)");
    probeRepeater();
  }
  logInit();
  if (gArgs.level < 2) {
    if (gArgs.smmu) {
      IOSleep(20);
      stage(5, "probe: SMMU (read only)");
      probeSmmu();
    }
    // What the cold start would find (read only; at level 2 the USB thread reads it again before its decision).
    if (coldMap()) {
      ColdHal h;
      cold::report(h, cold::inspect(h, gArgs.spmi != 0), gArgs.cold, gArgs.spmi != 0);
    }
    stage(9, "probe done (piano-usb=1: nothing written)");
    setProperty("piano-usb-stage", uint64_t(uint32_t(piano_dwc3_stage)), 32);
    return true;
  }
  // The SMMU write happens here, on the matching thread right after NativeUfs's (piano's other SMMU user), not later from
  // another thread (ShengUfs's note: the stream-match registers were not safe to touch later). Its MMIO needs the USB30 bus window:
  // a core the boot path left unclocked gets the cold start's c1 and c2 first (power, clocks, the stopped device role; UsbCold.h
  // prepareIdentityAtBoot), the USB thread finishes c3..c5. A clocked core (ABL fastboot) keeps the old order.
  const bool prepare = cold::prepareIdentityAtBoot(gCoreClocked, gArgs.smmu, gArgs.cold);
  if (prepare) {
    note("shared domain: the core is not clocked: the USB30 clocks and the stopped device role first (cold start c1, c2)");
    ColdHal h;
    gColdRan = true;
    if (!coldMap() || !cold::prepareColdStart(h, gArgs.coldSteps, gColdLast) || !glueClocked()) {
      stage(-6, "shared domain: could not prepare a clocked and stopped USB device (its 'cold cN FAILED' line names the step)");
      return true;
    }
    gCoreClocked = true;
  }
  if (gArgs.smmu) {
    IOSleep(20);
    stage(6, gArgs.smmu == 2 ? "SMMU: shared SID 0x40 identity domain" : "SMMU: stream 0x40 bypass");
    if (gArgs.smmu == 2) {
      if (!identitySetup()) {
        // Only this owner may use the known gadget bypass as a failed-prepare
        // fallback, with DMA halted and the attempted S1 transaction unwound.
        // Borrowers see failed/held forever and cannot enter host mode.
        if (!gIdentityQuiesced || gIdentityTx.held || !smmuSetup()) {
          stage(-6, "shared domain failed and gadget fallback unconfirmed; held for boot guard");
          return true;
        }
        gArgs.smmu = 1;
        note("usb-a2b domain unavailable: verified gadget bypass restored; host loan disabled");
      }
    } else if (!smmuSetup()) { stage(-6, "SMMU: stream 0x40 bypass (piano-usb-smmu=0 skips it)"); return true; }
  }
  if (!ringAlloc(gTx[0], 256 * 1024) || !ringAlloc(gTx[1], 64 * 1024) || !ringAlloc(gRx1, 64 * 1024)) { stage(-7, "ring buffers"); return true; }
  thread_t thread = nullptr;
  if (ringAlloc(gNotes, 64 * 1024) && kernel_thread_start(noteThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  else gNotes.buf = nullptr;   // notes stay synchronous
  if (kernel_thread_start(monitorThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  if (gArgs.shell && kernel_thread_start(shellThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  // piano-usb-hid=1: the keyboard and the pointer (as PianoInput publishes its device: from start), their command thread, and so the
  // third port. Without the rings or the thread the device keeps its two ports.
  if (gArgs.hid) {
    stage(7, "HID input: keyboard and pointer (piano-usb-hid=1)");
    if (!ringAlloc(gTx[kPortInput], 4096) || !ringAlloc(gRx2, 16 * 1024) ||
        kernel_thread_start(hidThread, nullptr, &thread) != KERN_SUCCESS) {
      note("hid: no rings or thread: the input port is left out");
      gArgs.hid = 0;
    } else {
      thread_deallocate(thread);
      if (!publishHid(this)) note("hid: the devices are not there; the input port answers \"err hid\"");
    }
  }
  // piano-usb-net=1: the queues now (the USB thread uses them from its first enumeration), the Ethernet controller from a thread
  // once IOBSD is up (PianoUsbNet.cpp), under this service. Without them the device keeps its ACM-only shape.
  if (gArgs.net) {
    if (!pianonet::init(&gGadget.netStats, gArgs.netTxFlow == 1) || !pianonet::startThread(this)) {
      note("net: no queues or thread: the network function is left out");
      gArgs.net = 0;
    } else {
      note("net: CDC-NCM network function requested (piano-usb-net=1): MAC %02x:%02x:%02x:%02x:%02x:%02x here, %02x:%02x:%02x:%02x:%02x:%02x "
           "on the Mac", unitIdentity().netDeviceMac[0], unitIdentity().netDeviceMac[1], unitIdentity().netDeviceMac[2],
           unitIdentity().netDeviceMac[3], unitIdentity().netDeviceMac[4], unitIdentity().netDeviceMac[5],
           unitIdentity().netHostMac[0], unitIdentity().netHostMac[1], unitIdentity().netHostMac[2], unitIdentity().netHostMac[3],
           unitIdentity().netHostMac[4], unitIdentity().netHostMac[5]);
    }
  }
  if (gArgs.handoff)
    note("hand-off: piano-usb-handoff=1: PianoUsbHost may borrow the controller for host mode (released and reclaimed on its ask)");
  if (OSDictionary *matching = IOService::resourceMatching(UsbcPresence::kResource)) {
    IOService::addMatchingNotification(gIOPublishNotification, matching, usbcPublished, nullptr);
    matching->release();
  }
  if (kernel_thread_start(usbThread, prepare ? &gColdLast : nullptr, &thread) != KERN_SUCCESS) { stage(-8, "USB thread"); return true; }
  thread_deallocate(thread);
  note("system sleep: in the power tree (%#x): a soft disconnect and the USB clocks off at every sleep, a full restore at the wake",
       pianopower::join(this));
  registerService();   // PianoUsbHost's platform function (UsbHandoff.h), and the power parent of the drivers on the PHY's clocks
  return true;
}

// docs/power.md 4. off: the USB thread disconnects the gadget and stops its clocks, and this waits for it (at most 500 ms); before the
// takeover, and while the controller is lent, nothing is to do. on: asynchronous, the thread restores the hardware first.
IOReturn PianoDwc3::setPowerState(unsigned long state, IOService *)
{
  if (!gSleepLock) return pianopower::kAckNow;
  IOLockLock(gSleepLock);
  if (state == pianopower::kOff) {
    if (!gRunning) {
      gSleep.off(false);
      IOLockUnlock(gSleepLock);
      note("sleep: before the takeover: it runs after the wake");
      return pianopower::kAckNow;
    }
    gSleepAsk = kAskOff;
    const uint32_t seq = ++gSleepSeq;
    gCompletionLine.quiesce(coreInterrupt);
    IOLockUnlock(gSleepLock);
    usbKick();
    IOLockLock(gSleepLock);
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    while (gSleepDone != seq && IOLockSleepDeadline(gSleepLock, &gSleepDone, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    const bool done = gSleepDone == seq;
    const bool gated = done && gSleepGated;
    IOLockUnlock(gSleepLock);
    // A USB clock left running holds the NoC the sleep set withdraws (k27 0205): the AOP then never finishes it and the SoC resets.
    if (!gated) {
      note("sleep: USB quiescence unconfirmed (%s); SPI 133 is masked", done ? "its clocks are still on" : "no answer in 500 ms");
      pianopower::cancelSystemSleep("PianoDwc3", "USB interrupt or controller quiescence unconfirmed");
    }
    return pianopower::kAckNow;
  }
  if (gSleep.state() == SleepState::awake) {
    if (gSleepAsk == kAskOff) {   // wake overtook an off the USB worker had yet to claim
      gSleepAsk = kAskNone;
      gSleepDone = gSleepSeq;
      IOLockWakeup(gSleepLock, &gSleepDone, false);
    }
    IOLockUnlock(gSleepLock);
    return pianopower::kAckNow;
  }
  if (!gRunning) {   // asleep before the takeover: it may run now
    gSleep.on(true);
    IOLockWakeup(gSleepLock, &gSleep, false);
    IOLockUnlock(gSleepLock);
    return pianopower::kAckNow;
  }
  gSleepAsk = kAskOn;
  ++gSleepSeq;
  IOLockUnlock(gSleepLock);
  usbKick();
  return pianopower::kAckNow;
}
