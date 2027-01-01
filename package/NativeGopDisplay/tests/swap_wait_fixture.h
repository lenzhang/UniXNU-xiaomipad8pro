// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopInFlight.h"
#include "../GopSwapAccounting.h"

#include "../GopDisplayHold.h"
#include "../GopFrameInfo.h"
#include "../GopFrameTrace.h"
#include "../GopSubmitDiagnostics.h"
#include "../GopSwapInfo.h"
#include "../GopSwapTickets.h"
#include "../GopTimedPresent.h"
#include "../SwapChainTimeline.h"
#include "iosurface_memory_fixture.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <type_traits>
#include <vector>

#define NATIVE_GOP_IOMFB_ABI 2

struct IOMobileFramebufferUserClient;
class OSObject {
public:
    unsigned requestReleases = 0;
    void release() { ++requestReleases; }
};
constexpr unsigned kSwapLayerCount = 4;   // gopcompose::kLayers
struct IOFence : OSObject { unsigned completions = 0; };
// An IOSurface as the family's surface_unmap treats it: each call takes back one wiring and one device lock.
struct IOSurface : OSObject {
    IOMemoryDescriptor memory;
    int deviceLocks = 0;
};
static IOReturn ioFenceComplete(OSObject *fence, IOReturn result)
{
    assert(!result);
    ++static_cast<IOFence *>(fence)->completions;
    return result;
}
struct IOMFBSwapIORequest : OSObject {
    explicit IOMFBSwapIORequest(uint32_t id) : id(id) {}
    uint32_t id;
    uint32_t dropReasons = 0;
    uint64_t requested = 0;
    uint32_t sequence = 0;
    IOMFBSwapIORequest *next = nullptr;
    unsigned surfaceReleases = 0;
    bool aborted = false;
    uint64_t submittedAt = 0;
    uint32_t layers = 1, fenceReady = 1;
    IOSurface *surface[kSwapLayerCount] = {};
    OSObject *layerFence[kSwapLayerCount] = {};
};
struct SwapInfoBlob;
struct IOMFBSwapIORequestHeadName;
using IOMFBSwapCompletionState = unsigned;
constexpr int kIOReturnTimeout=-3, kIOReturnAborted=-4, THREAD_INTERRUPTED=2, THREAD_ABORTSAFE=1;
static uint64_t nowAbs;
static const void *current_thread() { return &nowAbs; }
static uint64_t continuousOffset;
static uint64_t mach_absolute_time() {return nowAbs;}
static uint64_t mach_continuous_time() { return nowAbs + continuousOffset; }
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *v){*v=n;}
static void absolutetime_to_nanoseconds(uint64_t n,uint64_t *v){*v=n;}
static uint64_t refreshAbsoluteTime(uint64_t n){return n;}
namespace goprefresh {static uint64_t periodNs(unsigned hz) {return 1000000000u/hz;}}
struct Timer {void wakeAtTime(uint64_t){}};
struct Gate {
    OSObject *owner;
    void (*onSleep)(OSObject *)=nullptr;
    int sleeps=0,wakes=0;
    bool interrupt=false;
    uint64_t deadline=0;
    template<class F> int runAction(F f,void *a,void *b,void *c){return f(owner,a,b,c,nullptr);}
    int commandSleep(void *event, int how) { return commandSleep(event, UINT64_MAX, how); }
    int commandSleep(void *,uint64_t until,int) {
        if(sleeps++)assert(deadline==until);
        deadline=until;
        nowAbs+=1000000;
        if(onSleep)onSleep(owner);
        return interrupt?THREAD_INTERRUPTED:0;
    }
    void commandWakeup(void *,bool){++wakes;}
};

static constexpr IOReturn kIOReturnBusy = -1;
static constexpr IOReturn kIOReturnOffline = -2;
static constexpr IOReturn kIOReturnUnsupported = -5, kIOReturnNotReady = -6;

#define GOPLOG(...) ((void)0)

struct IOMobileFramebufferLegacy : OSObject {
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *, unsigned);
    IOReturn swap_complete_gated();
    IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool shown);
    IOReturn familyResult = kIOReturnBusy;
    virtual IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int)
    {
        return familyResult;
    }
};

struct NativeGopDisplay : IOMobileFramebufferLegacy {
    uint32_t lastCompleted = 0;
    bool online = true;
    struct SwapState : gopswap::SwapChainTimeline {
        gopaccount::Accounting accounting;
        gopcompose::InFlight<IOMFBSwapIORequest> flight;
        bool completingCursor = false, showing = false;
        unsigned submitting = 0;
        uint64_t timeouts = 0;
        struct {
            uint64_t taken = 0, idle = 0, lt2 = 0;
            unsigned left = 0;
        } completionVbl;
        struct {
            uint32_t swapID = 0;
            uint64_t expired = 0, deferrals = 0, deferredSwaps = 0, unticketed = 0;
        } hold;
    } timeline;
    SwapState *fSwapTimeline=&timeline;
    Gate gate{this}, *fModeGate=&gate;
    bool fExternal=false,fModeClosing=false,fModeGateAttached=true,fVblIdle=false,fVblStopped=false;
    bool fPhysical=false,fPowerPublished=true,fPowerPublishedOn=true,fVblankArmed=false;
    bool vblankReady() const { return false; }
    void vblankArm(bool armed) { fVblankArmed = armed; }
    uint32_t powered=1,fRefreshHz=120;
    uint8_t started=1;
    Timer *fVBL=nullptr;
    uint64_t fVBLDue=0;
    IOMFBSwapIORequest *current=nullptr,*queue=nullptr,*fence=nullptr;
    bool swapActive_gated() const;
    void swapChanged_gated(uint32_t=0);
    void swapEdge_gated(uint64_t);
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *,unsigned);
    IOReturn swap_complete_gated();
    IOReturn waitForSwap_gated(uint32_t,uint32_t,uint64_t);
    uint64_t fWaitReleased = 0;

    bool presentationOnline() const { return online; }
    void noteDpuActivity() {}
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn waitForSwap(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int);
    bool tracedPanel() const { return !fExternal && !fPhysical; }

    uint32_t fGpuFenceWaitMs = 1;
    uint64_t fDropped = 0;
    gopsubmit::SubmitTimes fSubmitTimes;
    gopticket::Table fTickets{};
    unsigned fenceReads = 0;
    uint64_t ticketNowUs() const { return nowAbs / 1000; }
    bool gpuFence(uint32_t *sequence, void *) { ++fenceReads; *sequence = 42; return true; }
    bool fFrameInfoMode = false, fRelbufInfo = false;
    IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;
    gopframeinfo::Pending fFrameInfoPending;
    gopframeinfo::Stats fFrameInfoStats;
    struct SwapInfo { uint32_t id; uint64_t words[5]; };
    gopswapinfo::Ring<SwapInfo, 4> fSwapInfo;
    uint64_t familyTime = 0;
    uint32_t shownID = 0;
    struct Release { uint32_t id; uint64_t firstTime, secondTime; };
    std::vector<Release> releases;
    std::vector<SwapInfo> presented;
    void familyComplete(bool shown);
    void clear_up_swap_queue_gated();
    IOReturn dropSwap_gated(IOMFBSwapIORequest *, bool shown);
    void releaseUnshownLayers(IOMFBSwapIORequest *);
    void observeTickets();
    void traceDrop(IOMFBSwapIORequest *) {}
    bool cursorHoldIndependent(IOMFBSwapIORequest *) const { return false; }   // ordinary desktop requests in this fixture
    void dropHeldSwap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *);
    void dropFailedSwaps_gated(const gophold::Failure &);
    gophold::Verdict holdDefers(IOMFBSwapIORequest *);
    void completeDisplaySwap_gated(IOMFBSwapIORequest *);
    void flushSwapInfo_gated();
    IOReturn notify_swap_done_gated(unsigned int, SwapInfoBlob *, unsigned int *, unsigned int);
};

constexpr auto kCurrentSwap=&NativeGopDisplay::current,kSwapQueueFirst=&NativeGopDisplay::queue,kFenceQueueFirst=&NativeGopDisplay::fence;
constexpr auto kHardwareStarted=&NativeGopDisplay::started;
constexpr auto kHardwarePowered=&NativeGopDisplay::powered;
constexpr auto kSwapID=&IOMFBSwapIORequest::id;
constexpr auto kSwapNext = &IOMFBSwapIORequest::next;
[[maybe_unused]] constexpr auto kSwapSubmittedAt = &IOMFBSwapIORequest::submittedAt;
constexpr auto kSwapLayers = &IOMFBSwapIORequest::layers, kSwapFenceReady = &IOMFBSwapIORequest::fenceReady;
constexpr auto kSwapDropReasons = &IOMFBSwapIORequest::dropReasons;
constexpr auto kSwapInfoA = &IOMFBSwapIORequest::requested;
constexpr auto kSwapInfoTime = &NativeGopDisplay::familyTime;
constexpr auto kSwapInfoB = &IOMFBSwapIORequest::sequence;
constexpr size_t kSwapMainSurface = 0, kSwapLayerFences = 8 * kSwapLayerCount;
template<class T> T &at(IOMFBSwapIORequest *s,T IOMFBSwapIORequest::*field){return s->*field;}
template <class T>
T &at(IOMFBSwapIORequest *swap, size_t offset)
{
    if constexpr (std::is_same_v<T, IOSurface *>)
        return swap->surface[(offset - kSwapMainSurface) / 8];
    else
        return swap->layerFence[(offset - kSwapLayerFences) / 8];
}

template <typename T>
T &at(NativeGopDisplay *display, T NativeGopDisplay::*field)
{
    return display->*field;
}

namespace gophold {
static Table holds;
static Verdict check(uint64_t submittedAt, Time now, uint64_t guard, uint32_t swapID)
{
    return holds.check(submittedAt, now, guard, swapID);
}
}

namespace gopswapinfo {
template <unsigned> bool held(NativeGopDisplay *) { return false; }
}
static struct { uint64_t held, dropped, flushed, dispatched; } gSwapInfoStats;
static void iomfbSwapInfoDispatch(NativeGopDisplay *display, NativeGopDisplay::SwapInfo *info)
{
    display->presented.push_back(*info);
}
static void iomfbRelbufInfoDispatch(NativeGopDisplay *display, uint32_t id, uint64_t first, uint64_t second)
{
    display->releases.push_back({id, first, second});
}

inline void NativeGopDisplay::familyComplete(bool shown)
{
    assert(current);
    // mac17j swap_complete_gated(bool): notification, then presentation or surface cleanup, then completed ID.
    notify_swap_done_gated(current->id, nullptr, nullptr, 0);
    if (shown)
        shownID = current->id;
    for (unsigned i = 0; !shown && i < kSwapLayerCount; ++i) {   // surface_complete, then surface_unmap with no DMA command
        auto *&surface = current->surface[i];
        if (!(current->layers >> i & 1) || !surface)
            continue;
        if (auto *&fence = current->layerFence[i]) {
            ioFenceComplete(fence, 0);
            fence->release();
            fence = nullptr;
        }
        if (surface->memory.wiring.wired)   // XNU ignores a complete() too many, in silence
            surface->memory.complete();
        --surface->deviceLocks;
        surface->release();
        surface = nullptr;
    }
    ++current->surfaceReleases;
    if (current->dropReasons == 0 || current->dropReasons == 15)
        lastCompleted = current->id;
    current->release();
    current = nullptr;
}

inline IOReturn IOMobileFramebufferLegacy::dropSwap_gated(IOMFBSwapIORequest *swap, bool shown)
{
    auto *display = static_cast<NativeGopDisplay *>(this);
    assert(display->queue == swap && !display->current);
    display->current = swap;
    display->queue = swap->next;
    display->familyComplete(shown);
    return kIOReturnSuccess;
}

// The external display's swap_wait still runs the family's: after 5 s without a wakeup it clears the queue up by itself.
inline void NativeGopDisplay::clear_up_swap_queue_gated()
{
    while (queue) {
        current = queue;
        queue = queue->next;
        familyComplete(false);
    }
}

inline IOReturn IOMobileFramebufferLegacy::swap_complete_gated()
{
    auto *display = static_cast<NativeGopDisplay *>(this);
    if (display->current && display->fFrameInfoMode)
        display->familyComplete(true);
    display->current = nullptr;
    return 0x318001ea;   // the leftover of the family's last trace call, not a status (REA-swap-complete-return-1224.md)
}

// Every path of the family's function that returns has aborted the swap: aborted flag, surfaces released, unlinked from the given
// queue, or from whichever queue holds it. The current swap is in neither queue and stays current. The return register holds the
// low word of the owning client's pointer (REA-audit-family-returns-1224.md N2).
inline IOReturn IOMobileFramebufferLegacy::abort_swap_gated(IOMFBSwapIORequest *swap, IOMFBSwapIORequestHeadName *head,
                                                           unsigned state)
{
    auto *display = static_cast<NativeGopDisplay *>(this);
    IOMFBSwapIORequest **const queues[] = {&display->fence, &display->queue};
    assert(state == 8 || state == 6);   // 6: swap_expiration_timeout_gated
    swap->aborted = true;
    ++swap->surfaceReleases;
    bool unlinked = false;
    for (auto **link : queues) {
        if (head && head != reinterpret_cast<IOMFBSwapIORequestHeadName *>(link))
            continue;
        while (*link && *link != swap)
            link = &(*link)->next;
        if (*link) {
            *link = swap->next;
            unlinked = true;
            break;
        }
    }
    assert(unlinked || !head);
    return 0x4c1a2e80;
}
