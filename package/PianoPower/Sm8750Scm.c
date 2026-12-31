/* SPDX-License-Identifier: MIT */
#include "Sm8750Scm.h"
#include <stddef.h>
/* Both the host tests (stdio/string) and the kext (kernel libkern) provide these; the kext recipe has no stdio.h. */
int snprintf(char *buf, size_t size, const char *format, ...);
int strcmp(const char *left, const char *right);

/* Fields are packed token by token into lines of at most SCM_TOKEN_BUDGET bytes; the event tag ("smc: <event>
 * P/N: ", at most 28 bytes for the longest event name and a 1-digit part count; the header's LINE_MAX reserves 28)
 * keeps every formatted line within SM8750_SCM_EVENT_LINE_MAX and every kext's printed line within 200 bytes. The
 * worst case (all fields at their widest, 13 tokens, 252 bytes with spaces) packs greedily into two lines. */
enum { SCM_TOKEN_BUDGET = 144, SCM_TOKEN_MAX = 64 };

typedef struct {
    char *buf;
    size_t size;
    size_t total;
    const char *event;
    unsigned parts, total_parts;
    int emit;
    size_t line_len;
    char line[SCM_TOKEN_BUDGET + 1];
} ScmPack;

static void scm_out(ScmPack *p, const char *text, size_t bytes)
{
    if (!p->emit) return;
    for (size_t i = 0; i < bytes; ++i) {
        if (p->buf && p->total + 1 < p->size) p->buf[p->total] = text[i];
        p->total++;
    }
    if (p->buf && p->size) p->buf[p->total < p->size ? p->total : p->size - 1] = 0;
}

static void scm_flush(ScmPack *p)
{
    if (!p->line_len) return;
    p->parts++;
    if (p->emit) {
        if (p->parts > 1) scm_out(p, "\n", 1);
        char tag[64];
        const int n = snprintf(tag, sizeof tag, "smc: %s %u/%u: ", p->event, p->parts, p->total_parts);
        if (n > 0) scm_out(p, tag, (size_t)n < sizeof tag ? (size_t)n : sizeof tag - 1);
        scm_out(p, p->line, p->line_len);
    }
    p->line_len = 0;
}

static void scm_token(ScmPack *p, const char *tok, size_t n)
{
    if (p->line_len && p->line_len + 1 + n > SCM_TOKEN_BUDGET) scm_flush(p);
    const size_t sep = p->line_len ? 1 : 0;
    if (p->emit) {
        size_t at = p->line_len;
        if (sep) p->line[at++] = ' ';
        for (size_t i = 0; i < n; ++i) p->line[at + i] = tok[i];
        p->line[at + n] = 0;
    }
    p->line_len += sep + n;
}

static void scm_tokens(ScmPack *p, const Sm8750SmcResult *r)
{
    char tok[SCM_TOKEN_MAX];
    int n;
    n = snprintf(tok, sizeof tok, "x0 %lld", (long long)r->x0);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "x1 %#llx", (unsigned long long)r->x1);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "x2 %#llx", (unsigned long long)r->x2);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "wq_ctx %#x", (unsigned)r->wq_ctx);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "call_ctx %#x", (unsigned)r->call_ctx);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "status %d", (int)r->status);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "calls %u", r->calls);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "interrupted %u", r->interrupted);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "session %#llx", (unsigned long long)r->session);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "min_us %u", r->resume_min_us);
    if (n > 0) scm_token(p, tok, (size_t)n);
    n = snprintf(tok, sizeof tok, "max_us %u", r->resume_max_us);
    if (n > 0) scm_token(p, tok, (size_t)n);
    if (!strcmp(p->event, SM8750_SCM_EVENT_WAITQ_STALL)) {
        n = snprintf(tok, sizeof tok, "age_us %u", r->waitq_age_us);
        if (n > 0) scm_token(p, tok, (size_t)n);
        n = snprintf(tok, sizeof tok, "polls %u", r->waitq_polls);
        if (n > 0) scm_token(p, tok, (size_t)n);
    }
}

size_t Sm8750ScmFormatEvent(char *buf, size_t size, const char *event, const Sm8750SmcResult *r)
{
    if (!buf || !size)
        return 0;
    if (!event || !r) {
        buf[0] = 0;
        return 0;
    }
    ScmPack p = {0};
    p.event = event;
    scm_tokens(&p, r);
    scm_flush(&p);
    p.buf = buf;
    p.size = size;
    p.total = 0;
    p.total_parts = p.parts;
    p.parts = 0;
    p.emit = 1;
    scm_tokens(&p, r);
    scm_flush(&p);
    return p.total;
}

/* Request policy: when is x0/x1 a success. */
typedef enum {
    NeedX0,                 /* qcom_scm_call(..., NULL) */
    NeedX0OrUnsupported,    /* KGSL: -EOPNOTSUPP from GPU_INIT_REGS is not an error */
    NeedX0AndX1,            /* "ret ? : res.result[0]" of the PAS calls */
} Policy;

#define CALL_FAST 0x80000000u     /* ARM_SMCCC_FAST_CALL */
#define CALL_SMC64 0x40000000u    /* ARM_SMCCC_SMC_64 */

static uint32_t load32(const uint32_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static void bump(uint32_t *p)
{
    __atomic_fetch_add(p, 1, __ATOMIC_RELEASE);
}

/* The wait queues of the secure world as all kexts see them. This file is compiled into each kext, and GET_WQ_CTX tells a wake once, to
 * whoever asks first (PianoA830's handler of INTID 994, or a polling waiter), so the state is one object of the whole kernel, PianoA830's
 * beside the lock's words (board/PianoA830.cpp).
 * A queue is one word, changed by compare-exchange only, so the interrupt handler needs no lock. A call that goes to sleep draws a
 * ticket. WAKE_ONE serves the oldest ticket still waiting, WAKE_ALL all of them (complete and complete_all in Qualcomm's
 * scm_waitq_flag_handler). A call that gives up marks its ticket gone, and a later wake skips it. A wake that finds nobody asleep is
 * for the call that is in the secure world just now, if any: there is one at most (the lock or its loan), and it compares `early` with
 * the value from before its SMC. Nobody else ever looks at that wake. */
#if defined(KERNEL) || defined(SM8750_SCM_SHARED_WAITQ)
extern Sm8750ScmWaitq sm8750_scm_waitq;
#define wait_queues sm8750_scm_waitq
#else
static Sm8750ScmWaitq wait_queues;
#endif

typedef union {
    uint64_t word;
    struct {
        uint16_t next, served;   /* tickets: [served, next) wait; the one at served is never gone */
        uint16_t early;          /* counts the wakes that found nobody asleep, and every WAKE_ALL */
        uint16_t gone;           /* bit i: ticket served + i gave up */
    };
} Queue;
_Static_assert(sizeof(Queue) == sizeof(uint64_t), "a queue is one atomic word");
enum { QueueTickets = 16, LoanNone = 0, LoanOffered = 1, LoanTaken = 2 };

static Queue queue_load(uint32_t context)
{
    return (Queue){.word = __atomic_load_n(&wait_queues.queue[context], __ATOMIC_ACQUIRE)};
}

/* On failure *was is the present value. */
static int queue_change(uint32_t context, Queue *was, Queue now)
{
    return __atomic_compare_exchange_n(&wait_queues.queue[context], &was->word, now.word, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void queue_skip_gone(Queue *q)
{
    for (; q->gone & 1; q->gone >>= 1)
        q->served++;
}

static void queue_wake(uint32_t context, int all)
{
    Queue was = queue_load(context), now;
    do {
        now = was;
        if (all) {
            now.served = now.next;
            now.gone = 0;
            now.early++;
        } else if (now.served == now.next) {
            now.early++;
        } else {
            now.served++;
            now.gone >>= 1;
            queue_skip_gone(&now);
        }
    } while (!queue_change(context, &was, now));
}

/* 1: asleep, with a ticket. 0: the wake came first. -1: no ticket left (each Sm8750Scm has one call at a time, and there are five). */
static int queue_join(uint32_t context, uint16_t early, uint16_t *ticket)
{
    Queue was = queue_load(context), now;
    do {
        if (was.early != early)
            return 0;
        if ((uint16_t)(was.next - was.served) >= QueueTickets)
            return -1;
        now = was;
        *ticket = now.next++;
    } while (!queue_change(context, &was, now));
    return 1;
}

static int queue_served(Queue q, uint16_t ticket)
{
    return (int16_t)(uint16_t)(q.served - ticket) > 0;
}

/* The sleeper gives up. Nonzero: a wake was given to it before that, and nobody else will get it, so the call must go on. */
static int queue_leave(uint32_t context, uint16_t ticket)
{
    Queue was = queue_load(context), now;
    do {
        if (queue_served(was, ticket))
            return 1;
        now = was;
        now.gone |= (uint16_t)(1u << (uint16_t)(ticket - now.served));
        queue_skip_gone(&now);
    } while (!queue_change(context, &was, now));
    return 0;
}

static int ops_valid(const Sm8750ScmOps *ops)
{
    return ops && ops->smc && ops->now_us && ops->sleep_us && !ops->lock == !ops->unlock && !ops->wait == !ops->wake;
}

static int loan_change(uint32_t from, uint32_t to)
{
    return __atomic_compare_exchange_n(&wait_queues.loan, &from, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* The right to enter the secure world: the lock, or for a caller with a trylock (Sm8750ScmSetLimit) also the loan of a holder that is
 * asleep in a wait queue. That holder may be waiting for the very call this caller has to resume or answer: with the lock alone both
 * would wait for ever. Past Sm8750ScmLockTryUs the plain lock decides (it takes over from a holder that shows no life). */
static void lock(Sm8750Scm *scm)
{
    const Sm8750ScmOps *ops = scm->ops;
    if (scm->trylock)
        for (uint32_t waited = 0; waited < Sm8750ScmLockTryUs; waited += Sm8750ScmWaitqPollUs) {
            if (scm->trylock(ops->cookie))
                return;
            if (loan_change(LoanOffered, LoanTaken)) {
                scm->borrowed = 1;
                return;
            }
            ops->sleep_us(ops->cookie, Sm8750ScmWaitqPollUs);
        }
    if (ops->lock)
        ops->lock(ops->cookie);
}

static void unlock(Sm8750Scm *scm)
{
    if (scm->borrowed) {
        scm->borrowed = 0;
        (void)loan_change(LoanTaken, LoanOffered);
    } else if (scm->ops->unlock) {
        scm->ops->unlock(scm->ops->cookie);
    }
}

/* One request plus its INTERRUPTED continuations (Linux __scm_smc_do_quirk): x0 = 1 and the returned x6,
 * every other register as in the request. regs holds the first non-INTERRUPTED return.
 * Yielding calls (yielding != 0) never stop on a call cap or the request's deadline while the secure world
 * answers INTERRUPTED; a resume that returned in under Sm8750ScmInterruptedFastUs is "immediate": after every
 * Sm8750ScmInterruptedWindowAfter immediate resumes the thread calls ops->sleep_us(Sm8750ScmInterruptedWindowUs)
 * (a blocking 1 ms sleep with interrupts enabled: the kexts' IOSleep(1)) so a pending interrupt can be taken
 * (a slow resume restarts that run: the window is keyed on immediate resumes), and at Sm8750ScmInterruptedDiagAfter
 * INTERRUPTED answers of the request and at doubling totals ops->log reports the stall, independent of resume speed
 * (the run of immediate resumes is reset by one slow resume; the request's total is not). Neither ends the call.
 * Only a caller that asked for a limit (Sm8750ScmSetLimit) gets Sm8750ScmTimeout, at the first INTERRUPTED answer past until.
 * Fast calls (atomic, may run in interrupt context) keep max_calls and never sleep or log. */
static Sm8750ScmStatus smc_quirk(const Sm8750Scm *scm, const uint64_t request[8], uint64_t regs[8],
                                 Sm8750SmcResult *r, uint32_t max_calls, int yielding, uint64_t until)
{
    const Sm8750ScmOps *ops = scm->ops;
    uint64_t x0 = request[0], x6 = request[6];
    uint64_t fast_run = 0, diag_next = Sm8750ScmInterruptedDiagAfter;
    for (;;) {
        if (max_calls && r->calls >= max_calls)
            return Sm8750ScmTimeout;
        for (unsigned i = 0; i < 8; i++)
            regs[i] = request[i];
        regs[0] = x0;
        regs[6] = x6;
        r->calls++;
        uint32_t dt = 0;
        uint64_t t1 = 0;
        if (yielding) {
            const uint64_t t0 = ops->now_us(ops->cookie);
            if (ops->smc(ops->cookie, regs))
                return Sm8750ScmIoError;
            t1 = ops->now_us(ops->cookie);
            const uint64_t elapsed = t1 - t0;
            dt = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
            if (!r->resume_max_us || dt > r->resume_max_us)
                r->resume_max_us = dt;
            if (!r->resume_min_us || dt < r->resume_min_us)
                r->resume_min_us = dt;
        } else if (ops->smc(ops->cookie, regs)) {
            return Sm8750ScmIoError;
        }
        if ((int64_t)regs[0] != Sm8750ScmX0Interrupted)
            return Sm8750ScmOk;
        r->interrupted++;
        x0 = Sm8750ScmX0Interrupted;
        x6 = regs[6];
        r->session = x6;
        if (!yielding)
            continue;
        r->last_resume_us = t1;
        if (ops->alive)
            ops->alive(ops->cookie);
        if (r->interrupted >= diag_next) {
            if (ops->log)
                ops->log(ops->cookie, SM8750_SCM_EVENT_STALL, r);
            diag_next = diag_next < UINT32_MAX / 2 ? diag_next * 2 : UINT32_MAX;
        }
        if (until && t1 >= until)
            return Sm8750ScmTimeout;
        if (dt < Sm8750ScmInterruptedFastUs) {
            fast_run++;
            if (fast_run % Sm8750ScmInterruptedWindowAfter == 0)
                ops->sleep_us(ops->cookie, Sm8750ScmInterruptedWindowUs);
        } else {
            fast_run = 0;
        }
    }
}

/* A wake reported by GET_WQ_CTX (QCOM_SMC_WAITQ_FLAG_WAKE_ONE/_ALL for one context). Like every WAITQ value
 * (Linux scm_get_wq_ctx and __scm_smc_do_quirk_handle_waitq store them in u32), only the low 32 bits count. */
static void note_wake(Sm8750Scm *scm, uint32_t context, uint32_t flags)
{
    if (flags != Sm8750ScmWakeOne && flags != Sm8750ScmWakeAll)
        bump(&scm->wq_bad_flags);
    else if (context >= Sm8750ScmWaitqContexts)
        bump(&scm->wq_bad_ctx);
    else {
        queue_wake(context, flags == Sm8750ScmWakeAll);
        bump(&scm->wakes[context]);
    }
}

/* GET_WQ_CTX (fast) until nothing more is pending, passing each wake on. A failing or empty
 * GET_WQ_CTX only counts as an error. Returns nonzero if an SMC could not be issued. */
static __attribute__((noinline)) int drain_wq(Sm8750Scm *scm, Sm8750SmcResult *r)
{
    static const uint64_t get_wq_ctx[8] = {SM8750_SCM_WAITQ_GET_WQ_CTX};
    for (unsigned round = 0; round < Sm8750ScmIrqMaxContexts; round++) {
        uint64_t regs[8];
        const Sm8750ScmStatus s = smc_quirk(scm, get_wq_ctx, regs, r, r->calls + Sm8750ScmFastMaxCalls, 0, 0);
        if (s || regs[0]) {
            bump(&scm->wq_errors);
            if (!s)
                __atomic_store_n(&scm->wq_last_x0, (int64_t)regs[0], __ATOMIC_RELAXED);
            return s == Sm8750ScmIoError;
        }
        note_wake(scm, (uint32_t)regs[1], (uint32_t)regs[2]);
        if (!(uint32_t)regs[3])             /* more_pending */
            return 0;
    }
    return 0;
}

/* Sleep until a wake of the wait queue is ours (our ticket is served; Linux
 * qcom_scm_wait_for_wq_completion waits without a timeout), by the interrupt handler or by polling GET_WQ_CTX
 * ourselves. No deadline: it keeps waiting until then. With the interrupt attached we poll only
 * once the wait is Sm8750ScmWaitqIrqGraceUs old: an attach that succeeded does not prove that INTID 994 is
 * delivered, and a lost edge is never repeated. GET_WQ_CTX from both sides is safe: every wake it reports is
 * passed on once, by whoever fetched it, also in another Sm8750Scm (sm8750_scm_waitq). At ages of Sm8750ScmDefaultBudgetUs
 * and doubling it calls ops->log(SM8750_SCM_EVENT_WAITQ_STALL, r) with the wait's age and poll count; it does not
 * end the call. Only until (Sm8750ScmSetLimit; 0: none) does. */
static Sm8750ScmStatus wait_wake(Sm8750Scm *scm, uint32_t context, uint16_t ticket, Sm8750SmcResult *r, uint64_t until)
{
    const Sm8750ScmOps *ops = scm->ops;
    const int interrupt = load32(&scm->irq_attached) && ops->wait;
    const uint64_t start = ops->now_us(ops->cookie);
    uint64_t stall_age = Sm8750ScmDefaultBudgetUs;
    uint32_t polls = 0;
    int poll = !interrupt;
    for (;;) {
        if (ops->alive)
            ops->alive(ops->cookie);
        if (queue_served(queue_load(context), ticket))
            return Sm8750ScmOk;
        const uint64_t age = ops->now_us(ops->cookie) - start;
        if (age >= stall_age) {
            if (ops->log) {
                r->waitq_age_us = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
                r->waitq_polls = polls;
                ops->log(ops->cookie, SM8750_SCM_EVENT_WAITQ_STALL, r);
            }
            while (stall_age <= age && stall_age <= UINT64_MAX / 2)
                stall_age *= 2;
        }
        if (!poll && age >= Sm8750ScmWaitqIrqGraceUs) {
            poll = 1;
            scm->irq_fallbacks++;
        }
        if (poll) {
            polls++;
            scm->polls++;
            if (drain_wq(scm, r))
                return queue_leave(context, ticket) ? Sm8750ScmOk : Sm8750ScmIoError;
            if (queue_served(queue_load(context), ticket))
                return Sm8750ScmOk;
        }
        if (until && start + age >= until)
            return queue_leave(context, ticket) ? Sm8750ScmOk : Sm8750ScmTimeout;
        if (interrupt)
            ops->wait(ops->cookie, scm->wakes, Sm8750ScmWaitqPollUs);
        else
            ops->sleep_us(ops->cookie, Sm8750ScmWaitqPollUs);
    }
}

/* The wait of a sleeping call: draw a ticket while nobody else can be in the secure world, then let others in for the length of the sleep.
 * With a trylock (Sm8750ScmSetLimit) the lock is given back. Every other caller keeps it, since it may be inside a sequence, and only
 * lends it to those with a trylock. Getting it back is another caller's time and does not count against the limit. */
static Sm8750ScmStatus wait_wq(Sm8750Scm *scm, uint32_t context, uint16_t early, Sm8750SmcResult *r, uint64_t *until)
{
    const Sm8750ScmOps *ops = scm->ops;
    uint16_t ticket = 0;
    const int asleep = queue_join(context, early, &ticket);
    if (asleep <= 0)
        return asleep ? Sm8750ScmWaitqError : Sm8750ScmOk;
    const int lend = !scm->trylock && ops->lock;
    if (scm->trylock)
        unlock(scm);
    else if (lend)
        (void)loan_change(LoanNone, LoanOffered);
    const Sm8750ScmStatus s = wait_wake(scm, context, ticket, r, *until);
    const uint64_t before = ops->now_us(ops->cookie);
    if (scm->trylock)
        lock(scm);
    else if (lend)
        while (!loan_change(LoanOffered, LoanNone))   /* no beat: a borrower that never comes back is a dead holder to the others */
            ops->sleep_us(ops->cookie, Sm8750ScmWaitqPollUs);
    if (*until)
        *until += ops->now_us(ops->cookie) - before;
    return s;
}

/* One locked attempt (Linux __scm_smc_do_quirk_handle_waitq): the request, its INTERRUPTED
 * continuations, and WAITQ_SLEEP -> wait -> WAITQ_RESUME(call context) until a final status. */
static __attribute__((noinline)) Sm8750ScmStatus attempt(Sm8750Scm *scm, const uint64_t request[8], Sm8750SmcResult *r)
{
    uint64_t current[8], regs[8];
    uint16_t early[Sm8750ScmWaitqContexts];
    uint64_t until = scm->limit_us ? scm->ops->now_us(scm->ops->cookie) + scm->limit_us : 0;   /* the lock is held: its wait is over */
    for (unsigned i = 0; i < 8; i++)
        current[i] = request[i];
    for (;;) {
        for (unsigned i = 0; i < Sm8750ScmWaitqContexts; i++)
            early[i] = queue_load(i).early;
        Sm8750ScmStatus s = smc_quirk(scm, current, regs, r, 0, 1, until);
        if (s)
            return s;
        r->x0 = (int64_t)regs[0];
        r->x1 = regs[1];
        r->x2 = regs[2];
        r->x3 = regs[3];
        if (r->x0 != Sm8750ScmX0WaitqSleep)
            return Sm8750ScmOk;
        r->waitq++;
        r->wq_ctx = (uint32_t)regs[1];
        r->call_ctx = (uint32_t)regs[2];
        if (r->wq_ctx >= Sm8750ScmWaitqContexts) {
            if (scm->ops->log)
                scm->ops->log(scm->ops->cookie, SM8750_SCM_EVENT_WAITQ_CTX, r);
            return Sm8750ScmWaitqError;
        }
        if ((s = wait_wq(scm, r->wq_ctx, early[r->wq_ctx], r, &until)))
            return s;
        const uint64_t resume[8] = {SM8750_SCM_WAITQ_RESUME, SM8750_SCM_ARGS(1, 0, 0, 0, 0), r->call_ctx};
        for (unsigned i = 0; i < 8; i++)
            current[i] = resume[i];
    }
}

static void record(Sm8750Scm *scm, const Sm8750SmcResult *r)
{
    lock(scm);
    scm->requests++;
    scm->smcs += r->calls;
    scm->last = *r;
    scm->history[scm->history_count % Sm8750ScmHistoryDepth] = *r;
    scm->history_count++;
    unlock(scm);
}

/* Linux __scm_smc_call: "(long)a0 ? qcom_scm_remap_error(a0) : 0" with the remap taking an int, and the PAS
 * helpers' "ret ? : res.result[0]" returned as an int. So a nonzero x0 is an error whose code is x0[31:0]
 * (a status TZ wrote as a 32-bit register still maps to -EOPNOTSUPP), and a PAS result is x1[31:0]. */
static Sm8750ScmStatus judge(const Sm8750SmcResult *r, Policy policy)
{
    if (r->x0 == Sm8750ScmX0Ok)
        return policy == NeedX0AndX1 && (uint32_t)r->x1 ? Sm8750ScmResultError : Sm8750ScmOk;
    const int32_t code = (int32_t)(uint32_t)r->x0;
    if (policy == NeedX0OrUnsupported && code == Sm8750ScmX0NotSupported)
        return Sm8750ScmOk;
    return code == Sm8750ScmX0Busy ? Sm8750ScmBusy : Sm8750ScmError;
}

/* Linux __scm_smc_do: locked attempts; EBUSY sleeps 30 ms outside the lock and retries while retry_count++ <= 20
 * (21 sleeps, 22 SMCs); the request's budget bounds only this EBUSY sleep loop (nothing is held between attempts;
 * Linux gives up there too). The WAITQ wait and the INTERRUPTED resumes have no deadline unless the caller set one. */
static Sm8750ScmStatus request_regs(Sm8750Scm *scm, uint32_t fid, uint32_t arginfo, const uint64_t args[4],
                               Sm8750SmcResult *out, Policy policy, int indirect)
{
    Sm8750SmcResult local, *r = out ? out : &local;
    const unsigned count = arginfo & 0xf;
    *r = (Sm8750SmcResult){.fid = fid, .arginfo = arginfo};
    const int count_ok = indirect ? count > 4 && count <= 10 && args && args[3] && !(args[3] & 7) : count <= 4;
    if (!scm || !ops_valid(scm->ops) || (fid & CALL_FAST) || !(fid & CALL_SMC64) || !count_ok || (count && !args)) {
        r->status = Sm8750ScmArgument;
        return Sm8750ScmArgument;
    }
    for (unsigned i = 0; i < (indirect ? 4 : count); i++)
        r->args[i] = args[i];
    const Sm8750ScmOps *ops = scm->ops;
    const uint64_t start = ops->now_us(ops->cookie);
    const uint64_t deadline = start + (scm->budget_us ? scm->budget_us : (uint32_t)Sm8750ScmDefaultBudgetUs);
    const uint64_t req[8] = {fid, arginfo, r->args[0], r->args[1], r->args[2], r->args[3], 0, 0};
    Sm8750ScmStatus s;
    for (;;) {
        lock(scm);
        s = attempt(scm, req, r);
        unlock(scm);
        if (s || r->x0 != Sm8750ScmX0Busy)
            break;
        if (r->busy > Sm8750ScmBusyRetries || ops->now_us(ops->cookie) + Sm8750ScmBusySleepUs > deadline)
            break;
        r->busy++;
        ops->sleep_us(ops->cookie, Sm8750ScmBusySleepUs);
    }
    if (!s)
        s = judge(r, policy);
    const uint64_t elapsed = ops->now_us(ops->cookie) - start;
    r->elapsed_us = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
    r->status = (int32_t)s;
    record(scm, r);
    return s;
}

static Sm8750ScmStatus request(Sm8750Scm *scm, uint32_t fid, uint32_t arginfo, const uint64_t args[4],
                               Sm8750SmcResult *out, Policy policy)
{
    return request_regs(scm, fid, arginfo, args, out, policy, 0);
}

void Sm8750ScmInit(Sm8750Scm *scm, const Sm8750ScmOps *ops)
{
    if (!scm)
        return;
    *scm = (Sm8750Scm){0};
    scm->ops = ops;
    scm->budget_us = Sm8750ScmDefaultBudgetUs;
}

void Sm8750ScmSetLimit(Sm8750Scm *scm, uint32_t limit_us, int (*trylock)(void *cookie))
{
    if (!scm)
        return;
    scm->limit_us = limit_us;
    scm->trylock = scm->ops && scm->ops->lock ? trylock : NULL;
}

void Sm8750ScmSetIrqAttached(Sm8750Scm *scm, int attached)
{
    if (scm)
        __atomic_store_n(&scm->irq_attached, attached ? 1u : 0u, __ATOMIC_RELEASE);
}

Sm8750ScmStatus Sm8750ScmCall(Sm8750Scm *scm, uint32_t fid, uint32_t arginfo, const uint64_t args[4],
                              Sm8750SmcResult *out)
{
    return request(scm, fid, arginfo, args, out, NeedX0);
}

Sm8750ScmStatus Sm8750ScmCallIndirect(Sm8750Scm *scm, uint32_t fid, uint32_t arginfo, const uint64_t regs[4],
                                      Sm8750SmcResult *out)
{
    return request_regs(scm, fid, arginfo, regs, out, NeedX0AndX1, 1);
}

Sm8750ScmStatus Sm8750ScmFastCall(Sm8750Scm *scm, uint32_t fid, uint32_t arginfo, const uint64_t args[4],
                                  Sm8750SmcResult *out)
{
    Sm8750SmcResult local, *r = out ? out : &local;
    const unsigned count = arginfo & 0xf;
    uint64_t regs[8];
    *r = (Sm8750SmcResult){.fid = fid, .arginfo = arginfo};
    if (!scm || !scm->ops || !scm->ops->smc || !(fid & CALL_FAST) || !(fid & CALL_SMC64) || count > 4 || (count && !args)) {
        r->status = Sm8750ScmArgument;
        return Sm8750ScmArgument;
    }
    for (unsigned i = 0; i < count; i++)
        r->args[i] = args[i];
    const uint64_t req[8] = {fid, arginfo, r->args[0], r->args[1], r->args[2], r->args[3], 0, 0};
    Sm8750ScmStatus s = smc_quirk(scm, req, regs, r, Sm8750ScmFastMaxCalls, 0, 0);
    if (!s) {
        r->x0 = (int64_t)regs[0];
        r->x1 = regs[1];
        r->x2 = regs[2];
        r->x3 = regs[3];
        s = r->x0 == Sm8750ScmX0WaitqSleep ? Sm8750ScmWaitqError : judge(r, NeedX0);
    }
    r->status = (int32_t)s;
    return s;
}

Sm8750ScmStatus Sm8750ScmIsAvailable(Sm8750Scm *scm, uint32_t svc, uint32_t cmd, int *available, Sm8750SmcResult *out)
{
    Sm8750SmcResult local, *r = out ? out : &local;
    /* SCM_SMC_FNID(svc, cmd) | ARM_SMCCC_OWNER_SIP << ARM_SMCCC_OWNER_SHIFT */
    const uint64_t args[4] = {0x02000000u | (svc & 0xffu) << 8 | (cmd & 0xffu)};
    if (available)
        *available = 0;
    const Sm8750ScmStatus s = request(scm, SM8750_SCM_IS_CALL_AVAIL, SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r, NeedX0);
    if (!s && available)
        *available = r->x1 != 0;
    return s;
}

Sm8750ScmStatus Sm8750ScmProbeGpu(Sm8750Scm *scm, uint32_t *mask)
{
    static const struct {
        uint8_t svc, cmd;
        uint32_t bit;
    } probes[] = {
        {Sm8750ScmSvcGpu, Sm8750ScmGpuInitRegsCmd, Sm8750ScmHasGpuInitRegs},
        {Sm8750ScmSvcMp, Sm8750ScmCpSmmuApertureCmd, Sm8750ScmHasCpAperture},
        {Sm8750ScmSvcPil, Sm8750ScmPasIsSupportedCmd, Sm8750ScmHasPasIsSupported},
    };
    Sm8750ScmStatus first = Sm8750ScmOk;
    uint32_t found = 0;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        int available = 0;
        const Sm8750ScmStatus s = Sm8750ScmIsAvailable(scm, probes[i].svc, probes[i].cmd, &available, NULL);
        if (s && !first)
            first = s;
        if (available)
            found |= probes[i].bit;
    }
    if (!first)
        found |= Sm8750ScmProbed;           /* every probe got an answer */
    if (scm)
        scm->available = found;
    if (mask)
        *mask = found;
    return first;
}

Sm8750ScmStatus Sm8750ScmWaitqInfo(Sm8750Scm *scm, uint32_t *queues, uint32_t *intid, Sm8750SmcResult *out)
{
    Sm8750SmcResult local, *r = out ? out : &local;
    const Sm8750ScmStatus s = Sm8750ScmFastCall(scm, SM8750_SCM_WAITQ_GET_INFO, 0, NULL, r);
    if (!s) {
        if (queues)
            *queues = (uint32_t)(r->x1 & 0xff);
        if (intid)
            *intid = (uint32_t)(r->x2 & 0xffff);
    }
    return s;
}

Sm8750ScmStatus Sm8750ScmGpuInitRegs(Sm8750Scm *scm, uint32_t gpu_req, Sm8750SmcResult *out)
{
    const uint64_t args[4] = {gpu_req};
    return request(scm, SM8750_SCM_GPU_INIT_REGS, SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, out, NeedX0OrUnsupported);
}

Sm8750ScmStatus Sm8750ScmSetGpuSmmuAperture(Sm8750Scm *scm, uint32_t context_bank, Sm8750SmcResult *out)
{
    const uint64_t args[4] = {0xffff0000u | (context_bank & 0xffu), 0xffffffffu, 0xffffffffu, 0xffffffffu};
    return request(scm, SM8750_SCM_CP_SMMU_APERTURE, SM8750_SCM_ARGS(4, 0, 0, 0, 0), args, out, NeedX0);
}

Sm8750ScmStatus Sm8750ScmPasIsSupported(Sm8750Scm *scm, uint32_t pas_id, int *supported, Sm8750SmcResult *out)
{
    Sm8750SmcResult local, *r = out ? out : &local;
    const uint64_t args[4] = {pas_id};
    if (supported)
        *supported = 0;
    const Sm8750ScmStatus s = request(scm, SM8750_SCM_PAS_IS_SUPPORTED, SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r, NeedX0);
    if (!s && supported)
        *supported = r->x1 != 0;
    return s;
}

Sm8750ScmStatus Sm8750ScmPasInitImage(Sm8750Scm *scm, uint32_t pas_id, uint64_t metadata_phys, Sm8750SmcResult *out)
{
    /* The metadata must be physically contiguous and 4 KiB aligned (TZ puts an XPU over it). */
    if (!metadata_phys || (metadata_phys & 0xfff)) {
        if (out)
            *out = (Sm8750SmcResult){.fid = SM8750_SCM_PAS_INIT_IMAGE, .status = Sm8750ScmArgument};
        return Sm8750ScmArgument;
    }
    const uint64_t args[4] = {pas_id, metadata_phys};
    return request(scm, SM8750_SCM_PAS_INIT_IMAGE, SM8750_SCM_ARGS(2, Sm8750ScmVal, Sm8750ScmRw, 0, 0), args, out,
                   NeedX0AndX1);
}

Sm8750ScmStatus Sm8750ScmPasMemSetup(Sm8750Scm *scm, uint32_t pas_id, uint64_t phys, uint64_t bytes,
                                     Sm8750SmcResult *out)
{
    if (!phys || !bytes || (phys & 0xfff)) {
        if (out)
            *out = (Sm8750SmcResult){.fid = SM8750_SCM_PAS_MEM_SETUP, .status = Sm8750ScmArgument};
        return Sm8750ScmArgument;
    }
    const uint64_t args[4] = {pas_id, phys, bytes};
    return request(scm, SM8750_SCM_PAS_MEM_SETUP, SM8750_SCM_ARGS(3, 0, 0, 0, 0), args, out, NeedX0AndX1);
}

Sm8750ScmStatus Sm8750ScmPasAuthAndReset(Sm8750Scm *scm, uint32_t pas_id, Sm8750SmcResult *out)
{
    const uint64_t args[4] = {pas_id};
    return request(scm, SM8750_SCM_PAS_AUTH_AND_RESET, SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, out, NeedX0AndX1);
}

Sm8750ScmStatus Sm8750ScmPasSetRemoteState(Sm8750Scm *scm, uint32_t state, uint32_t pas_id, Sm8750SmcResult *out)
{
    /* qcom_scm_pas_set_remote_state: QCOM_SCM_ARGS(2), args {state, id}, "ret ? : res.result[0]". */
    const uint64_t args[4] = {state, pas_id};
    return request(scm, SM8750_SCM_SET_REMOTE_STATE, SM8750_SCM_ARGS(2, 0, 0, 0, 0), args, out, NeedX0AndX1);
}

void Sm8750ScmWaitqIrq(void *context)
{
    Sm8750Scm *scm = (Sm8750Scm *)context;
    Sm8750SmcResult scratch = {0};
    if (!scm || !scm->ops || !scm->ops->smc)
        return;
    bump(&scm->irqs);
    (void)drain_wq(scm, &scratch);
    if (scm->ops->wake)
        scm->ops->wake(scm->ops->cookie, scm->wakes);
}

#if defined(__aarch64__)
int Sm8750ScmSmcInstruction(void *cookie, uint64_t regs[8])
{
    register uint64_t x0 __asm__("x0") = regs[0];
    register uint64_t x1 __asm__("x1") = regs[1];
    register uint64_t x2 __asm__("x2") = regs[2];
    register uint64_t x3 __asm__("x3") = regs[3];
    register uint64_t x4 __asm__("x4") = regs[4];
    register uint64_t x5 __asm__("x5") = regs[5];
    register uint64_t x6 __asm__("x6") = regs[6];
    register uint64_t x7 __asm__("x7") = regs[7];
    (void)cookie;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    regs[0] = x0;
    regs[1] = x1;
    regs[2] = x2;
    regs[3] = x3;
    regs[4] = x4;
    regs[5] = x5;
    regs[6] = x6;
    regs[7] = x7;
    return 0;
}
#endif
