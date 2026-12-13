// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0150's piano_cpuidle_wake_policy.h: piano-cpuidle's CPU_SUSPEND never waits unbounded for a wake. The gate turns
// a CPU_SUSPEND with work already waiting (a dispatched processor, a posted cpu_signal, a pending interrupt) into a WFI; the ceiling
// bounds a CPU_SUSPEND with the virtual timer; the burst hysteresis keeps a CPU woken sooner than ret's residency in WFI.
//
// The incident model (pad2, Step 3.6.22 boot 2): a hypervisor whose CPU_SUSPEND loses the wake of an SGI that was already pending
// when the vCPU entered it, and coalesces every later SGI of the same INTID into it (so the guard's nop IPIs do not wake it either);
// only a new interrupt (the virtual timer) ends it. With the guard off (0061-0141) such a CPU stays suspended until its own timer,
// up to XNU's longest decrementer (0x7fffffff ticks at 24 MHz, 89 s): longer than the boot guard's two 10 s ticks, the reset. With
// the gate on it never enters CPU_SUSPEND with the wake pending; with only the ceiling on it is back within the ceiling.
//
// k27 0162 (pad2, Step 3.6.26, K-0160): CPU 3's dispatch landed after the gate read CLEAR (DISPATCHING, SIGPdeferred posted with
// no IPI), its deadline was 15 ms off, inside the 100 ms ceiling, so 0150 left XNU's earlier decrementer arm alone, and that arm
// never woke the retained core (the timer count frozen 21.4 s). The K-0160 model: only a comparator written right before the SMC
// ends the CPU_SUSPEND. 0162 arms every entry at min(ceiling, max(1 tick, deadline - now)).
// tooling/k27/test-piano-pm.sh builds and runs it (also under ASan/UBSan) and checks that 0150 + 0162 give this header byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_cpuidle_wake_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

#define SIGP_DISABLED   0x80000000u
#define SIGP_DEFERRED   0x00000800u
#define SIGP_AST        0x00000008u
#define TB_HZ           24000000ull         /* the k273 timebase: mach absolute time at 24 MHz */
#define MS(x)           ((uint64_t)(x) * (TB_HZ / 1000u))
#define US(x)           ((uint64_t)(x) * (TB_HZ / 1000000u))
#define DEC_MAX         0x7fffffffull       /* XNU's DECREMENTER_MAX, in absolute time */
#define GUARD_TICKS_MS  20000u              /* the boot guard: no interrupt across 2 ticks of 10 s */
#define RET_RES_E       US(560)
#define RET_RES_P       US(686)

static void
test_settings(void)
{
	CHECK(PIANO_IDLEWAKE_DEFAULT == 7u, "all three guards by default (%u)", PIANO_IDLEWAKE_DEFAULT);
	CHECK(piano_iw_mode(7) == 7 && piano_iw_mode(0) == 0 && piano_iw_mode(0xff) == 7 && piano_iw_mode(8) == 0 &&
	    piano_iw_mode(5) == 5, "the mode keeps only the three known bits");
	CHECK(piano_iw_ceiling_ms(0) == 0, "ceiling 0 is no ceiling");
	CHECK(piano_iw_ceiling_ms(1) == 1 && piano_iw_ceiling_ms(100) == 100 && piano_iw_ceiling_ms(5000) == 5000, "ceilings 1..5000");
	CHECK(piano_iw_ceiling_ms(5001) == -1 && piano_iw_ceiling_ms(UINT64_MAX) == -1 && piano_iw_ceiling_ms(0xffffffffu) == -1,
	    "a ceiling over 5000 ms is refused");
	CHECK((uint64_t)PIANO_IDLEWAKE_CEILING_MS_MAX * 2 <= 10000u, "the longest ceiling ends within one boot guard tick");
	CHECK(PIANO_IDLEWAKE_CEILING_MS_DEFAULT == 100u, "the default ceiling is 100 ms");
	CHECK(MS(PIANO_IDLEWAKE_CEILING_MS_MAX) < DEC_MAX, "the longest ceiling fits the decrementer");
	for (uint64_t t = 0; t <= PIANO_IDLEWAKE_HISTORY; t++) {
		CHECK(piano_iw_burst(t) == (int64_t)t, "burst threshold %llu is taken", (unsigned long long)t);
	}
	CHECK(piano_iw_burst(9) == -1 && piano_iw_burst(UINT64_MAX) == -1, "a burst threshold over 8 is refused");
	CHECK(PIANO_IDLEWAKE_BURST_DEFAULT == 5u && PIANO_IDLEWAKE_HISTORY == 8u, "5 of the last 8 by default");
}

static void
test_gate(void)
{
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, 0) == PIANO_IW_CLEAR, "nothing pending: CPU_SUSPEND may go");
	CHECK(piano_iw_gate(false, SIGP_DISABLED, SIGP_DISABLED, 0) == PIANO_IW_CLEAR, "SIGPdisabled alone is not work");
	CHECK(piano_iw_gate(true, 0, SIGP_DISABLED, 0) == PIANO_IW_DISPATCH, "a dispatched processor is work");
	CHECK(piano_iw_gate(false, SIGP_DEFERRED, SIGP_DISABLED, 0) == PIANO_IW_SIGNAL, "SIGPdeferred is work");
	CHECK(piano_iw_gate(false, SIGP_AST | SIGP_DISABLED, SIGP_DISABLED, 0) == PIANO_IW_SIGNAL, "any other signal bit is work");
	CHECK(piano_iw_gate(false, 1u, SIGP_DISABLED, 0) == PIANO_IW_SIGNAL, "the lowest signal bit is work");
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, PIANO_IW_ISR_IRQ) == PIANO_IW_IRQ, "ISR_EL1.I is a pending interrupt");
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, PIANO_IW_ISR_FIQ) == PIANO_IW_IRQ, "ISR_EL1.F is a pending interrupt");
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, 1u << 8) == PIANO_IW_CLEAR, "ISR_EL1.A (SError) is not a wake");
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, ~(uint64_t)0xc0) == PIANO_IW_CLEAR, "only I and F count");
	/* the incident's state: DISPATCHING, SIGPdeferred posted, the SGI pending at the interface */
	CHECK(piano_iw_gate(true, SIGP_DEFERRED, SIGP_DISABLED, PIANO_IW_ISR_IRQ) == PIANO_IW_DISPATCH,
	    "the dump's CPU 3 state is gated (dispatch first)");
	CHECK(piano_iw_gate(false, SIGP_DEFERRED, SIGP_DISABLED, PIANO_IW_ISR_IRQ) == PIANO_IW_SIGNAL, "signal before the interrupt");
	/* every combination: CLEAR exactly when nothing is pending */
	for (int ni = 0; ni < 2; ni++) {
		for (uint32_t sig = 0; sig < 4; sig++) {
			for (uint64_t isr = 0; isr < 0x200; isr += 0x40) {
				const uint32_t signal = (sig & 1 ? SIGP_DEFERRED : 0) | (sig & 2 ? SIGP_DISABLED : 0);
				const bool work = ni || (signal & SIGP_DEFERRED) || (isr & 0xc0);
				CHECK((piano_iw_gate(ni != 0, signal, SIGP_DISABLED, isr) != PIANO_IW_CLEAR) == work,
				    "gate ni=%d signal=%#x isr=%#llx", ni, signal, (unsigned long long)isr);
			}
		}
	}
	CHECK(PIANO_IW_REASONS == 4 && PIANO_IW_CLEAR == 0, "four gate answers, 0 clear");
}

/* 0150's ceiling, kept here as the reference the K-0160 hang was taken with: a deadline inside the ceiling, due or zero was left on
 * XNU's earlier arm */
static uint64_t
ceiling_0150(uint64_t now, uint64_t hw_deadline, uint64_t ceiling)
{
	return ceiling == 0 || hw_deadline <= now || hw_deadline - now <= ceiling ? 0 : ceiling;
}

static void
test_ceiling(void)
{
	const uint64_t now = MS(1000), c = MS(100), one = PIANO_IDLEWAKE_MIN_TICKS;
	CHECK(PIANO_IDLEWAKE_MIN_TICKS == 1u, "the shortest arm is one tick");
	CHECK(piano_iw_ceiling(now, now + MS(5000), 0, one) == 0, "no ceiling configured: the timer stays");
	CHECK(piano_iw_ceiling(now, now + MS(15), 0, one) == 0 && piano_iw_ceiling(now, now - 1, 0, one) == 0 &&
	    piano_iw_ceiling(now, 0, 0, one) == 0, "ceiling 0 is the off switch whatever the deadline");
	CHECK(piano_iw_ceiling(now, now + MS(5000), c, one) == c, "a deadline 5 s off is bounded at the ceiling");
	CHECK(piano_iw_ceiling(now, now + DEC_MAX, c, one) == c, "the idle CPU's longest decrementer is bounded");
	CHECK(piano_iw_ceiling(now, UINT64_MAX, c, one) == c, "EndOfAllTime is bounded");
	CHECK(piano_iw_ceiling(now, now + c + 1, c, one) == c, "a deadline just past the ceiling is bounded");
	/* k27 0162: a deadline inside the ceiling, due, past or absent is armed afresh, never left alone */
	CHECK(piano_iw_ceiling(now, now + c, c, one) == c, "a deadline exactly at the ceiling is armed at it");
	CHECK(piano_iw_ceiling(now, now + c - 1, c, one) == c - 1, "a deadline inside the ceiling is armed at itself");
	CHECK(piano_iw_ceiling(now, now + MS(15), c, one) == MS(15), "K-0160: a deadline 15 ms off is armed at 15 ms, not left alone");
	CHECK(piano_iw_ceiling(now, now + US(560), c, one) == US(560), "ret's shortest fit is armed at itself");
	CHECK(piano_iw_ceiling(now, now + 1, c, one) == 1, "a deadline one tick off is armed at one tick");
	CHECK(piano_iw_ceiling(now, now, c, one) == one, "a deadline due now is armed at one tick");
	CHECK(piano_iw_ceiling(now, now - 1, c, one) == one, "a deadline already past is armed at one tick (no wrap)");
	CHECK(piano_iw_ceiling(now, 1, c, one) == one, "a deadline long past is armed at one tick");
	CHECK(piano_iw_ceiling(now, 0, c, one) == c, "a zero deadline (none) is armed at the ceiling");
	CHECK(piano_iw_ceiling(0, 0, c, one) == c, "a zero deadline at time zero is armed at the ceiling");
	CHECK(piano_iw_ceiling(UINT64_MAX - 5, UINT64_MAX, c, one) == 5, "no overflow near the end of time");
	CHECK(piano_iw_ceiling(UINT64_MAX, 1, c, one) == one, "no wrap at the end of time");
	CHECK(piano_iw_ceiling(now, now - 1, c, 0) == 1 && piano_iw_ceiling(now, now, c, 0) == 1, "a zero min tick is taken as one");
	CHECK(piano_iw_ceiling(now, now + 3, c, 10) == 10 && piano_iw_ceiling(now, now - 3, c, 10) == 10, "the min tick is a floor");
	CHECK(piano_iw_ceiling(now, now - 3, 4, 10) == 4 && piano_iw_ceiling(now, 0, 4, 10) == 4, "never past the ceiling, min tick too");
	CHECK(piano_iw_ceiling(now, now + MS(15), 1, one) == 1, "a one-tick ceiling arms one tick");
	/* exhaustive over the deadline: min(c, max(1, d)), never 0, never past the deadline (when one is ahead) nor the ceiling */
	for (int64_t d = -(int64_t)MS(5); d < (int64_t)MS(300); d += (int64_t)US(997)) {
		const uint64_t a = piano_iw_ceiling(now, (uint64_t)((int64_t)now + d), c, one);
		const uint64_t want = d <= 0 ? one : (uint64_t)d < c ? (uint64_t)d : c;
		CHECK(a == want, "ceiling for deadline %+lld: %llu, want %llu", (long long)d, (unsigned long long)a, (unsigned long long)want);
		CHECK(a != 0 && a <= c && (d <= 0 || a <= (uint64_t)d), "the arm is bounded (deadline %+lld)", (long long)d);
		/* where 0150 armed, 0162 arms the same; where 0150 left the timer alone, 0162 arms */
		const uint64_t old = ceiling_0150(now, (uint64_t)((int64_t)now + d), c);
		CHECK(old == 0 || old == a, "0162 keeps 0150's arm for a far deadline (%+lld)", (long long)d);
	}
	for (uint64_t cm = 1; cm <= PIANO_IDLEWAKE_CEILING_MS_MAX; cm = cm * 7 + 3) {
		for (uint64_t d = 0; d <= MS(6000); d += MS(37)) {
			const uint64_t a = piano_iw_ceiling(now, now + d, MS(cm), one);
			CHECK(a == (d == 0 ? one : d < MS(cm) ? d : MS(cm)), "ceiling %llu ms, deadline +%llu", (unsigned long long)cm,
			    (unsigned long long)d);
			CHECK(a <= 0x7fffffffull, "the arm fits ml_set_decrementer's 32 bits (ceiling %llu ms)", (unsigned long long)cm);
		}
	}
	CHECK(piano_iw_ceiling_outcome(0, MS(500), true) == PIANO_IW_CEIL_NONE, "no ceiling armed: no outcome");
	CHECK(piano_iw_ceiling_outcome(c, c - 1, true) == PIANO_IW_CEIL_WOKEN, "back before the ceiling: a real wake");
	CHECK(piano_iw_ceiling_outcome(c, 0, false) == PIANO_IW_CEIL_WOKEN, "back at once: a real wake");
	CHECK(piano_iw_ceiling_outcome(c, c, false) == PIANO_IW_CEIL_EXPIRED, "at the ceiling, nothing waiting: expired");
	CHECK(piano_iw_ceiling_outcome(c, c + MS(3), false) == PIANO_IW_CEIL_EXPIRED, "after the ceiling, nothing waiting: expired");
	CHECK(piano_iw_ceiling_outcome(c, c, true) == PIANO_IW_CEIL_RESCUED, "at the ceiling with work waiting: rescued");
	CHECK(piano_iw_ceiling_outcome(c, MS(26548), true) == PIANO_IW_CEIL_RESCUED, "long past the ceiling with work: rescued");
	/* k27 0162: an arm inside the ceiling counts the same way */
	CHECK(piano_iw_ceiling_outcome(MS(15), MS(15), true) == PIANO_IW_CEIL_RESCUED, "K-0160: back at the 15 ms arm with work: rescued");
	CHECK(piano_iw_ceiling_outcome(MS(15), MS(15), false) == PIANO_IW_CEIL_EXPIRED, "back at the 15 ms arm, nothing waiting");
	CHECK(piano_iw_ceiling_outcome(MS(15), MS(2), true) == PIANO_IW_CEIL_WOKEN, "back before the 15 ms arm: a real wake");
	CHECK(piano_iw_ceiling_outcome(1, 1, true) == PIANO_IW_CEIL_RESCUED, "a one-tick arm taken with work: rescued");
}

static void
test_history(void)
{
	struct piano_iw_history h;
	memset(&h, 0, sizeof(h));
	CHECK(piano_iw_history_short(&h) == 0 && h.filled == 0, "empty history");
	for (uint32_t t = 0; t <= 9; t++) {
		CHECK(!piano_iw_bursty(&h, t), "an empty history is never bursty (threshold %u)", t);
	}
	for (int i = 0; i < 4; i++) {
		piano_iw_history_push(&h, US(100), RET_RES_E);
	}
	CHECK(piano_iw_history_short(&h) == 4 && h.filled == 4, "four short idles counted");
	CHECK(!piano_iw_bursty(&h, 5) && piano_iw_bursty(&h, 4) && piano_iw_bursty(&h, 1), "4 short: bursty at <= 4 only");
	piano_iw_history_push(&h, RET_RES_E, RET_RES_E);
	CHECK(piano_iw_history_short(&h) == 4, "an idle exactly the residency long is not short");
	piano_iw_history_push(&h, RET_RES_E - 1, RET_RES_E);
	CHECK(piano_iw_history_short(&h) == 5 && piano_iw_bursty(&h, 5), "one tick under the residency is short");
	for (int i = 0; i < 20; i++) {
		piano_iw_history_push(&h, US(50), RET_RES_P);
	}
	CHECK(h.filled == PIANO_IDLEWAKE_HISTORY && piano_iw_history_short(&h) == 8, "the history keeps the last 8 only");
	CHECK(piano_iw_bursty(&h, 8) && !piano_iw_bursty(&h, 9) && !piano_iw_bursty(&h, 0), "threshold 0 and over 8 are off");
	/* recovery: from all-short, threshold 5 lets ret back after 4 long idles (8 - 5 + 1) */
	int long_ones = 0;
	while (piano_iw_bursty(&h, 5)) {
		piano_iw_history_push(&h, MS(5), RET_RES_E);
		long_ones++;
	}
	CHECK(long_ones == 4, "4 long idles end the burst (%d)", long_ones);
	/* exhaustive: every history byte, every threshold */
	for (unsigned bits = 0; bits < 256; bits++) {
		struct piano_iw_history x = { (uint8_t)bits, PIANO_IDLEWAKE_HISTORY };
		unsigned pop = 0;
		for (unsigned b = bits; b; b >>= 1) {
			pop += b & 1;
		}
		CHECK(piano_iw_history_short(&x) == pop, "popcount of %#x", bits);
		for (uint32_t t = 0; t <= 9; t++) {
			CHECK(piano_iw_bursty(&x, t) == (t >= 1 && t <= 8 && pop >= t), "bursty %#x at %u", bits, t);
		}
	}
	/* the push shifts the newest into bit 0 and drops bit 7 */
	struct piano_iw_history y = { 0x80, 8 };
	piano_iw_history_push(&y, MS(1), RET_RES_E);
	CHECK(y.short_bits == 0x00, "the oldest short idle falls out (%#x)", y.short_bits);
	piano_iw_history_push(&y, 0, RET_RES_E);
	CHECK(y.short_bits == 0x01, "the newest short idle is bit 0 (%#x)", y.short_bits);
}

static void
test_levels(void)
{
	for (uint32_t mode = 0; mode < 8; mode++) {
		for (int max = 0; max <= 3; max++) {
			CHECK(piano_iw_max_level(max, mode, false) == max, "not bursty: the level stays (mode %u max %d)", mode, max);
			CHECK(piano_iw_max_level(max, mode, true) == ((mode & PIANO_IDLEWAKE_BURST) ? 0 : max),
			    "bursty: WFI only with the burst bit (mode %u max %d)", mode, max);
			for (int gate = 0; gate < PIANO_IW_REASONS; gate++) {
				const int want = (mode & PIANO_IDLEWAKE_GATE) && gate != PIANO_IW_CLEAR ? 0 : max;
				CHECK(piano_iw_gated_level(max, mode, gate) == want, "gated level mode %u max %d gate %d", mode, max, gate);
			}
		}
	}
	CHECK(piano_iw_max_level(-1, 7, true) == -1, "a negative level is not raised");
}

/*
 * The incident model. One idle entry of CPU 3 at t=0 with the scheduler's dispatch of a thread to it racing the entry: the dispatch
 * (state DISPATCHING, SIGPdeferred, then the SGI) lands at DISPATCH_AT relative to the gate's reading (negative: before it). The
 * hypervisor model: a CPU_SUSPEND entered while the SGI is pending, or that the SGI reaches, loses that wake; the guard's later nop
 * SGIs coalesce into it; only the virtual timer ends it. WFI wakes on the pending SGI. Returns how long the thread waited for the CPU.
 * RTC_POP is XNU's deadline relative to the entry (0: none). STALE_ARM_WAKES: XNU's own earlier decrementer arm ends the
 * CPU_SUSPEND (the 3.6.22 model); false is the K-0160 model, where only a comparator written right before the SMC does, and
 * a CPU_SUSPEND left on the earlier arm waits forever (NEVER). CEIL picks the ceiling function: 0162's (the header) or 0150's.
 */
#define NEVER   UINT64_MAX

static uint64_t
incident_with(uint32_t mode, uint64_t ceiling_ms, int64_t dispatch_at, uint64_t rtc_pop, bool stale_arm_wakes, bool ceil_0150)
{
	const uint64_t ceiling = ceiling_ms ? MS(ceiling_ms) : 0;
	const bool dispatched = dispatch_at <= 0;   /* already visible to the gate */
	int level = piano_iw_max_level(1, mode, false);
	const int gate = (mode & PIANO_IDLEWAKE_GATE) ? piano_iw_gate(dispatched, dispatched ? SIGP_DEFERRED : 0, SIGP_DISABLED,
	    dispatched ? PIANO_IW_ISR_IRQ : 0) : PIANO_IW_CLEAR;
	level = piano_iw_gated_level(level, mode, gate);
	if (level == 0) {
		return US(2);   /* WFI: back as soon as the SGI is pending */
	}
	const uint64_t armed = !(mode & PIANO_IDLEWAKE_CEILING) ? 0 :
	    ceil_0150 ? ceiling_0150(0, rtc_pop, ceiling) : piano_iw_ceiling(0, rtc_pop, ceiling, PIANO_IDLEWAKE_MIN_TICKS);
	/* the wake lost, the timer is the only way back: the fresh arm, else XNU's earlier one (if that one wakes at all) */
	const uint64_t xnu_pop = rtc_pop ? rtc_pop : DEC_MAX;
	const uint64_t timer = armed ? armed : stale_arm_wakes ? xnu_pop : NEVER;
	if (timer == NEVER) {
		return NEVER;
	}
	const uint64_t from = dispatch_at > 0 ? (uint64_t)dispatch_at : 0;
	const int outcome = piano_iw_ceiling_outcome(armed, timer, true);
	CHECK(armed == 0 || outcome == PIANO_IW_CEIL_RESCUED, "a ceiling that ends a lost wake counts as a rescue");
	return timer > from ? timer - from : 0;
}

static uint64_t
incident(uint32_t mode, uint64_t ceiling_ms, int64_t dispatch_at, uint64_t rtc_pop)
{
	return incident_with(mode, ceiling_ms, dispatch_at, rtc_pop, true, false);
}

/* The K-0160 model: XNU's earlier arm does not wake the retained core */
static uint64_t
incident_k0160(uint32_t mode, uint64_t ceiling_ms, int64_t dispatch_at, uint64_t rtc_pop, bool ceil_0150)
{
	return incident_with(mode, ceiling_ms, dispatch_at, rtc_pop, false, ceil_0150);
}

static void
test_incident(void)
{
	const uint64_t idle_cpu_pop = DEC_MAX;   /* an idle CPU with no timer: XNU's longest decrementer */
	/* 0061-0141 (no guard): the dispatched thread waits for the CPU's own timer, past the boot guard's reset */
	CHECK(incident(0, 0, -1, idle_cpu_pop) > MS(GUARD_TICKS_MS), "pre-0150: the lost wake outlives the guard's two ticks");
	CHECK(incident(0, 0, US(3), idle_cpu_pop) > MS(GUARD_TICKS_MS), "pre-0150: a wake racing the SMC is lost too");
	/* the gate alone: a dispatch visible before the SMC never reaches CPU_SUSPEND */
	CHECK(incident(PIANO_IDLEWAKE_GATE, 0, -1, idle_cpu_pop) <= US(2), "the gate sends the dispatched CPU to WFI");
	/* the gate cannot see a dispatch after its reading: only the ceiling bounds that one */
	CHECK(incident(PIANO_IDLEWAKE_GATE, 100, US(3), idle_cpu_pop) > MS(GUARD_TICKS_MS), "the gate alone does not bound a later race");
	CHECK(incident(PIANO_IDLEWAKE_GATE | PIANO_IDLEWAKE_CEILING, 100, US(3), idle_cpu_pop) <= MS(100), "the ceiling bounds it");
	CHECK(incident(PIANO_IDLEWAKE_CEILING, 100, -1, idle_cpu_pop) <= MS(100), "the ceiling alone bounds the incident");
	/* the default: bounded in every race position and every ceiling the sysctl takes */
	for (int64_t at = -(int64_t)US(50); at <= (int64_t)US(50); at += (int64_t)US(1)) {
		for (uint64_t c = 1; c <= PIANO_IDLEWAKE_CEILING_MS_MAX; c = c * 3 + 1) {
			const uint64_t waited = incident(PIANO_IDLEWAKE_DEFAULT, c, at, idle_cpu_pop);
			CHECK(waited <= MS(c), "default guard, dispatch at %lld, ceiling %llu ms: waited %llu", (long long)at,
			    (unsigned long long)c, (unsigned long long)waited);
			CHECK(waited < MS(GUARD_TICKS_MS / 2), "default guard ends within one guard tick");
		}
	}
	/* a near timer: armed afresh at itself (0162), the CPU back by then */
	CHECK(incident(PIANO_IDLEWAKE_DEFAULT, 100, US(3), MS(4)) <= MS(4), "a CPU whose timer is 4 ms off is back by then");
}

/*
 * pad2, Step 3.6.26, K-0160: CPU 3 entered ret at 29.377 s with its deadline 15 ms off; the dispatch and SIGPdeferred landed after
 * the gate's CLEAR reading (no IPI: the deferral); the earlier decrementer arm never woke the retained core. 0150's ceiling left
 * that entry alone and the CPU waited past the boot guard's two ticks; 0162 arms it at 15 ms.
 */
static void
test_k0160(void)
{
	const int64_t after_gate = (int64_t)US(3);
	const uint64_t pop = MS(15);
	/* the gate reads CLEAR: the race lands after it */
	CHECK(piano_iw_gate(false, 0, SIGP_DISABLED, 0) == PIANO_IW_CLEAR, "K-0160: the gate's reading was CLEAR");
	CHECK(piano_iw_gate(true, SIGP_DEFERRED, SIGP_DISABLED, 0) == PIANO_IW_DISPATCH, "K-0160: the dump's state, read later, is work");
	/* 0150: left alone, the CPU never comes back (the reset at the guard's second tick) */
	CHECK(ceiling_0150(0, pop, MS(100)) == 0, "0150 left a 15 ms deadline on XNU's earlier arm");
	CHECK(incident_k0160(PIANO_IDLEWAKE_DEFAULT, 100, after_gate, pop, true) > MS(GUARD_TICKS_MS),
	    "0150 under the K-0160 model: the lost wake outlives the guard's two ticks");
	/* 0162: armed at 15 ms, back by then, counted as a rescue */
	CHECK(piano_iw_ceiling(0, pop, MS(100), PIANO_IDLEWAKE_MIN_TICKS) == MS(15), "0162 arms the 15 ms deadline at 15 ms");
	const uint64_t waited = incident_k0160(PIANO_IDLEWAKE_DEFAULT, 100, after_gate, pop, false);
	CHECK(waited <= MS(15) && waited + (uint64_t)after_gate == MS(15), "0162 under the K-0160 model: back at 15 ms (%llu)",
	    (unsigned long long)waited);
	CHECK(piano_iw_ceiling_outcome(MS(15), MS(15), true) == PIANO_IW_CEIL_RESCUED, "the K-0160 return counts as a rescue");
	/* the same race with the deadline due or past: one tick; absent: the ceiling */
	CHECK(incident_k0160(PIANO_IDLEWAKE_DEFAULT, 100, 0 + 1, 0, false) <= MS(100), "no deadline: back at the ceiling");
	CHECK(piano_iw_ceiling(MS(29377), MS(29377), MS(100), PIANO_IDLEWAKE_MIN_TICKS) == 1, "a deadline due at entry: one tick");
	CHECK(piano_iw_ceiling(MS(29377), MS(29376), MS(100), PIANO_IDLEWAKE_MIN_TICKS) == 1, "a deadline 1 ms past: one tick");
	CHECK(incident_k0160(PIANO_IDLEWAKE_CEILING, 100, -1, pop, false) <= pop, "the ceiling alone bounds it too");
	/* the gate and burst do not cover it: without the ceiling bit the K-0160 entry is unbounded */
	CHECK(incident_k0160(PIANO_IDLEWAKE_GATE | PIANO_IDLEWAKE_BURST, 100, after_gate, pop, false) == NEVER,
	    "gate and burst alone: the K-0160 entry never comes back");
	CHECK(incident_k0160(PIANO_IDLEWAKE_DEFAULT, 0, after_gate, pop, false) == NEVER, "ceiling 0 (the off switch): unbounded");
	/* every deadline from 2 ms past to 6 s ahead, every race position after the gate, every ceiling the sysctl takes:
	 * back within min(deadline, ceiling), and 0150 strands exactly the entries whose deadline was inside the ceiling */
	for (uint64_t c = 1; c <= PIANO_IDLEWAKE_CEILING_MS_MAX; c = c * 4 + 1) {
		for (int64_t d = -(int64_t)MS(2); d <= (int64_t)MS(6000); d += (int64_t)MS(7) + 13) {
			const uint64_t rtc = d <= 0 ? 0 : (uint64_t)d;   /* relative to entry: <= 0 is due or past (rtc 0: absent) */
			for (int64_t at = 1; at <= (int64_t)US(40); at += (int64_t)US(13)) {
				const uint64_t w162 = incident_k0160(PIANO_IDLEWAKE_DEFAULT, c, at, rtc, false);
				const uint64_t bound = rtc == 0 ? MS(c) : rtc < MS(c) ? rtc : MS(c);
				CHECK(w162 != NEVER && w162 <= bound, "0162 K-0160 ceiling %llu deadline %+lld at %lld: %llu > %llu",
				    (unsigned long long)c, (long long)d, (long long)at, (unsigned long long)w162, (unsigned long long)bound);
				CHECK(w162 < MS(GUARD_TICKS_MS / 2), "0162 ends within one guard tick");
				const uint64_t w150 = incident_k0160(PIANO_IDLEWAKE_DEFAULT, c, at, rtc, true);
				CHECK((w150 == NEVER) == (rtc <= MS(c)), "0150 strands exactly the deadlines inside the ceiling (%+lld, %llu ms)",
				    (long long)d, (unsigned long long)c);
			}
		}
	}
}

/* The burst hysteresis on a fork-join pattern: workers woken every 150 us use WFI after 5 such idles; ret comes back after 4 long
 * idles; with the burst bit off they stay in ret (the 0061 choice, which only looks at the next timer). */
static void
test_fork_join(void)
{
	struct piano_iw_history h;
	memset(&h, 0, sizeof(h));
	int ret_entries = 0, wfi_entries = 0;
	for (int i = 0; i < 1000; i++) {
		const int max = piano_iw_max_level(1, PIANO_IDLEWAKE_DEFAULT, piano_iw_bursty(&h, PIANO_IDLEWAKE_BURST_DEFAULT));
		if (max > 0) {
			ret_entries++;
		} else {
			wfi_entries++;
		}
		piano_iw_history_push(&h, US(150), RET_RES_E);
	}
	CHECK(ret_entries == 5 && wfi_entries == 995, "fork-join: 5 ret entries, then WFI (%d / %d)", ret_entries, wfi_entries);
	memset(&h, 0, sizeof(h));
	ret_entries = 0;
	for (int i = 0; i < 1000; i++) {
		if (piano_iw_max_level(1, PIANO_IDLEWAKE_GATE | PIANO_IDLEWAKE_CEILING, piano_iw_bursty(&h, 5)) > 0) {
			ret_entries++;
		}
		piano_iw_history_push(&h, US(150), RET_RES_E);
	}
	CHECK(ret_entries == 1000, "burst bit off: every idle may use ret (%d)", ret_entries);
	/* idle desktop: long idles never trip it */
	memset(&h, 0, sizeof(h));
	ret_entries = 0;
	for (int i = 0; i < 1000; i++) {
		if (piano_iw_max_level(1, PIANO_IDLEWAKE_DEFAULT, piano_iw_bursty(&h, 5)) > 0) {
			ret_entries++;
		}
		piano_iw_history_push(&h, (i % 7 == 0) ? US(200) : MS(8), RET_RES_E);
	}
	CHECK(ret_entries == 1000, "long idles with a short one now and then stay in ret (%d)", ret_entries);
}

int
main(void)
{
	test_settings();
	test_gate();
	test_ceiling();
	test_history();
	test_levels();
	test_incident();
	test_k0160();
	test_fork_join();
	printf("piano_cpuidle_wake_policy: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
