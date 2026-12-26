// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0061/0062's piano_pm_policy.h (the decisions piano_pm.c takes without hardware): the idle state choice with
// its domains and latency holds, the PSCI and LLCC verdicts, the wake sources, the Type-C address, the wake calendar, and the
// stray interrupt of a suspend (masked at the distributor, enabled again once).
// tooling/k27/test-piano-pm.sh builds and runs it and checks that the patch carries this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_pm_policy.h"
#include "piano_sleep_sched_policy.h"

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* Times in microseconds here: residency[l] = the table's min-residency. */
static uint64_t res_e[PIANO_PM_LEVELS], res_p[PIANO_PM_LEVELS];
static uint8_t none_disabled[PIANO_PM_LEVELS];

static struct piano_pm_pick
pick(const struct piano_pm_state *table, const uint64_t *res, int max, uint64_t idle_us)
{
	struct piano_pm_pick p;
	memset(&p, 0, sizeof(p));
	p.table = table;
	p.residency = res;
	p.disabled = none_disabled;
	p.max = max;
	p.now = 1000000;
	p.until = p.now + idle_us;
	p.latency_us = UINT32_MAX;
	p.cluster_mask = 0x3f;          /* cores 0-5 */
	p.all_mask = 0xff;
	p.idle = 0x01;                  /* only this CPU (cpu0) */
	p.cluster_until = p.all_until = p.until;
	p.ss3_ok = true;
	return p;
}

static void
test_cpu_state(void)
{
	struct piano_pm_pick p = pick(piano_pm_states_e, res_e, 1, 559);
	CHECK(piano_pm_pick_cpu(&p) == 0, "559 us < ret's 560 us min-residency: WFI");
	p = pick(piano_pm_states_e, res_e, 1, 560);
	CHECK(piano_pm_pick_cpu(&p) == 1, "560 us: ret");
	p = pick(piano_pm_states_p, res_p, 1, 600);
	CHECK(piano_pm_pick_cpu(&p) == 0, "a P core needs 686 us");
	p = pick(piano_pm_states_e, res_e, 0, 100000);
	CHECK(piano_pm_pick_cpu(&p) == 0, "level 0: always WFI");
	p = pick(piano_pm_states_e, res_e, 3, 100000);
	p.latency_us = 100;
	CHECK(piano_pm_pick_cpu(&p) == 0, "a 100 us hold excludes ret (129 us exit)");
	p.latency_us = 129;
	CHECK(piano_pm_pick_cpu(&p) == 1, "a 129 us hold allows ret");
	uint8_t disabled[PIANO_PM_LEVELS] = { 0, 1, 0, 0 };
	p = pick(piano_pm_states_e, res_e, 3, 100000);
	p.disabled = disabled;
	CHECK(piano_pm_pick_cpu(&p) == 0, "ret disabled: WFI");
	p = pick(piano_pm_states_e, res_e, 1, 100000);
	p.until = p.now - 1;
	CHECK(piano_pm_pick_cpu(&p) == 0, "a deadline already past: WFI");
	p.until = UINT64_MAX;
	CHECK(piano_pm_pick_cpu(&p) == 1, "no deadline at all: ret");
}

static void
test_domains(void)
{
	uint32_t param = 0;
	struct piano_pm_pick p = pick(piano_pm_states_e, res_e, 3, 100000);
	CHECK(piano_pm_pick_domain(&p, &param) == 1 && param == 0x4, "cluster not complete: ret (0x4), got param %#x", param);
	p.idle = 0x3f;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "cluster 0 complete: cl5, got %#x", param);
	p.idle = 0xff;
	CHECK(piano_pm_pick_domain(&p, &param) == 3 && param == 0x0200c354, "all CPUs idle: ss3, got %#x", param);
	p.ss3_ok = false;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "LLCC island not reserved: cl5 at most");
	p.ss3_ok = true;
	p.max = 2;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "level 2: cl5 at most");
	p.max = 3;
	p.latency_us = 2000;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "PianoTouch's 2000 us hold: cl5 (1983 us exit) but not ss3 (4400 us)");
	p.latency_us = 1500;
	CHECK(piano_pm_pick_domain(&p, &param) == 1 && param == 0x4, "a 1500 us hold: ret only");
	p.latency_us = UINT32_MAX;
	p.cluster_until = p.now + 9000;
	CHECK(piano_pm_pick_domain(&p, &param) == 1, "a cluster CPU due in 9 ms < cl5's 9144 us: ret");
	p.cluster_until = p.now + 9144;
	p.all_until = p.now + 10000;
	CHECK(piano_pm_pick_domain(&p, &param) == 2, "the system due in 10 ms < ss3's 10150 us: cl5");
	/* cluster 1 (the P cores 6-7) completing while cluster 0 is busy */
	p = pick(piano_pm_states_p, res_p, 3, 100000);
	p.cluster_mask = 0xc0;
	p.idle = 0xc0;
	CHECK(piano_pm_pick_domain(&p, &param) == 2 && param == 0x01000054, "cluster 1 complete, cluster 0 busy: cl5");
	uint8_t disabled[PIANO_PM_LEVELS] = { 0, 0, 1, 0 };
	p.disabled = disabled;
	p.idle = 0xff;
	CHECK(piano_pm_pick_domain(&p, &param) == 1, "cl5 disabled: no domain state at all");
}

static void
test_verdicts(void)
{
	CHECK(piano_pm_osi_supported(3), "FEATURES 3: OSI");
	CHECK(!piano_pm_osi_supported(2), "FEATURES 2: extended StateID only");
	CHECK(!piano_pm_osi_supported(-1), "NOT_SUPPORTED");
	CHECK(piano_pm_llcc_island_ok(0x7fffffff, 0), "the downstream table");
	CHECK(!piano_pm_llcc_island_ok(0, 0x7fffffff), "the upstream table: bonus ways only");
	CHECK(!piano_pm_llcc_island_ok(0x7fffffff, 0x1), "reserved and bonus");
	for (int l = 1; l < PIANO_PM_LEVELS; l++) {
		CHECK((piano_pm_states_e[l].param & PIANO_PM_POWER_DOWN) == 0 && (piano_pm_states_p[l].param & PIANO_PM_POWER_DOWN) == 0,
		    "level %d is a retention state", l);
		CHECK(piano_pm_states_e[l].exit_us + piano_pm_states_e[l].entry_us <= piano_pm_states_e[l].residency_us,
		    "level %d: entry + exit within its min-residency", l);
	}
}

static void
test_wake(void)
{
	struct piano_pm_wake b;
	/* power key up at entry: a press wakes */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0x00, true, 1, true, 0, false, 0);
	CHECK(b.src == PIANO_SRC_POWER, "power key armed, got %#x", b.src);
	CHECK(piano_pm_wake_check(&b, true, 0x00, 0, 0, false, 0, 0, 1000) == 0, "nothing pressed");
	CHECK(piano_pm_wake_check(&b, false, 0x80, 0, 0, false, 0, 0, 1000) == 0, "an unreadable sample is no press");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_POWER_KEY, "press");
	/* held at entry (the press that asked for sleep): only a new press wakes */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0x80, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0, 0, 1000) == 0, "still held");
	CHECK(piano_pm_wake_check(&b, true, 0x00, 0, 0, false, 0, 0, 1000) == 0, "released");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_POWER_KEY, "pressed again");
	/* no PON APID: power and volume-down disarmed */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, false, false, 0, true, 1, true, 0, false, 0);
	CHECK(b.src == 0, "no PON: nothing armed, got %#x", b.src);
	/* A mapped observer with a transient baseline read failure stays eligible. */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, true, false, 0, true, 1, true, 0, false, 0);
	CHECK(!b.pon_known && b.src == (PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN), "PON retries");
	CHECK(piano_pm_wake_check(&b, false, 0, 0, 0, false, 0, 0, 1000) == 0 && !b.pon_known, "failure cannot prime PON");
	CHECK(piano_pm_wake_check(&b, true, 0xc0, 0, 0, false, 0, 0, 1000) == 0 && b.pon_known, "first good sample is baseline");
	CHECK(piano_pm_wake_check(&b, true, 0xc0, 0, 0, false, 0, 0, 1000) == 0, "both still held");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0, 0, 1000) == 0, "release");
	CHECK(piano_pm_wake_check(&b, true, 0x80, 0, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_POWER_KEY, "fresh press wakes");
	/* volume-down only when asked for */
	piano_pm_wake_arm(&b, PIANO_SRC_POWER, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x40, 0, 0, false, 0, 0, 1000) == 0, "volume-down not armed");
	piano_pm_wake_arm(&b, PIANO_SRC_POWER | PIANO_SRC_VOLUME_DOWN, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0x40, 0, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_VOLUME_DOWN, "volume-down");
	/* the cover closed at entry (hall low): wakes after two open readings (the rest: test_cover) */
	piano_pm_wake_arm(&b, PIANO_SRC_LID, true, true, 0, true, 0, true, 0, false, 0);
	CHECK(b.src & PIANO_SRC_LID, "cover closed at entry: armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0, 0, 1000) == 0, "one open reading");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0, 0, 1000) == 0, "closed again (a glitch)");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0, 0, 1000) == 0, "open once more");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_LID, "open twice in a row: wake");
	piano_pm_wake_arm(&b, PIANO_SRC_LID, true, true, 0, false, 0, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_LID), "no hall reading: no cover wake");
	/* the keyboard's status line: cover open, raw status armed by its owner */
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS | 0x8, false, 0);
	CHECK(b.src & PIANO_SRC_KEYBOARD, "keyboard armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 0, false, 0, 0, 1000) == 0, "no edge");
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 1, false, 0, 0, 1000) == PIANO_PM_WAKE_KEYBOARD, "a latched rising edge");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 0, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!(b.src & PIANO_SRC_KEYBOARD), "cover closed: no keyboard wake");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_KEYBOARD), "no raw status configured: no keyboard wake");
	piano_pm_wake_arm(&b, PIANO_SRC_KEYBOARD, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(piano_pm_wake_check(&b, true, 0, 1, 1, false, 0, 0, 1000) == PIANO_PM_WAKE_KEYBOARD, "an edge between arm and freeze wakes");
	/* USB-C: any change of the attach bit */
	piano_pm_wake_arm(&b, PIANO_SRC_USB, true, true, 0, true, 1, true, 0, true, 0x01);
	CHECK(b.src & PIANO_SRC_USB, "usb armed");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, true, 0x03, 0, 1000) == 0, "still attached (CC bit changes nothing)");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0x00, 0, 1000) == 0, "an unreadable sample is no change");
	CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, true, 0x00, 0, 1000) == PIANO_PM_WAKE_USB, "detached");
	piano_pm_wake_arm(&b, PIANO_SRC_USB, true, true, 0, true, 1, true, 0, false, 0);
	CHECK(!(b.src & PIANO_SRC_USB), "no Type-C reading: not armed");
}

/* k27 0186: the cover as a wake source when it closes after the suspend began, and the keyboard under it. A sequence has one
 * character per poll: 'o' the hall line reads open, 'c' closed, 'x' no reading, 'O' 'C' 'X' the same with an edge latched on the
 * keyboard's line in this poll. The latch keeps an edge, as gpio95's INTR_STATUS does: once set it reads set at every later poll. */
#define COVER_KEYS (PIANO_SRC_POWER | PIANO_SRC_LID | PIANO_SRC_KEYBOARD)   /* the installed mask, 19 */

static uint32_t
hall_of(char c)
{
	return c == 'x' || c == 'X' ? PIANO_TLMM_NO_READING : c == 'o' || c == 'O';
}

/* The poll that wakes, from 1 (0: none in the sequence), and its reason. */
static int
cover_run(uint32_t wanted, bool hall_ok, char entry, const char *polls, const uint32_t *ms, int *reason)
{
	struct piano_pm_wake b;
	uint32_t latch = 0;
	*reason = 0;
	piano_pm_wake_arm(&b, wanted, true, true, 0, hall_ok, hall_of(entry), true, PIANO_TLMM_RAW_STATUS, false, 0);
	for (int i = 0; polls[i] != 0; i++) {
		latch |= polls[i] == 'O' || polls[i] == 'C' || polls[i] == 'X';
		*reason = piano_pm_wake_check(&b, true, 0, hall_of(polls[i]), latch, false, 0, ms ? ms[i] : i * 100u, 1000);
		if (*reason != 0) {
			return i + 1;
		}
	}
	return 0;
}

static void
test_cover(void)
{
	static const struct {
		const char *what;
		char entry;
		const char *polls;
		int at, reason;
	} cases[] = {
		{ "closed after the entry, then opened: wake", 'o', "ooooccccccccccccoo", 18, PIANO_PM_WAKE_LID },
		{ "closed at the first poll", 'o', "cccccccccccoo", 13, PIANO_PM_WAKE_LID },
		{ "open at entry and never closed: no wake", 'o', "oooooooooooooooooooooooooooooo", 0, 0 },
		{ "closed at entry, then opened: as before", 'c', "cccoo", 5, PIANO_PM_WAKE_LID },
		{ "closed at entry, opened at once: as before", 'c', "oo", 2, PIANO_PM_WAKE_LID },
		{ "closed at entry and it stays closed", 'c', "cccccccccccccccccccc", 0, 0 },
		{ "closed at entry, a bounce of one open reading", 'c', "ccoccoccoc", 0, 0 },
		{ "closed in the sleep, a bounce of one open reading", 'o', "occcccccccccoccocc", 0, 0 },
		{ "a bounce, then a real opening", 'o', "cccccccccccoccoo", 16, PIANO_PM_WAKE_LID },
		{ "one closed reading is no closed cover", 'o', "oocoooooo", 0, 0 },
		{ "a magnet that passes by: 9 closed readings", 'o', "occcccccccooooo", 0, 0 },
		{ "11 closed readings at 100 ms span one second", 'o', "occcccccccccoo", 14, PIANO_PM_WAKE_LID },
		{ "a cover that wavers while it closes", 'o', "ocoocccoocoooccccoooccccccoo", 0, 0 },
		{ "... and has closed in the end", 'o', "ocoocccoocccccccccccccoo", 24, PIANO_PM_WAKE_LID },
		/* the keyboard under it */
		{ "a key with the cover open", 'o', "ooOoo", 3, PIANO_PM_WAKE_KEYBOARD },
		{ "a key pressed under the cover closed in the sleep", 'o', "oocCcccccccccccccccc", 0, 0 },
		{ "the edge in the very poll that finds it closed", 'o', "ooCccccccccccccccccc", 0, 0 },
		{ "the latched key does not wake through a bounce", 'o', "ooccccccccccCccoccc", 0, 0 },
		{ "nor through a bounce before the cover has settled", 'o', "oocCoccccc", 0, 0 },
		{ "the opening does, as the cover", 'o', "ooccccccccccCccoo", 17, PIANO_PM_WAKE_LID },
		{ "closed at entry: no key wakes", 'c', "cCccccccoc", 0, 0 },
		/* no reading */
		{ "no reading at entry: no cover, no key", 'x', "cccccccccccccooOoo", 0, 0 },
		{ "no reading is neither open nor closed", 'o', "xxxxxxxxxxxxxxxxoooo", 0, 0 },
		{ "no reading breaks the row of open ones", 'c', "oxoxox", 0, 0 },
		{ "no reading breaks the row of closed ones", 'o', "cccccxcccccoooo", 0, 0 },
		{ "it does not undo a closed cover", 'o', "cccccccccccxxoo", 15, PIANO_PM_WAKE_LID },
		{ "closed at entry, the line unreadable since", 'c', "xxxxxxxxxxxxxxxxxxxx", 0, 0 },
		{ "no reading: no key", 'o', "ooXoooo", 0, 0 },
	};
	int reason;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const int at = cover_run(COVER_KEYS, true, cases[i].entry, cases[i].polls, NULL, &reason);
		CHECK(at == cases[i].at && reason == cases[i].reason, "%s (%c %s): poll %d reason %d, not %d %d", cases[i].what, cases[i].entry,
		    cases[i].polls, at, reason, cases[i].at, cases[i].reason);
	}
	/* the hall page not mapped: neither source, whatever the readings */
	CHECK(cover_run(COVER_KEYS, false, 'c', "ccccccccccccooOoo", NULL, &reason) == 0, "no hall page: no cover, no key");
	/* one source without the other in the mask */
	CHECK(cover_run(PIANO_SRC_KEYBOARD, true, 'o', "occcccccccccccoooOoo", NULL, &reason) == 0, "keyboard alone: the closed cover ends it");
	CHECK(cover_run(PIANO_SRC_KEYBOARD, true, 'o', "ooO", NULL, &reason) == 3 && reason == PIANO_PM_WAKE_KEYBOARD, "keyboard alone, open");
	CHECK(cover_run(PIANO_SRC_LID, true, 'o', "oOoccccccccccCoo", NULL, &reason) == 16 && reason == PIANO_PM_WAKE_LID, "cover alone");
	CHECK(cover_run(PIANO_SRC_POWER, true, 'o', "occcccccccccccoooOoo", NULL, &reason) == 0, "neither in the mask");
	/* the power key wakes in every state of the cover, before it */
	struct piano_pm_wake b;
	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	for (int i = 0; i < 12; i++) {
		CHECK(piano_pm_wake_check(&b, true, 0, 0, 0, false, 0, 0, 1000) == 0, "closing, poll %d", i);
	}
	CHECK(piano_pm_wake_check(&b, true, PIANO_PON_KPDPWR, 0, 0, false, 0, 0, 1000) == PIANO_PM_WAKE_POWER_KEY, "the power key under the cover");
}

/* One tick per millisecond unless a case specifies a different counter frequency. */
static void
test_cover_time(void)
{
	static const struct {
		const char *what;
		uint64_t start, span, hz;
		bool qualifies;
	} cases[] = {
		{ "999 ms", 10, 999, 1000, false },
		{ "ten polls at 20 ms", 20, 180, 1000, false },
		{ "same tick", 0, 0, 1000, false },
		{ "exactly one second from tick zero", 0, 1000, 1000, true },
		{ "one tick short", 9000000, 19200000, 19200001, false },
		{ "odd frequency", 9000000, 19200001, 19200001, true },
		{ "wrapped, one tick short", UINT64_MAX - 500, 999, 1000, false },
		{ "wrap to zero", UINT64_MAX - 999, 1000, 1000, true },
		{ "no frequency", 1000, 2000, 0, false },
		{ "invalid frequency", 1000, 1ULL << 32, 1ULL << 32, false },
	};
	struct piano_pm_wake b;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const uint64_t start = cases[i].start, hz = cases[i].hz;
		piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
		for (unsigned j = 0; j < 10; j++) {
			const uint64_t now = start + cases[i].span * j / 9;
			CHECK(!piano_pm_wake_cover(&b, 0, now, hz), "%s: closing never wakes", cases[i].what);
		}
		const uint64_t end = start + cases[i].span;
		CHECK(b.cover_closed == cases[i].qualifies, "%s: timed close", cases[i].what);
		CHECK(!piano_pm_wake_cover(&b, 1, end + 1000, hz), "%s: first open", cases[i].what);
		CHECK(piano_pm_wake_cover(&b, 1, end + 1001, hz) == cases[i].qualifies, "%s: second open", cases[i].what);
	}

	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	piano_pm_wake_cover(&b, 0, 5000, 1000);
	piano_pm_wake_cover(&b, 0, 4999, 1000);
	piano_pm_wake_cover(&b, 0, 6000, 1000);
	CHECK(!b.cover_closed, "backwards counter interrupts qualification");

	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 0, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!piano_pm_wake_check(&b, true, 0, 1, 0, false, 0, 0, 0), "closed entry needs no clock");
	CHECK(piano_pm_wake_check(&b, true, PIANO_PON_KPDPWR, 1, 0, false, 0, 0, 0) == PIANO_PM_WAKE_POWER_KEY,
	    "simultaneous power press wins over lid");

	/* Each interruption discards the pending second, even if the next poll is late. */
	const uint32_t gaps[] = { 0, 1, PIANO_TLMM_NO_READING, 0 };
	for (unsigned gap = 0; gap < sizeof(gaps) / sizeof(gaps[0]); gap++) {
		piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
		piano_pm_wake_cover(&b, 0, 50, 1000);
		if (gap == 0) {
			piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
		} else {
			piano_pm_wake_cover(&b, gaps[gap], 900, gap == 3 ? 0 : 1000);
		}
		piano_pm_wake_cover(&b, 0, 1100, 1000);
		piano_pm_wake_cover(&b, 0, 2099, 1000);
		CHECK(!b.cover_closed, "gap %u: fresh interval", gap);
		piano_pm_wake_cover(&b, 0, 2100, 1000);
		CHECK(b.cover_closed, "gap %u: one full second", gap);
	}
}

static void
test_cover_schedule(void)
{
	struct piano_pm_wake b;
	struct piano_sched sched = { 0 };
	const uint64_t utc = PIANO_SCHED_CAL_MIN, hz = 19200000;
	uint32_t kind;
	bool first;
	piano_sched_set(&sched, true, PIANO_SCHED_MAINTENANCE, utc + 60, utc);
	const uint32_t delay = piano_sched_pick(&sched, utc, &kind);
	const uint32_t limit = piano_sched_limit(0, delay, kind, &first);
	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!piano_pm_wake_check(&b, true, 0, 0, 1, false, 0, 0, hz), "close before maintenance");
	int reason = piano_pm_wake_check(&b, true, 0, 0, 1, false, 0, limit * hz, hz);
	CHECK(limit == 60 && reason == 0 && piano_sched_woke(&sched, reason == 0, first, kind) == PIANO_SCHED_MAINTENANCE,
	    "closed cover leaves the scheduled maintenance wake alone");

	/* Return to sleep open. Put it away later for eight hours at 100 ms, then open it. */
	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!b.cover_closed && (b.src & PIANO_SRC_KEYBOARD), "fresh baseline after maintenance");
	const uint64_t morning = 8 * 3600 * hz;
	for (uint64_t t = 0; t < morning; t += hz / 10) {
		if (piano_pm_wake_check(&b, true, 0, 0, 1, false, 0, t, hz)) {
			CHECK(false, "woke before morning");
			break;
		}
	}
	CHECK(!piano_pm_wake_check(&b, true, 0, 1, 1, false, 0, morning, hz), "morning first open");
	reason = piano_pm_wake_check(&b, true, 0, 1, 1, false, 0, morning + hz / 10, hz);
	CHECK(reason == PIANO_PM_WAKE_LID && piano_sched_woke(&sched, reason == 0, first, kind) == PIANO_SCHED_NONE &&
	    sched.last_kind == PIANO_SCHED_NONE, "lid wake clears dark wake kind");
	piano_pm_wake_arm(&b, COVER_KEYS, true, true, 0, true, 1, true, PIANO_TLMM_RAW_STATUS, false, 0);
	CHECK(!piano_pm_wake_cover(&b, 1, morning, hz) && !piano_pm_wake_cover(&b, 1, morning + hz, hz), "no repeated lid wake");
}

/* The rules said once more, from the whole history and without state: does poll i (from 0) wake, and by what? */
static int
cover_reference(char entry, const char *p, const uint32_t *ms, int i)
{
	if (entry == 'x') {
		return 0;
	}
	bool closed = entry == 'c', open_since_entry = entry == 'o', key = false;
	int start = 0;
	for (int k = 0; k <= i; k++) {
		if (hall_of(p[k]) != 0) {
			start = k + 1;
		} else if (ms[k] >= ms[start] + 1000) {
			closed = true;
		}
		open_since_entry = open_since_entry && hall_of(p[k]) == 1;
		key = key || (p[k] < 'a');
	}
	if (closed && i > 0 && hall_of(p[i]) == 1 && hall_of(p[i - 1]) == 1) {
		return PIANO_PM_WAKE_LID;
	}
	return open_since_entry && key ? PIANO_PM_WAKE_KEYBOARD : 0;
}

static void
test_cover_random(void)
{
	enum { SEQUENCES = 10000, POLLS = 80 };
	uint32_t seed = 0x1842026;
	unsigned lid = 0, lid_closed_later = 0, keyboard = 0, asleep = 0;
	for (int n = 0; n < SEQUENCES; n++) {
		char p[POLLS + 1];
#define RND(m) ((seed = seed * 1664525u + 1013904223u) >> 8) % (m)
		const uint32_t e = RND(20);
		const char entry = e == 0 ? 'x' : e < 13 ? 'o' : 'c';
		/* runs of one reading, short and long, so that rows of 1, 2, 9 and 10 all happen */
		char now = entry == 'c' ? 'c' : 'o';
		uint32_t left = RND(25);
		for (int i = 0; i < POLLS; i++) {
			if (left-- == 0) {
				const uint32_t kind = RND(12);
				now = kind == 0 ? 'x' : now == 'c' ? 'o' : 'c';
				const uint32_t length = RND(4);
				left = length == 0 ? 0 : length == 1 ? RND(3) : 7 + RND(8);
			}
			const uint32_t key = RND(60);
			p[i] = (char)(key == 0 ? now - ('a' - 'A') : now);
		}
		p[POLLS] = 0;
#undef RND
		/* Keep the original Hall and key traces. Mix timer intervals with immediate IRQ returns. */
		uint32_t ms[POLLS] = { 0 };
		static const uint32_t gaps[] = { 0, 1, 20, 100, 100, 100, 200, 250 };
		for (int i = 1; i < POLLS; i++) {
			ms[i] = ms[i - 1] + gaps[(n + i) % 8];
		}
		int want_at = 0, want = 0, reason;
		for (int i = 0; i < POLLS && want == 0; i++) {
			want = cover_reference(entry, p, ms, i);
			want_at = want != 0 ? i + 1 : 0;
		}
		const int at = cover_run(COVER_KEYS, true, entry, p, ms, &reason);
		CHECK(at == want_at && reason == want, "random %d (%c %s): poll %d reason %d, reference %d %d", n, entry, p, at, reason, want_at,
		    want);
		lid += want == PIANO_PM_WAKE_LID;
		lid_closed_later += want == PIANO_PM_WAKE_LID && entry == 'o';
		keyboard += want == PIANO_PM_WAKE_KEYBOARD;
		asleep += want == 0;
	}
	CHECK(lid_closed_later > 500 && lid > lid_closed_later && keyboard > 500 && asleep > 500, "every outcome is in the random sequences: "
	    "cover %u (closed after the entry %u), keyboard %u, none %u", lid, lid_closed_later, keyboard, asleep);
	printf("cover: %d random sequences as the reference: cover %u (closed after the entry %u), keyboard %u, none %u\n", SEQUENCES, lid,
	    lid_closed_later, keyboard, asleep);
}

static void
test_typec_and_calendar(void)
{
	CHECK(piano_pm_charger_kind(0x02, 0x7f) && piano_pm_charger_kind(0x02, 0xa8) && piano_pm_charger_kind(0x02, 0xba), "kinds");
	CHECK(!piano_pm_charger_kind(0x02, 0x10) && !piano_pm_charger_kind(0x51, 0x7f), "not chargers");
	CHECK(piano_pm_typec_address(0x2600, 0x7f) == 0x2c00, "Type-C 0x600 above, got %#x", piano_pm_typec_address(0x2600, 0x7f));
	CHECK(piano_pm_typec_address(0x2600, 0xba) == 0x2f00, "SUBTYPE 0xba: 0x900 above, got %#x",
	    piano_pm_typec_address(0x2600, 0xba));
	unsigned long s;
	unsigned int us;
	piano_pm_add_slept(1000, 999999, 1000, &s, &us);
	CHECK(s == 1001 && us == 0, "a microsecond carries into the seconds: %lu.%06u", s, us);
	piano_pm_add_slept(1800000000UL, 250000, 3723500000000ULL, &s, &us);
	CHECK(s == 1800003723UL && us == 750000, "an hour, two minutes, 3.5 s: %lu.%06u", s, us);
	piano_pm_add_slept(5, 600000, 1600000000ULL, &s, &us);
	CHECK(s == 7 && us == 200000, "1.6 s onto .6: %lu.%06u", s, us);
}

/* ---- a peripheral interrupt pending in the suspend (0062's mask) ---- */

#define FAKE_VTIMER   27       /* the loop's poll clock */
#define FAKE_NONE     1023     /* nothing was pending */
#define FAKE_REASON_TIMER 6   /* piano_pm.h's PIANO_WAKE_TIMER */
#define FAKE_REASON_IRQ 7     /* piano_pm.h's PIANO_WAKE_IRQ: the loop's PIANO_PM_IRQ_WAKE and PIANO_PM_IRQ_LOST */

/* The distributor on the host: GICD_ISENABLER1..31 as bits, every write counted per INTID. STUCK: a write changes nothing.
 * DEAF: the distributor does not answer at all. */
struct fake_gic {
	uint32_t enabled[PIANO_IRQ_WORDS];
	uint32_t clears[1024], sets[1024];
	uint32_t writes;
	bool stuck, deaf;
};

/* GICD_ICENABLER and its read-back, as the kernel's callback answers. */
static bool
fake_mask(uint32_t id, void *ctx)
{
	struct fake_gic *g = ctx;
	const uint32_t w = (id - PIANO_INTID_SPI_FIRST) / 32, bit = 1u << (id % 32);
	g->writes++;
	if (!g->deaf && !g->stuck) {
		g->enabled[w] &= ~bit;
	}
	g->clears[id]++;
	return !g->deaf && (g->enabled[w] & bit) == 0;
}

/* GICD_ISENABLER<word + 1> and its read-back, as the kernel's callback answers. */
static bool
fake_enable(unsigned word, uint32_t bits, void *ctx)
{
	struct fake_gic *g = ctx;
	g->writes++;
	if (!g->deaf && !g->stuck) {
		g->enabled[word] |= bits;
	}
	for (uint32_t b = 0; b < 32; b++) {
		if ((bits & (1u << b)) != 0) {
			g->sets[PIANO_INTID_SPI_FIRST + 32 * word + b]++;
		}
	}
	return !g->deaf && (g->enabled[word] & bits) == bits;
}

/* piano_s2idle_loop on scripted readings: what piano_take_pending answered after each idle period and what the armed sources
 * read before it. The loop's own cases (the poll clock, an IPI, nothing) are passed over as the kernel counts them; a wake
 * reason returns at once. The restore after the loop is the caller's, as in piano_s2idle_enter before the parked CPUs go. */
struct fake_run {
	const uint32_t *pending;
	const uint8_t *pon;          /* PON INT_RT_STS at each poll (0x80: the power key down) */
	const uint32_t *hall;        /* gpio80 at each poll (1: the cover open) */
	int n;
	bool open_at_entry;
};

static int
fake_loop(const struct fake_run *r, uint32_t sources, struct piano_pm_irq_mask *m, const struct piano_pm_irq_allow *a,
    struct fake_gic *g, uint32_t *last_irq)
{
	struct piano_pm_wake b;
	piano_pm_wake_arm(&b, sources, true, true, 0, true, r->open_at_entry, true, 0, false, 0);
	piano_pm_irq_mask_reset(m);
	for (int i = 0; i < r->n; i++) {
		const int wake = piano_pm_wake_check(&b, true, r->pon[i], r->hall ? r->hall[i] : 0, 0, false, 0, i, 1000);
		if (wake != 0) {
			return wake;
		}
		const uint32_t id = r->pending[i];
		if (id == FAKE_VTIMER || id >= 1020 || id < 16 || (id >= PIANO_INTID_IPI_FIRST && id <= PIANO_INTID_IPI_LAST)) {
			continue;
		}
		if (piano_pm_irq_take(m, a, id, fake_mask, g) != PIANO_PM_IRQ_KEPT) {
			*last_irq = id;
			return FAKE_REASON_IRQ;
		}
	}
	return FAKE_REASON_TIMER;   /* piano-sleep-max ran out */
}

static struct fake_gic
gic_with_every_line_enabled(void)
{
	struct fake_gic g;
	memset(&g, 0, sizeof(g));
	memset(g.enabled, 0xff, sizeof(g.enabled));
	return g;
}

static uint32_t
sum(const uint32_t *v, unsigned n)
{
	uint32_t s = 0;
	for (unsigned i = 0; i < n; i++) {
		s += v[i];
	}
	return s;
}

static void
test_stray_irq(void)
{
	struct piano_pm_irq_allow none, some;
	CHECK(piano_pm_irq_allow_parse(&none, NULL) == 0 && none.n == 0, "no piano-sleep-wake-irq: no interrupt wakes");
	struct piano_pm_irq_mask m;
	uint32_t last_irq = 0;

	/* Adreno's CX host line, pending at the first entry ("woke after 0.006 s by interrupt 112", pad2, 2026-12-06): masked */
	struct fake_gic g = gic_with_every_line_enabled();
	const uint32_t stray[] = { 112, FAKE_VTIMER, FAKE_VTIMER, FAKE_VTIMER };
	const uint8_t up[] = { 0, 0, 0, 0, 0, 0 };
	struct fake_run r = { stray, up, NULL, 4, false };
	r.hall = NULL;
	int reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && last_irq == 0, "a stray 112 no longer ends the suspend: the timer wakes (reason %d, irq %u)",
	    reason, last_irq);
	CHECK(g.clears[112] == 1 && m.count == 1 && piano_pm_irq_masked(&m, 112), "112 disabled at the distributor once and remembered");
	CHECK((g.enabled[2] & (1u << 16)) == 0, "the line stays disabled while the suspend lasts");
	CHECK(g.writes == 1, "one register write so far, got %u", g.writes);
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0, "every masked line enabled again");
	CHECK(g.sets[112] == 1 && (g.enabled[2] & (1u << 16)) != 0, "112 enabled again before the parked CPUs are released, once");
	CHECK(m.count == 0 && g.writes == 2, "one ISENABLER write for the one line, got %u writes", g.writes);
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0 && g.sets[112] == 1, "a second restore writes nothing: "
	    "the set is used up (re-enabled exactly once)");

	/* on the allow-list, the same line is the wake (the course before the mask) */
	CHECK(piano_pm_irq_allow_parse(&some, "112") == 1, "piano-sleep-wake-irq=112");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_VTIMER };
	r.n = 3;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &some, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "an allow-listed 112 is the wake (reason %d, irq %u)", reason, last_irq);
	CHECK(g.clears[112] == 0 && m.count == 0, "never masked");

	/* a wake line still wakes after a stray one: SPMI's keys (SPI 746) on the allow-list */
	CHECK(piano_pm_irq_allow_parse(&some, "778") == 1, "piano-sleep-wake-irq=778");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_NONE, 778 };
	r.n = 4;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &some, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 778, "the wake line ends the suspend (reason %d, irq %u)", reason, last_irq);
	CHECK(g.clears[112] == 1 && g.clears[778] == 0, "112 masked, 778 untouched");
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.sets[112] == 1 && g.sets[778] == 0, "112 enabled again, 778 never touched");

	/* the polled wake sources still wake, past the stray lines */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER, FAKE_VTIMER };
	r.n = 3;
	r.pon = (const uint8_t[]){ 0, 0, 0x80 };
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == PIANO_PM_WAKE_POWER_KEY, "the power key wakes after a stray line (reason %d)", reason);
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 261, FAKE_VTIMER, FAKE_VTIMER, FAKE_VTIMER };
	r.pon = up;
	r.hall = (const uint32_t[]){ 0, 0, 0, 1, 1 };
	r.n = 5;
	reason = fake_loop(&r, PIANO_SRC_LID, &m, &none, &g, &last_irq);
	CHECK(reason == PIANO_PM_WAKE_LID, "the cover opens after two stray lines (reason %d)", reason);
	CHECK(m.count == 2 && g.clears[112] == 1 && g.clears[261] == 1, "both masked once");
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.sets[112] == 1 && g.sets[261] == 1, "both enabled again once");
	r.hall = NULL;

	/* Poll immediately, then every millisecond on a mix of masked SPIs, IPIs and empty returns. */
	uint32_t burst[66], hall[66] = { 0 };
	const uint8_t released[66] = { 0 };
	for (unsigned i = 0; i < 66; i++) {
		burst[i] = i % 3 == 0 ? 32 + i : i % 3 == 1 ? PIANO_INTID_IPI_FIRST : FAKE_NONE;
	}
	hall[64] = hall[65] = 1;
	struct fake_run rapid = { burst, released, hall, 66, true };
	g = gic_with_every_line_enabled();
	reason = fake_loop(&rapid, PIANO_SRC_LID, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && m.count == 22, "63 ms closed in an IRQ burst must not arm lid");
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0, "restore the burst's lines");

	/* what is never touched: the SGIs, the PPIs (the poll clock among them), the SPI-IPIs 1008-1015, the special INTIDs */
	g = gic_with_every_line_enabled();
	const uint32_t never[] = { 0, 1, 15, 16, 26, FAKE_VTIMER, 31, PIANO_INTID_IPI_FIRST, 1012, PIANO_INTID_IPI_LAST, 1020, 1021, 1023 };
	for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
		CHECK(!piano_pm_irq_maskable(never[i]), "INTID %u is not maskable", never[i]);
		CHECK(piano_pm_irq_take(&m, &none, never[i], fake_mask, &g) == PIANO_PM_IRQ_WAKE && g.clears[never[i]] == 0,
		    "INTID %u pending is never masked: the wake", never[i]);
	}
	const uint32_t maskable[] = { 32, 33, 112, 261, 778, 1007, 1016, 1019 };
	for (unsigned i = 0; i < sizeof(maskable) / sizeof(maskable[0]); i++) {
		CHECK(piano_pm_irq_maskable(maskable[i]), "INTID %u is maskable", maskable[i]);
	}
	CHECK(m.count == 0 && g.writes == 0, "nothing written for the INTIDs that are never masked");

	/* a line already masked, found pending again (a write the distributor did not hold): tolerated twice, then the wake */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 112, 112, FAKE_VTIMER };
	r.n = 4;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && g.clears[112] == 1 && m.count == 1, "pending twice more: still the suspend, masked once");
	g = gic_with_every_line_enabled();
	r.n = 4;
	r.pending = (const uint32_t[]){ 112, 112, 112, 112 };
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "pending a third time: the wake, not a loop that spins (reason %d)", reason);

	/* the distributor does not answer: the line cannot be quieted, the wake as before the mask, nothing to restore */
	g = gic_with_every_line_enabled();
	g.deaf = true;
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER };
	r.n = 2;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_IRQ && last_irq == 112, "a mask that did not take: the wake (reason %d)", reason);
	CHECK(m.count == 0, "a line the distributor did not disable is not in the set");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0, "nothing to enable again");

	/* a restore the distributor does not hold: said so, the set used up all the same */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, FAKE_VTIMER };
	r.n = 2;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	g.stuck = true;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 1, "one line not enabled again");
	CHECK(g.sets[112] == 1 && m.count == 0, "the write went out once, the set is empty");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 0, "no second try from the same set");
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 112, 120, 778 };
	r.n = 3;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(m.count == 3, "112, 120 and 778 masked (two of them in one word)");
	g.stuck = true;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 3, "the count is of lines, not of words");

	/* across the distributor's words: one write per word that has a masked line, each line once */
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 32, 63, 64, 1019, FAKE_VTIMER };
	r.n = 5;
	reason = fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(reason == FAKE_REASON_TIMER && m.count == 4, "four lines over four words");
	g.writes = 0;
	CHECK(piano_pm_irq_restore(&m, fake_enable, &g) == 0 && g.writes == 3, "words 0, 1 and 30 written: 32 and 63 share one, got %u writes",
	    g.writes);
	CHECK(g.sets[32] == 1 && g.sets[63] == 1 && g.sets[64] == 1 && g.sets[1019] == 1 && sum(g.sets, 1024) == 1 + 1 + 1 + 1,
	    "each enabled again exactly once, nothing else");

	/* the wake's line: the masked INTIDs in ascending order */
	uint32_t ids[PIANO_IRQ_LOG_MAX];
	g = gic_with_every_line_enabled();
	r.pending = (const uint32_t[]){ 1019, 112, 261, 112 };
	r.n = 4;
	(void)fake_loop(&r, PIANO_SRC_POWER, &m, &none, &g, &last_irq);
	CHECK(piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX) == 3 && ids[0] == 112 && ids[1] == 261 && ids[2] == 1019,
	    "3 lines: 112, 261, 1019");
	CHECK(piano_pm_irq_list(&m, ids, 2) == 3 && ids[0] == 112 && ids[1] == 261, "2 named of 3");
	char line[96];
	(void)piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX);
	piano_pm_irq_text(line, sizeof(line), ids, 1, 1);
	CHECK(!strcmp(line, "interrupt 112 masked for the sleep (1 line)"), "one line: '%s'", line);
	piano_pm_irq_text(line, sizeof(line), ids, 3, 3);
	CHECK(!strcmp(line, "interrupts 112, 261 and 1019 masked for the sleep (3 lines)"), "three lines: '%s'", line);
	piano_pm_irq_text(line, sizeof(line), ids, 2, 3);
	CHECK(!strcmp(line, "interrupts 112, 261 and 1 more masked for the sleep (3 lines)"), "one more than named: '%s'", line);
	ids[1] = 120;
	piano_pm_irq_text(line, sizeof(line), ids, 2, 2);
	CHECK(!strcmp(line, "interrupts 112 and 120 masked for the sleep (2 lines)"), "two lines: '%s'", line);
	char small[10];
	size_t n = piano_pm_irq_text(small, sizeof(small), ids, 2, 2);
	CHECK(n == sizeof(small) - 1 && strlen(small) == sizeof(small) - 1, "cut to the buffer: '%s'", small);
	CHECK(piano_pm_irq_text(small, 0, ids, 2, 2) == 0, "a zero-sized buffer is not touched");

	/* piano-sleep-wake-irq's list */
	struct piano_pm_irq_allow a;
	CHECK(piano_pm_irq_allow_parse(&a, "778") == 1 && a.id[0] == 778, "778");
	CHECK(piano_pm_irq_allow_parse(&a, "112,261,332") == 3 && a.id[1] == 261 && a.id[2] == 332, "three");
	CHECK(piano_pm_irq_allow_parse(&a, "112,112") == 1, "once");
	CHECK(piano_pm_irq_allow_parse(&a, "1008,1012,31,1020,1023,65536") == 0, "none of the INTIDs that are never masked");
	CHECK(piano_pm_irq_allow_parse(&a, "778,abc,261") == 1, "the first that is not an INTID ends the list");
	CHECK(piano_pm_irq_allow_parse(&a, "") == 0 && piano_pm_irq_allow_parse(&a, "12x") == 0 && piano_pm_irq_allow_parse(&a, " 778") == 0,
	    "nothing, not a number, a space");
	CHECK(piano_pm_irq_allow_parse(&a, "32,33,34,35,36,37,38,39,40,41") == PIANO_IRQ_ALLOW_MAX && a.id[7] == 39, "at most %u",
	    PIANO_IRQ_ALLOW_MAX);
	CHECK(piano_pm_irq_allow_parse(&a, "778,") == 1, "a trailing comma");
	CHECK(piano_pm_irq_wakes(&a, 778) && !piano_pm_irq_wakes(&a, 112), "the list answers");
	CHECK(piano_pm_irq_allow_parse(&a, "112x") == 0 && piano_pm_irq_allow_parse(&a, "112 261") == 0,
	    "a number that is not whole is no INTID");

	/* the set itself */
	piano_pm_irq_mask_reset(&m);
	CHECK(m.count == 0 && !piano_pm_irq_masked(&m, 32), "an empty set");
	piano_pm_irq_record(&m, 112);
	piano_pm_irq_record(&m, 112);
	CHECK(m.count == 1 && piano_pm_irq_masked(&m, 112) && !piano_pm_irq_masked(&m, 113) && !piano_pm_irq_masked(&m, 111),
	    "a line recorded twice is one, its neighbours are not in the set");
	CHECK(piano_pm_irq_list(&m, ids, PIANO_IRQ_LOG_MAX) == 1 && ids[0] == 112, "the one line of the set");
}

int
main(void)
{
	for (int l = 0; l < PIANO_PM_LEVELS; l++) {
		res_e[l] = piano_pm_states_e[l].residency_us;
		res_p[l] = piano_pm_states_p[l].residency_us;
	}
	test_cpu_state();
	test_domains();
	test_verdicts();
	test_wake();
	test_cover();
	test_cover_time();
	test_cover_schedule();
	test_cover_random();
	test_typec_and_calendar();
	test_stray_irq();
	if (failures) {
		printf("test_piano_pm_policy: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_piano_pm_policy: all checks passed\n");
	return 0;
}
