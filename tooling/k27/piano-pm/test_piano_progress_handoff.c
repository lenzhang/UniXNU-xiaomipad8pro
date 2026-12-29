/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of k27 0212's piano_progress_handoff.h: the kernel progress meter (vc_progressmeter) latches at the value a
 * userspace reader took from kern.progressmeter, so the bar cannot step back across the kernel -> WindowServer handoff.
 * The old path, without the latch, advances past the reader's value and reproduces pad1 Boot 1's 27 % -> 7 % step.
 */
#include <stdint.h>
#include <stdio.h>
#include "piano_progress_handoff.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* The kernel meter's value (0 .. 1024) on pad1's fast boot: about 7 % when the boot progress UI first reads it, about 27 %
 * when WindowServer's first frame takes the panel (kernel +5 s). The old task kept drawing from the first to the second. */
static const uint32_t boot_meter[] = { 1, 16, 48, 72, 128, 192, 247, 276 };
enum { READ_INDEX = 3, HANDOFF_INDEX = 7 };   /* 72 -> 7 %, 276 -> 27 % */

static uint32_t percent(uint32_t value)
{
	return (value * 100u + PIANO_PROGRESS_METER_MAX / 2u) / PIANO_PROGRESS_METER_MAX;
}

static void test_old_step_back(void)
{
	uint32_t kernel = 0, read_value = 0;
	for (unsigned i = 0; i < sizeof boot_meter / sizeof boot_meter[0]; i++) {
		kernel = boot_meter[i];
		if (i == READ_INDEX) {
			read_value = kernel;
		}
	}
	/* Without the latch the screen is at the kernel's value when the user bar starts at the earlier read value. */
	CHECK(read_value == 72 && kernel == 276);
	CHECK(percent(read_value) == 7 && percent(kernel) == 27);
	CHECK(kernel > read_value);                   /* the old path's 27 % -> 7 % step */
}

static void test_latched_handoff(void)
{
	PianoProgressHandoff h = { 0 };
	uint32_t display = 0, previous = 0, user_start = 0;
	for (unsigned i = 0; i < sizeof boot_meter / sizeof boot_meter[0]; i++) {
		display = piano_progress_kernel_step(&h, boot_meter[i]);
		if (i == READ_INDEX) {
			user_start = piano_progress_latch(&h, display);
			CHECK(user_start == display && user_start == 72 && h.latched && h.handed_off == 72);
		}
		CHECK(display >= previous);                /* the kernel meter itself never falls */
		previous = display;
	}
	CHECK(display == user_start);                  /* frozen at the read value, not 276: the handoff is aligned */
	CHECK(percent(display) == 7);

	/* The user bar starts at the latched value and scales its stages over the remaining range, never decreasing. */
	previous = 0;
	for (uint32_t stage = 0; stage <= PIANO_PROGRESS_METER_MAX; stage += 32) {
		const uint32_t value = piano_progress_user_value(&h, stage);
		CHECK(value >= user_start && value >= previous && value <= PIANO_PROGRESS_METER_MAX);
		previous = value;
	}
	CHECK(piano_progress_user_value(&h, 0) == user_start);
	CHECK(piano_progress_user_value(&h, PIANO_PROGRESS_METER_MAX) == PIANO_PROGRESS_METER_MAX);
	CHECK(piano_progress_user_value(&h, PIANO_PROGRESS_METER_MAX + 99) == PIANO_PROGRESS_METER_MAX);

	/* A later user-meter write (vc_set_progressmeter) cannot undercut the handed-off value. */
	CHECK(piano_progress_never_below(&h, 50) == 72);
	CHECK(piano_progress_never_below(&h, 72) == 72);
	CHECK(piano_progress_never_below(&h, 900) == 900);
}

static void test_latch_once_and_edge_values(void)
{
	PianoProgressHandoff h = { 0 };
	CHECK(piano_progress_kernel_step(&h, 100) == 100);   /* before a read the kernel steps stand */
	CHECK(!h.latched);
	CHECK(piano_progress_latch(&h, 100) == 100);
	CHECK(piano_progress_latch(&h, 300) == 100);         /* a later reader gets the same handed-off value */
	CHECK(piano_progress_kernel_step(&h, 300) == 100);
	CHECK(piano_progress_never_below(&h, 99) == 100);

	/* A read before the meter moved latches 0; the kernel stays there and the user stages still fill 0 .. 1024. */
	PianoProgressHandoff zero = { 0 };
	CHECK(piano_progress_latch(&zero, 0) == 0 && zero.latched && zero.handed_off == 0);
	CHECK(piano_progress_kernel_step(&zero, 276) == 0);
	CHECK(piano_progress_user_value(&zero, 512) == 512);
	CHECK(piano_progress_never_below(&zero, 0) == 0);
}

int main(void)
{
	test_old_step_back();
	test_latched_handoff();
	test_latch_once_and_edge_values();
	printf("piano-progress-handoff: %d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
