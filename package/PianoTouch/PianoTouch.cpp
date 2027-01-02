// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoTouch: the Xiaomi Pad 8 Pro touch screen (Novatek NT36532E, a TDDI with host-processed "THP" touch) for macOS 27 on piano
// (SM8750), native at EL1. The controller sits on QUP1 serial engine 2 (spi@a88000, chip select 0, GPIO40-43), raises GPIO162 for
// every frame, and is powered with the panel (no rail of its own: nothing is voted). It has no flash for its touch firmware: the host
// downloads the panel's image (BOE or CSOT by GPIO100, staged by tooling/k27/build-native-piano-touch.sh from an ignored out/ copy,
// never committed) into its SRAM at every start; it then streams raw 40 x 60 matrices that TouchMatrix.h turns into contacts,
// TouchTrack.h follows them (stable IDs, palms rejected) and every followed finger is a touch of macOS's native touch screen
// (TouchScreenHid.h's HID multi-touch Touch Screen, TouchNative.h's slots; macOS makes the gestures: docs/drivers/touch.md §17).
//
// Steps (each logs "PianoTouch: step N ..." before it touches anything; "FAILED at step N" when it stops there):
//   1 survey     read only: the six pins, the GCC votes/branches/rate of SE2, SE2's registers when its clocks run, the SMMU entry
//                of QUP1's stream 0xa3, the built-in firmware images
//   2 smmu       (start(), the matching thread, as PianoDwc3 and NativeUfs do theirs) stream 0xa3 through a bypass context bank,
//                for SE2's DMA engine (only when the GENI bus may be used)
//   3 bus        GENI: the SE2 clock votes (0x52008 under PianoA830's lock word), the rate, the engine (SE DMA when its FIFO is
//                disabled, FIFO otherwise), polled, mode 0; a loopback self-test; the pins to qup1_se2. Or SPI by hand on the same
//                pins (piano-touch-bus=2, or automatically when the GENI bus fails at this step or the next)
//   4 identify   engine reset, the trim-ID loop, the memory map (Nt36532.h)
//   5 firmware   GPIO100 picks the image; the host download with the hardware CRC check (three attempts)
//   6 start      payload length, firmware info, calibration wait, stylus scanning off, idle-baseline update, operating mode
//   7 frames     GPIO162 rising-edge latch only. Follow display publication and power, park during sleep, reload SRAM before
//                rearming, and restore after controller watchdog (TouchWorker.inc).

//
// Boot arguments (PianoDriverDefaults.h selects the native screen at level 2):
//   piano-touch=1            steps 1-7; frame statistics and contacts in the log; nothing goes to macOS
//   piano-touch=2            the same and the native touch screen: every finger a touch of it (docs/drivers/touch.md §17); positions
//                            are then not logged (taps at the login window could spell a password on an on-screen keyboard);
//                            piano-touch-trace=1 logs them
//   piano-touch-palm=N       a blob of N nodes or more is a palm (default 48; 0: no palm rejection by size)
//   piano-touch-confirm=N    frames a new contact needs (default 2; 1..5); piano-touch-fast=P: a first peak of P counts at once
//                            (default twice the threshold; 0: never)
//   piano-touch-cpu-hold=US  the CPU latency hold while the panel is busy (default 2000; 0: none)
//   piano-touch-stop=N       stop before step N (2: the read-only survey alone; 4: the bus up and tested, the controller untouched)
//   piano-touch-bus=N        0 GENI, falling back to SPI by hand (default); 1 GENI only; 2 SPI by hand only
//   piano-touch-khz=K        the SPI rate (default 19200, the DT's maximum and the stock driver's rate on both panels; 1000..19200). A
//                            start whose identification or firmware does not get through goes on at 9600
//   piano-touch-seirq=N      the engine's interrupt outputs while polled: 2 on (default: the 13T's SE DMA code and K90's driver on
//                            this SE keep them on, their status bits follow them; ArmCpu leaves every unused SPI disabled at the
//                            GIC); 1 off; 0 off, then on if the DMA loopback times out
//   piano-touch-smmu=0       leave the SMMU alone (SE DMA then needs stream 0xa3 to bypass already)
//   piano-touch-loopback=0   no loopback self-test of the engine
//   piano-touch-mode=V       the operating-mode command's value (default 2, the stock driver's idle; 65536: not sent)
//   piano-touch-baseline=0   no idle-baseline update command (default: sent with 1, as the stock driver and Ubuntu; 0 before
//                            2026-11-12)
//   piano-touch-threshold=T  the contact threshold of the decoder (default 200)
//   piano-touch-flip=B       auto (default: Y reversed on both BOE and CSOT panels; the calibration's panel wins over
//                            gpio100 for panel selection, and its invert_y over both); 0..3 explicit: bit 0 X, bit 1 Y flipped
//   piano-touch-poll=MS      wait for a busy SE2 when parking the panel (default 1)
//   piano-wake-log=S         the "idle: N wakeups" line every S seconds (default 60, 0 none; shared with the other drivers)
//   piano-touch-trace=1      more frame headers, and contact positions at level 2
//   piano-touch-inject-ms=MS the frame period of the scripts that root plays through machdep.piano_touch_inject for tests
//                            (TouchInject.h; default 8; 4..50)
// The native touch screen (TouchScreenHid.h, TouchNative.h; private host-checks 20261122-touch NATIVE-TOUCH.md) is the only device at
// piano-touch=2: a HID multi-touch Touch Screen that IOHIDEventDriver takes and WindowServer turns into direct touches, every finger
// in a slot of its own; machdep.piano_touch_native reads its state (root: axes=panel|desktop, uuid=U).
//   piano-touch-native-axes=0 its positions in the rotated desktop's axes (default 1: the panel's own; BackBoard applies the display's
//                            rotation to a digitizer's positions itself, touch-native2's 90-degree taps; also "axes=panel|desktop" there)
//   piano-touch-native-uuid=U the display UUID (8-4-4-4-12 hex) the touch screen's event service carries as "displayUUID"; default: the
//                            panel UUID received by notification before publishing the screen.
//                            WindowServer's hit test and its touch-capable display need it (BackBoard files a digitizer without one under
//                            "<main>", which WindowServer's render space cannot resolve: no touch reaches an app; NATIVE-TOUCH.md
//                            sections 8-9). Root may give it at run time too ("uuid=U": the touch screen is published again with it)
//   piano-touch-rotate=0     (default 1) do not follow the display's rotation (package/PianoAuto/TouchRotation.h, docs/drivers/sensors.md
//                            5a.3). By default the platform function "PianoTouchRotation" (param1 = degrees) and the property
//                            "piano-touch-rotation" (0/90/180/270; root or the console user: piano-rotated) are taken, and each contact is
//                            mapped into the rotated desktop from its touch-down on; the virtual trackpad (TouchTrackpad.h) needs it.
//                            With 0 both are refused
// Never: a flash write (the controller has none for the touch firmware), a panel command, a regulator vote, a GPIO other than
// 40-43, 100 and 162.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <PianoGpuBoost.h>   // the contacts' floor before HID delivery (TouchNative.h NativeGpuBoost), the per-report hint for the pen
extern "C" void piano_dpu_display_input(void);   // PianoDpu: input ends a still picture's lower rate
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDInterface.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/hidsystem/IOLLEvent.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLocks.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#ifndef kIOClientPrivilegeConsoleUser
#define kIOClientPrivilegeConsoleUser "console"   // xnu IOKitKeysPrivate.h: the caller's user has the session on the console
#endif
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "Nt36532.h"
#include "TouchMatrix.h"
#include "TouchTrack.h"
#include "TouchTrace.h"
#include "PenEvents.h"   // the pen: its type-29 frames, solver, Bluetooth force and tablet events
#include "TouchInject.h"
#include "InjectMove.h"
#include "TouchScreenHid.h"
#include "TouchNative.h"
#include "TouchTrackpad.h"
#include "Se2Bus.h"
#include "PanelNumbers.h"
#include "PianoTouchCalibration.h"   // generated (tooling/k27/gen-touch-calibration.py) into the ignored out/ tree
#include "SmmuStream.h"
#include "TouchWake.h"
#include "TouchDisplaySync.h"
#include "TouchSpiTlmm.h"
static inline void touch_delay_us(unsigned us) { IODelay(us); }
#include "TouchPower.h"
#include "PianoTouchClient.h"   // "PianoTouchContact": the last frame with a finger, for PianoKeyboard's tap veto
#include "../common/PianoIrq.h"
// The power contract (docs/power.md §4): the two power states and pianopower::join. PIANO_TOUCH_LATENCY_HOLD:
// tooling/k27/build-native-piano-touch.sh sets it to 1 when the kernel the KC links (K27_KERNEL) exports
// piano_cpuidle_latency_hold (k27 0061); the KC linker takes no weak imports, so without it the call is not compiled in.
#include <PianoPowerContract.h>
#include <PianoDisplayFollow.h>
#include <PianoPerfInput.h>   // the input boost's event to PianoThermal (2026-11-22)
#include <PianoHidActivity.h>   // the user-activity tickle after a report macOS took: HIDIdleTime, the display's sleep clock (ledger 25)
namespace { pianoperf::InputNotifier gPerfInput; }   // PianoThermal's input boost (PianoPerfInput.h)
#ifndef PIANO_TOUCH_LATENCY_HOLD
#define PIANO_TOUCH_LATENCY_HOLD 0
#endif
extern "C" {
#include "GeniSpi.h"
uint64_t thread_get_runtime_self(void);   // the calling thread's CPU time (mach_absolute_time units), as PianoThermal takes it
}

using namespace pianotouch;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last step reached, negative when it failed there.
volatile int32_t piano_touch_stage = 0;
// The firmware images, from out/native-kexts/PianoTouch/gen/PianoTouchFirmware.c (size 0 when built without one).
extern const uint8_t piano_touch_firmware_boe[], piano_touch_firmware_csot[];
extern const uint64_t piano_touch_firmware_boe_size, piano_touch_firmware_csot_size;
extern const char piano_touch_firmware_boe_sha[], piano_touch_firmware_csot_sha[];
}

namespace {

struct Args {
  uint32_t level, stop, bus, khz, seirq, smmu, loopback, mode, baseline, threshold, flip, pollMs, trace, rotate;
  uint32_t palmNodes, confirm, fastPeak, cpuHoldUs;
  uint32_t pm, display;
  uint32_t injectMs;
  uint32_t nativeAxes;
  char nativeUuid[40];
};
Args gArgs;

// The stock driver's rate on both panels (nvt_ts_probe: max_speed_hz=19200000): a frame takes 2.4 ms. At half of it 5.2 ms, longer than
// the 4.17 ms between two frames with a pen.
constexpr uint32_t kStockKhz = 19200, kHalfKhz = kStockKhz / 2;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

void readArgs()
{
  gArgs.level = bootArg("piano-touch", pianoboot::kDefaultTouchLevel);
  gArgs.stop = bootArg("piano-touch-stop", 0);
  gArgs.bus = clampArg(bootArg("piano-touch-bus", 0), 0, 2);
  gArgs.khz = clampArg(bootArg("piano-touch-khz", kStockKhz), 1000, kStockKhz);
  gArgs.seirq = clampArg(bootArg("piano-touch-seirq", 2), 0, 2);
  gArgs.smmu = bootArg("piano-touch-smmu", 1);
  gArgs.loopback = bootArg("piano-touch-loopback", 1);
  gArgs.mode = bootArg("piano-touch-mode", kIdleOpMode);
  gArgs.baseline = bootArg("piano-touch-baseline", 1);
  gArgs.threshold = clampArg(bootArg("piano-touch-threshold", 200), 20, 5000);
  // piano-touch-flip=auto (or absent, or anything but 0..3) is 4. A string value lands in the buffer as text, a number as an int64.
  char flip[16] = {};
  gArgs.flip = 4;
  if (PE_parse_boot_argn("piano-touch-flip", flip, sizeof flip - 1) && strncmp(flip, "auto", 4) != 0) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= uint64_t(uint8_t(flip[i])) << (8 * i);
    if (v <= 3) gArgs.flip = uint32_t(v);
  }
  gArgs.pollMs = clampArg(bootArg("piano-touch-poll", 1), 1, 50);
  gArgs.trace = bootArg("piano-touch-trace", 0);

  gArgs.rotate = bootArg("piano-touch-rotate", 1);
  // The contacts (TouchTrack.h); 0 turns off what has an "off".
  const uint32_t palm = bootArg("piano-touch-palm", 48);
  gArgs.palmNodes = palm ? clampArg(palm, 8, 2400) : 0;
  gArgs.confirm = clampArg(bootArg("piano-touch-confirm", 2), 1, 5);
  gArgs.fastPeak = clampArg(bootArg("piano-touch-fast", 2 * gArgs.threshold), 0, 30000);
  const uint32_t cpuHold = bootArg("piano-touch-cpu-hold", 2000);
  gArgs.cpuHoldUs = cpuHold ? clampArg(cpuHold, 100, 10000) : 0;
  // The power contract (TouchPower.h): the power tree (system sleep, restart), and the display's state.
  gArgs.pm = bootArg("piano-touch-pm", 1);
  gArgs.display = bootArg("piano-touch-display", 1);
  gArgs.injectMs = clampArg(bootArg("piano-touch-inject-ms", 8), 4, 50);
  gArgs.nativeAxes = bootArg("piano-touch-native-axes", 1) ? 1 : 0;
  // a string boot argument: the display UUID (checked before use: screenUuidValid)
  memset(gArgs.nativeUuid, 0, sizeof gArgs.nativeUuid);
  if (!PE_parse_boot_argn("piano-touch-native-uuid", gArgs.nativeUuid, sizeof gArgs.nativeUuid - 1) || !screenUuidValid(gArgs.nativeUuid))
    gArgs.nativeUuid[0] = 0;
}

TrackConfig trackConfig()
{
  TrackConfig c;
  c.confirm = gArgs.confirm;
  c.fastPeak = int32_t(gArgs.fastPeak);
  c.palmNodes = gArgs.palmNodes;
  c.palmPeaks = gArgs.palmNodes ? 3 : 0;
  return c;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoTouch: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_touch_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at step" : "step", value < 0 ? -value : value, what);
}

const char *hex(const uint8_t *p, unsigned n, char *out, size_t size)
{
  size_t used = 0;
  out[0] = 0;
  for (unsigned i = 0; i < n && used + 3 < size; ++i) used += size_t(snprintf(out + used, size - used, "%s%02x", i ? " " : "", p[i]));
  return out;
}

// snprintf into line[used..], never past its end (used stays < size).
void append(char *line, size_t size, size_t &used, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void append(char *line, size_t size, size_t &used, const char *fmt, ...)
{
  if (used + 1 >= size) return;
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line + used, size - used, fmt, ap);
  va_end(ap);
  if (n > 0) used = used + size_t(n) < size ? used + size_t(n) : size - 1;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
uint64_t nowMs() { return nowUs() / 1000; }
const char *const kFlipNames[5] = {"0 (none)", "1 (X)", "2 (Y)", "3 (X and Y)", "auto"};

// Explicit ldr/str, as PianoDwc3 does: every store from a general register (Qualcomm's trapped SMMU registers need that).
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

// ------------------------------------------------------------------------------------------------------------- the pins (TLMM)
// TLMM (pinctrl@f100000): pin n at n * 0x1000: CTL (pull 1:0 (1 down, 3 up), function 5:2, drive 8:6, output enable 9, eGPIO
// present 11 / ours 12), IO (bit 0 in, bit 1 out), INTR_CFG (bit 0 enable, 1 polarity, 3:2 detection (1 edge), 4 raw status,
// 10:8 target), INTR_STATUS (bit 0, cleared with 0). As package/PianoKeyboard: an eGPIO-capable pin is claimed for this processor.
constexpr uint32_t kCtl = 0x0, kIo = 0x4, kIntrCfg = 0x8, kIntrStatus = 0xc;
constexpr uint32_t kPullDown = 1, kPullUp = 3, kOe = 1u << 9, kEgpioPresent = 1u << 11, kEgpioEnable = 1u << 12;
struct Pin {
  const char *name;
  Region page;
  uint32_t ctl, io, intrCfg;   // as found
};
Pin gPin[kPins] = {{"MISO", {}, 0, 0, 0}, {"MOSI", {}, 0, 0, 0}, {"CLK", {}, 0, 0, 0},
                   {"CS", {}, 0, 0, 0},   {"irq", {}, 0, 0, 0},  {"lcd-id", {}, 0, 0, 0}};
uintptr_t pinVa(unsigned p) { return gPin[p].page.va; }
uint32_t pinCfg(unsigned p, uint32_t function, uint32_t strength, uint32_t pull, bool output)
{
  const uint32_t found = gPin[p].ctl;
  return (found & ~(0x3ffu | kEgpioEnable)) | (found & kEgpioPresent ? kEgpioEnable : 0) | pull | function << 2 | strength << 6 |
         (output ? kOe : 0);
}
void setCtl(unsigned p, uint32_t v)
{
  wr32(pinVa(p) + kCtl, v);
  dsb();
}
bool level(unsigned p) { return rd32(pinVa(p) + kIo) & 1; }
void drive(unsigned p, bool high)
{
  wr32(pinVa(p) + kIo, high ? 2u : 0u);
  dsb();
}

// ------------------------------------------------------------------------------------------------------------------- the rest
Region gGcc, gSe, gQup, gSmmu;
uint32_t gcc(uint32_t off) { return rd32(gGcc.va + off); }
bool gSmmuReady = false;   // stream 0xa3 bypasses (step 2, or as found)

// CPU caches around the engine's DMA (the stream bypasses the SMMU, so the engine is not coherent): as the 13T's touch code.
void dmaCache(void *bytes, size_t size, unsigned op)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = 4ull << ((ctr >> 16) & 15), end = uintptr_t(bytes) + size;
  for (uintptr_t at = uintptr_t(bytes) & ~(line - 1); at < end; at += line) {
    if (op == 0) __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
    else if (op == 1) __asm__ volatile("dc civac, %0" ::"r"(at) : "memory");
    else __asm__ volatile("dc ivac, %0" ::"r"(at) : "memory");
  }
  dsb();
}
void dmaClean(void *, void *p, size_t n) { dmaCache(p, n, 0); }
void dmaCleanInval(void *, void *p, size_t n) { dmaCache(p, n, 1); }
void dmaInval(void *, void *p, size_t n) { dmaCache(p, n, 2); }

// The engine's register callbacks. The wait for a transfer: with SE DMA one sleep for its time on the wire (seWaiting), then polls
// that spin (1 us and three register reads each), and past kSpinPolls sleep (1 ms). The spinning alone held a CPU for the whole of a
// frame read (2.3 ms at 19.2 MHz): a poll takes several times its 1 us. In FIFO mode every poll spins (the FIFO is 64 bytes: the engine waits for each refill).
// poll_limit is set per transfer from its length and the rate (PianoTouch::pollLimit): twice the time on the wire, plus a margin.
constexpr unsigned kSpinPolls = 300;
unsigned gDelayCalls;
bool gDelaySleeps;
uint32_t seRd(void *ctx, uint32_t reg) { return rd32(static_cast<Region *>(ctx)->va + reg); }
void seWr(void *ctx, uint32_t reg, uint32_t v)
{
  wr32(static_cast<Region *>(ctx)->va + reg, v);
  dsb();
}
void seDelay(void *, unsigned us)
{
  if (!gDelaySleeps || ++gDelayCalls <= kSpinPolls) IODelay(us);
  else IOSleep(1);
}
uint64_t cpuNs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(thread_get_runtime_self(), &ns);
  return ns;
}
// The waits of all transfers so far; only the frame thread uses the bus.
struct EngineWait {
  uint64_t beganNs = 0, ns = 0;
  uint32_t khz = 0, sleeps = 0, late = 0, polls = 0;
  bool slept = false;
} gWait;
void seWaiting(void *, size_t len)
{
  if (!len) {
    gWait.ns += cpuNs() - gWait.beganNs;
    gWait.polls += gDelayCalls;
    if (gWait.slept && !gDelayCalls) ++gWait.late;
    return;
  }
  gWait.beganNs = cpuNs();
  gDelayCalls = 0;
  const uint32_t us = gDelaySleeps ? wireSleepUs(len, gWait.khz) : 0;
  gWait.slept = us != 0;
  if (!us) return;
  ++gWait.sleeps;
  // A deadline to the microsecond and without coalescing (as PianoNativeUfs waits for its commands); IOSleep's unit is 1 ms.
  assert_wait_timeout_with_leeway((event_t)&gWait, THREAD_UNINT, TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, us, 0,
                                  NSEC_PER_USEC);
  thread_block(THREAD_CONTINUE_NULL);
}

uint32_t smmuRead(uint32_t off) { return rd32(gSmmu.va + off); }

}  // namespace

// --------------------------------------------------------------------------------------------------- the native touch screen
// TouchScreenHid.h's HID multi-touch Touch Screen. IOHIDEventDriver takes it (PianoTouch.json "PianoTouchScreenEventDriver"):
// IOHIDEventService marks the service DisplayIntegrated for its Touch Screen usage, the Untouch usage makes the driver dispatch one
// collection event per report, and WindowServer turns the digitizer events of a service conforming to Digitizer / Touch Screen into
// direct touches (NATIVE-TOUCH.md section 2). Our vendor and manufacturer: never Apple's (AppleMultitouchHIDService would take it).
class PianoTouchScreen : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoTouchScreen)

public:
  // Nothing on macOS's side counts a Digitizer-page device's report as user activity: sendNative tickles IOHIDSystem through these for
  // a finger that lands, lifts or moves (PianoHidActivity.h). Under fScreenLock.
  pianohid::SystemUserActivity fActivity;
  pianohid::ContactActivity<kScreenSlots> fContacts;
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("SPI"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString("Piano Touch Screen (native)"); }
  OSString *newSerialNumberString() const override { return OSString::withCString("PianoTouchScreen"); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kScreenVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kScreenProductId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(kScreenLocationId, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(kPageDigitizer, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(kUsageTouchScreen, 32); }
};

OSDefineMetaClassAndStructors(PianoTouchScreen, IOHIDDevice)

IOReturn PianoTouchScreen::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  *descriptor = IOBufferMemoryDescriptor::withBytes(kScreenDescriptor.bytes, kScreenDescriptor.length, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// ------------------------------------------------------------------------------------------- the virtual multitouch trackpad
// MtHid.h's Apple Multitouch Trackpad family 0x81 (0x05AC / 0x0281, LocationID 'PTM' = 0x50544d00), published at boot so
// System Settings -> Trackpad unlocks all 11 multi-finger gestures even with no cover attached, and driven whenever
// machdep.piano_touch_mode == 1 (or toggled live via a 4-finger double-tap on the bare glass).
class PianoTouchMT : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoTouchMT)

public:
  MtSurface fSurface = kMtTouchSurface;
  volatile uint8_t fAsked = 0;
  pianohid::SystemUserActivity fActivity;
  pianohid::ContactActivity<kMtMaxFingers> fContacts;
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  OSString *newTransportString() const override { return OSString::withCString("I2C"); }
  OSString *newManufacturerString() const override { return OSString::withCString("Apple Inc."); }
  OSString *newProductString() const override { return OSString::withCString("Piano Touch Multitouch"); }
  OSString *newSerialNumberString() const override { return OSString::withCString("PianoTouchMT"); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kMtVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kMtProductId, 32); }
  OSNumber *newVersionNumber() const override { return OSNumber::withNumber(kMtVersion, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(kMtTouchLocationId, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x02, 32); }
};

OSDefineMetaClassAndStructors(PianoTouchMT, IOHIDDevice)

IOReturn PianoTouchMT::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  *descriptor = IOBufferMemoryDescriptor::withBytes(kMtDescriptor.bytes, kMtDescriptor.length, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn PianoTouchMT::getReport(IOMemoryDescriptor *report, IOHIDReportType, IOOptionBits options)
{
  const uint8_t id = uint8_t(options & 0xff);
  uint8_t b[96];
  const unsigned n = mtFeature(id, fAsked, fSurface, b, sizeof b);
  const unsigned room = report ? unsigned(report->getLength()) : 0;
  if (report && n) report->writeBytes(0, b, n < room ? n : room);
  return kIOReturnSuccess;
}

IOReturn PianoTouchMT::setReport(IOMemoryDescriptor *report, IOHIDReportType, IOOptionBits options)
{
  const uint8_t id = uint8_t(options & 0xff);
  uint8_t b[8] = {};
  const unsigned len = report ? unsigned(report->getLength()) : 0;
  if (report) report->readBytes(0, b, len < sizeof b ? len : sizeof b);
  if (id == 0x01 && len >= 2) fAsked = b[1];
  return kIOReturnSuccess;
}

// ------------------------------------------------------------------------------------------------------------------------ the pen
// PianoPenService and its post() are ErhaiPenService of yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/board/erhai/touch/Nt36536.cpp (BSD-2-Clause-Patent, UPSTREAM).
// The pen as the driver of a graphics tablet presents one. IOHIDEventDriver's digitizer events lose the pressure and the tilt in
// WindowServer (SkyLight, EventTranslator::hidevent_to_nxevent_translation reads the pressure as an integer of 0 or 1), but an
// NXEventExt inside a vendor event of this usage, IOHIDSystem::postEvent's form, is taken as the event itself.
class PianoPenService : public IOHIDEventService {
  OSDeclareDefaultStructors(PianoPenService)
  static constexpr uint32_t kPageAppleVendor = 0xff00, kUsageNXEvent = 0x17;   // AppleHIDUsageTables.h
  static constexpr uint16_t kTabletId = 0x5055;
  static constexpr uint16_t kGeneralStylus = 0x0802;   // Wacom's transducer code, by which Qt knows a stylus (qnsview_tablet.mm)
  uint32_t modifiers = 0;
  uint32_t clickMs = 500;   // EV_DCLICKTIME, until the double-click speed of System Settings arrives
  pianohid::SystemUserActivity activity;

protected:
  bool handleStart(IOService *provider) override;
  OSString *getTransport() override { return OSDynamicCast(OSString, getProperty(kIOHIDTransportKey)); }
  OSString *getProduct() override { return OSDynamicCast(OSString, getProperty(kIOHIDProductKey)); }
  OSArray *getDeviceUsagePairs() override { return OSDynamicCast(OSArray, getProperty(kIOHIDDeviceUsagePairsKey)); }

public:
  IOReturn setSystemProperties(OSDictionary *properties) override;
  uint32_t doubleClickMs() const { return __atomic_load_n(&clickMs, __ATOMIC_RELAXED); }
  void post(const stylus::PenEvent &pen);
};
OSDefineMetaClassAndStructors(PianoPenService, IOHIDEventService)

bool PianoPenService::handleStart(IOService *provider)
{
  if (!IOHIDEventService::handleStart(provider)) return false;
  OSDictionary *pair = OSDictionary::withCapacity(2);
  OSNumber *page = OSNumber::withNumber(kPageAppleVendor, 32), *usage = OSNumber::withNumber(kUsageNXEvent, 32);
  const OSObject *first = pair;
  OSArray *pairs = nullptr;
  if (pair && page && usage && pair->setObject(kIOHIDDeviceUsagePageKey, page) && pair->setObject(kIOHIDDeviceUsageKey, usage))
    pairs = OSArray::withObjects(&first, 1);
  // The event system sends the modifier keys to a service that asks for them, as IOHIDSystem does: an NXEventExt carries its own.
  const bool ok = pairs && setProperty(kIOHIDDeviceUsagePairsKey, pairs) && setProperty(kIOHIDServiceGlobalModifiersUsageKey, 1, 32) &&
                  setProperty(kIOHIDTransportKey, "SPI") && setProperty(kIOHIDProductKey, "Piano Focus Pen") &&
                  setProperty(kIOHIDBuiltInKey, true);
  OSSafeReleaseNULL(pairs);
  OSSafeReleaseNULL(usage);
  OSSafeReleaseNULL(page);
  OSSafeReleaseNULL(pair);
  return ok;
}

IOReturn PianoPenService::setSystemProperties(OSDictionary *properties)
{
  if (properties) {
    if (auto *flags = OSDynamicCast(OSNumber, properties->getObject(kIOHIDKeyboardGlobalModifiersKey)))
      __atomic_store_n(&modifiers, flags->unsigned32BitValue(), __ATOMIC_RELAXED);
    if (auto *ns = OSDynamicCast(OSNumber, properties->getObject(kIOHIDClickTimeKey)))
      __atomic_store_n(&clickMs, uint32_t(ns->unsigned64BitValue() / 1000000), __ATOMIC_RELAXED);
  }
  return IOHIDEventService::setSystemProperties(properties);
}

void PianoPenService::post(const stylus::PenEvent &pen)
{
  using namespace pianotouch::stylus;
  const PenAxes &axes = pen.sample.axes;
  const uint64_t now = mach_absolute_time();
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(now, &ns);

  NXEventExt out{};
  NXEventData &data = out.payload.data;
  out.payload.time = ns;
  out.payload.flags = SInt32(__atomic_load_n(&modifiers, __ATOMIC_RELAXED));
  out.payload.service_id = getRegistryEntryID();
  if (pen.kind == PenEvent::Enter || pen.kind == PenEvent::Leave) {
    out.payload.type = NX_TABLETPROXIMITY;
    out.extension.flags = NX_EVENT_EXTENSION_LOCATION_INVALID;
    data.proximity.vendorID = kPenVendor;
    data.proximity.tabletID = kTabletId;
    data.proximity.pointerID = data.proximity.deviceID = 1;
    data.proximity.vendorPointerType = kGeneralStylus;
    data.proximity.uniqueID = data.proximity.pointerSerialNumber = 1;
    data.proximity.capabilityMask = NX_TABLET_CAPABILITY_DEVICEIDMASK | NX_TABLET_CAPABILITY_ABSXMASK | NX_TABLET_CAPABILITY_ABSYMASK |
                                    NX_TABLET_CAPABILITY_BUTTONSMASK | NX_TABLET_CAPABILITY_TILTXMASK |
                                    NX_TABLET_CAPABILITY_TILTYMASK | NX_TABLET_CAPABILITY_PRESSUREMASK;
    data.proximity.pointerType = NX_TABLET_POINTER_PEN;
    data.proximity.enterProximity = pen.kind == PenEvent::Enter;
  } else {
    NXTabletPointData point{};
    point.x = pen.sample.point.x;
    point.y = pen.sample.point.y;
    point.buttons = (axes.flags & kTip ? NX_TABLET_BUTTON_PENTIPMASK : 0) |
                    (axes.flags & kBarrel ? NX_TABLET_BUTTON_PENLOWERSIDEMASK : 0) |
                    (axes.flags & kUpperBarrel ? NX_TABLET_BUTTON_PENUPPERSIDEMASK : 0);
    point.pressure = UInt16(axes.pressure * 65535 / kPressureMax);
    // The full range is the pen's; y grows away from the user, unlike the panel's.
    point.tilt.x = SInt16(axes.tiltX * 32767 / kTiltMax);
    point.tilt.y = SInt16(-axes.tiltY * 32767 / kTiltMax);
    point.deviceID = 1;
    out.payload.location.x = SInt32(unitFloat(uint32_t(pen.sample.point.x), kXMax));
    out.payload.location.y = SInt32(unitFloat(uint32_t(pen.sample.point.y), kYMax));
    out.extension.flags = NX_EVENT_EXTENSION_LOCATION_TYPE_FLOAT | NX_EVENT_EXTENSION_LOCATION_DEVICE_SCALED;
    if (pen.kind == PenEvent::Down || pen.kind == PenEvent::Up) {
      const bool press = pen.kind == PenEvent::Down;
      out.payload.type = pen.right ? (press ? NX_RMOUSEDOWN : NX_RMOUSEUP) : (press ? NX_LMOUSEDOWN : NX_LMOUSEUP);
      data.mouse.eventNum = SInt16(pen.press);
      data.mouse.click = pen.clicks;
      data.mouse.pressure = UInt8(point.pressure ? IOMax(point.pressure >> 8, 1) : 0);
      data.mouse.buttonNumber = pen.right;
      data.mouse.subType = NX_SUBTYPE_TABLET_POINT;
      data.mouse.tablet.point = point;
    } else {
      out.payload.type = pen.kind == PenEvent::Move ? NX_MOUSEMOVED : pen.right ? NX_RMOUSEDRAGGED : NX_LMOUSEDRAGGED;
      data.mouseMove.subType = NX_SUBTYPE_TABLET_POINT;
      data.mouseMove.tablet.point = point;
    }
  }
  IOHIDEvent *event = IOHIDEvent::vendorDefinedEvent(now, kPageAppleVendor, kUsageNXEvent, 0, reinterpret_cast<UInt8 *>(&out), sizeof(out));
  if (!event) return;
  dispatchEvent(event);
  event->release();
  // Nothing on macOS's side counts it as the user's doing (PianoHidActivity.h). A pen that only lies over the glass is no one's.
  if (pen.kind == PenEvent::Down || pen.kind == PenEvent::Drag || pen.kind == PenEvent::Up) activity.tickle(this);
}

// --------------------------------------------------------------------------------------------------------------------- the service
class PianoTouch : public IOService {
  OSDeclareDefaultStructors(PianoTouch)

  enum class BusKind : uint8_t { none, geni, gpio };
  IONotifier *fPublished = nullptr;   // the touch screen's event service (eventServicePublished)
  // The injection for tests (TouchInject.h): a script written by root, played by the frame thread.
  IOLock *fInjectLock = nullptr;
  InjectScript *fInjectNext = nullptr, *fInjectPlay = nullptr;
  volatile bool fInjectPending = false;
  uint32_t fInjectPlayed = 0, fInjectRefused = 0;
  char fInjectStatus[224] = "none";
  // The native touch screen (piano-touch=2, TouchNative.h): its device, the driver macOS gave it, its reports. An axes switch root asks
  // for (machdep.piano_touch_native) is taken by the frame thread when no contact is active.
  PianoTouchScreen *fScreen = nullptr;
  NativeRouter fNative;
  NativeGpuBoost fGpuContacts;   // touches(), under fScreenLock
  volatile int fAxesWant = -1;
  volatile uint32_t fNativeSent = 0, fNativeErrors = 0;
  uint32_t fNativeUnbalanced = 0;   // frames or cancels after which downs != ups + cancels + open (W-181; under fScreenLock)
  uint32_t fNativeLines = 0;
  const char *volatile fNativeDriver = "none";
  volatile int fNativeDispInt = -1, fNativeBuiltIn = -1, fNativeCollection = -1;
  volatile uint32_t fNativePage = 0, fNativeUsage = 0;
  // The display UUID the event service carries (piano-touch-native-uuid, or root's "uuid=" word: the touch screen published again);
  // fScreenLock guards fScreen against that swap while the frame thread hands reports in.
  char fNativeUuid[40] = {};
  IOLock *fScreenLock = nullptr;
  bool fScreenInputBusy = false;   // latest tracker frame, under fScreenLock
  bool fScreenReplacing = false;
  volatile int fNativeUuidOnService = -1;
  volatile uint32_t fNativeRepublishes = 0, fNativeDropped = 0;
  const char *volatile fNativeUuidSource = "none";
  IOLock *fUuidLock = nullptr;
  DisplayUuidLatch fUuid;
  IOService *fEventService = nullptr;
  IOBufferMemoryDescriptor *fReport = nullptr;
  bool fUuidOverride = false;
  // Bare-screen Virtual Trackpad mode (TouchTrackpad.h): default 0 = Direct Touch, 1 = Virtual Trackpad.
  PianoTouchMT *fMt = nullptr;
  IOBufferMemoryDescriptor *fMtReport = nullptr;
  VirtualTrackpad fTrackpad;
  VirtualTrackpadDelivery fMtDelivery;
  TrackpadClock fMtClock;
  TrackpadBuffers *fMtBuffers = nullptr;   // under fScreenLock; there whenever fScreenLock is
  FourFingerDoubleTap fFourTap;
  volatile uint8_t fTouchMode = kTouchModeDirect;
  volatile uint32_t fTouchModeSwitches = 0, fMtSent = 0, fMtErrors = 0;
  volatile uint64_t fTouchModeMs = 0;       // when it was last switched, 0: never
  const char *volatile fTouchModeBy = "start";
  volatile uint16_t fLongestLeap = 0;       // of every contact that lifted, panel pixels (TouchTrack.h leap)
  // The screen locked (lockChanged), and the mode that comes back after it; both under fScreenLock. fLockNotice: the kernel's.
  bool fGlassLocked = false;
  uint8_t fUnlockedMode = kTouchModeDirect;
  IONotifier *fLockNotice = nullptr;
  bool fSwitchWaitClear = false;
  bool fGlassTouched = false;   // contacts in the last frame touches() handled, under fScreenLock (fTracker is the frame thread's alone)
  touch_spi fGpio = {};
  BusKind fBus = BusKind::none;
  geni_spi fSpi = {};
  IOBufferMemoryDescriptor *fDma = nullptr;
  bool fPinsQup = false, fPinsGpio = false;
  Chip fChip;
  Image fImage;
  const uint8_t *fFw = nullptr;
  uint32_t fFwBytes = 0;
  const char *fFwName = "none";
  uint8_t *fFrame = nullptr;
  Matrix *fMatrix = nullptr;
  ContactTrace *fTrace = nullptr;   // at level 2; the frame thread writes, machdep.piano_touch_trace reads
  // The contacts (TouchTrack.h); at level 2 every finger goes to fScreen (TouchNative.h).
  Tracker fTracker;
  NativeDelivery fNativeDelivery;
  uint32_t fContactLines = 0, fLastNativeStats = 0;
  // The CPU latency hold of a read burst (TouchPace.h BurstHold; piano_cpuidle_latency_hold when compiled in).
  BurstHold fBurst;
  int fCpuHold = -1;
  uint32_t fCpuHoldFailures = 0;
  TouchWakeMachine fMachine;
  uint32_t fClockLosses = 0, fClockRests = 0;
  bool fClocksGiven = false;   // given back for a system sleep: taken again after it

  // The power states (TouchPower.h): setPowerState writes fSystemOff and kicks fWake; the frame thread acts on it, parks (fParked)
  // until resumed. Display power and identity arrive by notification.
  TouchPower fPower;
  TouchRearm fRearm;
  pianoirq::Waiter fWake = {};
  volatile bool fSystemOff = false, fParked = false, fServing = false;
  volatile bool fStopping = false, fRunning = false, fBlankPending = false;
  bool stopping() const { return __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE); }
  PanelPark fPanelPark;
  bool fJoined = false;

  pianodisplay::Follow fDisplayFollow, fHallFollow{"PianoKeyboard", "piano-keyboard-hall"};   // 0: the cover is closed
  pianopower::DarkPoller fMutedDark;
  bool watchDisplay();
  void displayKick(bool off);
  void syncDisplay();
  void releaseTouch();

  void wakeWorker();
  // transfer statistics
  uint32_t fXfers = 0, fXferErrors = 0;
  // serving statistics
  uint64_t fStartMs = 0, fLastReadMs = 0, fLastStatsMs = 0;
  ContactStall fStall;
  uint32_t fEdges = 0, fReads = 0, fData = 0, fGood = 0, fBad = 0, fInconsistent = 0, fHand = 0, fWdt = 0, fReadErrors = 0;
  uint32_t fDownloads = 0, fGaps = 0, fStale = 0, fShown = 0;
  uint32_t fTypes[8] = {}, fTypeCount[8] = {};
  uint64_t fReadUsSum = 0;
  uint32_t fReadUsMax = 0, fReadsSinceStats = 0, fEdgesSinceStats = 0;
  FrameSequence fSequence;
  // The pen (PenEvents.h). The Bluetooth side (PianoPenReports) fills fPenForce under fPenLock and counts the pens in fPenLinks; the frame thread
  // does the rest. fPenAllowed: the user's agent, false while the pen lies on its charger or is turned off (PianoPenScan).
  stylus::StylusStream fStylus;
  // The panel's numbers from root (PanelNumbers.h), in place of what a private build has built in. fNumbers: in use, the frame thread's
  // alone. fNumbersNext: the last delivery, checked, under fNumbersLock until the frame thread takes it.
  PanelNumbers *fNumbers = nullptr, *volatile fNumbersNext = nullptr;
  IOLock *fNumbersLock = nullptr;
  stylus::PenInput fPen{kUnitPenCalibration};
  stylus::PenPanel fPenPanel;
  stylus::PenScan fPenScan;
  stylus::PenForce fPenForce;
  IOLock *fPenLock = nullptr;
  PianoPenService *fPenService = nullptr;
  uint32_t fPenLinks[kPenKinds] = {};   // connected, by kind (PenKind.h); under fPenLock
  volatile uint8_t fPenModel = 0;       // the connected pen's, the last that came; 0: none
  volatile bool fPenAllowed = true;
  bool fPenPublished = false;
  TouchRearm fPenHand;   // the hand that came with the pen stays out until it has left the glass
  uint32_t fLastStylusPackets = 0;
  uint8_t fWdtState = 0;
  pianoirq::tlmm::Pin fPin = {};
  StaleIrq fStorm;
  StormDoze fDoze;
  uint64_t fLastInteraction = 0;
  uint32_t fDuplicatePeeks = 0, fStormDrains = 0, fBackoff16 = 0, fBackoff32 = 0;

  uint32_t fReDozes = 0, fReDozeAcks = 0, fReDozeErrors = 0;
  IdleDoze fIdleDoze;
  IdleDoze::Send fDozeFor = IdleDoze::Send::none;   // whose command fDoze waits for (none: the stale-interrupt path's)
  uint32_t fIdleAsks = 0, fIdleAcks = 0, fIdleErrors = 0;
  FrameCost fCost;
  uint32_t fRateKhz = 0;   // the SPI rate the GENI divider gives
  bool fRateProven = false;   // the controller's CRC took an image at it
  int fPanel = kPanelUnknown;   // gpio100: the firmware image's panel
  // The display's rotation (piano-touch-rotate=1): requested by callPlatformFunction / setProperties, taken by the frame thread at a
  // touch-down (TouchRotation.h). With piano-touch-rotate=0 it stays 0.
  PatRotation fRotation = {0, 0, 0};
  const char *fRotationSource = "none";
  // The uptime (ms) of the last frame with a finger on the screen (not a palm), for "PianoTouchContact" (PianoTouchClient.h).
  volatile uint64_t fLastContactMs = 0;

  Quiet fQuiet;

  static void threadMain(void *self, wait_result_t);
  static bool eventServicePublished(void *target, void *refCon, IOService *service, IONotifier *notifier);
  static int busXfer(void *self, const uint8_t *tx, uint8_t *rx, uint32_t len);
  static void busSleep(void *, unsigned ms) { IOSleep(ms); }
  bool step(int32_t n, const char *what);
  void survey();
  void surveySmmu(bool apply);
  void run();
  void freeFrameBuffers();
  bool busUp();
  bool geniUp();
  bool geniClocks();
  bool se2Clocked();
  void se2Power(bool on);
  bool geniLoopback();
  bool halfRate();
  bool engineIdle();
  unsigned pollLimit(uint32_t len) const;
  bool gpioUp();
  void pinsToGpio();
  bool identify();
  bool firmware();
  bool startScanning();
  void latchIrq();
  void acknowledgePanel(uint32_t seen);
  bool liveContact() const;
  void quiesce();
  uint32_t readAnnounced();
  void idleDozeStep(uint64_t now, uint32_t &wait);
  uint32_t serviceStep(const MatrixConfig &mc, bool &armed);

  void watchEventServices();
  void playInject(const MatrixConfig &mc);
  bool publishNative(bool first);
  int republishNative(const char *uuid);
  bool publishTrackpad();
  bool sendTrackpad(const TrackpadFrame &frame, uint64_t nowMs, NativeOrigin origin);
  void deliverTrackpad(const TrackpadOut &o, uint64_t nowMs);
  bool switchTouchModeLocked(uint32_t nextMode, const char *why);
  void publishTouchMode();
  void watchLock();
  void readLock();
  void lockChanged(bool locked);

  void deliverNative(const NativeOut &o);
  bool sendNative(const uint8_t *bytes, const NativeSource &source);
  void flushReleases();
  void waitParked(uint32_t seen);
  void nativeSwitch();
  void serve();
  FrameResult frame(uint32_t readUs);
  void contacts(uint64_t now);
  void touches(uint64_t now);
  void cancelTouches(uint64_t now);
  IOReturn numbersFrom(OSData *data);
  void takeNumbers(MatrixConfig &mc);
  void publishPen();
  void penStep();
  void penCalibrate();
  void penFrame(const uint8_t *packet, uint64_t now);
  void penHere(uint64_t now, bool was);
  void penPass(uint64_t now);
  void penGone();
  void penRestart();
  void endInjected(uint64_t now);
  bool touchAccepting() const;
  void nativeCheck(const char *where);
  void lost(uint64_t now);
  bool inputQuiescing() const;
  void burst(uint64_t now, bool busy, bool end = false);
  int displayState() const;
  bool restore(const MatrixConfig &mc);

  void park();
  void stats(uint64_t now);

public:
  bool penReady() const { return fPenService != nullptr; }
  uint32_t touchMode() const { return __atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE); }
  int setTouchMode(uint32_t mode, const char *why);
  void penLink(bool connected, unsigned kind);
  void penReport(const uint8_t *data, size_t bytes);
  int injectWrite(const char *text, unsigned len);
  int nativeWrite(const char *text, unsigned len);
  void nativeStatus(char *out, size_t size);
  void penStatus(char *out, size_t size);
  void touchState(char *out, size_t size) const;
  size_t traceText(char *out, size_t size) const;
  using IOService::callPlatformFunction;
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoTouch, IOService)

static PianoTouch *volatile gPenTouch = nullptr;   // the service, once it takes a pen; it never terminates
constexpr const char *kPenScanProperty = "PianoPenScan", *kPenInUseProperty = "PianoPenInUse";

// A pen's HID interface, as macOS's Bluetooth stack publishes it for a paired one: the tip's force and the side buttons, which the
// controller's frames do not have (PenFrame.h PenForce). Any pen of the vendor whose report map has them (PenKind.h). Taken in place of macOS's own driver, which would type the side buttons as Page
// Up and Page Down. Pairing, encryption and reconnection stay macOS's.
class PianoPenReports : public IOService {
  OSDeclareDefaultStructors(PianoPenReports)
  IOHIDInterface *fInterface = nullptr;
  unsigned fKind = 0;
  static void report(OSObject *, AbsoluteTime, IOMemoryDescriptor *report, IOHIDReportType type, UInt32, void *);

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
};
OSDefineMetaClassAndStructors(PianoPenReports, IOService)

IOService *PianoPenReports::probe(IOService *provider, SInt32 *score)
{
  if (!__atomic_load_n(&gPenTouch, __ATOMIC_ACQUIRE)) return nullptr;
  // Both are the HID device's, above the interface.
  OSData *map = OSDynamicCast(OSData, provider->getProperty(kIOHIDReportDescriptorKey, gIOServicePlane));
  OSNumber *product = OSDynamicCast(OSNumber, provider->getProperty(kIOHIDProductIDKey, gIOServicePlane));
  const uint32_t id = product ? product->unsigned32BitValue() : 0;
  // The personality matched the vendor.
  if (!penAccepted(kPenVendor, id, map ? static_cast<const uint8_t *>(map->getBytesNoCopy()) : nullptr, map ? map->getLength() : 0)) {
    note("pen: product 0x%04x NOT taken: its report map has no force and buttons as we read them", id);
    return nullptr;   // macOS's own drivers keep it
  }
  fKind = penKindIndex(id);
  return IOService::probe(provider, score);
}

bool PianoPenReports::start(IOService *provider)
{
  IOHIDInterface *interface = OSDynamicCast(IOHIDInterface, provider);
  if (!interface || !IOService::start(provider)) return false;
  if (!interface->open(this, 0, report, nullptr)) {
    IOService::stop(provider);
    return false;
  }
  fInterface = interface;
  gPenTouch->penLink(true, fKind);
  registerService();   // user space looks for it: its being there is "the pen is connected"
  return true;
}

bool PianoPenReports::didTerminate(IOService *provider, IOOptionBits options, bool *defer)
{
  if (fInterface) {
    fInterface->close(this);
    fInterface = nullptr;
    gPenTouch->penLink(false, fKind);
  }
  return IOService::didTerminate(provider, options, defer);
}

void PianoPenReports::report(OSObject *, AbsoluteTime, IOMemoryDescriptor *report, IOHIDReportType type, UInt32, void *)
{
  uint8_t data[stylus::kReportHead] = {};
  const IOByteCount bytes = report->getLength(), head = bytes < sizeof data ? bytes : sizeof data;
  if (type != kIOHIDReportTypeInput || report->readBytes(0, data, head) != head) return;
  gPenTouch->penReport(data, bytes);
}

SYSCTL_DECL(_machdep);
namespace {
void registerTouchSysctls(PianoTouch *t);
}

IOService *PianoTouch::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoTouch::step(int32_t n, const char *what)
{
  if (gArgs.stop && uint32_t(n) >= gArgs.stop) {
    note("stopped before step %d (%s): piano-touch-stop=%u", n, what, gArgs.stop);
    return false;
  }
  stage(n, what);
  return true;
}

bool PianoTouch::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-touch=%u (%s), stop %u, bus %u (%s), %u kHz, seirq %u, smmu %u, loopback %u, mode %u, baseline %u, "
       "threshold %u, flip %s, park poll %u ms; firmware BOE %llu bytes, CSOT %llu bytes",
       gArgs.level, gArgs.level >= 2 ? "the native touch screen for macOS" : "log only, nothing for macOS", gArgs.stop, gArgs.bus,
       gArgs.bus == 0 ? "GENI, else by hand" : gArgs.bus == 1 ? "GENI only" : "by hand only", gArgs.khz, gArgs.seirq, gArgs.smmu,
       gArgs.loopback, gArgs.mode, gArgs.baseline, gArgs.threshold, kFlipNames[gArgs.flip], gArgs.pollMs,
       (unsigned long long)piano_touch_firmware_boe_size, (unsigned long long)piano_touch_firmware_csot_size);
  setProperty("piano-touch", gArgs.level, 32);
  setProperty(kTouchModeProperty, uint64_t(kTouchModeDirect), 32);
  char fast[48] = "", palm[96] = "off (piano-touch-palm=0)";
  if (gArgs.fastPeak) snprintf(fast, sizeof fast, ", at once from a peak of %u", gArgs.fastPeak);
  if (gArgs.palmNodes) snprintf(palm, sizeof palm, "a blob of %u nodes or 3 peaks, and where one was for 500 ms", gArgs.palmNodes);
  note("contacts: up to %u followed; one counts after %u frames%s, ends after 3 without; palm: %s", kMaxTracks, gArgs.confirm, fast, palm);
  if (PIANO_TOUCH_LATENCY_HOLD && gArgs.cpuHoldUs)
    note("latency: while the panel is busy no CPU idle state slower than %u us to leave (piano_cpuidle_latency_hold)", gArgs.cpuHoldUs);
  else
    note("latency: no CPU latency hold (%s)", PIANO_TOUCH_LATENCY_HOLD ? "piano-touch-cpu-hold=0" :
         "built for a kernel without piano_cpuidle_latency_hold");
  if (gArgs.rotate) {
    setProperty(PAT_PROPERTY, 0ull, 32);
    note("rotation: following the display's (piano-touch-rotate=1): %s and the property %s taken (0/90/180/270); 0 until told",
         PAT_FUNCTION, PAT_PROPERTY);
  }
  // The unit's calibration (built in from the private Ubuntu file; its arrays are never logged), checked again here.
  if (kUnitCalibrationPresent && calibrationValid(kUnitCalibration))
    note("calibration: unit file (panel %s, sha256 %s), electrode maps, edge %d px%s",
         kUnitCalibration.projectVendorId == kVendorBoe ? "BOE" : kUnitCalibration.projectVendorId == kVendorCsot ? "CSOT" : "unknown",
         kUnitCalibrationSha, kUnitCalibration.edgeSize / kUnits,
         kUnitCalibration.invertY < 0 ? "" : kUnitCalibration.invertY ? ", invert_y true" : ", invert_y false");
  else if (kUnitCalibrationPresent)
    note("calibration: unit file (sha256 %s) INVALID: none (linear map)", kUnitCalibrationSha);
  else
    note("calibration: none built in: linear map until this tablet's own numbers come (%s)", kNumbersProperty);
  if (kUnitInvertYOverride >= 0)
    note("orientation: this unit's Y %s by the build (PIANO_TOUCH_INVERT_Y=%d): piano-touch-flip=auto takes it; an explicit "
         "piano-touch-flip still wins", kUnitInvertYOverride ? "reversed" : "as the processor gives it", kUnitInvertYOverride);
  if (!step(1, "survey (read only): pins, SE2 clocks and registers, SMMU stream 0xa3, firmware images")) return true;
  survey();
  // Step 2 here, on the matching thread: the SMMU's stream-match registers are not safe to touch later from another thread
  // (NativeUfs: a read never returned). SPI by hand needs no SMMU: then it is not even read.
  const bool smmuStep = gArgs.bus != 2 && gArgs.smmu;
  if (smmuStep && step(2, "SMMU: stream 0xa3 (QUP1) through a bypass context bank, for SE2's DMA")) surveySmmu(true);
  else if (gArgs.bus != 2) surveySmmu(false);   // read only
  if (gArgs.stop && gArgs.stop <= 3) {
    if (gArgs.stop == 3 || !smmuStep) note("stopped before step 3 (bus): piano-touch-stop=%u", gArgs.stop);
    return true;
  }
  if (!watchDisplay()) {
    releaseTouch();
    IOService::stop(provider);
    return false;
  }

  if (gArgs.level >= 2) {
    fInjectLock = IOLockAlloc();
    fInjectNext = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
    fInjectPlay = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
    if (!fInjectLock || !fInjectNext || !fInjectPlay) {
      if (fInjectLock) IOLockFree(fInjectLock);
      if (fInjectNext) IOFreeData(fInjectNext, sizeof(InjectScript));
      if (fInjectPlay) IOFreeData(fInjectPlay, sizeof(InjectScript));
      fInjectLock = nullptr;
      fInjectNext = fInjectPlay = nullptr;
      note("inject: no memory: no injection");
    }
  }
  if (gArgs.level >= 2) fTrace = static_cast<ContactTrace *>(IOMallocZeroData(sizeof(ContactTrace)));
  fNumbersLock = IOLockAlloc();
  // The pen's Bluetooth side from here on, with its numbers or not: a pen that connects before they come must not go to macOS's keyboard
  // driver, which would keep it.
  if (gArgs.level >= 2 && (fPenLock = IOLockAlloc())) __atomic_store_n(&gPenTouch, this, __ATOMIC_RELEASE);
  publishPen();
  registerTouchSysctls(this);
  fChip.txBytes = 63 * 1024 + 8;
  fChip.rxBytes = kMaxFrame + 8;
  fChip.tx = static_cast<uint8_t *>(IOMallocData(fChip.txBytes));
  fChip.rx = static_cast<uint8_t *>(IOMallocData(fChip.rxBytes));
  fFrame = static_cast<uint8_t *>(IOMallocData(kMaxFrame));
  fMatrix = static_cast<Matrix *>(IOMallocData(sizeof(Matrix)));
  if (!fChip.tx || !fChip.rx || !fFrame || !fMatrix) {
    releaseTouch();
    stage(-3, "buffers");
    return true;
  }
  thread_t thread = nullptr;
  __atomic_store_n(&fRunning, true, __ATOMIC_RELEASE);
  if (kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
    __atomic_store_n(&fRunning, false, __ATOMIC_RELEASE);
    releaseTouch();
    stage(-3, "kernel_thread_start");
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(thread);
  registerService();
  // The power tree (docs/power.md §4): setPowerState(off) before a system sleep, a restart or a shutdown stops the frames, on
  // restarts them (piano-touch-pm=0: not joined, as before).
  if (gArgs.pm) {
    fJoined = pianopower::join(this) == kIOReturnSuccess;
    note("power: %s the power tree: system off stops the frames and masks gpio162's interrupt, on restarts them; the display %s",
         fJoined ? "joined" : "NOT joined", gArgs.display ? "followed (piano-display-power: off mutes touch)" : "ignored (piano-touch-display=0)");
  }
  return true;
}

void PianoTouch::threadMain(void *self, wait_result_t)
{
  PianoTouch *touch = static_cast<PianoTouch *>(self);
  touch->run();
  touch->releaseTouch();
  __atomic_store_n(&touch->fRunning, false, __ATOMIC_RELEASE);
}

void PianoTouch::freeFrameBuffers()
{
  if (fChip.tx) IOFreeData(fChip.tx, fChip.txBytes);
  if (fChip.rx) IOFreeData(fChip.rx, fChip.rxBytes);
  if (fFrame) IOFreeData(fFrame, kMaxFrame);
  if (fMatrix) IOFreeData(fMatrix, sizeof(Matrix));
  fChip.tx = fChip.rx = fFrame = nullptr;
  fMatrix = nullptr;
}

// ------------------------------------------------------------------------------------------------------------- step 1, 2
void PianoTouch::survey()
{
  for (unsigned p = 0; p < kPins; ++p) {
    Pin &pin = gPin[p];
    if (!mapRegion(pin.page, kTlmm + uint64_t(kGpio[p]) * 0x1000, 0x10)) {
      note("pins: gpio%u (%s) does not map", kGpio[p], pin.name);
      continue;
    }
    pin.ctl = rd32(pin.page.va + kCtl);
    pin.io = rd32(pin.page.va + kIo);
    pin.intrCfg = rd32(pin.page.va + kIntrCfg);
    note("pins: gpio%-3u %-6s CTL %08x (function %u, pull %u, drive %u mA, %s%s) IO %08x (in %u) INTR_CFG %08x STATUS %08x", kGpio[p],
         pin.name, pin.ctl, (pin.ctl >> 2) & 15, pin.ctl & 3, 2 * (((pin.ctl >> 6) & 7) + 1), pin.ctl & kOe ? "output" : "input",
         pin.ctl & kEgpioPresent ? (pin.ctl & kEgpioEnable ? ", eGPIO ours" : ", eGPIO not ours") : "", pin.io, pin.io & 1,
         pin.intrCfg, rd32(pin.page.va + kIntrStatus));
  }
  if (!mapRegion(gGcc, kGcc, kGccBytes)) {
    note("gcc: cannot map %#llx", (unsigned long long)kGcc);
  } else {
    char line[200];
    size_t used = 0;
    bool on = true;
    for (const Branch &b : kBranches) {
      const uint32_t v = gcc(b.cbcr);
      on = on && branchOn(v);
      append(line, sizeof line, used, "%s%s %08x (%s)", used ? ", " : "", b.name, v, !branchOn(v) ? "off" : v & 2 ? "hw-gated" : "on");
    }
    const uint32_t vote = gcc(kGccVote);
    note("gcc: vote %#x = %08x (wanted bits %08x %s); %s", kGccVote, vote, kVoteBits, (vote & kVoteBits) == kVoteBits ? "set" : "NOT all set",
         line);
    const Se2Clock c = se2Clock([](uint32_t off) { return gcc(off); });
    note("gcc: SE2 clock: QSPI ref RCG cmd %08x cfg %08x m %08x n %08x dfs %08x, divider %08x -> source %u Hz, SE2 %u Hz", c.cmd, c.cfg,
         c.m, c.n, c.dfs, c.divider, c.sourceHz, c.seHz);
    if (on && mapRegion(gSe, kSe2, kSe2Bytes) && mapRegion(gQup, kQup1, kQup1Bytes)) {
      note("se2: FW_REVISION %08x (protocol %u%s) IF_DISABLE %08x (FIFO %s) STATUS %08x HW_PARAM %08x %08x DMA_MODE %08x M_CLK_CFG %08x "
           "CLK_SEL %08x SE_IRQ_EN %08x DELAY %08x; QUP1 version %08x",
           seRd(&gSe, GENI_FW_REVISION_RO), (seRd(&gSe, GENI_FW_REVISION_RO) >> 8) & 0xff,
           ((seRd(&gSe, GENI_FW_REVISION_RO) >> 8) & 0xff) == GENI_PROTO_SPI ? ": SPI" : ": NOT SPI", seRd(&gSe, GENI_IF_DISABLE_RO),
           seRd(&gSe, GENI_IF_DISABLE_RO) & 1 ? "disabled: SE DMA" : "enabled", seRd(&gSe, SE_GENI_STATUS), seRd(&gSe, SE_HW_PARAM_0),
           seRd(&gSe, 0xe28), seRd(&gSe, SE_GENI_DMA_MODE_EN), seRd(&gSe, GENI_SER_M_CLK_CFG), seRd(&gSe, SE_GENI_CLK_SEL),
           seRd(&gSe, SE_IRQ_EN), seRd(&gSe, 0x278), seRd(&gQup, QUPV3_HW_VER_REG));
    } else {
      note("se2: registers not read (%s)", on ? "the engine does not map" : "a QUP1/SE2 clock is off");
    }
  }
  static const struct {
    const char *name;
    const uint8_t *data;
    const uint64_t *size;
    const char *sha;
  } kImages[2] = {{"CSOT", piano_touch_firmware_csot, &piano_touch_firmware_csot_size, piano_touch_firmware_csot_sha},
                  {"BOE", piano_touch_firmware_boe, &piano_touch_firmware_boe_size, piano_touch_firmware_boe_sha}};
  for (const auto &i : kImages) {
    if (!*i.size) {
      note("firmware %s: not built in", i.name);
      continue;
    }
    Image im;
    const int rc = parseImage(i.data, uint32_t(*i.size), im);
    note("firmware %s: %llu bytes (sha256 %.16s...), %s: version %#x, %u partitions, ILM %u bytes, DLM %u bytes%s", i.name,
         (unsigned long long)*i.size, i.sha, rc ? "NOT usable" : "parsed", im.version, im.count, im.part[0].size, im.part[1].size,
         im.cascade2nd ? ", cascaded second header (auto copy)" : "");
  }
}

void PianoTouch::surveySmmu(bool apply)
{
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) {
    note("smmu: cannot map %#llx", (unsigned long long)kSmmu);
    return;
  }
  const pianousb::SmmuPlan p = pianousb::planSmmuStream(kQup1Stream, kSmmuBytes, smmuRead);
  note("smmu: stream %#x: groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x; bank sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       kQup1Stream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar, p.cba2r,
       p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
  if (!p.error && p.keep) gSmmuReady = true;
  if (!apply || p.error || p.keep) {
    if (apply && p.error) note("smmu: no bypass for stream 0xa3: SE DMA unusable (FIFO mode or SPI by hand still can run)");
    return;
  }
  const uint64_t deadline = nowUs() + 100000;
  const char *failure = pianousb::applySmmuStream(p, kQup1Stream, smmuRead,
                                                  [](uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); },
                                                  [deadline] { return nowUs() >= deadline; });
  note("smmu: stream %#x: %s (slot %u: smr %08x s2cr %08x)", kQup1Stream, failure ? failure : "bypass set", p.slot,
       smmuRead(0x800 + 4 * p.slot), smmuRead(0xc00 + 4 * p.slot));
  gSmmuReady = failure == nullptr;
  if (failure) note("smmu: the bypass for stream 0xa3 did not take: SE DMA unusable");
}

// ------------------------------------------------------------------------------------------------------------- the thread
// HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (package/PianoTouch/PianoTouch.cpp).
#include "TouchDisplay.inc"
#include "TouchWorker.inc"

int PianoTouch::busXfer(void *self, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
  PianoTouch *t = static_cast<PianoTouch *>(self);
  if (__atomic_load_n(&t->fServing, __ATOMIC_ACQUIRE) && t->inputQuiescing()) return -5;
  ++t->fXfers;
  int rc = 0;
  if (t->fBus == BusKind::geni) {
    if (!t->se2Clocked()) return -5;   // never an SE2 access with its clock off (a bus stall)
    // With SE DMA the transfer returns on DMA done, the engine's command can still be shifting out: the next one waits for it.
    if (!t->engineIdle()) {
      if (++t->fXferErrors <= 10 || t->fXferErrors % 100 == 0)
        note("geni: transfer %u: the engine is still busy (STATUS %08x, %u errors)", t->fXfers, seRd(&gSe, SE_GENI_STATUS), t->fXferErrors);
      return -16;
    }
    gDelayCalls = 0;
    t->fSpi.snap_valid = 0;
    t->fSpi.poll_limit = t->pollLimit(len);
    rc = rx ? geni_spi_write_read(&t->fSpi, tx, 2, rx + 2, len - 2)
            : geni_spi_transfer(&t->fSpi, tx, nullptr, len, 0);
    if (rc && (++t->fXferErrors <= 10 || t->fXferErrors % 100 == 0))
      note("geni: transfer %u (%u bytes) %d (%u errors); M_IRQ %08x STATUS %08x DMA tx %08x rx %08x, moved %u/%u", t->fXfers, len, rc,
           t->fXferErrors, t->fSpi.snap_irq, t->fSpi.snap_status, t->fSpi.snap_dma_tx, t->fSpi.snap_dma_rx, t->fSpi.snap_dma_txin,
           t->fSpi.snap_dma_rxin);
  } else if (t->fBus == BusKind::gpio) {
    touch_spi_transfer(&t->fGpio, tx, rx, len);
  } else {
    rc = -19;
  }
  return rc;
}

// ------------------------------------------------------------------------------------------------------------- step 3
// The engine has no command running (M_ACTIVE clear), within 2 ms.
bool PianoTouch::engineIdle()
{
  for (unsigned n = 0; n < 2000; ++n) {
    if (!(seRd(&gSe, SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE)) return true;
    IODelay(1);
  }
  return false;
}

// Polls for a transfer of len bytes: twice its time on the wire (in ms with SE DMA, where polls past the first kSpinPolls sleep
// 1 ms; in us in FIFO mode, where every poll spins about 1 us), plus a margin.
unsigned PianoTouch::pollLimit(uint32_t len) const
{
  const uint64_t wireUs = uint64_t(len) * 8 * 1000 / (fRateKhz ? fRateKhz : 1000);
  return fSpi.use_dma ? unsigned(kSpinPolls + 100 + 2 * wireUs / 1000) : unsigned(100000 + 2 * wireUs);
}

bool PianoTouch::busUp()
{
  if (gArgs.bus != 2) {
    if (geniUp()) return true;
    if (gArgs.bus == 1) {
      stage(-3, "bus: the GENI engine is not usable (piano-touch-bus=1: no fallback)");
      return false;
    }
    note("bus: GENI not usable: SPI by hand on the same pins instead");
  }
  return gpioUp();
}

// Our votes in 0x52008 (the QUP1 wrapper and SE2 branches) under PianoA830's lock word, counted there with the word's other users
// (PianoGccBranches.h). On: ours are taken once, and written again when one is found missing. Off (a system sleep, as Linux's
// geni_se_resources_off): the count goes, and with it every QUP1 clock no driver counts on.
struct GccVoteResult {
  uint32_t before, after, waits;
  bool needed, locked;
};
static bool gVotesCounted;   // the frame thread's (bring-up, transfers, park)
static GccVoteResult voteSe2Clocks(bool on = true)
{
  GccVoteResult r = {0, 0, 0, on ? !gVotesCounted || (gcc(kGccVote) & kVoteBits) != kVoteBits : gVotesCounted, false};
  for (; r.needed && r.waits < 5000 && !r.locked; ++r.waits) {
    uint32_t expected = 0;
    r.locked = __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccVoteTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (!r.locked) IODelay(10);
  }
  r.before = r.after = gcc(kGccVote);
  if (r.locked && r.before != UINT32_MAX) {
    const uint32_t word = !on ? pianogcc::given(sm8750_gcc_branch_users, r.before, kVoteBits, pianogcc::kQup1Engines) :
                          gVotesCounted ? r.before | kVoteBits : pianogcc::taken(sm8750_gcc_branch_users, r.before, kVoteBits);
    gVotesCounted = on;
    if (word != r.before) {
      wr32(gGcc.va + kGccVote, word);
      dsb();
    }
    r.after = gcc(kGccVote);
  }
  if (r.locked) {
    uint32_t expected = kGccVoteTag;
    __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  return r;
}

// The engine's clocks across a system sleep, on the frame thread with no transfer running. An engine that still works keeps them.
void PianoTouch::se2Power(bool on)
{
  if (on == gVotesCounted || (on && !fClocksGiven)) return;
  if (!on && fBus == BusKind::geni && !engineIdle()) {
    note("geni: the engine is still busy (STATUS %08x): its clocks stay on in this sleep", seRd(&gSe, SE_GENI_STATUS));
    return;
  }
  const GccVoteResult r = voteSe2Clocks(on);
  fClocksGiven = !gVotesCounted;
  unsigned us = 0;
  bool running = !on;
  for (; on && !running && us < 2000; us += 10) {
    running = true;
    for (const Branch &b : kBranches) running = running && branchOn(gcc(b.cbcr));
    if (!running) IODelay(10);
  }
  if (!r.locked || !running || ++fClockRests <= 4 || fClockRests % 100 == 0)
    note("geni: system %s: votes %08x -> %08x%s%s", on ? "on" : "off", r.before, r.after, r.locked ? "" : " (the lock is held elsewhere)",
         running ? "" : ", the branches did NOT start");
}

// Before each GENI transfer: every QUP1/SE2 clock branch still runs (read in GCC, which is always safe). An SE2 register access
// with a branch off stalls the bus, which can hang the CPU until the watchdog resets the tablet; so a branch found off: our votes
// again and the transfer skipped (a transfer error: the frame is dropped, the next one retries).
bool PianoTouch::se2Clocked()
{
  uint32_t off = 0;
  bool on = true;
  for (const Branch &b : kBranches) {
    const uint32_t v = gcc(b.cbcr);
    if (!branchOn(v)) {
      on = false;
      off = v;
    }
  }
  if (on) return true;
  const GccVoteResult r = voteSe2Clocks();
  if (++fClockLosses <= 10 || fClockLosses % 100 == 0)
    note("geni: a QUP1/SE2 clock branch is off (CBCR %08x; vote %08x -> %08x; %u times): transfer skipped", off,
         r.before, r.after, fClockLosses);
  return false;
}

bool PianoTouch::geniClocks()
{
  // Our votes even when the clocks already run (on someone else's vote they could stop later and stall the next SE2 access).
  const GccVoteResult r = voteSe2Clocks();
  const uint32_t before = r.before, after = r.after, waits = r.waits;
  const bool needed = r.needed, locked = r.locked;
  char line[200];
  size_t used = 0;
  bool on = true;
  for (const Branch &b : kBranches) {
    uint32_t v = 0;
    for (unsigned n = 0; n < 200; ++n) {
      v = gcc(b.cbcr);
      if (branchOn(v)) break;
      IODelay(10);
    }
    on = on && branchOn(v);
    append(line, sizeof line, used, "%s%s %08x", used ? ", " : "", b.name, v);
  }
  note("geni: votes %08x -> %08x (%s, %u lock waits); branches %s: %s", before, after,
       !needed ? "already set" : locked ? "set under the lock" : "lock held elsewhere", waits, on ? "on" : "NOT all on", line);
  return on && (after & kVoteBits) == kVoteBits;
}

// The engine's internal loopback (MOSI to MISO): proves the clocks, the engine's mode and (with SE DMA) the stream's bypass without
// the controller. Its chip select is held high by hand meanwhile (gpio43 as a GPIO output), so the controller never takes the
// pattern for a command even if the pins already belong to the engine; the pattern starts with 0x00 (a read) all the same.
bool PianoTouch::geniLoopback()
{
  uint8_t tx[64], rx[64];
  for (unsigned i = 0; i < sizeof tx; ++i) tx[i] = uint8_t(i ? 0xa5 ^ (i * 37) : 0);
  drive(kCs, true);
  setCtl(kCs, pinCfg(kCs, 0, kDrive6mA, kPullUp, true));
  geni_spi_setup(&fSpi, GENI_SPI_LOOP, 0);
  gDelayCalls = 0;
  fSpi.snap_valid = 0;
  fSpi.poll_limit = pollLimit(sizeof tx);
  const uint64_t t0 = nowUs();
  const int rc = geni_spi_transfer(&fSpi, tx, rx, sizeof tx, 0);
  const uint64_t us = nowUs() - t0;
  geni_spi_setup(&fSpi, 0, 0);
  unsigned same = 0;
  for (unsigned i = 0; i < sizeof tx; ++i) same += rx[i] == tx[i];
  char a[64], b[64];
  note("geni: loopback %s (rc %d, %llu us): %u/64 bytes back; sent %s, got %s", !rc && same == 64 ? "PASSED" : "FAILED", rc,
       (unsigned long long)us, same, hex(tx, 8, a, sizeof a), hex(rx, 8, b, sizeof b));
  if (rc && fSpi.snap_valid)
    note("geni: loopback: M_IRQ %08x STATUS %08x TX_FIFO %08x RX_FIFO %08x DMA tx %08x rx %08x, moved %u/%u", fSpi.snap_irq,
         fSpi.snap_status, fSpi.snap_txfs, fSpi.snap_rxfs, fSpi.snap_dma_tx, fSpi.snap_dma_rx, fSpi.snap_dma_txin, fSpi.snap_dma_rxin);
  return !rc && same == 64;
}

bool PianoTouch::geniUp()
{
  if (!gGcc.va || !gPin[kCs].page.va) {
    note("geni: GCC or the pins did not map");
    return false;
  }
  if (!geniClocks()) return false;
  const Se2Clock c = se2Clock([](uint32_t off) { return gcc(off); });
  const uint32_t want = gArgs.khz * 1000, div = geniDivider(c.seHz, want);
  note("geni: SE2 clock %u Hz (RCG cfg %08x, divider %08x): SPI %u Hz wanted, GENI divider %u -> %u Hz", c.seHz, c.cfg, c.divider, want,
       div, div ? c.seHz / div : 0);
  if (!div) {
    note("geni: the SE2 clock rate is unknown (source not decoded)");
    return false;
  }
  if (!mapRegion(gSe, kSe2, kSe2Bytes) || !mapRegion(gQup, kQup1, kQup1Bytes)) {
    note("geni: SE2 or QUP1 does not map");
    return false;
  }
  fSpi.se = {&gSe, seRd, seWr, seDelay};
  fSpi.wrapper = {&gQup, seRd, seWr, seDelay};
  if (int rc = geni_spi_read_info(&fSpi)) {
    note("geni: read_info %d", rc);
    return false;
  }
  const geni_spi_info &in = fSpi.info;
  note("geni: FW %08x (protocol %u), IF_DISABLE %08x (FIFO %s), STATUS %08x, HW_PARAM_0 %08x (TX FIFO %u words of %u bits), QUP %08x",
       in.fw_revision, in.protocol, in.if_disable, in.fifo_disabled ? "disabled" : "enabled", in.geni_status, in.hw_param0,
       in.tx_fifo_depth, in.fifo_width_bits, in.qup_hw_version);
  if (in.protocol != GENI_PROTO_SPI) {
    note("geni: the engine holds no SPI firmware");
    return false;
  }
  if (in.geni_status & (GENI_STATUS_M_ACTIVE | (1u << 12))) {
    note("geni: a command is running on the engine (not ours): left alone");
    return false;
  }
  fSpi.use_dma = 0;
  if (in.fifo_disabled) {
    if (!gSmmuReady) {
      note("geni: FIFO disabled and stream 0xa3 not bypassing (step 2): no SE DMA");
      return false;
    }
    constexpr uint32_t kHalf = 64 * 1024;
    if (!fDma)
      fDma = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                         IOOptionBits(kIOMemoryMapperNone), 2 * kHalf, 4096);
    IOByteCount contiguous = 0;
    const uint64_t pa = fDma ? fDma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone) : 0;
    uint8_t *va = fDma ? static_cast<uint8_t *>(fDma->getBytesNoCopy()) : nullptr;
    if (!va || !pa || (pa & 0xfff) || contiguous < 2 * kHalf) {
      note("geni: no contiguous DMA buffer (pa %#llx, %llu contiguous)", (unsigned long long)pa, (unsigned long long)contiguous);
      if (!fSpi.dma.tx_virt) OSSafeReleaseNULL(fDma);
      return false;
    }
    bzero(va, 2 * kHalf);
    dmaCache(va, 2 * kHalf, 1);
    // Kept to the end: once the engine has seen these addresses they are never given back (as the 13T's touch code).
    fSpi.use_dma = 1;
    fSpi.dma = {nullptr, dmaClean, dmaCleanInval, dmaInval, va, va + kHalf, pa, pa + kHalf, kHalf};
    note("geni: SE DMA through %#llx (+%#x TX, +%#x RX)", (unsigned long long)pa, 0u, kHalf);
  }
  gDelaySleeps = fSpi.use_dma;
  fRateKhz = (c.seHz / div) / 1000;
  gWait.khz = fRateKhz;
  fSpi.waiting = seWaiting;
  for (unsigned pass = 0; pass < 2; ++pass) {
    const bool irqOn = gArgs.seirq == 2 || (gArgs.seirq == 0 && pass == 1);
    fSpi.poll_only = irqOn ? 2 : 1;
    if (pass && !engineIdle()) {
      note("geni: the engine stays busy after the failed loopback (STATUS %08x): not retried", seRd(&gSe, SE_GENI_STATUS));
      return false;
    }
    int rc = geni_spi_init(&fSpi);
    if (!rc) rc = geni_spi_setup(&fSpi, 0, 0);
    if (!rc) rc = geni_spi_set_clock(&fSpi, want, c.seHz, 0);
    // No chip-select or inter-word delays (K90's driver on this SE writes 0; what the boot chain left would slow every byte).
    if (!rc) seWr(&gSe, 0x278, 0);
    note("geni: init (%s, engine interrupt outputs %s): %d; M_CLK_CFG %08x DMA_MODE %08x SE_IRQ_EN %08x DELAY %08x",
         fSpi.use_dma ? "SE DMA" : "FIFO", irqOn ? "on" : "off", rc, seRd(&gSe, GENI_SER_M_CLK_CFG), seRd(&gSe, SE_GENI_DMA_MODE_EN),
         seRd(&gSe, SE_IRQ_EN), seRd(&gSe, 0x278));
    if (rc) return false;
    if (!gArgs.loopback) break;
    if (geniLoopback()) break;
    if (pass == 1 || gArgs.seirq != 0) return false;
    note("geni: retrying with the engine's interrupt outputs on (piano-touch-seirq=0)");
  }
  // The pins to the engine: function 1 (qup1_se2), 6 mA, no bias, as the DT's qup-spi2 states.
  for (unsigned p = kMiso; p <= kCs; ++p) setCtl(p, pinCfg(p, kFunctionQup, kDrive6mA, 0, false));
  fPinsQup = true;
  note("geni: pins qup1_se2: gpio40 %08x gpio41 %08x gpio42 %08x gpio43 %08x", rd32(pinVa(kMiso)), rd32(pinVa(kMosi)), rd32(pinVa(kClk)),
       rd32(pinVa(kCs)));
  fBus = BusKind::geni;
  fChip.bus.maxWrite = 63 * 1024;
  fChip.bus.maxRead = kMaxFrame - 2;
  return true;
}

// The loopback stays inside the engine: whether the wires carry the rate shows in the first answer of the controller and in the CRC it
// checks the firmware with. When one of them fails at the first start, the bus comes up again at half the rate and keeps it. False: no
// slower rate to try, or the rate has carried an image before, so that it is not the reason.
bool PianoTouch::halfRate()
{
  if (fBus != BusKind::geni || fRateProven || gArgs.khz <= kHalfKhz) return false;
  note("geni: the controller does not get through at %u kHz: %u kHz from here on", gArgs.khz, kHalfKhz);
  gArgs.khz = kHalfKhz;
  return geniUp();
}

void PianoTouch::pinsToGpio()
{
  // As Project-SunUEFI's GPIO SPI: all four GPIO inputs (6 mA, pull-down) first, CS high / CLK and MOSI low, then the outputs on
  // (CS with its pull-up).
  for (unsigned p = kMiso; p <= kCs; ++p) setCtl(p, pinCfg(p, 0, kDrive6mA, kPullDown, false));
  drive(kCs, true);
  drive(kClk, false);
  drive(kMosi, false);
  for (unsigned p = kMosi; p <= kCs; ++p) setCtl(p, pinCfg(p, 0, kDrive6mA, p == kCs ? kPullUp : kPullDown, true));
  fPinsGpio = true;
  fPinsQup = false;
}

bool PianoTouch::gpioUp()
{
  for (unsigned p = kMiso; p <= kCs; ++p)
    if (!gPin[p].page.va) {
      stage(-3, "bus: a pin does not map");
      return false;
    }
  pinsToGpio();
  uint64_t hz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
  fGpio.half_cycle_ticks = touch_spi_half_cycle_ticks(hz, gArgs.khz * 1000);
  for (unsigned p = kMiso; p <= kCs; ++p) fGpio.regs[p] = reinterpret_cast<volatile uint32_t *>(pinVa(p));
  note("gpio: SPI by hand: gpio40 %08x gpio41 %08x gpio42 %08x gpio43 %08x; CS %u CLK %u MISO %u", rd32(pinVa(kMiso)), rd32(pinVa(kMosi)),
       rd32(pinVa(kClk)), rd32(pinVa(kCs)), level(kCs), level(kClk), level(kMiso));
  fBus = BusKind::gpio;
  fChip.bus.maxWrite = 512;
  fChip.bus.maxRead = 64;
  return true;
}

// ------------------------------------------------------------------------------------------------------------- step 4-6
bool PianoTouch::identify()
{
  for (;;) {
    const uint64_t t0 = nowMs();
    const int rc = pianotouch::identify(fChip);
    char id[40];
    note("identify (%s): %s after %u tries, %llu ms: id %s, table %d%s%s, event buffer %#x, poll info %#x", fBus == BusKind::geni ? "GENI" : "by hand",
         rc ? "NO NT36532" : "NT36532", fChip.tries, (unsigned long long)(nowMs() - t0), hex(fChip.id, 6, id, sizeof id), fChip.table,
         rc ? "" : fChip.e ? " (E)" : " (not E)", rc ? "" : fChip.cascade ? ", cascade" : ", single", fChip.eventBuf, fChip.pollInfo);
    if (!rc) return true;
    if (inputQuiescing()) break;
    if (halfRate()) continue;
    if (fBus != BusKind::geni || gArgs.bus != 0) break;
    note("identify: no answer over GENI: SPI by hand on the same pins");
    if (!gpioUp()) return false;
  }
  stage(-4, "identify: no NT36532 trim ID (no controller on this bus, or the bus does not move bits)");
  return false;
}

bool PianoTouch::firmware()
{
  if (!fFw) {
    // lcd-id: GPIO input for one read (function 0, output off, pull and drive kept), then as it was.
    Pin &id = gPin[kLcdId];
    int panel = -1;
    if (id.page.va) {
      setCtl(kLcdId, (id.ctl & ~(kOe | (0xfu << 2)) & ~kEgpioEnable) | (id.ctl & kEgpioPresent ? kEgpioEnable : 0));
      IODelay(20);
      panel = level(kLcdId);
      setCtl(kLcdId, id.ctl);
    }
    fPanel = panel == 1 ? kPanelBoe : panel == 0 ? kPanelCsot : kPanelUnknown;
    const bool boe = panel == 1;
    fFw = boe ? piano_touch_firmware_boe : piano_touch_firmware_csot;
    fFwBytes = uint32_t(boe ? piano_touch_firmware_boe_size : piano_touch_firmware_csot_size);
    fFwName = boe ? "BOE" : "CSOT";
    note("firmware: lcd-id gpio100 = %d: %s panel, image %u bytes%s", panel, fFwName, fFwBytes, panel < 0 ? " (pin did not map: CSOT)" : "");
    if (!fFwBytes || parseImage(fFw, fFwBytes, fImage)) {
      stage(-5, "firmware: no usable image for this panel (built without it? tooling/k27/build-native-piano-touch.sh)");
      return false;
    }
  }
  int rc;
  do {
    const uint64_t t0 = nowMs();
    rc = download(fChip, fImage, fFw, fFwBytes);
    ++fDownloads;
    note("firmware: download %u %s: attempt %u, stage %u (rc %d), %u bytes written, %llu ms; reset state %#04x after %u polls%s",
         fDownloads, rc ? "FAILED" : "done", fChip.attempt, fChip.stage, fChip.stageRc, fChip.written, (unsigned long long)(nowMs() - t0),
         fChip.resetState, fChip.polls, fImage.cascade2nd ? "" : " (no auto copy)");
  } while (rc && !inputQuiescing() && halfRate());
  if (rc) {
    stage(-5, "firmware: the controller did not boot the image (reset state never 0xa0..0xaf)");
    return false;
  }
  fRateProven = true;
  // The edges latched until now were the old firmware's (or its watchdog state's): the new one's first announced frame comes next.
  fPin.clear();
  fQuiet.started(nowMs());
  return true;
}

static const char *command(int rc) { return rc == 1 ? "not sent" : rc == 0 ? "taken" : "NOT taken (continuing)"; }

bool PianoTouch::startScanning()
{
  const int rc = pianotouch::start(fChip, gArgs.baseline != 0, gArgs.mode);
  note("start: %s (rc %d); payload %u bytes (reported %u), frame %u bytes; firmware info version %#x %s, x %u y %u; reset state %#04x "
       "(%s after %u polls); stylus off %s, baseline command (%u) %s, mode %u %s",
       rc ? "FAILED" : "scanning", rc, fChip.payload, fChip.payloadReported, frameBytes(fChip), fChip.fwVersion,
       fChip.fwInfoValid ? "(valid)" : "(NOT valid)", fChip.xNum, fChip.yNum, fChip.resetState, fChip.calibrated ? "calibrated" : "NOT calibrated",
       fChip.polls, command(fChip.stylusRc), kIdleBaselineUpdate, command(fChip.baselineRc), gArgs.mode, command(fChip.modeRc));
  fPenScan.restarted(true, fChip.stylusRc == kOk);
  if (rc || !fChip.fwInfoValid) {
    stage(-6, rc ? "start: the bus failed during the start sequence" : "start: invalid firmware complement");
    return false;
  }
  return true;
}

// ------------------------------------------------------------------------------------------------- the event service (level 2)
// The touch screen's IOHIDEventDriver is seen at its first publication: eventServicePublished records it and binds the display.
void PianoTouch::watchEventServices()
{
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    fPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, eventServicePublished, this, nullptr);
    matching->release();
  }
}

bool PianoTouch::eventServicePublished(void *target, void *, IOService *service, IONotifier *)
{
  PianoTouch *self = static_cast<PianoTouch *>(target);
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider()) {
    if (OSDynamicCast(PianoTouchScreen, provider)) {
      auto flag = [service](const char *key) {
        const OSObject *o = service->getProperty(key);
        return o == kOSBooleanTrue ? 1 : o == kOSBooleanFalse ? 0 : -1;
      };
      self->fNativeDriver = service->getMetaClass()->getClassName();
      self->fNativeDispInt = flag("DisplayIntegrated");
      self->fNativeBuiltIn = flag("Built-In");
      const OSDictionary *dig = OSDynamicCast(OSDictionary, service->getProperty("Digitizer"));
      const OSObject *cd = dig ? dig->getObject("collectionDispatch") : nullptr;
      self->fNativeCollection = cd == kOSBooleanTrue ? 1 : cd == kOSBooleanFalse ? 0 : -1;
      const OSNumber *pg = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsagePage"));
      const OSNumber *us = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsage"));
      self->fNativePage = pg ? pg->unsigned32BitValue() : 0;
      self->fNativeUsage = us ? us->unsigned32BitValue() : 0;
      // The display binding: the device's displayUUID onto the event service, here, in the first-publish notification: before the HID
      // event system (and with it WindowServer and BackBoard) reads the service's properties at its first-match notification.
      service->retain();
      IOLockLock(self->fScreenLock);
      IOService *previous = self->fEventService;
      self->fEventService = service;
      OSObject *uuid = provider->copyProperty("displayUUID");
      if (OSDynamicCast(OSString, uuid)) service->setProperty("displayUUID", uuid);
      self->fNativeUuidOnService = OSDynamicCast(OSString, service->getProperty("displayUUID")) ? 1 : 0;
      IOLockUnlock(self->fScreenLock);
      OSSafeReleaseNULL(previous);
      OSSafeReleaseNULL(uuid);

      note("native: event service %s published on the touch screen: DisplayIntegrated %d, Built-In %d, collection dispatch %d, primary "
           "usage %#x/%#x, displayUUID %s", self->fNativeDriver, self->fNativeDispInt, self->fNativeBuiltIn, self->fNativeCollection,
           self->fNativePage, self->fNativeUsage, self->fNativeUuidOnService == 1 ? self->fNativeUuid : "none");
      break;
    }
  }
  return true;
}

// The display's rotation (piano-touch-rotate=1), from a kernel caller: param1 = degrees (uintptr_t), param2 = the caller's name. Only
// recorded; the frame thread takes it at the next touch-down.
IOReturn PianoTouch::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  if (name && name->isEqualTo(pianotouch::kFunctionPanel)) {
    if (p1) {
      fPanelPark.release();
      wakeWorker();
      return kIOReturnSuccess;
    }
    if (!__atomic_load_n(&fServing, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    fPanelPark.request();
    wakeWorker();
    const uint64_t end = nowMs() + 600;
    do {
      if (fPanelPark.state() == PanelPark::held ||
          __atomic_load_n(&fParked, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
      IOSleep(1);
    } while (nowMs() < end);
    if (fPanelPark.cancelRequest()) wakeWorker();
    return fPanelPark.state() == PanelPark::held ? kIOReturnSuccess : kIOReturnTimeout;
  }
  if (name && name->isEqualTo(pianotouch::kFunctionContact)) {   // PianoTouchClient.h: one word, no lock, no wait
    if (!p1) return kIOReturnBadArgument;
    *static_cast<uint64_t *>(p1) = __atomic_load_n(&fLastContactMs, __ATOMIC_ACQUIRE);
    return kIOReturnSuccess;
  }
  if (!name || !name->isEqualTo(PAT_FUNCTION)) return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
  if (!gArgs.rotate) return kIOReturnUnsupported;
  if (uintptr_t(p1) > 270 || !pat_request(&fRotation, uint32_t(uintptr_t(p1)))) return kIOReturnBadArgument;
  __atomic_store_n(&fRotationSource, p2 ? static_cast<const char *>(p2) : "a kernel caller", __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

// The same from user space (IORegistryEntrySetCFProperty): "piano-touch-rotation" = 0/90/180/270, from root or the console user (the
// rotation agent runs as the logged-in user; a user process can choose only among the four rotations). "PianoPenScan" = false keeps the
// controller from looking for the pen, true lets it while the pen is connected. "PianoTouchNumbers": root's alone (numbersFrom).
IOReturn PianoTouch::setProperties(OSObject *properties)
{
  OSDictionary *d = OSDynamicCast(OSDictionary, properties);
  OSNumber *degrees = d ? OSDynamicCast(OSNumber, d->getObject(PAT_PROPERTY)) : nullptr;
  OSBoolean *scan = d ? OSDynamicCast(OSBoolean, d->getObject(kPenScanProperty)) : nullptr;
  if (OSObject *numbers = d ? d->getObject(kNumbersProperty) : nullptr) return numbersFrom(OSDynamicCast(OSData, numbers));
  if (!scan && (!degrees || !gArgs.rotate)) return IOService::setProperties(properties);   // as before this override (unsupported)
  if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess &&
      IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeConsoleUser) != kIOReturnSuccess)
    return kIOReturnNotPrivileged;
  if (scan) {
    __atomic_store_n(&fPenAllowed, scan->isTrue(), __ATOMIC_RELEASE);
    wakeWorker();
    return kIOReturnSuccess;
  }
  if (degrees->unsigned64BitValue() > 270 || !pat_request(&fRotation, degrees->unsigned32BitValue())) return kIOReturnBadArgument;
  __atomic_store_n(&fRotationSource, "setProperties", __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

// Root's numbers of the panel (PanelNumbers.h), checked here, taken by the frame thread (takeNumbers). The last ones count.
IOReturn PianoTouch::numbersFrom(OSData *data)
{
  if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
  if (!fNumbersLock) return kIOReturnNotReady;
  PanelNumbers *n = static_cast<PanelNumbers *>(IOMallocZeroData(sizeof(PanelNumbers)));
  if (!n) return kIOReturnNoMemory;
  const char *why = data ? readNumbers(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), *n) : "not data";
  if (why) {
    note("calibration: numbers NOT taken: %s", why);
    IOFreeData(n, sizeof(PanelNumbers));
    return kIOReturnBadArgument;
  }
  IOLockLock(fNumbersLock);
  PanelNumbers *before = fNumbersNext;
  if (before) n->keep(*before);   // the other pen's, not taken yet
  __atomic_store_n(&fNumbersNext, n, __ATOMIC_RELEASE);
  IOLockUnlock(fNumbersLock);
  if (before) IOFreeData(before, sizeof(PanelNumbers));
  wakeWorker();
  return kIOReturnSuccess;
}

static pianogpuboost::InputBoostSender gGpuBoost;   // zero-initialised: PianoA830's piano-gpu-boost (PianoGpuBoost.h)

// The tracker's notes of this frame (TouchTrack.h). Every contact has its line when it lifts: a problem report carries them, and the one that
// jumped is one among hundreds (W-646). Where it came down only for the first 200 lines, then about every 20th contact. Positions only at
// level 1 or with piano-touch-trace=1: on the on-screen keyboard they would be what was typed; how far a contact went is not.
void PianoTouch::contacts(uint64_t now)
{
  const bool show = gArgs.level < 2 || gArgs.trace;
  for (unsigned i = 0; i < fTracker.noteCount; ++i) {
    const TrackNote &n = fTracker.notes[i];
    const Track &t = n.track;
    if (n.kind == TrackNoteKind::down) {
      if (fContactLines >= 200 && t.id % 20) continue;
      ++fContactLines;
    }
    const char *palm = t.palm ? " (a palm's)" : "";
    switch (n.kind) {
    case TrackNoteKind::down:
      if (show) note("contact %u down at (%d, %d) px, peak %d, area %u nodes%s, frame %u", t.id, t.x, t.y, t.peak, t.area, palm, fMatrix->lastFrameNo);
      else note("contact %u down, peak %d, area %u nodes%s", t.id, t.peak, t.area, palm);
      break;
    case TrackNoteKind::up:
      if (show)
        note("contact %u up at (%d, %d) px after %llu ms (%u frames, peak up to %d, area up to %u nodes)%s", t.id, t.x, t.y,
             (unsigned long long)(now - t.downMs), t.frames, t.maxPeak, t.maxArea, palm);
      else
        note("contact %u up after %llu ms (%u frames, peak up to %d, area up to %u nodes), %u px from where it came down, %u px at most in one "
             "frame%s", t.id, (unsigned long long)(now - t.downMs), t.frames, t.maxPeak, t.maxArea,
             unsigned(detail::length(t.rawX - t.landX, t.rawY - t.landY)), t.leap, palm);
      if (t.leap > fLongestLeap) __atomic_store_n(&fLongestLeap, t.leap, __ATOMIC_RELAXED);
      break;
    case TrackNoteKind::palm:
      note("contact %u is a palm (area %u nodes, %u peaks in its blob): no touch from it", t.id, t.area, t.blobPeaks);
      break;
    }
  }
}

// The touches of this frame: every active contact is a touch of the native touch screen, in a slot of its own from its first frame to
// its lift (TouchNative.h); macOS makes the gestures (scroll, pinch, rotate, smart magnify, long-press right click). Nothing is cancelled
// when a finger joins. The rotation is latched when the first finger lands, never in the middle of a touch. fScreenLock keeps the
// delivery and the tracked slots on the same device (the "uuid=" republication swaps it).
void PianoTouch::touches(uint64_t now)
{
  const bool activeFingers = trackerActive(fTracker, true) != 0;
  if (activeFingers) {
    __atomic_store_n(&fLastContactMs, now, __ATOMIC_RELEASE);
    piano_dpu_display_input();   // before any report: a weak contact's first one comes a frame later, a resting finger sends none
  }
  if (!fScreenLock) return;   // piano-touch=1: the contacts are logged, nothing goes to macOS
  bool notifyMode = false;
  IOLockLock(fScreenLock);
  fScreenInputBusy = trackerLive(fTracker) != 0;
  if (!fScreenInputBusy) nativeSwitch();   // an axes switch (machdep.piano_touch_native) when no contact is active
  fGlassTouched = trackerActive(fTracker, false) != 0;
  if (!fGlassTouched) fSwitchWaitClear = false;
  if (gArgs.rotate && nativeIdle(fNative) && fTrackpad.idle() && activeFingers) {
    const uint32_t was = fRotation.shown;
    if (pat_latch(&fRotation, 1) != was) {
      note("rotation: %u degrees from this touch on (was %u; from %s, change %u)", fRotation.shown, was,
           __atomic_load_n(&fRotationSource, __ATOMIC_RELAXED),
           fRotation.changes);
      setProperty(PAT_PROPERTY, uint64_t(fRotation.shown), 32);
    }
  }
  const bool accepting = touchAccepting() && !fSwitchWaitClear;
  if (__atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE) == kTouchModeTrackpad) {
    if (fMt) {
      if (fTrackpad.idle()) fGpuContacts.contacts.ended();
      fTrackpad.frame(fTracker, fRotation.shown, now, accepting, fMtBuffers->out);
      if (trackpadGpuBoost(fGpuContacts.contacts, fMtBuffers->out, now)) piano_gpu_contact_begin();
      deliverTrackpad(fMtBuffers->out, now);
    }
  } else if (fScreen) {
    NativeOut no;
    if (nativeIdle(fNative)) fGpuContacts.contacts.ended();   // also what a cancel outside this function ended
    nativeFrame(fNative, fTracker, fRotation.shown, accepting, no);   // not accepting: cancels what is live, opens nothing
    // Before HID delivery. A script's frames (TouchInject.h) count as the glass's do: they drive the same UI on a lit panel.
    if (fGpuContacts.frame(no, now)) piano_gpu_contact_begin();
    deliverNative(no);
    nativeCheck("frame");
  } else if (fScreenInputBusy && fScreenReplacing) {
    fNative.blocked = true;   // the fingers on the glass while the screen is replaced: none of them once it is back
  }
  if (!fGlassLocked && touchAccepting() && fFourTap.step(fTracker, now))
    notifyMode = switchTouchModeLocked(touchMode() == kTouchModeDirect ? kTouchModeTrackpad : kTouchModeDirect, "4-finger double-tap");
  IOLockUnlock(fScreenLock);
  if (notifyMode) publishTouchMode();
}

// ------------------------------------------------------------------------------------------- the native touch screen's reports
bool PianoTouch::publishNative(bool first)
{
  PianoTouchScreen *s = OSTypeAlloc(PianoTouchScreen);
  if (!s || !s->init(nullptr)) {
    OSSafeReleaseNULL(s);
    note("native: FAILED: the touch screen's init");
    return false;
  }
  s->setProperty(kIOHIDBuiltInKey, true);
  s->setProperty("DisplayIntegrated", true);
  s->setProperty("DigitizerCollectionDispatch", true);
  if (fNativeUuid[0]) s->setProperty("displayUUID", fNativeUuid);
  if (!s->attach(this)) {
    OSSafeReleaseNULL(s);
    note("native: FAILED: the touch screen's attach");
    return false;
  }
  if (!s->start(this)) {
    s->detach(this);
    OSSafeReleaseNULL(s);
    note("native: FAILED: the touch screen's IOHIDDevice::start");
    return false;
  }
  s->registerService();
  IOLockLock(fScreenLock);
  fScreen = s;
  if (first) nativeReset(fNative, gArgs.nativeAxes != 0);
  note("native: touch screen %s: vendor %#x product %#x location %#x, %u-byte descriptor (Digitizer / Touch Screen, %u fingers), "
       "%u-byte reports, registry ID %#llx; every finger is a touch of it; axes %s; displayUUID %s", first ? "published" : "published again",
       kScreenVendorId, kScreenProductId, kScreenLocationId, kScreenDescriptor.length, kScreenSlots, kScreenReportBytes,
       s->getRegistryEntryID(), fNative.panelAxes ? "the panel's" : "the rotated desktop's", fNativeUuid[0] ? fNativeUuid : "none");
  note("native: displayUUID from %s", fNativeUuidSource);
  IOLockUnlock(fScreenLock);
  return true;
}

bool PianoTouch::publishTrackpad()
{
  PianoTouchMT *m = OSTypeAlloc(PianoTouchMT);
  if (!m || !m->init(nullptr)) {
    OSSafeReleaseNULL(m);
    note("trackpad: FAILED: PianoTouchMT init");
    return false;
  }
  m->setProperty(kIOHIDBuiltInKey, true);
  if (!m->attach(this)) {
    OSSafeReleaseNULL(m);
    note("trackpad: FAILED: PianoTouchMT attach");
    return false;
  }
  if (!m->start(this)) {
    m->detach(this);
    OSSafeReleaseNULL(m);
    note("trackpad: FAILED: PianoTouchMT start");
    return false;
  }
  m->registerService();
  IOLockLock(fScreenLock);
  fMt = m;
  fTrackpad.reset();
  fMtDelivery.reset();
  fMtClock.reset();
  IOLockUnlock(fScreenLock);
  note("trackpad: virtual multitouch trackpad published: vendor %#x product %#x location %#x, %u-byte descriptor, surface %u x %u (0.01 mm); mode=%u (direct touch default, 4-finger double-tap or %s toggles)",
       kMtVendorId, kMtProductId, kMtTouchLocationId, kMtDescriptor.length, kMtTouchSurface.width, kMtTouchSurface.height,
       touchMode(), kTouchModeSysctl);
  return true;
}

bool PianoTouch::sendTrackpad(const TrackpadFrame &fr, uint64_t nowMs, NativeOrigin origin)
{
  if (!fMt || !fMtReport) return false;
  gPerfInput.notify(pianoperf::kTouch);
  piano_dpu_display_input();
  const uint32_t ts = fMtClock.next(nowMs, fr.dtMs);
  fMtReport->setLength(trackpadReport(fr, ts, static_cast<uint8_t *>(fMtReport->getBytesNoCopy())));   // kMtMaxReport bytes
  const IOReturn rc = fMt->handleReport(fMtReport);
  if (rc == kIOReturnSuccess) {
    __atomic_add_fetch(&fMtSent, 1, __ATOMIC_RELAXED);
    if (origin == NativeOrigin::finger) {
      pianohid::ActivityContact down[kMtMaxFingers];
      unsigned n = 0;
      for (unsigned i = 0; i < fr.n && n < kMtMaxFingers; ++i) {
        if (fr.f[i].state == kMtStateStart || fr.f[i].state == kMtStateTouching)
          down[n++] = {fr.f[i].id, fr.f[i].x, fr.f[i].y};
      }
      const int32_t moveX = int32_t((int64_t(kActivityMovePx) * 2 * kMtMaxX) / kPanelW);
      const int32_t moveY = int32_t((int64_t(kActivityMovePx) * 2 * kMtMaxY) / kPanelW);
      fMt->fContacts.user(down, n, moveX, moveY, [this] { return fMt->fActivity.tickle(fMt); });
      if (fr.button && !fr.n) fMt->fActivity.tickle(fMt);   // a tap's click: its fingers were never sent
    } else {
      fMt->fContacts.driver();
    }
  } else if (__atomic_add_fetch(&fMtErrors, 1, __ATOMIC_RELAXED) <= 5) {
    note("trackpad: handleReport %#x", rc);
  }
  return rc == kIOReturnSuccess;
}

void PianoTouch::deliverTrackpad(const TrackpadOut &o, uint64_t nowMs)
{
  if (!o.frameCount) return;
  fMtClock.beginFrame(nowMs);
  fMtDelivery.submit(o, nowMs, [&](const TrackpadFrame &fr, uint64_t at, NativeOrigin origin) {
    return sendTrackpad(fr, at, origin);
  });
}

bool PianoTouch::switchTouchModeLocked(uint32_t nextMode, const char *why)
{
  if (nextMode > kTouchModeTrackpad || (nextMode == kTouchModeTrackpad && !fMt)) return false;
  const uint32_t prev = __atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE);
  if (nextMode == prev) return false;
  const uint64_t now = nowMs();
  nativeCancel(fNative, fMtBuffers->cancel);
  if (fScreen) deliverNative(fMtBuffers->cancel);
  nativeCheck("mode switch");
  fTrackpad.cancel(fMtBuffers->out);
  if (fMt) deliverTrackpad(fMtBuffers->out, now);
  fFourTap.reset();
  // Not fTracker: a write of the sysctl comes on its own thread, while the frame thread may be updating the contacts.
  fSwitchWaitClear = fGlassTouched;
  __atomic_store_n(&fTouchModeBy, why, __ATOMIC_RELAXED);   // a literal
  __atomic_store_n(&fTouchModeMs, now, __ATOMIC_RELAXED);
  __atomic_store_n(&fTouchMode, uint8_t(nextMode), __ATOMIC_RELEASE);
  const uint32_t count = __atomic_add_fetch(&fTouchModeSwitches, 1, __ATOMIC_RELAXED);
  note("mode: %s -> %s (%s, switch #%u%s)", prev == kTouchModeTrackpad ? "virtual-trackpad" : "direct-touch",
       nextMode == kTouchModeTrackpad ? "virtual-trackpad" : "direct-touch", why, count,
       fSwitchWaitClear ? ", waiting for clear glass" : "");
  return true;
}

// Outside fScreenLock. The tap and the sysctl may switch at once: whoever writes last must write the mode there is now.
void PianoTouch::publishTouchMode()
{
  uint32_t mode;
  do {
    mode = touchMode();
    setProperty(kTouchModeProperty, uint64_t(mode), 32);
  } while (mode != touchMode());
  messageClients(kIOMessageServicePropertyChange, const_cast<char *>(kTouchModeProperty));
}

int PianoTouch::setTouchMode(uint32_t mode, const char *why)
{
  if (mode > kTouchModeTrackpad) return EINVAL;
  if (!fScreenLock) return ENOENT;
  IOLockLock(fScreenLock);
  const bool missing = mode == kTouchModeTrackpad && !fMt;
  if (fGlassLocked && !missing) fUnlockedMode = uint8_t(mode);   // the lock page keeps its touch screen: from the unlocking on
  const bool changed = !fGlassLocked && switchTouchModeLocked(mode, why ? why : "sysctl");
  IOLockUnlock(fScreenLock);
  if (changed) publishTouchMode();
  return missing ? ENODEV : 0;
}

// Whether a password or PIN is asked for: nobody logged in, or the console's session locked. loginwindow tells the registry root
// (IOConsoleUsers), and the kernel adds its own IOConsoleLocked and tells those who asked (IOService::updateConsoleUsers, message
// kIOMessageConsoleSecurityChange): nothing is polled. Both are read: IOConsoleLocked follows a lock time the session may leave out.
static bool consoleLocked()
{
  IORegistryEntry *root = IORegistryEntry::getRegistryRoot();
  OSObject *flag = root->copyProperty("IOConsoleLocked"), *list = root->copyProperty("IOConsoleUsers");
  bool locked = flag == kOSBooleanTrue;
  if (OSArray *users = OSDynamicCast(OSArray, list))
    for (unsigned i = 0; i < users->getCount(); ++i) {
      OSDictionary *user = OSDynamicCast(OSDictionary, users->getObject(i));
      locked |= user && user->getObject("kCGSSessionOnConsoleKey") == kOSBooleanTrue && user->getObject("CGSSessionScreenIsLocked") == kOSBooleanTrue;
    }
  OSSafeReleaseNULL(list);
  OSSafeReleaseNULL(flag);
  return locked;
}

void PianoTouch::readLock()
{
  bool locked;
  do lockChanged(locked = consoleLocked());   // two notices at once: what is true after both counts
  while (locked != consoleLocked());
}

void PianoTouch::watchLock()
{
  if (const OSSymbol *type = OSSymbol::withCStringNoCopy("IOConsoleSecurityInterest")) {
    fLockNotice = getServiceRoot()->registerInterest(type, [](void *self, void *, UInt32, IOService *, void *, vm_size_t) -> IOReturn {
      static_cast<PianoTouch *>(self)->readLock();
      return kIOReturnSuccess;
    }, this);
    type->release();
  }
  if (fLockNotice) readLock();
  else note("mode: no notice of a locked screen: the glass keeps its mode there");
}

// The screen locked (the login window too) or unlocked, from the kernel's own notice (watchLock): a password or a PIN
// is typed with the fingers, so the glass is a touch screen there, and after it what it was before. No double-tap switches it there: users had learned one to get away from the trackpad on that page, and it would now lead into it (W-646).
void PianoTouch::lockChanged(bool locked)
{
  if (!fScreenLock) return;
  IOLockLock(fScreenLock);
  bool changed = false;
  if (locked != fGlassLocked) {
    if (locked) fUnlockedMode = uint8_t(touchMode());
    fGlassLocked = locked;
    fFourTap.reset();
    changed = switchTouchModeLocked(locked ? kTouchModeDirect : fUnlockedMode, locked ? "screen locked" : "screen unlocked");
  }
  IOLockUnlock(fScreenLock);
  if (changed) publishTouchMode();
}

// Root's "uuid=U": the touch screen published again with the display UUID (WindowServer and BackBoard read a service's displayUUID
// when it appears, never later). Only with no contact and no touch going on; the old device is terminated and its clients given up to
// 3 s to let go before the new one appears (BackBoard then acquires the new one as the main display's digitizer).
int PianoTouch::republishNative(const char *uuid)
{
  if (!fScreenLock) return ENOENT;
  IOLockLock(fScreenLock);
  PianoTouchScreen *old = fScreen;
  if (!old || fScreenReplacing || fScreenInputBusy || !nativeIdle(fNative) || fNativeDelivery.retry) {
    IOLockUnlock(fScreenLock);
    return old ? EBUSY : ENOENT;
  }
  fScreenReplacing = true;
  fUuidOverride = true;
  IOService *previous = fEventService;
  fEventService = nullptr;
  fScreen = nullptr;
  strlcpy(fNativeUuid, uuid, sizeof fNativeUuid);
  fNativeUuidSource = "uuid=";
  IOLockUnlock(fScreenLock);
  fNativeUuidOnService = -1;
  fNativeDriver = "none";
  OSSafeReleaseNULL(previous);
  old->terminate();
  unsigned waitedMs = 0;
  while (old->getClient() && waitedMs < 3000) {
    IOSleep(50);
    waitedMs += 50;
  }
  note("native: the touch screen terminated for displayUUID %s (its clients %s after %u ms)", fNativeUuid, old->getClient() ? "still there" :
       "gone", waitedMs);
  old->release();
  __atomic_add_fetch(&fNativeRepublishes, 1, __ATOMIC_RELAXED);
  const bool published = publishNative(false);
  IOLockLock(fScreenLock);
  fScreenReplacing = false;
  IOLockUnlock(fScreenLock);
  return published ? 0 : EIO;
}

// One report to macOS; source says whose it is. IOHIDSystem counts a taken report of the fingers' as user activity when a finger landed,
// lifted or moved in it (ledger 25, W-186), and never a cancel or a release of this driver's. The caller owns fScreenLock.
bool PianoTouch::sendNative(const uint8_t *bytes, const NativeSource &source)
{
  if (!fScreen) return false;
  gPerfInput.notify(pianoperf::kTouch);
  piano_dpu_display_input();
  memcpy(fReport->getBytesNoCopy(), bytes, kScreenReportBytes);
  const IOReturn rc = fScreen->handleReport(fReport);
  if (rc == kIOReturnOffline) __atomic_add_fetch(&fNativeDropped, 1, __ATOMIC_RELAXED);
  else __atomic_add_fetch(&fNativeSent, 1, __ATOMIC_RELAXED);
  if (rc == kIOReturnSuccess) {
    if (source.origin == NativeOrigin::finger) {
      pianohid::ActivityContact down[kScreenSlots];
      const unsigned n = screenContacts(bytes, down);
      fScreen->fContacts.user(down, n, source.moveX, source.moveY, [this] { return fScreen->fActivity.tickle(fScreen); });
    } else {
      fScreen->fContacts.driver();
    }
  } else if (__atomic_add_fetch(&fNativeErrors, 1, __ATOMIC_RELAXED) <= 5) note("native: handleReport %#x", rc);
  return rc == kIOReturnSuccess;
}

void PianoTouch::flushReleases()
{
  if (!fNativeDelivery.retry && !fMtDelivery.retry) return;
  const uint64_t now = nowMs();
  IOLockLock(fScreenLock);
  if (fScreen) fNativeDelivery.flush([&](const uint8_t *bytes, const NativeSource &source) { return sendNative(bytes, source); });
  if (fMt) fMtDelivery.flush(now, [&](const TrackpadFrame &fr, uint64_t at, NativeOrigin origin) { return sendTrackpad(fr, at, origin); });
  IOLockUnlock(fScreenLock);
}

void PianoTouch::waitParked(uint32_t seen)
{
  flushReleases();
  if (fNativeDelivery.retry || fMtDelivery.retry) fWake.wait(seen, 1000);
  else fWake.wait(seen);
}

void PianoTouch::deliverNative(const NativeOut &o)
{
  fNativeDelivery.submit(o, [&](const uint8_t *bytes, const NativeSource &source) { return sendNative(bytes, source); });
  const bool show = gArgs.level < 2 || gArgs.trace;   // positions only with the trace (a password on an on-screen keyboard)
  for (unsigned i = 0; i < o.noteCount; ++i) {
    const NativeNote &m = o.notes[i];
    if (fNativeLines >= 200 && fNative.downs % 20) continue;
    ++fNativeLines;
    char at[48] = "";
    if (show) snprintf(at, sizeof at, " at (%u, %u) of 32767", unsigned(m.x), unsigned(m.y));
    switch (m.kind) {
    case NativeNoteKind::down: note("native: contact %u down as touch %u%s", m.track, m.slot + 1u, at); break;
    case NativeNoteKind::up: note("native: touch %u (contact %u) up%s", m.slot + 1u, m.track, at); break;
    case NativeNoteKind::cancel: note("native: touch %u (contact %u) cancelled", m.slot + 1u, m.track); break;
    case NativeNoteKind::palm: note("native: contact %u turned palm: every touch cancelled, nothing until every contact is up", m.track); break;
    case NativeNoteKind::full: note("native: contact %u: all %u touches in use, not sent", m.track, kScreenSlots); break;
    }
  }
}

// The frame thread, no contact active: the axes root asked for.
void PianoTouch::nativeSwitch()
{
  if (!fScreen || fScreenInputBusy || !nativeIdle(fNative)) return;
  const int axes = __atomic_exchange_n(&fAxesWant, -1, __ATOMIC_ACQ_REL);
  if (axes >= 0 && (axes != 0) != fNative.panelAxes) {
    fNative.panelAxes = axes != 0;
    note("native: axes: %s from this touch on", fNative.panelAxes ? "the panel's" : "the rotated desktop's");
  }
}

// Root's word (machdep.piano_touch_native): axes=panel, axes=desktop (taken by the frame thread when no contact is active), uuid=U.
int PianoTouch::nativeWrite(const char *text, unsigned len)
{
  if (!fScreenLock) return ENOENT;
  IOLockLock(fScreenLock);
  const bool published = fScreen != nullptr;
  IOLockUnlock(fScreenLock);
  if (!published) return ENOENT;
  char w[64] = {};
  unsigned n = 0;
  for (unsigned i = 0; i < len && text[i] && n + 1 < sizeof w; ++i)
    if (text[i] > ' ') w[n++] = text[i];
  if (!strcmp(w, "axes=panel")) __atomic_store_n(&fAxesWant, 1, __ATOMIC_RELEASE);
  else if (!strcmp(w, "axes=desktop")) __atomic_store_n(&fAxesWant, 0, __ATOMIC_RELEASE);
  else if (!strncmp(w, "uuid=", 5)) {
    if (!screenUuidValid(w + 5)) return EINVAL;
    note("native: \"uuid=\" asked: the touch screen is published again with displayUUID %s", w + 5);
    return republishNative(w + 5);
  }
  else return EINVAL;
  note("native: \"%s\" asked: taken when no contact is active", w);
  wakeWorker();
  return 0;
}

// A line per frame, the oldest first: frame ms contact still x y rawx rawy peak area load row col and the 9 x 9 nodes.
size_t PianoTouch::traceText(char *out, size_t size) const
{
  size_t used = 0;
  out[0] = 0;
  TraceEntry e;
  for (uint32_t back = kTraceFrames; fTrace && back--;) {
    if (!traceRead(*fTrace, back, e)) continue;
    append(out, size, used, "%u %u %u %u %d %d %d %d %d %u %d %u %u ", e.frame, e.ms, e.id, e.still, e.x, e.y, e.rawX, e.rawY, e.peak,
           e.area, e.load, e.row, e.col);
    for (int32_t i = 0; i < kTraceSide * kTraceSide; ++i) append(out, size, used, i ? ",%d" : "%d", e.node[i]);
    append(out, size, used, "\n");
  }
  return used;
}

void PianoTouch::nativeStatus(char *out, size_t size)
{
  size_t used = 0;
  out[0] = 0;
  if (fScreenLock) IOLockLock(fScreenLock);
  append(out, size, used, "published=%u driver=%s slots=%u axes=%s displayintegrated=%d builtin=%d collection=%d primary=%#x/%#x",
         fScreen ? 1u : 0u, fNativeDriver, kScreenSlots, fNative.panelAxes ? "panel" : "desktop", fNativeDispInt, fNativeBuiltIn,
         fNativeCollection, fNativePage, fNativeUsage);
  append(out, size, used, " reports=%u errors=%u downs=%u ups=%u cancels=%u palms=%u full=%u maxfingers=%u rotation=%u", fNativeSent,
         fNativeErrors, fNative.downs, fNative.ups, fNative.cancels, fNative.palms, fNative.full, fNative.maxFingers, fRotation.shown);
  append(out, size, used, " open=%u unbalanced=%u", nativeOpen(fNative), fNativeUnbalanced);
  append(out, size, used, " uuid=%s uuidsrc=%s uuidservice=%d republishes=%u dropped=%u", fNativeUuid[0] ? fNativeUuid : "none",
         fNativeUuidSource, fNativeUuidOnService, fNativeRepublishes, fNativeDropped);

  if (fScreenLock) IOLockUnlock(fScreenLock);
  append(out, size, used, " inject=%u played=%u refused=%u last=\"%s\"", fInjectNext ? 1u : 0u, fInjectPlayed, fInjectRefused, fInjectStatus);
  // fPin is published before the first upload. Its generation counts GPIO162 interrupts.
  const bool serving = __atomic_load_n(&fServing, __ATOMIC_ACQUIRE);
  append(out, size, used, " irq_events=%u irq_live=%u", serving ? fPin.gen() : 0u, serving && fPin.live() ? 1u : 0u);
  append(out, size, used, " irq_storm=%u irq_dupe_peeks=%u irq_drains=%u", 1u,
         __atomic_load_n(&fDuplicatePeeks, __ATOMIC_RELAXED), __atomic_load_n(&fStormDrains, __ATOMIC_RELAXED));
  append(out, size, used, " irq_backoff16=%u irq_backoff32=%u",
         __atomic_load_n(&fBackoff16, __ATOMIC_RELAXED), __atomic_load_n(&fBackoff32, __ATOMIC_RELAXED));

  append(out, size, used, " irq_redoze=%u irq_redoze_acks=%u irq_redoze_errors=%u",
         __atomic_load_n(&fReDozes, __ATOMIC_RELAXED), __atomic_load_n(&fReDozeAcks, __ATOMIC_RELAXED),
         __atomic_load_n(&fReDozeErrors, __ATOMIC_RELAXED));
  // The idle mode asked for after a touch (TouchPace.h IdleDoze); idle_quiet: the controller announces no stream of frames now.
  append(out, size, used, " idle_asks=%u idle_acks=%u idle_errors=%u idle_quiet=%u",
         __atomic_load_n(&fIdleAsks, __ATOMIC_RELAXED), __atomic_load_n(&fIdleAcks, __ATOMIC_RELAXED),
         __atomic_load_n(&fIdleErrors, __ATOMIC_RELAXED), __atomic_load_n(&fQuiet.quiet, __ATOMIC_RELAXED) ? 1u : 0u);
  // What a frame costs (TouchPace.h FrameCost), sums: divide the difference of two readings by that of cost_frames.
  append(out, size, used, " cost_frames=%u cost_read_us=%llu cpu_wait_us=%llu cpu_copy_us=%llu cpu_decode_us=%llu",
         __atomic_load_n(&fCost.frames, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&fCost.readUs, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&fCost.waitNs, __ATOMIC_RELAXED) / 1000,
         (unsigned long long)__atomic_load_n(&fCost.copyNs, __ATOMIC_RELAXED) / 1000,
         (unsigned long long)__atomic_load_n(&fCost.decodeNs, __ATOMIC_RELAXED) / 1000);
  append(out, size, used, " wait_sleeps=%u wait_late=%u wait_polls=%llu", __atomic_load_n(&fCost.sleeps, __ATOMIC_RELAXED),
         __atomic_load_n(&fCost.late, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&fCost.polls, __ATOMIC_RELAXED));
  append(out, size, used, " penframes=%u penrel=%u penbad=%u pengap=%u penlost=%u", fPen.frames, fPen.releases, fStylus.bad,
         fPen.range.longestGapMs, fPen.range.lost);
  append(out, size, used, " touch_mode=%u mode_switches=%u mt_published=%u mt_reports=%u mt_errors=%u",
         touchMode(), __atomic_load_n(&fTouchModeSwitches, __ATOMIC_RELAXED), fMt ? 1u : 0u,
         __atomic_load_n(&fMtSent, __ATOMIC_RELAXED), __atomic_load_n(&fMtErrors, __ATOMIC_RELAXED));
}

// What a problem with the glass is told by: which panel, what a finger is now and who made it so, and what of the controller's frames and of
// the contacts was not as it should be. No position.
void PianoTouch::touchState(char *out, size_t size) const
{
  size_t used = 0;
  out[0] = 0;
  const uint64_t at = __atomic_load_n(&fTouchModeMs, __ATOMIC_RELAXED);
  append(out, size, used, "panel=%s mode=%s by=\"%s\" mode_s=%llu switches=%u locked=%u", fPanel == kPanelBoe ? "BOE" : fPanel == kPanelCsot ? "CSOT" : "unknown",
         touchMode() == kTouchModeTrackpad ? "trackpad" : "touch", __atomic_load_n(&fTouchModeBy, __ATOMIC_RELAXED),
         (unsigned long long)((nowMs() - (at ? at : fStartMs)) / 1000), __atomic_load_n(&fTouchModeSwitches, __ATOMIC_RELAXED),
         fGlassLocked);
  append(out, size, used, " contacts=%u palms=%u no_slot=%u most_fingers=%u cancels=%u longest_step_px=%u", fTracker.downs, fTracker.palms,
         fTracker.noSlot, fNative.maxFingers, fNative.cancels, __atomic_load_n(&fLongestLeap, __ATOMIC_RELAXED));
  append(out, size, used, " frames=%u bad=%u inconsistent=%u watchdog=%u read_errors=%u gaps=%u stale=%u", fGood, fBad, fInconsistent, fWdt,
         fReadErrors, fGaps, fStale);
  // On the glass now (contacts= counts all there were): contacts, the palms among them, and whether a palm keeps every touch away.
  append(out, size, used, " live=%u/%u blocked=%u", trackerActive(fTracker, false), trackerActive(fTracker, false) - trackerActive(fTracker, true),
         fNative.blocked);
  // Does the glass rest at its reference (TouchMatrix.h)? How far it is off now and how often it was taken anew, with the contacts'
  // strength and how many of their frames had a raised patch beside them.
  const Matrix &m = *fMatrix;
  append(out, size, used, " off=%d/%d renewed=%u renewed_for=%d renewed_frames_ago=%u signal=%u/%u/%u raised=%u", m.maxDelta, m.low, m.renewed,
         m.renewedFor, m.renewed ? m.decoded - m.renewedFrame : 0, m.signal[0], m.signal[1], m.signal[2], m.raised);
  append(out, size, used, " raw_high=%d freq=%u/%u", m.high, m.frequency, m.refFrequency);
}

// What a problem with a pen is told by: which one, what it sent over Bluetooth, and what of it the panel saw. No address and no name.
void PianoTouch::penStatus(char *out, size_t size)
{
  size_t used = 0;
  out[0] = 0;
  if (!fPenLock) return;
  const uint8_t model = __atomic_load_n(&fPenModel, __ATOMIC_ACQUIRE);
  IOLockLock(fPenLock);
  const stylus::PenCounts c = fPenForce.counts;
  const char *name = fPenForce.kind->name;
  IOLockUnlock(fPenLock);
  append(out, size, used, "connected=%u model=%u scan=%u allowed=%u service=%u", model != 0, model, fPenScan.applied, fPenAllowed, fPenService != nullptr);
  append(out, size, used, " scan_failed=%u", fPenScan.failed);
  append(out, size, used, " r0=%u r1=%u r2=%u r3=%u r4=%u r5=%u r6=%u r7=%u rother=%u", c.byId[0], c.byId[1], c.byId[2], c.byId[3], c.byId[4],
         c.byId[5], c.byId[6], c.byId[7], c.other);
  append(out, size, used, " force_refused=%u force_hardest=%d force_gap_ms=%u", c.refused, c.hardest, c.longestGapMs);
  append(out, size, used, " penframes=%u penrel=%u penbad=%u pengap=%u penlost=%u", fPen.frames, fPen.releases, fStylus.bad,
         fPen.range.longestGapMs, fPen.range.lost);
  append(out, size, used, " kind=\"%s\"", model ? name : "none");
  append(out, size, used, " force_hz=%u force_hz_low=%u force_steps=%u/%u/%u/%u/%u/%u", c.hz, c.lowestHz, c.steps[0], c.steps[1], c.steps[2],
         c.steps[3], c.steps[4], c.steps[5]);
  const stylus::PenLifts &l = fPen.lifts;
  append(out, size, used, " lifts=%u lift_pressed=%u lift_age_ms=%u lift_late_ms=%u marks=%u/%u/%u/%u", l.count, l.pressed, l.ageMs, l.lateMs,
         fPen.marks[1][1], fPen.marks[1][0], fPen.marks[0][1], fPen.marks[0][0]);
}

// Frames lost (a read error, the watchdog, a stalled contact), the display off (a closed cover too), a system sleep: every contact ends,
// every live touch is cancelled (tip + Untouch, then released: IOHIDEventDriver's cancel).
void PianoTouch::lost(uint64_t now)
{
  fRearm.quiesce();
  cancelTouches(now);
}

void PianoTouch::cancelTouches(uint64_t now)
{
  trackerCancel(fTracker);
  contacts(now);
  if (fScreenLock) {
    IOLockLock(fScreenLock);
    fScreenInputBusy = false;
    fSwitchWaitClear = fGlassTouched = false;
    fFourTap.reset();
    NativeOut no;
    nativeCancel(fNative, no);
    if (fScreen) deliverNative(no);
    nativeCheck("cancel");
    fTrackpad.cancel(fMtBuffers->out);
    if (fMt) deliverTrackpad(fMtBuffers->out, now);
    IOLockUnlock(fScreenLock);
  }
}

// ------------------------------------------------------------------------------------------------------------- the pen's frames
// The numbers of the fitted panel, between two frames and with nothing on the glass, so that no contact jumps; the frame thread. A second
// delivery is the same. Which way the axes go was decided at the start and stays.
void PianoTouch::takeNumbers(MatrixConfig &mc)
{
  if (!__atomic_load_n(&fNumbersNext, __ATOMIC_ACQUIRE) || liveContact() || fPen.near()) return;
  IOLockLock(fNumbersLock);
  PanelNumbers *n = fNumbersNext;
  __atomic_store_n(&fNumbersNext, nullptr, __ATOMIC_RELEASE);
  IOLockUnlock(fNumbersLock);
  const bool boe = n->fingers.projectVendorId == kVendorBoe;
  if (boe != (fPanel == kPanelBoe)) {
    note("calibration: numbers NOT taken: they are of the %s panel, this one is %s", boe ? "BOE" : "CSOT", boe ? "CSOT" : "BOE");
    IOFreeData(n, sizeof(PanelNumbers));
    return;
  }
  note("calibration: this tablet's own numbers taken (%s panel): fingers%s", boe ? "BOE" : "CSOT",
       n->hasPro ? " and the Pro pen" : n->hasPen ? " and pen" : ", none for the pen");
  PanelNumbers *before = fNumbers;
  if (before) n->keep(*before);
  fNumbers = n;
  mc.cal = &n->fingers;
  matrixCalibrate(*fMatrix, mc.cal);
  penCalibrate();
  if (before) IOFreeData(before, sizeof(PanelNumbers));
  if (!fPenService) publishPen();
}

// With the pen's numbers, from the start on or once they came (takeNumbers). Without them there is no pen: it connects, and never writes.
void PianoTouch::publishPen()
{
  if (!fPenLock) return;
  if (!kUnitPenCalibrationPresent && !(fNumbers && fNumbers->forPen(0))) {
    note("pen: no numbers of this panel for it: no pen until they come");
    return;
  }
  PianoPenService *s = OSTypeAlloc(PianoPenService);
  if (!s || !s->init() || !s->attach(this)) {
    OSSafeReleaseNULL(s);
  } else if (!s->start(this)) {
    s->detach(this);
    OSSafeReleaseNULL(s);
  }
  if (!s) {
    note("pen: FAILED: its event service");
    return;
  }
  fPenService = s;
  setProperty(kPenScanProperty, false);
  setProperty(kPenInUseProperty, false);
}

// The Bluetooth side: a pen connected or went, one of its reports.
void PianoTouch::penLink(bool connected, unsigned kind)
{
  IOLockLock(fPenLock);
  fPenLinks[kind] += connected ? 1 : -1;
  unsigned now = connected ? kind : fPenModel - 1u;   // of two pens the last that came
  for (unsigned other = 0; other < kPenKinds && !fPenLinks[now]; ++other)
    if (fPenLinks[other]) now = other;
  if (fPenLinks[now]) fPenForce.kind = penKindAt(now);
  __atomic_store_n(&fPenModel, fPenLinks[now] ? penKindAt(now)->model : uint8_t{0}, __ATOMIC_RELEASE);
  IOLockUnlock(fPenLock);
  note("pen: %s %s over Bluetooth", penKindAt(kind)->name, connected ? "connected" : "gone");
  wakeWorker();
}

void PianoTouch::penReport(const uint8_t *data, size_t bytes)
{
  IOLockLock(fPenLock);
  fPenForce.report(data, bytes, nowMs());
  IOLockUnlock(fPenLock);
}

// The solver with the numbers for the pen that is there; those built in stay without others.
void PianoTouch::penCalibrate()
{
  const stylus::PenCalibration *c = fNumbers ? fNumbers->forPen(__atomic_load_n(&fPenModel, __ATOMIC_ACQUIRE)) : nullptr;
  if (c) fPen.recalibrate(*c);
}

// The frame thread, the controller reachable: the scan follows the pen's connection and the user's agent. The same change is what the
// panel's refresh rate and the agent hear (PianoPenInUse): the scan is what needs the panel's full rate, before the pen is near.
void PianoTouch::penStep()
{
  if (!fPenService || !fPower.reporting()) return;
  const uint8_t want = __atomic_load_n(&fPenAllowed, __ATOMIC_ACQUIRE) ? __atomic_load_n(&fPenModel, __ATOMIC_ACQUIRE) : uint8_t{0};
  if (fPenScan.due(want)) {
    const int rc = setPenScan(fChip, want);
    fPenScan.done(want, rc == kOk);
    if (want) penCalibrate();
    penRestart();
    if (!fPenScan.applied) penGone();
    note("pen: scan %s (model %u) %s", want ? "on" : "off", want, rc ? "NOT taken: no pen until it connects again" : "taken");
  }
  if (fPenPublished == (fPenScan.applied != 0)) return;
  fPenPublished = fPenScan.applied != 0;
  setProperty(kPenScanProperty, fPenPublished);
  setProperty(kPenInUseProperty, fPenPublished);
  messageClients(kIOMessageServicePropertyChange, const_cast<char *>(kPenInUseProperty));
}

void PianoTouch::penFrame(const uint8_t *packet, uint64_t now)
{
  if (!fPenService || !fPenScan.applied || !touchAccepting()) return;
  IOLockLock(fPenLock);
  const stylus::PenForce::Entry force = fPenForce.newest;
  const uint8_t buttons = fPenForce.buttons;
  IOLockUnlock(fPenLock);
  const bool was = fPen.near();
  fPen.frame(packet, fStylus.info, force, buttons, now, fPenPanel,
             __atomic_load_n(&fRotation.requested, __ATOMIC_RELAXED), fPenService->doubleClickMs(),
             [this](const stylus::PenEvent &e) { fPenService->post(e); });
  penHere(now, was);
}

// The pen is near, its hand rests on the glass or is about to: touches end as cancelled, and contacts count again once it has left.
void PianoTouch::penHere(uint64_t now, bool was)
{
  if (!fPen.near()) return;
  if (!was) cancelTouches(now);
  fPenHand.quiesce();
  gPerfInput.notify(pianoperf::kTouch);
  piano_dpu_display_input();
  gGpuBoost.note();
}

// Each pass of the frame thread, after its read: a pen whose frames stopped is gone, and a controller gone quiet has nothing on the
// glass: the hand left with the pen.
void PianoTouch::penPass(uint64_t now)
{
  if (fPen.expire(now, [this](const stylus::PenEvent &e) { fPenService->post(e); }))
    note("pen: no frame for %u ms: gone (%u times)", stylus::kPenGoneMs, fPen.range.lost);
  if (fQuiet.quiet && !fPen.near()) fPenHand.waiting = false;
}

void PianoTouch::penGone()
{
  if (!fPenService) return;
  fPen.leave([this](const stylus::PenEvent &e) { fPenService->post(e); });
  penRestart();
}

// The frames before and after are not of one stream: the solver's filters start anew, and no force of before presses the pen down.
void PianoTouch::penRestart()
{
  fPen.restart();
  IOLockLock(fPenLock);
  fPenForce.reset();
  IOLockUnlock(fPenLock);
}

// Touch goes to macOS only while the system is on, the display on (fPower) and the panel not parked; a frame arriving otherwise opens
// nothing (TouchNative.h nativeFrame).
bool PianoTouch::touchAccepting() const
{
  return fPower.reporting() && !inputQuiescing();
}

// The counters' invariant after every frame and every cancel (the caller owns fScreenLock): each touch that went down has ended once
// (a lift or a cancel) or is down now. A violation is a driver bug: logged (the first five) and counted in the status (unbalanced=).
void PianoTouch::nativeCheck(const char *where)
{
  if (nativeBalanced(fNative)) return;
  if (++fNativeUnbalanced <= 5)
    note("native: INVARIANT broken after a %s: downs %u != ups %u + cancels %u + down now %u", where, fNative.downs, fNative.ups,
         fNative.cancels, nativeOpen(fNative));
}

// An injected script played out: every contact it left lifts, every live touch is sent lifting once (TouchNative.h nativeSourceEnd); if
// touch is no longer accepted, lost() cancels instead.
void PianoTouch::endInjected(uint64_t now)
{
  if (!trackerLive(fTracker) && nativeIdle(fNative) && fTrackpad.idle()) return;
  if (!fScreenLock || !touchAccepting()) {
    lost(now);
    return;
  }
  IOLockLock(fScreenLock);
  if (__atomic_load_n(&fTouchMode, __ATOMIC_ACQUIRE) == kTouchModeTrackpad) {
    trackerLift(fTracker);
    fTrackpad.frame(fTracker, fRotation.shown, now, true, fMtBuffers->out);
    if (fMt) deliverTrackpad(fMtBuffers->out, now);
  } else {
    NativeOut no;
    nativeSourceEnd(fNative, fTracker, fRotation.shown, no);
    if (fScreen) deliverNative(no);
    nativeCheck("script end");
  }
  fScreenInputBusy = fGlassTouched = false;
  IOLockUnlock(fScreenLock);
  contacts(now);
}

bool PianoTouch::inputQuiescing() const
{
  return stopping() || __atomic_load_n(&fSystemOff, __ATOMIC_ACQUIRE) || fPanelPark.state() != PanelPark::released ||
         __atomic_load_n(&fBlankPending, __ATOMIC_ACQUIRE) || fHallFollow.dark() || displayState() == pianodisplay::kOff;
}

// The CPU latency hold of a read burst (TouchPace.h BurstHold): taken when the panel turns busy, released 1.5 s after it was last
// busy, or at once (end) when the frame loop stops.
void PianoTouch::burst(uint64_t now, bool busy, bool end)
{
#if PIANO_TOUCH_LATENCY_HOLD
  if (!gArgs.cpuHoldUs) return;
  const int s = end ? (fBurst.held ? -1 : 0) : fBurst.step(now, busy);
  if (end) fBurst.held = false;
  if (s > 0 && fCpuHold < 0) {
    fCpuHold = piano_cpuidle_latency_hold(gArgs.cpuHoldUs);
    if (fCpuHold < 0 && ++fCpuHoldFailures <= 3) note("latency: no free hold slot (piano_cpuidle_latency_hold -1): this burst without");
  } else if (s < 0 && fCpuHold >= 0) {
    piano_cpuidle_latency_release(fCpuHold);
    fCpuHold = -1;
  }
#else
  (void)now;
  (void)busy;
  (void)end;
#endif
}

// ------------------------------------------------------------------------------------------------------------- power
// The power contract (docs/power.md §4, TouchPower.h): off before a system sleep (and a restart or shutdown), on after it. Here only
// recorded and the frame thread kicked: it ends the contacts, releases the latency hold, masks its interrupt and parks. Off waits
// for that, at most 600 ms (an idle wait is woken at once, a frame read takes ~5 ms), and acknowledges in any case (the kernel's
// freeze stops the thread wherever it is). On returns at once: the thread restarts asynchronously (Ubuntu: a faster wake).
IOReturn PianoTouch::setPowerState(unsigned long state, IOService *)
{
  const bool off = state == pianopower::kOff;
  __atomic_store_n(&fSystemOff, off, __ATOMIC_RELEASE);
  displayKick(off);
  if (!off || !__atomic_load_n(&fServing, __ATOMIC_ACQUIRE)) return pianopower::kAckNow;
  unsigned waited = 0;
  while (!__atomic_load_n(&fParked, __ATOMIC_ACQUIRE) && waited < 600) {
    IOSleep(1);
    ++waited;
  }
  note("power: system off %s after %u ms", __atomic_load_n(&fParked, __ATOMIC_ACQUIRE) ? "taken, frames stopped" :
       "NOT taken yet (the frame thread parks at its next pass)", waited);
  return pianopower::kAckNow;
}

void PianoTouch::wakeWorker()
{
  fWake.kick();
  if (__atomic_load_n(&fServing, __ATOMIC_ACQUIRE)) fPin.wakeWaiter();
}

// The frame thread while the system is off: until setPowerState(on) (the kernel freezes it in between).
void PianoTouch::park()
{
  se2Power(false);
  __atomic_store_n(&fParked, true, __ATOMIC_RELEASE);
  for (;;) {
    const uint32_t seen = fWake.now();
    if (stopping() || !__atomic_load_n(&fSystemOff, __ATOMIC_ACQUIRE)) break;
    waitParked(seen);
  }
  __atomic_store_n(&fParked, false, __ATOMIC_RELEASE);
  se2Power(true);
}

// ------------------------------------------------------------------------------------------------------------- step 7
FrameResult PianoTouch::frame(uint32_t readUs)
{
  const uint32_t len = frameBytes(fChip);
  const uint8_t *packet = fFrame + kTransportBytes;
  const FrameKind kind = frameKind(fFrame, len);
  if (kind == FrameKind::handshake) {
    ++fHand;
    return FrameResult::handshake;
  }
  if (kind == FrameKind::watchdog) {
    ++fWdt;
    fWdtState = fFrame[1];
    if (fMachine.recovery.watchdog + 1 == kWatchdogRun)
      note("frames: %u watchdog frames in a row (state %#04x)", kWatchdogRun, fWdtState);
    return FrameResult::watchdog;
  }
  if (kind == FrameKind::truncated) return FrameResult::invalid;
  ++fData;
  const int sum = packetChecksum(packet, fChip.payload);
  PacketFields f;
  if (!packetFields(packet, fChip.payload, f)) return FrameResult::invalid;
  if (sum > 0) {
    ++fGood;
    unsigned k = 0;
    while (k < 8 && fTypeCount[k] && fTypes[k] != f.type) ++k;
    if (k < 8) {
      fTypes[k] = f.type;
      ++fTypeCount[k];
    }
  } else if (sum == 0) {
    ++fBad;
  } else {
    ++fInconsistent;
  }
  if (fShown < 3 || (gArgs.trace && fShown < 40) || (sum <= 0 && fBad + fInconsistent <= 5)) {
    ++fShown;
    char t[64], p[64];
    note("frame %u (%u bytes, read %u us): transport %s; packet %s: marker %#04x counter %u frame %u scan %u type %u rows %u cols %u "
         "words %u checksum %s",
         fReads, len, readUs, hex(fFrame + 1, 8, t, sizeof t), hex(packet, 8, p, sizeof p), f.marker, f.counter, f.frameNo, f.scanMode,
         f.type, f.rows, f.cols, le32(packet + 8), sum > 0 ? "ok" : sum == 0 ? "BAD" : "INCONSISTENT");
  }
  if (sum <= 0) return FrameResult::invalid;
  if (fSequence.duplicate(f.counter)) {
    ++fStale;
    return FrameResult::duplicate;
  }
  FrameSequence candidate = fSequence;
  uint32_t gaps = 0;
  if (!candidate.accept(f.counter, gaps)) {
    ++fStale;
    return FrameResult::invalid;
  }
  const Feed feed = fStylus.feed(*fMatrix, packet, fChip.payload);
  if (feed == Feed::skipped || feed == Feed::badChecksum) return FrameResult::invalid;
  fSequence = candidate;
  fGaps += gaps;
  if (feed == Feed::otherType && fStylus.info.valid()) penFrame(packet, fLastReadMs);
  if (feed != Feed::decoded) return FrameResult::usable;
  if (fMatrix->frames == 1)
    note("matrix: reference of %u frames of type %d (%u x %u) after %u good frames; decoding", fMatrix->refCount, fMatrix->refType,
         fMatrix->rows, fMatrix->cols, fGood);
  if (!fPower.reporting() || inputQuiescing()) return FrameResult::usable;
  if (fPen.near()) fPenHand.quiesce();
  bool resampleRearm = false;
  const bool rearmed = fRearm.report(fMatrix->pointCount, &resampleRearm);
  if (resampleRearm && fMatrix->haveReference) {
    matrixClearReference(*fMatrix);
    fQuiet.started(fLastReadMs);
  }
  if (!rearmed || !fPenHand.report(fMatrix->pointCount)) return FrameResult::usable;
  const uint64_t now = fLastReadMs;
  fStall.decoded(now, fMatrix->pointCount);
  trackerUpdate(fTracker, fMatrix->points, fMatrix->pointCount, now);
  if (fTrace) traceFrame(*fTrace, fTracker, fMatrix, now);
  contacts(now);
  touches(now);
  return FrameResult::usable;
}

void PianoTouch::stats(uint64_t now)
{
  const uint64_t span = now - fLastStatsMs ? now - fLastStatsMs : 1;
  char types[96];
  size_t used = 0;
  types[0] = 0;
  for (unsigned k = 0; k < 8 && fTypeCount[k]; ++k) append(types, sizeof types, used, "%s%u:%u", used ? " " : "", fTypes[k], fTypeCount[k]);
  note("frames at %llu s: %llu reads/s, %llu edges/s; edges %u, reads %u (data %u: checksum ok %u, bad %u, inconsistent %u; handshake %u, "
       "watchdog %u), read errors %u, counter gaps %u, stale %u; types {%s}; read %llu us avg, %u max; matrix %s, decoded %u, peak %d; contacts %u",
       (unsigned long long)((now - fStartMs) / 1000), (unsigned long long)(fReadsSinceStats * 1000ull / span),
       (unsigned long long)(fEdgesSinceStats * 1000ull / span), fEdges, fReads, fData, fGood, fBad, fInconsistent, fHand, fWdt,
       fReadErrors, fGaps, fStale, types, (unsigned long long)(fReads ? fReadUsSum / fReads : 0), fReadUsMax,
       fMatrix->haveReference ? "referenced" : fMatrix->refType >= 0 ? "learning the reference" : "learning the type", fMatrix->frames,
       fMatrix->maxDelta, fTracker.downs);

  fLastStatsMs = now;
  fReadsSinceStats = fEdgesSinceStats = 0;
  if (fLastStylusPackets != fStylus.packets) {
    fLastStylusPackets = fStylus.packets;
    note("pen: type-29 packets %u, valid %u, bad %u; %u with a pen, left %u times, its frames stopped %u times, longest gap %u ms",
         fStylus.packets, fStylus.valid, fStylus.bad, fPen.frames, fPen.releases, fPen.range.lost, fPen.range.longestGapMs);
  }
  // The touches, when there were new ones.
  const NativeRouter &r = fNative;
  const uint32_t made = r.downs + r.cancels + fTracker.palms;
  if (made != fLastNativeStats) {
    fLastNativeStats = made;
    note("touches at %llu s: %u down, %u up, %u cancels, %u palms, %u over the %u slots, %u fingers at most; contacts %u (%u palms, "
         "%u palm points, %u without a slot), %u merged peaks; %u reports sent, %u failed; CPU latency holds %u",
         (unsigned long long)((now - fStartMs) / 1000), r.downs, r.ups, r.cancels, r.palms, r.full, kScreenSlots, r.maxFingers,
         fTracker.downs, fTracker.palms, fTracker.palmPoints, fTracker.noSlot, fMatrix->merged, fNativeSent, fNativeErrors, fBurst.takes);
  }
  setProperty("piano-touch-frames", uint64_t(fGood), 32);
}

// ------------------------------------------------------------------------------------------ the test-only injection and the status
// A script from root (machdep.piano_touch_inject): parsed here, played by the frame thread at its next pass.
int PianoTouch::injectWrite(const char *text, unsigned len)
{
  if (!fInjectLock || !fInjectNext) return ENOTSUP;
  InjectScript *script = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
  if (!script) return ENOMEM;
  const unsigned err = injectParse(text, len, *script);
  const unsigned segments = script->count, ms = script->totalMs;
  if (!err) {
    IOLockLock(fInjectLock);
    *fInjectNext = *script;
    __atomic_store_n(&fInjectPending, true, __ATOMIC_RELEASE);
    IOLockUnlock(fInjectLock);
  }
  IOFreeData(script, sizeof(InjectScript));
  if (err) {
    snprintf(fInjectStatus, sizeof fInjectStatus, "parse error at character %u", err);
    note("inject: script refused: %s", fInjectStatus);
    return EINVAL;
  }
  note("inject: script of %u segments, %u ms queued", segments, ms);
  wakeWorker();
  return 0;
}

// The script's frames, one every piano-touch-inject-ms, as decoded panel frames: the tracker and the native touch screen.
void PianoTouch::playInject(const MatrixConfig &mc)
{
  IOLockLock(fInjectLock);
  *fInjectPlay = *fInjectNext;
  __atomic_store_n(&fInjectPending, false, __ATOMIC_RELEASE);
  IOLockUnlock(fInjectLock);
  const InjectScript &sc = *fInjectPlay;
  const char *why = fMachine.phase != WakePhase::Active || !touchAccepting() || fRearm.waiting ? "touch is muted, cover is closed, or waiting for clear glass"
                    : trackerLive(fTracker) ? "a finger is on the panel"
                    : (!nativeIdle(fNative) || !fTrackpad.idle()) ? "a touch is going on" : nullptr;
  if (why) {
    ++fInjectRefused;
    snprintf(fInjectStatus, sizeof fInjectStatus, "refused %u: %s", fInjectRefused, why);
    note("inject: %s", fInjectStatus);
    return;
  }
  const uint32_t downs = fNative.downs, ups = fNative.ups, cancels = fNative.cancels, palms = fTracker.palms;
  const uint32_t nativeBefore = fNativeSent;
  note("inject: playing %u segments, %u ms, a frame every %u ms (rotation %u)", sc.count, sc.totalMs, gArgs.injectMs, fRotation.shown);
  MatrixPoint pts[kInjectMaxContacts];
  InjectPen pen;
  InjectMove move;
  const auto post = [this](const stylus::PenEvent &e) { fPenService->post(e); };
  const uint64_t t0 = nowMs();
  uint32_t frames = 0;
  auto interrupt = [&](uint64_t now) {
    if (touchAccepting()) return false;
    lost(now);
    penGone();
    ++fInjectRefused;
    snprintf(fInjectStatus, sizeof fInjectStatus, "interrupted by touch power transition");
    return true;
  };
  for (uint32_t t = 0;; t += gArgs.injectMs) {
    if (t > sc.totalMs) t = sc.totalMs;
    unsigned n = injectAt(sc, t, mc.threshold, pts, pen);
    const uint64_t now = nowMs();
    if (interrupt(now)) return;
    move.frame(pts, n, pen.there ? &pen : nullptr, mach_absolute_time);
    if (pen.there && fPenService) {
      const bool was = fPen.near();
      fPen.place({{100 * pen.x + 50, 100 * pen.y + 50}, {uint8_t(pen.force ? stylus::kTip : 0), pen.force, 0, 0}}, now,
                 __atomic_load_n(&fRotation.requested, __ATOMIC_RELAXED), fPenService->doubleClickMs(), post);
      penHere(now, was);
    }
    fPen.expire(now, post);
    if (fPen.near()) fPenHand.quiesce();
    if (!fPenHand.report(n)) n = 0;
    trackerUpdate(fTracker, pts, n, now);
    if (fTrace) traceFrame(*fTrace, fTracker, nullptr, now);
    contacts(now);
    touches(now);
    fStall.decoded(now, n);
    fLastReadMs = now;
    ++frames;
    if (t >= sc.totalMs) break;
    const uint64_t due = t0 + t + gArgs.injectMs, cur = nowMs();
    if (due > cur) IOSleep(uint32_t(due - cur));
  }
  // every contact up: empty frames until the tracker and the touch screen have let go (at most 10)
  for (unsigned k = 0; k < 10 && (trackerLive(fTracker) || !nativeIdle(fNative) || !fTrackpad.idle()); ++k) {
    IOSleep(gArgs.injectMs);
    const uint64_t now = nowMs();
    if (interrupt(now)) return;
    trackerUpdate(fTracker, nullptr, 0, now);
    contacts(now);
    touches(now);
    fStall.decoded(now, 0);
    fLastReadMs = now;
    ++frames;
  }
  endInjected(nowMs());   // the source ends: nothing it opened stays down (W-181)
  ++fInjectPlayed;
  snprintf(fInjectStatus, sizeof fInjectStatus, "played %u: %u frames in %llu ms; touches down %u, up %u, cancels %u, palms %u, "
           "native reports %u, move_abs=%llu", fInjectPlayed, frames, (unsigned long long)(nowMs() - t0), fNative.downs - downs, fNative.ups - ups,
           fNative.cancels - cancels, fTracker.palms - palms, fNativeSent - nativeBefore, (unsigned long long)move.at);
  note("inject: %s", fInjectStatus);
}

namespace {
PianoTouch *gTouch = nullptr;
pianoperf::InputNotifier gInjectReport;   // the sysctl's own: gPerfInput belongs to the frame thread
struct sysctl_oid gOidTouchInject, gOidTouchNative, gOidTouchPen, gOidTouchMode, gOidTouchState, gOidTouchTrace;

// machdep.piano_touch_mode: 0 = Direct Touch (boot default), 1 = Virtual Trackpad (readable/writable by userland / PianoMonitor).
int sysctlTouchMode(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  int v = int(t->touchMode());
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v < 0 || uint32_t(v) > kTouchModeTrackpad) return EINVAL;
  return t->setTouchMode(uint32_t(v), "sysctl");
}

// Reads the status (the touch screen's, the last script's at its end); a write (root: no CTLFLAG_ANYBODY) is a script.
int sysctlTouchInject(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  char line[1792];
  t->nativeStatus(line, sizeof line);
  int e = SYSCTL_OUT(req, line, strlen(line) + 1);
  if (e || !req->newptr) return e;
  const size_t len = req->newlen;
  if (!len || len >= kInjectMaxText) return EINVAL;
  char *text = static_cast<char *>(IOMallocZeroData(kInjectMaxText));
  if (!text) return ENOMEM;
  e = SYSCTL_IN(req, text, len);
  if (!e && !strcmp(text, "report")) gInjectReport.notify(pianoperf::kTouch);   // what a HID report does to the clocks, and no touch
  else if (!e) e = t->injectWrite(text, unsigned(len));
  IOFreeData(text, kInjectMaxText);
  return e;
}

int sysctlTouchState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  char line[768];
  t->touchState(line, sizeof line);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

int sysctlTouchPen(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  char line[768];
  t->penStatus(line, sizeof line);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

// The first finger's last frames (TouchTrace.h), for root alone.
int sysctlTouchTrace(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  constexpr size_t kBytes = 24 * 1024;
  char *text = static_cast<char *>(IOMallocZeroData(kBytes));
  if (!text) return ENOMEM;
  const size_t used = t->traceText(text, kBytes);
  const int e = SYSCTL_OUT(req, text, used + 1);
  IOFreeData(text, kBytes);
  return e;
}

// Reads the native touch screen's status; a write (root) is a word: axes=panel, axes=desktop, uuid=U.
int sysctlTouchNative(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoTouch *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
  if (!t) return ENOENT;
  char line[1792];
  t->nativeStatus(line, sizeof line);
  int e = SYSCTL_OUT(req, line, strlen(line) + 1);
  if (e || !req->newptr) return e;
  const size_t len = req->newlen;
  if (!len || len >= 64) return EINVAL;
  char text[64] = {};
  e = SYSCTL_IN(req, text, len);
  if (!e) e = t->nativeWrite(text, unsigned(len));
  return e;
}

void registerOid(struct sysctl_oid &oid, const char *name, int kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                 const char *descr)
{
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = kind;
  oid.oid_arg1 = nullptr;
  oid.oid_arg2 = 0;
  oid.oid_name = name;
  oid.oid_handler = handler;
  oid.oid_fmt = "A";
  oid.oid_descr = descr;
  oid.oid_version = SYSCTL_OID_VERSION;
  oid.oid_refcnt = 0;
  sysctl_register_oid(&oid);
}

void registerTouchSysctls(PianoTouch *t)
{
  if (gArgs.level < 2) return;
  __atomic_store_n(&gTouch, t, __ATOMIC_RELEASE);
  registerOid(gOidTouchNative, "piano_touch_native", int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchNative,
              "PianoTouch's native touch screen: its driver, slots and reports; root writes axes=panel|desktop, uuid=U");
  bzero(&gOidTouchMode, sizeof gOidTouchMode);
  gOidTouchMode.oid_parent = &sysctl__machdep_children;
  gOidTouchMode.oid_number = OID_AUTO;
  gOidTouchMode.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidTouchMode.oid_name = "piano_touch_mode";
  gOidTouchMode.oid_handler = sysctlTouchMode;
  gOidTouchMode.oid_fmt = "I";
  gOidTouchMode.oid_descr = "PianoTouch input mode: 0 = Direct Touch (default), 1 = Virtual Multitouch Trackpad";
  gOidTouchMode.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidTouchMode);
  registerOid(gOidTouchState, "piano_touch_state", int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchState,
              "the glass: its panel, touch screen or trackpad and since when, contacts and frames that were not as they should be");
  registerOid(gOidTouchPen, "piano_touch_pen", int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchPen,
              "the pen: its kind, its Bluetooth reports by ID, its frames");
  registerOid(gOidTouchInject, "piano_touch_inject", int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchInject,
              "for tests: root writes a script of touch frames (TouchInject.h) or the word report; reads the status");
  registerOid(gOidTouchTrace, "piano_touch_trace", int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchTrace,
              "for tests, root alone: the first finger's last frames (TouchTrace.h)");
  note("sysctl: machdep.piano_touch_mode (0=direct, 1=trackpad), machdep.piano_touch_native (root: axes=panel|desktop, uuid=U), "
       "machdep.piano_touch_state, machdep.piano_touch_pen, machdep.piano_touch_inject (root: a script, a frame every %u ms)", gArgs.injectMs);
}
}  // namespace

#include "TouchRelease.inc"
