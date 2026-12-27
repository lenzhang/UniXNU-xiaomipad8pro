// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos userland/bench/FrameTraceAnalyze.h at 8ba1bacd308cd8c9f370867ffa0f331450a854c4, renamed for
// UniXNU-piano (tooling/benchmarks/FRAME-TRACE.UPSTREAM). Piano's own parts: the display hold a swap waited for (hold_ms) and a
// pointer that is flushed before it is latched.
// Pure C11 analyzer for GPU and display FrameTrace rings (shared by piano-bench and host unit tests).
#ifndef PIANO_FRAME_TRACE_ANALYZE_H
#define PIANO_FRAME_TRACE_ANALYZE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../package/include/PianoFrameTrace.h"

typedef struct PianoDist {
    size_t n;
    double min_v, p50, p95, p99, max_v, mean;
} PianoDist;

typedef struct PianoTraceSummary {
    uint64_t gpu_events;
    uint64_t display_events;
    int gpu_wrapped;
    int display_wrapped;
    double duration_s;
    double avg_fps;
    uint64_t shown_frames;
    uint64_t flipped_frames;
    uint64_t copied_frames;
    uint64_t long_frames;
    uint64_t pointer_updates;
    uint64_t held_swaps;          // swaps submitted while a display hold taken before them was outstanding
    double long_frame_pct;
    double long_frame_threshold_ms;
    uint64_t gpu_retire_irq;
    uint64_t gpu_retire_polled;
    PianoDist frame_ms;
    PianoDist pointer_ms;
    PianoDist submit_to_program_ms;
    PianoDist hold_ms;            // from the submission to the end of the last hold it waited for
    PianoDist gpu_render_ms;
    PianoDist gpu_prior_overlap_ms;
    PianoDist gpu_final_tail_ms;
    PianoDist fence_wait_ms;
    PianoDist fence_to_flip_ms;
    PianoDist flip_latch_ms;
    PianoDist dpu_latch_us;
    PianoDist program_to_shown_ms;
    PianoDist submit_to_shown_ms;
    PianoDist gpu_freq_mhz;
    double gpu_avg_busy_permille;
    uint64_t gpu_freq_samples;
} PianoTraceSummary;

static int pianoCmpDouble(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static inline void pianoComputeDist(double *vals, size_t n, PianoDist *out) {
    memset(out, 0, sizeof(*out));
    out->n = n;
    if (!n) return;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += vals[i];
    qsort(vals, n, sizeof(double), pianoCmpDouble);
    out->min_v = vals[0];
    out->max_v = vals[n - 1];
    out->mean = sum / (double)n;
    out->p50 = vals[(size_t)((n - 1) * 0.50)];
    out->p95 = vals[(size_t)((n - 1) * 0.95)];
    out->p99 = vals[(size_t)((n - 1) * 0.99)];
}

static inline double pianoTicksToMs(uint64_t dt, uint32_t numer, uint32_t denom) {
    if (!denom) return 0.0;
    return ((double)dt * (double)numer) / ((double)denom * 1e6);
}

static int pianoCmpEntryTime(const void *a, const void *b) {
    uint64_t ta = ((const PianoTraceEntry *)a)->t;
    uint64_t tb = ((const PianoTraceEntry *)b)->t;
    return (ta > tb) - (ta < tb);
}

// Extract valid entries in chronological order from a raw sysctl/file buffer (PianoTraceHeader + slots).
// Returns 0 on success (caller frees *out_entries), non-zero on invalid header or allocation failure.
static inline int pianoTraceDecode(const uint8_t *buf, size_t len, PianoTraceHeader *hdr_out,
                            PianoTraceEntry **out_entries, size_t *out_count, int *out_wrapped) {
    *out_entries = NULL;
    *out_count = 0;
    if (out_wrapped) *out_wrapped = 0;
    if (!buf || len < sizeof(PianoTraceHeader)) return -1;
    PianoTraceHeader h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != PIANO_TRACE_MAGIC || h.version != PIANO_TRACE_VERSION ||
        h.entryBytes != sizeof(PianoTraceEntry)) {
        return -2;
    }
    if (hdr_out) *hdr_out = h;
    if (h.capacity == 0 || h.next == 0) return 0;
    size_t need = sizeof(PianoTraceHeader) + (size_t)h.capacity * sizeof(PianoTraceEntry);
    if (len < need) return -3;
    const PianoTraceEntry *slots = (const PianoTraceEntry *)(buf + sizeof(PianoTraceHeader));
    size_t count = h.next < (uint64_t)h.capacity ? (size_t)h.next : (size_t)h.capacity;
    int wrapped = h.next > (uint64_t)h.capacity;
    if (out_wrapped) *out_wrapped = wrapped;
    PianoTraceEntry *arr = (PianoTraceEntry *)malloc(count * sizeof(PianoTraceEntry));
    if (!arr) return -4;
    size_t k = 0;
    if (!wrapped) {
        for (size_t i = 0; i < count; ++i) {
            if (slots[i].kind != 0) arr[k++] = slots[i];
        }
    } else {
        size_t start = (size_t)(h.next % (uint64_t)h.capacity);
        for (size_t i = 0; i < count; ++i) {
            PianoTraceEntry e = slots[(start + i) % (size_t)h.capacity];
            if (e.kind != 0) arr[k++] = e;
        }
    }
    if (k > 1) qsort(arr, k, sizeof(PianoTraceEntry), pianoCmpEntryTime);
    *out_entries = arr;
    *out_count = k;
    return 0;
}

// Find the first kPianoTraceShown (and optionally first kPianoTraceSwapSubmit) strictly after start_abs. A pointer that was only
// flushed (bit 3) is on the glass from the vsync after it: that event's time counts, and without one the next Shown does.
// Returns 1 if a shown event was found, 0 otherwise.
static inline int pianoTraceFindFirstShown(const PianoTraceEntry *disp, size_t n_disp, uint64_t start_abs,
                                    uint64_t *shown_abs, uint64_t *submit_abs) {
    if (shown_abs) *shown_abs = 0;
    if (submit_abs) *submit_abs = 0;
    int got_submit = 0, armed = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        if (disp[i].t <= start_abs) continue;
        if (!got_submit && disp[i].kind == kPianoTraceSwapSubmit) {
            if (submit_abs) *submit_abs = disp[i].t;
            got_submit = 1;
        }
        if (disp[i].kind == kPianoTraceShown && (disp[i].b & 8u)) {
            armed = 1;
        } else if (disp[i].kind == kPianoTraceShown || (armed && disp[i].kind == kPianoTraceVsync)) {
            if (shown_abs) *shown_abs = disp[i].t;
            return 1;
        }
    }
    return 0;
}

typedef struct PianoVec {
    double *data;
    size_t len, cap;
} PianoVec;

static inline int pianoVecPush(PianoVec *v, double x) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        double *nd = (double *)realloc(v->data, ncap * sizeof(double));
        if (!nd) return -1;
        v->data = nd;
        v->cap = ncap;
    }
    v->data[v->len++] = x;
    return 0;
}

static inline void pianoVecFree(PianoVec *v) {
    free(v->data);
    v->data = NULL;
    v->len = v->cap = 0;
}

typedef struct PianoSwapRec {
    uint32_t swap_id;
    uint32_t ticket;     // the newest hold it waits for; 0: none, or all of them ended
    uint64_t submit_t;
    int valid;
} PianoSwapRec;

typedef struct PianoContentRec {
    uint32_t content;
    uint32_t fence;
    uint64_t submit_t;
    uint64_t program_t;
    uint64_t fence_done_t;
    uint64_t flip_req_t;
    uint64_t flip_done_t;
    uint32_t latch_us;
    int has_submit, has_program, has_fence_done, has_flip_req, has_flip_done, has_latch_us;
} PianoContentRec;

// Analyze decoded GPU and display trace entries into a per-frame latency summary.
// refresh_hz defaults to 120.0 if <= 0; long frames are intervals strictly > 2 refresh periods.
static inline int pianoTraceAnalyzeEntries(const PianoTraceEntry *gpu, size_t n_gpu, int gpu_wrapped,
                                    const PianoTraceEntry *disp, size_t n_disp, int disp_wrapped,
                                    uint32_t numer, uint32_t denom, double refresh_hz,
                                    PianoTraceSummary *out) {
    memset(out, 0, sizeof(*out));
    out->gpu_events = n_gpu;
    out->display_events = n_disp;
    out->gpu_wrapped = gpu_wrapped;
    out->display_wrapped = disp_wrapped;
    if (refresh_hz <= 0.0) refresh_hz = 120.0;
    out->long_frame_threshold_ms = (2000.0 / refresh_hz);

    PianoVec v_prior = {0}, v_tail = {0}, v_pointer = {0}, v_hold = {0};
    PianoVec v_frame = {0}, v_s2p = {0}, v_gpu = {0}, v_fwait = {0};
    PianoVec v_f2f = {0}, v_flip = {0}, v_latch_us = {0}, v_p2s = {0}, v_s2s = {0}, v_gfreq = {0};

    // Index GPU submits and retires (arrays are sorted by time).
    size_t n_sub = 0, n_ret = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        if (gpu[i].kind == kPianoTraceGpuSubmit) ++n_sub;
        else if (gpu[i].kind == kPianoTraceGpuRetire) {
            ++n_ret;
            if (gpu[i].c) ++out->gpu_retire_polled; else ++out->gpu_retire_irq;
        } else if (gpu[i].kind == kPianoTraceGpuFreq) {
            pianoVecPush(&v_gfreq, (double)gpu[i].a);
            if ((gpu[i].c & (1u << 16)) == 0) {
                out->gpu_avg_busy_permille += (double)gpu[i].b;
                ++out->gpu_freq_samples;
            }
        }
    }
    if (out->gpu_freq_samples) out->gpu_avg_busy_permille /= (double)out->gpu_freq_samples;

    // Build compact tables of GPU submits and retires for fence matching.
    typedef struct { uint32_t fence; uint64_t t; } GpuSub;
    typedef struct { uint32_t done, prev; uint64_t t; } GpuRet;
    GpuSub *subs = n_sub ? (GpuSub *)malloc(n_sub * sizeof(GpuSub)) : NULL;
    GpuRet *rets = n_ret ? (GpuRet *)malloc(n_ret * sizeof(GpuRet)) : NULL;
    if ((n_sub && !subs) || (n_ret && !rets)) {
        free(subs); free(rets);
        pianoVecFree(&v_gfreq);
        return -1;
    }
    size_t si = 0, ri = 0;
    for (size_t i = 0; i < n_gpu; ++i) {
        if (gpu[i].kind == kPianoTraceGpuSubmit) { subs[si].fence = gpu[i].a; subs[si].t = gpu[i].t; ++si; }
        else if (gpu[i].kind == kPianoTraceGpuRetire) {
            rets[ri].done = gpu[i].a; rets[ri].prev = gpu[i].b; rets[ri].t = gpu[i].t; ++ri;
        }
    }

    enum { kSwapSlots = 64, kContentSlots = 64 };
    PianoSwapRec swaps[kSwapSlots];
    PianoContentRec contents[kContentSlots];
    memset(swaps, 0, sizeof(swaps));
    memset(contents, 0, sizeof(contents));
    size_t swap_cursor = 0, content_cursor = 0;

    uint64_t first_shown_t = 0, last_shown_t = 0, last_pointer_t = 0;
    for (size_t i = 0; i < n_disp; ++i) {
        const PianoTraceEntry *e = &disp[i];
        if (e->kind == kPianoTraceSwapSubmit) {
            swaps[swap_cursor].swap_id = e->a;
            swaps[swap_cursor].ticket = e->b;
            swaps[swap_cursor].submit_t = e->t;
            if (e->b) ++out->held_swaps;
            swaps[swap_cursor].valid = 1;
            swap_cursor = (swap_cursor + 1) % kSwapSlots;
        } else if (e->kind == kPianoTraceHoldEnd) {
            // Tickets count up: a swap goes once every hold up to its ticket has ended, in whatever order they end.
            for (size_t j = 0; j < kSwapSlots; ++j) {
                if (!swaps[j].valid || !swaps[j].ticket || (e->c && (int32_t)(e->c - swaps[j].ticket) <= 0)) continue;
                pianoVecPush(&v_hold, pianoTicksToMs(e->t - swaps[j].submit_t, numer, denom));
                swaps[j].ticket = 0;
            }
        } else if (e->kind == kPianoTraceSwapProgram) {
            uint64_t sub_t = 0;
            int has_sub = 0;
            // Find the newest matching swap_id submitted at or before program time.
            for (size_t j = 0; j < kSwapSlots; ++j) {
                size_t idx = (swap_cursor + kSwapSlots - 1 - j) % kSwapSlots;
                if (swaps[idx].valid && swaps[idx].swap_id == e->a && swaps[idx].submit_t <= e->t) {
                    sub_t = swaps[idx].submit_t;
                    has_sub = 1;
                    break;
                }
            }
            PianoContentRec *c = &contents[content_cursor];
            memset(c, 0, sizeof(*c));
            c->content = e->c;
            c->fence = e->b;
            c->program_t = e->t;
            c->has_program = 1;
            if (has_sub) { c->submit_t = sub_t; c->has_submit = 1; }
            content_cursor = (content_cursor + 1) % kContentSlots;
        } else if (e->kind == kPianoTraceFenceDone || e->kind == kPianoTraceFlipRequest ||
                   e->kind == kPianoTraceFlipDone || e->kind == kPianoTraceShown) {
            PianoContentRec *c = NULL;
            for (size_t j = 0; j < kContentSlots; ++j) {
                size_t idx = (content_cursor + kContentSlots - 1 - j) % kContentSlots;
                if (contents[idx].has_program && contents[idx].content == e->a) {
                    c = &contents[idx];
                    break;
                }
            }
            if (e->kind == kPianoTraceFenceDone && c && !c->has_fence_done && e->t >= c->program_t) {
                c->fence_done_t = e->t;
                c->has_fence_done = 1;
                if (e->b != 0 && (e->c & 5u) == 5u) c->fence = e->b;
            } else if (e->kind == kPianoTraceFlipRequest && c) {
                c->flip_req_t = e->t;
                c->has_flip_req = 1;
            } else if (e->kind == kPianoTraceFlipDone && c) {
                c->flip_done_t = e->t;
                c->has_flip_done = 1;
                if (e->b & (1u << 16)) {
                    c->latch_us = e->c;
                    c->has_latch_us = 1;
                }
            } else if (e->kind == kPianoTraceShown) {
                if (e->b & 4u) {
                    ++out->pointer_updates;
                    if (last_pointer_t) pianoVecPush(&v_pointer, pianoTicksToMs(e->t - last_pointer_t, numer, denom));
                    last_pointer_t = e->t;
                }
                if (!(e->b & 2u)) continue;   // the pointer alone: no frame
                ++out->shown_frames;
                if (e->b & 1u) ++out->flipped_frames; else ++out->copied_frames;
                if (last_shown_t && e->t >= last_shown_t) {
                    double dt_ms = pianoTicksToMs(e->t - last_shown_t, numer, denom);
                    pianoVecPush(&v_frame, dt_ms);
                    if (dt_ms > out->long_frame_threshold_ms) ++out->long_frames;
                }
                if (!first_shown_t) first_shown_t = e->t;
                last_shown_t = e->t;
                if (c) {
                    if (c->has_submit && c->program_t >= c->submit_t)
                        pianoVecPush(&v_s2p, pianoTicksToMs(c->program_t - c->submit_t, numer, denom));
                    if (c->has_fence_done && c->fence_done_t >= c->program_t)
                        pianoVecPush(&v_fwait, pianoTicksToMs(c->fence_done_t - c->program_t, numer, denom));
                    if (c->has_fence_done && c->has_flip_req && c->flip_req_t >= c->fence_done_t)
                        pianoVecPush(&v_f2f, pianoTicksToMs(c->flip_req_t - c->fence_done_t, numer, denom));
                    if (c->has_flip_req && c->has_flip_done && c->flip_done_t >= c->flip_req_t)
                        pianoVecPush(&v_flip, pianoTicksToMs(c->flip_done_t - c->flip_req_t, numer, denom));
                    if (c->has_latch_us)
                        pianoVecPush(&v_latch_us, (double)c->latch_us);
                    if (e->t >= c->program_t)
                        pianoVecPush(&v_p2s, pianoTicksToMs(e->t - c->program_t, numer, denom));
                    if (c->has_submit && e->t >= c->submit_t)
                        pianoVecPush(&v_s2s, pianoTicksToMs(e->t - c->submit_t, numer, denom));
                    if (c->fence != 0 && n_sub && n_ret) {
                        // Match GPU submit for c->fence (latest submit <= shown time) and earliest retire covering it.
                        uint64_t gsub_t = 0;
                        int found_sub = 0;
                        for (size_t s = n_sub; s > 0; --s) {
                            if (subs[s - 1].fence == c->fence && subs[s - 1].t <= e->t) {
                                gsub_t = subs[s - 1].t;
                                found_sub = 1;
                                break;
                            }
                        }
                        if (found_sub) {
                            for (size_t r = 0; r < n_ret; ++r) {
                                const GpuRet *ret = &rets[r];
                                // A830Fence::queuePass reports (prev, done], excluding recovery skips.
                                if (ret->t < gsub_t || (int32_t)(c->fence - ret->prev) <= 0 ||
                                    (int32_t)(ret->done - c->fence) < 0)
                                    continue;
                                pianoVecPush(&v_gpu, pianoTicksToMs(ret->t - gsub_t, numer, denom));
                                // Only an isolated retirement with an observed predecessor has a split point.
                                // The ring's numbers skip zero at rollover.
                                uint32_t next = ret->prev == UINT32_MAX ? 1 : ret->prev + 1;
                                if (r && rets[r - 1].done == ret->prev && ret->done == next) {
                                    uint64_t prior = rets[r - 1].t;
                                    uint64_t split = prior > gsub_t ? prior : gsub_t;
                                    pianoVecPush(&v_prior, pianoTicksToMs(split - gsub_t, numer, denom));
                                    pianoVecPush(&v_tail, pianoTicksToMs(ret->t - split, numer, denom));
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    if (out->shown_frames >= 2 && last_shown_t > first_shown_t) {
        out->duration_s = pianoTicksToMs(last_shown_t - first_shown_t, numer, denom) / 1000.0;
        if (out->duration_s > 0.0) out->avg_fps = (double)(out->shown_frames - 1) / out->duration_s;
    }
    if (v_frame.len > 0) out->long_frame_pct = 100.0 * (double)out->long_frames / (double)v_frame.len;

    pianoComputeDist(v_frame.data, v_frame.len, &out->frame_ms);
    pianoComputeDist(v_pointer.data, v_pointer.len, &out->pointer_ms);
    pianoComputeDist(v_s2p.data, v_s2p.len, &out->submit_to_program_ms);
    pianoComputeDist(v_hold.data, v_hold.len, &out->hold_ms);
    pianoComputeDist(v_gpu.data, v_gpu.len, &out->gpu_render_ms);
    pianoComputeDist(v_prior.data, v_prior.len, &out->gpu_prior_overlap_ms);
    pianoComputeDist(v_tail.data, v_tail.len, &out->gpu_final_tail_ms);
    pianoComputeDist(v_fwait.data, v_fwait.len, &out->fence_wait_ms);
    pianoComputeDist(v_f2f.data, v_f2f.len, &out->fence_to_flip_ms);
    pianoComputeDist(v_flip.data, v_flip.len, &out->flip_latch_ms);
    pianoComputeDist(v_latch_us.data, v_latch_us.len, &out->dpu_latch_us);
    pianoComputeDist(v_p2s.data, v_p2s.len, &out->program_to_shown_ms);
    pianoComputeDist(v_s2s.data, v_s2s.len, &out->submit_to_shown_ms);
    pianoComputeDist(v_gfreq.data, v_gfreq.len, &out->gpu_freq_mhz);

    free(subs); free(rets);
    pianoVecFree(&v_hold); pianoVecFree(&v_prior); pianoVecFree(&v_tail); pianoVecFree(&v_pointer);
    pianoVecFree(&v_frame); pianoVecFree(&v_s2p); pianoVecFree(&v_gpu); pianoVecFree(&v_fwait);
    pianoVecFree(&v_f2f); pianoVecFree(&v_flip); pianoVecFree(&v_latch_us);
    pianoVecFree(&v_p2s); pianoVecFree(&v_s2s); pianoVecFree(&v_gfreq);
    return 0;
}

static inline void pianoPrintDistJson(FILE *fp, const char *name, const PianoDist *d, int comma) {
    fprintf(fp, "  \"%s\": {\"n\": %zu, \"min\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"mean\": %.3f}%s\n",
            name, d->n, d->min_v, d->p50, d->p95, d->p99, d->max_v, d->mean, comma ? "," : "");
}

static inline void pianoPrintTraceSummaryJson(FILE *fp, const PianoTraceSummary *s) {
    fprintf(fp, "{\n");
    fprintf(fp, "  \"gpu_events\": %llu, \"gpu_wrapped\": %d,\n",
            (unsigned long long)s->gpu_events, s->gpu_wrapped);
    fprintf(fp, "  \"display_events\": %llu, \"display_wrapped\": %d,\n",
            (unsigned long long)s->display_events, s->display_wrapped);
    fprintf(fp, "  \"duration_s\": %.6f, \"avg_fps\": %.3f,\n", s->duration_s, s->avg_fps);
    fprintf(fp, "  \"shown_frames\": %llu, \"flipped_frames\": %llu, \"copied_frames\": %llu,\n",
            (unsigned long long)s->shown_frames, (unsigned long long)s->flipped_frames, (unsigned long long)s->copied_frames);
    fprintf(fp, "  \"long_frames\": %llu, \"long_frame_pct\": %.3f, \"long_frame_threshold_ms\": %.3f,\n",
            (unsigned long long)s->long_frames, s->long_frame_pct, s->long_frame_threshold_ms);
    fprintf(fp, "  \"pointer_updates\": %llu, \"held_swaps\": %llu,\n",
            (unsigned long long)s->pointer_updates, (unsigned long long)s->held_swaps);
    fprintf(fp, "  \"gpu_retire_irq\": %llu, \"gpu_retire_polled\": %llu,\n",
            (unsigned long long)s->gpu_retire_irq, (unsigned long long)s->gpu_retire_polled);
    fprintf(fp, "  \"gpu_avg_busy_permille\": %.1f, \"gpu_freq_samples\": %llu,\n",
            s->gpu_avg_busy_permille, (unsigned long long)s->gpu_freq_samples);
    pianoPrintDistJson(fp, "frame_ms", &s->frame_ms, 1);
    pianoPrintDistJson(fp, "pointer_ms", &s->pointer_ms, 1);
    pianoPrintDistJson(fp, "submit_to_program_ms", &s->submit_to_program_ms, 1);
    pianoPrintDistJson(fp, "hold_ms", &s->hold_ms, 1);
    pianoPrintDistJson(fp, "gpu_render_ms", &s->gpu_render_ms, 1);
    pianoPrintDistJson(fp, "gpu_prior_overlap_ms", &s->gpu_prior_overlap_ms, 1);
    pianoPrintDistJson(fp, "gpu_final_tail_ms", &s->gpu_final_tail_ms, 1);
    pianoPrintDistJson(fp, "fence_wait_ms", &s->fence_wait_ms, 1);
    pianoPrintDistJson(fp, "fence_to_flip_ms", &s->fence_to_flip_ms, 1);
    pianoPrintDistJson(fp, "flip_latch_ms", &s->flip_latch_ms, 1);
    pianoPrintDistJson(fp, "dpu_latch_us", &s->dpu_latch_us, 1);
    pianoPrintDistJson(fp, "program_to_shown_ms", &s->program_to_shown_ms, 1);
    pianoPrintDistJson(fp, "submit_to_shown_ms", &s->submit_to_shown_ms, 1);
    pianoPrintDistJson(fp, "gpu_freq_mhz", &s->gpu_freq_mhz, 0);
    fprintf(fp, "}\n");
}

#endif
