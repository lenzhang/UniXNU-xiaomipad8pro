// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of the retained panic record and the console tail (piano_panic_record.h, k27 0175) through a model of what a reset
// does to the mailbox's RAM. The rates are the measured ones (482 recorded mailboxes, 2026-11-11 to 11-17).
//   test_piano_panic_record                 the cases
//   test_piano_panic_record --two-cpus      the panics of two CPUs only (the thread sanitizer's run)
//   test_piano_panic_record --emit DIR      mailbox images for the decoder's test (tooling/native/test-xnu-log.py)
//   test_piano_panic_record --dumps FILE... recorded 7 MiB mailboxes, laid out as today's: how many still give a console tail
#include <pthread.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static jmp_buf stopped;
static _Thread_local uint64_t stores_left = ~0ull;
static _Thread_local void (*other_cpu)(void);     // runs once, in the middle of this CPU's writer
static _Thread_local uint64_t other_at;
static uint64_t ticks;                            // the clock moves only when somebody waits
#define PPR_NOW() __atomic_add_fetch(&ticks, 1, __ATOMIC_RELAXED)
#define PPR_STORE(p, v) do { \
	if (!stores_left) longjmp(stopped, 1); \
	--stores_left; \
	if (other_cpu && !other_at--) { void (*run)(void) = other_cpu; other_cpu = NULL; run(); } \
	*(p) = (v); \
} while (0)
#include "piano_panic_record.h"

static unsigned failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); } } while (0)

static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed * 0x2545f4914f6cdd1dull; }

// 64 cells, each set with probability p (10 bits of it)
static uint64_t cells(double p)
{
	uint64_t r = 0;
	unsigned q = (unsigned)(p * 1024 + 0.5);
	if (q >= 1024) return ~0ull;
	for (unsigned b = 0; b < 10; ++b) r = (q >> b) & 1 ? r | rnd() : r & rnd();
	return r;
}
static void reset_ram(uint64_t *ram, size_t bytes, double survive)
{
	for (size_t i = 0; i < bytes / 8; ++i) ram[i] = (ram[i] & cells(survive)) | (cells(1.0 / 128) & ~ram[i]);
}

static uint64_t *cvp;           // the 7 MiB
static uint8_t *scratch;
static char *out;
#define AREA (cvp + PPR_AREA / 8)
#define HDR ((volatile uint32_t *)cvp)
#define RING ((uint8_t *)cvp + PPR_RING_HDR)

// The console as serial_console.c writes it; a kernel with the record clears the old one first
static uint64_t total;
static uint32_t copies;
static char said(uint64_t i)
{
	static const char words[] = "NativeGopDisplay: first swap submitted 0123456789abcdef\nPianoA830: Installer Progress opens the accelerator\n";
	return words[(i + i / 977) % (sizeof(words) - 1)];
}
static void console_boot(uint32_t mark)
{
	total = 0;
	copies = PPR_RING_COPIES;
	if (mark) ppr_clear(AREA);
	for (unsigned w = 1; w < PPR_RING_HDR / 4; ++w) HDR[w] = 0;
	HDR[0] = PPR_RING_SIG;
	for (unsigned k = 0; k < sizeof(ppr_mark_word); ++k) HDR[ppr_mark_word[k]] = mark;
}
static void console_say(const char *text, uint64_t bytes)
{
	for (uint64_t i = 0; i < bytes; ++i, ++total)
		for (uint32_t k = 0; k < copies; ++k) RING[(size_t)k * PPR_RING_CAP + total % PPR_RING_CAP] = (uint8_t)(text ? text[i] : said(total));
	ppr_ring_header(HDR, total, PPR_RING_CAP);
}
// A kernel before 0175: 11 pairs, no mark, 11 copies
static void old_kernel_boot(uint64_t bytes)
{
	console_boot(0);
	console_say(NULL, bytes);
	for (unsigned k = 11; k < PPR_RING_PAIRS; ++k) HDR[4 + 2 * k] = HDR[5 + 2 * k] = 0;
}

static _Alignas(8) uint8_t begin_text[PPR_BEGIN_TEXT], log_text[PPR_LOG_TEXT];
#define STRING "panic(cpu 3 caller 0xfffffff00c381920): NativeGopDisplay: swap 1 has no surface @NativeGopDisplay.cpp:4711\n"
static struct ppr_head begin_head(uint32_t mark)
{
	uint32_t string = (uint32_t)strlen(STRING), room = PPR_BEGIN_TEXT - string, n = total < room ? (uint32_t)total : room;
	memcpy(begin_text, STRING, string);
	for (uint32_t i = 0; i < n; ++i) begin_text[string + i] = RING[(total - n + i) % PPR_RING_CAP];
	return (struct ppr_head){ .boot = mark, .uptime_ms = 6412, .panics = 1, .bytes = string + n, .total = string + n, .string = string };
}
static struct ppr_head log_head(uint32_t mark, uint32_t length, const char *what)
{
	uint32_t n = length < PPR_LOG_TEXT ? length : PPR_LOG_TEXT, w = (uint32_t)strlen(what);
	for (uint32_t i = 0; i < n; ++i) log_text[i] = i < w ? (uint8_t)what[i] : i % 61 == 60 ? '\n' : (uint8_t)("lr: 0xfffffff00c381920  fp: 0xfffffe60"[(i - w) % 38]);
	return (struct ppr_head){ .boot = mark, .uptime_ms = 6420, .panics = 1, .bytes = n, .total = length };
}
static void panic_now(uint32_t mark, uint32_t log_bytes)
{
	copies = PPR_RING_PANIC_COPIES;
	struct ppr_head h = begin_head(mark);
	ppr_write(AREA, PPR_BEGIN, &h, begin_text);
	if (log_bytes) {
		h = log_head(mark, log_bytes, "Debugger message: panic\n");
		ppr_write(AREA, PPR_LOG, &h, log_text);
	}
}
static struct ppr_summary collect(void) { return ppr_collect(HDR, PPR_RING_CAP, AREA, out); }
static uint32_t new_mark(void) { uint32_t m; do m = (uint32_t)rnd() | 1; while (__builtin_popcount(m) < 10 || __builtin_popcount(m) > 22); return m; }

static void test_roundtrip(void)
{
	static const uint32_t sizes[] = { 0, 1, 7, 8, 9, 63, 64, 65, 4000, PPR_LOG_TEXT - 1, PPR_LOG_TEXT };
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
		struct ppr_head h = log_head(5, sizes[i], "x");
		ppr_write(AREA, PPR_LOG, &h, log_text);
		struct ppr_reading r = ppr_read(AREA, PPR_LOG, scratch);
		CHECK(r.state == PPR_INTACT && r.frames == PPR_FRAMES && r.bytes == sizes[i] && !memcmp(scratch, log_text, sizes[i]));
	}
	// the last frame ends with the carve-out; the ring's kept copies are below the first
	uint64_t *before = malloc(PPR_AREA);
	memcpy(before, cvp, PPR_AREA);
	struct ppr_head h = log_head(5, PPR_LOG_TEXT, "x");
	ppr_write(AREA, PPR_LOG, &h, log_text);
	h = begin_head(5);
	ppr_write(AREA, PPR_BEGIN, &h, begin_text);
	ppr_clear(AREA);
	CHECK(!memcmp(before, cvp, PPR_AREA));
	free(before);
}

static void test_reset(void)
{
	static const double survive[] = { 0.9, 0.7, 0.53, 0.4, 0.3, 0.26 };   // the last is the worst one measured
	for (unsigned s = 0; s < sizeof(survive) / sizeof(survive[0]); ++s) {
		for (unsigned round = 0; round < 3; ++round) {
			uint32_t mark = new_mark();
			console_boot(mark);
			console_say(NULL, round & 1 ? 379068 : 2ull * PPR_RING_CAP + 12345);
			panic_now(mark, 9000);
			console_say("after the panic\n", 16);
			reset_ram(cvp, PPR_CVP_BYTES, survive[s]);
			struct ppr_summary sum = collect();
			CHECK(sum.panicked && !sum.older && sum.state == PPR_INTACT && sum.uptime_ms == 6412);
			CHECK(!strncmp(sum.string, STRING, strlen(STRING) - 1) && sum.string[strlen(STRING) - 1] == '\0');
			CHECK(strstr(out, STRING) && strstr(out, "Debugger message: panic\nlr: 0x") && strstr(out, "of the previous boot, 6412 ms"));
			CHECK(strstr(out, "9000 of 9000 bytes") && !strstr(out, "DAMAGED") && sum.tail > 8000);
		}
	}
	// beyond anything measured (0.26): the string holds, the log has at most a few wrong bytes
	for (unsigned round = 0; round < 6; ++round) {
		uint32_t mark = new_mark();
		console_boot(mark);
		console_say(NULL, 379068);
		panic_now(mark, 9000);
		reset_ram(cvp, PPR_CVP_BYTES, 0.2);
		struct ppr_summary sum = collect();
		CHECK(sum.panicked && !sum.older && !strncmp(sum.string, STRING, strlen(STRING) - 1));
		struct ppr_reading log = ppr_read(AREA, PPR_LOG, scratch);
		unsigned bad = 0;
		for (unsigned i = 0; i < 9000; ++i) bad += scratch[i] != log_text[i];
		CHECK(log.state != PPR_NONE && bad <= 8);
	}
	uint32_t mark = new_mark();
	console_boot(mark);
	console_say(NULL, 379068);
	panic_now(mark, 9000);
	reset_ram(cvp, PPR_CVP_BYTES, 0.12);
	struct ppr_reading r = ppr_read(AREA, PPR_BEGIN, scratch);
	unsigned wrong = 0;
	for (unsigned i = 0; i < strlen(STRING); ++i) wrong += scratch[i] != (uint8_t)STRING[i];
	CHECK(r.state != PPR_NONE && wrong <= 12);
}

static void test_truncation(void)
{
	uint32_t mark = new_mark();
	console_boot(mark);
	console_say(NULL, 50000);
	panic_now(mark, 40000);
	reset_ram(cvp, PPR_CVP_BYTES, 0.5);
	struct ppr_summary sum = collect();
	char want[80];
	snprintf(want, sizeof(want), "the panic log (%u of 40000 bytes", PPR_LOG_TEXT);
	CHECK(sum.panicked && strstr(out, want) && sum.tail > 6000 && strlen(out) < PPR_REPORT_BYTES);
	// a string of the greatest length and a full report stay inside the output
	memset(begin_text, 'A', sizeof(begin_text));
	struct ppr_head h = { .boot = mark, .panics = 1, .bytes = PPR_BEGIN_TEXT, .total = PPR_BEGIN_TEXT, .string = PPR_STRING_BYTES - 1 };
	ppr_write(AREA, PPR_BEGIN, &h, begin_text);
	sum = collect();
	CHECK(strlen(sum.string) == sizeof(sum.string) - 1 && strlen(out) < PPR_REPORT_BYTES);
}

static void test_no_record(void)
{
	for (unsigned round = 0; round < 200; ++round) {
		uint32_t mark = new_mark();
		if (round % 40 == 0) {
			console_boot(mark);
			console_say(NULL, round % 80 ? 3ull * PPR_RING_CAP : PPR_RING_CAP - 5);
		} else {
			// other text at other places: move the pattern under the frames
			memmove(cvp + PPR_AREA / 8, (uint8_t *)(cvp + PPR_AREA / 8) + 1 + rnd() % 63, PPR_FRAMES * PPR_FRAME - 64);
			for (uint64_t *p = AREA + rnd() % 512; p < cvp + PPR_CVP_BYTES / 8; p += 509) *p = rnd() & 0x7f7f7f7f7f7f7f7full;
		}
		if (round % 3 == 0) reset_ram(AREA, PPR_FRAMES * PPR_FRAME, 0.5);
		CHECK(ppr_read(AREA, PPR_BEGIN, scratch).state == PPR_NONE && ppr_read(AREA, PPR_LOG, scratch).state == PPR_NONE);
	}
	// after a power loss: noise, and all zero
	for (size_t i = 0; i < PPR_CVP_BYTES / 8; ++i) cvp[i] = rnd();
	struct ppr_summary sum = collect();
	CHECK(!sum.panicked && !sum.tail && !out[0]);
	for (size_t i = 0; i < PPR_CVP_BYTES / 8; ++i) cvp[i] = cells(1.0 / 128);
	sum = collect();
	CHECK(!sum.panicked && !sum.tail && !out[0]);
	memset(cvp, 0, PPR_CVP_BYTES);
	sum = collect();
	CHECK(!sum.panicked && !sum.tail && !out[0]);
}

static void test_torn(void)
{
	const uint64_t frame = 2 + (PPR_HEAD_BYTES / 8 - 2) + 2 + PPR_BEGIN_TEXT / 8;
	for (unsigned round = 0; round < 40; ++round) {
		uint32_t mark = new_mark();
		console_boot(mark);
		console_say(NULL, 2ull * PPR_RING_CAP + 999);
		copies = PPR_RING_PANIC_COPIES;
		struct ppr_head h = begin_head(mark);
		uint64_t at = round < 30 ? rnd() % (frame * (round < 10 ? 16 : PPR_FRAMES)) : frame * (round - 28) + round % 3;
		if (!setjmp(stopped)) {
			stores_left = at;
			ppr_write(AREA, PPR_BEGIN, &h, begin_text);
		}
		stores_left = ~0ull;
		uint64_t whole = at / frame;
		reset_ram(cvp, PPR_CVP_BYTES, 0.6);
		struct ppr_reading r = ppr_read(AREA, PPR_BEGIN, scratch);
		CHECK(r.frames <= whole + 1);
		CHECK(whole >= 5 || r.state != PPR_INTACT || !memcmp(scratch, begin_text, r.bytes));
		CHECK(whole < 60 || (r.state == PPR_INTACT && !memcmp(scratch, begin_text, PPR_BEGIN_TEXT)));
		CHECK(whole < 14 || r.state != PPR_NONE);
		struct ppr_summary sum = collect();
		CHECK(sum.panicked == (r.state != PPR_NONE) && sum.tail);
	}
}

static void test_second_panic(void)
{
	uint32_t mark = new_mark();
	console_boot(mark);
	console_say(NULL, 100000);
	panic_now(mark, 0);
	// the second panic's string, before any log
	struct ppr_head h = log_head(mark, 60, "panic(cpu 3 caller 0x1): second\n");
	h.panics = 2;
	ppr_write(AREA, PPR_LOG, &h, log_text);
	uint64_t *save = malloc(PPR_CVP_BYTES);
	memcpy(save, cvp, PPR_CVP_BYTES);
	reset_ram(cvp, PPR_CVP_BYTES, 0.4);
	struct ppr_summary sum = collect();
	CHECK(sum.panicked && strstr(out, STRING) && strstr(out, "a second panic before") && strstr(out, "): second\n"));
	CHECK(strstr(out, STRING) < strstr(out, "): second\n") && !strncmp(sum.string, STRING, 40));
	// the complete log replaces it
	memcpy(cvp, save, PPR_CVP_BYTES);
	h = log_head(mark, 9000, "Nested panic detected\n");
	ppr_write(AREA, PPR_LOG, &h, log_text);
	reset_ram(cvp, PPR_CVP_BYTES, 0.4);
	sum = collect();
	CHECK(sum.panicked && strstr(out, STRING) && strstr(out, "Nested panic detected") && !strstr(out, "): second\n"));
	// ... and a stop in the middle of that leaves the first slot alone and no text that passes for whole
	memcpy(cvp, save, PPR_CVP_BYTES);
	h = log_head(mark, 9000, "Nested panic detected\n");
	if (!setjmp(stopped)) {
		stores_left = 1130 * 60 + 500;
		ppr_write(AREA, PPR_LOG, &h, log_text);
	}
	stores_left = ~0ull;
	reset_ram(cvp, PPR_CVP_BYTES, 0.5);
	sum = collect();
	CHECK(sum.panicked && sum.state == PPR_INTACT && strstr(out, STRING));
	struct ppr_reading r = ppr_read(AREA, PPR_LOG, scratch);
	CHECK(r.state != PPR_NONE && (r.state != PPR_INTACT || !memcmp(scratch, log_text, r.bytes) || !memcmp(scratch, "panic(cpu 3", 11)));
	free(save);
}

// The two writers of LOG as serial_console.c has them: piano_panic_record_begin() from the second panic on, and _log()
static struct ppr_gate gate;
static uint32_t race_mark;
static bool second_string(uint64_t cpu)
{
	if (ppr_enter(&gate, cpu) != 2 || !ppr_log_claim(&gate, 0)) return false;
	struct ppr_head h = log_head(race_mark, 90, "panic(cpu 5 caller 0x2): SECOND\n");
	h.panics = 2;
	ppr_write(AREA, PPR_LOG, &h, log_text);
	ppr_log_release(&gate, false);
	return true;
}
static bool finished_log(uint64_t cpu, const char *what, uint64_t wait)
{
	if (!ppr_log_claim(&gate, __atomic_load_n(&ticks, __ATOMIC_RELAXED) + wait)) return false;
	struct ppr_head h = log_head(race_mark, 900, what);
	h.panics = ppr_log_panics(&gate, cpu);
	ppr_write(AREA, PPR_LOG, &h, log_text);
	ppr_log_release(&gate, true);
	return true;
}
static void race_boot(void)
{
	race_mark = new_mark();
	console_boot(race_mark);
	console_say(NULL, 5000);
	gate = (struct ppr_gate){ 0 };
	panic_now(race_mark, 0);
	CHECK(ppr_enter(&gate, 3) == 1);
}
static bool log_is(const char *what)
{
	struct ppr_reading r = ppr_read(AREA, PPR_LOG, scratch);
	return r.state == PPR_INTACT && r.frames == PPR_FRAMES && !memcmp(scratch, what, strlen(what));
}
#define FIRST_LOG "Debugger message: FIRST\n"
#define LATER_LOG "Debugger message: LATER\n"
static unsigned arrived, wrote;
static void second_arrives(void)
{
	++arrived;
	wrote += second_string(5);
	wrote += finished_log(5, LATER_LOG, 50);
}
static void *first_cpu(void *unused) { (void)unused; return finished_log(3, FIRST_LOG, ~0ull >> 1) ? &gate : NULL; }
static void *second_cpu(void *unused) { (void)unused; return second_string(5) ? &gate : NULL; }

static void *later_cpu(void *unused) { (void)unused; return finished_log(5, LATER_LOG, ~0ull >> 1) ? &gate : NULL; }

static void test_two_cpus(void)
{
	// The second CPU arrives at any point of the first one's log, and after it: it writes nothing.
	const uint64_t stores = PPR_FRAMES * (2 + (PPR_HEAD_BYTES / 8 - 2) + 2 + (900 + 7) / 8);
	for (unsigned round = 0; round < 24; ++round) {
		race_boot();
		arrived = wrote = 0;
		other_cpu = second_arrives;
		other_at = round == 0 ? 0 : round == 1 ? stores - 1 : rnd() % stores;
		CHECK(finished_log(3, FIRST_LOG, 0));
		CHECK(arrived == 1 && wrote == 0 && !gate.owner && gate.done);
		second_arrives();
		CHECK(wrote == 0 && !gate.owner && log_is(FIRST_LOG));
	}
	struct ppr_summary sum = collect();
	CHECK(sum.panicked && strstr(out, STRING) && strstr(out, FIRST_LOG) && !strstr(out, "LATER") && !strstr(out, "SECOND"));

	// The second panic's string comes first; the finished log waits for it and replaces it.
	race_boot();
	CHECK(second_string(5) && log_is("panic(cpu 5") && !gate.done);
	CHECK(finished_log(3, FIRST_LOG, 0) && log_is(FIRST_LOG));

	// A second panic that stops in its string keeps LOG: the wait ends and the first CPU writes nothing over it.
	race_boot();
	if (!setjmp(stopped)) {
		stores_left = 1500;
		second_string(5);
	}
	stores_left = ~0ull;
	uint64_t *before = malloc(PPR_CVP_BYTES), start = ticks;
	memcpy(before, cvp, PPR_CVP_BYTES);
	CHECK(gate.owner && !finished_log(3, FIRST_LOG, 200));
	CHECK(ticks - start >= 200 && ticks - start < 210 && !gate.done && !memcmp(before, cvp, PPR_CVP_BYTES));
	free(before);
	sum = collect();
	CHECK(sum.panicked && sum.state == PPR_INTACT && strstr(out, STRING) && !strstr(out, "FIRST"));

	// The later CPU gets to the debugger first, so the only log is its own: it is not shown as the first panic's.
	race_boot();
	CHECK(ppr_enter(&gate, 5) == 2 && finished_log(5, LATER_LOG, 0));
	sum = collect();
	CHECK(strstr(out, STRING) && strstr(out, "== a second panic before") && !strstr(out, "== the panic log"));
	// a panic inside the panic, on the first CPU, is the first panic's log
	race_boot();
	CHECK(ppr_enter(&gate, 3) == 2 && ppr_log_panics(&gate, 3) == 1 && ppr_log_panics(&(struct ppr_gate){ 0 }, 0) == 1);

	// Both at once: whoever is first, the finished log is what stays.
	unsigned strings = 0;
	race_boot();
	for (unsigned round = 0; round < 3000; ++round) {
		pthread_t a, b;
		void *log, *string;
		gate = (struct ppr_gate){ .panics = 1, .first = 3 };
		if (pthread_create(&a, NULL, first_cpu, NULL) || pthread_create(&b, NULL, second_cpu, NULL)) { perror("pthread_create"); exit(1); }
		pthread_join(a, &log);
		pthread_join(b, &string);
		strings += string != NULL;
		if (!log || !gate.done || gate.owner || !log_is(FIRST_LOG)) { CHECK(!"the finished log stays"); break; }
	}
	CHECK(gate.done && !gate.owner);
	// Two finished logs at once: one is written, whole, and the other CPU writes nothing.
	unsigned later = 0;
	for (unsigned round = 0; round < 3000; ++round) {
		pthread_t a, b;
		void *log, *other;
		gate = (struct ppr_gate){ .panics = 1, .first = 3 };
		if (pthread_create(&a, NULL, first_cpu, NULL) || pthread_create(&b, NULL, later_cpu, NULL)) { perror("pthread_create"); exit(1); }
		pthread_join(a, &log);
		pthread_join(b, &other);
		later += other != NULL;
		if (!log == !other || !gate.done || gate.owner || !log_is(log ? FIRST_LOG : LATER_LOG)) { CHECK(!"one finished log"); break; }
	}
	printf("two finished logs at once: 3000 rounds, one written in each, the later CPU's in %u\n", later);
	printf("two CPUs at once: 3000 rounds, the second panic's string came first in %u\n", strings);
}

static void test_older_boot(void)
{
	for (unsigned round = 0; round < 8; ++round) {
		uint32_t mark = new_mark();
		console_boot(mark);
		console_say(NULL, 379068);
		panic_now(mark, 9000);
		reset_ram(cvp, PPR_CVP_BYTES, 0.5);
		// a kernel that knows nothing of the record runs, and is reset
		old_kernel_boot(round & 1 ? 379068 : 30000);     // the longer one covers over half of the frames
		reset_ram(cvp, PPR_CVP_BYTES, 0.8);
		struct ppr_summary sum = collect();
		CHECK(sum.panicked && sum.older && strstr(out, "PANIC of an OLDER boot") && !strstr(out, "of the previous boot, "));
		CHECK(strstr(out, STRING) && sum.tail);
		// this kernel clears it: the next boot sees no panic
		ppr_clear(AREA);
		mark = new_mark();
		console_boot(mark);
		console_say(NULL, 200000);
		reset_ram(cvp, PPR_CVP_BYTES, 0.5);
		sum = collect();
		CHECK(!sum.panicked && sum.tail == PPR_TAIL_BYTES && !strstr(out, "PANIC"));
	}
	// The mark's one duty is to tell the record's boot from a kernel without marks; another marked boot has cleared the record.
	unsigned confused = 0;
	for (unsigned round = 0; round < 5000; ++round) {
		uint32_t mark = new_mark(), other = new_mark();
		uint32_t hdr[64] = { 0 };
		for (unsigned k = 0; k < sizeof(ppr_mark_word); ++k) hdr[ppr_mark_word[k]] = mark;
		for (unsigned w = 0; w < 64; ++w) hdr[w] = (hdr[w] & (uint32_t)cells(0.27)) | (uint32_t)cells(1.0 / 128);
		CHECK(ppr_mark_present(hdr, mark));
		confused += __builtin_popcount(mark ^ other) > 9 && ppr_mark_present(hdr, other);
		for (unsigned w = 0; w < 64; ++w) hdr[w] = (uint32_t)cells(1.0 / 128);
		CHECK(!ppr_mark_present(hdr, mark));
	}
	CHECK(confused < 50);
}

static void test_ring_position(void)
{
	static const struct { double survive; unsigned permille; } want[] = { { 0.9, 1000 }, { 0.53, 999 }, { 0.4, 990 }, { 0.3, 900 } };
	for (unsigned s = 0; s < sizeof(want) / sizeof(want[0]); ++s) {
		unsigned right = 0, rounds = 2000;
		for (unsigned i = 0; i < rounds; ++i) {
			uint32_t hdr[64] = { 0 };
			uint64_t t = i & 1 ? 20000 + rnd() % (PPR_RING_CAP - 20000) : PPR_RING_CAP + rnd() % (40ull * PPR_RING_CAP);
			ppr_ring_header(hdr, t, PPR_RING_CAP);
			for (unsigned w = 0; w < 64; ++w) hdr[w] = (hdr[w] & (uint32_t)cells(want[s].survive)) | (uint32_t)cells(1.0 / 128);
			struct ppr_ring_pos p = ppr_ring_find(hdr, PPR_RING_CAP);
			CHECK(p.start < PPR_RING_CAP && p.size <= PPR_RING_CAP);
			right += p.start == t % PPR_RING_CAP && p.size == (t < PPR_RING_CAP ? t : PPR_RING_CAP);
		}
		printf("ring position after a reset that keeps %.2f of the ones: %u of %u exact\n", want[s].survive, right, rounds);
		CHECK(right * 1000 >= want[s].permille * rounds);
	}
}

static void emit(const char *dir)
{
	static const struct { const char *name; double survive; uint64_t bytes; bool panic, old; } images[] = {
		{ "panic-s53", 0.53, 379068, true, false }, { "panic-wrapped-s30", 0.30, 1500000, true, false },
		{ "console-s53", 0.53, 379068, false, false }, { "older-s60", 0.60, 379068, true, true },
	};
	for (unsigned i = 0; i < sizeof(images) / sizeof(images[0]); ++i) {
		char path[1024];
		uint32_t mark = new_mark();
		memset(cvp, 0, PPR_CVP_BYTES);
		console_boot(mark);
		console_say(NULL, images[i].bytes);
		if (images[i].panic) panic_now(mark, 9000);
		reset_ram(cvp, PPR_CVP_BYTES, images[i].survive);
		if (images[i].old) { old_kernel_boot(30000); reset_ram(cvp, PPR_CVP_BYTES, 0.8); }
		snprintf(path, sizeof(path), "%s/%s.bin", dir, images[i].name);
		FILE *f = fopen(path, "wb");
		if (!f || fwrite(cvp, 1, PPR_CVP_BYTES, f) != PPR_CVP_BYTES || fclose(f)) { perror(path); exit(1); }
		collect();
		snprintf(path, sizeof(path), "%s/%s.txt", dir, images[i].name);
		f = fopen(path, "wb");
		if (!f || fwrite(out, 1, strlen(out), f) != strlen(out) || fclose(f)) { perror(path); exit(1); }
	}
}

static int recorded(int count, char **files)
{
	const uint32_t cap = (PPR_CVP_BYTES - PPR_RING_HDR) / PPR_RING_COPIES;   // the layout before 0071
	uint8_t *raw = malloc(PPR_CVP_BYTES);
	unsigned read = 0, tail = 0, found = 0, clean = 0;
	for (int i = 0; i < count; ++i) {
		FILE *f = fopen(files[i], "rb");
		bool ok = f && fread(raw, 1, PPR_CVP_BYTES, f) == PPR_CVP_BYTES;
		if (f) fclose(f);
		if (!ok) continue;
		// every cell keeps its own loss; 11 of the 27 pairs were written, so the other 16 repeat them
		memset(cvp, 0, PPR_CVP_BYTES);
		memcpy(cvp, raw, PPR_RING_HDR);
		for (unsigned k = 11; k < PPR_RING_PAIRS; ++k) { HDR[4 + 2 * k] = HDR[4 + 2 * (k - 11 - (k >= 22 ? 11 : 0))]; HDR[5 + 2 * k] = HDR[5 + 2 * (k - 11 - (k >= 22 ? 11 : 0))]; }
		for (uint32_t k = 0; k < PPR_RING_COPIES; ++k) memcpy(RING + (size_t)k * cap, raw + PPR_RING_HDR + (size_t)k * cap, cap);
		memcpy(AREA, raw + PPR_AREA, PPR_FRAMES * PPR_FRAME);   // real console text where a record would be: none is found
		struct ppr_summary sum = ppr_collect(HDR, cap, AREA, out);
		unsigned bad = 0;
		for (const char *p = out; *p; ++p) bad += *p == '~';
		++read;
		tail += sum.tail > 0;
		found += sum.panicked;
		clean += sum.tail > 0 && bad * 50 < sum.tail && !strstr(out, "uncertain");
	}
	printf("%u recorded mailboxes: %u with a console tail (%u at a sure position and under 2 %% unreadable bytes), %u with a panic record\n", read, tail, clean, found);
	free(raw);
	return 0;
}

int main(int argc, char **argv)
{
	cvp = calloc(1, PPR_CVP_BYTES);
	scratch = calloc(1, PPR_LOG_TEXT + 8);
	out = malloc(PPR_REPORT_BYTES);
	int rc = 0;
	if (argc == 3 && !strcmp(argv[1], "--emit")) emit(argv[2]);
	else if (argc == 2 && !strcmp(argv[1], "--two-cpus")) {
		test_two_cpus();
		printf("piano_panic_record --two-cpus: %u checks, %u failures\n", checks, failures);
		rc = failures != 0;
	}
	else if (argc > 2 && !strcmp(argv[1], "--dumps")) rc = recorded(argc - 2, argv + 2);
	else {
		test_roundtrip();
		test_reset();
		test_truncation();
		test_no_record();
		test_torn();
		test_second_panic();
		test_older_boot();
		test_ring_position();
		test_two_cpus();
		printf("piano_panic_record: %u checks, %u failures\n", checks, failures);
		rc = failures != 0;
	}
	free(cvp);
	free(scratch);
	free(out);
	return rc;
}
