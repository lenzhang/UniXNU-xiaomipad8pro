// SPDX-License-Identifier: APSL-2.0
// Origin: yzddmr6/onepluspad-2pro-macos tests/kernel/test_cpuidle_level.c
// Exercise the verdict through the applied caller, including wake bookkeeping.
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <piano_pm_policy.h>
#include <piano_s2idle_policy.h>
#include <piano_prime_idle.h>
#include <piano_idle_phase.h>
#include <piano_cpuidle_wake_policy.h>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "%d: %s\n", __LINE__, #x); } } while (0)
#define MAX_CPUS 8
#define PIANO_IDLE_LEVELS PIANO_PM_LEVELS
#define PROCESSOR_IDLE 4
#define SIGPdisabled 4
#define PIANO_CONDUIT_SMC 2
#define ml_psci_conduit PIANO_CONDUIT_SMC
#define PSCI_SET_SUSPEND_MODE 1
#define PSCI_CPU_SUSPEND64 2
#define PSCI_E_DENIED (-3)
#define NSEC_PER_USEC 1000
#define NSEC_PER_MSEC 1000000
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_or_orig(p, v, order) __atomic_fetch_or(p, v, __ATOMIC_ACQ_REL)
#define os_atomic_andnot(p, v, order) (*(p) &= ~(v))
#define os_atomic_thread_fence(order) ((void)0)
#define simple_lock(p, g) do { CHECK(!locked); locked = true; } while (0)
#define simple_unlock(p) do { CHECK(locked); locked = false; } while (0)
#define __improbable(x) (x)
#define __builtin_arm_rsr64(x) (strcmp(#x, "\"CNTFRQ_EL0\"") == 0 ? 19200000 : 0)
#define __builtin_arm_dmb(x) ((void)0)
#define __builtin_arm_dsb(x) ((void)0)
#define __builtin_arm_wfi() (++wfis)
#define nanoseconds_to_absolutetime(ns,p) (*(p) = (ns) / 1000)
#define ml_static_vtop(addr) 0
#define piano_pm_probe() ((void)0)
#define piano_llcc_live_init() ((void)0)
#define piano_llcc_island_ok() true
#define mach_absolute_time piano_counter
#define ml_get_topology_info() (&topology)
#define current_processor() (&processors[local])
#define thread_call_allocate_with_options(fn,a,b,c) (fn)
#define clock_interval_to_deadline(ms,scale,p) (*(p) = (ms))
#define thread_call_enter_delayed(call,d) ((void)(call), (void)(d))
#define PE_parse_boot_argn(name,p,len) parse(name,p)
typedef void (*thread_call_t)(void *, void *);
typedef struct { int cpu_id, cluster_id; unsigned phys_id; } core_t;
typedef struct { unsigned num_cpus; core_t cpus[MAX_CPUS]; } ml_topology_info_t;
typedef struct {
	int cpu_number, cpu_cluster_type, cpu_cluster_id;
	unsigned cpu_phys_id, cpu_flags, cpu_signal;
	uint64_t rtcPop, cpu_idle_pop;
} cpu_data_t;
static struct processor { int state; } processors[MAX_CPUS];
static cpu_data_t data[MAX_CPUS];
static ml_topology_info_t topology;
static unsigned local, arm, wfis, calls, modes, boot_level, pd, param;
static int rc, mode_rc;
static bool retry_ok;
static uint64_t piano_quick_ticks, piano_resume_pa, piano_idle_until[MAX_CPUS];
static uint32_t piano_all_mask, piano_idle_mask, piano_latency_us = UINT32_MAX;
static int64_t piano_psci_suspend_features = 3, piano_psci_set_mode;
static int piano_cpuidle_max, piano_cpuidle_cur, piano_idle_wanted, piano_osi_result;
static bool piano_osi, piano_osi_wanted, piano_idle_ready, piano_cpuidle_by_sysctl, locked;
static bool piano_cpuidle_on, piano_cpuidle_pd, piano_llcc_island, piano_llcc_live, piano_llcc_override;
static unsigned piano_cpuidle_period;
static thread_call_t piano_cpuidle_call;
static uint64_t piano_counter(void) { return 100000; }
static void piano_cpuidle_tick(void *a, void *b) { (void)a; (void)b; }
static bool piano_llcc_island_cb(void *ctx) { (void)ctx; return piano_llcc_island; }
static void ml_set_decrementer(uint32_t us) { arm = us; }
static void parse(const char *key, unsigned *value)
{
	if (!strcmp(key, "piano-cpuidle")) *value = boot_level;
	if (!strcmp(key, "piano-cpuidle-pd")) *value = pd;
}
#include "types.inc"
#ifdef OLD_GATE
#define CLUSTER_TYPE_P 1
#define PSCI_E_INVALID (-2)
#define InitState 1
#define StartedState 2
#define PROCESSOR_NULL NULL
#define cpu_datap(id) (&data[id])
#define cpu_to_processor(id) (&processors[id])
typedef void *thread_call_param_t;
typedef struct processor *processor_t;
static struct piano_idle_gate piano_idle_gate;
static thread_call_t piano_idle_gate_call;
static int piano_cpuidle_arg;
static uint64_t piano_idle_gate_now_ms(void) { return 1000; }
#endif
static struct piano_idle_stamp phase;
#define piano_hb_idle_state(c,l,p,d,s,a) ((void)(a), &phase)
#define piano_hb_idle_exit(c) ((void)0)
static int piano_pm_call(int fn, unsigned state, uint64_t pa, unsigned cpu)
{
	if (fn == PSCI_SET_SUSPEND_MODE) {
		CHECK(!locked && !piano_idle_ready && !piano_cpuidle_cur && state == 1);
		++modes;
		return mode_rc;
	}
	CHECK(fn == PSCI_CPU_SUSPEND64 && !pa && cpu == local && phase.phase == PI_CALL);
	param = state;
	++calls;
	return retry_ok && state == 4 ? 0 : rc;
}
#define ml_get_max_cpu_number() (MAX_CPUS - 1)
#define piano_rpmh_line(buf,len) 0
#define piano_llcc_line(buf,len) 0
static uint64_t piano_psci_version = 0x10001;
#include "entry.inc"

static void enter(unsigned cpu, unsigned us, unsigned want)
{
	local = cpu;
	param = arm = 0;
	data[cpu].rtcPop = piano_counter() + us;
	piano_cpuidle_enter(&data[cpu]);
	CHECK(param == want);
	CHECK(!piano_idle_mask && !piano_idle[cpu].pd_pending);
	if (want) CHECK(arm == us);
}
int main(int argc, char **argv)
{
	for (int i = 1; i < argc; ++i) {
		if (sscanf(argv[i], "piano-cpuidle=%u", &boot_level)) continue;
		(void)sscanf(argv[i], "piano-cpuidle-pd=%u", &pd);
	}
	CHECK(boot_level == 1 && !pd);
	topology.num_cpus = MAX_CPUS;
	for (int i = 0; i < MAX_CPUS; ++i) {
		unsigned phys = i < 6 ? i << 8 : 0x10000 + ((i - 6) << 8);
		topology.cpus[i] = (core_t){i, i >= 6, phys};
		data[i] = (cpu_data_t){i, 1, i >= 6, phys, 3, 0, 0, 0};
		processors[i].state = PROCESSOR_IDLE;
	}
	processors[7].state = 0; // launch before the last secondary reaches its idle loop
	piano_cpuidle_init();
	piano_pm_domains_setup(3);
	const bool pending = !strcmp(argv[argc - 1], "pending");
	if (pending) {
		CHECK(!piano_cpuidle_set_level(0));
		mode_rc = PSCI_E_DENIED;
	}
	enter(0, 1000, 0);
	CHECK(!modes && !calls && !piano_cpuidle_level());
#ifdef OLD_GATE
	piano_idle_launchd();
#else
	piano_cpuidle_start();
#endif
	if (pending) {
		CHECK(modes == 1 && !piano_osi && piano_idle_ready && !piano_cpuidle_level());
		enter(7, 1000, 0);
		CHECK(!piano_cpuidle_set_level(1));
		enter(0, 1000, 4);
		printf("pending level, OSI refused: %u checks, %u failures\n", checks, failures);
		return failures != 0;
	}
	CHECK(modes == 1 && piano_osi && piano_cpuidle_level() == 1);
	enter(0, 1000, 4);
	processors[7].state = PROCESSOR_IDLE;
#ifdef OLD_GATE
	piano_idle_gate_call(NULL, NULL);
	piano_idle_gate_call(NULL, NULL);
#endif
	for (unsigned i = 0; i < MAX_CPUS; ++i) {
		unsigned min = i < 6 ? 560 : 686;
		enter(i, min - 1, 0);
		enter(i, min, 4);
		printf("cpu%u min=%llu exit=%u param=%#x arm=%u\n", i,
		    (unsigned long long)piano_idle[i].residency_abs[1], piano_idle[i].table[1].exit_us, param, arm);
		CHECK(piano_idle[i].table[1].exit_us == (i < 6 ? 129u : 130u));
	}
	char status[4096];
	size_t bytes = piano_cpuidle_format(status, sizeof(status));
	CHECK(bytes < sizeof(status) && bytes == strlen(status));
	CHECK(strstr(status, "level 1 of 1 (prime cores 1, others 1), OS-initiated mode") == status);
	printf("%s", status);
	piano_latency_us = 129;
	enter(2, 1000, 4);
	enter(6, 1000, 0);
	piano_latency_us = UINT32_MAX;
	data[3].cpu_signal = 1;
	enter(3, 1000, 0);
	CHECK(piano_iw[3].gated[PIANO_IW_SIGNAL] == 1);
	CHECK(piano_cpuidle_set_level(0) == 0);
	enter(7, 1000, 0);
	CHECK(piano_cpuidle_set_level(1) == 0);
	// Isolate firmware returns from 0150's short-idle history.
	local = 7;
	struct piano_idle_cpu *pc = &piano_idle[local];
	for (int i = 0; i < 65; ++i)
		CHECK(piano_idle_do(&data[local], pc, 1, 4, piano_counter(), true, false) == 1);
	CHECK(!pc->disabled[1] && pc->last_error == 0);
	local = 6; // fresh CPU for refusal, independent of the quick-return verdict
	pc = &piano_idle[local];
	for (int err = -1; err >= -9; --err) {
		if (err == -2) continue;
		rc = err;
		unsigned before = wfis;
		CHECK(!piano_idle_do(&data[local], pc, 1, 4, piano_counter(), true, false));
		CHECK(wfis == before + 1 && phase.rc == err && !pc->disabled[1]);
	}
	rc = -3;
	unsigned before = calls;
	CHECK(!piano_idle_do(&data[local], pc, 2, 0x01000054, piano_counter(), false, false));
	CHECK(calls == before + 2 && pc->denied[2] == 1 && !pc->disabled[2] && param == 4);
	retry_ok = true;
	before = calls;
	CHECK(piano_idle_do(&data[local], pc, 2, 0x01000054, piano_counter(), false, false) == 1);
	CHECK(calls == before + 2 && pc->denied[2] == 2 && !pc->disabled[1] && !pc->disabled[2]);
	retry_ok = false;
	rc = -2;
	local = 5;
	CHECK(!piano_idle_do(&data[5], &piano_idle[5], 2, 0x01000054, piano_counter(), false, false));
	CHECK(piano_idle[5].disabled[2] && !piano_idle[5].disabled[1]);
	enter(6, 1000, 4);
	CHECK(pc->disabled[1] && !pc->disabled[2] && !piano_idle[5].disabled[1]);
	enter(6, 1000, 0);
	printf("idle entry: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
