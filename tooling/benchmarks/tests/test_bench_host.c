// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos userland/bench/tests/test_bench_host.c at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// (tooling/benchmarks/FRAME-TRACE.UPSTREAM).
// Host unit tests for FrameTrace ring decoding, wrap-around, fence matching, and per-frame latency decomposition.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../FrameTraceAnalyze.h"

/* 19.2 MHz ARM generic timer: 1 ms = 19200 ticks, numer=125 denom=3 (Wait: 19.2MHz is 1000/19.2 = 125/2.4 -> 625/12 ns/tick). */
static const uint32_t kNumer = 625;
static const uint32_t kDenom = 12;
static uint64_t ms_to_ticks(double ms) {
    return (uint64_t)(ms * 1e6 * (double)kDenom / (double)kNumer + 0.5);
}

static int approx(double a, double b, double eps) {
    return fabs(a - b) <= eps;
}

static uint8_t *build_ring_blob(uint32_t cap, uint64_t next, const PianoTraceEntry *slots, size_t *out_len) {
    size_t sz = sizeof(PianoTraceHeader) + (size_t)cap * sizeof(PianoTraceEntry);
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    assert(buf != NULL);
    PianoTraceHeader h;
    memset(&h, 0, sizeof(h));
    h.magic = PIANO_TRACE_MAGIC;
    h.version = PIANO_TRACE_VERSION;
    h.entryBytes = sizeof(PianoTraceEntry);
    h.capacity = cap;
    h.on = 0;
    h.numer = kNumer;
    h.denom = kDenom;
    h.next = next;
    h.now = ms_to_ticks(1000.0);
    memcpy(buf, &h, sizeof(h));
    if (cap && slots) memcpy(buf + sizeof(h), slots, (size_t)cap * sizeof(PianoTraceEntry));
    *out_len = sz;
    return buf;
}

static void test_pipeline_decomposition(void) {
    /* Construct 4 frames on a 120 Hz display:
     * Frame 1 (content 10, fence 100): shown at t=10.0 ms (submit 2.0, gpu 2.5->5.0, prog 3.0, fdone 5.5, flip 6.0->9.8, latch 3800us)
     * Frame 2 (content 11, fence 101): shown at t=18.3 ms (interval 8.3 ms, normal)
     * Frame 3 (content 12, fence 102): shown at t=38.3 ms (interval 20.0 ms, long frame > 16.667 ms)
     * Frame 4 (content 13, fence 103): shown at t=46.6 ms (interval 8.3 ms, copy fallback shown b=2)
     */
    PianoTraceEntry gpu[16];
    memset(gpu, 0, sizeof(gpu));
    size_t gi = 0;
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(2.5), kPianoTraceGpuSubmit, 100, 42, 0};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(5.0), kPianoTraceGpuRetire, 100, 99, 0}; /* IRQ */
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(6.0), kPianoTraceGpuFreq, 900, 600, 5};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(11.0), kPianoTraceGpuSubmit, 101, 42, 0};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(13.0), kPianoTraceGpuRetire, 101, 100, 0};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(21.0), kPianoTraceGpuSubmit, 102, 42, 0};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(33.0), kPianoTraceGpuRetire, 102, 101, 1}; /* polled */
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(35.0), kPianoTraceGpuFreq, 1100, 800, 7};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(39.0), kPianoTraceGpuSubmit, 103, 42, 0};
    gpu[gi++] = (PianoTraceEntry){ms_to_ticks(41.5), kPianoTraceGpuRetire, 103, 102, 0};

    PianoTraceEntry disp[32];
    memset(disp, 0, sizeof(disp));
    size_t di = 0;
    /* Frame 1 */
    disp[di++] = (PianoTraceEntry){ms_to_ticks(2.0), kPianoTraceSwapSubmit, 1, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(3.0), kPianoTraceSwapProgram, 1, 100, 10};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(5.5), kPianoTraceFenceDone, 10, 100, 7};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(6.0), kPianoTraceFlipRequest, 10, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(9.8), kPianoTraceFlipDone, 10, (1u << 16), 3800};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(10.0), kPianoTraceShown, 10, 3, 0};
    /* Frame 2 */
    disp[di++] = (PianoTraceEntry){ms_to_ticks(10.5), kPianoTraceSwapSubmit, 2, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(11.5), kPianoTraceSwapProgram, 2, 101, 11};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(13.5), kPianoTraceFenceDone, 11, 101, 7};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(14.0), kPianoTraceFlipRequest, 11, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(18.0), kPianoTraceFlipDone, 11, (1u << 16), 4000};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(18.3), kPianoTraceShown, 11, 3, 0};
    /* Frame 3 (long frame, 20 ms interval) */
    disp[di++] = (PianoTraceEntry){ms_to_ticks(20.0), kPianoTraceSwapSubmit, 3, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(22.0), kPianoTraceSwapProgram, 3, 102, 12};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(33.5), kPianoTraceFenceDone, 12, 102, 7};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(34.0), kPianoTraceFlipRequest, 12, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(38.0), kPianoTraceFlipDone, 12, (1u << 16), 4000};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(38.3), kPianoTraceShown, 12, 3, 0};
    /* Frame 4 (copy fallback) */
    disp[di++] = (PianoTraceEntry){ms_to_ticks(38.5), kPianoTraceSwapSubmit, 4, 0, 0};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(39.5), kPianoTraceSwapProgram, 4, 103, 13};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(42.0), kPianoTraceFenceDone, 13, 103, 7};
    disp[di++] = (PianoTraceEntry){ms_to_ticks(46.6), kPianoTraceShown, 13, 2, 0};

    size_t glen = 0, dlen = 0;
    uint8_t *gbuf = build_ring_blob(16, gi, gpu, &glen);
    uint8_t *dbuf = build_ring_blob(32, di, disp, &dlen);

    PianoTraceHeader gh, dh;
    PianoTraceEntry *ge = NULL, *de = NULL;
    size_t gn = 0, dn = 0;
    int gw = 0, dw = 0;
    assert(pianoTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(pianoTraceDecode(dbuf, dlen, &dh, &de, &dn, &dw) == 0);
    assert(gn == gi && dn == di && gw == 0 && dw == 0);

    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(ge, gn, gw, de, dn, dw, dh.numer, dh.denom, 120.0, &s) == 0);
    assert(s.shown_frames == 4);
    assert(s.flipped_frames == 3);
    assert(s.copied_frames == 1);
    assert(s.long_frames == 1);
    assert(approx(s.long_frame_pct, 100.0 / 3.0, 0.05));
    assert(s.frame_ms.n == 3);
    assert(approx(s.frame_ms.min_v, 8.3, 0.05));
    assert(approx(s.frame_ms.max_v, 20.0, 0.05));
    assert(s.gpu_render_ms.n == 4);
    assert(approx(s.gpu_render_ms.min_v, 2.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 12.0, 0.05));
    assert(s.submit_to_program_ms.n == 4);
    assert(approx(s.submit_to_program_ms.min_v, 1.0, 0.05));
    assert(approx(s.submit_to_program_ms.max_v, 2.0, 0.05));
    assert(s.flip_latch_ms.n == 3);
    assert(approx(s.flip_latch_ms.min_v, 3.8, 0.05));
    assert(s.dpu_latch_us.n == 3);
    assert(approx(s.dpu_latch_us.min_v, 3800.0, 1.0));
    assert(s.gpu_retire_irq == 3 && s.gpu_retire_polled == 1);
    assert(s.gpu_freq_samples == 2);
    assert(approx(s.gpu_avg_busy_permille, 700.0, 0.1));
    assert(approx(s.gpu_freq_mhz.min_v, 900.0, 0.1) && approx(s.gpu_freq_mhz.max_v, 1100.0, 0.1));

    /* Touch-to-display helper: move_abs at 10.2 ms should match Frame 2 submit (10.5) & shown (18.3). */
    uint64_t shown_abs = 0, submit_abs = 0;
    assert(pianoTraceFindFirstShown(de, dn, ms_to_ticks(10.2), &shown_abs, &submit_abs) == 1);
    assert(approx(pianoTicksToMs(submit_abs - ms_to_ticks(10.2), kNumer, kDenom), 0.3, 0.05));
    assert(approx(pianoTicksToMs(shown_abs - ms_to_ticks(10.2), kNumer, kDenom), 8.1, 0.05));
    /* Move after all frames returns 0. */
    assert(pianoTraceFindFirstShown(de, dn, ms_to_ticks(50.0), &shown_abs, &submit_abs) == 0);

    free(ge); free(de); free(gbuf); free(dbuf);
}

static void test_ring_wrap_and_fence_wrap(void) {
    /* Capacity 4 ring with next=6 (wrapped twice): oldest entries at indices 2,3, newest at 0,1. */
    PianoTraceEntry slots[4];
    slots[2] = (PianoTraceEntry){ms_to_ticks(10.0), kPianoTraceGpuSubmit, 0xfffffffeU, 1, 0};
    slots[3] = (PianoTraceEntry){ms_to_ticks(13.0), kPianoTraceGpuRetire, 0x00000001U, 0xfffffffdU, 0};
    slots[0] = (PianoTraceEntry){ms_to_ticks(20.0), kPianoTraceGpuSubmit, 0x00000002U, 1, 0};
    slots[1] = (PianoTraceEntry){ms_to_ticks(24.0), kPianoTraceGpuRetire, 0x00000002U, 0x00000001U, 0};

    size_t glen = 0;
    uint8_t *gbuf = build_ring_blob(4, 6, slots, &glen);
    PianoTraceHeader gh;
    PianoTraceEntry *ge = NULL;
    size_t gn = 0;
    int gw = 0;
    assert(pianoTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(gw == 1 && gn == 4);
    assert(ge[0].a == 0xfffffffeU && ge[3].a == 0x00000002U);

    PianoTraceEntry disp[4];
    disp[0] = (PianoTraceEntry){ms_to_ticks(11.0), kPianoTraceSwapProgram, 1, 0xfffffffeU, 50};
    disp[1] = (PianoTraceEntry){ms_to_ticks(15.0), kPianoTraceShown, 50, 3, 0};
    disp[2] = (PianoTraceEntry){ms_to_ticks(21.0), kPianoTraceSwapProgram, 2, 0x00000002U, 51};
    disp[3] = (PianoTraceEntry){ms_to_ticks(25.0), kPianoTraceShown, 51, 3, 0};

    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(ge, gn, gw, disp, 4, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.gpu_wrapped == 1 && s.shown_frames == 2);
    assert(s.gpu_render_ms.n == 2);
    assert(approx(s.gpu_render_ms.min_v, 3.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 4.0, 0.05));

    /* Corrupt header rejection */
    gbuf[0] ^= 0xff;
    PianoTraceEntry *bad = NULL;
    size_t badn = 0;
    assert(pianoTraceDecode(gbuf, glen, NULL, &bad, &badn, NULL) != 0);
    assert(bad == NULL && badn == 0);

    free(ge);
    free(gbuf);
}

static void test_fence_known_only_at_fence_done(void) {
    PianoTraceEntry gpu[2] = {
        {ms_to_ticks(1.0), kPianoTraceGpuSubmit, 100, 1, 0},
        {ms_to_ticks(4.0), kPianoTraceGpuRetire, 100, 99, 0},
    };
    PianoTraceEntry disp[3] = {
        {ms_to_ticks(0.5), kPianoTraceSwapProgram, 1, 0, 10},
        {ms_to_ticks(4.5), kPianoTraceFenceDone, 10, 100, 7},
        {ms_to_ticks(11.0), kPianoTraceShown, 10, 3, 0},
    };
    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(gpu, 2, 0, disp, 3, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.shown_frames == 1 && s.gpu_render_ms.n == 1);
    assert(approx(s.gpu_render_ms.mean, 3.0, 0.05));

    disp[1].c = 2; /* waited but not retired: no GPU sample */
    assert(pianoTraceAnalyzeEntries(gpu, 2, 0, disp, 3, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.gpu_render_ms.n == 0);
}

static void test_display_fence_intervals(void) {
    /* A hold covers the direct fence when jobs merge, including across the reserved zero. */
    PianoTraceEntry gpu[] = {
        {ms_to_ticks(1), kPianoTraceGpuSubmit, UINT32_MAX, 42, 0},
        {ms_to_ticks(2), kPianoTraceGpuSubmit, 1, 42, 0},
        {ms_to_ticks(6), kPianoTraceGpuRetire, UINT32_MAX, UINT32_MAX - 1, 0},
        {ms_to_ticks(9), kPianoTraceGpuRetire, 1, UINT32_MAX, 0},
    };
    PianoTraceEntry disp[] = {
        {ms_to_ticks(1), kPianoTraceSwapProgram, 1, UINT32_MAX, 10},
        {ms_to_ticks(10), kPianoTraceFenceDone, 10, 1, 7},
        {ms_to_ticks(11), kPianoTraceShown, 10, 3, 0},
    };
    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(gpu, 4, 0, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_render_ms.n == 1 && approx(s.gpu_render_ms.mean, 7, 0.001));

    assert(s.gpu_prior_overlap_ms.n == 1 && approx(s.gpu_prior_overlap_ms.mean, 4, 0.001));
    assert(s.gpu_final_tail_ms.n == 1 && approx(s.gpu_final_tail_ms.mean, 3, 0.001));

    /* Deferred fence, then the same interval with the predecessor already retired. */
    disp[0].b = 0;
    assert(pianoTraceAnalyzeEntries(gpu, 4, 0, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_prior_overlap_ms.n == 1 && approx(s.gpu_prior_overlap_ms.mean, 4, 0.001));
    gpu[1].t = ms_to_ticks(7);
    PianoTraceEntry idle[] = {gpu[2], gpu[1], gpu[3]};
    assert(pianoTraceAnalyzeEntries(idle, 3, 0, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_prior_overlap_ms.n == 1 && s.gpu_prior_overlap_ms.mean == 0);
    assert(s.gpu_final_tail_ms.n == 1 && approx(s.gpu_final_tail_ms.mean, 2, 0.001));
    assert(pianoTraceAnalyzeEntries(idle + 1, 2, 1, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_render_ms.n == 1 && !s.gpu_prior_overlap_ms.n && !s.gpu_final_tail_ms.n);

    gpu[1].t = ms_to_ticks(2);
    gpu[3].a = 2;
    assert(pianoTraceAnalyzeEntries(gpu, 4, 0, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_render_ms.n == 1 && !s.gpu_prior_overlap_ms.n && !s.gpu_final_tail_ms.n);

    /* Recovery skipped fence 1. The next retirement covers only (1, 2]. */
    disp[0].b = 1;
    gpu[3].b = 1;
    assert(pianoTraceAnalyzeEntries(gpu, 4, 0, disp, 3, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.gpu_render_ms.n == 0);

    /* An unfenced refresh cannot confirm the failed hold's fence. */
    PianoTraceEntry retry[] = {disp[0], disp[1], {ms_to_ticks(10.5), kPianoTraceFenceDone, 10, 0, 9}, disp[2]};
    retry[0].b = 0;
    retry[1].c = 6;
    gpu[3].a = 1;
    gpu[3].b = UINT32_MAX;
    assert(pianoTraceAnalyzeEntries(gpu, 4, 0, retry, 4, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.shown_frames == 1 && !s.gpu_render_ms.n);
}

/* The pointer moves at every refresh, over frames at every second one. */
static void test_pointer_moves_are_no_frames(void) {
    PianoTraceEntry disp[2 * 24];
    size_t n = 0;
    for (uint32_t i = 0; i < 24; ++i) {
        const double t = 10.0 + i * 1000.0 / 120.0;
        disp[n++] = (PianoTraceEntry){ms_to_ticks(t - 5.0), kPianoTraceSwapProgram, i, 0, i + 1};
        disp[n++] = (PianoTraceEntry){ms_to_ticks(t), kPianoTraceShown, i + 1, i % 2 ? 5 : 7, 0};
    }
    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(NULL, 0, 0, disp, n, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.shown_frames == 12 && s.flipped_frames == 12 && approx(s.avg_fps, 60.0, 0.1));
    assert(s.frame_ms.n == 11 && approx(s.frame_ms.min_v, 1000.0 / 60.0, 0.01) && s.program_to_shown_ms.n == 12);
    assert(s.pointer_updates == 24 && s.pointer_ms.n == 23 && approx(s.pointer_ms.max_v, 1000.0 / 120.0, 0.01));
}

/* Swap 1 waits for hold 7 and the older hold 5, which ends last; swap 2 waits for none and is not counted. */
static void test_swap_waits_for_an_earlier_hold(void) {
    PianoTraceEntry disp[] = {
        {ms_to_ticks(1), kPianoTraceHoldTake, 5, 1, 0},
        {ms_to_ticks(2), kPianoTraceHoldTake, 7, 2, 0},
        {ms_to_ticks(3), kPianoTraceSwapSubmit, 1, 7, 0},
        {ms_to_ticks(4), kPianoTraceHoldEnd, 7, 0, 5},
        {ms_to_ticks(5), kPianoTraceHoldTake, 8, 2, 0},   /* the next frame's: swap 1 does not wait for it */
        {ms_to_ticks(9), kPianoTraceHoldEnd, 5, 0, 8},
        {ms_to_ticks(9.5), kPianoTraceSwapProgram, 1, 0, 10},
        {ms_to_ticks(12), kPianoTraceHoldEnd, 8, 0, 0},
        {ms_to_ticks(13), kPianoTraceSwapSubmit, 2, 0, 0},
        {ms_to_ticks(13.5), kPianoTraceSwapProgram, 2, 0, 11},
        {ms_to_ticks(16), kPianoTraceShown, 10, 3, 0},
        {ms_to_ticks(24), kPianoTraceShown, 11, 3, 0},
    };
    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(NULL, 0, 0, disp, sizeof(disp) / sizeof(disp[0]), 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.held_swaps == 1 && s.hold_ms.n == 1 && approx(s.hold_ms.mean, 6, 0.001));
    assert(s.submit_to_program_ms.n == 2 && approx(s.submit_to_program_ms.max_v, 6.5, 0.001));
}

/* A hovering pen moves the pointer's plane alone: flushed at 12 ms, on the glass at the vsync after it. */
static void test_flushed_pointer_counts_from_the_next_vsync(void) {
    PianoTraceEntry disp[] = {
        {ms_to_ticks(10), kPianoTraceVsync, 1, 8333, 3},
        {ms_to_ticks(12), kPianoTraceShown, 5, 12, 0},
        {ms_to_ticks(18), kPianoTraceVsync, 2, 8333, 3},
        {ms_to_ticks(30), kPianoTraceShown, 6, 7, 0},
    };
    uint64_t shown = 0;
    assert(pianoTraceFindFirstShown(disp, 4, ms_to_ticks(11), &shown, NULL) == 1 && shown == ms_to_ticks(18));
    disp[2].kind = 0;   /* no vsync recorded: the next presentation, never the flush */
    assert(pianoTraceFindFirstShown(disp, 4, ms_to_ticks(11), &shown, NULL) == 1 && shown == ms_to_ticks(30));
    PianoTraceSummary s;
    assert(pianoTraceAnalyzeEntries(NULL, 0, 0, disp, 4, 0, kNumer, kDenom, 120, &s) == 0);
    assert(s.pointer_updates == 2 && s.shown_frames == 1);
}

int main(void) {
    test_swap_waits_for_an_earlier_hold();
    test_flushed_pointer_counts_from_the_next_vsync();
    test_pointer_moves_are_no_frames();
    test_display_fence_intervals();
    test_pipeline_decomposition();
    test_ring_wrap_and_fence_wrap();
    test_fence_known_only_at_fence_done();
    puts("test_bench_host: OK");
    return 0;
}
