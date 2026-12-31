/* SPDX-License-Identifier: MIT */
/* Several secure calls asleep at once (../Sm8750Scm.c): each thread below is a kext with an Sm8750Scm of its own, over one lock and one
 * modelled secure world. Whose a wake is: WAKE_ONE ends one sleep, WAKE_ALL every sleep, neither is lost before the sleep or at a give-up,
 * and a call that sleeps with the lock held does not keep out the one it may be waiting for. */
#define _GNU_SOURCE 1   /* usleep, clock_gettime */
#include "../Sm8750Scm.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);   \
            fprintf(stderr, __VA_ARGS__);                                     \
            fputc('\n', stderr);                                              \
            _exit(1);                                                         \
        }                                                                     \
    } while (0)
#define EVENTUALLY(cond, ...)                                                 \
    do {                                                                      \
        for (unsigned i_ = 0; i_ < 20000 && !(cond); i_++) usleep(100);       \
        CHECK(cond, __VA_ARGS__);                                             \
    } while (0)

enum { Kexts = 4, Fifo = 64 };

/* ---- the secure world: a call sleeps `sleeps` times, then succeeds ---- */
typedef struct { uint32_t queue, flags; } Wake;
static struct {
    pthread_mutex_t mutex;
    Wake fifo[Fifo];
    unsigned head, tail;
    unsigned sleeps[Kexts], queue[Kexts];
    Wake during[Kexts];             /* told to the interrupt handler inside the call's first SMC */
    atomic_int handler_only;        /* GET_WQ_CTX has nothing for the callers that poll */
    atomic_int inside;
    atomic_uint asleep, resumed[Kexts], resumes;
} world = {.mutex = PTHREAD_MUTEX_INITIALIZER};

typedef struct {
    Sm8750Scm scm;
    Sm8750ScmOps ops;
    pthread_t thread;
    uint32_t id;
    int late_wake;                  /* tell a wake at the look at the clock that ends the call's time */
    unsigned looks;
    uint64_t until;
    atomic_uint slices;             /* waits of 1 ms, asleep or for the lock */
    atomic_int done;
    Sm8750ScmStatus status;
} Kext;
static Kext kexts[Kexts];
static Sm8750Scm handler;           /* PianoA830's: it only serves the interrupt here */

static void wake(uint32_t queue, uint32_t flags)
{
    pthread_mutex_lock(&world.mutex);
    world.fifo[world.tail++ % Fifo] = (Wake){queue, flags};
    pthread_mutex_unlock(&world.mutex);
    Sm8750ScmWaitqIrq(&handler);    /* whoever polls may be faster */
}

static int smc(void *cookie, uint64_t x[8])
{
    if ((uint32_t)x[0] == SM8750_SCM_WAITQ_GET_WQ_CTX) {
        pthread_mutex_lock(&world.mutex);
        const int any = world.head != world.tail && !(cookie && atomic_load(&world.handler_only));
        const Wake w = any ? world.fifo[world.head++ % Fifo] : (Wake){0, 0};
        x[0] = any ? 0 : (uint64_t)-1;
        x[1] = w.queue;
        x[2] = w.flags;
        x[3] = world.head != world.tail;
        pthread_mutex_unlock(&world.mutex);
        return 0;
    }
    CHECK(atomic_fetch_add(&world.inside, 1) == 0, "two yielding SMCs at once");
    const uint32_t id = (uint32_t)x[2];
    CHECK(id < Kexts, "call %u", id);
    if ((uint32_t)x[0] == SM8750_SCM_WAITQ_RESUME) {
        atomic_fetch_sub(&world.asleep, 1);
        atomic_fetch_add(&world.resumed[id], 1);
        atomic_fetch_add(&world.resumes, 1);
    } else {
        CHECK((uint32_t)x[0] == SM8750_SCM_PAS_AUTH_AND_RESET, "fid %#llx", (unsigned long long)x[0]);
        if (world.during[id].flags) wake(world.during[id].queue, world.during[id].flags);
    }
    x[0] = x[1] = x[2] = x[3] = 0;
    if (world.sleeps[id]) {
        world.sleeps[id]--;
        x[0] = Sm8750ScmX0WaitqSleep;
        x[1] = world.queue[id];
        x[2] = id;
        atomic_fetch_add(&world.asleep, 1);
    }
    atomic_fetch_sub(&world.inside, 1);
    return 0;
}

/* ---- the kexts ---- */
static pthread_mutex_t scm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t now_us(void *cookie)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t now = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
    Kext *k = cookie;
    if (k && k->late_wake) {
        if (++k->looks == 2) k->until = now + k->scm.limit_us;   /* the start of the request, then of the attempt */
        if (k->looks > 2 && now >= k->until) {
            k->late_wake = 0;
            wake(1, Sm8750ScmWakeOne);
        }
    }
    return now;
}
static void sleep_us(void *cookie, uint32_t us)
{
    (void)us;
    usleep(100);
    atomic_fetch_add(&((Kext *)cookie)->slices, 1);
}
static void wait_event(void *cookie, const void *event, uint32_t us) { (void)event; sleep_us(cookie, us); }
static void wake_event(void *cookie, const void *event) { (void)cookie; (void)event; }
static void take(void *cookie) { (void)cookie; pthread_mutex_lock(&scm_lock); }
static void give(void *cookie) { (void)cookie; pthread_mutex_unlock(&scm_lock); }
static int try(void *cookie) { (void)cookie; return !pthread_mutex_trylock(&scm_lock); }

static void *call(void *context)
{
    Kext *k = context;
    k->status = Sm8750ScmPasAuthAndReset(&k->scm, k->id, NULL);
    atomic_store(&k->done, 1);
    return NULL;
}
static void begin(uint32_t id, uint32_t queue, unsigned sleeps, int parked, uint32_t limit_us)
{
    Kext *k = &kexts[id];
    k->id = id;
    k->ops = (Sm8750ScmOps){k, smc, now_us, sleep_us, take, give, wait_event, wake_event, NULL, NULL};
    Sm8750ScmInit(&k->scm, &k->ops);
    Sm8750ScmSetLimit(&k->scm, limit_us, parked ? try : NULL);
    Sm8750ScmSetIrqAttached(&k->scm, k->late_wake);   /* else it polls, and a poll looks at the queue once more */
    k->looks = 0;
    atomic_store(&k->done, 0);
    atomic_store(&k->slices, 0);
    atomic_store(&world.resumed[id], 0);
    world.queue[id] = queue;
    world.sleeps[id] = sleeps;
    CHECK(!pthread_create(&k->thread, NULL, call, k), "thread");
}
/* Begun, and asleep with a ticket: it has waited at least once. */
static void asleep(uint32_t id, uint32_t queue, int parked, uint32_t limit_us)
{
    begin(id, queue, 1, parked, limit_us);
    EVENTUALLY(atomic_load(&kexts[id].slices), "call %u does not sleep", id);
}
static Sm8750ScmStatus end(uint32_t id)
{
    EVENTUALLY(atomic_load(&kexts[id].done), "call %u does not end", id);
    pthread_join(kexts[id].thread, NULL);
    return kexts[id].status;
}
static void sleeps_on(uint32_t id)      /* it looked again several times and goes on sleeping */
{
    const unsigned from = atomic_load(&kexts[id].slices);
    EVENTUALLY(atomic_load(&kexts[id].slices) >= from + 5 || atomic_load(&kexts[id].done), "call %u hangs", id);
    CHECK(!atomic_load(&kexts[id].done) && !atomic_load(&world.resumed[id]), "call %u was resumed by a wake that was not its own", id);
}
static void ended_once(uint32_t id)
{
    const Sm8750ScmStatus s = end(id);
    CHECK(s == Sm8750ScmOk && atomic_load(&world.resumed[id]) == 1, "call %u: %d, %u resumes", id, s, atomic_load(&world.resumed[id]));
}

/* ---- the cases ---- */
static void one_then_one(void)
{
    asleep(0, 1, 1, 0);
    asleep(1, 1, 1, 0);
    wake(1, Sm8750ScmWakeOne);
    ended_once(0);                      /* the first to sleep */
    sleeps_on(1);
    wake(0, Sm8750ScmWakeAll);          /* another queue's */
    sleeps_on(1);
    wake(1, Sm8750ScmWakeOne);
    ended_once(1);
}
static void all(void)
{
    for (uint32_t i = 0; i < 3; i++) asleep(i, 1, 1, 0);
    wake(1, Sm8750ScmWakeAll);
    for (uint32_t i = 0; i < 3; i++) ended_once(i);
    asleep(0, 1, 1, 0);                 /* it was for those who were there */
    sleeps_on(0);
    wake(1, Sm8750ScmWakeOne);
    ended_once(0);
}
static void before_the_sleep(void)
{
    for (unsigned flags = Sm8750ScmWakeOne; flags <= Sm8750ScmWakeAll; flags++) {
        world.during[1] = (Wake){1, flags};
        begin(1, 1, 1, 1, 0);           /* the wake arrives while the SMC that says "sleep" still runs */
        ended_once(1);
        asleep(0, 1, 1, 0);             /* it is used up */
        sleeps_on(0);
        begin(1, 1, 1, 1, 0);           /* with a sleeper: ONE is the sleeper's, ALL is for both */
        ended_once(0);
        if (flags == Sm8750ScmWakeOne) {
            sleeps_on(1);
            wake(1, Sm8750ScmWakeOne);
        }
        ended_once(1);
        world.during[1] = (Wake){0, 0};
    }
    wake(1, Sm8750ScmWakeOne);          /* nobody there: not kept for the next call */
    asleep(0, 1, 1, 0);
    sleeps_on(0);
    wake(1, Sm8750ScmWakeOne);
    ended_once(0);
}
static void give_up_then_wake(void)
{
    asleep(0, 1, 1, 0);
    asleep(1, 1, 1, 50000);
    asleep(2, 1, 1, 0);
    CHECK(end(1) == Sm8750ScmTimeout && !atomic_load(&world.resumed[1]), "no limit");
    atomic_fetch_sub(&world.asleep, 1); /* the secure world still has it; no wake is for it here */
    wake(1, Sm8750ScmWakeOne);
    ended_once(0);
    sleeps_on(2);
    wake(1, Sm8750ScmWakeOne);
    ended_once(2);
    asleep(0, 1, 1, 20000);             /* the oldest, alone and then with one behind it */
    asleep(1, 1, 1, 0);
    CHECK(end(0) == Sm8750ScmTimeout, "no limit");
    atomic_fetch_sub(&world.asleep, 1);
    wake(1, Sm8750ScmWakeOne);
    ended_once(1);
    asleep(0, 1, 1, 20000);
    CHECK(end(0) == Sm8750ScmTimeout, "no limit");
    atomic_fetch_sub(&world.asleep, 1);
    wake(1, Sm8750ScmWakeOne);          /* its late wake is not left behind for the next call */
    asleep(1, 1, 1, 0);
    sleeps_on(1);
    wake(1, Sm8750ScmWakeOne);
    ended_once(1);
}
/* A wake at the moment of the give-up: the call that gives up uses it, or the next one gets it. */
static void give_up_at_the_wake(void)
{
    unsigned used = 0;
    for (unsigned i = 0; i < 200; i++) {
        asleep(0, 1, 1, 2000);
        asleep(1, 1, 1, 0);
        usleep(1000 + i * 7);
        wake(1, Sm8750ScmWakeOne);
        const Sm8750ScmStatus s = end(0);
        CHECK(s == Sm8750ScmOk || s == Sm8750ScmTimeout, "%d", s);
        CHECK(atomic_load(&world.resumed[0]) == (s == Sm8750ScmOk), "status %d, %u resumes", s, atomic_load(&world.resumed[0]));
        if (s == Sm8750ScmOk) {
            used++;
            wake(1, Sm8750ScmWakeOne);
        } else {
            atomic_fetch_sub(&world.asleep, 1);
        }
        ended_once(1);
    }
    printf("  a wake at the limit: used by the first %u of 200 times, else the second's\n", used);
}
/* The narrowest case of that: the wake comes after the sleeper's last look. It was the first one's, so that one goes on, late as it is. */
static void wake_after_the_last_look(void)
{
    atomic_store(&world.handler_only, 1);
    kexts[0].late_wake = 1;
    asleep(0, 1, 1, 5000);
    asleep(1, 1, 1, 0);
    atomic_store(&world.handler_only, 0);
    ended_once(0);
    sleeps_on(1);
    wake(1, Sm8750ScmWakeOne);
    ended_once(1);
}
/* Call 1 sleeps with the lock held (GPU, audio, video, CDSP), after call 0 went to sleep and gave the lock back. */
static void holder_asleep(void)
{
    for (uint32_t queue = 0; queue < 2; queue++) {
        asleep(0, 1, 1, 0);
        asleep(1, queue, 0, 0);
        wake(1, Sm8750ScmWakeOne);      /* 0's; the secure world has no other wake to tell before 0 went on */
        ended_once(0);
        begin(2, 1, 0, 1, 0);           /* a new call of such a client goes on as well */
        CHECK(end(2) == Sm8750ScmOk, "a call beside a sleeping holder");
        sleeps_on(1);
        CHECK(!try(NULL), "the holder lost the lock");
        wake(queue, Sm8750ScmWakeOne);
        ended_once(1);
        CHECK(try(NULL), "the lock is free");
        give(NULL);
    }
}
/* As many wakes as sleeps, at any moment: every sleep ends, and none ends without a wake of its own. */
static void many(void)
{
    enum { Sleeps = 1500 };
    unsigned told = 0;
    atomic_store(&world.resumes, 0);
    CHECK(!atomic_load(&world.asleep), "%u asleep", atomic_load(&world.asleep));
    for (uint32_t i = 0; i < Kexts; i++) begin(i, 1, Sleeps, i != 3, 0);
    while (told < Kexts * Sleeps) {
        const unsigned resumes = atomic_load(&world.resumes);
        CHECK(resumes <= told, "%u resumes after %u wakes", resumes, told);
        if (atomic_load(&world.asleep) + resumes > told) {   /* read in this order the sum is never too high */
            told++;
            wake(1, Sm8750ScmWakeOne);
        }
    }
    for (uint32_t i = 0; i < Kexts; i++) CHECK(end(i) == Sm8750ScmOk && atomic_load(&world.resumed[i]) == Sleeps, "call %u", i);
    CHECK(atomic_load(&world.resumes) == told, "%u resumes, %u wakes", atomic_load(&world.resumes), told);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"one-then-one", one_then_one}, {"all", all}, {"before-the-sleep", before_the_sleep}, {"give-up-then-wake", give_up_then_wake},
        {"give-up-at-the-wake", give_up_at_the_wake}, {"wake-after-the-last-look", wake_after_the_last_look},
        {"holder-asleep", holder_asleep}, {"many", many}};
    static Sm8750ScmOps irq_ops;
    irq_ops = (Sm8750ScmOps){NULL, smc, now_us, sleep_us, NULL, NULL, NULL, NULL, NULL, NULL};
    Sm8750ScmInit(&handler, &irq_ops);
    alarm(100);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
        if (argc < 2 || !strcmp(argv[1], cases[i].name)) cases[i].run();
    puts("PASS: several calls asleep in the secure world's wait queues: each wake ends the sleeps it is for");
    return 0;
}
