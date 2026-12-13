/*
 * piano (k27 0150): the decisions that keep piano-cpuidle's PSCI CPU_SUSPEND from losing a wake under Gunyah, as plain inline C so
 * that they are host-tested (UniXNU-piano tooling/k27/piano-pm: this file byte for byte, and test_piano_cpuidle_wake_policy.c). No
 * kernel headers.
 *
 * XNU's idle loop was written for WFI: processor_idle() checks the processor state once, then machine_idle() -> cpu_idle() runs with
 * interrupts masked and relies on WFI returning at once when a wake IPI is already pending or arrives. k27 0061 puts a PSCI
 * CPU_SUSPEND (ret, power_state 0x4) in that WFI's place. On pad2 (Step 3.6.22, boot 2, 2026-12-12) CPU 3 entered ret 26548 ms
 * before the boot guard's reset and never came back: its processor was DISPATCHING (a thread had been handed to it), its cpu_signal
 * held SIGPdeferred (the scheduler's wake IPI), the guard's nop IPIs reached it twice, and it took no interrupt at all. So a wake that
 * a WFI would have taken was lost inside the hypervisor's CPU_SUSPEND path. Three things, each its own bit of
 * machdep.piano_cpuidle_wake (boot argument piano-cpuidle-wake, all three by default):
 *
 *   GATE     right before the SMC, with interrupts masked: work already handed to this CPU (its processor no longer idle), a signal
 *            already posted in its cpu_signal, or an interrupt already pending at its GIC CPU interface (ISR_EL1.I/F: what would end
 *            a WFI) sends it to WFI instead: WFI returns at once for those, which is the semantics the idle loop was built on.
 *   CEILING  a CPU_SUSPEND never waits longer than piano-cpuidle-ceiling-ms (100 ms) for its wake: right before the SMC the
 *            virtual timer is armed for this one entry at the ceiling, or at the CPU's next deadline when that comes sooner (XNU's
 *            timer_intr takes such an early pop and re-arms the real deadline). A wake lost inside CPU_SUSPEND then costs at most
 *            the ceiling instead of the boot. k27 0162: every entry arms it, a deadline already inside the ceiling, due or
 *            absent included. On pad2 (K-0160, 2026-12-13) CPU 3's dispatch raced the gate's reading (state DISPATCHING,
 *            SIGPdeferred posted with no IPI) while its deadline was inside the ceiling; 0150 left XNU's earlier arm alone and
 *            that arm never woke the retained core (its timer count frozen 21.4 s, the boot guard's reset). A comparator written
 *            right before the SMC is the only timer a CPU_SUSPEND counts on.
 *   BURST    ret only pays when the CPU stays idle for its min-residency (560 us E, 686 us P); a CPU woken again and again sooner
 *            (fork-join barriers, a dispatch storm) pays ret's 129-130 us exit on every wake. While at least
 *            piano-cpuidle-burst (5) of its last 8 idles were shorter than ret's residency, it idles in WFI.
 *
 * Times are in the caller's unit (mach absolute time in the kernel).
 */
#ifndef PIANO_CPUIDLE_WAKE_POLICY_H
#define PIANO_CPUIDLE_WAKE_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#define PIANO_IDLEWAKE_GATE         0x1u    /* re-check pending work right before CPU_SUSPEND */
#define PIANO_IDLEWAKE_CEILING      0x2u    /* bound a CPU_SUSPEND with the virtual timer */
#define PIANO_IDLEWAKE_BURST        0x4u    /* WFI while the recent idles were shorter than ret's residency */
#define PIANO_IDLEWAKE_ALL          (PIANO_IDLEWAKE_GATE | PIANO_IDLEWAKE_CEILING | PIANO_IDLEWAKE_BURST)
#define PIANO_IDLEWAKE_DEFAULT      PIANO_IDLEWAKE_ALL

#define PIANO_IDLEWAKE_CEILING_MS_DEFAULT   100u
#define PIANO_IDLEWAKE_CEILING_MS_MAX       5000u   /* half the boot guard's 10 s tick */
#define PIANO_IDLEWAKE_HISTORY              8u      /* idles remembered per CPU */
#define PIANO_IDLEWAKE_BURST_DEFAULT        5u      /* of the last 8 shorter than ret's residency: WFI */
#define PIANO_IDLEWAKE_MIN_TICKS            1u      /* k27 0162: the shortest ceiling armed (a deadline due or past) */

/* piano_iw_gate's answers (the reason a CPU_SUSPEND became a WFI) */
#define PIANO_IW_CLEAR      0   /* nothing pending: CPU_SUSPEND may go */
#define PIANO_IW_DISPATCH   1   /* the processor is no longer idle: a thread was handed to it */
#define PIANO_IW_SIGNAL     2   /* a cpu_signal bit is posted (its IPI is pending or on its way) */
#define PIANO_IW_IRQ        3   /* an interrupt is pending at the CPU interface */
#define PIANO_IW_REASONS    4

#define PIANO_IW_ISR_IRQ        (1u << 7)   /* ISR_EL1.I: an IRQ (a virtual one under HCR_EL2.IMO) is pending */
#define PIANO_IW_ISR_FIQ        (1u << 6)   /* ISR_EL1.F */

/* The boot argument / sysctl value: only the known bits. */
static inline uint32_t
piano_iw_mode(uint32_t requested)
{
	return requested & PIANO_IDLEWAKE_ALL;
}

/* piano-cpuidle-ceiling-ms / machdep.piano_cpuidle_ceiling_ms: 0 (no ceiling) or 1..PIANO_IDLEWAKE_CEILING_MS_MAX; else -1 (refused). */
static inline int64_t
piano_iw_ceiling_ms(uint64_t requested)
{
	return requested <= PIANO_IDLEWAKE_CEILING_MS_MAX ? (int64_t)requested : -1;
}

/* piano-cpuidle-burst / machdep.piano_cpuidle_burst: 0 (off) or 1..PIANO_IDLEWAKE_HISTORY; else -1 (refused). */
static inline int64_t
piano_iw_burst(uint64_t requested)
{
	return requested <= PIANO_IDLEWAKE_HISTORY ? (int64_t)requested : -1;
}

/*
 * The gate, with interrupts masked right before CPU_SUSPEND. NOT_IDLE: the processor's state is not PROCESSOR_IDLE; SIGNAL the CPU's
 * cpu_signal, SIGP_DISABLED its disabled bit (not work); ISR ISR_EL1 (with HCR_EL2.IMO set, I is a virtual IRQ the GIC's virtual CPU
 * interface signals: pending, enabled, above the priority mask; no ICC register is read, none of them can trap).
 */
static inline int
piano_iw_gate(bool not_idle, uint32_t signal, uint32_t sigp_disabled, uint64_t isr)
{
	if (not_idle) {
		return PIANO_IW_DISPATCH;
	}
	if ((signal & ~sigp_disabled) != 0) {
		return PIANO_IW_SIGNAL;
	}
	if ((isr & (PIANO_IW_ISR_IRQ | PIANO_IW_ISR_FIQ)) != 0) {
		return PIANO_IW_IRQ;
	}
	return PIANO_IW_CLEAR;
}

/*
 * The ceiling for one CPU_SUSPEND (k27 0162): the interval to arm the virtual timer with right before the SMC, 0 only when no
 * ceiling is configured (CEILING 0, the off switch). HW_DEADLINE is when XNU's timer fires now (cpu_idle_pop when armed early for
 * the idle latency, else rtcPop; 0: none); MIN_TICK the shortest interval (0 is taken as 1). Always
 * min(CEILING, max(MIN_TICK, HW_DEADLINE - NOW)): a deadline inside the ceiling is armed afresh at itself, one due or past at
 * MIN_TICK (a new comparator edge at once), a zero one at the ceiling. Never past the deadline, never past the ceiling.
 */
static inline uint64_t
piano_iw_ceiling(uint64_t now, uint64_t hw_deadline, uint64_t ceiling, uint64_t min_tick)
{
	if (ceiling == 0) {
		return 0;
	}
	const uint64_t shortest = min_tick != 0 ? min_tick : 1u;
	uint64_t interval = hw_deadline == 0 ? ceiling : hw_deadline > now ? hw_deadline - now : shortest;
	if (interval < shortest) {
		interval = shortest;
	}
	return interval < ceiling ? interval : ceiling;
}

/* What one bounded CPU_SUSPEND came back from */
#define PIANO_IW_CEIL_NONE      0   /* no ceiling armed */
#define PIANO_IW_CEIL_WOKEN     1   /* back before the ceiling: a real wake */
#define PIANO_IW_CEIL_EXPIRED   2   /* the armed timer ended it with nothing waiting (the ceiling, or since k27 0162 also the CPU's
                                     * own deadline armed afresh): the pop was taken */
#define PIANO_IW_CEIL_RESCUED   3   /* the ceiling ended it with work waiting (a dispatch or a posted signal): a lost wake rescued */

static inline int
piano_iw_ceiling_outcome(uint64_t armed, uint64_t slept, bool work_waiting)
{
	if (armed == 0) {
		return PIANO_IW_CEIL_NONE;
	}
	if (slept < armed) {
		return PIANO_IW_CEIL_WOKEN;
	}
	return work_waiting ? PIANO_IW_CEIL_RESCUED : PIANO_IW_CEIL_EXPIRED;
}

/* The idle history of one CPU: bit i set = the idle i+1 entries ago was shorter than ret's residency. */
struct piano_iw_history {
	uint8_t short_bits;
	uint8_t filled;     /* idles recorded, at most PIANO_IDLEWAKE_HISTORY */
};

static inline void
piano_iw_history_push(struct piano_iw_history *h, uint64_t idle, uint64_t residency)
{
	h->short_bits = (uint8_t)((uint8_t)(h->short_bits << 1) | (idle < residency ? 1u : 0u));
	if (h->filled < PIANO_IDLEWAKE_HISTORY) {
		h->filled++;
	}
}

static inline unsigned
piano_iw_history_short(const struct piano_iw_history *h)
{
	unsigned n = 0;
	for (uint8_t bits = h->short_bits; bits != 0; bits &= (uint8_t)(bits - 1)) {
		n++;
	}
	return n;
}

/* Bursty: THRESHOLD (1..8; 0 off) or more of the remembered idles were short. */
static inline bool
piano_iw_bursty(const struct piano_iw_history *h, uint32_t threshold)
{
	return threshold != 0 && threshold <= PIANO_IDLEWAKE_HISTORY && piano_iw_history_short(h) >= threshold;
}

/* The level allowed for this idle (before the state choice): MAX, or 0 (WFI) when BURST is on and the CPU is bursty. */
static inline int
piano_iw_max_level(int max, uint32_t mode, bool bursty)
{
	return (mode & PIANO_IDLEWAKE_BURST) != 0 && bursty && max > 0 ? 0 : max;
}

/* The level to enter after the state choice picked LEVEL: 0 (WFI) when GATE is on and the gate found work. */
static inline int
piano_iw_gated_level(int level, uint32_t mode, int gate)
{
	return (mode & PIANO_IDLEWAKE_GATE) != 0 && gate != PIANO_IW_CLEAR && level > 0 ? 0 : level;
}

#endif /* PIANO_CPUIDLE_WAKE_POLICY_H */
