// SPDX-License-Identifier: BSD-2-Clause-Patent
/* k27 0184. A first cause may be older than the trail and terminal site. */
#ifndef PIANO_HALT_CAUSE_POLICY_H
#define PIANO_HALT_CAUSE_POLICY_H

#include "piano_halt_record.h"

enum {
	PHC_NONE = 0,
	/* A reset between replacing the last legacy event and publishing v2 must
	 * still see a panic there as a panic. All other causes are outside the
	 * event alphabet and can be inferred again from the site or holders. */
	PHC_PANIC = PH_PANIC,
	PHC_GUARD = 0x40, PHC_NO_EXEC = 0x48, PHC_UNCLEAN = 0x49,
	PHC_DEBUG = 0x50, PHC_STACKSHOT = 0x60, PHC_UNKNOWN = 8, PHC_RESUME = 9,
	PHC_SITE = 0x80
};

static inline uint8_t
piano_guard_cause(int cpu)
{
	return (unsigned)cpu < 8 ? (uint8_t)(PHC_GUARD + cpu) : PHC_SITE + PR_GUARD_CPU;
}

static inline uint8_t
piano_debug_cause(bool stackshot, bool resume, int cpu)
{
	return (uint8_t)((stackshot ? PHC_STACKSHOT : PHC_DEBUG) +
	       (resume ? PHC_RESUME : (unsigned)cpu < 8 ? cpu : PHC_UNKNOWN));
}

static inline bool
piano_emergency_site(unsigned s)
{
	return s == PR_GUARD_CPU || s == PR_GUARD_EXEC || s == PR_GUARD_TEST ||
	       (s >= PR_PANIC_PE_RESET && s <= PR_PANIC_FALLBACK_OFF) ||
	       (s > PR_GPU_OFF && s <= PR_GPU_OFF + 6) ||
	       (s > PR_GPU_RESET && s <= PR_GPU_RESET + 6);
}

/* Called only on an owned record. Never infer from a partially erased trail. */
static inline uint8_t
piano_previous_cause(const uint8_t *r)
{
	if (r[1] == PH_VERSION && r[PH_CAUSE]) return r[PH_CAUSE];
	if (r[0] != PH_MAGIC) return PHC_NONE;
	if (piano_emergency_site(r[PH_SITE])) return PHC_SITE + r[PH_SITE];
	bool final = false;
	for (unsigned i = PH_FIRST_EVENT; i <= piano_record_end(r) && r[i]; ++i) {
		if (r[i] == PH_PANIC || r[i] == PH_USB_PANIC || r[i] == PH_TIMEOUT) return PHC_PANIC;
		if (r[i] == PH_FINAL) final = true;
	}
	return !final && r[PH_SITE] == PR_NONE && r[PH_WDT] && r[PH_WDT] < 8 ? PHC_UNCLEAN : PHC_NONE;
}

static inline const char *
piano_cause_name(unsigned c, char *buf, unsigned size)
{
	if (c == PHC_NONE) return "none";
	if (c == PHC_UNCLEAN) return "unclean, no recorded resetter";
	if (c == PHC_PANIC) return "panic";
	if (c == PHC_NO_EXEC) return "guard-no-exec";
	if (c >= PHC_SITE && piano_emergency_site(c - PHC_SITE)) return piano_site_name(c - PHC_SITE);
	if (c >= PHC_GUARD && c < PHC_GUARD + 8) {
		snprintf(buf, size, "guard-stuck-CPU%u", c - PHC_GUARD);
		return buf;
	}
	unsigned base = c >= PHC_STACKSHOT ? PHC_STACKSHOT : PHC_DEBUG;
	if (c < base || c > base + PHC_RESUME) return "unavailable";
	const char *who = base == PHC_STACKSHOT ? "stackshot" : "debugger";
	if (c == base + PHC_RESUME) snprintf(buf, size, "%s-resume-timeout", who);
	else if (c == base + PHC_UNKNOWN) snprintf(buf, size, "%s-stop-timeout-unknown", who);
	else snprintf(buf, size, "%s-stop-timeout-CPU%u", who, c - base);
	return buf;
}
#endif
