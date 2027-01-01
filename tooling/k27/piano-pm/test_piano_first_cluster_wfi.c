// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs piano_idle_cpu_setup and piano_idle_pick as the patches leave them. See test-piano-first-cluster-wfi.py.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "piano_pm_policy.h"
#include "piano_s2idle_policy.h"
#include "piano_prime_idle.h"

#define MAX_CPUS 8
#define PIANO_IDLE_LEVELS PIANO_PM_LEVELS
#define NSEC_PER_USEC 1000
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_or_orig(p, v, order) __atomic_fetch_or(p, v, __ATOMIC_ACQ_REL)
#define nanoseconds_to_absolutetime(ns, p) (*(p) = (ns))
#define ml_get_topology_info() (&topology)

typedef struct { int cpu_id, cluster_id; } core_t;
typedef struct { unsigned num_cpus; core_t cpus[MAX_CPUS]; } ml_topology_info_t;
typedef struct { int cpu_cluster_id; uint32_t cpu_phys_id; } cpu_data_t;

static ml_topology_info_t topology;
static bool piano_idle_ready = true, piano_llcc_live;
__attribute__((unused)) static bool piano_first_cluster_may, piano_idle_barred;
__attribute__((unused)) static int piano_rehearse_turn;
__attribute__((unused)) static uint32_t piano_rehearse_missed;
static int piano_cpuidle_max;
__attribute__((unused)) static int piano_cpuidle_level(void) { return piano_cpuidle_max; }
static int piano_llcc_island = 1, piano_llcc_override;
static uint32_t piano_latency_us = UINT32_MAX, piano_all_mask = 0xff, piano_idle_mask;
static uint64_t piano_idle_until[MAX_CPUS];
static uint64_t piano_counter(void) { return 1; }
static bool piano_llcc_island_cb(void *ctx) { (void)ctx; return true; }
static volatile uint32_t redistributor[8];
static volatile uint32_t *piano_gicr_of(uint32_t affinity) { (void)affinity; return redistributor; }   // 0209: always found
#include "staged.inc"

int
main(void)
{
	static struct piano_idle_cpu idle[MAX_CPUS];
	unsigned checks = 0, failures = 0;
	topology.num_cpus = MAX_CPUS;
	for (int i = 0; i < MAX_CPUS; i++) {
		topology.cpus[i] = (core_t){i, i >= 6};
	}
	for (int i = 0; i < MAX_CPUS; i++) {
		cpu_data_t cdp = {i >= 6, i < 6 ? (uint32_t)i << 8 : 0x10000u + ((uint32_t)(i - 6) << 8)};
		piano_idle_cpu_setup(&cdp, &idle[i]);
	}
	/* the park (no deadline) and the poll and idle loops (100 ms), for every level a boot argument can ask for; before and after
	 * the CPUs' first CPU_SUSPENDs came back; AWAKE: the level as the idle loop asks for it; while cpu3 has the turn for its first
	 * one; after a boot that lost a CPU, where none goes down; while a driver holds the latency (NativeUfs: 44 us), which counts
	 * awake and not asleep; and cpu6 without a first one in this boot */
	const uint64_t until[] = {UINT64_MAX, 100000000};
	for (int n = 0; n < 4 * 2 * 2 * 2 * 2 * 2 * 2 * 2; n++) {
		const int max = n & 3, u = n >> 2 & 1;
		const bool may = (n & 8) != 0, awake = (n & 16) != 0, turn = (n & 32) != 0, barred = (n & 64) != 0, hold = (n & 128) != 0,
		    missed = (n & 256) != 0;
		piano_first_cluster_may = may;
		piano_rehearse_turn = turn ? 3 : -1;
		piano_idle_barred = barred;
		piano_latency_us = hold ? 44 : UINT32_MAX;
		piano_rehearse_missed = missed ? 1u << 6 : 0;
		piano_cpuidle_max = max;
		piano_idle_mask = 0;
		for (int i = 0; i < MAX_CPUS; i++) {
			struct piano_idle_cpu *const pc = &idle[i];
			uint32_t param = 0;
			const int level = PICK(pc, i, awake ? AWAKE_LEVEL(pc) : max, 0, until[u], &param);
			const bool down = max != 0 && !barred && !(hold && awake) && !(missed && i == 6) && (i >= 6 || ((may || (turn && i == 3)) && !awake));
			const bool ok = down ? level >= 1 && level <= 3 && param != 0 :
			    level == 0 && param == 0 && (piano_idle_mask & (1u << i)) == 0;
			checks++;
			if (!ok) {
				failures++;
				printf("FAIL cpu%d max %d until %d, %s, %s%s%s%s%s: level %d param %#x\n", i, max, u, may ? "first ones back" : "not yet",
				    awake ? "awake" : "asleep", turn ? ", cpu3's turn" : "", barred ? ", barred" : "",
				    hold ? ", 44 us held" : "", missed ? ", cpu6 had none" : "", level, param);
			}
		}
	}
	printf("0228: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
