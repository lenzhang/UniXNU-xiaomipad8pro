// SPDX-License-Identifier: GPL-2.0-or-later
#include "../GopFence.h"
#include "../../include/PianoDisplayProducer.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>

using IOReturn = int;
using event_t = void *;
using pianodisplay::FenceWake;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnTimeout = 1, kIOReturnUnsupported = 2;
constexpr int THREAD_UNINT = 0, TIMEOUT_URGENCY_SYS_CRITICAL = 1, TIMEOUT_URGENCY_LEEWAY = 2, THREAD_WAITING = 3;
constexpr auto THREAD_CONTINUE_NULL = nullptr;
static uint64_t now;
static unsigned pollSleeps;
static uint64_t gGpuWatchWakes, gGpuWatchTimeouts, gGpuFencePollTicks;

static uint64_t mach_absolute_time() { return now; }
static void absolutetime_to_nanoseconds(uint64_t time, uint64_t *ns) { *ns = time; }
static void IOSleep(unsigned ms) { now += uint64_t(ms) * gopfence::kPollNs; ++pollSleeps; }
static int assert_wait_timeout_with_leeway(event_t, int, int, uint32_t ns, int, int)
{
    now += ns;
    ++pollSleeps;
    return THREAD_WAITING;
}
static void thread_block(decltype(THREAD_CONTINUE_NULL)) {}
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}

struct IOService {
    uint64_t completesAt;
    bool irq = true, watch = true, event = true;
    unsigned watches = 0, events = 0;
    uint64_t longestSlice = 0;
    uint64_t olderAt = 0;                   // an older job of another program, on another ring
    unsigned jobLooks = 0;
    uint64_t silentFrom = UINT64_MAX;       // a recovery: no answers about jobs from here on

    IOReturn callPlatformFunction(const char *name, bool, void *arg1, void *arg2, void *arg3, void *)
    {
        if (std::strcmp(name, "fences") == 0) {
            *static_cast<uint32_t *>(arg1) = 7;
            *static_cast<uint32_t *>(arg2) = now >= completesAt ? 7 : 6;
            return kIOReturnSuccess;
        }
        if (std::strcmp(name, "native-adreno-job-over") == 0) {
            ++jobLooks;
            if (now >= silentFrom)
                return kIOReturnUnsupported;
            assert(*static_cast<uint64_t *>(arg1) == 7);
            *static_cast<bool *>(arg2) = now >= completesAt;
            return kIOReturnSuccess;
        }
        const bool targeted = std::strcmp(name, "native-adreno-display-fence-watch") == 0;
        if (!targeted)
            assert(std::strcmp(name, "event") == 0);
        if (!arg1)
            return event ? kIOReturnSuccess : kIOReturnUnsupported;
        assert(*static_cast<uint32_t *>(arg1) == 7);
        if (targeted)
            ++watches;
        else
            ++events;
        if (!(targeted ? watch : event))
            return kIOReturnUnsupported;
        const uint64_t slice = *static_cast<uint64_t *>(arg2);
        longestSlice = std::max(longestSlice, slice);
        if (irq && completesAt < now + slice) {
            now = completesAt;
            if (arg3)
                *static_cast<FenceWake *>(arg3) = FenceWake::Event;
            return kIOReturnSuccess;
        }
        now += slice;
        if (now < completesAt)
            return kIOReturnTimeout;
        if (arg3)
            *static_cast<FenceWake *>(arg3) = FenceWake::Slice;
        return kIOReturnSuccess;
    }
};

struct NativeGopDisplay {
    IOService *fGpu;
    uint32_t fGpuFencePollMode = gopfence::Deadline, fGpuFenceWaitMs = 1000;
    bool fExternal = false;
    const char *fGpuFenceSymbol = "fences", *fGpuFenceEventSymbol = "event";
    void *fCopyLock = nullptr;
    struct FencePollTiming {
        uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0;
    } fFencePollTiming[2]{};
    uint64_t fGpuWaits = 0, fGpuWaitNs = 0, fGpuWaitMaxNs = 0, fGpuTimeouts = 0, fGpuEventWakes = 0, fGpuSliceWakes = 0;
    bool readGpuFenceSequence(uint64_t *issued, uint64_t *retired)   // as native_adreno_fence_sequence answers
    {
        const bool older = now >= fGpu->olderAt, done = now >= fGpu->completesAt;
        *issued = 7;
        *retired = !older ? 5 : done ? 7 : 6;
        return true;
    }
    uint64_t cursorWaitSlice(uint64_t &) { return UINT64_MAX; }
    bool waitGpuFence(uint64_t sequence, bool *answered, uint64_t acquireStarted, bool exact = false, uint64_t limitNs = 0, bool alone = false);
};

int main()
{
    constexpr uint64_t ms = gopfence::kPollNs;
    unsigned failures = 0;
    const auto check = [&](bool condition, const char *description) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", description);
            ++failures;
        }
    };
    const auto run = [&](IOService &gpu) {
        now = pollSleeps = 0;
        gGpuWatchWakes = gGpuWatchTimeouts = gGpuFencePollTicks = 0;
        NativeGopDisplay display{&gpu};
        bool answered = false;
        check(display.waitGpuFence(7, &answered, mach_absolute_time()) && answered, "worker observes the fence retirement");
        return display;
    };

    IOService watched{3 * ms + ms / 4};
    const auto irq = run(watched);
    check(watched.watches == 1 && watched.longestSlice == gopfence::kWatchSafetyNs,
          "a multi-millisecond fence needs one watch and no periodic alarm");
    check(now == watched.completesAt && pollSleeps == 0 && watched.events == 0, "IRQ releases the worker immediately");
    check(irq.fGpuEventWakes == 1 && irq.fGpuSliceWakes == 0 &&
          gGpuWatchWakes == 1 && gGpuWatchTimeouts == 0 && gGpuFencePollTicks == 0, "only the completion wake counts");

    IOService missed{ms / 4, false};
    const auto fallback = run(missed);
    check(now == gopfence::kWatchSafetyNs && fallback.fGpuEventWakes == 0 && fallback.fGpuSliceWakes == 1 &&
          missed.watches == 1 && gGpuWatchTimeouts == 1 && gGpuFencePollTicks == 0,
          "one safety alarm finds and counts a missed IRQ");

    IOService slow{gopfence::kWatchSafetyNs + 2 * ms, false};
    const auto recovered = run(slow);
    check(now == slow.completesAt && slow.watches == 1 && gGpuWatchTimeouts == 1 &&
          pollSleeps == 2 && gGpuFencePollTicks == 2 && recovered.fGpuSliceWakes == 1,
          "after the single safety alarm, a still-pending fence takes the polling fallback");

    IOService shared{2 * ms + ms / 4, true, false};
    const auto sharedIrq = run(shared);
    check(shared.watches == 1 && shared.events == 3 && now == shared.completesAt && pollSleeps == 0 &&
          sharedIrq.fGpuEventWakes == 1 && sharedIrq.fGpuSliceWakes == 0, "shared event takes over when the watch is refused");

    IOService legacy{ms / 4, false, false, false};
    const auto polled = run(legacy);
    check(now == ms && pollSleeps == 1 && polled.fGpuEventWakes == 0 && polled.fGpuSliceWakes == 1,
          "older providers retain the poll fallback");

    IOService ready{0};
    const auto already = run(ready);
    check(now == 0 && ready.watches == 0 && already.fGpuEventWakes == 0 && already.fGpuSliceWakes == 0,
          "already retired fences need no wake");

    IOService pending{2 * ms};
    now = 0;
    NativeGopDisplay guarded{&pending};
    guarded.fGpuFenceWaitMs = 1;
    bool answered = false;
    check(!guarded.waitGpuFence(7, &answered, mach_absolute_time()) && answered && now == ms && guarded.fGpuTimeouts == 1 &&
          guarded.fGpuEventWakes == 0 && guarded.fGpuSliceWakes == 0, "hang guard does not count an unfinished fence as retired");

    /* A lease's own, shorter limit (waitDirectLease): its end is no hang, and the cause of a wake is told as ever. */
    IOService leased{2 * ms};
    now = 0;
    NativeGopDisplay limited{&leased};
    limited.fGpuFenceWaitMs = 1000;
    check(!limited.waitGpuFence(7, &answered, mach_absolute_time(), false, ms) && answered && now == ms && !limited.fGpuTimeouts &&
          limited.fGpuWaits == 1, "a caller's limit ends the wait and is not the hang guard's");
    check(limited.waitGpuFence(7, &answered, mach_absolute_time(), false, 5 * ms) && answered && now < 3 * ms && !limited.fGpuTimeouts,
          "and a fence within it is seen");

    IOService secondFence{2 * ms};
    now = ms / 2;
    NativeGopDisplay sharedGuard{&secondFence};
    sharedGuard.fGpuFenceWaitMs = 1;
    check(!sharedGuard.waitGpuFence(7, &answered, 0) && answered && now == ms && sharedGuard.fGpuWaitNs == ms / 2,
          "a fallback wait gets the remaining budget and records only its own wait");

    for (const bool targeted : {true, false}) {
        constexpr uint64_t edge = 8333000;
        IOService onTime{1100000, true, targeted, false};
        now = 700000;
        NativeGopDisplay merged{&onTime};
        check(merged.waitGpuFence(7, &answered, now) && answered && now >= onTime.completesAt,
              "a merged frame waits for the producer");

        IOService slow{edge * 2 + 100000, true, targeted, false};
        now = 700000;
        gGpuWatchTimeouts = 0;
        NativeGopDisplay pair{&slow};
        pair.fGpuFencePollMode = gopfence::Legacy;
        check(pair.waitGpuFence(7, &answered, now) && answered && now >= slow.completesAt,
              "the pair stays together beyond two edges");
        check(slow.watches == 1 && gGpuWatchTimeouts == unsigned(targeted),
              "the original 16 ms watch expires once without a cursor re-arm");

        IOService second{3 * edge, true, targeted, false};
        now = 700000;
        NativeGopDisplay later{&second};
        later.fGpuFenceWaitMs = 10;
        check(!later.waitGpuFence(7, &answered, 200000) && answered &&
              now == 200000 + 10 * ms && later.fGpuTimeouts == 1,
              "a second wait shares the original guard");
    }
    // The frame is over in front of another program's 200 ms, which may be drawing the same page: its flip waits for both.
    {
        IOService rings{2 * ms};
        rings.olderAt = 200 * ms;
        now = pollSleeps = 0;
        NativeGopDisplay display{&rings};
        check(display.waitGpuFence(7, &answered, now, true) && answered && now >= 200 * ms,
              "a flip waits for the older job on another ring");
        // The event says "over" at once from then on: the worker sleeps between two looks at the older job.
        check(pollSleeps >= 190 && pollSleeps <= 200, "a wait for an older job on another ring sleeps");
    }
    // The same rings for a lease's blocker, asked for by itself: the older program is not waited for.
    for (const bool irq : {true, false}) {
        IOService rings{2 * ms, irq};
        rings.olderAt = 200 * ms;
        now = pollSleeps = 0;
        NativeGopDisplay display{&rings};
        check(display.waitGpuFence(7, &answered, now, false, 20 * ms, true) && answered && now >= 2 * ms && now <= 17 * ms && rings.jobLooks,
              "a wait for one job ends with that job");
        check(!display.fGpuTimeouts, "and is no hang");
    }
    {
        IOService rings{30 * ms};
        now = 0;
        NativeGopDisplay display{&rings};
        check(!display.waitGpuFence(7, &answered, 0, false, 20 * ms, true) && answered && now == 20 * ms, "nor does it pass the limit");
        // What is left of a frame's limit after an earlier wait, not a new one.
        now = 15 * ms;
        check(!display.waitGpuFence(7, &answered, 0, false, 20 * ms, true) && now == 20 * ms, "nor begin it again");
    }
    {
        IOService rings{5 * ms, false, false, false};
        rings.silentFrom = 2 * ms;
        now = 0;
        NativeGopDisplay display{&rings};
        check(!display.waitGpuFence(7, &answered, 0, false, 20 * ms, true) && now < 4 * ms, "a recovery ends it without a yes");
    }
    if (!failures)
        std::puts("GOP fence wait: 20 cases passed");
    return failures ? 1 : 0;
}
