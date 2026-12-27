/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * k27 0204 (piano_llcc_slices.h) on a model of the LLCC's banks: each bank keeps its own registers and finishes an activation in its
 * own time; the broadcast-OR window writes every bank and reads their OR; a load outside the two mapped windows, the ungranted
 * broadcast-AND window among them, aborts as it did on the tablet.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BANKS_MAX = 8, WORDS = 0x68000 / 4, MAPS = 4, NEVER = 1000000 };
#define MODEL_OR        0x26800000ull
#define MODEL_AND       0x26c00000ull
#define MODEL_BANK0     0x24800000ull
#define VM_WIMG_IO      7u
#define DSB_SY          0xf
#define __builtin_arm_dsb(x) ((void)(x))

struct bank {
	uint32_t word[WORDS];
	int left[32];                   /* us until an activation finishes; -1 none pending */
};
static struct bank bank[BANKS_MAX];
static unsigned banks, writes, waited, live_maps;
static int lag[BANKS_MAX][32];          /* what each bank takes for each slice */
static struct { uintptr_t at, size; } maps[MAPS];
static char console[4096];

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #c); failures++; } } while (0)

static int
printf_model(const char *f, ...)
{
	size_t n = strlen(console);
	va_list ap;
	va_start(ap, f);
	int r = vsnprintf(console + n, sizeof(console) - n, f, ap);
	va_end(ap);
	return r;
}

static uintptr_t
ml_io_map_unmappable(uint64_t pa, uint64_t size, uint32_t flags)
{
	CHECK(flags == VM_WIMG_IO && pa % 0x4000 == 0 && size % 0x4000 == 0);
	for (unsigned i = 0; i < MAPS; i++) {
		if (maps[i].size == 0) {
			maps[i].at = (uintptr_t)pa;
			maps[i].size = (uintptr_t)size;
			live_maps++;
			return (uintptr_t)pa;
		}
	}
	abort();
}

static void
ml_io_unmap(uintptr_t at, uint64_t size)
{
	for (unsigned i = 0; i < MAPS; i++) {
		if (maps[i].size == size && maps[i].at == at) {
			maps[i].size = 0;
			live_maps--;
			return;
		}
	}
	CHECK(!"unmap of something not mapped");
}

/* The offset in the broadcast-OR window, or bank 0's with *ONE set. */
static uint32_t
reach(uintptr_t at, bool *one)
{
	bool mapped = false;
	for (unsigned i = 0; i < MAPS; i++) {
		mapped |= maps[i].size != 0 && at >= maps[i].at && at - maps[i].at < maps[i].size;
	}
	*one = at < MODEL_OR;
	const uint64_t base = *one ? MODEL_BANK0 : MODEL_OR;
	if (!mapped || at % 4 != 0 || at < base || at - base >= WORDS * 4 || at >= MODEL_AND) {
		fprintf(stderr, "synchronous abort at %#lx\n", (unsigned long)at);
		exit(2);
	}
	return (uint32_t)(at - base) / 4;
}

static uint32_t
ml_io_read32(uintptr_t at)
{
	bool one;
	const uint32_t w = reach(at, &one);
	uint32_t v = 0;
	for (unsigned b = 0; b < (one ? 1 : banks); b++) {
		v |= bank[b].word[w];
	}
	return v;
}

static void
settle(struct bank *b, unsigned slice)
{
	b->word[slice * 0x400 + 1] = 1u << 0 | 1u << 4;   /* active, complete */
	b->left[slice] = -1;
}

static void
ml_io_write32(uintptr_t at, uint32_t v)
{
	bool one;
	const uint32_t w = reach(at, &one);
	CHECK(!one);                    /* a single bank would differ from the others */
	writes++;
	for (unsigned b = 0; b < banks; b++) {
		const uint32_t before = bank[b].word[w];
		bank[b].word[w] = v;
		if (w < 32 * 0x400 && w % 0x400 == 0 && before == 3 && v == 2) {        /* the trigger's falling edge */
			bank[b].left[w / 0x400] = lag[b][w / 0x400];
			if (lag[b][w / 0x400] == 0) {
				settle(&bank[b], w / 0x400);
			}
		}
		if (w < 32 * 0x400 && w % 0x400 == 2 && v == 1) {
			bank[b].word[w - 1] &= ~(1u << 4);
		}
	}
}

static void
delay(int us)
{
	waited += (unsigned)us;
	for (unsigned b = 0; b < banks; b++) {
		for (unsigned s = 0; s < 32; s++) {
			if (bank[b].left[s] > 0 && (bank[b].left[s] -= us) <= 0) {
				settle(&bank[b], s);
			}
		}
	}
}

#define printf printf_model
#include "piano_llcc_slices.h"
#undef printf

#define ALL (1u << 1 | 1u << 9 | 1u << 11 | 1u << 18 | 1u << 31)
#define ATTR(n, a) ((0x41000u + 64u * (n) + (a)) / 4)

/* As the boot chain leaves it: every slice inactive, the shared words full of other slices' bits (and of ours, to be cleared). */
static void
reset(unsigned n)
{
	memset(bank, 0, sizeof(bank));
	memset(lag, 0, sizeof(lag));
	memset(maps, 0, sizeof(maps));
	console[0] = 0;
	banks = n;
	writes = waited = live_maps = 0;
	for (unsigned b = 0; b < n; b++) {
		for (unsigned s = 0; s < 32; s++) {
			bank[b].word[s * 0x400 + 1] = 1u << 1;
			bank[b].left[s] = -1;
		}
		for (unsigned w = 0x42008; w <= 0x42040; w += 8) {
			bank[b].word[w / 4] = 0xffffffffu;
		}
		bank[b].word[0x42080 / 4] = 1u << 1 | 1u << 5;
		bank[b].word[0x42088 / 4] = 1u << 5;
		bank[b].word[0x64000 / 4] = 0x06000000u;
		bank[b].word[0x6400c / 4] = b == 0 ? n << 28 : 0;
	}
}

static void
every_bank_is_programmed(unsigned n)
{
	reset(n);
	CHECK(piano_llcc_program() == ALL);
	static const struct { unsigned id; uint32_t a0, a1, a2, kib; } want[] = {      /* llcc-qcom.c sm8750_data */
		{ 12, 0x7fffffff, 0, 0x7100, 7936 }, { 1, 0, 0xffffffff, 0x1000, 5120 }, { 9, 0, 0xffffffff, 0x1100, 5632 },
		{ 11, 0, 0xffffffff, 0x1100, 512 }, { 18, 0, 0xffffffff, 0x1100, 768 }, { 31, 0, 0xffffffff, 0x1100, 512 },
	};
	const uint32_t ours = ALL | 1u << 12;
	for (unsigned b = 0; b < n; b++) {
		for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
			CHECK(bank[b].word[ATTR(want[i].id, 0)] == want[i].a0);
			CHECK(bank[b].word[ATTR(want[i].id, 8)] == want[i].a1);
			CHECK(bank[b].word[ATTR(want[i].id, 0x10)] == want[i].a2);
			CHECK(bank[b].word[ATTR(want[i].id, 0x14)] == want[i].kib * 16 / n);
			CHECK(bank[b].word[want[i].id * 0x400 + 1] == (want[i].id == 12 ? 2u : 1u));   /* and no completion left */
		}
		for (unsigned w = 0x42008; w <= 0x42040; w += 8) {
			CHECK(bank[b].word[w / 4] == ~ours);
		}
		CHECK(bank[b].word[0x42080 / 4] == (1u << 5 | 1u << 9));         /* the CPUs' bit cleared, another slice's kept */
		CHECK(bank[b].word[0x42088 / 4] == (1u << 5 | 1u << 9));
	}
	CHECK(live_maps == 0);
}

static void
the_slowest_bank_is_waited_for(void)
{
	reset(4);
	lag[2][9] = 40;
	CHECK(piano_llcc_program() == ALL);
	CHECK(waited == 40 && bank[2].word[9 * 0x400 + 1] == 1);
	CHECK(strstr(console, "GPU (SCID 9) 5632 KiB: status 0x2 -> 0x11 after 40 us") != NULL);
}

static void
a_dead_bank_costs_only_its_slice(void)
{
	reset(4);
	lag[3][1] = NEVER;
	CHECK(piano_llcc_program() == (ALL & ~(1u << 1)));
	CHECK(waited == 100 && live_maps == 0);
}

static void
an_active_slice_stays_active(void)     /* a warm reset */
{
	reset(4);
	for (unsigned b = 0; b < 4; b++) {
		bank[b].word[9 * 0x400 + 1] = 1;
	}
	CHECK(piano_llcc_program() == ALL);
}

static void
an_island_in_use_is_not_changed(void)
{
	reset(4);
	bank[1].word[12 * 0x400 + 1] = 1;
	CHECK(piano_llcc_program() == ALL);
	CHECK(bank[0].word[ATTR(12, 0)] == 0 && (bank[0].word[0x42040 / 4] & 1u << 12));
}

static void
nothing_is_written_without_an_llcc(void)
{
	static const struct { uint32_t version, status; } bad[] = {
		{ 0xffffffff, 0xffffffff }, { 0, 0 }, { 0x05000000, 4u << 28 }, { 0x06000000, 0 },
	};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		reset(4);
		for (unsigned b = 0; b < 4; b++) {
			bank[b].word[0x64000 / 4] = bad[i].version;
			bank[b].word[0x6400c / 4] = bad[i].status;
		}
		CHECK(piano_llcc_program() == 0 && writes == 0 && live_maps == 0);
	}
}

int
main(void)
{
	every_bank_is_programmed(4);
	every_bank_is_programmed(2);
	the_slowest_bank_is_waited_for();
	a_dead_bank_costs_only_its_slice();
	an_active_slice_stays_active();
	an_island_in_use_is_not_changed();
	nothing_is_written_without_an_llcc();
	if (failures == 0) {
		puts("piano_llcc_slices: ok");
	}
	return failures != 0;
}
