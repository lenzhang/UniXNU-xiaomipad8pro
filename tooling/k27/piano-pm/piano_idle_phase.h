// SPDX-License-Identifier: BSD-2-Clause-Patent
/* k27 0185. Only the local CPU publishes. The guard never waits for a writer. */
#ifndef PIANO_IDLE_PHASE_H
#define PIANO_IDLE_PHASE_H

#include <stdbool.h>
#include <stdint.h>

enum piano_idle_phase { PI_NONE, PI_UPDATING, PI_ENTRY, PI_WFI, PI_CALL, PI_RETURN, PI_ERROR_WFI };

struct piano_idle_stamp {
	int64_t rc;
	uint32_t seq;
	uint8_t phase, ctl;
	bool sleep, armed;
} __attribute__((aligned(64)));

static inline void
piano_idle_publish(struct piano_idle_stamp *s, enum piano_idle_phase phase, int64_t rc)
{
	if (!s) return;
	if (phase == PI_RETURN) s->rc = rc;
	__atomic_store_n(&s->phase, (uint8_t)phase, __ATOMIC_RELEASE);
}

static inline void
piano_idle_format_phase(char *buf, unsigned size, int cpu, const struct piano_idle_stamp *s)
{
	unsigned phase = __atomic_load_n(&s->phase, __ATOMIC_ACQUIRE);
	static const char *const names[] = {"never", "updating", "entry", "WFI", "before-CPU_SUSPEND", "returned", "error-WFI"};
	char result[32] = "";
	if (phase == PI_RETURN || phase == PI_ERROR_WFI)
		snprintf(result, sizeof(result), " rc=%lld", (long long)s->rc);
	/* CNTV_CTL_EL0.ENABLE and IMASK describe delivery independently of a fresh arm. */
	snprintf(buf, size, "piano-boot-guard: dump: cpu %d HUNG: %s seq=%u phase=%s%s timer-armed=%s cntv=%s",
	    cpu, s->sleep ? "sleep" : "idle", s->seq, names[phase], result,
	    phase <= PI_ENTRY ? "?" : s->armed ? "yes" : "no",
	    phase <= PI_ENTRY ? "?" : (s->ctl & 2) ? "masked" : (s->ctl & 1) ? "enabled" : "off");
}
#endif
