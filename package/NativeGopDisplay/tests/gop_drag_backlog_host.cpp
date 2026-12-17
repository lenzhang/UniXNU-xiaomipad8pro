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

    // 2a. Unperturbed 6 s drag (s57 window-drag, s59hi3/s59osk osk-drag):
    //     120 Hz composed (cursor-only), 0 base latches during drag, ~480 queued base swaps
    //     released prematurely by SwapChainTimeline monotonic completedSwapID, draining at 120 Hz
    //     over 4.0 s after drag ends.
    const auto unperturbed = runCursorStarvationModel(false);
    CHECK(unperturbed.composedDuringDrag == 720);   // 120.0 composed fps
    CHECK(unperturbed.baseLatchesDuringDrag == 0);  // 0.0 latches/s during drag
    CHECK(unperturbed.maxQueuedBaseSwaps >= 470 && unperturbed.maxQueuedBaseSwaps <= 485);
    CHECK(unperturbed.prematureSwapWaitCompletes >= 470);
    CHECK(unperturbed.baseLatchesPostDrag == unperturbed.maxQueuedBaseSwaps);
    CHECK(unperturbed.postDrainS >= 3.9 && unperturbed.postDrainS <= 4.1);

    // 2b. Sample-paused 6 s drag (s59-2055 & s59hi3-2127 window-drag):
    //     composed ~120 fps while ~15 new-surface latches/s (p95 >= 66.7 ms) sneak through gaps.
    const auto sampled = runCursorStarvationModel(true);
    const double composedFps = double(sampled.composedDuringDrag) / 6.0;
    const double latchFps = double(sampled.baseLatchesDuringDrag) / 6.0;
    CHECK(composedFps >= 105.0 && composedFps <= 120.0);
    CHECK(latchFps >= 14.0 && latchFps <= 16.0);
    CHECK(sampled.latchDtP95Ms >= 66.0);
    CHECK(sampled.prematureSwapWaitCompletes > 300);

    std::printf(
        "gop_drag_backlog_host: OK | worker drain=%.1fs->%.1fs (sync %.1fms/%.1ffps -> %.1fms/%.1ffps, gpu=%.1f%%) "
        "| unperturbed drag composed=%.1f/s latches=%u queued=%u premature_wait=%u post_drain=%.2fs "
        "| sample-gapped drag composed=%.1f/s latches=%.1f/s p95=%.1fms\n",
        baseRes.drainAfterInputS, fixedRes.drainAfterInputS, baseRes.syncFrameMs, baseRes.syncFps,
        fixedRes.syncFrameMs, fixedRes.syncFps, baseRes.gpuBusyPctDuringDrain,
        double(unperturbed.composedDuringDrag) / 6.0, unperturbed.baseLatchesDuringDrag,
        unperturbed.maxQueuedBaseSwaps, unperturbed.prematureSwapWaitCompletes, unperturbed.postDrainS,
        composedFps, latchFps, sampled.latchDtP95Ms);
    return 0;
}
