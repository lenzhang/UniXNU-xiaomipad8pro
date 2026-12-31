/* SPDX-License-Identifier: MIT */
/* Host model of the secure world behind SMC #0: each request is checked register by register against
 * a script, answered from it, and every register the script does not return is clobbered. The model
 * also checks the lock discipline (yielding SMCs and WAITQ waits under the lock, EBUSY sleeps outside),
 * can deliver the TZ wait-queue interrupt while the caller is parked (or never deliver it), and can
 * refuse to issue an SMC. With track_hold it also models an interrupted session the secure world holds:
 * after an INTERRUPTED answer the next SMC must be its resume (x0 = 1, x6 = the session), and the lock may
 * only be released once a final (non-INTERRUPTED) answer arrived. */
#include "../Sm8750Scm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, ...)                                                                                       \
    do {                                                                                                       \
        if (!(cond)) {                                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                                    \
            fprintf(stderr, __VA_ARGS__);                                                                      \
            fputc('\n', stderr);                                                                               \
            abort();                                                                                           \
        }                                                                                                      \
    } while (0)

enum { MaxSteps = 64, AllRegs = 0xff };

typedef struct Model Model;
typedef struct {
    uint64_t in[8];
    uint32_t in_mask;        /* registers that must match in[] */
    uint64_t out[8];
    uint32_t out_mask;       /* registers returned from out[]; the rest are clobbered */
    int repeat;              /* answer every further SMC with this step */
    int fast;                /* must be a fast call made without the caller's lock (interrupt path) */
    void (*during)(Model *); /* runs inside this SMC, after it was matched */
} Step;

struct Model {
    Step steps[MaxSteps];
    unsigned count, next, smcs;
    uint64_t now;
    uint32_t smc_cost_us;
    int held, max_held, locks;
    int parked;              /* Sm8750ScmSetLimit with a trylock: the wait of a parked call runs without the lock */
    uint32_t lock_cost_us;   /* time another holder keeps us waiting */
    int lockless;            /* ops without lock/unlock: the caller serialises, nothing to check */
    int refuse_at;           /* the smc op fails (cannot issue) at this SMC (1-based), 0 = never */
    unsigned busy_sleeps, poll_sleeps, waits, wakes_signalled;
    unsigned irq_on_wait;    /* deliver the wait-queue interrupt from this wait() (1-based), 0 = never */
    uint64_t slept_us;
    Sm8750Scm *scm;
    Step *cur;               /* the step being answered (a during() hook may change its out[]) */
    /* Sleep bookkeeping: every sleep_us call, and the ones from the INTERRUPTED window (a held interrupted call). */
    unsigned sleeps, window_sleeps;
    /* Hold model (track_hold): the secure world holds an interrupted call until a non-INTERRUPTED answer, and a
     * wait-queue call from WAITQ_SLEEP until the answer to WAITQ_RESUME (lock may not be released meanwhile). */
    int track_hold, hold, wq_hold;
    uint64_t hold_x6;
    uint32_t wq_call_ctx;
    /* log op captures. */
    unsigned stalls, waitq_logs, waitq_stalls;
    uint32_t stall_resumes[16];
    uint64_t stall_session;
    uint32_t stall_min_us, stall_max_us;
    uint64_t waitq_x1, waitq_x2;
    uint32_t waitq_log_wq, waitq_log_call;
    uint32_t waitq_stall_age[16], waitq_stall_polls[16], waitq_stall_calls[16];
    uint32_t waitq_stall_wq, waitq_stall_call;
    uint64_t waitq_stall_now[16];
    /* alive op captures: the call's first SMC time, the alive calls and the largest gap between them. */
    unsigned alive_calls;
    uint64_t call_start, alive_first_us, alive_last_us, alive_max_gap_us;
};

static int model_smc(void *cookie, uint64_t regs[8])
{
    Model *m = cookie;
    if (m->refuse_at && (int)m->smcs + 1 == m->refuse_at) {
        m->smcs++;
        return -1;                       /* nothing reached the secure world */
    }
    CHECK(m->next < m->count, "unexpected SMC #%u x0=%#llx", m->smcs, (unsigned long long)regs[0]);
    Step *s = &m->steps[m->next];
    if (!s->repeat)
        m->next++;
    if (!m->smcs)
        m->call_start = m->now;
    m->smcs++;
    if (m->track_hold && m->hold)
        CHECK(regs[0] == Sm8750ScmX0Interrupted && regs[6] == m->hold_x6,
              "SMC #%u: another request while TZ holds the interrupted call (x0 %#llx, x6 %#llx, want 1 / %#llx)", m->smcs,
              (unsigned long long)regs[0], (unsigned long long)regs[6], (unsigned long long)m->hold_x6);
    if (m->track_hold && m->wq_hold && !(regs[0] & 0x80000000u))
        CHECK(regs[0] == SM8750_SCM_WAITQ_RESUME && regs[2] == m->wq_call_ctx,
              "SMC #%u: another request while TZ holds the wait-queue call (x0 %#llx, x2 %#llx, want WAITQ_RESUME / %#x)",
              m->smcs, (unsigned long long)regs[0], (unsigned long long)regs[2], m->wq_call_ctx);
    for (unsigned i = 0; i < 8; i++)
        CHECK(!(s->in_mask & 1u << i) || regs[i] == s->in[i], "SMC #%u (step %u): x%u = %#llx, expected %#llx", m->smcs,
              (unsigned)(s - m->steps), i, (unsigned long long)regs[i], (unsigned long long)s->in[i]);
    const int fast = (regs[0] & 0x80000000u) != 0;
    CHECK(fast == s->fast, "SMC #%u: call type", m->smcs);
    /* Yielding calls run under the SCM lock; interrupt-path fast calls never take it. */
    CHECK(fast || m->lockless || m->held == 1, "SMC #%u issued without the lock", m->smcs);
    m->now += m->smc_cost_us;
    m->cur = s;
    if (s->during)
        s->during(m);
    for (unsigned i = 0; i < 8; i++)
        regs[i] = (s->out_mask & 1u << i) ? s->out[i] : 0xbad0000000000000ull | (uint64_t)i << 8 | m->smcs;
    if (m->track_hold && !fast) {
        if ((int64_t)regs[0] == Sm8750ScmX0Interrupted) {
            m->hold = 1;
            m->hold_x6 = regs[6];
            m->wq_hold = 0;
        } else if ((int64_t)regs[0] == Sm8750ScmX0WaitqSleep && (uint32_t)regs[1] < Sm8750ScmWaitqContexts) {
            m->wq_hold = 1;
            m->wq_call_ctx = (uint32_t)regs[2];
            m->hold = 0;
        } else {
            m->hold = 0;
            m->wq_hold = 0;
        }
    }
    return 0;
}

static uint64_t model_now(void *cookie)
{
    return ((Model *)cookie)->now;
}

static void model_sleep(void *cookie, uint32_t us)
{
    Model *m = cookie;
    m->sleeps++;
    if (us == Sm8750ScmBusySleepUs) {
        CHECK(m->held == 0, "EBUSY sleep with the lock held");
        m->busy_sleeps++;
    } else if (m->hold) {
        /* The INTERRUPTED window: a blocking 1 ms sleep while the call is held and the lock stays ours. */
        CHECK(us == Sm8750ScmInterruptedWindowUs && (m->lockless || m->held == 1),
              "interrupted window sleep of %u us, lock %d", us, m->held);
        m->window_sleeps++;
    } else {
        CHECK(us <= Sm8750ScmWaitqPollUs && (m->lockless || m->held == !m->parked), "WAITQ poll sleep of %u us, lock %d", us,
              m->held);
        m->poll_sleeps++;
    }
    m->slept_us += us;
    m->now += us;
}

static void model_lock(void *cookie)
{
    Model *m = cookie;
    CHECK(m->held == 0, "recursive SCM lock");
    m->now += m->lock_cost_us;
    m->held++;
    m->locks++;
    if (m->held > m->max_held)
        m->max_held = m->held;
}

static int model_trylock(void *cookie)
{
    model_lock(cookie);
    return 1;
}

static void model_unlock(void *cookie)
{
    Model *m = cookie;
    CHECK(m->held == 1, "unlock without lock");
    if (m->track_hold) {
        CHECK(m->hold == 0, "lock released while TZ holds the interrupted call (session %#llx)",
              (unsigned long long)m->hold_x6);
        CHECK(m->wq_hold == 0, "lock released while TZ holds the wait-queue call (wq_ctx %u, call_ctx %#x)",
              m->waitq_log_wq, m->wq_call_ctx);
    }
    m->held--;
}

static void model_wait(void *cookie, const void *event, uint32_t timeout_us)
{
    Model *m = cookie;
    CHECK(event == (const void *)m->scm->wakes, "wait event");
    CHECK(m->held == !m->parked, "WAITQ wait: lock %d (upstream Linux holds qcom_scm_lock here)", m->held);
    CHECK(timeout_us > 0 && timeout_us <= Sm8750ScmWaitqPollUs, "wait slice %u", timeout_us);
    m->waits++;
    if (m->irq_on_wait && m->waits == m->irq_on_wait) {
        Sm8750ScmWaitqIrq(m->scm);       /* the interrupt arrives while we are blocked */
        return;
    }
    m->now += timeout_us;
}

static void model_wake(void *cookie, const void *event)
{
    Model *m = cookie;
    CHECK(event == (const void *)m->scm->wakes, "wake event");
    m->wakes_signalled++;
}

static void model_log(void *cookie, const char *event, const Sm8750SmcResult *r)
{
    Model *m = cookie;
    if (!strcmp(event, SM8750_SCM_EVENT_STALL)) {
        CHECK(r->interrupted >= Sm8750ScmInterruptedDiagAfter, "stall logged at %u resumes", r->interrupted);
        CHECK(r->session != 0, "stall without the session");
        if (m->stalls < 16)
            m->stall_resumes[m->stalls] = r->interrupted;
        if (!m->stalls) {
            m->stall_session = r->session;
            m->stall_min_us = r->resume_min_us;
            m->stall_max_us = r->resume_max_us;
        }
        m->stalls++;
    } else if (!strcmp(event, SM8750_SCM_EVENT_WAITQ_CTX)) {
        m->waitq_logs++;
        m->waitq_x1 = r->x1;
        m->waitq_x2 = r->x2;
        m->waitq_log_wq = r->wq_ctx;
        m->waitq_log_call = r->call_ctx;
    } else if (!strcmp(event, SM8750_SCM_EVENT_WAITQ_STALL)) {
        CHECK(r->x0 == Sm8750ScmX0WaitqSleep && r->wq_ctx < Sm8750ScmWaitqContexts, "waitq-stall: x0 %lld wq_ctx %#x",
              (long long)r->x0, r->wq_ctx);
        if (m->waitq_stalls < 16) {
            m->waitq_stall_age[m->waitq_stalls] = r->waitq_age_us;
            m->waitq_stall_polls[m->waitq_stalls] = r->waitq_polls;
            m->waitq_stall_calls[m->waitq_stalls] = r->calls;
            m->waitq_stall_now[m->waitq_stalls] = m->now;
        }
        m->waitq_stall_wq = r->wq_ctx;
        m->waitq_stall_call = r->call_ctx;
        m->waitq_stalls++;
    } else {
        CHECK(0, "unknown log event %s", event);
    }
}

/* The liveness op: every call advances the beat; gaps must stay within one fake second. */
static void model_alive(void *cookie)
{
    Model *m = cookie;
    if (!m->alive_calls) {
        m->alive_first_us = m->now;
    } else {
        const uint64_t gap = m->now - m->alive_last_us;
        if (gap > m->alive_max_gap_us)
            m->alive_max_gap_us = gap;
    }
    m->alive_last_us = m->now;
    m->alive_calls++;
}

static const Sm8750ScmOps ops_template = {NULL, model_smc, model_now, model_sleep, model_lock, model_unlock, model_wait,
                                          model_wake, model_log, model_alive};

static Sm8750Scm *g_other;

static void irq_other(Model *m)
{
    (void)m;
    Sm8750ScmWaitqIrq(g_other);
}

static Sm8750ScmOps g_ops;
static Sm8750Scm g_scm;

static Model *reset(Model *m)
{
    memset(m, 0, sizeof(*m));
    m->now = 1000000;
    m->smc_cost_us = 5;
    g_ops = ops_template;
    g_ops.cookie = m;
    Sm8750ScmInit(&g_scm, &g_ops);
    m->scm = &g_scm;
    return m;
}

/* A request as the secure world must see it: x0..x5 as given, x6 = x7 = 0. */
static Step *expect(Model *m, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5)
{
    CHECK(m->count < MaxSteps, "script too long");
    Step *s = &m->steps[m->count++];
    memset(s, 0, sizeof(*s));
    const uint64_t in[8] = {x0, x1, x2, x3, x4, x5, 0, 0};
    memcpy(s->in, in, sizeof(in));
    s->in_mask = AllRegs;
    s->fast = (x0 & 0x80000000u) != 0;
    return s;
}

static Step *answer(Step *s, int64_t x0, uint64_t x1, uint64_t x2, uint64_t x3)
{
    s->out[0] = (uint64_t)x0;
    s->out[1] = x1;
    s->out[2] = x2;
    s->out[3] = x3;
    s->out_mask = 0xf;
    return s;
}

static Step *with_x6(Step *s, uint64_t x6)
{
    s->out[6] = x6;
    s->out_mask |= 1u << 6;
    return s;
}

/* INTERRUPTED continuation of the request in step 'of': x0 = 1, x6 = session, everything else unchanged. */
static Step *resume_of(Model *m, unsigned of, uint64_t session)
{
    Step *s = expect(m, 1, 0, 0, 0, 0, 0);
    memcpy(s->in, m->steps[of].in, sizeof(s->in));
    s->in[0] = 1;
    s->in[6] = session;
    s->fast = m->steps[of].fast;
    return s;
}

static void done(const Model *m)
{
    CHECK(m->next == m->count, "script not consumed: %u of %u steps", m->next, m->count);
    CHECK(m->held == 0 && m->max_held <= 1, "lock state");
}

/* A repeat step that answers success on its g_answer_after-th SMC (on the repeat step itself): the secure world
 * answers INTERRUPTED g_answer_after times (including the first request) and then succeeds. */
static unsigned g_answer_after, g_resumes_seen, g_stalls_at_answer;
static void answer_after(Model *m)
{
    if (++g_resumes_seen == g_answer_after) {
        g_stalls_at_answer = m->stalls;
        m->cur->out[0] = 0;
        m->cur->out[1] = 0;
        m->cur->out[2] = 0;
        m->cur->out[3] = 0;
    }
}

/* Alternate the SMC time between 1 ms and 4 ms (the good boots' interrupted resumes). */
static void flip_cost(Model *m)
{
    m->smc_cost_us = m->smc_cost_us == 1000 ? 4000 : 1000;
}

/* Endless INTERRUPTED with every 50th resume slow (150 us, not immediate) and the rest 20 us: the stall log follows
 * the request's total INTERRUPTED count, not the run of immediate resumes. */
static void slow_every_50th(Model *m)
{
    answer_after(m);
    m->smc_cost_us = ((g_resumes_seen + 1) % 50 == 0) ? 150 : 20;
}

/* A wake found by GET_WQ_CTX once the fake clock reaches g_wake_at_us (repeat step: error before, wake after). */
static uint64_t g_wake_at_us, g_wake_now;
static uint32_t g_wake_ctx = 1;
static unsigned g_wake_stalls_at;
static void wake_at_time(Model *m)
{
    if (m->now >= g_wake_at_us) {
        m->cur->out[0] = 0;
        m->cur->out[1] = g_wake_ctx;
        m->cur->out[2] = Sm8750ScmWakeOne;
        m->cur->out[3] = 0;
        m->cur->repeat = 0;
        m->next++;                              /* the wake consumed the repeating poll: next is WAITQ_RESUME */
        g_wake_stalls_at = m->waitq_stalls;
        g_wake_now = m->now;
    }
}
static void flip_and_answer(Model *m)
{
    flip_cost(m);
    answer_after(m);
}

/* The 10000-INTERRUPTED script: the first request and every resume answer INTERRUPTED with x6 = 0xabc until
 * g_answer_after answers; the model's time is 20 us per SMC (19.7 us measured on the 10:01 boot). */
static Model *interrupted_script(Model *m, unsigned answer_after_count, unsigned cost_us)
{
    m = reset(m);
    m->smc_cost_us = cost_us;
    g_resumes_seen = 0;
    g_stalls_at_answer = 0;
    g_answer_after = answer_after_count;
    with_x6(answer(expect(m, 0x42000202, 3, 13, 0x9d200000, 0x1900000, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0xabc);
    Step *again = with_x6(answer(resume_of(m, 0, 0xabc), Sm8750ScmX0Interrupted, 0, 0, 0), 0xabc);
    again->repeat = 1;
    again->during = answer_after;
    return m;
}

static void irq_now(Model *m)
{
    Sm8750ScmWaitqIrq(m->scm);
}

/* Failure-shape seam: the unchanged layer has no shared formatter yet; its strong definition replaces this one. */
__attribute__((weak)) size_t Sm8750ScmFormatEvent(char *buf, size_t size, const char *event, const Sm8750SmcResult *r)
{
    if (!buf || !size)
        return 0;
    return (size_t)snprintf(buf, size,
        "smc: %s: x0 %lld x1 %#llx x2 %#llx wq_ctx %#x call_ctx %#x status %d calls %u interrupted %u session %#llx "
        "min_us %u max_us %u", event, (long long)r->x0, (unsigned long long)r->x1, (unsigned long long)r->x2,
        r->wq_ctx, r->call_ctx, r->status, r->calls, r->interrupted, (unsigned long long)r->session,
        r->resume_min_us, r->resume_max_us);
}

static void event_format(void)
{
    char text[384];
    Sm8750SmcResult formatted;
    memset(&formatted, 0, sizeof(formatted));
    formatted.x0 = Sm8750ScmX0WaitqSleep;
    formatted.waitq_age_us = 2000000;
    formatted.waitq_polls = 1990;
    size_t n = Sm8750ScmFormatEvent(text, sizeof(text), SM8750_SCM_EVENT_WAITQ_STALL, &formatted);
    CHECK(n < sizeof(text) && strstr(text, "smc: waitq-stall 1/1: ") == text && strstr(text, " age_us 2000000 polls 1990") != NULL,
          "waitq-stall event text: %s", text);
    const char *others[] = {SM8750_SCM_EVENT_STALL, SM8750_SCM_EVENT_WAITQ_CTX};
    for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); ++i) {
        Sm8750ScmFormatEvent(text, sizeof(text), others[i], &formatted);
        CHECK(strstr(text, "age_us") == NULL && strstr(text, "polls") == NULL, "other event has wait age: %s", text);
    }
}

/* Worst case: every field at its maximum printed width for every event kind. Every line stays within 200 printed bytes
 * (the kext prefix and newline included), starts with the event prefix and a sequential P/N part tag, carries every
 * field, and only waitq-stall carries age_us/polls. */
static void event_worst_case(void)
{
    char text[512];
    Sm8750SmcResult r;
    memset(&r, 0, sizeof(r));
    r.x0 = -9223372036854775807LL - 1;
    r.x1 = UINT64_MAX;
    r.x2 = UINT64_MAX;
    r.wq_ctx = UINT32_MAX;
    r.call_ctx = UINT32_MAX;
    r.status = -2147483647 - 1;
    r.calls = UINT32_MAX;
    r.interrupted = UINT32_MAX;
    r.session = UINT64_MAX;
    r.resume_min_us = UINT32_MAX;
    r.resume_max_us = UINT32_MAX;
    r.waitq_age_us = UINT32_MAX;
    r.waitq_polls = UINT32_MAX;
    const char *events[] = {SM8750_SCM_EVENT_STALL, SM8750_SCM_EVENT_WAITQ_CTX, SM8750_SCM_EVENT_WAITQ_STALL};
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        memset(text, 0xaa, sizeof(text));
        const size_t n = Sm8750ScmFormatEvent(text, sizeof(text), events[i], &r);
        CHECK(n < sizeof(text) && strlen(text) == n, "event worst case length: %zu vs %zu", n, strlen(text));
        unsigned lines = 0, total = 0;
        const char *p = text;
        while (*p) {
            const char *e = strchr(p, '\n');
            const size_t len = e ? (size_t)(e - p) : strlen(p);
            CHECK(len > 0 && len <= SM8750_SCM_EVENT_LINE_MAX, "line longer than the event budget: %zu: %.80s", len, p);
            CHECK(strlen("PianoPower: adsp: ") + len + 1 <= 200, "prefixed line longer than 200: %zu", len);
            char line[256];
            CHECK(len < sizeof(line), "line fits scratch");
            memcpy(line, p, len);
            line[len] = 0;
            char head[64];
            snprintf(head, sizeof(head), "smc: %s ", events[i]);
            const size_t hl = strlen(head);
            CHECK(strncmp(line, head, hl) == 0, "event line prefix: %s", line);
            unsigned part = 0, parts = 0;
            CHECK(line[hl] && sscanf(line + hl, "%u/%u: ", &part, &parts) == 2, "event part tag: %s", line);
            if (!lines) total = parts;
            CHECK(parts == total, "event total parts %u vs %u", parts, total);
            ++lines;
            CHECK(part == lines && part <= total, "event part %u of %u at line %u", part, total, lines);
            p = e ? e + 1 : p + len;
        }
        CHECK(lines > 0 && lines == total, "event lines %u vs total %u", lines, total);
        const char *fields[] = {"x0 -9223372036854775808", "x1 0xffffffffffffffff", "x2 0xffffffffffffffff",
                                "wq_ctx 0xffffffff", "call_ctx 0xffffffff", "status -2147483648",
                                "calls 4294967295", "interrupted 4294967295", "session 0xffffffffffffffff",
                                "min_us 4294967295", "max_us 4294967295"};
        for (unsigned f = 0; f < sizeof(fields) / sizeof(fields[0]); ++f)
            CHECK(strstr(text, fields[f]) != NULL, "event field missing: %s", fields[f]);
        const int wait = !strcmp(events[i], SM8750_SCM_EVENT_WAITQ_STALL);
        CHECK((strstr(text, "age_us 4294967295") != NULL) == wait, "waitq-stall age_us presence: %s", text);
        CHECK((strstr(text, "polls 4294967295") != NULL) == wait, "waitq-stall polls presence: %s", text);
    }
}

int main(void)
{
    Model model, *m;
    Sm8750SmcResult r;
    Sm8750ScmStatus s;

    event_format();
    event_worst_case();

    /* Function ids and argument words as Linux builds them. */
    CHECK(SM8750_SCM_GPU_INIT_REGS == 0x42002801u && SM8750_SCM_IS_CALL_AVAIL == 0x42000601u &&
              SM8750_SCM_CP_SMMU_APERTURE == 0x42000c1bu && SM8750_SCM_PAS_INIT_IMAGE == 0x42000201u &&
              SM8750_SCM_PAS_MEM_SETUP == 0x42000202u && SM8750_SCM_PAS_AUTH_AND_RESET == 0x42000205u &&
              SM8750_SCM_PAS_IS_SUPPORTED == 0x42000207u && SM8750_SCM_WAITQ_RESUME == 0x42002402u &&
              SM8750_SCM_WAITQ_GET_WQ_CTX == 0xc2002403u && SM8750_SCM_WAITQ_GET_INFO == 0xc2002404u,
          "function ids");
    CHECK(SM8750_SCM_ARGS(2, Sm8750ScmVal, Sm8750ScmRw, 0, 0) == 0x82 && SM8750_SCM_ARGS(4, 0, 0, 0, 0) == 4, "arginfo");
    CHECK((Sm8750ScmGpuAlwaysEn | Sm8750ScmGpuTsenseEn) == 0x9, "gpu_req");

    /* 1. GPU_INIT_REGS(ALWAYS_EN | TSENSE_EN): x0 == 0 is success whatever x1 holds. */
    m = reset(&model);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0, 0x1234, 0, 0);
    s = Sm8750ScmGpuInitRegs(&g_scm, Sm8750ScmGpuAlwaysEn | Sm8750ScmGpuTsenseEn, &r);
    CHECK(s == Sm8750ScmOk && r.x0 == 0 && r.x1 == 0x1234 && r.calls == 1 && r.interrupted == 0 && r.busy == 0 && m->sleeps == 0,
          "init regs: status %d x0 %lld calls %u", s, (long long)r.x0, r.calls);
    CHECK(r.fid == 0x42002801u && r.arginfo == 1 && r.args[0] == 9 && r.status == Sm8750ScmOk, "result record");
    CHECK(g_scm.last.fid == 0x42002801u && g_scm.history_count == 1 && g_scm.requests == 1 && g_scm.smcs == 1, "history");
    done(m);

    /* 2. EOPNOTSUPP (-4) from GPU_INIT_REGS is not an error (KGSL); -1 is. */
    m = reset(&model);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0NotSupported, 0, 0, 0);
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmOk && r.x0 == -4 && g_scm.last.status == Sm8750ScmOk, "init regs -4: %d", s);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmError && r.x0 == -1, "init regs -1: %d", s);
    /* A plain call treats -4 as the error it is. */
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0NotSupported, 0, 0, 0);
    const uint64_t nine[4] = {9};
    s = Sm8750ScmCall(&g_scm, SM8750_SCM_GPU_INIT_REGS, 1, nine, &r);
    CHECK(s == Sm8750ScmError && r.x0 == -4, "plain call -4: %d", s);
    done(m);

    /* 3. INTERRUPTED: resume with x0 = 1, the request's x1..x5 and the returned x6, until done. */
    m = reset(&model);
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0xabc);
    with_x6(answer(resume_of(m, 0, 0xabc), Sm8750ScmX0Interrupted, 0, 0, 0), 0xdef);
    answer(resume_of(m, 0, 0xdef), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, Sm8750ScmGpuPasId, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 3 && r.interrupted == 2 && r.x0 == 0 && r.x1 == 0, "interrupted: %d calls %u", s,
          r.calls);
    done(m);

    /* 4. INTERRUPTED past the budget: the 1 s budget no longer cuts an interrupted call (Linux __scm_smc_do_quirk);
     *    the model answers after 1200 resumes with 1 ms each (the budget expired at ~1000), and no window sleep
     *    fires because 1 ms is not an immediate resume. */
    m = reset(&model);
    m->smc_cost_us = 1000;
    g_resumes_seen = 0;
    g_answer_after = 1200;
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x77);
    Step *again = with_x6(answer(resume_of(m, 0, 0x77), Sm8750ScmX0Interrupted, 0, 0, 0), 0x77);
    again->repeat = 1;
    again->during = answer_after;
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 1201 && r.interrupted == 1200 && r.x0 == 0 && r.session == 0x77 &&
              r.elapsed_us >= 1200000 && r.elapsed_us < 1210000 && m->held == 0 && m->sleeps == 0 &&
              r.resume_min_us == 1000 && r.resume_max_us == 1000,
          "interrupted past the budget: %d calls %u interrupted %u elapsed %u", s, r.calls, r.interrupted, r.elapsed_us);

    /* 5. EBUSY: 30 ms sleeps outside the lock, Linux's retry_count++ > 20 (21 sleeps, 22 SMCs), then Busy. */
    m = reset(&model);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0Busy, 0, 0, 0)->repeat = 1;
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmBusy && r.calls == 22 && r.busy == 21 && m->busy_sleeps == 21 && m->smcs == 22 &&
              m->locks == 22 + 1 && r.x0 == -12 && r.elapsed_us >= 630000 && m->sleeps == 21,
          "ebusy: %d calls %u busy %u sleeps %u locks %d", s, r.calls, r.busy, m->busy_sleeps, m->locks);
    CHECK(g_scm.last.status == Sm8750ScmBusy, "ebusy recorded");

    /* 6. EBUSY twice, then success: the original request is reissued from scratch. */
    m = reset(&model);
    answer(expect(m, 0x42000202, 3, 13, 0x9b09a000, 0x1000, 0), Sm8750ScmX0Busy, 0, 0, 0);
    answer(expect(m, 0x42000202, 3, 13, 0x9b09a000, 0x1000, 0), Sm8750ScmX0Busy, 0, 0, 0);
    answer(expect(m, 0x42000202, 3, 13, 0x9b09a000, 0x1000, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9b09a000, 0x1000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 3 && r.busy == 2 && m->busy_sleeps == 2, "ebusy then ok: %d", s);
    done(m);

    /* 7. WAITQ without the interrupt: poll GET_WQ_CTX every millisecond (lock held, as Linux holds it while
     *    parked), ignore bad flags and other contexts, then WAITQ_RESUME(call context). */
    m = reset(&model);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x55, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);        /* nothing pending yet */
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, 0, 0);                       /* flags 0: not a wake */
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeOne, 1);        /* someone else's, more */
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);        /* ours */
    answer(expect(m, 0x42002402, 1, 0x55, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x55 && r.calls == 6, "waitq poll: %d calls %u",
          s, r.calls);
    CHECK(g_scm.wakes[1] == 1 && g_scm.wakes[0] == 1 && g_scm.wq_bad_flags == 1 && g_scm.wq_errors == 1 &&
              g_scm.wq_last_x0 == -1 && g_scm.polls == 3 && m->poll_sleeps == 2 && m->waits == 0,
          "waitq poll bookkeeping: polls %u sleeps %u", g_scm.polls, m->poll_sleeps);
    done(m);

    /* 8. WAITQ with the interrupt attached: park in wait(); the interrupt's GET_WQ_CTX wakes us; the
     *    resume itself is INTERRUPTED once. The waiter never polls. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    m->irq_on_wait = 3;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0, 7, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeAll, 0);
    with_x6(answer(expect(m, 0x42002402, 1, 7, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x99);
    answer(resume_of(m, 2, 0x99), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.interrupted == 1 && r.calls == 3 && g_scm.irqs == 1 &&
              g_scm.wakes[0] == 1 && g_scm.polls == 0 && m->waits == 3 && m->wakes_signalled == 1,
          "waitq irq: %d calls %u waits %u", s, r.calls, m->waits);
    done(m);

    /* 9. The interrupt fires before the caller parks (inside the SMC that returns WAITQ_SLEEP): the wake
     *    must not be lost, and nobody waits. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x31, 0)->during = irq_now;
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    answer(expect(m, 0x42002402, 1, 0x31, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r);
    CHECK(s == Sm8750ScmOk && m->waits == 0 && g_scm.irqs == 1 && r.waitq == 1, "early wake: %d waits %u", s, m->waits);
    done(m);

    /* 10. A stale wake from before the request does not end a new wait early. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeOne, 0);
    irq_now(m);                                                                    /* stale wake of context 0 */
    m->irq_on_wait = 2;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0, 0x12, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeOne, 0);
    answer(expect(m, 0x42002402, 1, 0x12, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && m->waits == 2 && g_scm.wakes[0] == 2, "stale wake: %d waits %u", s, m->waits);
    done(m);

    /* 11. WAITQ not woken for 2.5 s (F3): the interrupt never comes, GET_WQ_CTX polls (from the 10 ms grace on) find
     *     nothing; the wait has no deadline and the wake found at 2.5 s completes it, the lock is released. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 2500000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 3, 0);
    Step *w11 = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    w11->repeat = 1;
    w11->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 3, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 3 && m->held == 0 &&
              r.elapsed_us >= 2500000 && r.elapsed_us < 2600000 && m->waits >= 2480 && g_scm.irq_fallbacks == 1 &&
              g_scm.polls >= 2470 && g_scm.polls <= 2540 && m->poll_sleeps == 0 && m->waitq_stalls == 2 &&
              m->waitq_stall_age[0] >= 1000000 && m->waitq_stall_age[0] < 1011000 &&
              m->waitq_stall_age[1] >= 2000000 && m->waitq_stall_age[1] < 2011000 && g_wake_stalls_at == 2 &&
              g_wake_now - m->call_start >= 2500000 && m->waitq_stall_wq == 1 && m->waitq_stall_call == 3,
          "waitq 2.5 s: %d elapsed %u waits %u polls %u stalls %u age0 %u age1 %u", s, r.elapsed_us, m->waits,
          g_scm.polls, m->waitq_stalls, m->waitq_stall_age[0], m->waitq_stall_age[1]);
    done(m);

    /* 11a. An attached interrupt that is never delivered: after the grace period the waiter's own GET_WQ_CTX
     *      finds the wake, and the call completes instead of timing out. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x44, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    answer(expect(m, 0x42002402, 1, 0x44, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r);
    CHECK(s == Sm8750ScmOk && m->waits == Sm8750ScmWaitqIrqGraceUs / Sm8750ScmWaitqPollUs && g_scm.polls == 1 &&
              g_scm.irq_fallbacks == 1 && g_scm.irqs == 0 && g_scm.wakes[1] == 1 && r.calls == 3,
          "silent interrupt: %d waits %u polls %u", s, m->waits, g_scm.polls);
    done(m);

    /* 12. A wait-queue context the driver cannot track is an error, not a wait, and is logged with x1/x2 (the
     *     0x80000000 context of the 10:01 boot is the second case). */
    m = reset(&model);
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 99, 3, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmWaitqError && r.wq_ctx == 99 && r.x1 == 99 && r.x2 == 3 && r.call_ctx == 3 &&
              m->waitq_logs == 1 && m->waitq_log_wq == 99 && m->waitq_log_call == 3 && m->waitq_x1 == 99 && m->waitq_x2 == 3,
          "bad context: %d logs %u x1 %#llx x2 %#llx", s, m->waitq_logs, (unsigned long long)m->waitq_x1,
          (unsigned long long)m->waitq_x2);
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0x80000000ull, 0x123456789ull, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmWaitqError && r.wq_ctx == 0x80000000u && r.call_ctx == 0x23456789u && m->waitq_logs == 2 &&
              m->waitq_log_wq == 0x80000000u && m->waitq_log_call == 0x23456789u && m->waitq_x1 == 0x80000000ull &&
              m->waitq_x2 == 0x123456789ull,
          "10:01 bad context: %d logs %u x1 %#llx x2 %#llx", s, m->waitq_logs, (unsigned long long)m->waitq_x1,
          (unsigned long long)m->waitq_x2);
    done(m);

    /* 13. PAS results live in x1: x0 == 0 with x1 != 0 is a failure. Arguments as the ZAP loader passes them. */
    m = reset(&model);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), 0, 0x5, 0, 0);
    s = Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r);
    CHECK(s == Sm8750ScmResultError && r.x1 == 5, "pas x1: %d", s);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), 0, 0, 0, 0);
    answer(expect(m, 0x42000202, 3, 13, 0x9b09a000, 0x1000, 0), 0, 0, 0, 0);
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r) == Sm8750ScmOk, "init image");
    CHECK(Sm8750ScmPasMemSetup(&g_scm, 13, 0x9b09a000, 0x1000, &r) == Sm8750ScmOk, "mem setup");
    CHECK(Sm8750ScmPasAuthAndReset(&g_scm, 13, &r) == Sm8750ScmOk, "auth and reset");
    /* Metadata that TZ could not protect with an XPU is refused before any SMC. */
    CHECK(Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000100, &r) == Sm8750ScmArgument && r.status == Sm8750ScmArgument,
          "unaligned metadata");
    CHECK(Sm8750ScmPasMemSetup(&g_scm, 13, 0x9b09a000, 0, &r) == Sm8750ScmArgument, "empty region");
    CHECK(g_scm.history_count == 4 && g_scm.last.fid == 0x42000205u &&
              g_scm.history[(g_scm.history_count - 1) % Sm8750ScmHistoryDepth].fid == 0x42000205u,
          "history after PAS");
    done(m);

    /* 14. is_available and the GPU probe: x2 = SiP owner | svc << 8 | cmd, available when x1 != 0. */
    m = reset(&model);
    answer(expect(m, 0x42000601, 1, 0x02002801, 0, 0, 0), 0, 1, 0, 0);
    answer(expect(m, 0x42000601, 1, 0x02000c1b, 0, 0, 0), 0, 0, 0, 0);
    answer(expect(m, 0x42000601, 1, 0x02000207, 0, 0, 0), 0, 1, 0, 0);
    uint32_t mask = 0;
    s = Sm8750ScmProbeGpu(&g_scm, &mask);
    CHECK(s == Sm8750ScmOk && mask == (Sm8750ScmHasGpuInitRegs | Sm8750ScmHasPasIsSupported | Sm8750ScmProbed) &&
              g_scm.available == mask,
          "probe: %d mask %#x", s, mask);
    answer(expect(m, 0x42000601, 1, 0x02002801, 0, 0, 0), Sm8750ScmX0Error, 1, 0, 0);
    int available = 1;
    s = Sm8750ScmIsAvailable(&g_scm, Sm8750ScmSvcGpu, Sm8750ScmGpuInitRegsCmd, &available, &r);
    CHECK(s == Sm8750ScmError && available == 0, "is_available error: %d", s);
    answer(expect(m, 0x42000207, 1, 13, 0, 0, 0), 0, 1, 0, 0);
    int supported = 0;
    CHECK(Sm8750ScmPasIsSupported(&g_scm, 13, &supported, &r) == Sm8750ScmOk && supported == 1, "pas supported");
    done(m);

    /* 15. CP_SMMU_APERTURE_ID for context bank 0. */
    m = reset(&model);
    answer(expect(m, 0x42000c1b, 4, 0xffff0000, 0xffffffff, 0xffffffff, 0xffffffff), 0, 0x42, 0, 0);
    CHECK(Sm8750ScmSetGpuSmmuAperture(&g_scm, 0, &r) == Sm8750ScmOk, "aperture");
    done(m);

    /* 16. Fast calls: no lock, no budget; WAITQ_SLEEP is illegal there; the call type must match the entry. */
    m = reset(&model);
    answer(expect(m, 0xc2002404, 0, 0, 0, 0, 0), 0, 0x102, 994, 0);
    uint32_t queues = 0, intid = 0;
    s = Sm8750ScmWaitqInfo(&g_scm, &queues, &intid, &r);
    CHECK(s == Sm8750ScmOk && queues == 2 && intid == 994 && m->locks == 0, "waitq info: %d q %u irq %u", s, queues, intid);
    answer(expect(m, 0xc2002404, 0, 0, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0, 0, 0);
    CHECK(Sm8750ScmFastCall(&g_scm, SM8750_SCM_WAITQ_GET_INFO, 0, NULL, &r) == Sm8750ScmWaitqError, "fast waitq");
    CHECK(Sm8750ScmFastCall(&g_scm, SM8750_SCM_GPU_INIT_REGS, 1, nine, &r) == Sm8750ScmArgument, "yielding id as fast");
    CHECK(Sm8750ScmCall(&g_scm, SM8750_SCM_WAITQ_GET_INFO, 0, NULL, &r) == Sm8750ScmArgument, "fast id as yielding");
    CHECK(Sm8750ScmCall(&g_scm, 0x02002801, 1, nine, &r) == Sm8750ScmArgument, "SMC32 id");
    CHECK(Sm8750ScmCall(&g_scm, SM8750_SCM_GPU_INIT_REGS, 5, nine, &r) == Sm8750ScmArgument, "five arguments");
    CHECK(Sm8750ScmCall(&g_scm, SM8750_SCM_GPU_INIT_REGS, 1, NULL, &r) == Sm8750ScmArgument, "missing arguments");
    CHECK(g_scm.history_count == 0, "fast calls and refused requests are not recorded");
    done(m);

    /* 17. Missing ops are refused, not dereferenced; a NULL result pointer is fine. */
    m = reset(&model);
    Sm8750ScmOps broken = g_ops;
    broken.now_us = NULL;
    Sm8750Scm scm2;
    Sm8750ScmInit(&scm2, &broken);
    CHECK(Sm8750ScmGpuInitRegs(&scm2, 9, &r) == Sm8750ScmArgument && m->smcs == 0, "missing now_us");
    broken = g_ops;
    broken.unlock = NULL;
    Sm8750ScmInit(&scm2, &broken);
    CHECK(Sm8750ScmGpuInitRegs(&scm2, 9, NULL) == Sm8750ScmArgument, "lock without unlock");
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmGpuInitRegs(&g_scm, 9, NULL) == Sm8750ScmOk && g_scm.last.calls == 1, "NULL result");
    Sm8750ScmWaitqIrq(NULL);
    done(m);

    /* 18. The history keeps the last eight requests. */
    m = reset(&model);
    for (unsigned i = 0; i < 11; i++) {
        answer(expect(m, 0x42002801, 1, i, 0, 0, 0), 0, 0, 0, 0);
        CHECK(Sm8750ScmGpuInitRegs(&g_scm, i, NULL) == Sm8750ScmOk, "loop %u", i);
    }
    CHECK(g_scm.history_count == 11 && g_scm.history[10 % Sm8750ScmHistoryDepth].args[0] == 10 &&
              g_scm.history[0].args[0] == Sm8750ScmHistoryDepth && g_scm.history[3].args[0] == 3 &&
              g_scm.last.args[0] == 10,
          "history ring");
    done(m);

    /* 19. Final status as Linux derives it: qcom_scm_remap_error((int)x0), PAS "ret ? : (int)res.result[0]".
     *     A -4 written as a 32-bit register is still EOPNOTSUPP for GPU_INIT_REGS; a zero-extended -12 is not
     *     retried (Linux compares EBUSY as 64 bits) but is reported Busy; a nonzero x0 with zero low bits is an
     *     error; a PAS result with only upper bits set is a success. */
    m = reset(&model);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0x00000000fffffffcll, 0, 0, 0);
    CHECK(Sm8750ScmGpuInitRegs(&g_scm, 9, &r) == Sm8750ScmOk && r.x0 == 0xfffffffcll, "32-bit -4");
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0x00000000fffffffcll, 0, 0, 0);
    CHECK(Sm8750ScmCall(&g_scm, SM8750_SCM_GPU_INIT_REGS, 1, nine, &r) == Sm8750ScmError, "32-bit -4, plain call");
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0x00000000fffffff4ll, 0, 0, 0);
    CHECK(Sm8750ScmGpuInitRegs(&g_scm, 9, &r) == Sm8750ScmBusy && r.calls == 1 && r.busy == 0, "32-bit -12");
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), (int64_t)0xffffffff00000000ull, 0, 0, 0);
    CHECK(Sm8750ScmGpuInitRegs(&g_scm, 9, &r) == Sm8750ScmError, "upper bits only");
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), 0, 0x100000000ull, 0, 0);
    CHECK(Sm8750ScmPasAuthAndReset(&g_scm, 13, &r) == Sm8750ScmOk && r.x1 == 0x100000000ull, "PAS result upper bits");
    done(m);

    /* 20. A probe that is refused leaves the "probed" bit clear and reports the first failure. */
    m = reset(&model);
    answer(expect(m, 0x42000601, 1, 0x02002801, 0, 0, 0), 0, 1, 0, 0);
    answer(expect(m, 0x42000601, 1, 0x02000c1b, 0, 0, 0), Sm8750ScmX0InvalidArg, 0, 0, 0);
    answer(expect(m, 0x42000601, 1, 0x02000207, 0, 0, 0), 0, 1, 0, 0);
    mask = 0;
    s = Sm8750ScmProbeGpu(&g_scm, &mask);
    CHECK(s == Sm8750ScmError && mask == (Sm8750ScmHasGpuInitRegs | Sm8750ScmHasPasIsSupported) &&
              g_scm.available == mask,
          "partial probe: %d mask %#x", s, mask);
    done(m);

    /* 21. GET_WQ_CTX naming a context outside the table is counted, not indexed; the right wake still ends the
     *     wait (polling: no interrupt attached). */
    m = reset(&model);
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x66, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 40, Sm8750ScmWakeOne, 1);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeAll, 0);
    answer(expect(m, 0x42002402, 1, 0x66, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasAuthAndReset(&g_scm, 13, &r) == Sm8750ScmOk && g_scm.wq_bad_ctx == 1 && g_scm.wakes[1] == 1 &&
              g_scm.polls == 1,
          "bad context from GET_WQ_CTX");
    done(m);

    /* 22. An SMC that cannot be issued fails the request at once, without retries, and is recorded; the same in
     *     a WAITQ poll. */
    m = reset(&model);
    m->refuse_at = 1;
    CHECK(Sm8750ScmGpuInitRegs(&g_scm, 9, &r) == Sm8750ScmIoError && r.calls == 1 && g_scm.last.status == Sm8750ScmIoError &&
              g_scm.history_count == 1,
          "refused SMC");
    done(m);
    m = reset(&model);
    m->refuse_at = 2;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0, 0x12, 0);
    CHECK(Sm8750ScmPasAuthAndReset(&g_scm, 13, &r) == Sm8750ScmIoError && r.waitq == 1 && m->held == 0,
          "refused GET_WQ_CTX poll");
    done(m);

    /* 23. Without lock ops (the caller serialises) and without wait/wake (attached interrupt or not, the waiter
     *     polls from the start). */
    m = reset(&model);
    m->lockless = 1;
    g_ops.lock = NULL;
    g_ops.unlock = NULL;
    g_ops.wait = NULL;
    g_ops.wake = NULL;
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    answer(expect(m, 0x42000201, 0x82, 13, 0x8f000000, 0, 0), Sm8750ScmX0WaitqSleep, 0, 0x21, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeOne, 0);
    answer(expect(m, 0x42002402, 1, 0x21, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasInitImage(&g_scm, 13, 0x8f000000, &r) == Sm8750ScmOk && m->locks == 0 && g_scm.polls == 1 &&
              g_scm.irq_fallbacks == 0 && m->waits == 0,
          "lock-less, no wait op");
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    Sm8750ScmWaitqIrq(&g_scm);                                  /* no wake op: counts only */
    CHECK(g_scm.irqs == 1 && g_scm.wakes[1] == 1 && m->wakes_signalled == 0, "interrupt without wake op");
    done(m);

    /* 24. A budget too short for 20 EBUSY sleeps ends with Busy before the next sleep would cross it. */
    m = reset(&model);
    g_scm.budget_us = 100000;
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0Busy, 0, 0, 0)->repeat = 1;
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmBusy && r.calls == 4 && r.busy == 3 && r.elapsed_us < 100000 && m->held == 0,
          "short budget: %d calls %u busy %u", s, r.calls, r.busy);

    /* 25. In interrupt context the handler is bounded: at most 16 GET_WQ_CTX per interrupt however long TZ keeps
     *     reporting more pending, then one wake. A fast call passes its arguments in x2.. like a yielding one. */
    m = reset(&model);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0, Sm8750ScmWakeOne, 1)->repeat = 1;
    Sm8750ScmWaitqIrq(&g_scm);
    CHECK(m->smcs == Sm8750ScmIrqMaxContexts && g_scm.wakes[0] == Sm8750ScmIrqMaxContexts && m->wakes_signalled == 1 &&
              m->locks == 0,
          "bounded interrupt: %u SMCs", m->smcs);
    m = reset(&model);
    const uint64_t fast_args[4] = {0x11, 0x22};
    answer(expect(m, 0xc2002404, 2, 0x11, 0x22, 0, 0), 0, 5, 0, 0);
    CHECK(Sm8750ScmFastCall(&g_scm, SM8750_SCM_WAITQ_GET_INFO, 2, fast_args, &r) == Sm8750ScmOk && r.x1 == 5 &&
              r.args[1] == 0x22 && m->locks == 0,
          "fast call arguments");
    done(m);

    /* 26. WAITQ values are 32-bit (Linux keeps them in u32): upper bits in WAITQ_SLEEP's x1/x2 and in
     *     GET_WQ_CTX's x1..x3 are ignored, so neither the context nor more_pending is misread. */
    m = reset(&model);
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 0xabcd00000001ull, 0x9900000033ull, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 0x7700000001ull, 0x5500000001ull, 0x3300000000ull);
    answer(expect(m, 0x42002402, 1, 0x33, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasAuthAndReset(&g_scm, 13, &r) == Sm8750ScmOk && r.wq_ctx == 1 && r.call_ctx == 0x33 &&
              g_scm.wakes[1] == 1 && g_scm.wq_bad_flags == 0 && m->smcs == 3,
          "32-bit WAITQ values");
    done(m);

    /* 27. SET_REMOTE_STATE(ZAP resume, 13) as qcom_scm_pas_set_remote_state issues it: BOOT svc, ARGS(2) = {state, id};
     *     like the PAS calls it fails on x1[31:0] != 0, and it takes the WAITQ path like any yielding call (polling,
     *     then the interrupt path). */
    CHECK(SM8750_SCM_SET_REMOTE_STATE == 0x4200010au && Sm8750ScmZapShaderResume == 0, "set_remote_state id");
    m = reset(&model);
    answer(expect(m, 0x4200010a, 2, 0, 13, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasSetRemoteState(&g_scm, Sm8750ScmZapShaderResume, Sm8750ScmGpuPasId, &r) == Sm8750ScmOk &&
              r.fid == 0x4200010au && r.arginfo == 2 && r.args[0] == 0 && r.args[1] == 13 && r.calls == 1,
          "set_remote_state");
    answer(expect(m, 0x4200010a, 2, 0, 13, 0, 0), 0, 0xffffffea, 0, 0);
    CHECK(Sm8750ScmPasSetRemoteState(&g_scm, 0, 13, &r) == Sm8750ScmResultError && r.x1 == 0xffffffea,
          "set_remote_state result in x1");
    answer(expect(m, 0x4200010a, 2, 0, 13, 0, 0), Sm8750ScmX0NotSupported, 0, 0, 0);
    CHECK(Sm8750ScmPasSetRemoteState(&g_scm, 0, 13, &r) == Sm8750ScmError && r.x0 == -4,
          "set_remote_state not supported is an error");
    answer(expect(m, 0x4200010a, 2, 0, 13, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x5a, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    answer(expect(m, 0x42002402, 1, 0x5a, 0, 0, 0), 0, 0, 0, 0);
    CHECK(Sm8750ScmPasSetRemoteState(&g_scm, 0, 13, &r) == Sm8750ScmOk && r.waitq == 1 && r.calls == 3 &&
              g_scm.wakes[1] == 1 && g_scm.polls == 1,
          "set_remote_state through WAITQ");
    CHECK(g_scm.last.fid == 0x4200010au && g_scm.history_count == 4, "set_remote_state recorded");
    done(m);

    /* 28. The 10:01 boot's shape (condition 5a): 10000 immediate INTERRUPTED answers (20 us each, 30 s budget), then
     *     success after the window; must end in success, not Timeout at the old Sm8750ScmMaxCalls = 10000. */
    m = interrupted_script(&model, 10000, 20);
    g_scm.budget_us = 30u * 1000u * 1000u;
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 10001 && r.interrupted == 10000 && r.x0 == 0 && r.session == 0xabc &&
              m->held == 0 && m->sleeps == 10000 / Sm8750ScmInterruptedWindowAfter && r.resume_min_us == 20 &&
              r.resume_max_us == 20,
          "10:01 shape: status %d calls %u interrupted %u sleeps %u session %#llx elapsed %u", s, r.calls, r.interrupted,
          m->sleeps, (unsigned long long)r.session, r.elapsed_us);
    CHECK(m->stalls == 6 && m->stall_resumes[0] == 256 && m->stall_resumes[1] == 512 && m->stall_resumes[2] == 1024 &&
              m->stall_resumes[3] == 2048 && m->stall_resumes[4] == 4096 && m->stall_resumes[5] == 8192 &&
              m->stall_session == 0xabc && m->stall_min_us == 20 && m->stall_max_us == 20,
          "10:01 stalls: %u first %u second %u session %#llx min %u max %u", m->stalls, m->stall_resumes[0],
          m->stall_resumes[1], (unsigned long long)m->stall_session, m->stall_min_us, m->stall_max_us);

    /* 29. A never-ending INTERRUPTED source (condition 5b): the stall log appears at 256 and again at 512 (doubling
     *     rate limit); the call stays alive until the model answers after 560 interrupted answers. */
    m = interrupted_script(&model, 560, 20);
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 561 && r.interrupted == 560 && g_resumes_seen == 560 && m->held == 0 &&
              m->stalls == 2 && m->stall_resumes[0] == 256 && m->stall_resumes[1] == 512 && g_stalls_at_answer == 2 &&
              m->stall_session == 0xabc && m->stall_min_us == 20 && m->stall_max_us == 20 &&
              m->sleeps == 560 / Sm8750ScmInterruptedWindowAfter && r.resume_min_us == 20 && r.resume_max_us == 20 &&
              m->alive_calls >= r.interrupted && m->alive_first_us - m->call_start <= 1000000 && m->alive_max_gap_us <= 1000000,
          "never-ending: status %d calls %u interrupted %u stalls %u at-answer %u sleeps %u alive %u gap %llu", s, r.calls,
          r.interrupted, m->stalls, g_stalls_at_answer, m->sleeps, m->alive_calls, (unsigned long long)m->alive_max_gap_us);

    /* 30. Stall hook (analysis d): exactly once at 256 immediate resumes with the session and min/max resume us. */
    m = interrupted_script(&model, 300, 20);
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 301 && r.interrupted == 300 && m->stalls == 1 && m->stall_resumes[0] == 256 &&
              m->stall_session == 0xabc && m->stall_min_us == 20 && m->stall_max_us == 20 && r.session == 0xabc &&
              r.resume_min_us == 20 && r.resume_max_us == 20,
          "stall once: status %d calls %u stalls %u resumes %u session %#llx min %u max %u", s, r.calls, m->stalls,
          m->stall_resumes[0], (unsigned long long)m->stall_session, m->stall_min_us, m->stall_max_us);

    /* 30a. Stall keyed on the request's total INTERRUPTED count (F2): every 50th resume slow (150 us) would reset the
     *      old run of immediate resumes forever; the stall lines still appear at totals 256, 512 and 1024 and the call
     *      is still alive (it answers at resume 1100). 49 immediate resumes between slow ones: no window sleep. */
    m = interrupted_script(&model, 1100, 20);
    m->steps[m->count - 1].during = slow_every_50th;
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 1101 && r.interrupted == 1100 && g_resumes_seen == 1100 && m->held == 0 &&
              m->stalls == 3 && m->stall_resumes[0] == 256 && m->stall_resumes[1] == 512 && m->stall_resumes[2] == 1024 &&
              g_stalls_at_answer == 3 && m->stall_session == 0xabc && m->sleeps == 0 && r.resume_min_us == 20 &&
              r.resume_max_us == 150,
          "mixed slow stall: status %d calls %u interrupted %u stalls %u first %u second %u third %u at-answer %u sleeps %u",
          s, r.calls, r.interrupted, m->stalls, m->stall_resumes[0], m->stall_resumes[1], m->stall_resumes[2],
          g_stalls_at_answer, m->sleeps);

    /* 30b. Endless slow source (each resume 150 us on the fake clock, never "immediate"): the stall line still appears
     *      at total 256, and no window sleep fires (none are immediate). */
    m = interrupted_script(&model, 300, 150);
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 301 && r.interrupted == 300 && m->held == 0 && m->stalls == 1 &&
              m->stall_resumes[0] == 256 && g_stalls_at_answer == 1 && m->sleeps == 0 && r.resume_min_us == 150 &&
              r.resume_max_us == 150,
          "slow source stall: status %d calls %u interrupted %u stalls %u first %u at-answer %u sleeps %u", s, r.calls,
          r.interrupted, m->stalls, m->stall_resumes[0], g_stalls_at_answer, m->sleeps);

    /* 31. Good path (condition 6): answered at once is 1 SMC, 0 interrupted, no sleep; 4..61 resumes at 1..4 ms each
     *     take no added pause and no stall line. */
    m = reset(&model);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 1 && r.interrupted == 0 && m->sleeps == 0 && m->stalls == 0 && m->hold == 0,
          "at once: status %d calls %u sleeps %u", s, r.calls, m->sleeps);
    done(m);
    m = reset(&model);
    m->smc_cost_us = 4000;
    g_resumes_seen = 0;
    g_answer_after = 4;
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x31);
    Step *rep4 = with_x6(answer(resume_of(m, 0, 0x31), Sm8750ScmX0Interrupted, 0, 0, 0), 0x31);
    rep4->repeat = 1;
    rep4->during = answer_after;
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 5 && r.interrupted == 4 && m->sleeps == 0 && m->stalls == 0 &&
              r.resume_min_us == 4000 && r.resume_max_us == 4000,
          "4 resumes at 4 ms: status %d calls %u interrupted %u sleeps %u", s, r.calls, r.interrupted, m->sleeps);
    m = reset(&model);
    m->smc_cost_us = 1000;
    g_resumes_seen = 0;
    g_answer_after = 61;
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x32);
    Step *rep61 = with_x6(answer(resume_of(m, 0, 0x32), Sm8750ScmX0Interrupted, 0, 0, 0), 0x32);
    rep61->repeat = 1;
    rep61->during = answer_after;
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 62 && r.interrupted == 61 && m->sleeps == 0 && m->stalls == 0 &&
              r.resume_min_us == 1000 && r.resume_max_us == 1000 && r.elapsed_us < 1000000,
          "61 resumes at 1 ms: status %d calls %u interrupted %u sleeps %u elapsed %u", s, r.calls, r.interrupted,
          m->sleeps, r.elapsed_us);
    m = reset(&model);
    m->smc_cost_us = 1000;
    g_resumes_seen = 0;
    g_answer_after = 61;
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x33);
    Step *repMix = with_x6(answer(resume_of(m, 0, 0x33), Sm8750ScmX0Interrupted, 0, 0, 0), 0x33);
    repMix->repeat = 1;
    repMix->during = flip_and_answer;
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 62 && r.interrupted == 61 && m->sleeps == 0 && m->stalls == 0 &&
              r.resume_min_us == 1000 && r.resume_max_us == 4000 && m->held == 0 && m->max_held <= 1,
          "61 resumes at 1..4 ms: status %d calls %u interrupted %u sleeps %u min %u max %u", s, r.calls, r.interrupted,
          m->sleeps, r.resume_min_us, r.resume_max_us);

    /* 32. The abandoned-call shape (condition 5c): the model holds an interrupted call and the layer may not return
     *     to its caller, issue another request, or release the lock while it holds one. Every exit path of the
     *     request function: budget reached, window sleep, wait-queue answers, busy answers, final error/status. */
    m = interrupted_script(&model, 10, 1000);
    m->track_hold = 1;
    g_scm.budget_us = 5000;                 /* 5 ms: the 10 resumes at 1 ms take 10 ms */
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 11 && r.interrupted == 10 && m->hold == 0 && m->held == 0 &&
              r.elapsed_us >= 10000 && r.session == 0xabc && m->sleeps == 0,
          "held, budget reached: status %d calls %u interrupted %u elapsed %u", s, r.calls, r.interrupted, r.elapsed_us);
    m = interrupted_script(&model, 130, 20);
    m->track_hold = 1;
    s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 131 && r.interrupted == 130 && m->hold == 0 && m->held == 0 &&
              m->window_sleeps == 2 && m->sleeps == 2 && m->stalls == 0,
          "held, window sleep: status %d calls %u window sleeps %u", s, r.calls, m->window_sleeps);
    m = reset(&model);
    m->track_hold = 1;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x55, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    with_x6(answer(expect(m, 0x42002402, 1, 0x55, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x99);
    answer(resume_of(m, 3, 0x99), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.interrupted == 1 && r.calls == 5 && m->hold == 0 && m->held == 0 &&
              m->poll_sleeps == 1 && m->window_sleeps == 0 && m->busy_sleeps == 0,
          "held, waitq answers: status %d waitq %u calls %u hold %d", s, r.waitq, r.calls, m->hold);
    done(m);
    m = reset(&model);
    m->track_hold = 1;
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0Busy, 0, 0, 0);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), Sm8750ScmX0Busy, 0, 0, 0);
    answer(expect(m, 0x42002801, 1, 9, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmGpuInitRegs(&g_scm, 9, &r);
    CHECK(s == Sm8750ScmOk && r.calls == 3 && r.busy == 2 && m->busy_sleeps == 2 && m->hold == 0 && m->held == 0 &&
              m->locks == 3 + 1,
          "held, busy answers: status %d calls %u busy %u", s, r.calls, r.busy);
    done(m);
    m = reset(&model);
    m->track_hold = 1;
    with_x6(answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x5);
    answer(resume_of(m, 0, 0x5), Sm8750ScmX0Error, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmError && r.x0 == -1 && r.calls == 2 && r.interrupted == 1 && m->hold == 0 && m->held == 0,
          "held, final error: status %d calls %u", s, r.calls);
    done(m);
    m = reset(&model);
    m->track_hold = 1;
    g_scm.budget_us = 5000;                 /* 5 ms: no longer cuts the WAITQ wait (F3) */
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 3000000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x55, 0);
    Step *wq = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    wq->repeat = 1;
    wq->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 0x55, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x55 && r.interrupted == 0 &&
              m->hold == 0 && m->wq_hold == 0 && m->held == 0 && r.elapsed_us >= 3000000 && r.elapsed_us < 3100000 &&
              m->waitq_stalls == 2 && g_wake_stalls_at == 2 && g_wake_now - m->call_start >= 3000000 &&
              m->waitq_stall_wq == 1 && m->waitq_stall_call == 0x55,
          "held, waitq no deadline: status %d elapsed %u stalls %u", s, r.elapsed_us, m->waitq_stalls);
    done(m);

    /* 32a. WAITQ_SLEEP whose wake arrives after 3 s, polling variant (no wait op): no deadline; success; stall lines
     *      at 1 s and 2 s; WAITQ_RESUME issued once with the call context. */
    m = reset(&model);
    m->lockless = 1;
    g_ops.lock = NULL;
    g_ops.unlock = NULL;
    g_ops.wait = NULL;
    g_ops.wake = NULL;
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 3000000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x66, 0);
    Step *wp = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    wp->repeat = 1;
    wp->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 0x66, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x66 && r.interrupted == 0 &&
              r.calls == 2 + g_scm.polls && m->smcs == r.calls && m->waits == 0 && m->poll_sleeps >= 2970 &&
              m->held == 0 && r.elapsed_us >= 3000000 && r.elapsed_us < 3100000 && m->waitq_stalls == 2 &&
              m->waitq_stall_age[0] >= 1000000 && m->waitq_stall_age[0] < 1003000 &&
              m->waitq_stall_age[1] >= 2000000 && m->waitq_stall_age[1] < 2003000 &&
              m->waitq_stall_polls[0] > 0 && m->waitq_stall_polls[0] < m->waitq_stall_polls[1] &&
              m->waitq_stall_polls[1] < g_scm.polls && m->waitq_stall_calls[0] < m->waitq_stall_calls[1] &&
              m->waitq_stall_calls[1] < r.calls && g_wake_stalls_at == 2 && g_wake_now - m->call_start >= 3000000 &&
              m->waitq_stall_wq == 1 && m->waitq_stall_call == 0x66,
          "waitq 3 s poll: status %d elapsed %u calls %u polls %u stalls %u ages %u %u", s, r.elapsed_us, r.calls,
          g_scm.polls, m->waitq_stalls, m->waitq_stall_age[0], m->waitq_stall_age[1]);
    done(m);

    /* 32b. The same 3 s wake through the wait-queue interrupt (wait op in 1 ms slices), with the model holding the
     *      wait-queue call (5c, interrupt variant): the lock stays ours until WAITQ_RESUME. */
    m = reset(&model);
    m->track_hold = 1;
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 3000000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    m->irq_on_wait = 2986;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x77, 0);
    Step *wi3 = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    wi3->repeat = 1;
    wi3->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 0x77, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x77 && r.interrupted == 0 &&
              r.calls == 2 + g_scm.polls && m->hold == 0 && m->wq_hold == 0 && m->held == 0 && g_scm.irqs >= 1 &&
              m->waits >= 2980 && m->sleeps == 0 && r.elapsed_us >= 3000000 && r.elapsed_us < 3200000 &&
              m->waitq_stalls == 2 && m->waitq_stall_age[0] >= 1000000 && m->waitq_stall_age[1] >= 2000000 &&
              m->waitq_stall_age[1] < 2011000 && g_wake_stalls_at == 2 && g_wake_now - m->call_start >= 3000000 &&
              m->waitq_stall_wq == 1 && m->waitq_stall_call == 0x77,
          "waitq 3 s irq: status %d elapsed %u waits %u irqs %u stalls %u ages %u %u", s, r.elapsed_us, m->waits,
          g_scm.irqs, m->waitq_stalls, m->waitq_stall_age[0], m->waitq_stall_age[1]);
    done(m);

    /* 32c. A wake that never arrives, polling variant: the call is still alive after 60 s of fake time (answers on the
     *      first poll past 60 s), stall lines at 1, 2, 4, 8, 16 and 32 s, alive at least once per fake second. */
    m = reset(&model);
    m->lockless = 1;
    g_ops.lock = NULL;
    g_ops.unlock = NULL;
    g_ops.wait = NULL;
    g_ops.wake = NULL;
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 60000000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x88, 0);
    Step *wn = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    wn->repeat = 1;
    wn->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 0x88, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    {
        const uint32_t want[6] = {1000000, 2000000, 4000000, 8000000, 16000000, 32000000};
        int ages_ok = m->waitq_stalls == 6;
        for (unsigned i = 0; ages_ok && i < 6; ++i)
            ages_ok = m->waitq_stall_age[i] >= want[i] && m->waitq_stall_age[i] < want[i] + 3000;
        CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x88 && r.calls == 2 + g_scm.polls &&
                  m->smcs == r.calls && m->waits == 0 && m->held == 0 && r.elapsed_us >= 60000000 &&
                  r.elapsed_us < 61000000 && ages_ok && g_wake_stalls_at == 6 && g_wake_now - m->call_start >= 60000000 &&
                  g_wake_now - m->call_start < 61000000 && m->waitq_stall_wq == 1 && m->waitq_stall_call == 0x88 &&
                  m->alive_calls > 0 && m->alive_first_us - m->call_start <= 1000000 && m->alive_max_gap_us <= 1000000,
              "waitq 60 s poll: status %d elapsed %u stalls %u ages %u %u %u %u %u %u alive %u gap %llu", s, r.elapsed_us,
              m->waitq_stalls, m->waitq_stall_age[0], m->waitq_stall_age[1], m->waitq_stall_age[2],
              m->waitq_stall_age[3], m->waitq_stall_age[4], m->waitq_stall_age[5], m->alive_calls,
              (unsigned long long)m->alive_max_gap_us);
    }
    done(m);

    /* 32d. A wake that never arrives, interrupt variant: same 60 s, stall lines at 1..32 s, alive per fake second. */
    m = reset(&model);
    Sm8750ScmSetIrqAttached(&g_scm, 1);
    g_wake_ctx = 1;
    g_wake_at_us = m->now + 60000000;
    g_wake_stalls_at = 0;
    g_wake_now = 0;
    answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x89, 0);
    Step *wi60 = answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), Sm8750ScmX0Error, 0, 0, 0);
    wi60->repeat = 1;
    wi60->during = wake_at_time;
    answer(expect(m, 0x42002402, 1, 0x89, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    {
        const uint32_t want[6] = {1000000, 2000000, 4000000, 8000000, 16000000, 32000000};
        int ages_ok = m->waitq_stalls == 6;
        for (unsigned i = 0; ages_ok && i < 6; ++i)
            ages_ok = m->waitq_stall_age[i] >= want[i] && m->waitq_stall_age[i] < want[i] + 3000;
        CHECK(s == Sm8750ScmOk && r.waitq == 1 && r.wq_ctx == 1 && r.call_ctx == 0x89 && r.calls == 2 + g_scm.polls &&
                  m->smcs == r.calls && m->waits >= 59000 && m->sleeps == 0 && m->held == 0 && g_scm.irq_fallbacks == 1 &&
                  r.elapsed_us >= 60000000 && r.elapsed_us < 61000000 && ages_ok && g_wake_stalls_at == 6 &&
                  g_wake_now - m->call_start >= 60000000 && g_wake_now - m->call_start < 61000000 &&
                  m->waitq_stall_wq == 1 && m->waitq_stall_call == 0x89 && m->alive_calls > 0 &&
                  m->alive_first_us - m->call_start <= 1000000 && m->alive_max_gap_us <= 1000000,
              "waitq 60 s irq: status %d elapsed %u waits %u polls %u stalls %u alive %u gap %llu", s, r.elapsed_us,
              m->waits, g_scm.polls, m->waitq_stalls, m->alive_calls, (unsigned long long)m->alive_max_gap_us);
    }
    done(m);

    /* 33. Atomic variant (Linux __scm_smc_do's atomic quirk only): a fast call keeps its 64-call bound and never
     *     sleeps or locks, since it may run in the wait-queue interrupt handler (a context that cannot block). */
    m = reset(&model);
    m->smc_cost_us = 20;
    m->lockless = 1;
    with_x6(answer(expect(m, 0xc2002404, 0, 0, 0, 0, 0), Sm8750ScmX0Interrupted, 0, 0, 0), 0x42);
    Step *fast = with_x6(answer(resume_of(m, 0, 0x42), Sm8750ScmX0Interrupted, 0, 0, 0), 0x42);
    fast->fast = 0;                          /* the resume with x0 = 1 is not a fast-call function id */
    fast->repeat = 1;
    s = Sm8750ScmWaitqInfo(&g_scm, &queues, &intid, &r);
    CHECK(s == Sm8750ScmTimeout && r.calls == Sm8750ScmFastMaxCalls && r.interrupted == Sm8750ScmFastMaxCalls &&
              m->locks == 0 && m->sleeps == 0 && m->stalls == 0,
          "fast interrupted bound: status %d calls %u interrupted %u sleeps %u", s, r.calls, r.interrupted, m->sleeps);

    /* 34. SMC64 with 5..10 arguments (Sm8750ScmCallIndirect): regs[0..2] direct, regs[3] the 8-byte-aligned argument
     *     buffer address; the PAS result rule (x1[31:0]) applies, as the shared copy's PianoCdsp/PianoPower callers need. */
    m = reset(&model);
    const uint64_t iregs[4] = {0x12340040ull, 16, 0x12340000ull, 0x123400c0ull};
    answer(expect(m, 0x42000c16u, 0x1117u, iregs[0], iregs[1], iregs[2], iregs[3]), 0, 0x55, 0, 0);
    CHECK(Sm8750ScmCallIndirect(&g_scm, 0x42000c16u, 0x1117u, iregs, &r) == Sm8750ScmResultError && r.x1 == 0x55 &&
              r.calls == 1 && r.args[0] == iregs[0] && r.args[1] == iregs[1] && r.args[2] == iregs[2] && r.args[3] == iregs[3],
          "indirect result: %d x1 %#llx", r.status, (unsigned long long)r.x1);
    answer(expect(m, 0x42000c16u, 0x1117u, iregs[0], iregs[1], iregs[2], iregs[3]), 0, 0, 0, 0);
    CHECK(Sm8750ScmCallIndirect(&g_scm, 0x42000c16u, 0x1117u, iregs, &r) == Sm8750ScmOk && r.calls == 1, "indirect ok");
    const uint64_t bad[4] = {1, 2, 3, 0x123400c1ull};
    CHECK(Sm8750ScmCallIndirect(&g_scm, 0x42000c16u, 0x1117u, bad, &r) == Sm8750ScmArgument && r.status == Sm8750ScmArgument,
          "unaligned indirect buffer");
    CHECK(Sm8750ScmCallIndirect(&g_scm, 0x42000c16u, 4, iregs, &r) == Sm8750ScmArgument, "indirect with 4 args");
    CHECK(Sm8750ScmCallIndirect(&g_scm, 0x42000c16u, 11, iregs, &r) == Sm8750ScmArgument, "indirect with 11 args");
    done(m);

    /* The kernel has two Sm8750Scm: the interrupt handler of the A830 driver's fetches a wake the other one (PaganiAdsp's, polling) waits
     * for. GET_WQ_CTX gives a wake to one caller only: the poller must still see it, without a poll that would find nothing. */
    {
        static Sm8750Scm other;
        static Sm8750ScmOps other_ops;
        m = reset(&model);
        other_ops = (Sm8750ScmOps){m, model_smc, model_now, model_sleep, NULL, NULL, NULL, NULL, NULL, NULL};
        Sm8750ScmInit(&other, &other_ops);
        g_other = &other;
        answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x77, 0)->during = irq_other;
        answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
        answer(expect(m, 0x42002402, 1, 0x77, 0, 0, 0), 0, 0, 0, 0);
        s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
        CHECK(s == Sm8750ScmOk && r.waitq == 1 && g_scm.polls == 0 && g_scm.wakes[1] == 0 && other.wakes[1] == 1 && other.irqs == 1,
              "a wake the other Sm8750Scm fetched: %d polls %u", s, g_scm.polls);
        done(m);
    }

    /* Sm8750ScmSetLimit. INTERRUPTED for ever ends with Timeout, the lock free; without a limit the scripts above went on. */
    {
        m = interrupted_script(&model, 0, 1000);
        m->lock_cost_us = 60000;                /* the wait for the lock does not count */
        Sm8750ScmSetLimit(&g_scm, 50000, NULL);
        s = Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r);
        CHECK(s == Sm8750ScmTimeout && r.status == Sm8750ScmTimeout && r.interrupted == 50 && m->held == 0, "limit: %d after %u", s,
              r.interrupted);
        m = interrupted_script(&model, 40, 1000);
        m->lock_cost_us = 60000;
        Sm8750ScmSetLimit(&g_scm, 50000, NULL);
        CHECK(Sm8750ScmPasMemSetup(&g_scm, 13, 0x9d200000, 0x1900000, &r) == Sm8750ScmOk, "a call within the limit: %d", r.status);
    }
    /* A wait-queue sleep without a wake: the same, with the lock held or (parked) free during the wait. */
    for (int park = 0; park < 2; park++) {
        m = reset(&model);
        m->parked = park;
        Sm8750ScmSetLimit(&g_scm, 50000, park ? model_trylock : NULL);
        answer(expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x77, 0);
        answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), -1, 0, 0, 0)->repeat = 1;
        s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
        CHECK(s == Sm8750ScmTimeout && r.waitq == 1 && m->held == 0 && m->slept_us >= 45000 && m->slept_us <= 51000,
              "lost wake: %d after %llu us", s, (unsigned long long)m->slept_us);
        CHECK(m->locks == 2 + park, "locks %u", m->locks);   /* the call, record(), and the retake after a parked wait */
    }
    /* Parked and woken: the lock is taken again before WAITQ_RESUME (model_smc checks it), and waiting for it does not count. */
    m = reset(&model);
    m->parked = 1;
    m->lock_cost_us = 60000;
    Sm8750ScmSetLimit(&g_scm, 50000, model_trylock);
    for (unsigned i = 0; i < 2; i++) {
        answer(i ? expect(m, 0x42002402, 1, 0x77, 0, 0, 0) : expect(m, 0x42000205, 1, 13, 0, 0, 0), Sm8750ScmX0WaitqSleep, 1, 0x77, 0);
        answer(expect(m, 0xc2002403, 0, 0, 0, 0, 0), 0, 1, Sm8750ScmWakeOne, 0);
    }
    answer(expect(m, 0x42002402, 1, 0x77, 0, 0, 0), 0, 0, 0, 0);
    s = Sm8750ScmPasAuthAndReset(&g_scm, 13, &r);
    CHECK(s == Sm8750ScmOk && r.waitq == 2 && m->locks == 4, "parked and woken: %d, locks %u", s, m->locks);
    done(m);

#if defined(__aarch64__)
    /* The real instruction is linked (never executed on the host: SMC traps at EL0). */
    int (*volatile instruction)(void *, uint64_t[8]) = Sm8750ScmSmcInstruction;
    CHECK(instruction != NULL, "Sm8750ScmSmcInstruction");
#endif

    puts("PASS: SM8750 SCM follows qcom_scm: INTERRUPTED resumes uncapped with x6 (1 ms window each 64 immediate, stall log "
         "at 256, doubled), WAITQ sleep/wake (interrupt, poll, poll after a silent interrupt), EBUSY 21x30 ms, GPU_INIT_REGS "
         "accepts -4, PAS, SET_REMOTE_STATE and indirect calls check x1[31:0]");
    return 0;
}
