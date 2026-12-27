// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0140's piano_cpuidle_gate_policy.h: piano-cpuidle's PSCI states only after the secondary CPUs are up. The level
// in force starts at 0 (WFI) whatever the boot argument says; the gate raises it to the argument's level after two checks 1 s apart
// that found every CPU up, a CPU that is never up holds it at 0 even past the 30 s warning; a level set
// through the sysctl before the gate decides is never overwritten. The old behaviour (the argument's level in force from
// piano_cpuidle_init, no gate) fails the initial-level and the "stays 0 before" checks.
// tooling/k27/test-piano-pm.sh builds and runs it and checks that the 0140 patch carries this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_cpuidle_gate_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* A model of the kernel side: the level in force, the sysctl's flag, the CPUs' up times (ms; UINT64_MAX never), and the one-shot
 * thread call that checks every PERIOD_MS from the arming until the gate decides. Returns the time of the raise, or UINT64_MAX. */
struct model {
	int cur, max, wanted;
	bool by_sysctl;
	uint64_t up_at[8];
	int ncpu;
	struct piano_idle_gate g;
	uint64_t raised_at;
	int raised_answer;
	int level_before_raise_min, level_before_raise_max;   /* the level seen at every check before the raise */
};

static bool
every_up(const struct model *m, uint64_t now)
{
	for (int i = 0; i < m->ncpu; i++) {
		if (!piano_idle_gate_cpu_up(true, now >= m->up_at[i] ? 6 : 2, 4, 0x3000, 0x3000, now >= m->up_at[i] ? 0 : 1, 1)) {
			return false;
		}
	}
	return true;
}

static struct model
boot(int max, int ncpu, uint64_t t0)
{
	struct model m;
	memset(&m, 0, sizeof(m));
	m.max = max;
	m.ncpu = ncpu;
	m.cur = piano_idle_gate_initial_level(max);   /* piano_cpuidle_init */
	piano_idle_gate_arm(&m.g, t0);
	m.raised_at = UINT64_MAX;
	m.level_before_raise_min = m.level_before_raise_max = m.cur;
	return m;
}

/* Run the thread call from the arming to end_ms; sysctl_at: a write of that level at that time (0 = none). */
static void
run(struct model *m, uint64_t t0, uint64_t end_ms, uint64_t sysctl_at, int sysctl_level)
{
	bool wrote = false;
	for (uint64_t t = t0 + PIANO_IDLE_GATE_PERIOD_MS; t <= end_ms; t += PIANO_IDLE_GATE_PERIOD_MS) {
		if (sysctl_at && !wrote && t > sysctl_at) {
			m->by_sysctl = true;
			m->wanted = sysctl_level;
			wrote = true;
		}
		const int before = m->cur;
		const int answer = piano_idle_gate_check(&m->g, t, every_up(m, t));
		if (m->raised_at == UINT64_MAX) {
			if (before < m->level_before_raise_min) {
				m->level_before_raise_min = before;
			}
			if (before > m->level_before_raise_max) {
				m->level_before_raise_max = before;
			}
		}
		if (answer == PIANO_GATE_RAISE_UP) {
			m->raised_at = t - m->g.armed_ms;
			m->raised_answer = answer;
			m->cur = piano_idle_gate_level(m->wanted, m->max, answer, m->by_sysctl);
		}
	}
}

static void
test_initial_level(void)
{
	for (int max = 1; max <= 3; max++) {
		CHECK(piano_idle_gate_initial_level(max) == 0, "initial level %d for max %d, want 0 (WFI until the gate)",
		    piano_idle_gate_initial_level(max), max);
		struct model m = boot(max, 8, 0);
		CHECK(m.cur == 0, "level %d right after init (max %d)", m.cur, max);
	}
}

/* All CPUs already up at the first check: raise at the second check, 2 s after the arming; level 0 until then. */
static void
test_all_up_two_checks(void)
{
	for (int max = 1; max <= 3; max++) {
		struct model m = boot(max, 8, 5000);
		for (int i = 0; i < 8; i++) {
			m.up_at[i] = 0;
		}
		run(&m, 5000, 5000 + 40000, 0, 0);
		CHECK(m.raised_at == 2 * PIANO_IDLE_GATE_PERIOD_MS, "all up: raised at %llu ms, want 2000", (unsigned long long)m.raised_at);
		CHECK(m.raised_answer == PIANO_GATE_RAISE_UP, "all up: answer %d", m.raised_answer);
		CHECK(m.cur == max, "all up: level %d after the raise, want %d", m.cur, max);
		CHECK(m.level_before_raise_min == 0 && m.level_before_raise_max == 0, "all up: level %d..%d before the raise, want 0",
		    m.level_before_raise_min, m.level_before_raise_max);
		CHECK(m.g.checks == 2, "all up: %u checks made, want 2 (the gate ends)", m.g.checks);
	}
}

/* The first check finds a CPU still starting: the count restarts; raise two good checks later, not before. */
static void
test_late_cpu(void)
{
	struct model m = boot(1, 8, 0);
	for (int i = 0; i < 8; i++) {
		m.up_at[i] = 0;
	}
	m.up_at[5] = 1500;   /* up from the 2 s check on: checks at 1 s (bad), 2 s, 3 s -> raise at 3 s */
	run(&m, 0, 40000, 0, 0);
	CHECK(m.raised_at == 3000, "late CPU: raised at %llu ms, want 3000", (unsigned long long)m.raised_at);
	CHECK(m.level_before_raise_max == 0, "late CPU: level %d before the raise", m.level_before_raise_max);
	/* a CPU that is up, goes down at the next check (a flapping one) and is up again: the count restarts each time */
	struct piano_idle_gate g;
	piano_idle_gate_arm(&g, 0);
	CHECK(piano_idle_gate_check(&g, 1000, true) == PIANO_GATE_WAIT, "one good check raised");
	CHECK(piano_idle_gate_check(&g, 2000, false) == PIANO_GATE_WAIT, "a bad check did not restart the count");
	CHECK(piano_idle_gate_check(&g, 3000, true) == PIANO_GATE_WAIT, "good after bad raised at once");
	CHECK(piano_idle_gate_check(&g, 4000, true) == PIANO_GATE_RAISE_UP, "two good in a row did not raise");
	CHECK(piano_idle_gate_check(&g, 5000, true) == PIANO_GATE_DONE, "a decided gate answered again");
}

/* One CPU never up: one warning, keep checking without promoting. */
static void
test_never_up(void)
{
	for (uint64_t t0 = 0; t0 <= 7000; t0 += 7000) {
		struct model m = boot(2, 8, t0);
		for (int i = 0; i < 8; i++) {
			m.up_at[i] = 0;
		}
		m.up_at[6] = UINT64_MAX;
		run(&m, t0, t0 + 29000, 0, 0);
		CHECK(m.raised_at == UINT64_MAX && m.cur == 0, "never up: raised at 29 s (level %d)", m.cur);
		run(&m, t0 + 29000, t0 + 60000, 0, 0);
		CHECK(m.raised_at == UINT64_MAX && m.cur == 0 && m.g.warned && !m.g.decided, "raised despite missing CPU");
		CHECK(m.g.checks == 60, "stopped polling at timeout");
	}
	/* the limit is from the arming, whatever the check times */
	struct piano_idle_gate g;
	piano_idle_gate_arm(&g, 100);
	CHECK(piano_idle_gate_check(&g, 100 + 29999, false) == PIANO_GATE_WAIT, "limit 1 ms early");
	CHECK(piano_idle_gate_check(&g, 100 + 30000, false) == PIANO_GATE_WARN, "limit not at 30000 ms");
	CHECK(piano_idle_gate_check(&g, 31100, false) == PIANO_GATE_WAIT, "duplicate warning");
	CHECK(piano_idle_gate_check(&g, 32100, true) == PIANO_GATE_WAIT, "early promotion");
	CHECK(piano_idle_gate_check(&g, 33100, true) == PIANO_GATE_RAISE_UP, "lost late CPU");
	piano_idle_gate_arm(&g, 0);
	CHECK(piano_idle_gate_check(&g, 30000, true) == PIANO_GATE_WARN, "missing deadline warning");
	CHECK(piano_idle_gate_check(&g, 31000, true) == PIANO_GATE_RAISE_UP, "lost good sample at timeout");
	CHECK(piano_idle_gate_level(0, 1, PIANO_GATE_WARN, false) == 0, "warning raised level");
}

/* machdep.piano_cpuidle_level written before the gate decides stays; the gate ends without touching it. */
static void
test_sysctl_override(void)
{
	for (int set = 0; set <= 2; set++) {
		struct model m = boot(3, 8, 0);
		for (int i = 0; i < 8; i++) {
			m.up_at[i] = 0;
		}
		run(&m, 0, 40000, 500, set);   /* written before the first check */
		CHECK(m.level_before_raise_max == 0 && m.cur == set, "sysctl %d before the gate: level %d after it", set, m.cur);
	}
	/* written after the gate raised: plain sysctl, the gate is over and has no say */
	struct model m = boot(3, 8, 0);
	for (int i = 0; i < 8; i++) {
		m.up_at[i] = 0;
	}
	run(&m, 0, 5000, 0, 0);
	CHECK(m.cur == 3, "level %d after the gate", m.cur);
	m.cur = 1;
	m.by_sysctl = true;
	run(&m, 5000, 60000, 0, 0);
	CHECK(m.cur == 1, "sysctl after the gate: level %d", m.cur);
	CHECK(piano_idle_gate_level(0, 3, PIANO_GATE_WAIT, false) == 0, "WAIT raised the level");
	CHECK(piano_idle_gate_level(2, 3, PIANO_GATE_DONE, false) == 2, "DONE changed the level");
}

/* piano_idle_gate_cpu_up: each of the four conditions alone keeps a CPU down. */
static void
test_cpu_up(void)
{
	CHECK(piano_idle_gate_cpu_up(true, 4, 4, 0x3000, 0x3000, 0, 1), "a started CPU is not up");
	CHECK(piano_idle_gate_cpu_up(true, 6, 4, 0x3000, 0x3000, 0x2, 1), "other signal bits matter");
	CHECK(!piano_idle_gate_cpu_up(false, 6, 4, 0x3000, 0x3000, 0, 1), "no cpu_data: up");
	CHECK(!piano_idle_gate_cpu_up(true, 2, 4, 0x3000, 0x3000, 0, 1), "state below idle: up");
	CHECK(!piano_idle_gate_cpu_up(true, 6, 4, 0x2000, 0x3000, 0, 1), "Started missing: up");
	CHECK(!piano_idle_gate_cpu_up(true, 6, 4, 0x1000, 0x3000, 0, 1), "Init missing: up");
	CHECK(!piano_idle_gate_cpu_up(true, 6, 4, 0x3000, 0x3000, 1, 1), "SIGPdisabled set: up");
}

int
main(void)
{
	test_initial_level();
	test_all_up_two_checks();
	test_late_cpu();
	test_never_up();
	test_sysctl_override();
	test_cpu_up();
	printf("test_piano_cpuidle_gate_policy: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
