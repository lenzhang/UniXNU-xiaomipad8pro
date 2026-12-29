/*
 * piano (k27 0212): the handoff of XNU's kernel progress meter (osfmk/console/video_console.c) to the userspace boot progress
 * UI. Installer Progress and loginwindow read kern.progressmeter once (sysctl_progressmeter -> sysctl_io_number) and use the
 * value as their starting percentage: LoginProgress -[startingPercentage] computes value * (1 / 1024) * 100, and its stages
 * scale over the remaining range. The kernel meter used to keep advancing on the framebuffer after that read, while the
 * readers' starting value was already fixed: measured on pad1 Boot 1 (2026-12-28, W-257), the bar fell from 27 % to 7 % at
 * the WindowServer handoff (kernel +5 s). The reader's value latches the meter at the value read; the kernel steps no further,
 * and a later user-meter write may not go below the latched value. Both sides of the handoff are therefore monotonic.
 *
 * The host test (UniXNU-piano tooling/k27/piano-pm/test_piano_progress_handoff.c) compiles this file.
 */
#ifndef PIANO_PROGRESS_HANDOFF_H
#define PIANO_PROGRESS_HANDOFF_H

#include <stdint.h>

/* kProgressMeterMax in video_console.c: 0 .. 1024 is the meter's full scale, and userland's percentage is value * 100 / 1024. */
#define PIANO_PROGRESS_METER_MAX 1024u

typedef struct {
	uint32_t handed_off;   /* the value a reader took as its starting point (0 until latched) */
	uint8_t latched;       /* a reader has taken handed_off; the kernel meter stays there */
} PianoProgressHandoff;

/* The kernel meter's next displayed value. Before a reader latches it, the step stands; after, it stays at the handed-off value. */
static inline uint32_t
piano_progress_kernel_step(PianoProgressHandoff *h, uint32_t next)
{
	if (h->latched) {
		return h->handed_off;
	}
	return next;
}

/* A reader of kern.progressmeter: the first read latches the current kernel value as handed_off; every read returns it. */
static inline uint32_t
piano_progress_latch(PianoProgressHandoff *h, uint32_t current)
{
	if (!h->latched) {
		h->handed_off = current;
		h->latched = 1;
	}
	return h->handed_off;
}

/* A value a later user-meter write may not undercut: max(handed_off, value). */
static inline uint32_t
piano_progress_never_below(const PianoProgressHandoff *h, uint32_t value)
{
	if (h->latched && value < h->handed_off) {
		return h->handed_off;
	}
	return value;
}

/* The userspace bar: it starts at handed_off (not 0) and lays stage (0 .. PIANO_PROGRESS_METER_MAX) over the remainder. */
static inline uint32_t
piano_progress_user_value(const PianoProgressHandoff *h, uint32_t stage)
{
	const uint32_t start = h->handed_off > PIANO_PROGRESS_METER_MAX ? PIANO_PROGRESS_METER_MAX : h->handed_off;
	if (stage > PIANO_PROGRESS_METER_MAX) {
		stage = PIANO_PROGRESS_METER_MAX;
	}
	return start + (uint32_t)(((uint64_t)(PIANO_PROGRESS_METER_MAX - start) * stage) / PIANO_PROGRESS_METER_MAX);
}

#endif /* PIANO_PROGRESS_HANDOFF_H */
