// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_drag_backlog_host.cpp -o /tmp/gop_drag_backlog_host && /tmp/gop_drag_backlog_host
//
// Host model reproducing the pad1 drag-lag backlog shape observed on Steps 3.6.57 and 3.6.59
// (RCA-ws-drag-lag.md):
//   1. Direct worker BO-churn backlog: ws_main_thread records ~90 render passes/frame at 80 Hz
//      during a 6 s drag while gDirectDeviceState->worker drains at ~1.00 ms/pass (~72% kernel
//      BO alloc/map/unmap/free, of which ~49% is per-draw drawIndexedPrimitives index-snapshot
//      allocateMetal + Draw::~Draw; GPU busy only ~5.7% = 58 us/pass). On async commit (Steps
//      57/59) this accumulates a ~38 s post-drag worker backlog; on sync commit (Step 61) it
//      caps interactive drag cadence to ~11 fps (~92 ms/frame). Eliminating the per-draw index
//      snapshot BO churn cuts worker pass time ~2x.
//   2. Secondary composed-vs-latches divergence: cursor-only swaps (layers=08) jump ahead of
//      queued base swaps (layers=01) in IOMobileFramebufferLegacy's kSwapQueueFirst, each
//      consuming a full 8.33 ms VBlank in PianoDpu::requestCursor and incrementing PianoDpuSwap
//      ("composed fps") while DpuFlipRing records only base-surface flips ("new-surface latches").
//      Using the real SwapChainTimeline, cursor swap completion advances completedSwapID past
//      older queued base swaps, so swap_wait returns CompleteNow and allows ~480 base swaps to
//      pile up behind cursor swaps (0 latches/s unperturbed, ~15 latches/s with periodic sample
//      pauses) and drain at 120.0 Hz for 4.0 s after drag input stops.

#include "GopCompose.h"
#include "SwapChainTimeline.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace gopswap;

struct WorkerCostUs {
    double indexSnapshotBo;   // DirectRender.inc:576 allocateMetal + Draw::~Draw (~49% in oskdrain)
    double passChunkBo;       // Uploads + upload_words + finish_chunk + ~Chunk (~24% in oskdrain)
    double gpuWait;           // Device::execute wait_pending (~6% = ~58 us/pass)
    double cpuLower;          // lower_draws / sysmem::build / verify_pm4 (~21%)

    double total() const { return indexSnapshotBo + passChunkBo + gpuWait + cpuLower; }
};

struct BacklogResult {
    double drainAfterInputS;
    double gpuBusyPctDuringDrain;
    double syncFrameMs;
    double syncFps;
    uint64_t remainingPassesAtInputEnd;
};

BacklogResult runDirectWorkerModel(const WorkerCostUs &cost, uint32_t dragSeconds, uint32_t frameHz,
                                   uint32_t passesPerFrame)
{
    const uint64_t totalFrames = uint64_t(dragSeconds) * frameHz;
    const uint64_t totalPasses = totalFrames * passesPerFrame;
    const double dragUs = double(dragSeconds) * 1e6;
    const double passUs = cost.total();
    const uint64_t drainedDuringInput = std::min<uint64_t>(totalPasses, uint64_t(dragUs / passUs));
    const uint64_t remaining = totalPasses - drainedDuringInput;
    const double drainAfterUs = double(remaining) * passUs;
    const double gpuBusyPct = 100.0 * cost.gpuWait / passUs;
    const double syncFrameMs = (double(passesPerFrame) * passUs) / 1000.0;
    return {
        .drainAfterInputS = drainAfterUs / 1e6,
        .gpuBusyPctDuringDrain = gpuBusyPct,
        .syncFrameMs = syncFrameMs,
        .syncFps = 1000.0 / syncFrameMs,
        .remainingPassesAtInputEnd = remaining,
    };
}

struct QueuedSwap {
    uint32_t id;
    bool cursorOnly;   // layers=08 vs layers=01
    int surface;       // 0..2 for base swaps, -1 for cursor-only
};

struct DisplayDrainResult {
    uint32_t composedDuringDrag;
    uint32_t baseLatchesDuringDrag;
    uint32_t baseLatchesPostDrag;
    uint32_t maxQueuedBaseSwaps;
    uint32_t prematureSwapWaitCompletes;
    double latchDtP95Ms;
    double postDrainS;
};

// Model IOMobileFramebufferLegacy kSwapQueueFirst (cursor-only swaps head-inserted ahead of base
// swaps, each swap consuming 1 VBlank = 8.333 ms) coupled to the real SwapChainTimeline.
DisplayDrainResult runCursorStarvationModel(bool withSamplePauses)
{
    constexpr uint32_t kHz = 120;
    constexpr uint32_t kDragTicks = 6 * kHz;   // 6.0 s drag at 120 Hz VBlanks
    constexpr uint32_t kPostTicks = 6 * kHz;   // 6.0 s post-drag observation
    constexpr double kVblankMs = 1000.0 / double(kHz);

    SwapChainTimeline tl{};
    std::deque<QueuedSwap> queue;   // kSwapQueueFirst
    uint32_t nextSwapID = 1000;
    std::array<uint32_t, 3> surfaceSwapID{0, 0, 0};
    int nextSurface = 0;

    uint32_t composedDrag = 0;
    uint32_t baseLatchesDrag = 0;
    uint32_t baseLatchesPost = 0;
    uint32_t maxBaseDepth = 0;
    uint32_t prematureCompletes = 0;
    uint32_t lastPostLatchTick = kDragTicks;
    std::vector<uint32_t> dragLatchTicks;

    // 80 Hz base-frame submission (2 base swaps per 3 VBlanks -> ~480 frames in 6 s, matching pad1
    // s59hi3/s59osk 483-492 queued base swaps and swapID stride +2/+3).
    for (uint32_t tick = 0; tick < kDragTicks + kPostTicks; ++tick) {
        const bool inDrag = tick < kDragTicks;
        // /usr/bin/sample pauses WindowServer periodically (~15 gaps/s across the 6 s window),
        // dropping cursor arrivals on ~1 in 8 ticks so base swaps sneak through at ~15 latches/s.
        const bool sampleGap = withSamplePauses && ((tick % 8) == 7);

        if (inDrag && !sampleGap) {
            // 1. Base swap from ws_main_thread (80 Hz: 2 of every 3 VBlanks).
            if ((tick % 3) != 2) {
                const int surf = nextSurface;
                const uint32_t prevOnSurf = surfaceSwapID[surf];
                bool canReuse = true;
                if (prevOnSurf != 0) {
                    const auto decision = tl.evaluate(prevOnSurf, kSwapWaitBufferReleased | kSwapWaitNonBlocking,
                                                      0, tl.vblankCount, !queue.empty());
                    canReuse = decision.verdict == WaitVerdict::CompleteNow;
                    if (canReuse) {
                        const bool stillQueued = std::any_of(queue.begin(), queue.end(),
                                                             [&](const QueuedSwap &s) { return s.id == prevOnSurf; });
                        if (stillQueued)
                            ++prematureCompletes;
                    }
                }
                if (canReuse) {
                    const uint32_t id = nextSwapID++;
                    tl.noteSubmit(id);
                    queue.push_back({id, false, surf});
                    surfaceSwapID[surf] = id;
                    nextSurface = (nextSurface + 1) % 3;
                }
            }

            // 2. Cursor-only swap from IOMFBServer::cursor_callback (120 Hz, head-inserted).
            const uint32_t cursorID = nextSwapID++;
            tl.noteSubmit(cursorID);
            queue.push_front({cursorID, true, -1});
        }

        uint32_t baseDepth = 0;
        for (const auto &s : queue)
            baseDepth += !s.cursorOnly;
        maxBaseDepth = std::max(maxBaseDepth, baseDepth);

        // One VBlank latches and retires the single head of kSwapQueueFirst.
        tl.noteVblank(tick + 1, uint64_t(tick + 1) * 8333333ULL);
        if (!queue.empty()) {
            const QueuedSwap head = queue.front();
            queue.pop_front();
            if (inDrag)
                ++composedDrag;
            if (!head.cursorOnly) {
                if (inDrag) {
                    ++baseLatchesDrag;
                    dragLatchTicks.push_back(tick);
                } else {
                    ++baseLatchesPost;
                    lastPostLatchTick = tick;
                }
            }
            // NativeGopDisplay::swap_complete_gated advances SwapChainTimeline::completedSwapID
            // monotonically on EVERY swap completion, cursor or base.
            tl.noteComplete(head.id, uint64_t(tick + 1) * 8333333ULL);
        }
    }

    std::vector<double> dts;
    for (size_t i = 1; i < dragLatchTicks.size(); ++i)
        dts.push_back(double(dragLatchTicks[i] - dragLatchTicks[i - 1]) * kVblankMs);
    std::sort(dts.begin(), dts.end());
    const double p95 = dts.empty() ? 0.0 : dts[std::min(dts.size() - 1, (dts.size() * 95) / 100)];
    return {
        .composedDuringDrag = composedDrag,
        .baseLatchesDuringDrag = baseLatchesDrag,
        .baseLatchesPostDrag = baseLatchesPost,
        .maxQueuedBaseSwaps = maxBaseDepth,
        .prematureSwapWaitCompletes = prematureCompletes,
        .latchDtP95Ms = p95,
        .postDrainS = double(lastPostLatchTick - kDragTicks + 1) / double(kHz),
    };
}

struct DragPipelineResult {
    uint32_t baseSubmitted;
    uint32_t baseLatchesDuringDrag;
    uint32_t baseLatchesPostDrag;
    uint32_t cursorLatchesDuringDrag;
    uint32_t maxQueuedBaseSwaps;
    uint32_t prematureSwapWaitCompletes;
    uint32_t cursorMatchesOnVblank;
};

// End-to-end host harness combining GopCompose.h (Pipeline/Slot/Busy/admitSwap), SwapChainTimeline.h,
// and IOMobileFramebufferLegacy's LIFO cursor head-insertion + swap_begin_gated while-loop.
DragPipelineResult runDragPipelineModel(uint32_t baseHz, bool cursorOnly, uint32_t cursorPerTick = 1)
{
    constexpr uint32_t kHz = 120;
    constexpr uint32_t kDragTicks = 6 * kHz;   // 6.0 s drag
    constexpr uint32_t kPostTicks = 2 * kHz;   // 2.0 s post-drag observation
    constexpr uint64_t kVblankNs = 8333333ULL;

    static const int baseSurf[3] = {1, 2, 3};
    static const int glyphSurf = 4;

    gopcompose::Pipeline pipe{};
    gopcompose::Slot slot{};
    gopcompose::Busy busy{};
    gopcompose::Job running{};
    uint64_t doneSerial = 0;

    SwapChainTimeline tl{};
    struct Pending {
        uint32_t id;
        gopcompose::SwapLayers layers;
        bool cursorOnly;
        int surface;
    };
    std::deque<Pending> queue;
    bool hasCurrent = false;
    Pending current{};
    uint32_t nextSwapID = 100;
    uint32_t lastCursorSwapID = 0;
    bool hasCursorSwapID = false;
    std::array<uint32_t, 3> surfaceSwapID{0, 0, 0};
    int nextSurface = 0;

    auto completeSwap = [&](const Pending &s, uint64_t tsNs) {
        if (s.cursorOnly)
            tl.noteCursorComplete(s.id, tsNs);
        else
            tl.noteComplete(s.id, tsNs);
        // Apple's IOMobileFramebufferLegacy::swap_complete_gated writes kLastCompletedSwap = s.id on every
        // swap (cursor or base). syncCompleted must ignore cursor IDs so older queued base swaps stay in flight.
        tl.syncCompleted(s.id);
    };

    // Initial base + cursor show (synchronous steady-state before drag begins).
    {
        gopcompose::SwapLayers init{};
        init.mask = 3u;
        init.surface[0] = &baseSurf[0];
        init.surface[1] = &glyphSurf;
        init.x1 = 100;
        init.y1 = 100;
        gopcompose::LayerChange ch{};
        const auto job = pipe.swapJob(init, false, 0, true, &ch);
        const auto ad = gopcompose::admitSwap(slot, busy, job, ch, gopcompose::kDeferAlways);
        CHECK(ad.hadJob && ad.waitSerial == job.serial);
        CHECK(gopcompose::takeJob(slot, busy, &running));
        gopcompose::finishJob(busy, &doneSerial, ad.waitSerial);
        const uint32_t id = nextSwapID++;
        tl.noteSubmit(id);
        tl.noteVblank(1, kVblankNs);
        tl.noteComplete(id, kVblankNs);
    }

    uint32_t baseSubmitted = 0;
    uint32_t baseLatchesDrag = 0;
    uint32_t baseLatchesPost = 0;
    uint32_t cursorLatchesDrag = 0;
    uint32_t maxBaseDepth = 0;
    uint32_t prematureCompletes = 0;
    uint32_t cursorMatches = 0;
    int32_t expectedX = 100, expectedY = 100;
    int32_t latchedX = 100, latchedY = 100;

    for (uint32_t tick = 0; tick < kDragTicks + kPostTicks; ++tick) {
        const bool inDrag = tick < kDragTicks;
        const uint64_t nowNs = uint64_t(tick + 2) * kVblankNs;

        if (inDrag) {
            const bool submitBase = !cursorOnly && (baseHz == 120 ? true : (baseHz == 60 ? (tick % 2 == 0) : false));
            if (submitBase) {
                const int surf = nextSurface;
                const uint32_t prevOnSurf = surfaceSwapID[surf];
                bool canReuse = true;
                const bool active = hasCurrent || !queue.empty();
                if (prevOnSurf != 0) {
                    const auto d = tl.evaluate(prevOnSurf, kSwapWaitBufferReleased | kSwapWaitNonBlocking,
                                               0, tl.vblankCount, active);
                    canReuse = d.verdict == WaitVerdict::CompleteNow;
                    if (canReuse) {
                        const bool stillLive =
                            (hasCurrent && current.id == prevOnSurf) ||
                            std::any_of(queue.begin(), queue.end(), [&](const Pending &p) { return p.id == prevOnSurf; });
                        if (stillLive)
                            ++prematureCompletes;
                    }
                }
                if (canReuse) {
                    gopcompose::SwapLayers l{};
                    l.mask = 1u;
                    l.surface[0] = &baseSurf[surf];
                    const uint32_t id = nextSwapID++;
                    tl.noteSubmit(id);
                    queue.push_back({id, l, false, surf});
                    surfaceSwapID[surf] = id;
                    nextSurface = (nextSurface + 1) % 3;
                    ++baseSubmitted;
                }
            }

            // Cursor-only swap(s) at 120 Hz (or 240 Hz burst), head-inserted in kSwapQueueFirst.
            for (uint32_t c = 0; c < cursorPerTick; ++c) {
                expectedX = int32_t(100 + tick * cursorPerTick + c);
                expectedY = int32_t(200 + tick * cursorPerTick + c);
                gopcompose::SwapLayers l{};
                l.mask = 2u;
                l.surface[1] = &glyphSurf;
                l.x1 = expectedX;
                l.y1 = expectedY;
                const uint32_t cid = nextSwapID++;
                tl.noteSubmit(cid);
                queue.push_front({cid, l, true, -1});
            }
        }

        // NativeGopDisplay::swap_begin_gated while (clean_queue_gated()) loop.
        while (!hasCurrent && !queue.empty()) {
            current = queue.front();
            queue.pop_front();
            hasCurrent = true;
            if (current.cursorOnly)
                tl.markCursorSwap(current.id);
            gopcompose::dropStaleCursorMove(current.layers, current.layers, pipe.layers, current.id,
                                            lastCursorSwapID, hasCursorSwapID);
            gopcompose::LayerChange ch{};
            const auto job = pipe.swapJob(current.layers, false, 0, true, &ch);
            const auto ad = gopcompose::admitSwap(slot, busy, job, ch, gopcompose::kDeferAlways);
            if (ad.waitSerial && doneSerial < ad.waitSerial) {
                pipe.pending = true;
                pipe.waitSerial = ad.waitSerial;
            } else {
                const Pending done = current;
                hasCurrent = false;
                completeSwap(done, nowNs);
            }
        }

        uint32_t baseDepth = (hasCurrent && !current.cursorOnly) ? 1u : 0u;
        for (const auto &p : queue)
            baseDepth += !p.cursorOnly;
        maxBaseDepth = std::max(maxBaseDepth, baseDepth);

        // One VBlank latches whatever single job the copy thread picked up.
        tl.noteVblank(tick + 2, nowNs);
        if (!busy.serial && gopcompose::takeJob(slot, busy, &running)) {
            latchedX = running.x1;
            latchedY = running.y1;
            if (running.kind == gopcompose::Job::kFull) {
                if (inDrag)
                    ++baseLatchesDrag;
                else
                    ++baseLatchesPost;
            } else if (running.kind == gopcompose::Job::kCursor) {
                if (inDrag)
                    ++cursorLatchesDrag;
            }
            const bool wakes = gopcompose::finishJob(busy, &doneSerial, pipe.waitSerial);
            if (wakes && pipe.pending) {
                pipe.pending = false;
                pipe.waitSerial = 0;
                const Pending done = current;
                hasCurrent = false;
                completeSwap(done, nowNs);
            }
        }
        if (inDrag && latchedX == expectedX && latchedY == expectedY)
            ++cursorMatches;
    }

    return {
        .baseSubmitted = baseSubmitted,
        .baseLatchesDuringDrag = baseLatchesDrag,
        .baseLatchesPostDrag = baseLatchesPost,
        .cursorLatchesDuringDrag = cursorLatchesDrag,
        .maxQueuedBaseSwaps = maxBaseDepth,
        .prematureSwapWaitCompletes = prematureCompletes,
        .cursorMatchesOnVblank = cursorMatches,
    };
}

void testAdmitSwapCursorCoalescing()
{
    static const int baseSurf[2] = {1, 2};
    static const int glyphSurf[2] = {3, 4};

    gopcompose::Pipeline pipe{};
    gopcompose::Slot slot{};
    gopcompose::Busy busy{};
    gopcompose::LayerChange ch{};

    // Initial base + cursor show: taken[1] != nullptr -> must defer under kDeferAlways.
    gopcompose::SwapLayers s0{};
    s0.mask = 3u;
    s0.surface[0] = &baseSurf[0];
    s0.surface[1] = &glyphSurf[0];
    s0.x1 = 10;
    s0.y1 = 20;
    auto j0 = pipe.swapJob(s0, false, 0, true, &ch);
    auto a0 = gopcompose::admitSwap(slot, busy, j0, ch, gopcompose::kDeferAlways);
    CHECK(a0.hadJob && a0.waitSerial == j0.serial);
    gopcompose::Job running{};
    uint64_t done = 0;
    CHECK(gopcompose::takeJob(slot, busy, &running));
    gopcompose::finishJob(busy, &done, a0.waitSerial);

    // Pure same-glyph cursor move: no surface taken or released -> coalesces immediately (waitSerial == 0).
    gopcompose::SwapLayers move1{};
    move1.mask = 2u;
    move1.surface[1] = &glyphSurf[0];
    move1.x1 = 300;
    move1.y1 = 400;
    auto j1 = pipe.swapJob(move1, false, 0, true, &ch);
    auto a1 = gopcompose::admitSwap(slot, busy, j1, ch, gopcompose::kDeferAlways);
    CHECK(a1.hadJob && a1.waitSerial == 0);

    // Ready base swap merges with the queued cursor move in Slot, carrying newest cursor (300, 400).
    gopcompose::SwapLayers base1{};
    base1.mask = 1u;
    base1.surface[0] = &baseSurf[1];
    auto j2 = pipe.swapJob(base1, false, 0, true, &ch);
    auto a2 = gopcompose::admitSwap(slot, busy, j2, ch, gopcompose::kDeferAlways);
    CHECK(a2.hadJob && a2.offer == gopcompose::Offer::Merged && a2.waitSerial == j2.serial);
    CHECK(slot.busy && slot.job.kind == gopcompose::Job::kFull && slot.job.x1 == 300 && slot.job.y1 == 400);
    CHECK(gopcompose::takeJob(slot, busy, &running));
    gopcompose::finishJob(busy, &done, a2.waitSerial);

    // Glyph surface replacement (released[1] != nullptr) must still defer synchronously.
    gopcompose::SwapLayers glyphSwitch{};
    glyphSwitch.mask = 2u;
    glyphSwitch.surface[1] = &glyphSurf[1];
    glyphSwitch.x1 = 305;
    glyphSwitch.y1 = 405;
    auto j3 = pipe.swapJob(glyphSwitch, false, 0, true, &ch);
    auto a3 = gopcompose::admitSwap(slot, busy, j3, ch, gopcompose::kDeferAlways);
    CHECK(a3.hadJob && a3.waitSerial == j3.serial);
    CHECK(gopcompose::takeJob(slot, busy, &running));
    gopcompose::finishJob(busy, &done, a3.waitSerial);

    // Cursor hide (released[1] != nullptr) must still defer synchronously.
    gopcompose::SwapLayers hide{};
    hide.mask = 2u;
    hide.surface[1] = nullptr;
    auto j4 = pipe.swapJob(hide, false, 0, true, &ch);
    auto a4 = gopcompose::admitSwap(slot, busy, j4, ch, gopcompose::kDeferAlways);
    CHECK(a4.hadJob && a4.waitSerial == j4.serial);
}

void testSwapWaitAndCancelWithCursorCompletions()
{
    SwapChainTimeline tl{};
    tl.noteSubmit(100);
    tl.noteComplete(100, 1000ULL);
    tl.noteSubmit(101);   // queued base swap
    tl.noteSubmit(102);   // head-inserted cursor swap
    tl.markCursorSwap(102);
    tl.noteCursorComplete(102, 2000ULL);
    tl.syncCompleted(102);   // kLastCompletedSwap written by IOMobileFramebufferLegacy

    // Cursor swap 102 completed, but queued base swap 101 must still block!
    CHECK(tl.completedSwapID == 100);
    CHECK(tl.evaluate(102, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(101, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(101, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);

    // Base swap 101 latches -> completes now.
    tl.noteComplete(101, 8333ULL);
    CHECK(tl.completedSwapID == 101);
    CHECK(tl.evaluate(101, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::CompleteNow);

    // Cancelled base swap 103 must still complete even while cursor swap 104 keeps queueActive == true.
    tl.noteSubmit(103);
    tl.onAbortSwap(103);
    tl.noteSubmit(104);
    tl.markCursorSwap(104);
    CHECK(tl.evaluate(103, kSwapWaitCompleted, 0, 0, /*queueActive=*/true).verdict == WaitVerdict::CompleteNow);
    tl.noteCursorComplete(104, 16666ULL);
    CHECK(tl.evaluate(104, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
}

} // namespace

int main()
{
    // 1. Direct worker BO-churn backlog model (calibrated to pad1 s59hi3 osk-drag:
    //    ~480 frames * 92 passes/frame = 44,160 passes; 1.00 ms/pass = 490 us index snapshot BO
    //    churn + 240 us chunk BO churn + 58 us GPU + 212 us CPU lowering).
    const WorkerCostUs baseline{490.0, 240.0, 58.0, 212.0};
    const auto baseRes = runDirectWorkerModel(baseline, 6, 80, 92);
    CHECK(baseRes.drainAfterInputS > 35.0 && baseRes.drainAfterInputS < 42.0);
    CHECK(baseRes.gpuBusyPctDuringDrain > 5.0 && baseRes.gpuBusyPctDuringDrain < 7.0);
    CHECK(baseRes.syncFrameMs > 85.0 && baseRes.syncFps < 12.0);

    // After eliminating DirectRender.inc:576 per-draw index-snapshot BO churn (~49% of worker):
    const WorkerCostUs noIndexChurn{0.0, 240.0, 58.0, 212.0};
    const auto fixedRes = runDirectWorkerModel(noIndexChurn, 6, 80, 92);
    CHECK(fixedRes.drainAfterInputS < baseRes.drainAfterInputS * 0.50);
    CHECK(fixedRes.syncFrameMs < baseRes.syncFrameMs * 0.55);
    CHECK(fixedRes.syncFps > baseRes.syncFps * 1.9);

    // 2. Cursor-move coalescing and anti-starvation contract (FIX-cursor-starvation.md):
    //    Pure same-glyph cursor moves coalesce instead of blocking kCurrentSwap for a VBlank,
    //    so 120 Hz cursor motion never starves 60 Hz or 120 Hz base swaps, queue depth stays
    //    bounded by the 3-surface ring, there is no post-drag drain burst, and cursor-only motion
    //    still latches every VBlank (newest wins under >120 Hz arrival).
    testAdmitSwapCursorCoalescing();
    testSwapWaitAndCancelWithCursorCompletions();

    const auto drag60 = runDragPipelineModel(60, false);
    CHECK(drag60.baseSubmitted == 360);
    CHECK(drag60.baseLatchesDuringDrag * 100 >= drag60.baseSubmitted * 95);
    CHECK(drag60.maxQueuedBaseSwaps <= 3);
    CHECK(drag60.baseLatchesPostDrag <= 3);
    CHECK(drag60.prematureSwapWaitCompletes == 0);
    CHECK(drag60.cursorMatchesOnVblank == 720);

    const auto drag120 = runDragPipelineModel(120, false);
    CHECK(drag120.baseSubmitted == 720);
    CHECK(drag120.baseLatchesDuringDrag * 100 >= drag120.baseSubmitted * 95);
    CHECK(drag120.maxQueuedBaseSwaps <= 3);
    CHECK(drag120.baseLatchesPostDrag <= 3);
    CHECK(drag120.prematureSwapWaitCompletes == 0);
    CHECK(drag120.cursorMatchesOnVblank == 720);

    const auto cursor120 = runDragPipelineModel(0, true, 1);
    CHECK(cursor120.baseSubmitted == 0);
    CHECK(cursor120.cursorLatchesDuringDrag == 720);
    CHECK(cursor120.cursorMatchesOnVblank == 720);

    const auto cursor240 = runDragPipelineModel(0, true, 2);
    CHECK(cursor240.cursorLatchesDuringDrag == 720);
    CHECK(cursor240.cursorMatchesOnVblank == 720);

    // 3. Historical BASE starvation reproduction (pure synchronous cursor-per-VBlank model, kept
    //    to document the pre-fix pad1 s59/s62 failure shape).
    const auto unperturbed = runCursorStarvationModel(false);
    CHECK(unperturbed.composedDuringDrag == 720);
    CHECK(unperturbed.baseLatchesDuringDrag == 0);

    std::printf(
        "gop_drag_backlog_host: OK | worker drain=%.1fs->%.1fs | drag60 base=%u/%u q=%u post=%u prem=%u "
        "| drag120 base=%u/%u q=%u post=%u prem=%u | cursor120=%u/720 cursor240=%u/720\n",
        baseRes.drainAfterInputS, fixedRes.drainAfterInputS,
        drag60.baseLatchesDuringDrag, drag60.baseSubmitted, drag60.maxQueuedBaseSwaps,
        drag60.baseLatchesPostDrag, drag60.prematureSwapWaitCompletes,
        drag120.baseLatchesDuringDrag, drag120.baseSubmitted, drag120.maxQueuedBaseSwaps,
        drag120.baseLatchesPostDrag, drag120.prematureSwapWaitCompletes,
        cursor120.cursorLatchesDuringDrag, cursor240.cursorLatchesDuringDrag);
    return 0;
}
