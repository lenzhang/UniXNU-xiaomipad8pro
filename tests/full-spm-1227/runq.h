/* SPDX-License-Identifier: GPL-2.0-or-later */
struct thread_group; typedef struct thread *thread_t;
#define NRQS 64
#define TRUE 1
#define FALSE 0
#define THREAD_NULL NULL
#define PROCESSOR_NULL NULL
#define SCHED_HEADQ 1
#define SCHED_TAILQ 2
#define TH_RUN 4
#define TH_IDLE 0x80
#define BASEPRI_USER_INITIATED 37
#define BASEPRI_DEFAULT 31
#define BASEPRI_UTILITY 20
#define MAXPRI_THROTTLE 4
#define NSEC_PER_USEC 1000
#define MACRO_BEGIN do {
#define MACRO_END } while (0)
#define panic(...) abort()
typedef int boolean_t, ast_t, sched_options_t;
enum { TH_MODE_REALTIME, TH_MODE_FIXED, TH_MODE_TIMESHARE };
typedef struct run_queue {
    int count, highq, urgency;
    uint64_t bitmap;
    circle_queue_head_t queues[NRQS];
} *run_queue_t;
typedef struct pset {
    unsigned cluster_id, online_processor_count;
    uint64_t pending_spill_cpu_mask;
    struct run_queue pset_runq;
} *processor_set_t;
typedef struct processor {
    processor_set_t processor_set;
    struct run_queue runq;
    unsigned cpu_id;
} *processor_t;
#if REVISED
#include <kern/piano_amp_interactivity.h>
#endif
struct thread_group {
    unsigned tg_flags;
#if REVISED
    struct piano_amp_group tg_amp;
#endif
};
typedef struct thread {
    struct link runq_links;
    struct thread_group *thread_group;
    processor_t bound_processor, runq;
    uint8_t th_amp_run_bucket, th_amp_queued_bucket;
    int state, base_pri, sched_pri, sched_mode, pri_shift;
    unsigned th_sched_bucket, cpu_delta, sched_usage, sched_stamp, cpu_usage, sched_flags;
    uint64_t safe_release;
    uint64_t ticks, sched_time_save;
} *thread_t;
struct pulled_thread_queue { unsigned count; };
static uint64_t clock_ticks = 1;
static processor_set_t ecore_set, pcore_set;
static thread_t active;
static unsigned sched_run_buckets[TH_BUCKET_MAX], sched_pri_shifts[TH_BUCKET_MAX];
static unsigned changes;
#define pset_unlock(p) ((void)(p))
#define pset_lock(p) ((void)(p))
#define pset_is_recommended(p) true
#define pulled_thread_queue_enqueue(q,t) (assert(!(t)->runq), ++(q)->count)
#define bit_test(m,b) (((m) >> (b)) & 1)
#define SCHED(x) x
#define priority_is_urgent(p) ((p) > BASEPRI_USER_INITIATED)
#define SCHED_STATS_RUNQ_CHANGE(r,c) (++changes)
/* XNU publishes a NULL runq after a release fence. At that point
 * group changes can proceed without waiting for this pset lock. */
static unsigned late_unlinks;
#define thread_clear_runq(t) do { if ((t)->th_amp_queued_bucket) ++late_unlinks; (t)->runq = NULL; } while (0)
#define thread_set_runq_locked(t,p) ((t)->runq = (p))
#define thread_get_runq_locked(t) ((t)->runq)
#define thread_assert_runq_nonnull(t) assert((t)->runq)
#define thread_assert_runq_null(t) assert(!(t)->runq)
#define assert_thread_magic(t) assert(t)
#define rq_bitmap_set(m,b) ((m) |= 1ULL << (b))
#define bitmap_clear(m,b) ((m) &= ~(1ULL << (b)))
#define bitmap_first(m,n) ((m) ? 63 - __builtin_clzll(m) : -1)
#define sched_amp_init() ((void)0)
#define mach_absolute_time() (clock_ticks)
#define clock_interval_to_absolutetime_interval(us,ns,d) (*(d) = ((uint64_t)(us) * 192 / 10))
#define recount_thread_time_mach(t) ((t)->ticks)
#define current_thread() active
#define sched_compute_timeshare_priority(t) ((t)->sched_pri)
static unsigned sched_tick;
#define sched_decay_usage_age_factor 1
#define TH_SFLAG_FAILSAFE 1
#define sched_thread_mode_undemote(t,s) abort()
/* Keep the input priority tie across scheduler maintenance. */
#define thread_recompute_sched_pri(t,s) ((void)(t))

static struct thread_group *tg_system;
#define thread_group_get_flags(g) ((g)->tg_flags)
#define thread_group_get_home_group(t) ((t)->thread_group)
#define __kdebug_only
#define thread_group_flags_update_lock() ((void)0)
#define thread_group_flags_update_unlock() ((void)0)
#define machine_thread_group_flags_update(...) ((void)0)
#define KDBG(code,id,flags,old) ((void)(old))
#define KDBG_RELEASE(...) ((void)home_tg)
#define thread_notify_thread_group_change_self(t,old,g) ((void)(old))
#define thread_mark_thread_group_hierarchy_resolved(t) ((void)0)
