// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos tests/kernel/test_panic_record.c
// Synthetic frame chain and console. The writer and the next boot's reader are production C.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#define PPR_NOW() 0
#include "piano_panic_record.h"

static uint64_t area[PPR_FRAME * PPR_FRAMES / 8];
static _Alignas(8) uint8_t console_pstore_early[PPR_FRAME], ring[PPR_BEGIN_TEXT];
static uint32_t console_pstore_cap = sizeof(ring), console_pstore_copies;
static uint8_t *console_pstore_data = ring;
static uint64_t console_pstore_total;
static uint32_t console_pstore_mark = 0x55555555;
static const uintptr_t vm_kernel_slide = 0x10000000;
static uintptr_t frames[40][2];
static unsigned mapped, walks, checks;
static _Alignas(8) uint8_t raw[PPR_BEGIN_TEXT];

#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#undef vsnprintf
#define PSTORE_EARLY_BYTES sizeof(console_pstore_early)
#define boolean_t bool
#define FALSE false
#define ml_set_interrupts_enabled(v) (v)
#define current_thread() 1
#define cpu_number() 0
#define scnprintf snprintf
#define absolutetime_to_nanoseconds(t, p) (*(p) = 0)
#define NSEC_PER_MSEC 1000000
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define __builtin_frame_address(i) frames[0]
#define VM_KERNEL_ADDRESS(fp) ((fp) != NULL)
#define VM_KERNEL_STRIP_PTR(p) (p)
#define vm_offset_t uintptr_t
#define ml_validate_nofault(addr, size) validate(addr, size)

static bool validate(uintptr_t addr, size_t size)
{
	if (!walks++) {
		// Even a fault on the first frame must leave a complete first slot.
		struct ppr_reading r = ppr_read(area, PPR_BEGIN, raw);
		if (r.state != PPR_INTACT || !r.head.string || size != sizeof(frames[0]))
			return false;
	}
	return addr >= (uintptr_t)frames && addr < (uintptr_t)frames + mapped * sizeof(frames[0]);
}
#include "writer.inc"

static void record(unsigned long caller, const char *format, ...)
{
	va_list args;
	va_start(args, format);
	piano_panic_record_begin(format, &args, caller);
	va_end(args);
}

static struct ppr_reading run(unsigned n, unsigned long caller, const char *text)
{
	ppr_clear(area);
	piano_panic_area = area;
	piano_panic_gate = (struct ppr_gate){0};
	mapped = n;
	walks = 0;
	record(caller, "%s", text);
	struct ppr_reading r = ppr_read(area, PPR_BEGIN, raw);
	if (r.head.string && r.head.string <= sizeof(raw))
		raw[r.head.string - 1] = 0;
	return r;
}

int main(void)
{
	(void)validate;
	for (unsigned i = 0; i < 40; ++i) {
		frames[i][0] = i == 39 ? 0 : (uintptr_t)frames[i + 1];
		frames[i][1] = 0xfffffff00a000000ull + vm_kernel_slide + i * 0x100u;
	}
	const char *line = (char *)raw;
	const char *msg = "lock owner mismatch";
	unsigned long caller = frames[2][1];
	struct ppr_reading r = run(5, caller, msg);
	CHECK(r.state == PPR_INTACT && strstr(line, "lock owner mismatch <- 0a000300 0a000400"));
	CHECK(walks == 6);
	run(2, 0, msg);
	CHECK(strstr(line, " <- 0a000000 0a000100"));
	run(3, caller, msg);
	CHECK(strstr(line, msg) && !strstr(line, " <-"));
	run(0, caller, msg);
	CHECK(strstr(line, msg) && !strstr(line, " <-"));
	run(40, caller, msg);
	CHECK(walks == 40 && strstr(line, " 0a002700"));

	char longtext[PPR_STRING_BYTES + 1];
	memset(longtext, 'x', sizeof(longtext) - 1);
	longtext[sizeof(longtext) - 1] = 0;
	r = run(40, caller, longtext);
	CHECK(r.state == PPR_INTACT && r.head.string == PPR_STRING_BYTES);
	CHECK(strstr(line, "x <- 0a000300") && !strcmp(line + strlen(line) - 9, " 0a000a00"));

	memset(ring, '.', sizeof(ring));
	memcpy(ring + sizeof(ring) - 9, "last log\n", 9);
	console_pstore_total = sizeof(ring);
	r = run(5, caller, msg);
	CHECK(r.state == PPR_INTACT && r.head.bytes == PPR_BEGIN_TEXT);
	CHECK(!memcmp(raw + r.head.bytes - 9, "last log\n", 9));
	record(0, "nested");
	static _Alignas(8) char report[PPR_REPORT_BYTES];
	static uint32_t hdr[PPR_RING_HDR / 4];
	for (unsigned i = 0; i < sizeof(ppr_mark_word); ++i)
		hdr[ppr_mark_word[i]] = console_pstore_mark;
	struct ppr_summary s = ppr_collect(hdr, PPR_RING_CAP, area, report);
	CHECK(s.panicked && !s.older && s.state == PPR_INTACT);
	CHECK(strstr(report, "lock owner mismatch <- 0a000300 0a000400\n"));
	CHECK(strstr(report, "last log\n") && strstr(report, "nested"));
	ppr_clear(area);
	CHECK(!ppr_collect(hdr, PPR_RING_CAP, area, report).panicked);
	printf("piano panic trace: %u checks passed\n", checks);
	return 0;
}
