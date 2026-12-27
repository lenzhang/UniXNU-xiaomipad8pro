// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The clutch scheduler's ageout as sched_clutch.c calls it: pending time, CPU history, score and thread removal of one bucket group.
// test-k27-clutch-ageout.py puts the kernel's own sources at KERNEL_SOURCES, once with the Edge scheduler and once without.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define assert(x) do { if (!(x)) { fprintf(stderr, "kernel assert, line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define _Atomic
#define os_atomic_load(p, m) (*(p))
#define os_atomic_load_wide(p, m) (*(p))
#define os_atomic_dec(p, m) (--*(p))
#define os_atomic_rmw_loop(p, ov, nv, m, ...) do { (ov) = *(p); __VA_ARGS__; *(p) = (nv); } while (0)
#define os_atomic_rmw_loop_give_up() break
#define KDBG(...) ((void)0)
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

typedef enum { TH_BUCKET_FIXPRI, TH_BUCKET_SHARE_FG, TH_BUCKET_SHARE_IN, TH_BUCKET_SHARE_DF, TH_BUCKET_SHARE_UT, TH_BUCKET_SHARE_BG,
	TH_BUCKET_SCHED_MAX } sched_bucket_t;
typedef int boolean_t;
typedef uint8_t pset_id_t;
typedef uint32_t sched_clutch_bucket_options_t;
#define SCHED_CLUTCH_BUCKET_OPTIONS_NONE 0
#define THREAD_NULL ((thread_t)0)
#define PROCESSOR_NULL ((processor_t)0)
#define PULLED_ITEMS 4

struct thread_group { uint32_t tg_flags; };
static uint32_t thread_group_get_flags(struct thread_group *tg) { return tg->tg_flags; }
struct processor_set { int lock; };
typedef struct processor_set *processor_set_t;
struct processor { processor_set_t processor_set; };
typedef struct processor *processor_t;
struct sched_clutch_root { pset_id_t scr_pset_id; uint16_t scr_thr_count; };
typedef struct sched_clutch_root *sched_clutch_root_t;
struct thread { processor_t runq; struct thread_group *thread_group; sched_bucket_t th_sched_bucket; bool th_bound_pset_enqueued; struct thread *next; };
typedef struct thread *thread_t;
typedef struct run_queue *run_queue_t;
struct sched_clutch_bucket_group;
struct sched_clutch_bucket { struct sched_clutch_bucket_group *scb_group; sched_clutch_root_t scb_root; uint16_t scb_thr_count; uint8_t scb_bucket; thread_t scb_thread_timeshare_queue; };
typedef struct sched_clutch_bucket *sched_clutch_bucket_t;
struct sched_clutch;
typedef struct sched_clutch *sched_clutch_t;

static struct sched_clutch_root root;
static struct { struct sched_clutch_root pset_clutch_root; } bootSet, *sched_boot_pset = &bootSet;
static uint64_t now;
static int bucketLoad;
#define mach_absolute_time() now
#define mach_approximate_time() now
#define sched_clutch_global_bucket_load_get(b) bucketLoad
#define sched_clutch_hierarchy_locked_assert(r) ((void)(r))
#define pset_lock(p) ((void)((p)->lock = 1))
#define pset_unlock(p) ((void)((p)->lock = 0))
#define SCHED_CLUTCH_THREAD_ELIGIBLE(t) true
#define sched_clutch_processor_root_clutch(p) (&root)
#define sched_clutch_thread_bound_runq(p, t) ((run_queue_t)0)
#define run_queue_remove(rq, t) ((void)(rq))
#define thread_get_runq_locked(t) ((t)->runq)
#define thread_assert_runq_null(t) assert(!(t)->runq)
#define thread_assert_runq_nonnull(t) assert((t)->runq)
#define thread_clear_runq(t) ((t)->runq = NULL)
// The queues above the bucket group: their order is not under test.
#define sched_edge_pset_cumulative_count_decr(r, b) ((void)0)
#define sched_edge_shared_rsrc_runnable_load_decr(r, t) ((void)0)
#define sched_edge_bound_thread_remove(r, t) abort()
#define sched_clutch_root_urgency_dec(r, t) ((void)0)
#define priority_queue_remove(q, l) ((void)0)
#define remqueue(l) ((void)0)
#define sched_clutch_thr_count_dec(c) (--*(c))
#define sched_clutch_bucket_empty(b, r, ts, o) ((void)0)
#define sched_clutch_bucket_update(b, r, ts, o) ((void)0)
struct pulled_thread_queue { int count; };
#define pulled_thread_queue_enqueue(q, t) ((void)++(q)->count)
#define qe_foreach_element_safe(t, head, link) for (thread_t next_ = *(head); (t) = next_, (t) && ((next_ = (t)->next), true); )
static sched_clutch_t sched_clutch_for_thread(thread_t t);

KERNEL_SOURCES

static struct sched_clutch clutch;
static sched_clutch_t sched_clutch_for_thread(thread_t t) { (void)t; return &clutch; }

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "edge=%d line %d: %s\n", CONFIG_SCHED_EDGE, __LINE__, #x); } } while (0)

enum { PRI = 8, DELTA = 100, WINDOW = 1000 };
static struct thread_group group;
static struct sched_clutch_bucket buckets[TH_BUCKET_SCHED_MAX];

static sched_clutch_bucket_group_t fresh(sched_bucket_t b, uint64_t used, uint64_t blocked, uint64_t score)
{
	sched_clutch_bucket_group_t g = &clutch.sc_clutch_groups[b];
	*g = (struct sched_clutch_bucket_group){.scbg_bucket = (uint8_t)b, .scbg_clutch = &clutch, .scbg_clutch_buckets = &buckets[b]};
	clutch.sc_tg = &group;
	g->scbg_cpu_data.cpu_data.scbcd_cpu_used = used;
	g->scbg_cpu_data.cpu_data.scbcd_cpu_blocked = blocked;
	g->scbg_interactivity_data.scct_count = score;
	g->scbg_interactivity_data.scct_timestamp = 1;
	g->scbg_pending_data.scct_count = 1;
	g->scbg_pending_data.scct_timestamp = 1000;
	return g;
}
static unsigned scoreAt(sched_clutch_bucket_group_t g, uint64_t t) { return sched_clutch_bucket_group_interactivity_score_calculate(g, t); }

static void test_ageout(void)
{
	// A group that only ever computed and now waits: one point for each interval it waits, up to the top.
	for (unsigned n = 1; n <= 2 * PRI + 2; ++n) {
		sched_clutch_bucket_group_t g = fresh(TH_BUCKET_SHARE_DF, 5000, 0, 0);
		CHECK(scoreAt(g, 1000 + n * DELTA) == (n < 2 * PRI ? n : 2 * PRI));
		CHECK(g->scbg_pending_data.scct_timestamp == 1000 + n * DELTA);
	}
	// The same wait seen in steps gives the same points.
	sched_clutch_bucket_group_t g = fresh(TH_BUCKET_SHARE_DF, 5000, 0, 0);
	for (unsigned n = 1; n <= 2 * PRI; ++n) CHECK(scoreAt(g, 1000 + n * DELTA) == n);
	// 256 intervals are not none.
	g = fresh(TH_BUCKET_SHARE_DF, 5000, 1000, 1);
	CHECK(scoreAt(g, 1000 + 256 * DELTA) == 2 * PRI && g->scbg_pending_data.scct_timestamp == 1000 + 256 * DELTA);
	// Little history, or none: the point counts from the score there was, over a window long enough to hold it.
	g = fresh(TH_BUCKET_SHARE_DF, 10, 3, 0);
	CHECK(scoreAt(g, 1000 + DELTA) == PRI * 3 / 10 + 1 && g->scbg_cpu_data.cpu_data.scbcd_cpu_used + g->scbg_cpu_data.cpu_data.scbcd_cpu_blocked == WINDOW);
	g = fresh(TH_BUCKET_SHARE_DF, 0, 0, 3);
	CHECK(scoreAt(g, 1000 + DELTA) == 4);
	// A rescale without a wait keeps what the group did.
	g = fresh(TH_BUCKET_SHARE_DF, 20 * WINDOW, 0, 0);
	CHECK(scoreAt(g, 1001) == 0 && g->scbg_cpu_data.cpu_data.scbcd_cpu_used == 2 * WINDOW);
	// No wait and no rescale: nothing moves.
	g = fresh(TH_BUCKET_SHARE_DF, 600, 300, 0);
	CHECK(scoreAt(g, 1001) == PRI / 2 && g->scbg_cpu_data.cpu_data.scbcd_cpu_used == 600 && g->scbg_cpu_data.cpu_data.scbcd_cpu_blocked == 300);
}

static void test_critical(void)
{
	for (unsigned b = TH_BUCKET_SHARE_FG; b < TH_BUCKET_SCHED_MAX; ++b) {
		group.tg_flags = 0;
		CHECK(scoreAt(fresh((sched_bucket_t)b, 5000, 0, 0), 1001) == 0);
		group.tg_flags = THREAD_GROUP_FLAGS_CRITICAL;
		const unsigned want = b == TH_BUCKET_SHARE_FG || b == TH_BUCKET_SHARE_IN ? 2 * PRI : b == TH_BUCKET_SHARE_DF ? PRI : 0;
		CHECK(scoreAt(fresh((sched_bucket_t)b, 5000, 0, 0), 1001) == want);
	}
	CHECK(scoreAt(fresh(TH_BUCKET_SHARE_DF, 0, 500, 0), 1001) == 2 * PRI);   // the floor lowers nothing
	group.tg_flags = 0;
}

static struct processor_set set;
static struct processor cpu = {&set};
static thread_t queue2(sched_clutch_bucket_group_t g, struct thread *t)
{
	sched_clutch_bucket_t b = &buckets[g->scbg_bucket];
	*b = (struct sched_clutch_bucket){.scb_group = g, .scb_root = &root, .scb_thr_count = 2, .scb_bucket = g->scbg_bucket, .scb_thread_timeshare_queue = &t[0]};
	for (unsigned i = 0; i < 2; ++i) t[i] = (struct thread){.runq = &cpu, .thread_group = &group, .th_sched_bucket = (sched_bucket_t)g->scbg_bucket, .next = i ? NULL : &t[1]};
	clutch.sc_thr_count = root.scr_thr_count = 2;
	g->scbg_pending_data.scct_count = 2;
	return t;
}

static void test_removal(void)
{
	struct thread t[2];
	sched_clutch_bucket_group_t g = fresh(TH_BUCKET_SHARE_DF, 5000, 0, 0);
	queue2(g, t);
	now = 1250;
	CHECK(sched_clutch_processor_queue_remove(&cpu, &t[0]) && g->scbg_pending_data.scct_count == 1);
	CHECK(g->scbg_pending_data.scct_timestamp == 1000 && scoreAt(g, now) == 2);   // it did not run, so the group still waits
	CHECK(!sched_clutch_processor_queue_remove(&cpu, &t[0]) && !set.lock);
	CHECK(sched_clutch_processor_queue_remove(&cpu, &t[1]) && g->scbg_pending_data.scct_timestamp == SCHED_CLUTCH_BUCKET_GROUP_PENDING_INVALID);

	g = fresh(TH_BUCKET_SHARE_DF, 5000, 0, 0);
	queue2(g, t);
	sched_clutch_thread_remove(&root, &t[0], now, SCHED_CLUTCH_BUCKET_OPTIONS_NONE);
	CHECK(g->scbg_pending_data.scct_timestamp == 1250);                          // chosen to run: the wait starts again
#if CONFIG_SCHED_EDGE
	// A drain has more threads to come out than one: the group's wait lasts until the last of them.
	struct pulled_thread_queue pulled = {0};
	g = fresh(TH_BUCKET_SHARE_DF, 5000, 0, 0);
	queue2(g, t);
	g->scbg_pending_data.scct_count = 3;                                         // the third waits in another cluster
	sched_edge_clutch_bucket_threads_drain(&buckets[TH_BUCKET_SHARE_DF], &root, &pulled);
	CHECK(pulled.count == 2 && g->scbg_pending_data.scct_count == 1 && g->scbg_pending_data.scct_timestamp == 1000);
#endif
}

int main(void)
{
	bucketLoad = 1;
	for (unsigned b = 0; b < TH_BUCKET_SCHED_MAX; ++b) { sched_clutch_bucket_group_pending_delta[b] = DELTA - 10; sched_clutch_thread_quantum[b] = 10; }
	sched_clutch_bucket_group_adjust_threshold = 10 * WINDOW;
	test_ageout();
	test_critical();
	test_removal();
	printf("clutch ageout, edge=%d: %u checks, %u failures\n", CONFIG_SCHED_EDGE, checks, failures);
	return failures != 0;
}
