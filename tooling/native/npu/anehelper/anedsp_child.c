// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-ane-dsp: the helper's child that holds the one DSP session. It opens the skeleton (../dsp-skel) over FastRPC, proves
// the session with four programs whose results it compares with the plain executor's (aneprobe.c), then translates, checks
// and runs what the helper sends (aneworker_wire.h). It sees graphs and float32 tensors, never a surface, a model file or
// the kernel service. Whatever goes wrong here ends or refuses here, and the helper computes on the CPU.
// usage: piano-ane-dsp           by the helper only: the socket is on descriptor 3
//        piano-ane-dsp --probe   by hand: the session and its proof alone, lines on stdout; status 0: the DSP passed
#ifdef PIANO_ANE_DSP_INJECT
#define PIANO_ANE_INJECT "ANE_DSP_INJECT"          // the variable that asks for failures
#endif
#include "anechild.h"
#include "anecache.h"
#include "anegraph_flat.h"
#include "anegraph_internal.h"
#include "anenpu.h"

#ifndef PIANO_ANE_DSP_WORK_SECONDS
#define PIANO_ANE_DSP_WORK_SECONDS 10                // more only for tests of large graphs on the model of the DSP
#endif
enum { kOpenSeconds = 30, kWorkSeconds = PIANO_ANE_DSP_WORK_SECONDS };       // past these the helper has given up on us long ago: leave

// Every program is run once at its build with made-up inputs, on the DSP and by the plain executor, and refused when an
// output differs by more than this part of its size: the DSP works in float16 with its own rounding, which a deep network
// adds up; up to kMostNoise when the network's own float16 rounding is as large (np_check). A program whose first run
// would keep the CPU busy past the helper's patience is not checked, so it is refused.
static const double kTolerance = 0.03, kMostNoise = 0.1, kMostWork = 2e10;      // multiplications, about a second of them

typedef struct {
    ANPlan *m;
    void *in_base, *out_base;
    size_t in_bytes, out_bytes;
    int n_in, n_out;
    const float **in;
    float **out;
    size_t *out_at;                    // where each output starts in its region
} Slot;

static Slot g_slot[kAWSlots];
static const char *g_cache_root, *g_cache_version;      // the helper's cache folder and build version, if given

static void on_abort(int sig) { (void)sig; _exit(70); }      // a refusal by a library, not a crash of ours: no crash report
static void say(const char *line) { fprintf(stderr, "dsp proof: %s\n", line); }
static void print(const char *line) { puts(line); }

static void drop(Slot *s)
{
    np_free(s->m);
    if (s->in_base) munmap(s->in_base, s->in_bytes);
    if (s->out_base) munmap(s->out_base, s->out_bytes);
    free(s->in); free(s->out); free(s->out_at);
    memset(s, 0, sizeof *s);
}

// The memory for the outputs comes with the first run.
static int take_outputs(Slot *s, const AWMessage *q, int *fd)
{
    if (s->out_base) munmap(s->out_base, s->out_bytes);
    s->out_bytes = (size_t)q->out_bytes;
    s->out_base = s->m && s->out_at[s->n_out] <= s->out_bytes ? aw_map(fd, q->out_bytes, PROT_READ | PROT_WRITE) : NULL;
    for (int i = 0; s->out_base && i < s->n_out; i++) s->out[i] = (float *)(void *)((char *)s->out_base + s->out_at[i]);
    return s->out_base ? 0 : -1;
}

static double work(const AGGraph *g)
{
    double sum = 0;
    for (int i = 0; i < g->n_in + g->n_const + g->n_units; i++) {
        const Unit *x = &g->v[i];
        const double out = (double)x->c * x->h * x->w;
        if (x->kind == kConv) sum += out * x->kh * x->kw * (x->cin / (x->groups > 0 ? x->groups : 1));
        if (x->kind == kMatMul) sum += out * g->v[x->in[0]].w;
    }
    return sum;
}

static uint32_t build(ANDevice *d, Slot *s, const AWMessage *q, int *fds, AWMessage *a)
{
    uint32_t result = kAWFailed;
    int no_memory = 0;
    AGGraph *g = NULL;
    void *flat = aw_map(&fds[0], q->job_bytes, PROT_READ);
    s->in_bytes = (size_t)q->in_bytes;
    s->in_base = aw_map(&fds[1], q->in_bytes, PROT_READ);
    if (!flat || !s->in_base) { snprintf(a->text, sizeof a->text, "shared memory: %s", strerror(errno)); goto done; }
    if (!(g = ag_flat_open(flat, (size_t)q->job_bytes))) { snprintf(a->text, sizeof a->text, "the graph block is not readable"); goto done; }
    s->n_in = g->n_in; s->n_out = g->n_out;
    s->in = calloc((size_t)g->n_in + 1, sizeof *s->in); s->out = calloc((size_t)g->n_out + 1, sizeof *s->out);
    s->out_at = calloc((size_t)g->n_out + 1, sizeof *s->out_at);
    if (!s->in || !s->out || !s->out_at || ag_flat_port(g, 0, g->n_in) > s->in_bytes) { snprintf(a->text, sizeof a->text, "tensor regions"); goto done; }
    for (int i = 0; i < g->n_in; i++) s->in[i] = (const float *)(const void *)((const char *)s->in_base + ag_flat_port(g, 0, i));
    for (int i = 0; i <= g->n_out; i++) s->out_at[i] = ag_flat_port(g, 1, i);
    if (injected("build", "nomem")) { result = kAWNoMemory; snprintf(a->text, sizeof a->text, "injected"); goto done; }
    if (work(g) > kMostWork) { result = kAWRefused; snprintf(a->text, sizeof a->text, "too large to be checked: %.1f billion multiplications", work(g) / 1e9); goto done; }
    ACConfig cc = {.root = g_cache_root, .version = g_cache_version};
    unsigned char key[32];
    const int cache = g_cache_root && g_cache_root[0];
    if (cache) {
        if (g->has_digest) memcpy(key, g->digest, 32); else acache_sha256(flat, (size_t)q->job_bytes, key);
        size_t clen = 0;
        void *cb = acache_load(&cc, "dsp", key, &clen);
        if (cb) {
            ANPlan *loaded = np_unpack(d, cb, clen, a->text, sizeof a->text);
            int nin = -1, nout = -1;
            if (loaded) np_ports(loaded, &nin, &nout);
            free(cb);
            if (loaded && nin == g->n_in && nout == g->n_out) {
                s->m = loaded;
                a->device_nodes = a->nodes = (uint32_t)np_operations(s->m);
                a->bytes = np_bytes(s->m);
                a->text[0] = 0;
                result = kAWGood;
                fprintf(stderr, "dsp cache: hit bytes=%llu ops=%d\n", (unsigned long long)a->bytes, a->device_nodes);
                goto done;
            }
            if (loaded) np_free(loaded);
        }
        fprintf(stderr, "dsp cache: miss\n");
    }
    s->m = np_build(d, g, &no_memory, a->text, sizeof a->text);
    if (!s->m) { result = no_memory ? kAWNoMemory : kAWRefused; goto done; }
    double worst;
    const int checked = np_check(s->m, g, kNPPatches, kTolerance, kMostNoise, &worst, a->text, sizeof a->text);
    if (checked) { result = checked == kNPLost ? kAWFailed : kAWRefused; goto done; }
    a->device_nodes = a->nodes = (uint32_t)np_operations(s->m);
    a->bytes = np_bytes(s->m);
    a->text[0] = 0;
    result = kAWGood;
    if (cache) {
        void *packed = NULL;
        size_t plen = 0;
        if (!np_pack(s->m, &packed, &plen)) {
            if (!acache_store(&cc, "dsp", key, packed, plen)) fprintf(stderr, "dsp cache: stored bytes=%zu\n", plen);
            free(packed);
        }
    }
done:
    ag_flat_close(g);
    if (flat) munmap(flat, (size_t)q->job_bytes);
    if (result != kAWGood) drop(s);
    return result;
}

static int probe(void)
{
    char err[200] = "";
    ANDevice *d = np_open(err, sizeof err);
    if (d) puts(np_about(d));
    const int bad = !d || np_probe(d, print, err, sizeof err);
    np_close(d);
    printf("%s%s\n", bad ? "FAIL: " : "PASS", err);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--probe")) return probe();
    if (argc >= 2) g_cache_root = argv[1];              // the helper names its cache folder and build version
    if (argc >= 3) g_cache_version = argv[2];
    if (g_cache_root && g_cache_root[0]) { ACConfig cc = {.root = g_cache_root, .version = g_cache_version}; (void)acache_maint(&cc); }
    const int one = 1;
    if (setsockopt(kAWSocket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one)) { fprintf(stderr, "piano-ane-dsp is started by piano-aned-helper\n"); return 2; }
    signal(SIGABRT, on_abort);

    alarm(kOpenSeconds);
    AWMessage up = {.kind = kAWUp, .result = kAWFailed};
    (void)injected("open", NULL);
    ANDevice *d = np_open(up.text, sizeof up.text);
    if (d) fprintf(stderr, "dsp session: %s\n", np_about(d));
    if (injected("open", "error")) snprintf(up.text, sizeof up.text, "injected");
    else if (d && !np_probe(d, say, up.text, sizeof up.text)) up.result = kAWGood;
    aw_answer(&up);
    if (up.result != kAWGood) { np_close(d); return 1; }

    AWMessage q;
    int fds[kAWMaxFds];
    while (alarm(0), aw_next(&q, fds)) {
        AWMessage a = {.slot = q.slot, .result = kAWFailed};
        Slot *s = &g_slot[q.slot % kAWSlots];
        alarm(kWorkSeconds);
        if (q.kind == kAWBuild) {
            (void)injected("build", NULL);
            drop(s);
            a.kind = kAWBuilt;
            a.result = build(d, s, &q, fds, &a);
        } else if (q.kind == kAWRun) {
            a.kind = kAWRan;
            if (q.out_bytes && take_outputs(s, &q, &fds[0])) snprintf(a.text, sizeof a.text, "outputs of slot %u", q.slot);
            else if (!s->m || !s->out_base) snprintf(a.text, sizeof a.text, "nothing in slot %u", q.slot);
            else {
#ifdef PIANO_ANE_INJECT
                memset(s->out_base, 0x55, s->out_bytes);      // what a run that ends half way leaves behind
#endif
                (void)injected("run", NULL);
                if (injected("run", "error")) snprintf(a.text, sizeof a.text, "injected");
                else if (!np_run(s->m, s->in, s->out, a.text, sizeof a.text)) { a.result = kAWGood; a.seconds = np_seconds(s->m); }
            }
        } else if (q.kind == kAWDrop) drop(s);
        else return 1;
        for (int i = 0; i < kAWMaxFds; i++) if (fds[i] >= 0) close(fds[i]);
        if (a.kind) aw_answer(&a);
        if (a.kind == kAWRan) (void)injected("ran", NULL);
    }
    alarm(kWorkSeconds);
    for (int i = 0; i < kAWSlots; i++) drop(&g_slot[i]);
    np_close(d);
    return 0;
}
