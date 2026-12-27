/*
 * SPDX-FileCopyrightText: 2026 yzddmr6
 * SPDX-License-Identifier: APSL-2.0
 *
 * piano (k27 0188): the slices of the system cache (LLCC v6), configured once at early boot, before any kext starts the ADSP. Until
 * a slice is active its traffic goes to the DRAM uncached, and nothing before the kernel activates one.
 *
 * From yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, kernel/patches/xnu-12377.121.6/local/
 * arm64-activate-the-CPU-slices-of-the-system-cache.patch, arm64-activate-the-GPU-s-slices-of-the-system-cache.patch and
 * arm64-align-LLCC-ISLAND1-views-with-llcc-qcom.patch. Piano's differences:
 *  - Every access goes through the broadcast-OR window, but for the bank count, which only a bank's own window gives. Piano's
 *    hypervisor does not grant the broadcast-AND window: its first load aborted the tablet. A write through the OR window reaches
 *    every bank and a read is the OR of the banks, so "no bank inactive" is read directly, and it is what the end is judged on.
 *  - ISLAND1 is a row of the same table, all four attributes written, as the ADSP's starter wrote them on this tablet.
 *  - The CPUs' slice does not allocate on their writes: with the bit set Geekbench's multi-core score fell from 7121 to 6613.
 *  - The replacement-policy bits of each slice are cleared, as Linux does for slices that name none.
 *
 * The host test (UniXNU-piano tooling/k27/piano-pm/test_piano_llcc_slices.c) compiles this file on a model of the banks.
 */
#ifndef PIANO_LLCC_SLICES_H
#define PIANO_LLCC_SLICES_H

#include <stdbool.h>
#include <stdint.h>

/* sm8750.dtsi's system-cache-controller, reg-names llcc_broadcast_base and llcc0_base; the offsets are llcc-qcom.c's for v6. */
#define PIANO_LLCC_OR_PA        0x26800000ULL
#define PIANO_LLCC_BANK0_PA     0x24800000ULL
#define PIANO_LLCC_COMMON       0x64000u        /* HW_INFO; COMMON_STATUS0 at +0xc has the bank count in bits 31:28 */
#define PIANO_LLCC_MAP_BYTES    0x4000u         /* a kernel page */
#define PIANO_LLCC_POLL_US      100             /* llcc-qcom.c LLCC_STATUS_READ_DELAY */

#define PIANO_LLCC_ACTIVE       (1u << 0)
#define PIANO_LLCC_INACTIVE     (1u << 1)
#define PIANO_LLCC_COMPLETE     (1u << 4)

/* llcc-qcom.c sm8750_data: ISLAND1, the slices Linux activates at probe that something here uses, and the GPU's two. */
static const struct piano_llcc_slice {
	const char *name;
	uint32_t id, kib, reserved, bonus, priority;
	bool fixed, write_scid, write_cacheable, activate;
} piano_llcc_slices[] = {
	{ "ISLAND1", 12, 7936, 0x7fffffffu, 0, 7, .fixed = true },      /* the ADSP activates it */
	{ "CPUSS", 1, 5120, 0, 0xffffffffu, 1, .activate = true },
	{ "GPU", 9, 5632, 0, 0xffffffffu, 1, .fixed = true, .write_scid = true, .write_cacheable = true, .activate = true },
	{ "GPUHTW", 11, 512, 0, 0xffffffffu, 1, .fixed = true, .activate = true },
	{ "MMUHWT", 18, 768, 0, 0xffffffffu, 1, .fixed = true, .activate = true },
	{ "WRCACHE", 31, 512, 0, 0xffffffffu, 1, .fixed = true, .activate = true },
};

static inline void
piano_llcc_write(uintptr_t at, uint32_t value)
{
	ml_io_write32(at, value);
	__builtin_arm_dsb(DSB_SY);
}

/* Thread context, once. The slices (a bit per SCID) that are active on every bank afterwards. */
static uint32_t
piano_llcc_program(void)
{
	const uintptr_t any = ml_io_map_unmappable(PIANO_LLCC_OR_PA, PIANO_LLCC_COMMON + PIANO_LLCC_MAP_BYTES, VM_WIMG_IO);
	const uintptr_t bank0 = ml_io_map_unmappable(PIANO_LLCC_BANK0_PA + PIANO_LLCC_COMMON, PIANO_LLCC_MAP_BYTES, VM_WIMG_IO);
	const uint32_t version = ml_io_read32(any + PIANO_LLCC_COMMON);
	const uint32_t banks = version >> 24 >= 6 && version != 0xffffffffu ? ml_io_read32(bank0 + 0xc) >> 28 : 0;
	uint32_t active = 0;

	if (banks == 0) {
		printf("piano-pm: LLCC version %#x is older than v6 or has no banks: no slice configured\n", version);
	}
	for (unsigned i = 0; banks != 0 && i < sizeof(piano_llcc_slices) / sizeof(piano_llcc_slices[0]); i++) {
		const struct piano_llcc_slice *s = &piano_llcc_slices[i];
		const uintptr_t control = any + 0x1000u * s->id, attr = any + 0x41000u + 64u * s->id;
		const uint32_t found = ml_io_read32(control + 4);
		uint32_t us = 0, status;

		if (!s->activate && (found & PIANO_LLCC_ACTIVE)) {
			printf("piano-pm: LLCC %s (SCID %u) is in use: left as it is\n", s->name, s->id);
			continue;
		}
		piano_llcc_write(attr + 0x00, s->reserved);
		piano_llcc_write(attr + 0x08, s->bonus);
		piano_llcc_write(attr + 0x10, (s->fixed ? 1u << 8 : 0) | s->priority << 12);
		piano_llcc_write(attr + 0x14, s->kib * 1024u / banks / 64u);
		/* A bit per slice: WRS_EN, WRS_CACHEABLE_EN, then STALE_EN, STALE_CAP_EN, MRU0, MRU1 and ALLOC0..3. */
		for (uint32_t word = 0; word < 10; word++) {
			const uintptr_t at = any + (word < 2 ? 0x42080u + 8 * word : 0x42008u + 8 * (word - 2));
			const bool set = (word == 0 && s->write_scid) || (word == 1 && s->write_cacheable);
			piano_llcc_write(at, (ml_io_read32(at) & ~(1u << s->id)) | (uint32_t)set << s->id);
		}
		if (!s->activate) {
			continue;       /* piano_llcc_island_ok() reads it back */
		}
		piano_llcc_write(control, 1u << 1 | 1u << 0);           /* activate, trigger */
		piano_llcc_write(control, 1u << 1);
		/* A bank has completed, and none is inactive. */
		while (((status = ml_io_read32(control + 4)) & (PIANO_LLCC_COMPLETE | PIANO_LLCC_INACTIVE | PIANO_LLCC_ACTIVE)) !=
		    (PIANO_LLCC_COMPLETE | PIANO_LLCC_ACTIVE) && us < PIANO_LLCC_POLL_US) {
			delay(1);
			us++;
		}
		if ((status & (PIANO_LLCC_INACTIVE | PIANO_LLCC_ACTIVE)) == PIANO_LLCC_ACTIVE) {
			active |= 1u << s->id;
		}
		printf("piano-pm: LLCC %s (SCID %u) %u KiB: status %#x -> %#x after %u us\n", s->name, s->id, s->kib, found, status, us);
		piano_llcc_write(control + 8, 1);                       /* clear the completion */
	}
	ml_io_unmap(bank0, PIANO_LLCC_MAP_BYTES);
	ml_io_unmap(any, PIANO_LLCC_COMMON + PIANO_LLCC_MAP_BYTES);
	return active;
}

#endif /* PIANO_LLCC_SLICES_H */
