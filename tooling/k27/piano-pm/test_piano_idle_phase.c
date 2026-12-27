// SPDX-License-Identifier: GPL-2.0-or-later
#include <stdio.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#ifdef STAGED
/* Observe the actual publication, including its order, without racing a reader. */
static void observe_store(const void *, unsigned, int);
#define __atomic_store_n(ptr, value, order) \
	(observe_store(ptr, value, order), __atomic_store_n(ptr, value, order))
#endif
#include "piano_idle_phase.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void expect(struct piano_idle_stamp *stamp, const char *text)
{
	char line[256];
	piano_idle_format_phase(line, sizeof(line), 7, stamp);
	CHECK(strlen(line) < 200);
	CHECK(!strncmp(line, "piano-boot-guard: dump: cpu 7 HUNG: ", strlen("piano-boot-guard: dump: cpu 7 HUNG: ")));
	CHECK(!strcmp(line + strlen("piano-boot-guard: dump: cpu 7 HUNG: "), text));
}

#ifdef STAGED
/* Drive the staged heartbeat functions and piano_idle_do. Check what a stopped
 * peer would see at the call, before board restore and inside WFI. */
#include "piano_guard_dump.h"
#define MAX_CPUS 8
#define PIANO_IDLE_LEVELS 4
#define PIANO_PM_POWER_DOWN (1u << 30)
#define PSCI_E_DENIED (-3)
#define PSCI_E_INVALID (-2)
#define ARM64_BOARD_CONFIG_BCM2837 1
typedef struct { unsigned cpu_number; } cpu_data_t;
struct piano_pm_state { unsigned param; };
static bool piano_hb_on = true, piano_cpuidle_pd;
static struct piano_hb piano_hb[MAX_CPUS];
static struct piano_idle_stamp piano_phase[MAX_CPUS];
static uint64_t piano_quick_ticks, clock_ticks, ctl;
static int64_t answer[2];
static unsigned calls, wfis, restores;
static unsigned entries;
static bool expect_sleep, no_reply;
static jmp_buf stopped;
static void observe_store(const void *ptr, unsigned value, int order)
{
	const struct piano_idle_stamp *s = &piano_phase[7];
	if (ptr != &s->phase) return;
	/* During invalidation both records must still name the old entry. */
	if (value == PI_UPDATING) {
		CHECK(s->seq == entries && piano_hb[7].idle_entries == entries);
	}
	if (value != PI_ENTRY) return;
	CHECK(order == __ATOMIC_RELEASE);
	CHECK(s->seq == piano_hb[7].idle_entries);
	CHECK(s->sleep == expect_sleep);
	CHECK(s->phase == PI_UPDATING);
	++entries;
}
static uint64_t piano_counter(void) { return ++clock_ticks; }
#define mach_absolute_time piano_counter
#define ml_get_speculative_timebase piano_counter
#define __builtin_arm_rsr64(x) ctl
#define __builtin_arm_dsb(x) ((void)0)
#define os_atomic_andnot(a,b,c) ((void)0)
#define piano_pm_call(fn, param, pa, cpu) suspend_call(param, cpu)
#define __builtin_arm_wfi() wfi()

static int64_t suspend_call(unsigned param, unsigned cpu)
{
	CHECK(calls < 2 && cpu == 7);
	CHECK(piano_phase[cpu].phase == PI_CALL && piano_hb[cpu].in_idle);
	CHECK(piano_hb[cpu].idle_param == param);
	if (calls) CHECK(param == 4 && piano_hb[cpu].idle_level == 1);
	if (no_reply) longjmp(stopped, 1);
	return answer[calls++];
}
static void piano_specres_restore(void)
{
	CHECK(piano_phase[7].phase == PI_RETURN && piano_phase[7].rc == answer[calls - 1]);
	++restores;
}
static void wfi(void)
{
	CHECK(piano_phase[7].phase == (calls ? PI_ERROR_WFI : PI_WFI));
	if (calls) CHECK(piano_phase[7].rc == answer[calls - 1]);
	++wfis;
}
#include "staged.inc"
/* Stop between the fresh park/poll entry and PI_CALL. A domain retry
 * belongs to the same iteration and retains its verdict. */
static void sleep_reentry(void)
{
	cpu_data_t cpu = {6};
	struct piano_idle_stamp *s = &piano_phase[6];
	piano_idle_publish(s, PI_RETURN, 0);
	CHECK(piano_hb_idle_state(&cpu, 2, 84, false, true, false) == s);
	CHECK(s->phase == PI_ENTRY && piano_hb[6].in_idle);
	expect(s, "sleep seq=1 phase=entry timer-armed=? cntv=?");
	piano_idle_publish(s, PI_RETURN, PSCI_E_DENIED);
	piano_hb_idle_state(&cpu, 1, 4, false, true, false);
	CHECK(s->phase == PI_RETURN && s->seq == 1);
	piano_idle_publish(s, PI_ERROR_WFI, PSCI_E_DENIED);
	piano_hb_idle_exit(&cpu);
	piano_hb_idle_state(&cpu, 1, 4, false, true, true);
	expect(s, "sleep seq=2 phase=entry timer-armed=? cntv=?");
	piano_hb_idle_exit(&cpu);
}

static void staged(void)
{
	cpu_data_t cpu = {7};
	struct piano_pm_state table[4] = {{0}, {4}};
	struct piano_idle_cpu pc = { .table = table };
	struct piano_idle_stamp *s = &piano_phase[7];
	ctl = 1;
	piano_hb_idle_enter(&cpu);
	CHECK(entries == 1);
	CHECK(piano_idle_do(&cpu, &pc, 1, 4, 0, true, true) == 1);
	expect(s, "idle seq=1 phase=returned rc=0 timer-armed=yes cntv=enabled");
	piano_hb_idle_exit(&cpu);
	CHECK(!piano_hb[7].in_idle);
	calls = 0;
	ctl = 3;
	answer[0] = -3;
	answer[1] = -2;
	expect_sleep = true;
	CHECK(piano_idle_do(&cpu, &pc, 2, 84, 0, false, false) == 0);
	CHECK(entries == 2);
	CHECK(calls == 2 && wfis == 1 && !piano_hb[7].in_idle);
	expect(s, "sleep seq=2 phase=error-WFI rc=-2 timer-armed=no cntv=masked");
	calls = 0;
	ctl = 1;
	answer[0] = 0;
	CHECK(piano_idle_do(&cpu, &pc, 1, 4, 0, false, true) == 1);
	CHECK(entries == 3);
	expect(s, "sleep seq=3 phase=returned rc=0 timer-armed=yes cntv=enabled");
	CHECK(restores == 3 && !piano_hb[7].in_idle);
	calls = 0;
	expect_sleep = false;
	piano_hb_idle_enter(&cpu);
	CHECK(entries == 4);
	expect(s, "idle seq=4 phase=entry timer-armed=? cntv=?");
	CHECK(piano_idle_do(&cpu, &pc, 0, 0, 0, true, false) == 0);
	expect(s, "idle seq=4 phase=WFI timer-armed=no cntv=enabled");
	CHECK(wfis == 2 && !calls);
	piano_hb_idle_exit(&cpu);
	/* Stop inside the host firmware stub. No return, fallback or exit may be inferred. */
	no_reply = true;
	piano_hb_idle_enter(&cpu);
	if (setjmp(stopped) == 0) {
		(void)piano_idle_do(&cpu, &pc, 1, 4, 0, true, true);
		CHECK(false);
	}
	CHECK(piano_hb[7].in_idle && restores == 3 && wfis == 2);
	expect(s, "idle seq=5 phase=before-CPU_SUSPEND timer-armed=yes cntv=enabled");
	piano_hb_on = false;
	piano_hb_idle_enter(&cpu);
	CHECK(!piano_hb_idle_state(&cpu, 1, 4, false, false, true) && s->seq == 5);
}
#endif

int main(void)
{
	struct piano_idle_stamp s = {0};
	expect(&s, "idle seq=0 phase=never timer-armed=? cntv=?");
	s.seq = UINT32_MAX;
	s.armed = true;
	s.ctl = 5;
	piano_idle_publish(&s, PI_CALL, 0);
	expect(&s, "idle seq=4294967295 phase=before-CPU_SUSPEND timer-armed=yes cntv=enabled");
	piano_idle_publish(&s, PI_RETURN, INT64_MIN);
	expect(&s, "idle seq=4294967295 phase=returned rc=-9223372036854775808 timer-armed=yes cntv=enabled");
	piano_idle_publish(&s, PI_ERROR_WFI, 0);
	expect(&s, "idle seq=4294967295 phase=error-WFI rc=-9223372036854775808 timer-armed=yes cntv=enabled");
	s.seq++;
	s.sleep = true;
	s.ctl = 3;
	s.armed = false;
	piano_idle_publish(&s, PI_CALL, 0);
	expect(&s, "sleep seq=0 phase=before-CPU_SUSPEND timer-armed=no cntv=masked");
	s.ctl = 0;
	piano_idle_publish(&s, PI_WFI, 0);
	expect(&s, "sleep seq=0 phase=WFI timer-armed=no cntv=off");
	piano_idle_publish(NULL, PI_RETURN, 0);
#ifdef STAGED
	sleep_reentry();
	staged();
#endif
	printf("0185: %u checks passed\n", checks);
	return 0;
}
