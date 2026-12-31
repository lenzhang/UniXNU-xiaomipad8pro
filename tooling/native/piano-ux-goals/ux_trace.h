// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// ux_trace.h: the arithmetic of piano-ux-goals (README.md): the driver's flip trace (machdep.native_gop_flip_trace, GopFlipTrace.h) and
// the marks of what was done to the tablet, both on mach_absolute_time in ms, to pictures a second, gaps and delays. Pure C, no I/O:
// tests/run-tests.sh runs it on recorded traces.
//
// A picture is a present that carried the desktop's surface (base or both), was latched by the panel and belongs to a swap. A refresh
// shows the picture before it again (swap 0) and is none; a cursor-only present is none.
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double t;             // the present returned: its picture had latched
    double done;          // its swap's completion, 0 while unknown
    double latch;         // how much of t was the wait for the latch, ms
    uint32_t frame;       // the panel's own frame counter at the latch
    uint32_t swap;
    char base, latched, there;   // there 0: never read (the ring went round between two readings)
} UxPresent;

typedef struct {
    UxPresent *p;
    size_t n, cap;
    uint64_t first;       // the sequence number of p[0]
    int begun;
} UxTrace;

static inline UxPresent *uxSlot(UxTrace *tr, uint64_t seq)
{
    if (!tr->begun) { tr->begun = 1; tr->first = seq; }
    if (seq < tr->first) return NULL;
    const size_t i = (size_t)(seq - tr->first);
    if (i > 4000000) return NULL;
    if (i >= tr->cap) {
        const size_t cap = (i + 1) * 2 + 1024;
        UxPresent *p = realloc(tr->p, cap * sizeof *p);
        if (!p) return NULL;
        memset(p + tr->cap, 0, (cap - tr->cap) * sizeof *p);
        tr->p = p;
        tr->cap = cap;
    }
    if (i >= tr->n) tr->n = i + 1;
    return &tr->p[i];
}

// "7484337.337656" is 7484337.656 ms: after the point come the microseconds of the second (GopFlipTrace.h formatEntry).
static inline double uxMs(const char *text)
{
    char *end;
    const unsigned long long ms = strtoull(text, &end, 10);
    if (*end != '.' || strlen(end) < 7) return (double)ms;
    return (double)ms + (double)(strtoul(end + 4, NULL, 10) % 1000) / 1000.0;
}

// One line of the sysctl's text. 1: an entry was taken, 0: another line.
static inline int uxLine(UxTrace *tr, const char *line)
{
    unsigned long long seq;
    unsigned swap, frame, latch;
    char t[40], done[40], kind[16], flags[16] = "";
    const char *at;
    if (line[0] != '#' || sscanf(line, "#%llu t=%39s complete=%39s swap=%u %15s", &seq, t, done, &swap, kind) != 5) return 0;
    if (!(at = strstr(line, " frame=")) || sscanf(at, " frame=%u latch=%u", &frame, &latch) != 2) return 0;
    if (!(at = strstr(line, " flags=")) || sscanf(at, " flags=%15s", flags) != 1) return 0;
    UxPresent *e = uxSlot(tr, seq);
    if (!e) return 0;
    e->t = uxMs(t);
    if (uxMs(done) > 0) e->done = uxMs(done);
    e->latch = latch / 1000.0;
    e->frame = frame;
    e->swap = swap;
    e->base = !strcmp(kind, "base") || !strcmp(kind, "both");
    e->latched = strchr(flags, 'L') != NULL;
    e->there = 1;
    return 1;
}

static inline int uxPicture(const UxPresent *e) { return e->there && e->base && e->latched && e->swap; }

// The first picture later than t, NULL: none. any: a refresh counts too (the first light after a wake can be the old picture).
static inline const UxPresent *uxNext(const UxTrace *tr, double t, int any)
{
    for (size_t i = 0; i < tr->n; i++)
        if (tr->p[i].t > t && (uxPicture(&tr->p[i]) || (any && tr->p[i].there && tr->p[i].base && tr->p[i].latched))) return &tr->p[i];
    return NULL;
}

// Presents that no reading had, between a and b.
static inline unsigned uxLost(const UxTrace *tr, double a, double b)
{
    unsigned lost = 0;
    double before = -1;
    for (size_t i = 0; i < tr->n; i++) {
        if (tr->p[i].there) { before = tr->p[i].t; continue; }
        size_t k = i;
        while (k < tr->n && !tr->p[k].there) k++;
        const double after = k < tr->n ? tr->p[k].t : INFINITY;
        if (before <= b && after >= a) lost += (unsigned)(k - i);
        i = k - 1;
    }
    return lost;
}

// ---- pictures a second and the longest gap

typedef struct {
    unsigned pictures, intervals, pauses, lost;
    double time, gap, paused, headMax;
    double refreshes, frameTime;
    unsigned every[4];         // intervals of 1, 2, 3, 4 and more refreshes
    unsigned known, ready;     // intervals whose earlier completion is known; those where the next picture followed within 1.5 ms
} UxRate;

enum { UX_HEAD_MS = 100 };     // so long may a movement take to start before the wait counts as a gap

static inline void uxGap(UxRate *r, double d, double limit)
{
    if (d > r->gap) r->gap = d;
    if (d >= limit) { r->pauses++; r->paused += d; }
}

// Adds the pictures of (a, b]. The time before the first picture (over UX_HEAD_MS) and after the last (from the limit on) counts.
static inline void uxAdd(UxRate *r, const UxTrace *tr, double a, double b, double limit)
{
    const UxPresent *prev = NULL;
    r->lost += uxLost(tr, a, b);
    for (size_t i = 0; i < tr->n; i++) {
        const UxPresent *e = &tr->p[i];
        if (!uxPicture(e) || e->t <= a || e->t > b) continue;
        r->pictures++;
        if (!prev) {
            const double head = e->t - a;
            if (head > r->headMax) r->headMax = head;
            if (head > UX_HEAD_MS) { r->time += head; uxGap(r, head, limit); }
        } else {
            const double d = e->t - prev->t;
            const uint32_t k = e->frame - prev->frame;
            r->intervals++;
            r->time += d;
            if (k < 100000) {      // the counter starts again when the panel does
                r->refreshes += k;
                r->frameTime += d;
                r->every[k <= 1 ? 0 : k == 2 ? 1 : k == 3 ? 2 : 3]++;
            }
            uxGap(r, d, limit);
            if (d < limit && prev->done > 0) {
                r->known++;
                if (e->t - e->latch - prev->done < 1.5) r->ready++;
            }
        }
        prev = e;
    }
    const double tail = b - (prev ? prev->t : a);
    if (!prev || tail >= limit) { r->time += tail; uxGap(r, tail, limit); }
}

// Where a movement begun at `a` first shows: the first picture that another follows within 3 refreshes. A picture alone is the blinking
// cursor or the clock. 0: no two such pictures by b.
static inline double uxStart(const UxTrace *tr, double a, double b)
{
    const UxPresent *prev = NULL;
    for (size_t i = 0; i < tr->n && tr->p[i].t <= b; i++) {
        const UxPresent *e = &tr->p[i];
        if (!uxPicture(e) || e->t <= a) continue;
        if (prev && e->frame - prev->frame <= 3) return prev->t;
        prev = e;
    }
    return 0;
}

// Where in (a, b] the longest gap `gap` begins, in ms after a.
static inline double uxGapAt(const UxTrace *tr, double a, double b, double gap)
{
    double prev = a;
    for (size_t i = 0; i < tr->n && tr->p[i].t <= b; i++) {
        if (!uxPicture(&tr->p[i]) || tr->p[i].t <= a) continue;
        if (prev > a && tr->p[i].t - prev >= gap - 0.001) return prev - a;
        prev = tr->p[i].t;
    }
    return b - prev >= gap - 0.001 && prev > a ? prev - a : 0;
}

static inline double uxPerSecond(const UxRate *r) { return r->time > 0 ? r->intervals * 1000.0 / r->time : 0; }
static inline double uxPanelHz(const UxRate *r) { return r->frameTime > 0 ? r->refreshes * 1000.0 / r->frameTime : 0; }

// An animation started at `go`: from its first picture to the last one before the screen stands still. After a gap of `limit` or more it
// goes on only when 4 pictures follow within 150 ms: one picture alone is the clock or a cursor. 0: nothing moved within a second.
static inline int uxAnimation(const UxTrace *tr, double go, double span, double limit, double *a, double *b)
{
    const UxPresent *first = uxNext(tr, go, 0);
    if (!first || first->t > go + 1000) return 0;
    double last = first->t, lastAny = first->t;
    unsigned in = 1, all = 1;
    int ended = 0;
    for (size_t i = (size_t)(first - tr->p) + 1; i < tr->n && tr->p[i].t <= go + span; i++) {
        const UxPresent *e = &tr->p[i];
        if (!uxPicture(e)) continue;
        all++;
        lastAny = e->t;
        if (ended) continue;
        if (e->t - last >= limit) {
            unsigned more = 0;
            for (size_t k = i; k < tr->n && tr->p[k].t <= e->t + 150; k++) more += (unsigned)uxPicture(&tr->p[k]);
            if (more < 4) { ended = e->t - last >= 250; continue; }
        }
        last = e->t;
        in++;
    }
    if (in < 5 && all >= 5) last = lastAny;     // so slow that every picture stands alone: that is the animation
    *a = first->t - 0.001;
    *b = last;
    return 1;
}

// ---- delays

typedef struct { double v[256]; unsigned n; } UxSet;
static inline void uxPut(UxSet *s, double v) { if (s->n < 256) s->v[s->n++] = v; }
static inline int uxOrder(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
// Nearest rank: the smallest value that `percent` of all do not exceed.
static inline double uxRank(UxSet *s, double percent)
{
    if (!s->n) return NAN;
    qsort(s->v, s->n, sizeof s->v[0], uxOrder);
    unsigned k = (unsigned)ceil(percent / 100.0 * s->n);
    return s->v[(k ? k : 1) - 1];
}

// ---- marks: "M ms verb label [text]", and "V label reason" for a scene that could not be measured

typedef struct { double t; char verb[16], label[32], text[240]; } UxMark;
typedef struct { UxMark *m; size_t n, cap; } UxMarks;

static inline int uxMarkLine(UxMarks *ms, const char *line)
{
    UxMark m = {0};
    int used = 0;
    if (line[0] == 'M') {
        if (sscanf(line, "M %lf %15s %31s%n", &m.t, m.verb, m.label, &used) != 3) return 0;
    } else if (line[0] == 'V') {
        if (sscanf(line, "V %31s%n", m.label, &used) != 1) return 0;
        strcpy(m.verb, "void");
    } else return 0;
    while (line[used] == ' ') used++;
    snprintf(m.text, sizeof m.text, "%s", line + used);
    m.text[strcspn(m.text, "\r\n")] = 0;
    if (ms->n == ms->cap) {
        const size_t cap = ms->cap * 2 + 64;
        UxMark *p = realloc(ms->m, cap * sizeof *p);
        if (!p) return 0;
        ms->m = p;
        ms->cap = cap;
    }
    ms->m[ms->n++] = m;
    return 1;
}

// The next mark of this verb and label from index i on; `until`: not past a mark of that verb (NULL: to the end).
static inline const UxMark *uxFind(const UxMarks *ms, size_t i, const char *verb, const char *label, const char *until)
{
    for (; i < ms->n; i++) {
        if (strcmp(ms->m[i].label, label)) continue;
        if (!strcmp(ms->m[i].verb, verb)) return &ms->m[i];
        if (until && !strcmp(ms->m[i].verb, until)) return NULL;
    }
    return NULL;
}
