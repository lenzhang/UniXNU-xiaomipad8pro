// SPDX-License-Identifier: GPL-2.0-or-later
/* test-piano-halt-cause.py supplies the actual recorder functions from 0184. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_halt_cause_policy.h"

static unsigned checks, cuts;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
typedef bool boolean_t;
static uint8_t r[PH_BYTES];
static bool halt_ready, held, busy, read_error, write_error;
static unsigned tries, writes, fail_back;
static char piano_last_halt[768], message[128];

static bool halt_bus_try(boolean_t *irq)
{
	++tries;
	CHECK(!held);
	*irq = false;
	held = !busy;
	return held;
}
static void halt_bus_give(boolean_t irq)
{
	CHECK(!irq && held);
	held = false;
}
#ifdef STAGED
#define PIANO_FW_SITE_OFFSET 0x70
#endif
static bool halt_read(unsigned offset, uint8_t *byte)
{
#ifdef STAGED
	if (offset == PIANO_FW_SITE_OFFSET) {
		*byte = 0;
		return true;
	}
#endif
	CHECK(held && offset >= 0xa4 && offset <= 0xbf);
	if (read_error) return false;
	*byte = r[offset - 0xa4];
	return true;
}
static bool halt_write(unsigned offset, unsigned value)
{
	CHECK(held && offset >= 0xa4 && offset <= 0xbf && value <= 255);
	if (write_error) return false;
	r[offset - 0xa4] = (uint8_t)value;
	return ++writes != fail_back;  /* write landed, verification failed */
}
#define printf(...) snprintf(message, sizeof(message), __VA_ARGS__)
#undef strlcpy
#define strlcpy(dst, src, len) snprintf(dst, len, "%s", src)
#include "recorder.inc"
#undef strlcpy

static void boot(const char *expected)
{
	char name[48];
	halt_ready = false;
	halt_previous = 0;
	tries = writes = 0;
	const char *cause = piano_halt_open(name, sizeof(name));
	CHECK(!held && tries == 1);
	CHECK(strcmp(cause, expected) == 0);
	/* Keep both diagnostics visible even when the console clips a long trail. */
#include "report.inc"
	CHECK(strstr(message, expected));
	CHECK((strstr(message, "(recorder unavailable)") != NULL) == !halt_ready);
	if (halt_ready) {
		CHECK(r[0] == PH_MAGIC && r[1] == 0x32 && r[25] == halt_previous);
		for (unsigned i = 2; i < PH_BYTES; ++i) CHECK(i == 25 || !r[i]);
	}
}

#ifdef STAGED
typedef int DTEntry;
enum { kSuccess = 0, kError = -1, ML_PSCI_CONDUIT_HVC = 1, ML_PSCI_CONDUIT_SMC = 2, PF_SELECTOR = 1 };
static int ml_psci_conduit = ML_PSCI_CONDUIT_SMC;
/* pad1's device tree on 2026-12-27: no optional node (no private Bluetooth address). The record may not depend on one. */
#define SecureDTLookupEntry(a,b,c) ((void)(c), kError)
#define SecureDTGetProperty(a,b,c,d) ((void)(a), (void)(c), (void)(d), kError)
#define piano_map_sdam() 0
#define piano_fw_ours(x) ((x) == PF_SELECTOR)
#include "init.inc"

static void successor(void)
{
	halt_previous = 0;
	halt_ready = false;
	tries = writes = 0;
	strcpy(piano_last_halt, "unavailable");
	piano_last_halt_init();
	CHECK(!held && tries == 1);
}

/* A VM (HVC) has no PMIC: nothing is touched. */
static void vm(void)
{
	ml_psci_conduit = ML_PSCI_CONDUIT_HVC;
	halt_ready = false;
	tries = writes = 0;
	strcpy(piano_last_halt, "unavailable");
	piano_last_halt_init();
	CHECK(!halt_ready && !tries && !writes && !strcmp(piano_last_halt, "unavailable"));
	ml_psci_conduit = ML_PSCI_CONDUIT_SMC;
}

static void health(void)
{
	vm();
	memset(r, 0, sizeof(r));
	r[0] = PH_MAGIC;
	r[1] = PH_VERSION;
	r[PH_CAUSE] = 0x43;
	memset(r + PH_FIRST_EVENT, PH_PASS2_END, PH_LAST_EVENT - PH_FIRST_EVENT + 1);
	const char *cause = "first-cause=guard-stuck-CPU3";
	write_error = true;
	successor();
	CHECK(!halt_ready && strstr(message, cause) && strstr(message, "(recorder unavailable)"));
	CHECK(strstr(piano_last_halt, cause));
	piano_halt_healthy();
	CHECK(r[PH_CAUSE] == 0x43 && !writes);
	write_error = false;
	successor();
	CHECK(halt_ready && strstr(message, cause) && strstr(piano_last_halt, cause));
	char frozen[sizeof(piano_last_halt)];
	strcpy(frozen, piano_last_halt);
	r[PH_CAUSE] = PHC_NO_EXEC;  /* a different verdict cannot be retired by this boot */
	piano_halt_healthy();
	CHECK(r[PH_CAUSE] == PHC_NO_EXEC);
	r[PH_CAUSE] = 0x43;
	piano_halt_healthy();
	CHECK(!r[PH_CAUSE] && !strcmp(frozen, piano_last_halt));
	successor();
	CHECK(strstr(piano_last_halt, "first-cause=none"));
}
#endif

#undef printf

/* Interrupt every write of conversion, promotion, invalidation, clearing and publication. */
static void interrupt_rearm(const char *expected)
{
	uint8_t saved[PH_BYTES];
	memcpy(saved, r, sizeof(r));
	boot(expected);
	unsigned n = writes;
	CHECK(n > 0);
	for (unsigned i = 1; i <= n; ++i) {
		memcpy(r, saved, sizeof(r));
		fail_back = i;
		boot(expected);
		CHECK(!halt_ready && writes == i);
		fail_back = 0;
		boot(expected);
		CHECK(halt_ready);
		++cuts;
	}
}

int main(void)
{
	const char *unknown = "unclean, no recorded resetter";
	interrupt_rearm("none");
	CHECK(piano_halt_capture(piano_guard_cause(3)));
	r[PH_SITE] = PR_GUARD_CPU;
	r[PH_SITE] = PR_NONE;    /* refused PSCI */
	r[PH_WDT] = 2;
	CHECK(piano_halt_debug_timeout(true, false, 7) && r[25] == 0x43);
	piano_halt_healthy();     /* no incoming cause to retire */
	CHECK(r[25] == 0x43);
	boot("guard-stuck-CPU3");
	r[PH_WDT] = 2;
	CHECK(piano_halt_capture(PHC_NO_EXEC));   /* first successor dies before health */
	r[PH_SITE] = PR_GUARD_EXEC;
	boot("guard-stuck-CPU3");
	CHECK(strstr(piano_last_halt, "resetter=guard-no-exec"));
	r[2] = PH_REBOOT;
	interrupt_rearm("guard-stuck-CPU3");
	r[PH_SITE] = PR_USB_FASTBOOT_PE;
	r[2] = PH_USB_FASTBOOT;
	write_error = true;
	boot("guard-stuck-CPU3");
	CHECK(!halt_ready && !writes && r[25] == 0x43);
	write_error = false;
	CHECK(strstr(piano_last_halt, "USB-fastboot-PE-reset"));
	boot("guard-stuck-CPU3");
	CHECK(strstr(piano_last_halt, "USB-fastboot-PE-reset"));
	piano_halt_healthy();
	CHECK(!r[25] && strstr(piano_last_halt, "USB-fastboot-PE-reset"));
	CHECK(piano_halt_capture(PHC_NO_EXEC));
	boot("guard-no-exec");
	piano_halt_healthy();

	for (int cpu = 0; cpu < 8; ++cpu) {
		char want[48];
		snprintf(want, sizeof(want), "guard-stuck-CPU%d", cpu);
		CHECK(piano_halt_capture(piano_guard_cause(cpu)) && r[25] == 0x40 + cpu);
		boot(want);
		piano_halt_healthy();
	}
	for (int shot = 0; shot <= 1; ++shot) {
		for (int cpu = -1; cpu <= 9; ++cpu) {
			char want[48], which[16] = "unknown";
			if (cpu >= 0 && cpu < 8) snprintf(which, sizeof(which), "CPU%d", cpu);
			bool resume = cpu == 9;
			const char *who = shot ? "stackshot" : "debugger";
			if (resume) snprintf(want, sizeof(want), "%s-resume-timeout", who);
			else snprintf(want, sizeof(want), "%s-stop-timeout-%s", who, which);
			CHECK(piano_halt_debug_timeout(shot, resume, resume ? -1 : cpu));
			CHECK(r[25] == (shot ? 0x60 : 0x50) + (cpu < 0 ? 8 : cpu));
			r[2] = PH_PANIC;
			r[PH_SITE] = PR_PANIC_PE_RESET;
			boot(want);
			piano_halt_healthy();
		}
	}

	for (unsigned site = 0; site <= 55; ++site) {
		r[PH_SITE] = site;
		bool emergency = (site >= 2 && site <= 4) || (site >= 9 && site <= 12) ||
		    (site >= 33 && site <= 38) || (site >= 49 && site <= 54);
		boot(emergency ? piano_site_name(site) : "none");
		piano_halt_healthy();
	}
	for (unsigned mask = 1; mask <= 8; ++mask) {
		r[PH_WDT] = mask;
		boot(mask < 8 ? unknown : "none");
		piano_halt_healthy();
	}
	r[2] = PH_PANIC;
	interrupt_rearm("panic");     /* no PE site */
	piano_halt_healthy();
	r[PH_WDT] = 2;
	interrupt_rearm(unknown);
	r[PH_SITE] = PR_PANIC_PE_OFF;
	r[2] = PH_PANIC;
	interrupt_rearm(unknown);     /* older unknown outranks later evidence */
	piano_halt_healthy();
	r[PH_SITE] = PR_GPU_RESET + 6;
	interrupt_rearm("A830-reset-raw125");

	const unsigned last[] = { PH_FINAL, PH_PANIC, PH_USB_PANIC, PH_TIMEOUT, PH_UFS_DONE, 0x43 };
	for (unsigned i = 0; i < sizeof(last)/sizeof(*last); ++i) {
		r[1] = 0x31;
		memset(r + 2, PH_REBOOT, 23);
		r[25] = last[i];
		r[26] = 2;
		interrupt_rearm(i == 0 ? "none" : i <= 3 ? "panic" : unknown);
	}
	r[1] = 0x31;
	memset(r + 2, PH_REBOOT, 23);
	r[25] = PH_USB_FASTBOOT;
	boot("none");
	CHECK(strstr(piano_last_halt, "last=console-fastboot "));
	r[0] = PH_CLEARING;
	r[1] = 0x31;
	r[25] = PH_PANIC;
	r[26] = 2;
	boot("none");
	r[1] = 0x55;
	r[25] = 0x43;
	boot("unavailable");
	CHECK(!halt_ready && writes == 0 && r[25] == 0x43);
	CHECK(!piano_halt_capture(PHC_NO_EXEC));
	memset(r, 0, sizeof(r));
	read_error = true;
	boot("unavailable");
	CHECK(!writes);
	read_error = false;
	boot("none");
	busy = true;
	CHECK(!piano_halt_capture(PHC_NO_EXEC) && tries == 2 && !held);
	busy = false;
	read_error = true;
	CHECK(!piano_halt_capture(PHC_NO_EXEC) && !held && !r[25]);
	read_error = false;
	write_error = true;
	CHECK(!piano_halt_capture(PHC_NO_EXEC) && !held && !r[25]);
	write_error = false;
	fail_back = writes + 1;
	CHECK(!piano_halt_capture(PHC_NO_EXEC) && !held);
	fail_back = 0;
	CHECK(piano_halt_debug_timeout(false, true, -1) && r[25] == 0x48);
	boot("guard-no-exec");
	busy = true;
	piano_halt_healthy();
	CHECK(strstr(message, "unavailable") && r[25] == 0x48);
	busy = false;
	piano_halt_healthy();
	boot("none");
#ifdef STAGED
	health();
#endif
	printf("0184: %u checks, %u interrupted writes\n", checks, cuts);
	return 0;
}
