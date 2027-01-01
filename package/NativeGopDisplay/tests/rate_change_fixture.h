// SPDX-License-Identifier: GPL-2.0-or-later
// The swap queue over a change of the refresh rate (W-457): the driver's own submit, queue, drop, wait, completion and mode commit
// (test_gop_rate_change.py takes them from NativeGopDisplay.cpp) between a double of the family's queue and a panel that latches
// some milliseconds later. WindowServer is modelled as tablet 1's trace of 2026-12-31 shows it.
#pragma once
#include "../GopDisplayHold.h"
#include "../GopFlipTrace.h"
#include "../GopFrameTrace.h"
#include "../GopInFlight.h"
#include "../GopModes.h"
#include "../GopSubmitDiagnostics.h"
#include "../GopSwapAccounting.h"
#include "../SwapChainTimeline.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

#define NATIVE_GOP_IOMFB_ABI 2
#define GOPLOG(...) ((void)0)

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBusy = -1, kIOReturnOffline = -2, kIOReturnTimeout = -3, kIOReturnAborted = -4,
                   kIOReturnNotReady = -6;
constexpr int THREAD_INTERRUPTED = 2, THREAD_ABORTSAFE = 1;

static uint64_t nowNs = 1000000000;
static uint64_t mach_absolute_time() { return nowNs; }
[[maybe_unused]] static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
[[maybe_unused]] static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
static uint64_t refreshAbsoluteTime(uint64_t ns) { return ns; }
namespace gophold { inline uint32_t newest() { return 0; } }

struct IOSurface { uint32_t id; };
[[maybe_unused]] static uint32_t traceID(const void *surface) { return surface ? static_cast<const IOSurface *>(surface)->id : 0; }
struct IOUserClient {};
struct IOMFBSwapRec { uint8_t raw[0x830] = {}; IOSurface *surface = nullptr; bool cursor = false; };
struct IOMFBSwapIORequestHeadName;
using IOMFBSwapCompletionState = unsigned;
struct IOMFBSwapIORequest {
    uint32_t id;
    IOSurface *surface;
    uint8_t layers;
    bool cursor;
    uint32_t aborted = 0;
    IOMFBSwapIORequest *next = nullptr;
};

class OSObject {};
struct WorkLoop {
    template<class F> IOReturn runAction(F f, OSObject *owner, void *a, void *b, void *c, void *d = nullptr) { return f(owner, a, b, c, d); }
};
struct Gate {
    OSObject *owner = nullptr;
    void (*tick)(OSObject *) = nullptr;
    unsigned sleeps = 0;
    template<class F> IOReturn runAction(F f, void *a = nullptr, void *b = nullptr, void *c = nullptr, void *d = nullptr)
    {
        return f(owner, a, b, c, d);
    }
    int commandSleep(void *event, int how) { return commandSleep(event, UINT64_MAX, how); }
    int commandSleep(void *, uint64_t, int)
    {
        assert(++sleeps < 100000);
        tick(owner);   // the gate is open: the panel and the work loop go on
        return 0;
    }
    void commandWakeup(void *, bool) {}
};
struct Timer { void wakeAtTime(uint64_t) {} void cancelTimeout() {} };
struct Table { const void *getObject(unsigned) { return nullptr; } void setObject(const void *, const void *) {} };

constexpr unsigned kSwapMainSurface = 0;   // layer 0's surface: the only one here

struct IOMobileFramebufferLegacy : OSObject {
    IOMFBSwapIORequest *current = nullptr, *queue = nullptr, *fence = nullptr;
    IOSurface *displayed = nullptr;   // the layers of the swap completed last
    std::vector<uint32_t> noops;
    virtual ~IOMobileFramebufferLegacy() = default;
    virtual void program() = 0;
    virtual IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool) = 0;
    IOReturn swap_submit(IOMFBSwapRec *rec, IOUserClient *, unsigned int *out)
    {
        const uint32_t id = gopsubmit::diagnosticID(rec, NATIVE_GOP_IOMFB_ABI);
        auto **tail = &queue;
        while (*tail)
            tail = &(*tail)->next;
        *tail = new IOMFBSwapIORequest{id, rec->surface, uint8_t(rec->cursor ? 2 : 1), rec->cursor};
        if (out)
            *out = id;
        program();
        return kIOReturnSuccess;
    }
    bool dropObsoleteSwaps_gated() { return !queue; }
    void dropAbortedSwaps_gated(bool) {}
    void dropDummySwaps_gated() {}
    // The head changes nothing of the displayed layers: completed as if shown, the queue goes on (REA-swaps-never-shown-1225, #2).
    void dropNoOpSwaps_gated()
    {
        if (!queue || queue->cursor || queue->surface != displayed)
            return;
        noops.push_back(queue->id);
        dropSwap_gated(queue, true);
    }
};
// NativeGopDisplay's override calls the family's.
struct FamilyDrop : IOMobileFramebufferLegacy {
    IOReturn dropSwap_gated(IOMFBSwapIORequest *swap, bool) override
    {
        assert(queue == swap && !current);
        queue = swap->next;
        displayed = swap->surface;
        delete swap;
        return kIOReturnSuccess;
    }
    IOReturn swap_complete_gated()
    {
        if (!current->cursor)
            displayed = current->surface;
        delete current;
        current = nullptr;
        return 0;
    }
};
#define IOMobileFramebufferLegacy FamilyDrop

struct NativeGopDisplay : FamilyDrop {
    struct SwapState : gopswap::SwapChainTimeline {
        gopaccount::Accounting accounting;
        gopcompose::InFlight<IOMFBSwapIORequest> flight;
        gopcompose::fliptrace::JobInfo traceDropped;
        bool completingCursor = false, showing = false;
        unsigned submitting = 0;
        uint64_t timeouts = 0;
    } timeline, *fSwapTimeline = &timeline;
    Gate gate, *fModeGate = &gate;
    WorkLoop workLoop, *fModeWorkLoop = &workLoop;
    WorkLoop *getWorkLoop() { return &workLoop; }
    Timer vbl, *fVBL = &vbl;
    Table table;
    Table *getPropertyTable() { return &table; }
    template<class F> void runPropertyAction(F f, OSObject *owner, void *value) { f(owner, value, nullptr, nullptr, nullptr); }
    Table *fModeIDs = &table, *fModeRefresh = &table;
    const void *fModeIDKey = nullptr, *fModeRefreshKey = nullptr;
    void *fGpu = nullptr;
    struct { void reset() {} } fTimedPhase;
    int fPresentationPace = 0;
    bool fExternal = false, fPhysical = false, fModeClosing = false, fModeGateAttached = true, fVblIdle = false, fVblStopped = false,
         fBuiltin = false, fVblankArmed = false, fBacklightCallout = false, fPowerPublished = true, fPowerPublishedOn = true;
    bool softwarePaced() const { return false; }
    void vblankArm(bool) {}
    uint8_t started = 1;
    uint32_t powered = 1, fRefreshHz = 144, fGpuFenceWaitMs = 1000;
    uint64_t fVBLDue = 0, fTimedPeriod = 0, fTimedVblankStamp = 0, fWaitReleased = 0;
    gopsubmit::SubmitTimes fSubmitTimes;
    uint64_t dpGeneration() const { return 1; }
    bool presentationOnline() const { return true; }
    bool tracedPanel() const { return true; }
    void noteDpuActivity() {}
    void swapBrightness(const uint8_t *) {}

    bool swapActive_gated() const;
    void swapChanged_gated(uint32_t = 0);
    bool clean_queue_gated();
    IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool) override;
    IOReturn swap_complete_gated();
    IOReturn waitForSwap_gated(uint32_t, uint32_t, uint64_t);
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *);
    void traceDrop(IOMFBSwapIORequest *);
    void commitDynamicMode(unsigned);

    // The panel: a programmed swap latches this many milliseconds after the one before it.
    unsigned latchMs = 9;
    uint64_t latchAt = 0, serial = 0;
    bool hung = false;
    IOSurface *panel = nullptr;
    std::vector<uint32_t> shown;
    NativeGopDisplay()
    {
        gate.owner = this;
        gate.tick = [](OSObject *o) { static_cast<NativeGopDisplay *>(o)->run(1); };
    }
    void program() override   // swap_begin_gated and admitProgrammed
    {
        while (clean_queue_gated()) {
            auto *swap = queue;
            queue = swap->next;
            swap->next = nullptr;
            if (swap->cursor)
                timeline.markCursorSwap(swap->id);
            if (timeline.flight.empty())
                latchAt = nowNs + latchMs * 1000000ull;
            timeline.flight.push(swap, swap->id, ++serial, nowNs, swap->cursor, 0, 0);
        }
    }
    void run(unsigned ms)
    {
        for (; ms; --ms) {
            nowNs += 1000000;
            if (hung || timeline.flight.empty() || nowNs < latchAt)
                continue;
            const auto front = timeline.flight.front();
            timeline.flight.finish(front.serial, {true, nowNs, nowNs, 0});
            gopcompose::InFlight<IOMFBSwapIORequest>::Entry done;
            assert(timeline.flight.popDone(done));   // completeInFlight, once the new frame has latched
            if (!done.cursor)
                panel = done.swap->surface;
            shown.push_back(done.id);
            current = done.swap;
            timeline.completingCursor = done.cursor;
            assert(!swap_complete_gated());
            timeline.completingCursor = false;
            latchAt = nowNs + latchMs * 1000000ull;
            program();
        }
    }
};

constexpr auto kCurrentSwap = &NativeGopDisplay::current, kSwapQueueFirst = &NativeGopDisplay::queue,
               kFenceQueueFirst = &NativeGopDisplay::fence;
constexpr auto kHardwareStarted = &NativeGopDisplay::started;
constexpr auto kHardwarePowered = &NativeGopDisplay::powered;
constexpr auto kSwapID = &IOMFBSwapIORequest::id;
constexpr auto kSwapNext = &IOMFBSwapIORequest::next;
constexpr auto kSwapLayers = &IOMFBSwapIORequest::layers;
template<class T, class F> T &at(const NativeGopDisplay *d, F field) { return const_cast<NativeGopDisplay *>(d)->*field; }
template<class T, class F> T &at(IOMFBSwapIORequest *s, F field)
{
    if constexpr (requires { s->*field; }) return s->*field;
    else return s->surface;   // kSwapMainSurface
}
static void endScanout(void *, bool) {}
[[maybe_unused]] constexpr auto kFormatAll = &gopcompose::fliptrace::formatAll;   // not used here
