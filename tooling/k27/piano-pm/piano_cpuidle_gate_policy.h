/*
 * piano (k27 0140): the gate that keeps piano-cpuidle's PSCI states out of the secondary CPUs' bring-up, as plain inline C so that
 * it is host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for byte, and test_piano_cpuidle_gate_policy.c). No kernel
 * headers.
 *
 * piano_cpuidle_init runs at EARLY_BOOT, before the secondary CPUs are started with PSCI CPU_ON. A secondary that took a
 * CPU_SUSPEND while its siblings were still in CPU_ON was, on the tablet, never resumed (REA-stuck-cpu: "CPU N took no interrupt
 * across 2 ticks", always at the guard's first possible tick). Linux's cpuidle-psci registers after smp_init, so only WFI runs
 * during bring-up there. So the level in force stays 0 (WFI) until a one-shot thread call, armed at EARLY_BOOT, has seen every CPU
 * of the topology up on PIANO_IDLE_GATE_CHECKS checks in a row (one check each PIANO_IDLE_GATE_PERIOD_MS), or has run out of time at
 * PIANO_IDLE_GATE_LIMIT_MS after it was armed: then the level goes to the boot argument's. Time is in the caller's unit (ms).
 */
#ifndef PIANO_CPUIDLE_GATE_POLICY_H
#define PIANO_CPUIDLE_GATE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PIANO_IDLE_GATE_CHECKS       2u       /* consecutive checks with every CPU up */
#define PIANO_IDLE_GATE_PERIOD_MS    1000u    /* between two checks (the first one too, from the arming) */
#define PIANO_IDLE_GATE_LIMIT_MS     30000u   /* from the arming: raise whatever the CPUs */

/* piano_idle_gate_check's answers */
#define PIANO_GATE_WAIT      0   /* level stays 0, check again after PERIOD_MS */
#define PIANO_GATE_RAISE_UP  1   /* every CPU up on CHECKS checks in a row: raise to the boot argument's level */
#define PIANO_GATE_RAISE_LIMIT 2 /* LIMIT_MS passed with a CPU still not up: raise the same */
#define PIANO_GATE_DONE      3   /* the gate has decided already: nothing to do (a second call changes nothing) */

struct piano_idle_gate {
	uint64_t armed_ms;     /* the caller's clock at the arming */
	uint32_t up_checks;    /* consecutive checks that found every CPU up */
	uint32_t checks;       /* checks made */
	bool     decided;
};

static inline void
piano_idle_gate_arm(struct piano_idle_gate *g, uint64_t now_ms)
{
	g->armed_ms = now_ms;
	g->up_checks = 0;
	g->checks = 0;
	g->decided = false;
}

/* One CPU of the topology counts as up when its cpu_data exists, its processor has left START (state >= the idle state), InitState
 * and StartedState are both set (flags & need == need) and SIGPdisabled is clear: it has taken its first IPI and can be poked. */
static inline bool
piano_idle_gate_cpu_up(bool present, int state, int state_idle, uint32_t flags, uint32_t need, uint32_t signal, uint32_t sigp_disabled)
{
	return present && state >= state_idle && (flags & need) == need && (signal & sigp_disabled) == 0;
}

/* One check at the caller's clock now_ms, every_cpu_up the result of piano_idle_gate_cpu_up over the topology. */
static inline int
piano_idle_gate_check(struct piano_idle_gate *g, uint64_t now_ms, bool every_cpu_up)
{
	if (g->decided) {
		return PIANO_GATE_DONE;
	}
	g->checks++;
	g->up_checks = every_cpu_up ? g->up_checks + 1 : 0;
	if (g->up_checks >= PIANO_IDLE_GATE_CHECKS) {
		g->decided = true;
		return PIANO_GATE_RAISE_UP;
	}
	if (now_ms - g->armed_ms >= PIANO_IDLE_GATE_LIMIT_MS) {
		g->decided = true;
		return PIANO_GATE_RAISE_LIMIT;
	}
	return PIANO_GATE_WAIT;
}

/* The level in force from piano_cpuidle_init until the gate decides: WFI, whatever the boot argument asked for (the argument's level
 * is piano_cpuidle_max, the ceiling machdep.piano_cpuidle_level and the gate's raise use). */
static inline int
piano_idle_gate_initial_level(int max)
{
	(void)max;
	return 0;
}

/* The level the sysctl and the gate leave in force: a level set through machdep.piano_cpuidle_level before the gate decided stays
 * (the gate only ends); else the gate's answer raises 0 to the boot argument's level (max); WAIT and DONE change nothing. */
static inline int
piano_idle_gate_level(int cur, int max, int answer, bool set_by_sysctl)
{
	if (set_by_sysctl) {
		return cur;
	}
	return (answer == PIANO_GATE_RAISE_UP || answer == PIANO_GATE_RAISE_LIMIT) ? max : cur;
}

#endif /* PIANO_CPUIDLE_GATE_POLICY_H */
