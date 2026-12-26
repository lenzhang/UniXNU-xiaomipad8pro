/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Deterministic, single-CPU-at-a-time interleavings. See test-piano-prime-pull.py. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_prime_idle.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(42); } } while (0)
#define assert(x) CHECK(x)
#define assert3u(x, op, y) CHECK((x) op (y))
#define __AMP__ 1
#define ARM64_BOARD_CONFIG_BCM2837 1
#define CONFIG_SCHED_DEFERRED_AST 1
#define __improbable(x) (x)
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define TUNABLE(type, name, arg, value) static type name = value
#define SECURITY_READ_ONLY_LATE(d) d
#define SCHED(fn) sched_amp_##fn
#define SCHED_DEBUG_CHOOSE_PROCESSOR_KERNEL_DEBUG_CONSTANT_IST(...) ((void)0)
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MAX_CPUS 8
#define THREAD_BOUND_PSET_NONE 255
#define TRUE true
#define FALSE false
#define PROCESSOR_NULL NULL
#define PROCESSOR_SET_NULL NULL
#define THREAD_NULL NULL
#define AFFINITY_SET_NULL NULL
#define BASEPRI_RTQUEUES 97
#define MAXPRI 127
#define MAXPRI_RESERVED 79
#define NSEC_PER_USEC 1000ull
#define BASEPRI_DEFAULT 31
#define BASEPRI_UTILITY 20
#define MAXPRI_THROTTLE 4
#define TH_RUN 1
#define TH_WAIT 2
#define TH_IDLE 4
#define TH_UNINT 8
#define TH_TERMINATE 16
#define TH_TERMINATE2 32
#define TH_SUSP 64
enum { TH_MODE_TIMESHARE, TH_MODE_FIXED, TH_MODE_REALTIME };
enum { TH_BUCKET_RUN, TH_BUCKET_FIXPRI, TH_BUCKET_SHARE_FG, TH_BUCKET_SHARE_DF, TH_BUCKET_SHARE_UT, TH_BUCKET_SHARE_BG };
enum { PROCESSOR_OFF_LINE, PROCESSOR_START, PROCESSOR_PENDING_OFFLINE,
       PROCESSOR_IDLE, PROCESSOR_DISPATCHING, PROCESSOR_RUNNING, PROCESSOR_STATE_LEN };
enum { PSET_AMP_E, PSET_AMP_P };
enum { AST_NONE, AST_PREEMPT, AST_URGENT };
enum { SCHED_IPI_NONE, SCHED_IPI_IDLE, SCHED_IPI_DEFERRED, SCHED_IPI_IMMEDIATE };
enum { SCHED_IPI_EVENT_PREEMPT, SCHED_IPI_EVENT_REBALANCE, SCHED_IPI_EVENT_SPILL,
       SCHED_IPI_EVENT_BOUND_THR, SCHED_IPI_EVENT_RT_PREEMPT, SCHED_IPI_EVENT_SMT_REBAL };
enum { SCHED_HEADQ=1, SCHED_TAILQ=2, SCHED_PREEMPT=4, SCHED_REBALANCE=8, SCHED_STIR_POT=16 };
typedef int ast_t, integer_t, sched_options_t, sched_ipi_type_t, sched_ipi_event_t, sched_bucket_t, pset_type_t;
typedef bool boolean_t;
typedef unsigned int uint, pset_id_t;
typedef uint64_t pset_map_t, cpumap_t;
typedef struct processor *processor_t;
typedef struct pset *processor_set_t;
typedef struct thread *thread_t;
typedef struct runq { thread_t jobs[8]; int highq, count, urgency; } *run_queue_t;
typedef struct node { uint64_t pset_map, pset_idle_map, pset_non_rt_map; } *pset_node_t;
typedef struct task { processor_set_t pset_hint; int t_flags, max_priority; struct { void *next; } threads; } *task_t;
struct pset {
    int cluster_id, pset_type, cpu_preferred_last_chosen, last_chosen, online_processor_count;
    pset_id_t pset_id;
    pset_node_t node;
    uint64_t cpu_state_map[PROCESSOR_STATE_LEN], recommended_bitmask, cpu_bitmask, cpu_available_map;
    uint64_t perfcontrol_cpu_preferred_bitmask, perfcontrol_cpu_migration_bitmask, realtime_map;
    uint64_t pending_AST_PREEMPT_cpu_mask, pending_AST_URGENT_cpu_mask, pending_deferred_AST_cpu_mask;
    uint64_t pending_spill_cpu_mask, rt_pending_spill_cpu_mask;
    struct runq pset_runq;
};
struct thread {
    int state, sched_pri, base_pri, sched_mode, th_sched_bucket, pri_shift, sfi_class;
    pset_id_t th_bound_pset_id;
    uint64_t last_made_runnable_time, last_run_time;
    processor_t chosen_processor, last_processor, bound_processor, queued;
    bool at_safe_point, started;
    int wait_event;
    thread_t handoff_thread;
    task_t task;
    struct affinity { processor_set_t aset_pset; } *affinity_set;
};
struct processor {
    int cpu_id, deadline, current_pri, current_recommended_pset_type, ast;
    uint64_t last_dispatch;
    uint state;
    bool is_recommended, first_timeslice, current_is_eagerpreempt, next_idle_short;
    processor_set_t processor_set;
    thread_t active_thread, idle_thread;
    struct runq runq;
};
typedef struct {
    unsigned num_cpus;
    struct { unsigned die_cluster_id; } clusters[2];
    struct { unsigned cpu_id, phys_id; } cpus[8];
} ml_topology_info_t;
static const ml_topology_info_t hardware = {
    8, {{0}, {1}}, {{0,0}, {1,256}, {2,512}, {3,768}, {4,1024}, {5,1280}, {6,0x10000}, {7,0x10100}}
};
static struct node pnode;
static struct pset base, prime;
static struct processor cpus[8];
static struct thread idles[8], parent, workers[3];
static struct task job, kernel_task_storage, *const kernel_task = &kernel_task_storage;
static processor_set_t held, pset_array[] = {&base, &prime}, pcore_set, ecore_set;
static processor_t processor_array[8], current;
static uint64_t piano_prime_idle_picks;
static bool piano_oryon_topology = true, stale, lose;
static int piano_prime_cpu = 7, sched_pri_shifts[6], signals, last_signal;
static int sched_amp_spill_deferred_ipi = 1, sched_amp_pcores_preempt_immediate_ipi = 1;

#define bit(b) (UINT64_C(1) << (b))
#define bit_set(x,b) ((x) |= bit(b))
#define bit_clear(x,b) ((x) &= ~bit(b))
#define bit_test(x,b) (((x) & bit(b)) != 0)
#define atomic_bit_set(p,b,o) bit_set(*(p),b)
#define atomic_bit_clear(p,b,o) bit_clear(*(p),b)
#define atomic_load(p) ((stale && (p) == &pnode.pset_idle_map) ? UINT64_C(1) : *(p))
#define os_atomic_load(p,o) ((stale && (const void *)(p) == (const void *)&prime.cpu_state_map[PROCESSOR_IDLE] && held != &prime) ? 0 : *(p))
#define os_atomic_inc(p,o) (++*(p))
#define os_atomic_store(p,v,o) (*(p) = (v))
#define queue_first(q) ((q)->next)
#define absolutetime_to_nanoseconds(t,p) (*(p) = (t) * 1000)
static int lsb_first(uint64_t m) { return m ? __builtin_ctzll(m) : -1; }
static int lsb_next(uint64_t m, int b) { return b == 63 ? -1 : lsb_first(m & (UINT64_MAX << (b+1))); }
static int bit_count(uint64_t m) { return __builtin_popcountll(m); }
static uint64_t bit_ror64(uint64_t m, unsigned n) { return (m >> (n&63)) | (m << ((64-n)&63)); }
static void pset_assert_locked(processor_set_t p) { CHECK(p && held == p); }
static void pset_lock(processor_set_t p) {
    CHECK(!held && p);
    held = p;
    if (p == &prime && lose) {
        prime.cpu_state_map[PROCESSOR_IDLE] = 0;
        lose = false;
    }
}
static void pset_unlock(processor_set_t p) { pset_assert_locked(p); held = NULL; }
static void run_queue_init(run_queue_t r) { r->highq = -1; }
static bool run_queue_enqueue(run_queue_t r, thread_t t, sched_options_t options) {
    CHECK(held && r == &held->pset_runq && r->count < 8);
    CHECK(options & (SCHED_HEADQ | SCHED_TAILQ));
    CHECK(!r->count || r->highq == t->sched_pri);
    r->highq = t->sched_pri;
    r->jobs[r->count++] = t;
    return true;
}
static thread_t run_queue_dequeue(run_queue_t r, sched_options_t options) {
    CHECK(held && r == &held->pset_runq && r->count && options == SCHED_HEADQ);
    thread_t t = r->jobs[0];
    t->queued = NULL;
    memmove(r->jobs, r->jobs+1, --r->count * sizeof(t));
    if (!r->count) r->highq = -1;
    return t;
}
static void sched_ipi_perform(processor_t p, sched_ipi_type_t type) {
    CHECK(!held);
    if (type == SCHED_IPI_IMMEDIATE) {
        CHECK(p && p->state == PROCESSOR_RUNNING);
        ++signals;
        last_signal = p->cpu_id;
    }
}
#define current_processor() current
#define current_thread() (current->active_thread)
#define ast_on(a) (current->ast |= (a))
#define ml_get_topology_info() (&hardware)
#define pset_for_id(id) pset_array[id]
#define sched_boot_pset_node (&pnode)
#define pset_node_for_pset_type(type) ((type) == PSET_AMP_P ? &pnode : NULL)
#define recommended_pset_type(t) ((void)(t), PSET_AMP_P)
#define sched_amp_update_pset_load_average(p,t) pset_assert_locked(p)
#define sched_amp_priority_is_urgent(p) ((p) >= BASEPRI_RTQUEUES)
#define sched_amp_processor_runq_count sched_amp_runq_count
#define sched_amp_rt_choose_processor(...) (abort(), NULL)
#define processor_is_fast_track_candidate_for_realtime_thread(...) false
#define sched_amp_avoid_processor_enabled true
#define sched_amp_can_update_priority(t) false
#define sched_amp_update_priority(t) abort()
#define sched_amp_check_spill(p,t) CHECK(!held && !ecore_set)
#define thread_set_runq_locked(t,p) do { pset_assert_locked((p)->processor_set); (t)->queued = p; } while (0)
#define thread_assert_runq_null(t) CHECK(!(t)->queued)
#define thread_get_runq(t) ((t)->queued)
#define thread_get_runq_locked(t) ((t)->queued)
#define rt_runq_remove(...) abort()
static void run_queue_remove(run_queue_t r, thread_t t) {
    CHECK(run_queue_dequeue(r, SCHED_HEADQ) == t);
}
typedef int wait_result_t, thread_handoff_option_t;
#define THREAD_HANDOFF_SETRUN_NEEDED 1
#define THREAD_HANDOFF_NONE 0
#define TH_WAKING 128
#define NO_EVENT64 0
#define waitq_is_null(q) true
#define assert_thread_magic(t) CHECK(t)
#define ml_get_interrupts_enabled() false
#define allow_direct_handoff false
#define thread_reference(t) abort()
static thread_t locked_thread;
static void thread_lock(thread_t t) {
    CHECK(!held && !locked_thread);
    locked_thread = t;
}
static void thread_unlock(thread_t t) {
    CHECK(!held && locked_thread == t);
    locked_thread = NULL;
}
#define thread_lock_assert(t,l) CHECK(locked_thread == (t))
static bool thread_unblock(thread_t t, wait_result_t result) {
    CHECK(t == locked_thread && t->state == TH_WAIT && result == 0);
    t->state = TH_RUN;
    return true;
}
#define processor_state_update_from_running_thread(p,t,l) pset_assert_locked((p)->processor_set)
#define processor_state_update_idle(p) ((p)->current_pri = -1)
#define pset_update_rt_stealable_state(p) pset_assert_locked(p)
#define processor_set_pending_AST_URGENT(p,c,t,r) bit_set((p)->pending_AST_URGENT_cpu_mask,(c)->cpu_id)
#define processor_clear_pending_AST_URGENT(p,c,r) bit_clear((p)->pending_AST_URGENT_cpu_mask,(c)->cpu_id)
#define clear_pending_AST_bits(p,c,r) clear_bits(c)
#define update_pending_nonurgent_preemption(p,r) (r)
#define thread_is_eager_preempt(t) false
#define rt_runq_count(p) 0
#define rt_runq_priority(p) 0
#define rt_deadline_add(...) 0
#define rt_runq_earliest_deadline(...) 0
#define CONFIG_THREAD_GROUPS 1
#define thread_group_get(t) NULL
#define thread_group_uses_immediate_ipi(tg) ((void)(tg), false)
#define realtime_setrun(...) abort()
#define sched_incr_bucket(b) ((void)0)
#define sched_decr_bucket(b) ((void)0)
#define sched_all_cpus_offline() false
#define sched_last_resort_cpu() 0
#define master_processor (&cpus[0])
#define support_bootcpu_shutdown false
#define simple_lock_assert(...) ((void)0)
#define simple_lock(...) abort()
#define simple_unlock(...) abort()
#define get_threadtask(t) ((t)->task ? (t)->task : &job)
#define TF_USE_PSET_HINT_CLUSTER_TYPE 1
#define sfi_thread_classify(t) 0
#define panic(...) abort()
static void clear_bits(processor_t c) {
    processor_set_t p = c->processor_set;
    pset_assert_locked(p);
    bit_clear(p->pending_AST_PREEMPT_cpu_mask, c->cpu_id);
    bit_clear(p->pending_AST_URGENT_cpu_mask, c->cpu_id);
    bit_clear(p->pending_deferred_AST_cpu_mask, c->cpu_id);
}
// BSD side of the 0153 read-only interface, exercised without a kernel.
#include <stdarg.h>
#include <errno.h>
#define __ARM_AMP__ 1
#define CONFIG_SCHED_EDGE_OPT_OUT 1
#define CTLTYPE_INT 1
#define CTLTYPE_STRING 2
#define CTLFLAG_RD 4
#define CTLFLAG_LOCKED 8
#define CTLFLAG_RW 16
#define SYSCTL_PROC(parent, oid, name, flags, a, b, fn, fmt, desc) \
    _Static_assert(((flags) & (CTLFLAG_RD | CTLFLAG_RW)) == CTLFLAG_RD, "read only")
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct output *req)
struct output { char bytes[4096]; size_t n; };
static inline __unused int copyout_test(struct output *r, const void *p, size_t n) {
    CHECK(n <= sizeof(r->bytes));
    memcpy(r->bytes, p, n);
    r->n = n;
    return 0;
}
#define SYSCTL_OUT(r,p,n) copyout_test(r,p,n)
#define kalloc_data(n,f) malloc(n)
#define kfree_data(p,n) free(p)
static inline __unused int scnprintf(char *buf, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buf, size, format, args);
    va_end(args);
    return (size_t)n < size ? n : size ? (int)size - 1 : 0;
}

#include "staged.h"

static struct thread worker(int pri) {
    struct thread t = {.state=TH_RUN, .base_pri=pri, .sched_pri=pri,
        .last_made_runnable_time=1, .th_bound_pset_id=THREAD_BOUND_PSET_NONE};
    sched_update_thread_bucket(&t);
    return t;
}

static __unused struct thread fixed(int pri) {
    struct thread t = worker(pri);
    t.sched_mode = TH_MODE_FIXED;
    sched_update_thread_bucket(&t);
    CHECK(t.th_sched_bucket == TH_BUCKET_FIXPRI);
    return t;
}

static void state(int id, uint next) {
    current = &cpus[id];
    processor_set_t p = current->processor_set;
    pset_lock(p);
    pset_update_processor_state(p, current, next);
    pset_unlock(p);
}

static void reset(bool enabled, bool busy6) {
    CHECK(!held);
#if PATCHED
    piano_oryon_prime_pull = enabled;
    piano_pull_pending = piano_pullable = 0;
#else
    CHECK(!enabled);
#endif
    stale = lose = false;
    signals = 0;
    last_signal = -1;
    piano_oryon_topology = true;
    piano_oryon_prime_first = 1;
    piano_prime_cpu = 7;
    job = (struct task){.pset_hint=&prime};
    pnode = (struct node){3,3,3};
    for (int i = 0; i < 2; ++i) {
        processor_set_t p = pset_array[i];
        uint64_t bits = i ? 0xc0 : 0x3f;
        *p = (struct pset){.cluster_id=i, .pset_id=i, .pset_type=PSET_AMP_P, .node=&pnode,
            .cpu_bitmask=bits, .cpu_available_map=bits, .recommended_bitmask=bits,
            .cpu_state_map={[PROCESSOR_IDLE]=bits}, .online_processor_count=bit_count(bits),
            .cpu_preferred_last_chosen=-1};
        sched_amp_pset_init(p);
        CHECK(!sched_amp_steal_thread_enabled(p));
    }
    CHECK(piano_prime_cpumask == 0xc0 && !ecore_set && pcore_set == &prime);
    for (int i = 0; i < 8; ++i) {
        processor_array[i] = &cpus[i];
        idles[i].state = TH_RUN | TH_IDLE;
        idles[i].task = kernel_task;
        cpus[i] = (struct processor){.cpu_id=i, .processor_set=i < 6 ? &base : &prime,
            .state=PROCESSOR_IDLE, .idle_thread=&idles[i], .active_thread=&idles[i],
            .is_recommended=true, .current_pri=-1};
        run_queue_init(&cpus[i].runq);
    }
    for (int i = 0; i < 3; ++i) workers[i] = worker(31);
    parent = worker(31);
    if (busy6) state(6, PROCESSOR_DISPATCHING);
    state(7, PROCESSOR_RUNNING);
    current->active_thread = &parent;
    current->current_pri = 31;
}

static int place(thread_t t) {
    thread_lock(t);
    t->state = TH_WAIT;
    thread_go(t, 0, false);
    thread_unlock(t);
    CHECK(!held && t->chosen_processor);
    return t->chosen_processor->cpu_id;
}

static void start(int id, thread_t t) {
    current = &cpus[id];
    processor_set_t p = current->processor_set;
    CHECK(current->state == PROCESSOR_DISPATCHING);
    pset_lock(p);
    CHECK(sched_amp_choose_thread(current, 0, NULL, 0) == t);
    pset_update_processor_state(p, current, PROCESSOR_RUNNING);
    clear_bits(current);
    pset_unlock(p);
    current->first_timeslice = true;
    current->active_thread = t;
    current->current_pri = t->sched_pri;
    t->last_processor = current;
    on_core(current, t);
    CHECK(!held);
}

static void go_idle(int id) {
    current = &cpus[id];
    pset_lock(current->processor_set);
    idle_tail(current);
    CHECK(!held && !current->next_idle_short);
    current->active_thread = current->idle_thread;
    on_core(current, current->idle_thread);
}

static bool reconsider(int id) {
    current = &cpus[id];
    thread_t t = current->active_thread;
    thread_lock(t);
    bool preempt = csw_check(t, current, AST_NONE) & AST_PREEMPT;
    thread_unlock(t);
    if (!preempt) return false;
    thread_lock(t);
    // User-return AST recheck and the subsequent avoid decision in thread_select.
    CHECK(csw_check(t, current, AST_NONE) & AST_PREEMPT);
    pset_lock(current->processor_set);
    CHECK(sched_amp_thread_avoid_processor(current, t, AST_PREEMPT));
    pset_unlock(current->processor_set);
    thread_unlock(t);
    return true;
}

static int redispatch(int src) {
    thread_t t = cpus[src].active_thread;
    go_idle(src);
    t->last_made_runnable_time = t->last_run_time = 55;
    thread_lock(t);
    thread_setrun(t, SCHED_HEADQ | SCHED_REBALANCE);
    thread_unlock(t);
    CHECK(!held);
    int target = t->chosen_processor->cpu_id;
    start(target, t);
    return target;
}

static void wave(bool enabled, bool busy6, int misses) {
    reset(enabled, busy6);
    int first[3];
    // Real task hint updates. Inject negative node and remote observations on the first N creates.
    for (int i = 0; i < 3; ++i) {
        current = &cpus[7];
        stale = i < misses;
        first[i] = place(&workers[i]);
        stale = false;
        start(first[i], &workers[i]);
    }
    bool miss = misses && !enabled;
    bool all_base = busy6 || (misses == 3 && !enabled);
    CHECK(first[0] == (busy6 || miss ? 0 : 6));
    CHECK(first[1] == (all_base ? 1 : miss ? 6 : 0));
    CHECK(first[2] == (all_base ? 2 : 1));
    current = &cpus[7];
    CHECK(!thread_prepare_for_handoff(&workers[0], THREAD_HANDOFF_NONE));
    go_idle(7); // Model the join at 55 us. No wall-clock measurement here.
    CHECK(signals == (int)enabled);
    CHECK(reconsider(0) == enabled);
    if (!enabled) cpus[0].first_timeslice = false;
    CHECK(reconsider(0));
    CHECK(redispatch(0) == 7);
    CHECK(!reconsider(7));
    if (all_base && !busy6) {
        CHECK(!reconsider(1));
        cpus[1].first_timeslice = false;
        CHECK(reconsider(1) && redispatch(1) == 6);
        cpus[2].first_timeslice = false;
        CHECK(!reconsider(2));
    }
    printf("%s pull=%d CPU6=%s%s starts=%d,%d,%d join@55us 0->7%s at %s\n",
           FIXED_PULL ? "0181" : WS_TIME ? "0180" : STATS ? "0153" : PATCHED ? "0151" : "0150", enabled, busy6 ? "dispatching" : "idle",
           misses == 3 ? " forced stale x3" : misses ? " stale hint" : "", first[0], first[1], first[2],
           all_base && !busy6 ? " 1->6" : "", enabled ? "AST" : "quantum");
}

static void handoff(bool enabled) {
    reset(enabled, true);
    // A solo join can run its queued owner on the parent CPU even after
    // thread_setrun chose d0. This bypasses the ordinary idle transition.
    CHECK(place(&workers[0]) == 0);
    CHECK(thread_prepare_for_handoff(&workers[0], THREAD_HANDOFF_NONE) == &workers[0]);
    CHECK(!base.pset_runq.count && !workers[0].queued);
    CHECK(cpus[0].state == PROCESSOR_DISPATCHING);
    current->active_thread = &workers[0];
    on_core(current, &workers[0]);
    CHECK(current->cpu_id == 7 && !signals && !current->ast);
    go_idle(0);
    CHECK(!signals && !held);
}

#if PATCHED
static void spill(void) {
    reset(true, true);
    for (int i = 0; i < 3; ++i) {
        current = &cpus[7];
        CHECK(place(&workers[i]) == i);
        start(i, &workers[i]);
        CHECK(!cpus[i].ast);
    }
}

static void races(void) {
    spill();
    go_idle(7);
    CHECK(last_signal == 0 && signals == 1);
    // If the first request fails, polling an already-idle CPU must not reissue.
    state(7, PROCESSOR_DISPATCHING);
    CHECK(!reconsider(0));
    state(7, PROCESSOR_IDLE);
    go_idle(7);
    CHECK(signals == 1);
    spill();
    go_idle(7);
    // Two distinct releases, service the requests out of order.
    go_idle(6); // empty wake, DISPATCHING -> IDLE in the idle thread
    CHECK(signals == 2 && last_signal == 1);
    CHECK(reconsider(1) && redispatch(1) == 7);
    CHECK(reconsider(0) && redispatch(0) == 6);
    CHECK(!reconsider(2));

    spill();
    bit_set(base.pending_AST_PREEMPT_cpu_mask, 0);
    bit_set(base.pending_AST_URGENT_cpu_mask, 1);
    go_idle(7);
    CHECK(signals == 1 && last_signal == 2);
    state(7, PROCESSOR_DISPATCHING);
    CHECK(!reconsider(2) && !piano_pull_pending);

    spill();
    prime.perfcontrol_cpu_migration_bitmask = bit(7);
    go_idle(7);
    CHECK(signals == 0);
    spill();
    prime.recommended_bitmask &= ~bit(7);
    go_idle(7);
    CHECK(!signals);

    // d1 disappears while switching locks, or eligibility changes in flight.
    reset(true, false);
    lose = true;
    CHECK(place(&workers[0]) == 0 && !lose);
    spill();
    go_idle(7);
    workers[0].bound_processor = &cpus[0];
    CHECK(!reconsider(0) && !piano_pull_pending);

    // The CPU changes jobs before the IPI is handled.
    spill();
    go_idle(7);
    current = &cpus[0];
    struct thread replacement = worker(31);
    current->active_thread = &replacement;
    replacement.last_run_time = replacement.last_made_runnable_time;
    on_core(current, &replacement);
    CHECK(!reconsider(0) && !piano_pull_pending);

    // Join beats dispatch. No IPI to a dispatching CPU. At most one local
    // request for the one free Prime, with no retry on a failed redispatch.
    reset(true, true);
    for (int i = 0; i < 3; ++i) CHECK(place(&workers[i]) == i);
    go_idle(7);
    CHECK(signals == 0);
    for (int i = 0; i < 3; ++i) start(i, &workers[i]);
    CHECK(cpus[0].ast == AST_PREEMPT && !cpus[1].ast && !cpus[2].ast);
    CHECK(reconsider(0));
    current->ast = 0;
    workers[0].last_run_time = workers[0].last_made_runnable_time;
    on_core(current, &workers[0]);
    CHECK(!current->ast && !piano_pull_pending && !reconsider(0));
}

// Permute three d0 dispatch completions and both Prime releases. Each
// ordering is checked with two AST service orders, after all five events.
static unsigned schedules;
static void permutations(int *order, int n) {
    if (n < 5) {
        for (int i = n; i < 5; ++i) {
            int x = order[i];
            order[i] = order[n];
            order[n] = x;
            permutations(order, n+1);
            order[n] = order[i];
            order[i] = x;
        }
        return;
    }
    for (int reverse = 0; reverse < 2; ++reverse) {
        reset(true, true);
        for (int i = 0; i < 3; ++i) CHECK(place(&workers[i]) == i);
        int next = 0;
        for (int i = 0; i < 5; ++i) {
            int cpu = order[i];
            if (cpu >= 6) go_idle(cpu);
            else start(cpu, &workers[next++]);
        }
        CHECK(bit_count(piano_pull_pending) == 2);
        CHECK(!base.pset_runq.count && !prime.pset_runq.count);
        int moved = 0;
        for (int i = 0; i < 3; ++i) {
            int id = reverse ? 2-i : i;
            bool requested = cpus[id].ast || bit_test(base.pending_AST_PREEMPT_cpu_mask, id);
            CHECK(reconsider(id) == requested);
            if (requested) {
                CHECK(redispatch(id) == 7-moved);
                ++moved;
            }
        }
        CHECK(moved == 2 && !piano_pull_pending && signals <= 2);
        CHECK(!held && !locked_thread);
        ++schedules;
    }
}

static void restrictions(void) {
    struct affinity a = {&base};
    for (int i = 0; i < 18; ++i) {
        reset(true, true);
        piano_oryon_kernel_base = 1;
        thread_t t = &workers[0];
        switch (i) {
        case 0: t->bound_processor = &cpus[0]; break;
        case 1: t->affinity_set = &a; break;
        case 2: t->th_bound_pset_id = 0; break;
        case 3: t->sched_pri = BASEPRI_RTQUEUES; break;
        case 4: t->state |= TH_IDLE; break;
        case 5: *t = worker(20); break;
        case 6: *t = worker(4); break;
        case 7: t->th_sched_bucket = TH_BUCKET_FIXPRI; break;
        case 8: piano_oryon_prime_first = 0; break;
        case 9: piano_oryon_topology = false; break;
        case 10: *t = worker(37); break;
        case 11: break;
        case 12: *t = fixed(79); t->task = kernel_task; break;
        case 13: *t = fixed(79); t->task = kernel_task; piano_oryon_kernel_base = 0; break;
        case 14: *t = fixed(30); break;
        case 15: *t = fixed(BASEPRI_RTQUEUES); break;
        case 16: *t = fixed(79); t->bound_processor = &cpus[0]; break;
        case 17: *t = fixed(79); break;
        }
        state(0, PROCESSOR_RUNNING);
        current->active_thread = t;
        current->first_timeslice = true;
        on_core(current, t);
        go_idle(7);
        CHECK(signals == (i == 10 || i == 11 || (FIXED_PULL && (i == 7 || i == 17))));
    }
    piano_oryon_kernel_base = 1;
}

// Both Primes are busy when the drawing thread (fixed 79) and a driver worker (time-share 31) wake. Then the
// Primes go idle one after the other. order=1: the drawing thread has the lower CPU number.
static void frame_thread(void) {
    for (int order = 0; order < 2; ++order) {
        reset(true, true);
        state(6, PROCESSOR_RUNNING);
        workers[1] = fixed(79);
        for (int i = 0; i < 2; ++i) {
            thread_t t = &workers[i ^ order];
            current = &cpus[7];
            CHECK(place(t) == i);
            start(i, t);
        }
        CHECK(!signals);        // a busy Prime is never asked to give way
        int draw = !order, first = FIXED_PULL ? draw : !draw;
        go_idle(7);
        CHECK(signals == 1 && last_signal == first);
        CHECK(!reconsider(!first) && reconsider(first) && redispatch(first) == 7);
        signals = 0;
        go_idle(6);
        CHECK(signals == FIXED_PULL);
#if FIXED_PULL
        CHECK(last_signal == !draw && reconsider(!draw) && redispatch(!draw) == 6);
#else
        CHECK(!reconsider(draw));       // only a used-up quantum brings it back
        cpus[draw].first_timeslice = false;
        CHECK(reconsider(draw));
#endif
    }
    // The Prime is freed between the wake-up's choice and the first dispatch.
    reset(true, true);
    workers[1] = fixed(79);
    current = &cpus[7];
    CHECK(place(&workers[1]) == 0);
    go_idle(7);
    start(0, &workers[1]);
    CHECK(!signals && current->ast == (FIXED_PULL ? AST_PREEMPT : AST_NONE));
}

#if FIXED_PULL
static void run_on(int id, thread_t t) {
    state(id, PROCESSOR_RUNNING);
    current->active_thread = t;
    current->current_pri = t->sched_pri;
    current->first_timeslice = true;
    on_core(current, t);
}

// Every mix of three running threads and one freed Prime: the highest eligible priority, among equals the lowest CPU.
static void priority_order(void) {
    enum { KINDS = 9 };
    for (int mix = 0; mix < KINDS * KINDS * KINDS; ++mix) {
        reset(true, true);
        int best = -1, best_pri = 0;
        for (int cpu = 0, m = mix; cpu < 3; ++cpu, m /= KINDS) {
            thread_t t = &workers[cpu];
            bool eligible = true;
            switch (m % KINDS) {
            case 0: *t = worker(31); break;
            case 1: *t = worker(47); break;
            case 2: *t = fixed(31); break;
            case 3: *t = fixed(61); break;
            case 4: *t = fixed(79); break;
            case 5: *t = worker(20); eligible = false; break;
            case 6: *t = fixed(4); eligible = false; break;
            case 7: *t = fixed(81); t->task = kernel_task; eligible = false; break;
            case 8: *t = fixed(BASEPRI_RTQUEUES); eligible = false; break;
            }
            run_on(cpu, t);
            if (eligible && t->sched_pri > best_pri) {
                best = cpu;
                best_pri = t->sched_pri;
            }
        }
        go_idle(7);
        CHECK(signals == (best >= 0) && last_signal == best);
        for (int cpu = 0; cpu < 3; ++cpu) CHECK(reconsider(cpu) == (cpu == best));
        // Taken by a wake-up before the signal arrives: the thread stays where it is.
        state(7, PROCESSOR_DISPATCHING);
        for (int cpu = 0; cpu < 3; ++cpu) CHECK(!reconsider(cpu));
    }
}

// On a Prime a fixed-priority thread gives way exactly when a time-share thread of the same priority does.
static void same_exit(void) {
    for (int pri = 31; pri <= 79; pri += 16) {
        for (int queued = pri - 1; queued <= pri + 1; ++queued) {
            for (int fresh = 0; fresh < 2; ++fresh) {
                ast_t answer[2];
                for (int mode = 0; mode < 2; ++mode) {
                    reset(true, true);
                    workers[0] = mode ? fixed(pri) : worker(pri);
                    workers[1] = worker(queued);
                    run_on(7, &workers[0]);
                    current->first_timeslice = fresh;
                    pset_lock(&prime);
                    run_queue_enqueue(&prime.pset_runq, &workers[1], SCHED_TAILQ);
                    pset_unlock(&prime);
                    thread_lock(&workers[0]);
                    answer[mode] = csw_check(&workers[0], current, AST_NONE);
                    thread_unlock(&workers[0]);
                }
                CHECK(answer[0] == answer[1]);
                CHECK(!!(answer[1] & AST_PREEMPT) == (queued > pri || (!fresh && queued == pri)));
            }
        }
    }
}
#endif

static void masks(void) {
    for (unsigned m = 0; m < 64; ++m) {
        for (int h = 0; h < 2; ++h) {
            for (int pref = 5; pref <= 7; ++pref) {
                reset(true, false);
                piano_prime_cpu = pref == 5 ? -1 : pref;
                job.pset_hint = pset_array[h];
                for (int i = 6; i <= 7; ++i)
                    state(i, m & bit(i-6) ? PROCESSOR_IDLE : PROCESSOR_RUNNING);
                current = &cpus[0];
                prime.recommended_bitmask = ((m >> 2) & 3) << 6;
                prime.perfcontrol_cpu_migration_bitmask = (m >> 4) << 6;
                unsigned ok = (m & (m >> 2) & ~(m >> 4)) & 3;
                int expected = !ok ? 0 : (ok == 2 || (ok == 3 && pref == 7)) ? 7 : 6;
                CHECK(place(&workers[0]) == expected);
            }
        }
    }
}
#endif

#if STATS
static int read_pull(void) {
    int value;
    struct output r = {0};
    CHECK(!sysctl_piano_oryon_prime_pull(NULL, NULL, 0, &r));
    CHECK(r.n == sizeof(value));
    memcpy(&value, r.bytes, r.n);
    return value;
}

static void read_counts(struct output *r) {
    memset(r, 0xa5, sizeof(*r));
    CHECK(!sysctl_piano_oryon_prime_stats(NULL, NULL, 0, r));
    CHECK(r->n && r->bytes[r->n - 1] == 0 && strlen(r->bytes) + 1 == r->n);
}

static void observations(void) {
    struct output r;
    CHECK(!piano_oryon_prime_stats);
    struct piano_prime_counts zero[MAX_CPUS] = {0};
    CHECK(!memcmp(zero, piano_counts, sizeof(zero)));
    reset(true, false);
    CHECK(read_pull() == 1);
    piano_oryon_prime_first = 0;
    CHECK(read_pull() == 0);
    read_counts(&r);
    CHECK(!strcmp(r.bytes, "stats=0 pull_arg=1 first=0"));

    piano_oryon_prime_stats = 1;
    reset(false, true);
    CHECK(!read_pull() && place(&workers[0]) == 0);
    go_idle(7);
    start(0, &workers[0]);
    CHECK(!signals && !current->ast && !piano_pull_pending && !piano_pullable);
    CHECK(piano_counts[0].base == 1 && piano_counts[0].idle == 1);
    workers[0].bound_processor = current;
    on_core(current, &workers[0]);
    CHECK(piano_counts[0].base == 1);

    reset(true, false);
    stale = true;
    job.pset_hint = &base;
    CHECK(place(&workers[0]) == 6);
    stale = false;
    CHECK(piano_counts[7].negative == 1 && piano_counts[7].recovered == 1);
    start(6, &workers[0]);
    CHECK(piano_counts[6].prime == 1);
    reset(true, true);
    job.pset_hint = &base;
    CHECK(place(&workers[0]) == 0);
    CHECK(piano_counts[7].negative == 2 && piano_counts[7].recovered == 1);
    start(0, &workers[0]);
    CHECK(piano_counts[0].base == 2 && piano_counts[0].idle == 1);
    go_idle(7);
    CHECK(signals == 1 && piano_counts[7].ipi == 1 && reconsider(0));
    CHECK(piano_counts[0].review == 3 && !piano_counts[0].local);

    reset(true, true);
    CHECK(place(&workers[0]) == 0);
    go_idle(7);
    start(0, &workers[0]);
    CHECK(!signals && current->ast && piano_counts[0].local == 1);
    read_counts(&r);
    CHECK(strstr(r.bytes, "cpu=0 negative=0 recovered=0 base=3 idle=2 prime=0 ipi=0 local=1 review=3"));
    memset(piano_counts, 0xff, sizeof(piano_counts));
    read_counts(&r);
    CHECK(strstr(r.bytes, "cpu=7 negative=18446744073709551615"));
    CHECK(!strcmp(r.bytes + r.n - 28, "review=18446744073709551615"));
}
#endif

#if WS_TIME
static void ws_run(int cpu, thread_t t, uint64_t from, uint64_t to) {
    state(cpu, PROCESSOR_RUNNING);
    current->active_thread = t;
    current->last_dispatch = from;
    on_core(current, t);
    current->active_thread = current->idle_thread;
    current->last_dispatch = to;
    on_core(current, current->idle_thread);
}

static void ws_time(void) {
    struct output r;
    struct task ws = {.pset_hint = &prime, .max_priority = MAXPRI_RESERVED};
    struct thread draw = fixed(79), other = fixed(79), app = worker(47);
    reset(true, true);
    draw.task = other.task = &ws;
    ws.threads.next = &draw;
    job.max_priority = 63;
    job.threads.next = &app;
    ws_run(0, &draw, 100, 150);
    ws_run(7, &draw, 200, 260);
    ws_run(7, &draw, 300, 301);
    ws_run(3, &other, 300, 400);
    ws_run(4, &app, 300, 400);
    memset(&r, 0xa5, sizeof(r));
    CHECK(!sysctl_piano_ws_main_us(NULL, NULL, 0, &r));
    CHECK(!strcmp(r.bytes, "50 0 0 0 0 0 0 61") && r.n == strlen(r.bytes) + 1);
    for (int i = 0; i < 8; ++i) piano_ws_main[i].ticks = UINT64_MAX / 1000;
    CHECK(!sysctl_piano_ws_main_us(NULL, NULL, 0, &r));
    CHECK(r.n == strlen(r.bytes) + 1 && r.n == 8 * 18);
}
#endif

int main(void) {
#if PATCHED
    CHECK(piano_oryon_prime_pull == 0);
    int order[] = {0, 1, 2, 6, 7};
    permutations(order, 0);
    CHECK(schedules == 240);
    masks();
    restrictions();
    frame_thread();
#if FIXED_PULL
    priority_order();
    same_exit();
#endif
    races();
#endif
    for (int enabled = 0; enabled <= PATCHED; ++enabled) {
        handoff(enabled);
        wave(enabled, false, 0);
        wave(enabled, false, 1);
        wave(enabled, false, 3);
        wave(enabled, true, 0);
    }
#if STATS
    observations();
#endif
#if WS_TIME
    ws_time();
#endif
    printf("%s %u checks passed\n", FIXED_PULL ? "0181" : WS_TIME ? "0180" : STATS ? "0153" : PATCHED ? "0151" : "0150", checks);
    return 0;
}
