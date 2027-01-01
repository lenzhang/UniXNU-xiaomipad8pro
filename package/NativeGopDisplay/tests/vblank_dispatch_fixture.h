// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopInFlight.h"

#include "../GopCompose.h"
#include "../GopFrameTrace.h"
#include "../GopModes.h"
#include "../GopRefresh.h"
#include "../GopSubmitDiagnostics.h"
#include "../GopTimedPresent.h"
#include "../SwapChainTimeline.h"
#include "../../PianoDp/DpObserve.h"
#include "../../PianoDpu/DpuModes.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../include/PianoDpDisplay.h"
#include "../../include/PianoDpuSteady.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnNoResources = static_cast<IOReturn>(0xe00002be);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnBusy = static_cast<IOReturn>(0xe00002d5);
constexpr IOReturn kIOReturnOffline = static_cast<IOReturn>(0xe00002d7);
constexpr IOReturn kIOReturnAborted = static_cast<IOReturn>(0xe00002eb);
constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8);
constexpr IOReturn kIOReturnTimeout = static_cast<IOReturn>(0xe00002d6);
constexpr int THREAD_INTERRUPTED = 2, THREAD_ABORTSAFE = 1;
constexpr unsigned kIOMessageServicePropertyChange = 1;

static uint64_t now;
static uint64_t gIdleVblankIrqs, gIdleVblankDisarms;
uint64_t mach_absolute_time() { return now; }
uint64_t mach_continuous_time() { return now; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *stamp) { *stamp = ns; }
void absolutetime_to_nanoseconds(uint64_t stamp, uint64_t *ns) { *ns = stamp; }
inline uint64_t refreshAbsoluteTime(uint64_t ns) { return ns; }

struct IOTimerEventSource {
    uint64_t due = 0;
    void cancelTimeout() { due = 0; }
    IOReturn wakeAtTime(uint64_t stamp) { due = stamp; return kIOReturnSuccess; }
    IOReturn setTimeoutUS(uint32_t us) { return wakeAtTime(now + 1000ull * us); }
    IOReturn setTimeoutMS(uint32_t ms) { return setTimeoutUS(1000 * ms); }
};

struct OSSymbol {
    const char *name;
    bool isEqualTo(const char *other) const { return strcmp(name, other) == 0; }
    static const OSSymbol *withCStringNoCopy(const char *name)
    {
        static const OSSymbol symbol{name};
        return &symbol;
    }
};
class OSObject {};
struct OSDictionary {
    void release() {}
};
struct IOInterruptEventSource;
struct IOService {
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
    IOReturn callPlatformFunction(const char *name, bool wait, void *p1, void *p2, void *p3, void *p4)
    {
        const OSSymbol symbol{name};
        return callPlatformFunction(&symbol, wait, p1, p2, p3, p4);
    }
    static OSDictionary *serviceMatching(const char *) { static OSDictionary match; return &match; }
    static IOService *copyMatchingService(OSDictionary *);
};

// The display's own surfaces end with a mode and with the display's power (test_gop_surface_fence.py has the function).
static unsigned scanoutEnds;
[[maybe_unused]] static void endScanout(IOService *, bool) { ++scanoutEnds; }

struct PianoDpu : IOService {
    bool fDpArena = false;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};
static PianoDpu dpu;
IOService *IOService::copyMatchingService(OSDictionary *) { return &dpu; }
IOReturn sendCursor(IOService *, PianoDpuCursorRequest &) { return kIOReturnSuccess; }

namespace dp {
IOReturn dpScanoutRequest(void *, void *, void *, OSObject *) { return kIOReturnUnsupported; }
IOReturn dpHeadWatch(IOInterruptEventSource *, bool) { return kIOReturnSuccess; }
bool dpScanoutIntfWords(uint64_t, pianodp::IntfWords &) { return false; }
}
template <class... Args> bool flipFunction(const OSSymbol *, Args...) { return false; }
IOReturn scaleRecoveryFunction(void *, void *) { return kIOReturnUnsupported; }
IOReturn scanoutRead(PianoDpuScanoutRequest *, PianoDpuScanoutDiagnostics *) { return kIOReturnUnsupported; }
bool dpuSlicesPlatformFunction(const OSSymbol *, void *, void *, void *, IOReturn *) { return false; }
bool vblankFunction(void *, void *, void *, IOReturn *);
IOReturn steadyFunction(bool) { return kIOReturnSuccess; }
void flipActivity() {}

// The fixture runs in one thread. The interrupt source hands off work explicitly
// so the work loop can run at a different time from the hardware edge.
struct IOInterruptEventSource {
    bool pending = false;
    void interruptOccurred(void *, void *, int) { pending = true; }
};
struct IOLock {};
using IOSimpleLock = IOLock;
using IOInterruptState = unsigned;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}
IOLock *flipTransactionLock() { static IOLock lock; return &lock; }
IOSimpleLock *vblankGate() { static IOSimpleLock gate; return &gate; }

struct VblankClient {
    IOInterruptEventSource *source;
    uint32_t bits;
    uint64_t *timestamp;
};
constexpr unsigned kVblankClients = 2;
static VblankClient gVblankClients[kVblankClients];
static bool gServing = true;
static struct {
    bool irqLive() const { return true; }
} gHw;
static struct {
    uint32_t intrEn = 0;
    void writeEn(uint32_t bits) { intrEn = bits; }
    struct {
        struct { bool enabled = false; } vblank;
        void activity() {}
    } still;
} gFlipper;
void fireVblankClients(uint32_t bits);

struct IOSurface {};
struct IOMFBSwapIORequest {
    uint32_t layers = 1, fenceReady = 1, dropReasons = 0, id = 1;
    uint64_t requested = 0;
    IOSurface *surface;
    IOMFBSwapIORequest *next = nullptr;
};
constexpr size_t kSwapNext = offsetof(IOMFBSwapIORequest, next);
constexpr size_t kSwapLayers = offsetof(IOMFBSwapIORequest, layers);
constexpr size_t kSwapFenceReady = offsetof(IOMFBSwapIORequest, fenceReady);
constexpr size_t kSwapDropReasons = offsetof(IOMFBSwapIORequest, dropReasons);
constexpr size_t kSwapID = offsetof(IOMFBSwapIORequest, id);
constexpr size_t kSwapInfoA = offsetof(IOMFBSwapIORequest, requested);
constexpr size_t kSwapMainSurface = offsetof(IOMFBSwapIORequest, surface);
template<class T> T &at(void *object, size_t offset)
{
    return *reinterpret_cast<T *>(static_cast<unsigned char *>(object) + offset);
}

static char gLastLog[1024];
#define GOPLOG(...) (std::snprintf(gLastLog, sizeof(gLastLog), __VA_ARGS__), std::fputs(gLastLog, stdout))
#define IOLog(...) GOPLOG(__VA_ARGS__)
// The family's completion is void in effect: its return register holds what its last trace call left there (0x318001ea on the
// device, REA-swap-complete-return-1224.md). What it does is retire the current swap; it records the ID only for some drop reasons.
struct IOMobileFramebufferLegacy : OSObject {
    uint64_t familyCompletions = 0;
    IOReturn familyLeftover = 0x318001ea;
    bool familyRetires = true;
    IOReturn swap_complete_gated();
};
struct NativeGopDisplay : IOMobileFramebufferLegacy {
    uint32_t fRefreshHz = pianodpu::modes::kInheritedModeHz, fDpuModeHz = fRefreshHz;
    unsigned fChosenMode = 0;
    bool fPhysical = false, fFlipMode = true, fRefreshContract = true, fDynamicRefresh = false;
    bool fBuiltin = true, fNativeModes = false;
    bool fTimedPresent = true, fTimedEstimate = true;  // fixed 120 Hz, timed-present mode 2
    bool fDpuSwaps = false, fCursorMode = true;
    bool fDpuPanel = false, fDirectEnabled = false, fPipeline = false;
    bool fPowerPublished = true, fPowerPublishedOn = true, fVblankArmed = false, fVblankDead = false;
    bool fExternal = false, fPlugged = true, fVblIdleStop = false, fVblDarkStop = true;
    bool fVblIdle = false, fVblStopped = false, fUnfinished = false;
    bool fCursorDisplayOff = false, fWakeFrameSync = false;
    uint64_t fWakeFrameOffAt = 0;
    uint32_t fVblStops = 0, fVblankMisses = 0;
    uint64_t fIdleStops = 0;
    uint64_t fVblankIrqTicks = 0;
    uint64_t fVBLDue = 0, fTickRuns = 0, fVBLLate = 0, fVBLLateMaxNs = 0;
    uint64_t fTimedVblankStamp = 0, fTimedPeriod = 0, fTimedHorizon = 0;
    uint64_t fTimedEstimates = 0, fTimedEvaluated = 0, fTimedEscapes = 0, fTimedDeferred = 0;
    void observeVblankStamp_gated();
    const OSSymbol *fDpuVblankSymbol = nullptr;
    IOService *fDpuVblank = nullptr, *fGpu = nullptr;
    IOInterruptEventSource *fVblankIrq;
    struct SwapState : gopswap::SwapChainTimeline {
        IOInterruptEventSource *dpHeadEvent = nullptr;
        bool dpHeadWatching = false;
        struct {
            uint64_t taken = 0, idle = 0, lt2 = 0;
            unsigned left = 0;
        } completionVbl;
        uint64_t dpLatch = 0;
        gopcompose::InFlight<IOMFBSwapIORequest> flight;
        bool completingCursor = false, showing = false;
        unsigned submitting = 0;
        uint64_t timeouts = 0;
        uint64_t vsyncStamp = 0;
    } swapState, *fSwapTimeline = &swapState;
    bool dpDisconnected = true;
    IOTimerEventSource timer;
    IOTimerEventSource *fVBL = &timer;
    goptimed::VblankPhase fTimedPhase;
    gopmodes::PresentationPace fPresentationPace;
    gopsubmit::SubmitTimes fSubmitTimes;
    struct { unsigned refreshLeft = 0; bool pending = false; } fPipe;

    IOMFBSwapIORequest *queued = nullptr, *current = nullptr, *fence = nullptr;
    uint32_t lastCompleted = 0, powered = 1;
    uint8_t started = 1;
    uint64_t fWaitReleased = 0;
    uint64_t fTicks = 0, fReportStart = 0, fReportNext = 0, fReported = 0, fSubmitted = 0, fDropped = 0, fStalled = 0;
    // A sleeping waiter lets the timer run: its next callback, or the wait's own deadline when nothing is armed before it.
    struct ModeGate {
        NativeGopDisplay *display;
        unsigned sleeps = 0;
        int commandSleep(void *event, int how) { return commandSleep(event, UINT64_MAX, how); }
        int commandSleep(void *, uint64_t deadline, int)
        {
            ++sleeps;
            if (display->timer.due && display->timer.due < deadline) {
                now = display->timer.due;
                display->timer.due = 0;
                vblFired(display, display->fVBL);
            } else {
                now = deadline;
            }
            return 0;
        }
    } modeGate{this}, *fModeGate = &modeGate;
    bool swapActive_gated() const;
    IOReturn waitForSwap_gated(uint32_t, uint32_t, uint64_t);
    IOMFBSwapIORequest *fWaitingSwap = nullptr;
    bool runScheduler = false;
    bool presentationOnline() const { return true; }
    void noteDpuActivity() {}
    const char *logTag() const { return ""; }
    bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
    bool softwarePaced() const { return fDynamicRefresh && !fNativeModes && fBuiltin && fRefreshHz != fDpuModeHz; }
    bool pollDpHead() { return dpDisconnected; }
    IOService *getProvider() { return &dpu; }
    void setProperty(const char *, bool) {}
    void setProperty(const char *, uint64_t, unsigned) {}
    void messageClients(unsigned, void *) {}
    void darkIdleDark() {}
    void invalidateCursorHoldImage() { assert(fCursorDisplayOff || modePaused); }
    void markScaleTerminal() {}
    IOService *dpuService(bool) { return nullptr; }
    bool vblankReady() const { return !fVblankDead && fVblankIrq; }
    uint64_t vsyncs = 0;
    bool fRelbufInfo = false;
    IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;
    struct { uint64_t absoluteLatch = 0; } fFrameInfoPending;
    void swapChanged_gated() { ++vsyncs; }
    void swapEdge_gated(uint64_t);
    IOReturn swap_complete_gated();
    void completeDisplaySwap_gated(IOMFBSwapIORequest *);
    struct DrainResult { uint64_t pacedWake; bool waitingForTime, waitingForHold; };
    DrainResult drainSwaps_gated(uint64_t)
    {
        if (queued && !deferTimedPresent(queued)) queued = nullptr;
        return {0, false, false};
    }
    IOReturn swap_begin_gated();
    IOReturn scheduleVblank();
    bool timedVblankEligible() const;
    bool cursorVblankEligible() const;
    bool vblankArm(bool, bool = false);
    void vblankTick(bool);
    bool tracedPanel() const { return !fExternal && !fPhysical; }
    void traceVsync();
    static void vblankIrqFired(OSObject *, IOInterruptEventSource *, int);
    static void dpHeadChanged(OSObject *, IOInterruptEventSource *, int);
    static void vblFired(OSObject *, IOTimerEventSource *);
    void publishDisplayPower(bool);
    bool deferTimedPresent(IOMFBSwapIORequest *);

    struct Properties {
        void *getObject(unsigned) { return nullptr; }
        void setObject(const OSSymbol *, void *) {}
    } properties, *fModeIDs = &properties, *fModeRefresh = &properties;
    const OSSymbol *fModeIDKey = nullptr, *fModeRefreshKey = nullptr;
    Properties *getPropertyTable() { return &properties; }
    template<class Action> void runPropertyAction(Action action, OSObject *owner, void *value)
    {
        assert(action(owner, value, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    }
    bool modePaused = false, fModeGateAttached = true, fModeClosing = false;
    IOService *fDpVblank = nullptr;
    uint64_t fFrames = 0;
    struct Tickets { void clear() {} } fTickets;
    uint64_t dpGeneration() const { return 0; }
    void observeTickets() {}
    bool pausePresentation(bool) { return modePaused = true; }
    void resumePresentation() { modePaused = false; }
    void holdPanel() { assert(false); }
    void disconnectMode(gopmodes::Presentation) { assert(false); }
    IOReturn setPianoDpuMode(unsigned hz, unsigned &verified, pianodpu::modes::ModeCall *call)
    {
        assert(modePaused && !fVblankArmed && !fTimedVblankStamp && !fTimedPhase.anchor);
        assert(call->runtime && call->previousHz == fRefreshHz);
        verified = hz;
        return kIOReturnSuccess;
    }
    IOReturn applyDynamicMode(unsigned);
    void commitDynamicMode(unsigned);
};

template<class T> T &at(NativeGopDisplay *display, T NativeGopDisplay::*field) { return display->*field; }
constexpr auto kSwapQueueFirst = &NativeGopDisplay::queued;
constexpr auto kCurrentSwap = &NativeGopDisplay::current;
constexpr auto kFenceQueueFirst = &NativeGopDisplay::fence;
constexpr auto kHardwarePowered = &NativeGopDisplay::powered;
constexpr auto kHardwareStarted = &NativeGopDisplay::started;

inline IOReturn IOMobileFramebufferLegacy::swap_complete_gated()
{
    auto *display = static_cast<NativeGopDisplay *>(this);
    ++familyCompletions;
    if (familyRetires && display->current) {
        if (display->current->dropReasons == 0 || display->current->dropReasons == 15)
            display->lastCompleted = display->current->id;
        display->current = nullptr;
    }
    return familyLeftover;
}

static void completeCurrent(NativeGopDisplay &display, IOMFBSwapIORequest &swap)
{
    display.current = &swap;
    display.fSwapTimeline->noteSubmit(swap.id);
    display.completeDisplaySwap_gated(&swap);
    display.fSwapTimeline->completingCursor = false;
}

static void testHardwareTimedPresent(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    if (!display.vblankArm(true)) {
        std::fprintf(stderr, "Live DPU client was refused by NativeGopDisplay\n");
        std::exit(1);
    }
    assert(display.fVblankArmed && !display.fVblankDead);
    assert(gFlipper.intrEn == kPianoDpuVsyncIntf1);

    const uint64_t period = goprefresh::periodNs(display.fRefreshHz) + 2000;
    const uint64_t first = period * 100;
    IOSurface surface;
    IOMFBSwapIORequest swap{.requested = first + 66 * period, .surface = &surface};
    for (unsigned i = 0; i <= 65; ++i) {
        if (i == 64) display.queued = &swap;
        const uint64_t stamp = first + i * period;
        now = stamp;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        now += i % 2 ? period / 4 : period / 32;
        display.vblankIrqFired(&display, &irq, 1);
        assert(display.fTimedPhase.last == stamp);
        if (i == 64) assert(display.queued == &swap && display.fTimedDeferred == 1);
    }
    assert(display.fVblankArmed && !display.fVblankDead && display.fVblankIrqTicks == 66);
    assert(display.fTimedEstimates == 1 && display.fTimedPhase.measuredPeriod == period);
    assert(display.fTimedEvaluated == 2 && !display.queued);
    assert(display.vblankArm(false));
    assert(!display.fVblankArmed && !display.fTimedPhase.anchor && !display.fTimedVblankStamp);
    assert(gFlipper.intrEn == 0);
    fireVblankClients(kPianoDpuVsyncIntf1);
    assert(!irq.pending);
}

static void testTimedPresentAcrossQueueIdle(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fDynamicRefresh = true;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    const uint64_t nominal = goprefresh::periodNs(display.fRefreshHz);
    const uint64_t period = nominal + 2000;
    const uint64_t first = period * 200;
    IOSurface surface;
    IOMFBSwapIORequest swap{.surface = &surface};

    // Model 60 Hz submissions. Between submissions the queue drains and the
    // next pair of hardware edges still arrives at the panel's 120 Hz rate.
    for (unsigned i = 0; i < 70; ++i) {
        now = first + i * period - period / 2;
        if (i % 2 == 0) {
            display.fPipe.refreshLeft = 1;
            display.swap_begin_gated();
        } else {
            display.fPipe.refreshLeft = 0;
            swap.requested = now;
            display.queued = &swap;
            display.swap_begin_gated();
            assert(display.fVblIdle && !display.queued);
        }
        now = first + i * period;
        fireVblankClients(kPianoDpuVsyncIntf1);
        if (irq.pending) {
            irq.pending = false;
            display.vblankIrqFired(&display, &irq, 1);
        }
    }
    if (display.fTimedPhase.measuredPeriod != period) {
        std::fprintf(stderr, "Queue-idle gaps left period_ns=%llu after %llu estimates\n",
                     static_cast<unsigned long long>(display.fTimedPhase.measuredPeriod),
                     static_cast<unsigned long long>(display.fTimedEstimates));
        std::exit(1);
    }
    assert(display.fTimedEstimates == 1 && display.fTimedEvaluated > 0);
    assert(display.fVblankIrqTicks == 70 && display.fTickRuns == 35 && display.fIdleStops == 35);
    assert(display.fTimedPhase.usable(now, nominal));

    // This request would wait with the nominal period, but is due with the estimate.
    swap.requested = now + nominal * 3 / 2 + 1000;
    assert(goptimed::deferred(goptimed::decide(swap.requested, {now, now, now, nominal, display.fTimedHorizon, 0})));
    assert(!display.deferTimedPresent(&swap));

    // With no more work, IRQs must neither extend the idle window nor run the queue.
    const uint64_t idleDeadline = display.fVBLDue;
    const uint64_t idleIrqs = gIdleVblankIrqs;
    const uint64_t disarms = gIdleVblankDisarms;
    assert(idleDeadline <= now + 2 * nominal);
    while (now < idleDeadline) {
        now += period;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        display.vblankIrqFired(&display, &irq, 1);
    }
    assert(!display.fVblankArmed && !display.fTimedPhase.anchor && !display.timer.due);
    assert(gIdleVblankIrqs - idleIrqs <= 2 && gIdleVblankDisarms - disarms == 1);
    assert(display.fTimedPhase.measuredPeriod == period);
    assert(display.fTickRuns == 35 && gFlipper.intrEn == 0);
    display.vblankIrqFired(&display, &irq, 1);   // a pending action after disarm
    assert(!display.fVblankArmed && !display.timer.due);

    now += 100 * period;
    swap.requested = now + 5 * period;
    display.queued = &swap;
    display.swap_begin_gated();
    assert(display.fVblankArmed && display.queued == &swap && !display.fTimedPhase.anchor);
    for (unsigned i = 0; i < 2; ++i) {
        now += period;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        display.vblankIrqFired(&display, &irq, 1);
        assert(display.queued == &swap && display.fTimedPhase.measuredPeriod == period);
        assert(bool(display.fTimedPhase.anchor) == (i == 1));
    }
    assert(display.vblankArm(false));   // mode/power teardown discards the estimate
    assert(!display.fTimedPhase.measuredPeriod);
}

static void testTimedIdleStops(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fCursorMode = false;

    display.fTimedEstimate = false;
    assert(display.vblankArm(true));
    display.swap_begin_gated();
    assert(!display.fVblankArmed && !display.timer.due);

    display.fTimedEstimate = true;
    display.fPipe.refreshLeft = 1;
    display.swap_begin_gated();
    display.fPipe.refreshLeft = 0;
    display.swap_begin_gated();
    assert(display.fVblankArmed && display.timer.due);
    scanoutEnds = 0;
    display.publishDisplayPower(true);
    assert(scanoutEnds == 0);   // it was on
    display.publishDisplayPower(false);
    assert(scanoutEnds == 1);
    display.publishDisplayPower(false);
    assert(scanoutEnds == 1);
    assert(!display.fVblankArmed && !display.timer.due && !display.fVblankDead);
    assert(!display.fTimedPhase.anchor && gFlipper.intrEn == 0);

    display.publishDisplayPower(true);
    assert(scanoutEnds == 2);
    display.fPipe.refreshLeft = 1;
    display.swap_begin_gated();
    assert(display.fVblankArmed);
    now += goprefresh::periodNs(display.fRefreshHz);
    fireVblankClients(kPianoDpuVsyncIntf1);
    assert(irq.pending);
    irq.pending = false;
    display.vblankIrqFired(&display, &irq, 1);
    for (unsigned i = 0; i < 3; ++i) {
        assert(display.timer.due);
        now = display.timer.due;
        display.vblFired(&display, &display.timer);
    }
    assert(display.fVblankDead && !display.fVblankArmed && display.timer.due);
    assert(!display.fTimedPhase.measuredPeriod && gFlipper.intrEn == 0);
}

static void testPacedVblank(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    assert(display.vblankArm(true));
    display.fDynamicRefresh = true;
    display.fRefreshHz = 60;
    display.fVBLDue = now + goprefresh::periodNs(60);
    display.vblankIrqFired(&display, &irq, 1);
    display.vblankTick(false);
    if (display.fTickRuns || display.fVblankIrqTicks) {
        std::fputs("A 120 Hz IRQ advanced the software-paced 60 Hz display\n", stderr);
        std::exit(1);
    }
    now = display.fVBLDue;
    display.vblankTick(false);
    assert(display.fTickRuns == 1);
    display.fRefreshHz = 120;
    assert(display.vblankArm(true) && display.fTimedPeriod == goprefresh::periodNs(120));
    assert(display.vblankArm(false));
}

#if HAS_CURSOR_VBLANK
static void testCursorPhase(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.fTimedPresent = display.fTimedEstimate = false;
    assert(display.vblankArm(true));
    const uint64_t period = goprefresh::periodNs(display.fRefreshHz);
    const uint64_t start = 100 * period;
    // A pending status at arming and a short interval do not establish phase.
    const uint64_t stamps[] = {start, start + period / 4, start + period / 4 + period};
    for (uint64_t stamp : stamps) {
        now = stamp;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        now += period / 20;   // the callback may arrive after the ISR
        display.vblankIrqFired(&display, &irq, 1);
        assert(display.fTimedPhase.last == stamp);
        assert(display.fTimedPhase.anchor == (stamp > start + period ? stamp : 0));
    }
    assert(display.vblankArm(false));
    assert(!display.fTimedPhase.anchor && !display.fTimedVblankStamp && !irq.pending);
    std::puts("GOP cursor phase: a short interval after rearm cannot delay a move");
}
#endif

#if HAS_DYNAMIC_MODE && HAS_CURSOR_VBLANK
static void testCursorModeChangesAcrossQueueIdle(IOInterruptEventSource &irq)
{
    for (bool native : {false, true}) {
        NativeGopDisplay display;
        display.fVblankIrq = &irq;
        display.fNativeModes = display.fBuiltin = native;
        display.fDynamicRefresh = display.runScheduler = true;
        display.fTimedPresent = display.fTimedEstimate = false;
        assert(display.vblankArm(true));

        for (unsigned index : {1u, 2u, 3u, 0u}) {
            if (index >= 2 && !native)
                continue;
            scanoutEnds = 0;
            assert(display.applyDynamicMode(index) == kIOReturnSuccess);
            assert(scanoutEnds == 1);
            // Presented times follow the panel at every native rate, and stay off where 60 Hz is only software pacing.
            display.fTimedPresent = true;
            assert(display.timedVblankEligible() == native);
            display.fTimedPresent = false;
            const uint64_t period = goprefresh::periodNs(gopmodes::kTimings[index].hz);
            assert(display.fVblankArmed && !display.fTimedVblankStamp && !display.fTimedPhase.anchor);
            assert(display.fTimedPeriod == period && display.fDpuModeHz == 120);
            uint64_t edge = now + period;
            for (unsigned frame = 0; frame < 5; ++frame, edge += period) {
                // The queue is empty at completion and then receives the next frame.
                display.fPipe.refreshLeft = 0;
                display.swap_begin_gated();
                assert(display.fVblIdle && display.fVblankArmed);
                now = edge;
                fireVblankClients(kPianoDpuVsyncIntf1);
                assert(irq.pending);
                irq.pending = false;
                display.vblankIrqFired(&display, &irq, 1);
                assert(display.fTimedPhase.anchor == (frame ? edge : 0));
                now += 700000;
                display.fPipe.refreshLeft = 1;
                display.swap_begin_gated();
                assert(display.fVblankArmed && !display.fVblIdle);
            }
        }
        assert(display.vblankArm(false));
    }
}
#endif

static void hardwareEdge(NativeGopDisplay &display, IOInterruptEventSource &irq)
{
    fireVblankClients(kPianoDpuVsyncIntf1);
    assert(irq.pending);
    irq.pending = false;
    display.vblankIrqFired(&display, &irq, 1);
}

static void testCompletionVblanks(IOInterruptEventSource &irq)
{
    const uint64_t period = goprefresh::periodNs(120);
    for (const uint64_t latencyUs : {5ull, 20ull, 62ull}) {
        NativeGopDisplay display;
        display.fVblankIrq = &irq;
        display.runScheduler = true;
        display.fCursorMode = false;
        display.fTimedEstimate = false;
        const uint64_t start = 100 * period;
        now = start;
        display.fPipe.refreshLeft = 1;
        display.swap_begin_gated();       // arm the live tick before programming the swap
        assert(display.fVblankArmed);
        IOMFBSwapIORequest swap{};
        display.fPipe.refreshLeft = 0;
        display.fPipe.pending = true;
        display.swap_begin_gated();
        uint64_t edge = start + period;
        const uint64_t completion = start + latencyUs * 1000;
        while (edge <= completion) {
            now = edge;
            hardwareEdge(display, irq);
            edge += period;
        }
        now = completion;
        assert(!display.fVblIdle);       // a waiting swap keeps the tick live at every latency
        display.fPipe.pending = false;
        completeCurrent(display, swap);
        display.swap_begin_gated();       // jobDoneAction's completion tail
        assert(display.familyCompletions == 1);
        assert(display.fSwapTimeline->completionVbl.left == 2);
        assert(display.fSwapTimeline->completionVbl.idle == 0);
        const uint64_t before = display.vsyncs;
        for (unsigned i = 0; i < 5 && (display.fVblankArmed || display.timer.due); ++i) {
            now = edge;
            hardwareEdge(display, irq);
            edge += period;
        }
        const uint64_t delivered = display.vsyncs - before;
        if (delivered < 2)
            std::fprintf(stderr, "completion latency_us=%llu delivered=%llu left=%u idle=%d armed=%d due=%llu timer=%llu now=%llu next=%llu\n",
                         static_cast<unsigned long long>(latencyUs), static_cast<unsigned long long>(delivered),
                         display.fSwapTimeline->completionVbl.left, display.fVblIdle, display.fVblankArmed,
                         static_cast<unsigned long long>(display.fVBLDue), static_cast<unsigned long long>(display.timer.due),
                         static_cast<unsigned long long>(now), static_cast<unsigned long long>(edge));
        assert(delivered >= 2);
        assert(display.fSwapTimeline->completionVbl.left == 0);
        assert(display.fSwapTimeline->completionVbl.lt2 == 0);
        assert(!display.fVblankArmed && !display.timer.due);   // then the ordinary idle stop still runs
    }
    std::puts("GOP completion VBL: 5/20/62 ms completions each retain two following vsyncs");
}

static void testCompletionWhileAlreadyIdle(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fCursorMode = false;
    display.fTimedEstimate = false;
    const uint64_t period = goprefresh::periodNs(120);
    now = 200 * period;
    display.fPipe.refreshLeft = 1;
    display.swap_begin_gated();
    display.fPipe.refreshLeft = 0;
    display.swap_begin_gated();
    uint64_t edge = now + period;
    for (unsigned i = 0; i < 4 && (display.fVblankArmed || display.timer.due); ++i) {
        now = edge;
        hardwareEdge(display, irq);
        edge += period;
    }
    assert(!display.fVblankArmed && !display.timer.due && display.fVblIdle);
    assert(display.fIdleStops == 1 && display.fSwapTimeline->completionVbl.idle == 0);

    IOMFBSwapIORequest swap{};
    completeCurrent(display, swap);
    display.swap_begin_gated();
    assert(display.fSwapTimeline->completionVbl.idle == 1);
    assert(display.fSwapTimeline->completionVbl.left == 2);
    const uint64_t before = display.vsyncs;
    for (unsigned i = 0; i < 5 && (display.fVblankArmed || display.timer.due); ++i) {
        now = edge;
        hardwareEdge(display, irq);
        edge += period;
    }
    assert(display.vsyncs - before == 2 && !display.fVblankArmed && !display.timer.due);
    assert(display.fSwapTimeline->completionVbl.lt2 == 0);

    // Diagnostic: a later completion reports a previous grace that was allowed to die after only one tick.
    display.fSwapTimeline->completionVbl.left = 1;
    display.fVblIdle = true;
    display.fVBLDue = 0;
    completeCurrent(display, swap);
    assert(display.fSwapTimeline->completionVbl.lt2 == 1);
    assert(display.vblankArm(false));   // gives its client slot back: the next test's edges would write into this dead display
    std::puts("GOP completion VBL: an already-idle completion rearms two vsyncs; idle and lt2 counters verified");
}

static void testCompletionSoftwareTimer()
{
    NativeGopDisplay display;       // no DPU interrupt: the IOTimer is the only vsync source
    display.runScheduler = true;
    display.fCursorMode = false;
    display.fTimedEstimate = false;
    display.fVblankDead = true;
    const uint64_t period = goprefresh::periodNs(120);
    now = 300 * period;
    display.fPipe.refreshLeft = 1;
    display.swap_begin_gated();
    IOMFBSwapIORequest swap{};
    display.fPipe.refreshLeft = 0;
    display.fPipe.pending = true;
    display.swap_begin_gated();
    const uint64_t completion = now + 20000;
    while (display.timer.due && display.timer.due <= completion) {
        now = display.timer.due;
        display.vblFired(&display, &display.timer);
    }
    now = completion;
    assert(!display.fVblIdle);
    display.fPipe.pending = false;
    completeCurrent(display, swap);
    display.swap_begin_gated();
    const uint64_t before = display.vsyncs;
    for (unsigned i = 0; i < 6 && display.timer.due; ++i) {
        now = display.timer.due;
        display.vblFired(&display, &display.timer);
    }
    const uint64_t delivered = display.vsyncs - before;
    if (delivered != 2)
        std::fprintf(stderr, "timer completion delivered=%llu left=%u idle=%d due=%llu timer=%llu now=%llu\n",
                     static_cast<unsigned long long>(delivered), display.fSwapTimeline->completionVbl.left, display.fVblIdle,
                     static_cast<unsigned long long>(display.fVBLDue), static_cast<unsigned long long>(display.timer.due),
                     static_cast<unsigned long long>(now));
    assert(delivered == 2);
    assert(display.fSwapTimeline->completionVbl.left == 0);
    assert(display.fSwapTimeline->completionVbl.lt2 == 0 && !display.timer.due);
    std::puts("GOP completion VBL: the software timer also delivers two events before stopping");
}

static void beginCompletionGrace(NativeGopDisplay &display, IOInterruptEventSource &irq,
                                 IOMFBSwapIORequest &swap, uint64_t start)
{
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fCursorMode = false;
    display.fTimedEstimate = false;
    display.fDpuPanel = true;          // the production direct/dark early return
    now = start;
    display.fPipe.refreshLeft = 1;
    assert(display.swap_begin_gated() == kIOReturnSuccess && display.fVblankArmed);
    display.fPipe.refreshLeft = 0;
    display.fPipe.pending = true;
    display.swap_begin_gated();
    display.fPipe.pending = false;
    completeCurrent(display, swap);
    display.swap_begin_gated();       // jobDoneAction's completion tail
    assert(display.familyCompletions == 1 && display.fSwapTimeline->completionVbl.left == 2);
    assert(display.fVblIdle && display.fVblankArmed && display.fVBLDue && display.timer.due);
}

static void testDebtDroppedAtDark(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    IOMFBSwapIORequest swap{};
    const uint64_t period = goprefresh::periodNs(120);
    beginCompletionGrace(display, irq, swap, 400 * period);
    display.publishDisplayPower(false);
    assert(!display.fVblankArmed && !display.timer.due && !display.fVBLDue);
    assert(display.fVblIdle && display.fVblStopped);
    // A dark display owes no client another drawable edge. The production
    // drain/dark early return must preserve that cancellation, not revive it.
    display.swap_begin_gated();
    assert(display.fSwapTimeline->completionVbl.left == 0);
    assert(display.fVblIdle && !display.fVblankArmed && !display.timer.due);
    std::puts("GOP dark debt: power-off and the production dark drain drop an open completion debt");
}

static void testWakeAfterDark(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    IOMFBSwapIORequest swap{};
    const uint64_t period = goprefresh::periodNs(120);
    beginCompletionGrace(display, irq, swap, 500 * period);
    display.publishDisplayPower(false);
    display.publishDisplayPower(true);
    display.swap_begin_gated();
    assert(display.fSwapTimeline->completionVbl.left == 0);
    assert(!display.fVblankArmed && !display.timer.due);   // no dark debt to repay, no spurious wake tick

    completeCurrent(display, swap);              // the first real completion after wake
    display.swap_begin_gated();
    assert(display.fSwapTimeline->completionVbl.lt2 == 0);
    assert(display.fSwapTimeline->completionVbl.left == 2);
    const uint64_t before = display.vsyncs;
    uint64_t edge = now + period;
    for (unsigned i = 0; i < 5 && (display.fVblankArmed || display.timer.due); ++i, edge += period) {
        now = edge;
        hardwareEdge(display, irq);
    }
    assert(display.vsyncs - before == 2 && display.fSwapTimeline->completionVbl.left == 0);
    assert(display.fSwapTimeline->completionVbl.lt2 == 0 && !display.fVblankArmed && !display.timer.due);
    std::puts("GOP dark debt: wake starts no debt tick; the next completion gets two vsyncs and no false lt2");
}

static void testCompletionWhileDark(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fDpuPanel = true;
    display.fVblIdle = true;
    IOMFBSwapIORequest swap{};
    display.publishDisplayPower(false);
    completeCurrent(display, swap);
    display.swap_begin_gated();       // production drain plus dark early return
    assert(display.familyCompletions == 1);
    assert(display.fSwapTimeline->completionVbl.left == 0);
    assert(display.fSwapTimeline->completionVbl.idle == 0 && display.fSwapTimeline->completionVbl.lt2 == 0);
    assert(display.fVblIdle && !display.fVblankArmed && !display.timer.due && !display.fVBLDue);
    std::puts("GOP dark debt: a completion delivered while dark takes no debt and starts no tick");
}

static void testWaitingSwapPowersOff(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fCursorMode = false;
    display.fTimedEstimate = false;
    display.fDpuPanel = true;
    const uint64_t period = goprefresh::periodNs(120);
    now = 600 * period;
    display.fPipe.refreshLeft = 1;
    display.swap_begin_gated();
    IOMFBSwapIORequest swap{};
    display.fPipe.refreshLeft = 0;
    display.fPipe.pending = true;
    display.swap_begin_gated();
    assert(!display.fVblIdle && display.fVblankArmed);

    display.publishDisplayPower(false);                   // active waiting swap: the old gate missed this
    display.fPipe.pending = false;
    completeCurrent(display, swap);             // queued jobDoneAction completion while dark
    display.swap_begin_gated();
    const uint64_t before = display.vsyncs;
    irq.pending = false;
    fireVblankClients(kPianoDpuVsyncIntf1);
    if (irq.pending) {
        irq.pending = false;
        display.vblankIrqFired(&display, &irq, 1);
    }
    assert(!display.fVblankArmed && !display.timer.due && !display.fVBLDue && gFlipper.intrEn == 0);
    assert(display.fVblIdle && display.fSwapTimeline->completionVbl.left == 0);
    assert(display.vsyncs == before);                     // no family tick in the dark
    std::puts("GOP dark tick: off with a waiting swap disarms; dark completion/drain cannot restart it");
}

// Whether a swap completed is what the family did with it, never its return register.
static void testCompletionResult()
{
    for (const IOReturn leftover : {IOReturn(0x318001ea), kIOReturnSuccess, kIOReturnAborted}) {
        NativeGopDisplay display;
        display.fVblankIrq = nullptr;
        display.fVblIdle = true;
        display.familyLeftover = leftover;
        const auto &completion = display.fSwapTimeline->completionVbl;
        IOMFBSwapIORequest failed{}, shown{}, cursor{}, reason{};
        failed.id = 10;
        display.familyRetires = false;
        completeCurrent(display, failed);                 // still the current swap: nothing was released
        assert(display.familyCompletions == 1 && display.current == &failed);
        assert(!completion.taken && !completion.left && !completion.idle && display.fVblIdle);
        assert(!display.swapState.hasCompleted && !display.vsyncs);

        display.familyRetires = true;
        shown.id = 11;
        completeCurrent(display, shown);
        if (completion.left != 2)
            std::fprintf(stderr, "completion with leftover=%#x: left=%u taken=%llu\n", static_cast<unsigned>(leftover), completion.left,
                         static_cast<unsigned long long>(completion.taken));
        assert(completion.taken == 1 && completion.left == 2 && completion.idle == 1);
        assert(display.swapState.completedSwapID == 11 && display.vsyncs == 1);   // noteComplete, and the waiters are woken

        cursor.id = 12;
        display.fSwapTimeline->completingCursor = true;
        completeCurrent(display, cursor);
        assert(display.swapState.retired(12) && display.swapState.completedSwapID == 11 && completion.taken == 1);

        reason.id = 13;
        reason.dropReasons = 8;                           // the driver programs it; the family does not record its ID
        completeCurrent(display, reason);
        assert(display.lastCompleted == 12 && completion.taken == 2 && display.swapState.completedSwapID == 13);
    }
    std::puts("GOP completion admission: a retired swap completed whatever the return register holds; an unretired one did not");
}

static void testCursorCompletionIdleStops(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    display.fCursorMode = false;
    display.fTimedEstimate = false;
    display.fVblIdle = true;                              // an idle desktop's tick is already stopped
    IOMFBSwapIORequest cursor{};
    for (uint32_t id = 1; id <= 119; ++id) {              // one second of coalesced pointer moves at 120 Hz
        cursor.id = id;
        display.fSwapTimeline->completingCursor = true;
        completeCurrent(display, cursor);
        display.swap_begin_gated();
    }
    assert(display.familyCompletions == 119);
    assert(display.fIdleStops == 0);                      // the old counter counts stop episodes, not cursor presents
    assert(display.fSwapTimeline->completionVbl.left == 0);
    assert(display.fSwapTimeline->completionVbl.idle == 0);
    assert(display.fVblIdle && !display.fVblankArmed && !display.timer.due);

    IOMFBSwapIORequest base{};
    base.id = 1000;                                       // a cursor present does not release this app drawable
    completeCurrent(display, base);
    assert(display.fSwapTimeline->completionVbl.left == 2);
    assert(display.fSwapTimeline->completionVbl.idle == 1 && display.fSwapTimeline->completionVbl.lt2 == 0);
    std::puts("GOP cursor completion: 119 cursor-only completions cause no debt/re-arm/idle-stop; a base completion does");
}

// A client waits for the next vblank (ID 0) after wake, before the first swap ends. Both wakes of the DPU path: published by the
// power change itself, and by jobDoneAction once the worker lit the panel (it runs swap_begin_gated after the publication).
static void testVblankWaitAfterWake(IOInterruptEventSource &irq)
{
    const uint64_t period = goprefresh::periodNs(120);
    for (const bool workerWake : {false, true}) {
        NativeGopDisplay display;
        IOMFBSwapIORequest swap{};
        beginCompletionGrace(display, irq, swap, 700 * period);
        display.publishDisplayPower(false);
        display.swap_begin_gated();
        now += 1000 * period;
        display.publishDisplayPower(true);
        if (workerWake)
            display.swap_begin_gated();
        assert(display.fVblIdle && !display.fVBLDue && !display.timer.due && !display.fVblankArmed);   // no tick nobody asked for

        const uint64_t start = now;
        const IOReturn status = display.waitForSwap_gated(0, 8, start + 3 * period);
        if (status != kIOReturnSuccess)
            std::fprintf(stderr, "vblank wait after wake (worker=%d): status=%#x waited_ns=%llu stopped=%d\n", workerWake,
                         static_cast<unsigned>(status), static_cast<unsigned long long>(now - start), display.fVblStopped);
        assert(status == kIOReturnSuccess && now == start + period);   // at the edge, not at the deadline
        assert(display.modeGate.sleeps == 1 && !display.swapState.timeouts);
        assert(!display.fVblStopped && display.fVblIdle && !display.fVBLDue && !display.timer.due && !display.fVblankArmed);   // one shot
    }

    // The copy path with native-gop-display-vbl=1: the dark stop leaves the tick "stopped, not idle". Wake must leave it idle, which is
    // what do_power_state_change_gated restarts on.
    NativeGopDisplay copy;
    copy.runScheduler = true;
    copy.fFlipMode = false;
    copy.publishDisplayPower(false);
    copy.swap_begin_gated();
    assert(copy.fVblStopped && !copy.fVblIdle && !copy.timer.due);
    copy.publishDisplayPower(true);
    assert(!copy.fVblStopped && copy.fVblIdle && !copy.timer.due);
    copy.swap_begin_gated();
    assert(!copy.fVblStopped && !copy.fVblIdle && copy.timer.due);
    std::puts("GOP wake: idle, not stopped; a vblank wait before the first swap ends at one on-demand edge");
}

// completion_vbl= is the known positive beside completion_lt2_ticks=0: base completions that took the debt, nothing else.
static void testCompletionCounter()
{
    NativeGopDisplay display;
    display.fTimedPresent = display.fTimedEstimate = false;
    const auto &completion = display.fSwapTimeline->completionVbl;
    IOMFBSwapIORequest swap{};
    const auto complete = [&](uint32_t id) {
        swap.id = id;
        completeCurrent(display, swap);
    };
    for (uint32_t id = 1; id <= 3; ++id)
        complete(id);
    assert(completion.taken == 3);
    display.fSwapTimeline->completingCursor = true;
    complete(4);                                          // cursor-only
    display.familyRetires = false;
    complete(5);                                          // failed
    display.familyRetires = true;
    display.publishDisplayPower(false);
    complete(6);                                          // dark
    assert(display.familyCompletions == 6 && completion.taken == 3);
    display.publishDisplayPower(true);
    complete(7);
    assert(completion.taken == 4);

    // The production period line prints it and starts the next period at zero.
    display.swap_begin_gated();
    display.fSubmitted = 7;
    now = display.fReportNext;
    display.swap_begin_gated();
    assert(strstr(gLastLog, "; completion_vbl=4 completion_idle=1 completion_lt2_ticks=0\n"));
    assert(!completion.taken && !completion.idle && !completion.lt2);
    std::puts("GOP completion counter: lit base completions only; printed and reset with the period line");
}

static int regressionCase(const char *name, IOInterruptEventSource &irq)
{
    if (!strcmp(name, "dark-debt")) testDebtDroppedAtDark(irq);
    else if (!strcmp(name, "dark-wake")) testWakeAfterDark(irq);
    else if (!strcmp(name, "dark-completion")) testCompletionWhileDark(irq);
    else if (!strcmp(name, "dark-waiting")) testWaitingSwapPowersOff(irq);
    else if (!strcmp(name, "completion-result")) testCompletionResult();
    else if (!strcmp(name, "cursor-idle")) testCursorCompletionIdleStops(irq);
    else if (!strcmp(name, "wake-vblank-wait")) testVblankWaitAfterWake(irq);
    else if (!strcmp(name, "completion-counter")) testCompletionCounter();
    else return -1;
    return 0;
}

int main(int argc, char **argv)
{
    IOInterruptEventSource irq;
    if (argc == 2) {
        const int result = regressionCase(argv[1], irq);
        if (result < 0) std::fprintf(stderr, "unknown regression case: %s\n", argv[1]);
        return result < 0 ? 2 : 0;
    }
    if (argc != 1) return 2;
    testDebtDroppedAtDark(irq);
    testWakeAfterDark(irq);
    testCompletionWhileDark(irq);
    testWaitingSwapPowersOff(irq);
    testCompletionResult();
    testCursorCompletionIdleStops(irq);
    testVblankWaitAfterWake(irq);
    testCompletionCounter();
    testHardwareTimedPresent(irq);
    testTimedPresentAcrossQueueIdle(irq);
    testTimedIdleStops(irq);
    testPacedVblank(irq);
    testCompletionVblanks(irq);
    testCompletionWhileAlreadyIdle(irq);
    testCompletionSoftwareTimer();
#if HAS_CURSOR_VBLANK
    testCursorPhase(irq);
#endif
#if HAS_DYNAMIC_MODE && HAS_CURSOR_VBLANK
    testCursorModeChangesAcrossQueueIdle(irq);
#endif

#if HAS_DP_HEAD_WATCH
    NativeGopDisplay head;
    head.fPhysical = true;
    head.fPlugged = false;
    now = 0;
    unsigned wakeups = 0;
    while (now < 60000000000ull) {
        head.vblFired(&head, &head.timer);
        assert(head.timer.due == now + 50000000ull);
        now = head.timer.due;
        ++wakeups;
    }
    assert(wakeups == 1200);
    dpu.fDpArena = true;
    head.swapState.dpHeadEvent = &irq;
    head.timer.cancelTimeout();
    head.vblFired(&head, &head.timer);
    assert(head.swapState.dpHeadWatching && !head.timer.due);   // no timeout anywhere in the minute
    now += 60000000000ull;
    head.dpDisconnected = false;
    head.fPlugged = true;
    head.dpHeadChanged(&head, &irq, 1);
    assert(head.timer.due == now + 1000000ull);
    now = head.timer.due;
    head.vblFired(&head, &head.timer);
    assert(head.timer.due == now + 4000000ull);   // connected fallback stays active until IRQ takes over
    std::puts("GOP DP hotplug: 1200 -> 0 timer wakes per simulated minute, first hotplug schedules a query within 1 ms");
#endif

    const auto *name = OSSymbol::withCStringNoCopy(kPianoDpuVblankFunction);
    assert(dpu.callPlatformFunction(name, false, nullptr, &irq, nullptr, nullptr) == kIOReturnBadArgument);
    gServing = false;
    PianoDpuVblankRequest request{sizeof(request), kPianoDpuVblankVersion, 1, kPianoDpuVsyncIntf1, 0};
    assert(dpu.callPlatformFunction(name, false, &request, &irq, nullptr, nullptr) == kIOReturnOffline);
    assert(!request.outLive && gFlipper.intrEn == 0);
    std::puts("GOP vblank dispatch: 16 cases passed (timed present, queue idle, power and watchdog, software pacing, completion latencies, idle completion, timer completion, dark debt/wake/completion/waiting, completion admission, cursor idle stops, vblank wait after wake, completion counter, refusal status)");
}
