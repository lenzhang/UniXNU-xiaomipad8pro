// SPDX-License-Identifier: GPL-2.0-or-later
// Doubles for the panel power path across both drivers. test_gop_panel_power.py puts the production text between them:
// NativeGopDisplay's copy worker edge, setPanelPower and wake completion; PianoDpu's PianoDpuPanel request, panelSleep,
// panelWake, reread, rate changes and the worker's reply. The registers are PianoDpu's timed model.
#pragma once
#include "../GopPanelPower.h"
#include "../GopModes.h"
#include "../../PianoDpu/DpuIdle.h"
#include "../../PianoDpu/DpuModeSwitch.h"
#include "../../PianoDpu/DpuSuspend.h"
#include "../../PianoDpu/tests/dpu_model.h"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using IOReturn = int;
enum : IOReturn {
    kIOReturnSuccess, kIOReturnIOError, kIOReturnNotReady, kIOReturnBusy, kIOReturnTimeout, kIOReturnOffline, kIOReturnAborted,
    kIOReturnUnsupported, kIOReturnNoResources
};
enum { THREAD_UNINT, THREAD_AWAKENED, THREAD_TIMED_OUT, kMillisecondScale };
#define GOPLOG(...) ((void)0)
#define IOLog(...) ((void)0)

struct IOLock {
    std::mutex m;
    std::condition_variable cv;
};
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
inline void IOLockWakeup(IOLock *l, void *, bool) { l->cv.notify_all(); }
inline int IOLockSleep(IOLock *l, void *, int)
{
    std::unique_lock lock(l->m, std::adopt_lock);
    l->cv.wait(lock);
    lock.release();
    return THREAD_AWAKENED;
}
// One model millisecond of a deadline is 10 us here, so an expired reply deadline shows within the worker's delay below.
inline void clock_interval_to_deadline(uint32_t ms, int, uint64_t *deadline)
{
    const auto at = std::chrono::steady_clock::now() + std::chrono::microseconds(10ull * ms);
    *deadline = uint64_t(at.time_since_epoch().count());
}
[[maybe_unused]] inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t deadline, int)
{
    using clock = std::chrono::steady_clock;
    std::unique_lock lock(l->m, std::adopt_lock);
    const auto r = l->cv.wait_until(lock, clock::time_point(clock::duration(deadline)));
    lock.release();
    return r == std::cv_status::timeout ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}

inline bool touchParked, dcsWithTouchRunning;   // written by one side while the other waits, read after the join

// ------------------------------------------------------------------------------------------------ PianoDpu
namespace dpu {
using namespace pianodpu;
using namespace pianodpu::slices;

// What a rate check can meet after the registers read back right.
struct FaultIo : model::Dpu {
  enum Fault { none, apart, wrongCadence, split } fault = none;
  uint32_t awayUs = 0;   // a busy start: this long passes before the thread runs again after its interrupts-off part
  void irqRestore(uintptr_t irq)
  {
    model::Dpu::irqRestore(irq);
    tick(uint64_t(awayUs) * 1000);
  }
  uint32_t rd(uint64_t pa)
  {
    const uint32_t v = model::Dpu::rd(pa);
    // apart: the second half's line reads 6 lines off, now early, now late: more than two positions allow, inside the health limit of 12
    if (fault == apart && pa == intfReg(2, kIntfLineCount) && v > 12 && v < kVActiveEnd) return uint32_t(int(v) + (intf[1].frames % 2 ? 6 : -6));
    // wrongCadence: both halves count two frames in the time of one
    if (fault == wrongCadence && (pa == intfReg(1, kIntfFrameCount) || pa == intfReg(2, kIntfFrameCount))) return 2 * v;
    if (fault == split && pa == dsiReg(1, kDsiTotal)) return v ^ 1u << 16;   // the links' totals differ by a line
    return v;
  }
};
inline FaultIo gIo;
inline SliceArgsDouble gA;
inline IOLock lockStorage, *gLock = &lockStorage;
inline LivePath gPath;
inline bool gAsleep, gEnginesStopped, gPanelBroken, gPanelUnsafe, gPaused, gQuarantined;
inline bool gDisplayOff, gPccBroken, gNightShiftVerified, gStillHeld;
inline unsigned gHz, gSleeps, gPanelWakes, gPanelWakeFails, gSwitches, gSwitchFailures;
inline uint32_t gInitialWindowRetries, gPanelMode;
enum : unsigned { kPanelModeLegacyLatch = 2, kPanelModeRead = 4, kPanelModeVideoOn = 8, kPanelModeReplay = 16 };
inline IOReturn gModeFailure;
inline pcc::PanelColour gNightShiftLast;
inline struct {
    bool pending = false;
    void require() { pending = true; }
} gNightShiftReplay;
inline cold::Suspend gCold;   // no system sleep here
inline struct { void value(unsigned) {} } gDarkIdle;
inline struct ServiceDouble { void setProperty(const char *, uint64_t, unsigned) {} } *gService;
inline panel::Fetch gPanelFetch;
inline panel::Options gPanelOptions;
inline struct {
    panel::RequestGate panelGate{.ready = true};
    bool panelBusy = false, panelDone = false, wake = false;
    int panelWant = -1, panelResult = 0;
    unsigned panelCalls = 0;
    idle::Controller idle;
    idle::Stats idleStats;
    idle::RateClock rateClock;
    bool idleInFlight = false;
} gS;
inline unsigned workerDelayMs;

inline std::vector<std::string> notes;
inline void note(const char *format, ...)
{
  char line[512];
  va_list args;
  va_start(args, format);
  std::vsnprintf(line, sizeof line, format, args);
  va_end(args);
  notes.push_back(line);
}
inline unsigned noted(const char *text)
{
  unsigned n = 0;
  for (const auto &line : notes) n += line.find(text) != line.npos;
  return n;
}
inline void publish() {}
void refreshPanelOptions();
inline panel::TraceRing *beginPanelTrace() { return nullptr; }
inline void finishPanelTrace(panel::TraceRing *, bool, const panel::Result &) {}
inline void publishPanelTrace() {}
inline void logPanel(const char *, const panel::Result &) {}
inline void pccUpdate(bool, const char *) {}
inline void nightShiftUpdate(bool, const char *) {}
inline IOReturn voteScanoutDdr(unsigned) { return kIOReturnSuccess; }
inline uint64_t nowMs() { return gIo.nowUs() / 1000; }
inline void IOSleep(unsigned ms) { gIo.sleepMs(ms); }
inline bool flipPanelBegin(bool = false) { return !gQuarantined && (gPaused = true); }
inline void flipPanelEnd(bool paused) { gPaused = paused; }
[[maybe_unused]] inline bool flipPanelPaused() { return gPaused; }
inline bool flipPresentationQuarantined() { return gQuarantined; }
inline void flipQuarantinePresentation() { gQuarantined = true; }
[[maybe_unused]] inline void flipHoldPresentation() { gPaused = true; }
inline IOLock flipStorage;
inline IOLock *flipTransactionLock() { return &flipStorage; }
inline bool flipDirectBusy() { return false; }
inline bool flipClearCursor() { return true; }
inline bool flipStillHold() { return gStillHeld = true; }
inline void flipStillResume(unsigned) { gStillHeld = false; }
inline void flipInvalidateCleanEpochs() {}
inline void flipSetFramePeriodUs(uint32_t) {}
inline uint64_t nowUs() { return gIo.nowUs(); }
inline void nightShiftUpdateLocked(bool, const char *) {}
inline void milliHz(uint64_t v, unsigned *whole, unsigned *frac) { *whole = unsigned(v / 1000); *frac = unsigned(v % 1000); }

bool panelSleep();
bool panelWake();
bool displayWake();
IOReturn idleDisplayOn();
IOReturn requestPanel(void *p1);
void worker();
}  // namespace dpu

struct Service {
    IOReturn callPlatformFunction(const char *name, bool, void *p1, void *, void *, void *)
    {
        if (!std::strcmp(name, "touch")) touchParked = p1 == nullptr;
        if (!std::strcmp(name, "PianoDpuPanel")) return dpu::requestPanel(p1);
        return kIOReturnSuccess;
    }
    void release() {}
};
using IOService = Service;
struct OSDictionary { void release() {} };
template <class T> void OSSafeReleaseNULL(T *&p) { p = nullptr; }
inline Service touchService, dpuDouble, backlightDouble;
namespace pianotouch { constexpr const char *kFunctionPanel = "touch", *kServiceClass = "PianoTouch"; }
namespace pianobacklight {
constexpr const char *kFunctionDisplay = "backlight";
inline Service *service() { return &backlightDouble; }
}

// ------------------------------------------------------------------------------------------------ NativeGopDisplay
struct Gate { void commandWakeup(void *, bool) {} };
struct Event {
    bool posted = false;
    void interruptOccurred(void *, void *, int) { posted = true; }
};
struct NativeGopDisplay {
    IOLock storage, *fCopyLock = &storage;
    gopcompose::PanelPower fPanelPower;
    Gate *fModeGate = nullptr;
    Event event, *fJobDone = &event;
    Service *fPanelTouch = nullptr;
    bool fPanelWantsTouch = true, fPanelNeedsWake = false, fPanelBacklightOnly = false, fBacklightCallout = true;
    bool fDirectEnabled = false, fDpuPanel = true, fModeGateAttached = false;
    uint32_t fPanelSystem = 1, fPanelAPI = 1;
    bool fPanelHeld = false, fPanelNeedsFull = false, fSlot = false;
    bool online = true, lit = true, published = true;
    unsigned repairs = 0;

    static OSDictionary *serviceMatchingDouble() { static OSDictionary d; return &d; }
    Service *dpuService(bool) { return &dpuDouble; }
    bool presentationOnline() const { return online; }
    const char *logTag() const { return ""; }
    void darkIdleLit() {}
    bool dpuIdleDisplay(bool on) { return !on || dpu::idleDisplayOn() != kIOReturnNotReady; }
    void publishDisplayPower(bool on) { published = on; }
    void queueScanoutRepair(bool always) { repairs += always; }
    void holdPanel();
    bool retryWake();
    // PianoPolicy's side of a wake request (the production lines), and the call it makes.
    struct { bool act = true; } fConfig;
    struct Wake {
        NativeGopDisplay *d;
        int callPlatformFunction(const char *name, bool, void *, void *, void *, void *)
        {
            return !std::strcmp(name, "PianoDisplayWake") && d->retryWake() ? kIOReturnSuccess : kIOReturnNotReady;
        }
        void release() {}
    } wake{this};
    Wake *copyDisplay(bool *marked) { *marked = true; return &wake; }
    void wakeKey();
    void backlightCallout(bool on) { lit = on; }
    void swap_begin_gated() {}
    IOReturn restoreDynamicMode() { return kIOReturnSuccess; }   // no deferred selection
    void disconnectMode(gopmodes::Presentation) { online = lit = published = false; }

    PANEL_POWER_RESULT setPanelPower(bool on, uintptr_t system, uintptr_t api);
    void copyWorkerEdge();
    static void jobDone(NativeGopDisplay *display);

    // do_power_state_change_gated: the backlight goes first on the way down, and only the wake completion lights it.
    void power(bool on)
    {
        if (!on) lit = published = false;
        IOLockLock(fCopyLock);
        fPanelPower.request(on);
        IOLockUnlock(fCopyLock);
    }
    void run()
    {
        copyWorkerEdge();
        complete();
    }
    void complete()
    {
        if (event.posted && online) {
            event.posted = false;
            jobDone(this);
        }
    }
};
