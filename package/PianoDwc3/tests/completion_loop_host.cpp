// SPDX-License-Identifier: GPL-2.0-or-later
// The debug shell on the USB thread's own code: test_completion_loop.py takes the shared SPI 133 line (UsbCompletionIrq.h), the
// interrupt handler and the event service and wait of PianoDwc3.cpp's thread loop as they are, and this file gives them a virtual
// clock, a GIC distributor and the DWC3 model. The Mac enumerates the device, opens the port and types commands after pauses.
#include "Dwc3FakeHal.h"
#include "LogCursor.h"
#include "UsbIdle.h"
#include <algorithm>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace pianousb;
using pianousb::test::FakeHal;
using pianousb::test::setupBytes;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------ the kernel and the distributor
static uint64_t gMs;                       // the virtual clock
static bool gGicDelivers = true;           // false: a dead route, the level never reaches the CPU
static bool gAttaches = true;              // false: ArmCpu refuses the line
static bool gGicEnabled;                   // SPI 133's enable bit
static void (*gSpiHandler)(void *);
static void *gSpiContext;
static std::vector<std::string> gLog;

using IOReturn = int;
using boolean_t = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = 1, kIOReturnExclusiveAccess = 2;
constexpr uint64_t NSEC_PER_MSEC = 1000000;
struct IOSimpleLock { bool held; } gRouteLock;
static IOSimpleLock *IOSimpleLockAlloc() { return &gRouteLock; }
static boolean_t IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { CHECK(!l->held); l->held = true; return 1; }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, boolean_t) { CHECK(l->held); l->held = false; }
static bool *gSleepLock;
static void IOLockLock(bool *) {}
static void IOLockUnlock(bool *) {}
static void IOSleep(unsigned ms) { gMs += ms; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static uint64_t mach_absolute_time() { return gMs * NSEC_PER_MSEC; }
static uint64_t nowNs() { return gMs * NSEC_PER_MSEC; }
[[maybe_unused]] static void IOLog(const char *format, ...)
{
  CHECK(!gRouteLock.held);                 // no kernel log under a spin lock with interrupts off
  char line[512];
  va_list ap;
  va_start(ap, format);
  std::vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  gLog.push_back(line);
}
static IOReturn armcpu_spi_mask(uint32_t intid, bool masked)
{
  CHECK(intid == 165);
  gGicEnabled = !masked;
  return kIOReturnSuccess;
}
static IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *)
{
  CHECK(intid == 165 && !edge && !gSpiHandler);
  if (!gAttaches) return kIOReturnNoMemory;
  gSpiHandler = handler;
  gSpiContext = context;
  gGicEnabled = true;
  *readback = 0xa003;
  return kIOReturnSuccess;
}

struct Hal : FakeHal {
  void note(const char *format, ...)
  {
    char line[1024];
    va_list ap;
    va_start(ap, format);
    std::vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    gLog.push_back(line);
  }
  uint64_t nowUs() { return gMs * 1000; }
} gHal;

static bool levelHigh() { return (gHal.rd(dwc3::GEVNTCOUNT) & 0xffff) && !(gHal.rd(dwc3::GEVNTSIZ) & dwc3::GEVNTSIZ_INTMASK); }

namespace pianoirq {
static uintptr_t mapDevice(uint64_t pa, uint32_t) { return uintptr_t(pa); }
static uint32_t rd32(uintptr_t a) { CHECK(a == kGicd + 0x214); return levelHigh() ? gicdBit(165) : 0; }
template <class T> static void bump(T &n) { ++n; }

static void interrupts()
{
  for (unsigned n = 0; gGicDelivers && gGicEnabled && levelHigh(); ++n) {
    CHECK(n < 10);                          // the handler has to deassert the level
    if (n >= 10) break;
    gSpiHandler(gSpiContext);
  }
}
static unsigned gLongWaits;                 // waits for the backstop or longer
static std::function<void()> gMac;          // what the Mac does in the next millisecond
struct Waiter {
  uint32_t gen = 0;
  uint32_t now() const { return gen; }
  void kick() { ++gen; }
  // The timeout ends as late as the kernel may let it: 1/8 of leeway from 20 ms (PianoIrq.h).
  bool wait(uint32_t seen, uint32_t ms, bool coalesce = true)
  {
    if (ms >= kBackstopMs) ++gLongWaits;
    for (uint64_t end = gMs + ms + (coalesce && ms >= 20 ? ms / 8 : 0);;) {
      interrupts();
      if (gen != seen) return true;
      if (gMs >= end) return false;
      ++gMs;
      gMac();
    }
  }
};
}  // namespace pianoirq

// ------------------------------------------------------------------------------------------------ the driver's code
namespace pianousb {
#include "line.inc"
}

namespace {
struct { uintptr_t va = 0; } gDwc;
enum : uint32_t { kAskNone, kAskOff };
uint32_t gSleepAsk = kAskNone, gColdAsk = 0;
uint64_t gColdAskAtMs = 0, gWedgeSimAtMs = 0;
struct { uint64_t dueMs() const { return 0; } } gWatch;
uint64_t gIrqTaken, gIrqStrays;
uint32_t gIrqLate;
pianoirq::Waiter gWake;
UsbCompletionLine gCompletionLine;
pianoirq::StormGuard gDeviceStorm;
Gadget<Hal> gGadget;

uint32_t rd32(uintptr_t a) { return gHal.rd(uint32_t(a)); }
void wr32(uintptr_t a, uint32_t v) { gHal.wr(uint32_t(a), v); }
void dsb() {}
bool glueClocked() { return true; }
bool controllerAwake() { return true; }
void followPort(bool) {}

#include "interrupt.inc"

std::function<void()> gShell;               // the monitor thread: runs once the USB thread has handed it a line
bool gFinished;

void usbThread()
{
  uint32_t taken = 0;
  bool timedOut = false;
  while (!gFinished) {
    const uint32_t seen = gWake.now();
    const bool clocked = glueClocked();
#include "service.inc"
    const bool logAgain = false;
    gGadget.pump();
    gGadget.tick(true, [] { return quiesceDeviceIrq(0); });
    CHECK(!gGadget.wedged());
    if (gGadget.wedged()) return;
    gShell();
    const uint64_t ns = nowNs();
#include "wait.inc"
    (void)byIrq;
  }
}
}  // namespace

// ------------------------------------------------------------------------------------------------ the Mac
struct Mac {
  static constexpr unsigned kPauseMs = 5000;
  unsigned commands;
  bool goesSilent;            // the interrupts stop once the port is open
  unsigned step = 0, asked = 0, answered = 0, worst = 0, enumerated = 0;
  uint64_t due = 50, sentAt = 0;
  bool open = false;
  unsigned in = physOf(bulkEp(0), true), out = physOf(bulkEp(0), false);

  // One control transfer without data, each stage as soon as the device is ready for it. True once it is over.
  bool control(const std::string &request)
  {
    if (step % 4 == 0) {
      if (!gHal.eps[0].active || gHal.trbType(0) != dwc3::TRBCTL_CONTROL_SETUP) return false;
      gHal.complete(0, request);
      gHal.epEvent(1, dwc3::EPT_XFER_NOT_READY, dwc3::EP0_NOTREADY_STATUS);
    } else if (step % 4 == 1) {
      if (!gHal.eps[1].active || gHal.trbType(1) != dwc3::TRBCTL_CONTROL_STATUS2) return false;
      gHal.complete(1);
    } else {
      step += 2;
      return true;
    }
    ++step;
    return false;
  }

  void millisecond()
  {
    if (!open && gMs > 30000) gFinished = true;
    if (gMs < due) return;
    if (!open) {
      if (step == 0 && !enumerated) {
        gHal.hostReset();
        gHal.devEvent(dwc3::DEVT_CONNECT_DONE);
        enumerated = 1;
        due = gMs + 10;                     // the reset recovery time
        return;
      }
      const std::string requests[] = {setupBytes(0, 5, 7, 0, 0), setupBytes(0, 9, 1, 0, 0), setupBytes(0x21, 0x22, 1, 0, 0)};
      if (control(requests[step / 4]) && step == 12) {
        open = true;
        gGicDelivers = !goesSilent;
        enumerated = unsigned(gMs);
        due = gMs + kPauseMs;
      }
      return;
    }
    if (gHal.eps[in].active) {              // the Mac always reads
      const std::string text = gHal.complete(in);
      if (text.find("piano> ") != std::string::npos) {
        ++answered;
        worst = std::max(worst, unsigned(gMs - sentAt));
        sentAt = 0;
        due = gMs + kPauseMs + answered % 101 * 3;       // another phase of the thread's sleep each time
        if (answered == commands) gFinished = true;
      }
      return;
    }
    if (!sentAt && gHal.eps[out].active) {
      gHal.complete(out, "uptime\n");
      sentAt = gMs;
      ++asked;
    }
    if (sentAt && gMs - sentAt > 5000) gFinished = true;
  }
};

struct Result { Mac mac; uint64_t handled; uint32_t stalls; unsigned logged, resets; };

static Result run(bool goesSilent, unsigned commands)
{
  Mac mac{commands, goesSilent};
  pianoirq::gMac = [&] { mac.millisecond(); };
  // The monitor: the echo goes out at once, the answer and the prompt come from another thread a little later.
  gShell = [state = 0u]() mutable {
    if (gHal.rx[0].find('\n') != std::string::npos) {
      gHal.rx[0].clear();
      gHal.tx[0] += "uptime\r\n";
      state = 1;
      gWake.kick();
    } else if (state == 1) {
      gHal.tx[0] += "up 3 min\r\npiano> ";
      state = 0;
      gWake.kick();
    }
  };
  gGadget.bind(&gHal, 1, kProduct, 0, false);
  CHECK(gGadget.init() && gGadget.run(10));
  startDeviceIrq();
  usbThread();
  unsigned logged = 0;
  for (const std::string &line : gLog) logged += line.find("SPI 133 did not announce") != std::string::npos;
  return {mac, gIrqTaken, gIrqLate, logged, gGadget.stats.resets};
}

// The line's other user, PianoUsbHost's nub: does an armed level reach its handler?
static unsigned hostHandled;
static void hostHandler() { ++hostHandled; gHal.wr(dwc3::GEVNTSIZ, gHal.rd(dwc3::GEVNTSIZ) | dwc3::GEVNTSIZ_INTMASK); }
static bool hostRole()
{
  CHECK(drainDeviceIrq() && gCompletionLine.bind(hostHandler, [] { return true; }));
  gHal.wr(dwc3::GEVNTSIZ, Layout::kEventBytes);
  gHal.devEvent(dwc3::DEVT_RESET);
  CHECK(gCompletionLine.update(hostHandler, [] { return true; }) && gCompletionLine.live(hostHandler));
  pianoirq::interrupts();
  return hostHandled != 0;
}

int main(int argc, char **argv)
{
  const std::string route = argc > 1 ? argv[1] : "delivered";
  const bool delivers = route == "delivered";
  gAttaches = route != "refused";
  constexpr unsigned kCommands = 303;
  const Result r = run(route == "silent", kCommands);
#ifdef LINE_IS_MASKED
  const bool handled = false;
  unsigned announced = 0;
  for (const std::string &line : gLog) announced += line.find("DIAGNOSTIC") != std::string::npos && line.find("SPI 133") != std::string::npos;
  CHECK(announced == 1);
#else
  const bool handled = delivers;
#endif
  std::printf("%s route: enumerated and open after %u ms; %u of %u commands answered, the slowest after %u ms; %llu interrupts handled, "
              "%u late, %u logged; %u bus reset(s); %u waits of a second or more\n", route.c_str(), r.mac.enumerated, r.mac.answered, kCommands,
              r.mac.worst, (unsigned long long)r.handled, r.stalls, r.logged, r.resets, pianoirq::gLongWaits);
  CHECK(r.mac.asked == kCommands && r.mac.answered == kCommands && r.resets == 1 && !gGadget.stats.ep0Timeouts);
  if (handled) {
    CHECK(r.handled >= kCommands && !r.stalls && r.mac.worst <= 5);
  } else {
    // Each step of a command (the keys, the echo read) waits for one backstop and its leeway. The Mac gives a request 5 s.
    CHECK((r.handled != 0) == gAttaches && r.stalls >= kCommands && r.logged && r.mac.worst <= 3 * (kBackstopMs + kBackstopMs / 8));
  }
  if (gAttaches) CHECK(hostRole() == handled);
  if (failures) std::printf("completion_loop_host: %d failure(s)\n", failures);
  return failures != 0;
}
