// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host doubles for test_gop_frame_clock.py: one GPU whose jobs take their cycles at the clock A830Dcvs voted, and two displays whose
// worker's wait, frame report and PianoA830's answer are the production text.
#include "A830PowerFakes.h"
#include "A830Fence.h"
#include "A830Irq.h"
#include "A830Profile.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoRing.h"
#include "../../PianoA830/board/PianoGpuInputs.h"
#include "../GopFence.h"
#include "../GopRefresh.h"
#if __has_include("../../include/PianoGpuFrame.h")
#include "../../include/PianoGpuFrame.h"
#endif
#include <cstring>
#include <deque>
#include <iterator>

// A830Sched.h on the simulated clock; the GPU has no interrupt line here, so nothing sleeps.
struct A830Call {};
uint64_t a830Now() { return gEnv.now; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { std::abort(); }
int a830Block() { std::abort(); }
void a830ClearWait() {}
void a830Wakeup(void *) {}
A830Call *a830CallAllocate(A830CallFn, void *) { static A830Call call; return &call; }
bool a830CallEnter(A830Call *) { return true; }
bool a830CallEnterDelayed(A830Call *, uint64_t) { return true; }
bool a830CallCancel(A830Call *) { return true; }
void a830SleepUs(uint32_t) {}
void a830DelayUs(uint32_t) {}
volatile uint64_t adreno830_gap_event_wakes, adreno830_gap_slice_wakes, adreno830_gap_wait_max_us, adreno830_gap_irq_missed,
    native_adreno_fence_notice_us;
extern "C" { NativeAdrenoFrameLedger native_adreno_frame_ledger; }

using IOService = struct PianoA830;
struct OSSymbol {
    const char *text;
    bool isEqualTo(const char *other) const { return !std::strcmp(text, other); }
};
struct PianoA830 {
    IOReturn callPlatformFunction(const OSSymbol *functionName, void *param1);
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
    {
        CHECK(!wait && !p2 && !p3 && !p4);
        return callPlatformFunction(name, p1);
    }
};
[[maybe_unused]] static const OSSymbol gFrameName{"piano-gpu-frame"}, *gGpuFrameSymbol = &gFrameName;
[[maybe_unused]] static bool gFrameTimed;

[[maybe_unused]] static uint64_t mach_absolute_time() { return gEnv.now; }
[[maybe_unused]] static uint64_t refreshAbsoluteTime(uint64_t ns) { return ns; }

struct Job { uint32_t fence; };
struct NativeGopDisplay {
    struct SwapState { uint64_t vsync = 0, acquiredFence = 0; } state, *fSwapTimeline = &state;
    static inline NativeGopDisplay *sDisplays[2];
    IOService *fGpu = nullptr;
    bool fExternal = false, fPlugged = true, fPowerPublished = false, fPowerPublishedOn = false, online = true;
    uint32_t fRefreshHz = 0;
    uint64_t fTimedVblankStamp = 0;
    unsigned lane = 0;
    void (*meanwhile)(NativeGopDisplay &) = nullptr;   // once, inside the next wait
    bool guard = false;                                // the hang guard ends the next wait
    bool presentationOnline() const { return online; }
    void openFenceCursor(const Job &) { ++lane; }
    void closeFenceCursor(bool) { --lane; }
    uint32_t litHz() const;
#if __has_include("../../include/PianoGpuFrame.h")
    PianoGpuFrame beginFrame();
    void endFrame(PianoGpuFrame &frame, uint32_t fence);
#endif
    gopfence::Acquire waitJobFence(const Job &job, bool ordinary, uint64_t acquireStarted);
    gopfence::Acquire waitProducerFence(const Job &job, bool ordinary, uint64_t acquireStarted);
};
