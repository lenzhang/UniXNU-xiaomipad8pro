// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_swap_timeline_host.cpp -o /tmp/gop_swap_timeline_host && /tmp/gop_swap_timeline_host
#include "SwapChainTimeline.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace gopswap;

constexpr uint64_t kVblank120HzNs = 8333333ULL;

void testTripleBuffered120Hz()
{
    SwapChainTimeline tl;
    uint32_t drawableSwap[3] = {0, 0, 0};

    const uint32_t skyLightOptions[] = {
        kSwapWaitBufferReleased,
        kSwapWaitNonBlocking | kSwapWaitBufferReleased,
        kSwapWaitCompleted,
        kSwapWaitNonBlocking | kSwapWaitCompleted,
        kSwapWaitAllCompleted,
        kSwapWaitNonBlocking | kSwapWaitAllCompleted,
        kSwapWaitForVblank,
        kSwapWaitNonBlocking | kSwapWaitForVblank,
        kSwapWaitForVblank | kSwapWaitCompleted,
        kSwapWaitNonBlocking | kSwapWaitForVblank | kSwapWaitAllCompleted,
    };

    uint64_t nowNs = 100000000ULL;
    for (uint32_t frame = 1; frame <= 1200; ++frame) {
        const uint32_t slot = frame % 3u;
        const uint32_t prevSwapOnSlot = drawableSwap[slot];

        if (prevSwapOnSlot != 0) {
            for (uint32_t opt : skyLightOptions) {
                const auto d = tl.evaluate(prevSwapOnSlot, opt, 0, tl.vblankCount, /*queueActive=*/true);
                CHECK(d.verdict == WaitVerdict::CompleteNow);
            }
        }

        tl.noteSubmit(frame);
        drawableSwap[slot] = frame;

        for (uint32_t baseMode : {kSwapWaitBufferReleased, kSwapWaitCompleted, kSwapWaitAllCompleted, kSwapWaitForVblank}) {
            const auto nb = tl.evaluate(frame, kSwapWaitNonBlocking | baseMode, 0, tl.vblankCount, /*queueActive=*/true);
            CHECK(nb.verdict == WaitVerdict::NonBlockingBusy);

            const auto blk = tl.evaluate(frame, baseMode, 0, tl.vblankCount, /*queueActive=*/true);
            CHECK(blk.verdict == WaitVerdict::BlockForRetirement);
            CHECK(blk.waitBudgetNs == kMaxInFlightWaitNs);
        }

        if (tl.hasCompleted) {
            for (uint32_t opt : skyLightOptions) {
                const auto latestDone = tl.evaluate(tl.completedSwapID, opt, 0, tl.vblankCount, /*queueActive=*/true);
                CHECK(latestDone.verdict == WaitVerdict::CompleteNow);
            }
        }

        nowNs += kVblank120HzNs;
        tl.noteVblank(frame, nowNs);
        if (frame >= 2) {
            tl.noteComplete(frame - 1, nowNs);
            CHECK(tl.lastVblankTimestampNs == nowNs);
            CHECK(tl.vblankCount == frame);
        }
    }

    nowNs += kVblank120HzNs;
    tl.noteVblank(1201, nowNs);
    tl.noteComplete(1200, nowNs);
    for (uint32_t opt : skyLightOptions) {
        const auto d = tl.evaluate(1200, opt, 0, tl.vblankCount - 1, /*queueActive=*/false);
        CHECK(d.verdict == WaitVerdict::CompleteNow);
    }
}

void testWraparoundAndRollback()
{
    SwapChainTimeline tl;
    const uint32_t seq[] = {0xfffffffdu, 0xfffffffeu, 0xffffffffu, 1u, 2u, 3u};

    tl.noteSubmit(seq[0]);
    tl.noteComplete(seq[0], 1000ULL);
    tl.noteSubmit(seq[1]);
    tl.noteComplete(seq[1], 2000ULL);
    tl.noteSubmit(seq[2]);
    tl.noteSubmit(seq[3]);

    CHECK(tl.evaluate(0xfffffffdu, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0xfffffffeu, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0xffffffffu, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(1u, kSwapWaitCompleted, 100, 0, true).verdict == WaitVerdict::BlockForRetirement);

    tl.noteComplete(1u, 3000ULL);
    for (uint32_t retired : {0xfffffffdu, 0xfffffffeu, 0xffffffffu, 1u}) {
        const auto d = tl.evaluate(retired, kSwapWaitNonBlocking | kSwapWaitForVblank, 0, 0, false);
        CHECK(d.verdict == WaitVerdict::CompleteNow);
    }

    CHECK(tl.evaluate(2u, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);

    const uint32_t prevSub = tl.submittedSwapID;
    const bool prevHad = tl.hasSubmitted;
    tl.noteSubmit(seq[4]);
    CHECK(tl.submittedSwapID == 2u);
    tl.rollbackSubmit(seq[4], prevSub, prevHad);
    CHECK(tl.submittedSwapID == 1u);

    tl.noteSubmit(seq[4]);
    tl.noteSubmit(seq[5]);
    tl.rollbackSubmit(seq[4], 1u, true);
    CHECK(tl.submittedSwapID == 3u);
}

void testAbortSwapAndDrainedQueueReconciliation()
{
    // An aborted swap was never shown: it retires only when a later swap is shown (completedSwapID passes it) or when nothing is
    // left in flight (the idle answer). It never retires at the abort itself (ANALYSIS-display-hold-fix-1214).
    SwapChainTimeline tl;
    tl.noteSubmit(10u);
    tl.noteComplete(10u, 10000ULL);
    tl.noteSubmit(11u);
    tl.noteSubmit(12u);
    tl.noteSubmit(13u);

    // 1. Abort middle swap (12) while 11 (in kCurrentSwap) and 13 (in kFenceQueueFirst) remain active: 12 stays in flight.
    tl.onAbortSwap(12u);
    CHECK(tl.isAborted(12u) && tl.completedSwapID == 10u);
    CHECK(tl.evaluate(12u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(12u, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    // 11 latches: 12 is still not passed (nothing after it was shown yet).
    tl.noteComplete(11u, 18333ULL);
    CHECK(tl.evaluate(12u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    // 13, the swap that superseded 12, latches: 12 retires (a later frame is on the screen), and the abort record goes.
    tl.noteComplete(13u, 26666ULL);
    CHECK(tl.evaluate(12u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(!tl.isAborted(12u));

    // 2. Abort the newest swap (15) while 14 remains active: 15 waits for the queue to go idle (14 retires, nothing follows).
    tl.noteSubmit(14u);
    tl.noteSubmit(15u);
    tl.onAbortSwap(15u);
    CHECK(tl.evaluate(15u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    tl.noteComplete(14u, 35000ULL);
    CHECK(tl.evaluate(15u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, /*queueActive=*/false).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.completedSwapID == 14u);   // the idle answer retires nothing as shown

    // 3. Abort the last remaining swap, draining all queues: every wait, incl. swap_wait(0, AllCompleted), succeeds at once.
    tl.noteSubmit(16u);
    tl.onAbortSwap(16u);
    CHECK(tl.evaluate(16u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitAllCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.completedSwapID == 14u);

    // 4. An untracked queue drop left submittedSwapID > completedSwapID: !queueActive still prevents a permanent Busy.
    tl.noteSubmit(20u);
    CHECK(tl.evaluate(20u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, /*queueActive=*/false).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, /*queueActive=*/false).verdict ==
          WaitVerdict::CompleteNow);
    // A later submission makes the queue active again: the dropped IDs below it wait for its latch (bounded), not "shown" now.
    tl.noteSubmit(21u);
    const auto d = tl.evaluate(20u, kSwapWaitCompleted, 0, 0, true);
    CHECK(d.verdict == WaitVerdict::BlockForRetirement && d.waitBudgetNs == kMaxInFlightWaitNs);
    tl.noteComplete(21u, 50000ULL);
    CHECK(tl.evaluate(20u, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);

    // Before the first completion: an aborted tail swap is in flight while 41 is, and retires when the queue is idle.
    SwapChainTimeline fresh;
    fresh.noteSubmit(41);
    fresh.noteSubmit(42);
    fresh.onAbortSwap(42);
    CHECK(!fresh.hasCompleted);
    CHECK(fresh.evaluate(42, kSwapWaitNonBlocking, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(fresh.evaluate(41, kSwapWaitNonBlocking, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    fresh.noteSubmit(43);
    CHECK(fresh.isAborted(42) && fresh.evaluate(42, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);
    CHECK(fresh.evaluate(43, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);
    fresh.noteComplete(43, 1000ULL);
    CHECK(fresh.evaluate(42, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(fresh.evaluate(41, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);

    // An abort of an already retired ID is not recorded.
    fresh.onAbortSwap(40);
    CHECK(!fresh.isAborted(40));

    // 5. Wraparound abort at the UINT32_MAX -> 1 boundary.
    tl.reset();
    tl.noteSubmit(0xffffffffu);
    tl.noteComplete(0xffffffffu, 20000ULL);
    tl.noteSubmit(1u);
    tl.noteSubmit(2u);
    tl.onAbortSwap(1u);   // oldest in flight across the wrap: not retired
    CHECK(tl.completedSwapID == 0xffffffffu);
    CHECK(tl.evaluate(1u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    tl.noteComplete(2u, 28333ULL);
    CHECK(tl.completedSwapID == 2u);
    CHECK(tl.evaluate(1u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(2u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
}

void testOptionsAndBudgetBounds()
{
    SwapChainTimeline tl;
    tl.noteSubmit(10u);
    tl.noteComplete(9u, 50000ULL);

    for (uint32_t opt : {kSwapWaitPowerOn, kSwapWaitPowerOff,
                         kSwapWaitNonBlocking | kSwapWaitPowerOn,
                         kSwapWaitNonBlocking | kSwapWaitPowerOff}) {
        CHECK(tl.evaluate(0u, opt, 5000, 0, true).verdict == WaitVerdict::DelegatePowerState);
        CHECK(tl.evaluate(10u, opt, 5000, 0, true).verdict == WaitVerdict::DelegatePowerState);
    }

    const auto dDefault = tl.evaluate(10u, kSwapWaitCompleted, 0, 0, true);
    CHECK(dDefault.verdict == WaitVerdict::BlockForRetirement && dDefault.waitBudgetNs == 25000000ULL);

    const auto dLong = tl.evaluate(10u, kSwapWaitCompleted, 5000, 0, true);
    CHECK(dLong.verdict == WaitVerdict::BlockForRetirement && dLong.waitBudgetNs == 25000000ULL);

    const auto dShort = tl.evaluate(10u, kSwapWaitCompleted, 8, 0, true);
    CHECK(dShort.verdict == WaitVerdict::BlockForRetirement && dShort.waitBudgetNs == 8000000ULL);

    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(0u, kSwapWaitAllCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);

    const uint64_t entryVbl = tl.vblankCount;
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 0, entryVbl, false).verdict == WaitVerdict::BlockForRetirement);
    tl.noteVblank(1, 58333333ULL);
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 0, entryVbl, false).verdict == WaitVerdict::CompleteNow);

    tl.noteComplete(10u, 58333333ULL);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, entryVbl, false).verdict ==
          WaitVerdict::CompleteNow);
}

void testConcurrentInFlightWakeup()
{
    std::mutex lock;
    std::condition_variable cv;
    SwapChainTimeline tl;
    bool queueActive = true;

    tl.noteVblank(100, 800000000ULL);
    tl.noteComplete(40u, 800000000ULL);
    tl.noteSubmit(41u);
    tl.noteSubmit(42u);

    uint64_t observedVblank = 0;
    uint64_t observedTsNs = 0;
    // The poster follows the waiter instead of sleeping: each event is posted only once the waiter is blocked in its wait
    // (blocks counts those), so no fixed sleep has to fit inside the 25 ms in-flight budget. On a loaded host two 2 ms sleeps
    // took longer than that (timer coalescing) and the KC lane failed 6 of 10 runs on 12-15 with observedVblank 0.
    std::condition_variable blockedCv;
    unsigned blocks = 0;
    bool waiterDone = false;

    std::thread waiter([&] {
        std::unique_lock<std::mutex> g(lock);
        const uint64_t entryVbl = tl.vblankCount;
        std::chrono::steady_clock::time_point deadline;
        bool hasDeadline = false;
        for (;;) {
            const auto decision = tl.evaluate(42u, kSwapWaitForVblank | kSwapWaitCompleted, 0, entryVbl, queueActive);
            if (decision.verdict == WaitVerdict::CompleteNow) {
                observedVblank = decision.vblankCount;
                observedTsNs = decision.vblankTimestampNs;
                break;
            }
            CHECK(decision.verdict == WaitVerdict::BlockForRetirement);
            if (!hasDeadline) {
                deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(decision.waitBudgetNs);
                hasDeadline = true;
            }
            blocks++;
            blockedCv.notify_all();
            // A timed-out wait re-checks once under the lock before it gives up: the VBlank that completes swap 42 may land
            // between the deadline and the lock coming back.
            if (cv.wait_until(g, deadline) == std::cv_status::timeout) {
                const auto last = tl.evaluate(42u, kSwapWaitForVblank | kSwapWaitCompleted, 0, entryVbl, queueActive);
                if (last.verdict == WaitVerdict::CompleteNow) {
                    observedVblank = last.vblankCount;
                    observedTsNs = last.vblankTimestampNs;
                }
                break;
            }
        }
        waiterDone = true;
        blockedCv.notify_all();
    });

    {
        // VBlank 101 retires swap 41 only: the waiter must wake, find 42 still in flight and block again.
        std::unique_lock<std::mutex> g(lock);
        blockedCv.wait_for(g, std::chrono::seconds(5), [&] { return blocks >= 1 || waiterDone; });
        tl.noteVblank(101, 808333333ULL);
        tl.noteComplete(41u, 808333333ULL);
    }
    cv.notify_all();

    {
        std::unique_lock<std::mutex> g(lock);
        blockedCv.wait_for(g, std::chrono::seconds(5), [&] { return blocks >= 2 || waiterDone; });
        tl.noteVblank(102, 816666666ULL);
        tl.noteComplete(42u, 816666666ULL);
        queueActive = false;
    }
    cv.notify_all();

    waiter.join();
    CHECK(observedVblank == 102ULL);
    CHECK(observedTsNs == 816666666ULL);
}

void testCursorCompletionsPreserveBaseBackpressure()
{
    SwapChainTimeline tl;
    tl.noteSubmit(100u);
    tl.noteComplete(100u, 10000ULL);

    // Base swaps 101 and 102 queued; head-inserted cursor swaps 103..105 run ahead and complete.
    tl.noteSubmit(101u);
    tl.noteSubmit(102u);
    for (uint32_t cid : {103u, 104u, 105u}) {
        tl.noteSubmit(cid);
        tl.markCursorSwap(cid);
        tl.noteCursorComplete(cid, uint64_t(cid) * 1000ULL);
        // Simulate IOMobileFramebufferLegacy setting kLastCompletedSwap = cid.
        tl.syncCompleted(cid);
        CHECK(tl.completedSwapID == 100u);
        CHECK(tl.evaluate(cid, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
        for (uint32_t bid : {101u, 102u}) {
            CHECK(tl.evaluate(bid, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
                  WaitVerdict::NonBlockingBusy);
            CHECK(tl.evaluate(bid, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);
        }
    }

    // Base swap 101 latches: 101 completes, 102 still blocks even as cursor 106 completes.
    tl.noteComplete(101u, 110000ULL);
    tl.syncCompleted(105u);   // stale monotonic kLastCompletedSwap from earlier cursor must still be ignored
    CHECK(tl.completedSwapID == 101u);
    CHECK(tl.evaluate(101u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    tl.noteSubmit(106u);
    tl.markCursorSwap(106u);
    tl.noteCursorComplete(106u, 112000ULL);
    tl.syncCompleted(106u);
    CHECK(tl.evaluate(102u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);

    // Cancelled base swap 102 with only cursor 107 active (no remaining base swap pending): completes now.
    tl.onAbortSwap(102u);
    tl.noteSubmit(107u);
    tl.markCursorSwap(107u);
    CHECK(tl.evaluate(102u, kSwapWaitCompleted, 0, 0, /*queueActive=*/true).verdict == WaitVerdict::CompleteNow);
    tl.noteCursorComplete(107u, 120000ULL);

    // Superseded/aborted middle base swap 108 while newer base 109 is pending: stays blocked across cursor 110,
    // then completes when base 109 latches.
    tl.noteSubmit(108u);
    tl.noteSubmit(109u);
    tl.onAbortSwap(108u);
    tl.noteSubmit(110u);
    tl.markCursorSwap(110u);
    tl.noteCursorComplete(110u, 125000ULL);
    tl.syncCompleted(110u);
    CHECK(tl.evaluate(108u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    tl.noteComplete(109u, 130000ULL);
    CHECK(tl.evaluate(108u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(!tl.isAborted(108u));

    // Wraparound across UINT32_MAX -> 1 with head-inserted cursor swap 1 ahead of base swap 0xffffffff.
    tl.reset();
    tl.noteSubmit(0xfffffffeu);
    tl.noteComplete(0xfffffffeu, 1000ULL);
    tl.noteSubmit(0xffffffffu);
    tl.noteSubmit(1u);
    tl.markCursorSwap(1u);
    tl.noteCursorComplete(1u, 2000ULL);
    tl.syncCompleted(1u);
    CHECK(tl.completedSwapID == 0xfffffffeu);
    CHECK(tl.evaluate(1u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0xffffffffu, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    tl.noteComplete(0xffffffffu, 3000ULL);
    CHECK(tl.evaluate(0xffffffffu, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, false).verdict ==
          WaitVerdict::CompleteNow);
}

void testConcurrentCursorDoesNotWakeBaseWaiter()
{
    std::mutex lock;
    std::condition_variable cv;
    std::condition_variable blockedCv;
    SwapChainTimeline tl;
    bool queueActive = true;

    tl.noteVblank(200, 1600000000ULL);
    tl.noteSubmit(50u);
    tl.noteComplete(50u, 1600000000ULL);
    tl.noteSubmit(51u);   // base swap waiter blocks on

    uint64_t observedVblank = 0;
    unsigned blocks = 0;
    bool waiterDone = false;

    std::thread waiter([&] {
        std::unique_lock<std::mutex> g(lock);
        const uint64_t entryVbl = tl.vblankCount;
        for (;;) {
            const auto d = tl.evaluate(51u, kSwapWaitForVblank | kSwapWaitCompleted, 0, entryVbl, queueActive);
            if (d.verdict == WaitVerdict::CompleteNow) {
                observedVblank = d.vblankCount;
                break;
            }
            CHECK(d.verdict == WaitVerdict::BlockForRetirement);
            ++blocks;
            blockedCv.notify_all();
            cv.wait(g);
        }
        waiterDone = true;
        blockedCv.notify_all();
    });

    // Five head-inserted cursor completions must wake the waiter to re-check, and it must stay blocked every time.
    for (unsigned i = 1; i <= 5; ++i) {
        std::unique_lock<std::mutex> g(lock);
        blockedCv.wait_for(g, std::chrono::seconds(5), [&] { return blocks >= i || waiterDone; });
        CHECK(!waiterDone);
        const uint32_t cid = 51u + i;
        tl.noteSubmit(cid);
        tl.markCursorSwap(cid);
        tl.noteVblank(200 + i, 1600000000ULL + i * kVblank120HzNs);
        tl.noteCursorComplete(cid, 1600000000ULL + i * kVblank120HzNs);
        tl.syncCompleted(cid);
        cv.notify_all();
    }

    {
        std::unique_lock<std::mutex> g(lock);
        blockedCv.wait_for(g, std::chrono::seconds(5), [&] { return blocks >= 6 || waiterDone; });
        CHECK(!waiterDone);
        tl.noteVblank(206, 1600000000ULL + 6 * kVblank120HzNs);
        tl.noteComplete(51u, 1600000000ULL + 6 * kVblank120HzNs);
        queueActive = false;
    }
    cv.notify_all();

    waiter.join();
    CHECK(observedVblank == 206ULL && blocks == 6);
}

}  // namespace

int main()
{
    testTripleBuffered120Hz();
    testWraparoundAndRollback();
    testAbortSwapAndDrainedQueueReconciliation();
    testOptionsAndBudgetBounds();
    testConcurrentInFlightWakeup();
    testCursorCompletionsPreserveBaseBackpressure();
    testConcurrentCursorDoesNotWakeBaseWaiter();
    return 0;
}
