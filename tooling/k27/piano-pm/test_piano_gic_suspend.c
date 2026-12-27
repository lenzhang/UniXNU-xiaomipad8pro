// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runs the kernel's GIC steps around a CPU_SUSPEND against a small model of the CPU interface and the redistributor.
// See test-piano-gic-suspend.py.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_CPUS 8
#define ISB_SY 15
#define ml_get_max_cpu_number() (MAX_CPUS - 1)
#define printf_kernel(...) (void)snprintf(line, sizeof(line), __VA_ARGS__)

struct piano_idle_cpu { volatile uint32_t *gicr; uint64_t gicr_late; };

static char line[160], order[256];
static uint32_t regs[MAX_CPUS + 1][1024];
static uint64_t now, igrpen1 = 1;
static void note(const char *what) { strlcat(order, what, sizeof(order)); strlcat(order, " ", sizeof(order)); }
static uint64_t piano_counter(void) { return now += 1000; }
static uint64_t model_rsr(const char *r) { (void)r; return 19200000; }
static void model_wsr(const char *r, uint64_t v) { (void)r; igrpen1 = v; note(v ? "group-on" : "group-off"); }
#define __builtin_arm_rsr64 model_rsr
#define __builtin_arm_wsr64 model_wsr
#define __builtin_arm_isb(x) ((void)0)
static void *
ml_io_map(uint64_t pa, uint64_t size)
{
	(void)size;
	return pa == 0x16000000ULL ? regs[MAX_CPUS] : regs[(pa - 0x16080000ULL) / 0x40000ULL];
}
uint32_t model_waker(volatile uint32_t *waker, bool write, uint32_t v);
#define printf printf_kernel
#include "staged.inc"
#undef printf

/* The redistributor: ChildrenAsleep follows ProcessorSleep after LAG reads; a frozen one never follows. */
static int lag, left;
static bool stuck, ignores;
uint32_t
model_waker(volatile uint32_t *waker, bool write, uint32_t v)
{
	if (write) {
		if (!ignores) {
			*waker = (*waker & GICR_WAKER_CHILDREN_ASLEEP) | (v & GICR_WAKER_PROCESSOR_SLEEP);
			left = lag;
			note(v & GICR_WAKER_PROCESSOR_SLEEP ? "redist-sleep" : "redist-wake");
		}
		return 0;
	}
	const bool want = (*waker & GICR_WAKER_PROCESSOR_SLEEP) != 0, have = (*waker & GICR_WAKER_CHILDREN_ASLEEP) != 0;
	if (want != have && !stuck && left-- <= 0) {
		*waker ^= GICR_WAKER_CHILDREN_ASLEEP;
		note(want ? "asleep" : "awake");
	}
	return *waker;
}

static int failures;
static void
expect(const char *name, bool ok)
{
	if (!ok) {
		failures++;
		printf("FAIL %s: %s\n", name, order);
	}
}

static void
run(uint32_t ctlr, struct piano_idle_cpu *pc)
{
	memset(regs, 0, sizeof(regs));
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		regs[i][GICR_TYPER_AFFINITY] = i << 8;
	}
	regs[MAX_CPUS][0] = ctlr;
	piano_gicd = NULL;
	piano_gicr_map();
	*pc = (struct piano_idle_cpu){.gicr = piano_gicr_of(5u << 8)};
	order[0] = 0;
	piano_gic_suspend(pc);
	note("SMC");
	piano_gic_resume(pc);
}

int
main(void)
{
	struct piano_idle_cpu pc;
	lag = 3;
	run(0x52, &pc);
	expect("DS set: Linux's order", strcmp(order, "group-off redist-sleep asleep SMC redist-wake awake group-on ") == 0);
	expect("cpu5's own frame", pc.gicr == regs[5] && pc.gicr_late == 0);
	expect("no frame for an unknown affinity", piano_gicr_of(0x900) == NULL);
	run(0x12, &pc);
	expect("DS clear: the group stays on, the redistributor untouched", strcmp(order, "SMC group-on ") == 0);
	stuck = true;
	run(0x52, &pc);
	expect("a redistributor that never follows: counted, not waited for without end", pc.gicr_late == 1 && igrpen1 == 1);
	stuck = false;
	ignores = true;
	run(0x52, &pc);
	expect("GICR_WAKER without power management", pc.gicr_late == 0 && igrpen1 == 1);
	printf("0209: 6 checks, %d failures\n", failures);
	return failures != 0;
}
