// SPDX-License-Identifier: BSD-2-Clause-Patent
// A stand-in for the PianoAne kext, inserted in front of the built piano-aned-helper (DYLD_INSERT_LIBRARIES): the program
// itself runs, with its own main loop, its children and its way out, and only its IOKit calls for the control service end
// here. Behind them are the clients. When the helper says it is ready the first client has a program made (out_9 = x * 2,
// out_10 = x + 1, x of 1 x 2 x 3 x 4: test_anecore.py's) and opens it; then one of two plans (KEXT_SIM_PLAN):
//   (default) the client asks once and waits in the call; then the two-step pipeline of an asynchronous client with
//     shared events (PianoAne control version 2): B waits for event M and computes on A's out_10, A signals M at its end;
//     B is sent first; then R, which the helper refuses after it took it (a symbol out of range). As the kext does, each
//     such call is answered at once and announced (B, A, then A's call; B's when M is reached; R's announcement, then
//     R's call); the helper must set each one's failure message at its announcement and still report each by its own
//     message only (Complete with status 0, no output, not final, then the final message): exactly one message each.
//     Then the client destroys the program and goes; the helper gets SIGTERM when everything has ended.
//   exit: a second client opens with no completion target; H (held for an event that never comes) and N (the second
//     client's, held) are announced, then F, whose call is given; while the helper maps F's surfaces (F in flight) it
//     gets SIGTERM. As the kext: F's error Complete at the helper's exit and the sweep at its close send the failure
//     messages set at the announcements, after each call's end signal; N, with none set, is lost.
//   loss: the client asks again and again, one request every 0.2 s, and says for each reply who computed it: "d" for the
//     DSP, "c" for the CPU (test_anedsp.py's two_stages layout: the compiler input's graph, which the DSP runs, and the
//     network file, which the CPU runs, differ by small constants). While the helper maps request 10's surfaces the DSP
//     child (the helper's child named piano-ane-dsp) is stopped, then killed while it holds that run; the client goes on
//     until KEXT_SIM_AFTER_S (70) seconds after that, rests KEXT_SIM_REST_S (32) seconds, then destroys the program.
//   two: a two-procedure ML Program (test_anecore.py's flex_program: main_ane_8 = x * 2 at width 8, main_ane_16 = x * 2
//     at width 16); the client asks once for procedure 1 (symbols 1 of inputs and outputs), and y = 2 x is checked.
// KEXT_SIM_WITHOUT: what this system does not have: service (no PianoAne), key (an older kext, without ForwardsWhenReady),
// version (a kext of control version 1). KEXT_SIM_BUSY=N: the first N opens find another helper attached.
// KEXT_SIM_FASTRPC: what machdep.piano_fastrpc_ready says: nothing (default: it serves), "absent", "down" (a stage before the last),
// or a number: down for the first so many readings.
// What was seen goes to stdout, with the time from each announcement to its failure message. KEXT_SIM_ID: the program's
// cache identifier; KEXT_SIM_FILE: the compiled file the create arguments name (at 0x984).
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "PianoAneControl.h"
#include "../aneabi.h"

enum { kService = 0x5e51, kConnection = 0x5e52, kArgsAt = 0x100000000, kOutAt = 0x200000000, kEventsAt = 0x400000000, kSurface = 0x190, kSurfaces = 5 };
enum { kC = 2, kH = 3, kW = 4, kRow = 64, kPlane = 192, kBytes = 512 };       // the program's strides: test_anecore.py, layout(); room for the width-16 program too
static const uint64_t kCallback = 0x1b2587554ull, kRefcon = 0x600001234560ull;      // what the first client's open names

// The calls the kext answered (their announcement and their call share the id).
typedef struct {
    const char *name;
    uint64_t id, client, txn;
    uint32_t surfaces[3];            // x, out_10, out_9 (the order of the symbols)
    int bad_symbol;                  // the helper refuses it after it took it
    int held;                        // its call is given only once M is reached
    int sets_m;                      // its end signal reaches M
    // what the kext saw
    int failure_set, completed, ended, messages, failures, signalled;
    uint32_t failure_result;
    uint64_t failure_callback, failure_refcon, failure_words[16];
    size_t failure_n;
    double announced_at;
} Call;

enum { kA, kB, kR, kHeld, kFlight, kNobody, kCalls };
#define CALL(n, i, cl, t, s0, s1, s2, ...) {.name = n, .id = i, .client = cl, .txn = t, .surfaces = {kSurface + s0, kSurface + s1, kSurface + s2}, __VA_ARGS__}
static Call C[kCalls] = {
    [kA] = CALL("signal", 40, 2, 78, 0, 1, 2, .sets_m = 1),
    [kB] = CALL("wait", 41, 2, 79, 1, 3, 4, .held = 1),
    [kR] = CALL("refused", 42, 2, 80, 0, 1, 2, .bad_symbol = 1),
    [kHeld] = CALL("held", 50, 2, 81, 0, 1, 2),
    [kFlight] = CALL("flight", 51, 2, 82, 0, 1, 2),
    [kNobody] = CALL("nobody", 52, 3, 83, 0, 1, 2),
};

typedef enum { kIdle, kCreate, kOpen, kOpenBare, kAsk, kAgain, kRest, kAnnounce, kCall, kDestroy, kGone, kEnd, kDone } Kind;
typedef struct { Kind kind; int call; } Step;
static const Step kNormal[] = {{kIdle, 0}, {kCreate, 0}, {kOpen, 0}, {kAsk, 0}, {kAnnounce, kB}, {kAnnounce, kA}, {kCall, kA}, {kCall, kB},
                               {kAnnounce, kR}, {kCall, kR}, {kDestroy, 0}, {kGone, 0}, {kEnd, 0}, {kDone, 0}};
static const Step kExit[] = {{kIdle, 0}, {kCreate, 0}, {kOpen, 0}, {kOpenBare, 0}, {kAnnounce, kHeld}, {kAnnounce, kNobody}, {kAnnounce, kFlight},
                             {kCall, kFlight}, {kDone, 0}};
static const Step kLoss[] = {{kIdle, 0}, {kCreate, 0}, {kOpen, 0}, {kAgain, 0}, {kRest, 0}, {kDestroy, 0}, {kGone, 0}, {kEnd, 0}, {kDone, 0}};
static const Step kTwo[] = {{kIdle, 0}, {kCreate, 0}, {kOpen, 0}, {kAsk, 0}, {kDestroy, 0}, {kGone, 0}, {kEnd, 0}, {kDone, 0}};
enum { kHitAt = 10 };
static const double kEvery = 0.2;

static struct {
    pthread_mutex_t lock;
    const Step *plan;
    int step, given, wake[2], maps, unmaps, extended, call_maps, two;      // given: the helper has the step's record
    int m;                                                              // event M reached
    double slowest_us;                                                  // announcement to failure message
    uint8_t args[kAneCreateArgsBytes], out[kAneCreateOutBytes];
    uint8_t surface[kSurfaces][kBytes];                                 // x, out_10, out_9, then B's out_10, out_9
    // loss
    int asked, victim;
    double due, hit_at, after_s, rest_s, back_at;                               // due: the next request; hit_at: the DSP child's end; back_at: the DSP's first reply after it
    char where[4096];
} S = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = {-1, -1}};

static int without(const char *what) { return getenv("KEXT_SIM_WITHOUT") && !strcmp(getenv("KEXT_SIM_WITHOUT"), what); }
static void u32(uint8_t *to, uint32_t v) { memcpy(to, &v, 4); }
static void u64(uint8_t *to, uint64_t v) { memcpy(to, &v, 8); }
static double now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static double now_s(void) { return now_us() / 1e6; }
static _Float16 *value(int surface, int i) { return (_Float16 *)(void *)&S.surface[surface][i / (kH * kW) * kPlane + i / kW % kH * kRow + i % kW * 2]; }
static const Step *step(void) { return &S.plan[S.step]; }
static void next_step(void) { if (step()->kind != kDone) S.step++; S.given = 0; S.call_maps = 0; (void)!write(S.wake[1], "", 1); }
static Call *call_of(uint64_t id) { for (int i = 0; i < kCalls; i++) if (C[i].id == id) return &C[i]; return NULL; }
static int index_of(uint32_t surface) { return (int)(surface - kSurface); }

static size_t record(uint8_t *to)
{
    const Step *s = step();
    PianoAneRequestHeader h = {.size = sizeof h, .kind = kPianoAneKindCall, .requestId = (uint64_t)S.step, .clientId = 1, .pid = getpid(), .process = "aned", .path = kPianoAnePathRegular,
                               .remainingMs = kPianoAneDefaultDeadlineMs};
    uint8_t *in = to + sizeof h;
    memset(to, 0, kPianoAneWaitBytes);
    switch (s->kind) {
    case kCreate:
        h.selector = kAneRegCreate; h.structIn = kAneDirBytes;
        u64(in + kAneDirArgsAddr, kArgsAt); u64(in + kAneDirArgsLen, sizeof S.args); u64(in + kAneDirOutAddr, kOutAt); u64(in + kAneDirOutLen, sizeof S.out);
        break;
    case kOpen:
    case kOpenBare:
        h.path = kPianoAnePathDirect; h.clientId = s->kind == kOpen ? 2 : 3; h.selector = kAneDirOpen; h.structIn = h.structOut = kAneOpenBytes;
        memcpy(in + kAneOpenHandle, S.out + kAneCreateOutHandle, 8);
        if (s->kind == kOpen) { u64(in + kAneOpenCallback, kCallback); u64(in + kAneOpenRefcon, kRefcon); }
        break;
    case kAsk:
    case kAgain:
        h.path = kPianoAnePathDirect; h.clientId = 2; h.selector = kAneDirRequest; h.structIn = kAneReqBytes; h.structOut = kAneReqReplyBytes; h.scalarInCount = 1; h.scalarIn[0] = 1;
        memcpy(in + kAneReqHandle, S.out + kAneCreateOutHandle, 8);
        u64(in + kAneReqTransaction, 77); u32(in + kAneReqInputCount, 1); u32(in + kAneReqOutputCount, 2);
        for (uint32_t i = 0; i < 3; i++) { u32(in + kAneReqSurfaceIds + 4 * i, kSurface + i); u32(in + kAneReqSymbolIndices + 4 * i, i ? i - 1 : 0); }
        memset(S.surface, 0xee, sizeof S.surface);
        for (int i = 0; i < kC * kH * kW; i++) *value(0, i) = (_Float16)(i * 0.25 - 2);
        if (S.two) {                                            // procedure 1: width 16, symbols 1 on both sides, x and y
            u32(in + kAneReqProcedure, 1); u32(in + kAneReqInputCount, 1); u32(in + kAneReqOutputCount, 1);
            u32(in + kAneReqSurfaceIds, kSurface); u32(in + kAneReqSymbolIndices, 1);
            u32(in + kAneReqSurfaceIds + 4, kSurface + 1); u32(in + kAneReqSymbolIndices + 4, 1);
            memset(S.surface[0], 0, sizeof S.surface[0]); memset(S.surface[1], 0xee, sizeof S.surface[1]);
            for (int c = 0; c < 2; c++) for (int y = 0; y < 4; y++) for (int x = 0; x < 16; x++) {
                const int k = (c * 4 + y) * 16 + x;
                const _Float16 v = (_Float16)((k % 23 - 11) * 0.25);
                memcpy(&S.surface[0][c * 256 + y * 64 + x * 2], &v, 2);
            }
        }
        break;
    case kAnnounce:
    case kCall: {
        // A no-wait call that names shared events (the list is the kext's: CopyIn refuses it), answered by the kext and
        // announced before its call.
        Call *c = &C[s->call];
        h.requestId = c->id; h.clientId = c->client;
        h.path = kPianoAnePathDirect; h.selector = kAneDirRequest; h.structIn = kAneReqBytes; h.structOut = kAneReqReplyBytes; h.scalarInCount = 1; h.scalarIn[0] = 0;
        h.flags = kPianoAneRequestAsync | kPianoAneRequestAnswered | (s->kind == kAnnounce ? kPianoAneRequestAnnounce : 0);
        h.remainingMs = s->kind == kAnnounce ? 0 : kPianoAneDefaultAsyncMs;
        memcpy(in + kAneReqHandle, S.out + kAneCreateOutHandle, 8);
        u64(in + kAneReqTransaction, c->txn); u32(in + kAneReqInputCount, 1); u32(in + kAneReqOutputCount, 2); u64(in + kAneReqEvents, kEventsAt);
        for (uint32_t i = 0; i < 3; i++) { u32(in + kAneReqSurfaceIds + 4 * i, c->surfaces[i]); u32(in + kAneReqSymbolIndices + 4 * i, c->bad_symbol && !i ? 99 : i ? i - 1 : 0); }
        if (s->kind == kAnnounce) c->announced_at = now_us();
        else memset(S.surface[index_of(c->surfaces[1])], 0xee, 2 * sizeof S.surface[0]);
        break; }
    case kDestroy:
        h.selector = kAneRegDestroy; h.structIn = 0x10;
        memcpy(in, S.out, 0x10);
        break;
    default: h.kind = kPianoAneKindClientClosed; h.requestId = 0; h.clientId = 2; h.selector = 0;
    }
    h.inlineBytes = h.structIn;
    memcpy(to, &h, sizeof h);
    return sizeof h + h.inlineBytes;
}

static kern_return_t wait_request(uint64_t ms, void *to, size_t *len)
{
    for (char drain[64];;) {
        size_t n = 0;
        pthread_mutex_lock(&S.lock);
        const Step *s = step();
        if (s->kind == kGone && S.given) { next_step(); s = step(); }
        if (s->kind == kEnd && !S.given) { S.given = 1; kill(getpid(), SIGTERM); }
        if (s->kind == kRest && now_s() >= S.due) { next_step(); s = step(); }
        const double early = (s->kind == kAgain && !S.given) || s->kind == kRest ? S.due - now_s() : 0;          // one request every kEvery; the rest
        if (early <= 0 && s->kind != kIdle && s->kind != kRest && s->kind < kEnd && !S.given && (s->kind != kCall || !C[s->call].held || S.m)) {      // B is held until M is reached
            if (s->kind == kAnnounce && s->call == kB) printf("kext: wait answered and held for M, signal answered\n");
            S.given = 1;
            if (*len >= kPianoAneWaitBytes) *len = n = record(to);
            if (s->kind == kAnnounce) next_step();                     // an announcement needs no answer
        }
        pthread_mutex_unlock(&S.lock);
        if (n) return KERN_SUCCESS;
        struct pollfd p = {S.wake[0], POLLIN, 0};
        const int got = poll(&p, 1, early > 0 && early * 1e3 < ms ? (int)(early * 1e3) + 1 : (int)ms);
        if (!got && early > 0) continue;
        if (got <= 0) return got ? kIOReturnAborted : kIOReturnTimeout;
        while (read(S.wake[0], drain, sizeof drain) > 0) {}
    }
}

static const char *kName[] = {[kCreate] = "create", [kOpen] = "open", [kOpenBare] = "bare open", [kAsk] = "request", [kAgain] = "request", [kDestroy] = "destroy"};

// Who computed a reply: the DSP's graph (a GOC unit is (x + bias) * scale) has out_9 = (x + 1/4) * 3.5 * 0.5 and
// out_10 = 1.5 x + 3/8, the CPU's network out_9 = 1.75 x and out_10 = 1.5 x + 1/4 (test_anedsp.py). '?': neither.
static char computed_by(void)
{
    int dsp = 1, cpu = 1;
    for (int i = 0; i < kC * kH * kW; i++) {
        const float x = (float)*value(0, i), y = (float)*value(2, i), z = (float)*value(1, i);
        dsp &= fabsf(y - (x + 0.25f) * 1.75f) < 0.01f && fabsf(z - (1.5f * x + 0.375f)) < 0.01f;
        cpu &= fabsf(y - 1.75f * x) < 0.01f && fabsf(z - (1.5f * x + 0.25f)) < 0.01f;
    }
    return dsp ? 'd' : cpu ? 'c' : '?';
}

// The helper's DSP child, by its process id: the child of this process that runs piano-ane-dsp. 0: none.
static int dsp_child(void)
{
    pid_t kids[64];
    const int n = proc_listchildpids(getpid(), kids, sizeof kids);
    for (int i = 0; i < n && i < 64; i++) {
        char name[64] = "";
        if (proc_name(kids[i], name, sizeof name) > 0 && !strcmp(name, "piano-ane-dsp")) return kids[i];
    }
    return 0;
}

static void *kill_later(void *arg)
{
    usleep(300000);                                                     // the run is in the stopped child's hands by now
    kill((pid_t)(intptr_t)arg, SIGKILL);
    return NULL;
}

// The failure message the kext sends for an answered call that ended without the helper's own (its end signal first).
static void end_without_message(Call *c)
{
    c->ended = 1;
    if (!c->failure_set) { printf("kext: %s lost (no failure message)\n", c->name); return; }
    c->signalled = 1;
    c->failures++;
    printf("kext: %s failure message sent signalled=%d\n", c->name, c->signalled);
}

static int words_right(const Call *c, const uint64_t *w, size_t n)
{
    return n > kAneAsyncState && (w[kAneAsyncTransactionLow] | w[kAneAsyncTransactionHigh] << 32) == c->txn;
}

static kern_return_t set_failure(const uint64_t *in, const uint64_t *words, size_t len)
{
    Call *c = call_of(in[0]);
    if (!c || c->ended || c->failure_set) { printf("kext: a failure message nobody needs\n"); return kIOReturnNotFound; }
    const size_t n = len / sizeof *words;
    c->failure_set = 1; c->failure_result = (uint32_t)in[1]; c->failure_callback = in[2]; c->failure_refcon = in[3]; c->failure_n = n;
    memcpy(c->failure_words, words, n * sizeof *words);
    const double took = now_us() - c->announced_at;
    if (took > S.slowest_us) S.slowest_us = took;
    printf("kext: %s failure message set result=0x%x words=%zu state=%llu target=%s transaction=%s\n", c->name, c->failure_result, n,
           n > kAneAsyncState ? words[kAneAsyncState] : 99, in[2] == kCallback && in[3] == kRefcon ? "right" : "wrong", words_right(c, words, n) ? "right" : "wrong");
    return KERN_SUCCESS;
}

static kern_return_t complete(uint64_t request, uint64_t status, const void *out, size_t len, uint64_t async_ms)
{
    const Step *s = step();
    Call *c = call_of(request);
    if (c) {
        // An answered call: its outcome goes only by a message. The kext refuses outputs or a final reply, and ends it
        // with its failure message on an error (or with nothing, if none was set).
        if (c->ended || c->completed || (s->kind != kCall || &C[s->call] != c)) { printf("kext: an answer nobody waits for\n"); return kIOReturnNotFound; }
        const int refused = status || len || async_ms == kPianoAneAsyncFinal;
        printf("kext: %s complete status=0x%x reply=%zu final=%d\n", c->name, (uint32_t)status, len, async_ms == kPianoAneAsyncFinal);
        if (!refused) { c->completed = 1; return KERN_SUCCESS; }
        end_without_message(c);
        next_step();
        return status ? KERN_SUCCESS : kIOReturnBadArgument;
    }
    if (request != (uint64_t)S.step || !S.given || s->kind == kCall || s->kind > kDestroy) { printf("kext: an answer nobody waits for\n"); return kIOReturnNotFound; }
    if (s->kind == kAgain) {
        const size_t n = strlen(S.where);
        if (status || n + 1 >= sizeof S.where) printf("kext: request %d status=0x%x\n", S.asked, (uint32_t)status);
        else S.where[n] = computed_by();
        if (S.hit_at && !S.back_at && n && S.where[n] == 'd' && S.where[n - 1] == 'c') S.back_at = now_s();
        S.due = now_s() + kEvery;
        const int more = S.hit_at ? now_s() < S.hit_at + S.after_s : S.asked < kHitAt;          // no DSP child at request 10: the end
        if (more) { S.given = 0; S.call_maps = 0; (void)!write(S.wake[1], "", 1); return KERN_SUCCESS; }
        printf("kext: where=%s\nkext: loss victim=%d requests=%d after_s=%.1f back_after_s=%.1f\n", S.where, S.victim, S.asked, now_s() - S.hit_at,
               S.back_at ? S.back_at - S.hit_at : -1.0);
        S.due = now_s() + S.rest_s;
        next_step();
        return KERN_SUCCESS;
    }
    printf("kext: %s status=0x%x reply=%zu", kName[s->kind], (uint32_t)status, len);
    if (s->kind == kAsk && !status) {
        int right = len == kAneReqReplyBytes && !memcmp((const uint8_t *)out + kAneReqReplyTransaction, &(uint64_t){77}, 8);
        if (S.two) {
            for (int c = 0; c < 2; c++) for (int y = 0; y < 4; y++) for (int x = 0; x < 16; x++) {
                _Float16 a, b;
                memcpy(&a, &S.surface[0][c * 256 + y * 64 + x * 2], 2);
                memcpy(&b, &S.surface[1][c * 256 + y * 64 + x * 2], 2);
                right &= (float)b == 2.f * (float)a;
            }
        } else for (int i = 0; i < kC * kH * kW; i++) right &= *value(1, i) == *value(0, i) + 1 && *value(2, i) == *value(0, i) * 2;
        printf(" values=%s", right ? "right" : "wrong");
    }
    printf("\n");
    if (status && s->kind < kDestroy) while (step()->kind != kDestroy && step()->kind != kDone) S.step++;
    next_step();
    return KERN_SUCCESS;
}

// The final message of an answered call: its outputs must be there, and the kext sets its end signal (A's: M) before the
// message goes, so the client's completion sees the event reached.
static kern_return_t notify(const uint64_t *in, const uint64_t *words, size_t len)
{
    Call *c = call_of(in[0]);
    if (!c || !c->completed || c->ended || in[2] != 1) { printf("kext: a message nobody waits for\n"); return kIOReturnNotFound; }
    const int b = c == &C[kB];
    int right = 1;
    for (int i = 0; i < kC * kH * kW; i++) {
        const _Float16 x = *value(b ? 1 : 0, i);
        right &= *value(index_of(c->surfaces[1]), i) == x + 1 && *value(index_of(c->surfaces[2]), i) == x * 2 && (!b || x == *value(0, i) + 1);
    }
    c->signalled = 1;
    if (c->sets_m) S.m = 1;
    c->ended = 1;
    c->messages++;
    const size_t n = len / sizeof *words;
    printf("kext: %s message result=0x%x words=%zu state=%llu target=%s values=%s signalled=%d\n", c->name, (uint32_t)in[1], n, n > kAneAsyncState ? words[kAneAsyncState] : 0,
           in[3] == kCallback && in[4] == kRefcon ? "right" : "wrong", c->bad_symbol ? "-" : right ? "right" : "wrong", c->signalled);
    next_step();
    return KERN_SUCCESS;
}

static kern_return_t method(uint32_t selector, const uint64_t *in, uint32_t n_in, const void *data, size_t len, uint64_t *out, uint32_t *n_out, void *to, size_t *to_len)
{
    static const uint8_t args[14] = {1, 2, 1, 5, 4, 5, 2, 3, 2, 0, 3, 1, 0, 0};             // scalars in, by selector; 0: not used by the helper
    if (selector >= sizeof args || !args[selector] || n_in != args[selector]) { printf("kext: selector %u with %u scalars\n", selector, n_in); return kIOReturnBadArgument; }
    switch (selector) {
    case kPianoAneSelHello:
        if (in[0] != kPianoAneControlVersion || !n_out || *n_out < 4) return kIOReturnUnsupported;
        if (without("version")) { out[0] = 1; *n_out = 1; return KERN_SUCCESS; }
        out[0] = kPianoAneControlVersion; out[1] = kPianoAneMaxInFlight; out[2] = kPianoAneMaxCopyBytes; out[3] = kPianoAneMaxCallerMapBytes; *n_out = 4;
        return KERN_SUCCESS;
    case kPianoAneSelSetReady:
        printf("kext: ready=%llu type=0x%llx arch=%.15s\n", in[0], in[1], len == kPianoAneArchBytes ? (const char *)data : "-");
        if (in[0] && step()->kind == kIdle) {
            memcpy(S.args + kAneCreateArgsCacheId, getenv("KEXT_SIM_ID"), strlen(getenv("KEXT_SIM_ID")));
            if (getenv("KEXT_SIM_FILE")) snprintf((char *)S.args + kAneCreateArgsModelPath, kAneCreateArgsText, "%s", getenv("KEXT_SIM_FILE"));
            next_step();
        }
        return KERN_SUCCESS;
    case kPianoAneSelComplete: return complete(in[0], in[1], data, len, in[4]);
    case kPianoAneSelSetAbortCompletion: return set_failure(in, data, len);
    case kPianoAneSelAsyncNotify: return notify(in, data, len);
    case kPianoAneSelExtendDeadline: S.extended++; out[0] = in[1]; *n_out = 1; return KERN_SUCCESS;
    case kPianoAneSelCopyIn: {
        const uint8_t *from = in[1] == kArgsAt ? S.args : in[1] == kOutAt ? S.out : NULL;
        if (!from || in[2] > (from == S.args ? sizeof S.args : sizeof S.out) || *to_len < in[2]) return kIOReturnNotPermitted;
        memcpy(to, from, in[2]); *to_len = in[2];
        return KERN_SUCCESS; }
    case kPianoAneSelCopyOut:
        if (in[1] != kOutAt || len > sizeof S.out) return kIOReturnNotPermitted;
        memcpy(S.out, data, len);
        return KERN_SUCCESS;
    case kPianoAneSelMapSurface:
        if (in[1] < kSurface || in[1] >= kSurface + kSurfaces || *to_len < sizeof(PianoAneSurfaceInfo)) return kIOReturnNotPermitted;
        S.maps++;
        out[0] = (uint64_t)(uintptr_t)S.surface[in[1] - kSurface]; out[1] = kBytes; out[2] = in[1]; *n_out = 3;
        memcpy(to, &(PianoAneSurfaceInfo){.allocationSize = kBytes}, sizeof(PianoAneSurfaceInfo)); *to_len = sizeof(PianoAneSurfaceInfo);
        // F in flight: the helper is told to go while it maps F's last surface.
        if (step()->kind == kCall && step()->call == kFlight && ++S.call_maps == 3) kill(getpid(), SIGTERM);
        // loss: request 10's run goes to a stopped DSP child, which is then killed
        if (step()->kind == kAgain && ++S.call_maps == 3 && ++S.asked == kHitAt && (S.victim = dsp_child()) > 0) {
            pthread_t t;
            kill(S.victim, SIGSTOP);
            S.hit_at = now_s();
            if (pthread_create(&t, NULL, kill_later, (void *)(intptr_t)S.victim) == 0) pthread_detach(t);
        }
        return KERN_SUCCESS;
    default: S.unmaps++; return KERN_SUCCESS;
    }
}

// ---- in place of IOKit's

static io_service_t get_service(mach_port_t port, CFDictionaryRef matching)
{
    const CFStringRef class = matching ? CFDictionaryGetValue(matching, CFSTR(kIOProviderClassKey)) : NULL;
    if (!class || !CFEqual(class, CFSTR(kPianoAneControlClass))) return IOServiceGetMatchingService(port, matching);
    CFRelease(matching);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (without("service")) return 0;
    const char *plan = getenv("KEXT_SIM_PLAN") ? getenv("KEXT_SIM_PLAN") : "";
    S.two = !strcmp(plan, "two");
    S.plan = S.two ? kTwo : !strcmp(plan, "exit") ? kExit : !strcmp(plan, "loss") ? kLoss : kNormal;
    S.after_s = getenv("KEXT_SIM_AFTER_S") ? atof(getenv("KEXT_SIM_AFTER_S")) : 70;
    S.rest_s = getenv("KEXT_SIM_REST_S") ? atof(getenv("KEXT_SIM_REST_S")) : 32;
    if (pipe(S.wake)) return 0;
    for (int i = 0; i < 2; i++) { fcntl(S.wake[i], F_SETFL, O_NONBLOCK); fcntl(S.wake[i], F_SETFD, FD_CLOEXEC); }
    return kService;
}
static kern_return_t service_open(io_service_t service, task_port_t task, uint32_t type, io_connect_t *out)
{
    if (service != kService) return IOServiceOpen(service, task, type, out);
    static int opens;
    if (getenv("KEXT_SIM_BUSY") && opens++ < atoi(getenv("KEXT_SIM_BUSY"))) return kIOReturnExclusiveAccess;
    printf("kext: opened\n");
    *out = kConnection;
    return KERN_SUCCESS;
}
// The helper's connection closes: the kext's sweep ends every answered call still open (its failure message after its
// end signal, or nothing if none was set); then how many messages each client got.
static kern_return_t service_close(io_connect_t connection)
{
    if (connection != kConnection) return IOServiceClose(connection);
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < kCalls; i++) if (C[i].announced_at && !C[i].ended) end_without_message(&C[i]);
    printf("kext: messages");
    for (int i = 0; i < kCalls; i++) if (C[i].announced_at) printf(" %s=%d", C[i].name, C[i].messages + C[i].failures);
    printf("\nkext: announcement to failure message slowest_us=%.0f\n", S.slowest_us);
    printf("kext: closed maps=%d unmaps=%d\n", S.maps, S.unmaps);
    pthread_mutex_unlock(&S.lock);
    return KERN_SUCCESS;
}
static CFTypeRef property(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator, IOOptionBits options)
{
    if (entry != kService) return IORegistryEntryCreateCFProperty(entry, key, allocator, options);
    return CFEqual(key, CFSTR("ForwardsWhenReady")) && !without("key") ? CFRetain(kCFBooleanTrue) : NULL;
}
static kern_return_t object_release(io_object_t object) { return object == kService ? KERN_SUCCESS : IOObjectRelease(object); }
static kern_return_t call_method(mach_port_t connection, uint32_t selector, const uint64_t *in, uint32_t n_in, const void *data, size_t len, uint64_t *out, uint32_t *n_out, void *to, size_t *to_len)
{
    if (connection != kConnection) return IOConnectCallMethod(connection, selector, in, n_in, data, len, out, n_out, to, to_len);
    if (selector == kPianoAneSelWaitRequest) return wait_request(in[0], to, to_len);
    pthread_mutex_lock(&S.lock);
    const kern_return_t kr = method(selector, in, n_in, data, len, out, n_out, to, to_len);
    pthread_mutex_unlock(&S.lock);
    return kr;
}

static int sysctl_value(const char *name, void *old, size_t *len, void *new, size_t new_len)
{
    if (strcmp(name, "machdep.piano_fastrpc_ready")) return sysctlbyname(name, old, len, new, new_len);
    static int reads;
    const char *say = getenv("KEXT_SIM_FASTRPC") ? getenv("KEXT_SIM_FASTRPC") : "";
    if (!strcmp(say, "absent")) { errno = ENOENT; return -1; }
    const char *text = !strcmp(say, "down") || reads++ < atoi(say) ? "stage=5 (glink) up=0 error=0" : "stage=8 (serving) up=1 error=0";
    if (*len < strlen(text) + 1) { errno = ENOMEM; return -1; }
    *len = strlen(text) + 1;
    memcpy(old, text, *len);
    return 0;
}

#define INSTEAD_OF(theirs, ours) __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *ours_, *theirs_; } instead_of_##theirs = {(const void *)ours, (const void *)theirs}
INSTEAD_OF(IOServiceGetMatchingService, get_service);
INSTEAD_OF(IOServiceOpen, service_open);
INSTEAD_OF(IOServiceClose, service_close);
INSTEAD_OF(IOObjectRelease, object_release);
INSTEAD_OF(IORegistryEntryCreateCFProperty, property);
INSTEAD_OF(IOConnectCallMethod, call_method);
INSTEAD_OF(sysctlbyname, sysctl_value);
