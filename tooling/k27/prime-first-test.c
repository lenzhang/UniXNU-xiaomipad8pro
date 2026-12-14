/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "piano_prime_idle.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>

#define ARM64_BOARD_CONFIG_BCM2837 1
#define __AMP__ 1
#define PSET_AMP_P 1
#define PROCESSOR_IDLE 0
#define BASEPRI_RTQUEUES 97
#define TH_IDLE 1
#define THREAD_BOUND_PSET_NONE 255
#define PROCESSOR_NULL NULL
#define PROCESSOR_SET_NULL NULL
#define AFFINITY_SET_NULL NULL
#define CLUSTER_TYPE_P 1
#define QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE UINT64_C(1)
#define TUNABLE(type, name, arg, value) static type name = value
#define SECURITY_READ_ONLY_LATE(decl) decl
#define os_atomic_inc(address, order) (++*(address))
#define os_atomic_load(address, order) (*(address))

typedef struct pset *processor_set_t;
typedef struct processor {
	int id;
	processor_set_t processor_set;
	bool first_timeslice;
} *processor_t;

struct pset {
	int pset_type;
	unsigned cluster_id, node;
	uint64_t cpu_state_map[1];
	uint64_t recommended_bitmask;
	uint64_t perfcontrol_cpu_preferred_bitmask;
	uint64_t perfcontrol_cpu_migration_bitmask;
	uint64_t pending_AST_URGENT_cpu_mask;
	int cpu_preferred_last_chosen;
};

typedef struct {
	unsigned num_cpus;
	struct { unsigned die_cluster_id; } clusters[2];
	struct { unsigned cpu_id, phys_id; } cpus[8];
} ml_topology_info_t;

static const ml_topology_info_t topology = {
	.num_cpus = 8,
	.clusters = {{0}, {1}},
	.cpus = {{0, 0}, {1, 0x100}, {2, 0x200}, {3, 0x300}, {4, 0x400}, {5, 0x500},
	    {6, 0x10000}, {7, 0x10100}},
};

static const ml_topology_info_t *ml_get_topology_info(void) { return &topology; }

enum bucket {
	TH_BUCKET_FIXPRI,
	TH_BUCKET_SHARE_FG,
#if CONFIG_SCHED_CLUTCH
	TH_BUCKET_SHARE_IN,
#endif
	TH_BUCKET_SHARE_DF,
	TH_BUCKET_SHARE_UT,
	TH_BUCKET_SHARE_BG,
	TH_BUCKET_RUN,
};

typedef struct task { int id; } *task_t;
static struct task kernel_task_storage, user_task_storage;
static task_t kernel_task = &kernel_task_storage;

typedef struct thread {
	task_t task;
	int sched_pri;
	unsigned state;
	processor_t bound_processor;
	unsigned th_bound_pset_id;
	void *affinity_set;
	enum bucket th_sched_bucket;
} *thread_t;

static task_t get_threadtask(thread_t thread) { return thread->task; }

static struct pset base, prime;
static struct processor processors[8];
static processor_t processor_array[8];
static processor_set_t held_pset;
static processor_set_t lose_idle_on_lock;
static unsigned prime_lock_switches;
static int piano_prime_cpu = 7;
static uint64_t piano_prime_idle_picks;
static bool piano_oryon_topology = true;

static uint32_t ml_get_cpu_number_type(int type, bool logical, bool available)
{
	assert(type == CLUSTER_TYPE_P && logical && !available);
	return sizeof(processors) / sizeof(processors[0]);
}

static uint32_t ml_get_cluster_number_type(int type)
{
	assert(type == CLUSTER_TYPE_P);
	return 2;
}

static uint64_t cpu_bit(int cpu) { return UINT64_C(1) << cpu; }
static int lsb_first(uint64_t map) { return map ? __builtin_ctzll(map) : -1; }
static int lsb_next(uint64_t map, int prev)
{
	return prev < 63 ? lsb_first(map & (UINT64_MAX << (prev + 1))) : -1;
}

static void pset_assert_locked(processor_set_t pset) { assert(pset == held_pset); }

static processor_set_t
change_locked_pset(processor_set_t old, processor_set_t next)
{
	pset_assert_locked(old);
	if (old != next) {
		held_pset = NULL;
		if (next == &prime) ++prime_lock_switches;
		if (next == lose_idle_on_lock) {
			next->cpu_state_map[PROCESSOR_IDLE] = 0;
			lose_idle_on_lock = NULL;
		}
		held_pset = next;
	}
	return next;
}

#include "prime-policy.h"

static unsigned checks;
#define CHECK(condition) do { ++checks; assert(condition); } while (0)

static void
load_idle(uint64_t bits)
{
	base.cpu_state_map[PROCESSOR_IDLE] = bits & 0x3f;
	prime.cpu_state_map[PROCESSOR_IDLE] = bits & 0xc0;
}

static int
pick(thread_t thread, processor_set_t starting)
{
	held_pset = starting;
	processor_t cpu = choose_idle_for_thread(starting, thread);
	if (cpu == NULL) {
		CHECK(held_pset == starting);
		return -1;
	}
	CHECK(cpu->processor_set == held_pset);
	return cpu->id;
}

static void
test_all_idle_maps(struct thread thread)
{
	for (unsigned idle = 0; idle <= 0xff; ++idle) {
		load_idle(idle);
		for (enum bucket bucket = TH_BUCKET_FIXPRI; bucket < TH_BUCKET_RUN; ++bucket) {
			thread.th_sched_bucket = bucket;
			const bool background = bucket == TH_BUCKET_SHARE_UT || bucket == TH_BUCKET_SHARE_BG;
			const int low = lsb_first(idle & 0x3f);
			const int fast = idle & 0x80 ? 7 : idle & 0x40 ? 6 : -1;
			const int expected = background ? (low >= 0 ? low : fast) : (fast >= 0 ? fast : low);
			uint64_t prime_before = piano_prime_pset_picks;
			uint64_t spill_before = piano_prime_spill_picks;
			CHECK(pick(&thread, &base) == expected);
			CHECK(pick(&thread, &prime) == expected);
			CHECK(piano_prime_pset_picks - prime_before == (!background && expected >= 6 ? 2u : 0u));
			CHECK(piano_prime_spill_picks - spill_before == (!background && expected >= 0 && expected < 6 ? 2u : 0u));
		}
	}
}

static void
test_default_placement(struct thread thread)
{
	/* The requested CPU breaks ties inside d1. It never sets the d1 boundary.
	 * Exhaust both Prime bits independently for idle, recommended and avoided. */
	const int requests[] = {-1, 6, 7};
	for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
		piano_prime_cpu = requests[i];
		for (unsigned masks = 0; masks < 64; ++masks) {
			unsigned idle = masks & 3;
			unsigned recommended = (masks >> 2) & 3;
			unsigned avoided = masks >> 4;
			unsigned eligible = idle & recommended & ~avoided;
			int expected = eligible == 3 ? (requests[i] == 7 ? 7 : 6) :
			    eligible == 2 ? 7 : eligible == 1 ? 6 : 1;
			load_idle((idle << 6) | cpu_bit(1));
			prime.recommended_bitmask = recommended << 6;
			prime.perfcontrol_cpu_migration_bitmask = avoided << 6;

			/* CPU 0 is running a spilled worker. A fresh dispatch can
			 * choose Prime even while the running worker keeps its slice. */
			processors[0].first_timeslice = true;
			CHECK(!avoid_for_prime_policy(&processors[0], &thread));
			uint64_t hits = piano_prime_idle_picks;
			CHECK(pick(&thread, &base) == expected);
			CHECK(pick(&thread, &prime) == expected);
			CHECK(piano_prime_idle_picks - hits == (expected == requests[i] ? 2u : 0u));
			processors[0].first_timeslice = false;
			CHECK(avoid_for_prime_policy(&processors[0], &thread) == (eligible != 0));
		}
	}
	prime.recommended_bitmask = 0xc0;
	prime.perfcontrol_cpu_migration_bitmask = 0;
	piano_prime_cpu = 7;
}

static void
test_eight_workers(struct thread thread)
{
	load_idle(0xff);
	thread.th_sched_bucket = TH_BUCKET_SHARE_DF;
	const int expected[] = {7, 6, 0, 1, 2, 3, 4, 5};
	CHECK(all_p_parallelism(0) == sizeof(expected) / sizeof(expected[0]));
	CHECK(all_p_parallelism(QOS_PARALLELISM_CLUSTER_SHARED_RESOURCE) == 2);
	for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
		const int cpu = pick(&thread, i % 2 ? &prime : &base);
		CHECK(cpu == expected[i]);
		processors[cpu].processor_set->cpu_state_map[PROCESSOR_IDLE] &= ~cpu_bit(cpu);
	}
	CHECK(pick(&thread, &prime) == -1);  /* both psets busy: defer to AMP busy selection */
	CHECK(all_p_parallelism(0) == 8);  /* busy CPUs still count toward parallelism */
}

static void
test_rebalance(struct thread thread)
{
	load_idle(0);
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
	load_idle(cpu_bit(7));
	processors[0].first_timeslice = true;
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
	processors[0].first_timeslice = false;
	CHECK(avoid_for_prime_policy(&processors[0], &thread));
	CHECK(!avoid_for_prime_policy(&processors[6], &thread));
	prime.recommended_bitmask = cpu_bit(6);
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
	prime.recommended_bitmask = 0xc0;
	thread.th_sched_bucket = TH_BUCKET_SHARE_UT;
	CHECK(!avoid_for_prime_policy(&processors[6], &thread));
	load_idle(cpu_bit(3));
	CHECK(avoid_for_prime_policy(&processors[6], &thread));
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
}

static void
test_contention_and_masks(struct thread thread)
{
	load_idle(0xff);
	prime.recommended_bitmask = cpu_bit(6);
	CHECK(pick(&thread, &base) == 6);  /* CPU 7 is de-recommended. */
	prime.recommended_bitmask = 0;
	CHECK(pick(&thread, &prime) == 0);
	prime.recommended_bitmask = 0xc0;
	prime.perfcontrol_cpu_migration_bitmask = cpu_bit(7);
	prime.perfcontrol_cpu_preferred_bitmask = cpu_bit(7);
	CHECK(pick(&thread, &base) == 6);
	load_idle(0xbf);  /* CPU 7 is the only idle Prime CPU and is avoided. */
	unsigned lock_switches = prime_lock_switches;
	CHECK(pick(&thread, &base) == 0);
	CHECK(prime_lock_switches == lock_switches);
	load_idle(0x80);
	CHECK(pick(&thread, &base) == -1);  /* Leave the generic fallback available. */
	CHECK(prime_lock_switches == lock_switches);
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
	prime.perfcontrol_cpu_migration_bitmask = 0;
	prime.perfcontrol_cpu_preferred_bitmask = cpu_bit(6);
	load_idle(0xff);
	CHECK(pick(&thread, &base) == 7);
	prime.perfcontrol_cpu_preferred_bitmask = 0;
	load_idle(0x3f);
	lock_switches = prime_lock_switches;
	CHECK(pick(&thread, &base) == 0);
	CHECK(prime_lock_switches == lock_switches);  /* Both Prime cores busy. */
	load_idle(0xff);
	piano_prime_cpu = -1;
	CHECK(pick(&thread, &base) == 6);  /* intra-pset A/B still leaves Prime-first on */
	piano_prime_cpu = 7;
	uint64_t cpu7_before = piano_prime_idle_picks;
	CHECK(pick(&thread, &base) == 7);
	CHECK(piano_prime_idle_picks == cpu7_before + 1);

	lose_idle_on_lock = &prime;
	CHECK(pick(&thread, &base) == 0);  /* snapshot stale by the time c1 is locked */
	CHECK(lose_idle_on_lock == NULL);
	load_idle(0xc0);
	lose_idle_on_lock = &prime;
	CHECK(pick(&thread, &base) == -1); /* failed remote probe restores the original lock */
	CHECK(lose_idle_on_lock == NULL);
	load_idle(0xff);
	prime.node = 1;
	CHECK(pick(&thread, &base) == -1);
	prime.node = 0;
	load_idle(0xff);
	thread.th_sched_bucket = TH_BUCKET_SHARE_BG;
	lose_idle_on_lock = &base;
	CHECK(pick(&thread, &prime) == 7);  /* c0 saturation permits idle-only overflow */
	CHECK(lose_idle_on_lock == NULL);
}

static void
test_bypasses(struct thread thread)
{
	piano_oryon_prime_first = 0;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	CHECK(!avoid_for_prime_policy(&processors[0], &thread));
	CHECK(all_p_parallelism(0) == 8);
	piano_oryon_prime_first = 1;
	piano_prime_pset = NULL;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	piano_prime_pset = &prime;
	piano_oryon_base_pset = NULL;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	piano_oryon_base_pset = &base;
	piano_oryon_topology = false;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	piano_oryon_topology = true;

	thread.sched_pri = BASEPRI_RTQUEUES;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	thread.sched_pri = BASEPRI_RTQUEUES - 1;
	thread.state = TH_IDLE;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	thread.state = 0;
	thread.bound_processor = &processors[0];
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	thread.bound_processor = NULL;
	thread.th_bound_pset_id = 0;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	thread.th_bound_pset_id = THREAD_BOUND_PSET_NONE;
	thread.affinity_set = &base;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
	thread.affinity_set = NULL;
	thread.th_sched_bucket = TH_BUCKET_RUN;
	CHECK(piano_oryon_preferred_pset(&thread) == NULL);
}

/* k27 0168: kernel_task threads prefer the base pset (stock sched_amp keeps them off the P cluster). */
static void
test_kernel_task_base(struct thread thread)
{
	struct thread kernel = thread;
	kernel.task = kernel_task;
	CHECK(piano_oryon_kernel_base == 1);
	for (enum bucket bucket = TH_BUCKET_FIXPRI; bucket < TH_BUCKET_RUN; ++bucket) {
		kernel.th_sched_bucket = bucket;
		thread.th_sched_bucket = bucket;
		CHECK(piano_oryon_preferred_pset(&kernel) == &base);
		const bool background = bucket == TH_BUCKET_SHARE_UT || bucket == TH_BUCKET_SHARE_BG;
		CHECK(piano_oryon_preferred_pset(&thread) == (background ? &base : &prime));
	}
	kernel.th_sched_bucket = TH_BUCKET_FIXPRI;
	thread.th_sched_bucket = TH_BUCKET_FIXPRI;

	load_idle(0xff);
	CHECK(pick(&kernel, &prime) == 0);   /* a base CPU, not cpu7 */
	CHECK(pick(&thread, &base) == 7);    /* a user FIXPRI thread still goes Prime-first */
	load_idle(0xc0);
	CHECK(pick(&kernel, &base) == 7);    /* no idle base CPU: spill to an idle Prime CPU */
	load_idle(0x00);
	CHECK(pick(&kernel, &base) == -1);   /* nothing idle: the generic AMP path decides */

	/* A spilled kernel thread on Prime goes back to base at the slice boundary when base has an idle CPU. */
	load_idle(cpu_bit(2));
	processors[7].first_timeslice = true;
	CHECK(!avoid_for_prime_policy(&processors[7], &kernel));
	processors[7].first_timeslice = false;
	CHECK(avoid_for_prime_policy(&processors[7], &kernel));
	CHECK(!avoid_for_prime_policy(&processors[2], &kernel));
	load_idle(cpu_bit(6));
	CHECK(!avoid_for_prime_policy(&processors[2], &kernel));   /* a kernel thread is not pulled to Prime */
	CHECK(avoid_for_prime_policy(&processors[2], &thread));    /* a user thread still is */

	/* Bypasses still win over the kernel_task rule. */
	kernel.sched_pri = BASEPRI_RTQUEUES;
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	kernel.sched_pri = 81;
	kernel.bound_processor = &processors[7];
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	kernel.bound_processor = NULL;
	kernel.th_bound_pset_id = 1;
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	kernel.th_bound_pset_id = THREAD_BOUND_PSET_NONE;
	kernel.affinity_set = &prime;
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	kernel.affinity_set = NULL;
	kernel.state = TH_IDLE;
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	kernel.state = 0;
	piano_oryon_prime_first = 0;
	CHECK(piano_oryon_preferred_pset(&kernel) == NULL);
	piano_oryon_prime_first = 1;

	/* The A/B sysctl restores 0147's Prime-first for kernel threads. */
	piano_oryon_kernel_base = 0;
	CHECK(piano_oryon_preferred_pset(&kernel) == &prime);
	load_idle(0xff);
	CHECK(pick(&kernel, &base) == 7);
	piano_oryon_kernel_base = 1;
	load_idle(0xff);
}

int
main(void)
{
	base = (struct pset){.pset_type = PSET_AMP_P, .recommended_bitmask = 0x3f};
	prime = (struct pset){.pset_type = PSET_AMP_P, .cluster_id = 1, .recommended_bitmask = 0xc0};
	for (int i = 0; i < 8; ++i) {
		processors[i] = (struct processor){.id = i, .processor_set = i < 6 ? &base : &prime};
		processor_array[i] = &processors[i];
	}
	register_pset(&base);
	register_pset(&prime);
	CHECK(piano_oryon_base_pset == &base && piano_prime_pset == &prime);
	CHECK(piano_prime_cpumask == (cpu_bit(6) | cpu_bit(7)));
	struct thread thread = {.task = &user_task_storage, .sched_pri = 31, .th_bound_pset_id = THREAD_BOUND_PSET_NONE,
	    .th_sched_bucket = TH_BUCKET_SHARE_DF};
	test_bypasses(thread);
	test_default_placement(thread);
	test_eight_workers(thread);
	test_rebalance(thread);
	test_contention_and_masks(thread);
	test_all_idle_maps(thread);
	test_kernel_task_base(thread);
	printf("Oryon Prime-first (CONFIG_SCHED_CLUTCH=%d): %u checks passed\n", CONFIG_SCHED_CLUTCH, checks);
	return 0;
}
