// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of k27 0177's pure part (piano_waits_core.h, the patch's copy byte for byte): the frame walk's bounds against a
// model of a thread's kernel stack (a read outside the stack fails the test, and ASan sees one past the model's memory), the
// fold, the lines, the caps and the name filter; then a modelled stall prints the lines the console would show.
//   test_piano_waits           the cases
//   test_piano_waits --sample  also the modelled stall's lines (for the report)
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "piano_waits_core.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define CHECK_STR(got, want) do { if (strcmp((got), (want))) { fprintf(stderr, "FAIL %s:%d:\n  got  %s\n  want %s\n", __FILE__, \
	__LINE__, (got), (want)); failures++; } } while (0)

/* ------------------------------------------------------------------------------------------------ a kernel stack model */
struct stack_model {
	uint64_t lo, hi;               /* the thread's stack [lo, hi) */
	uint64_t *mem;                 /* exactly (hi - lo) bytes: ASan sees a read past it */
	uint64_t fail_at;              /* a frame address whose read fails (nofault copy found no mapping), 0: none */
	unsigned reads;
	bool out_of_stack;             /* the walk asked for a record not wholly inside [lo, hi) */
};

static bool
model_read(void *ctx, uint64_t addr, uint64_t pair[2])
{
	struct stack_model *m = ctx;
	m->reads++;
	if (addr < m->lo || addr + 16 > m->hi || (addr & 7)) {
		m->out_of_stack = true;
		return false;
	}
	if (addr == m->fail_at) {
		return false;
	}
	size_t i = (size_t)(addr - m->lo) / 8;
	pair[0] = m->mem[i];
	pair[1] = m->mem[i + 1];
	return true;
}

static void
model_init(struct stack_model *m, uint64_t lo, size_t bytes)
{
	m->lo = lo;
	m->hi = lo + bytes;
	m->mem = calloc(bytes / 8, 8);
	assert(m->mem);
	m->fail_at = 0;
	m->reads = 0;
	m->out_of_stack = false;
}

static void
model_frame(struct stack_model *m, uint64_t fp, uint64_t next, uint64_t lr)
{
	size_t i = (size_t)(fp - m->lo) / 8;
	m->mem[i] = next;
	m->mem[i + 1] = lr;
}

static void
test_frames(void)
{
	struct stack_model m;
	uint64_t out[PW_FRAMES];
	const uint64_t lo = 0xffffff8000100000ull, size = 0x4000;

	/* a chain of 12 frames: the walk keeps 8 (the saved lr + 7 records) */
	model_init(&m, lo, size);
	for (unsigned i = 0; i < 12; i++) {
		uint64_t fp = lo + 0x100 + 0x200 * i;
		model_frame(&m, fp, i < 11 ? fp + 0x200 : 0, 0xfffffe0007010000ull + i);
	}
	unsigned n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0xfffffe00070000aaull, out);
	CHECK(n == PW_FRAMES);
	CHECK(out[0] == 0xfffffe00070000aaull);
	CHECK(out[1] == 0xfffffe0007010000ull && out[7] == 0xfffffe0007010006ull);
	CHECK(!m.out_of_stack);

	/* the chain ends at fp 0 */
	memset(m.mem, 0, size);
	model_frame(&m, lo + 0x100, lo + 0x300, 0x11);
	model_frame(&m, lo + 0x300, 0, 0x22);
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 3 && out[0] == 0x5 && out[1] == 0x11 && out[2] == 0x22);

	/* a frame pointer that leaves the stack, above and below, is never read */
	memset(m.mem, 0, size);
	m.reads = 0;
	model_frame(&m, lo + 0x100, m.hi, 0x11);              /* next record would start at hi */
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 2 && m.reads == 1 && !m.out_of_stack);
	model_frame(&m, lo + 0x100, m.hi - 8, 0x11);          /* straddles the top */
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 2 && !m.out_of_stack);
	model_frame(&m, lo + 0x100, m.hi - 16, 0x11);         /* the last record that fits */
	model_frame(&m, m.hi - 16, 0, 0x33);
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 3 && out[2] == 0x33 && !m.out_of_stack);
	n = pw_frames(model_read, &m, m.lo, m.hi, lo - 16, 0x5, out);   /* below the stack */
	CHECK(n == 1 && !m.out_of_stack);
	n = pw_frames(model_read, &m, m.lo, m.hi, 0x10, 0x5, out);      /* a user address */
	CHECK(n == 1 && !m.out_of_stack);

	/* misaligned, a loop, a record that goes down */
	memset(m.mem, 0, size);
	model_frame(&m, lo + 0x100, lo + 0x204, 0x11);
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 2);
	model_frame(&m, lo + 0x100, lo + 0x100, 0x11);        /* points at itself */
	m.reads = 0;
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 2 && m.reads == 1);
	model_frame(&m, lo + 0x200, lo + 0x100, 0x11);        /* goes down */
	model_frame(&m, lo + 0x100, lo + 0x200, 0x22);
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x200, 0x5, out);
	CHECK(n == 2);

	/* the nofault read fails: the walk ends there */
	memset(m.mem, 0, size);
	model_frame(&m, lo + 0x100, lo + 0x300, 0x11);
	model_frame(&m, lo + 0x300, lo + 0x500, 0x22);
	m.fail_at = lo + 0x300;
	n = pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0x5, out);
	CHECK(n == 2);
	m.fail_at = 0;

	/* no saved lr, or a stack too small for one record: no frames, no read */
	m.reads = 0;
	CHECK(pw_frames(model_read, &m, m.lo, m.hi, lo + 0x100, 0, out) == 0);
	CHECK(pw_frames(model_read, &m, m.lo, m.lo + 8, m.lo, 0x5, out) == 0);
	CHECK(pw_frames(model_read, &m, m.hi, m.lo, m.lo, 0x5, out) == 0);
	CHECK(m.reads == 0);

	/* fuzz: random words everywhere; the walk never asks for anything outside the stack and always ends */
	uint64_t seed = 0x9e3779b97f4a7c15ull;
	for (unsigned round = 0; round < 20000; round++) {
		for (size_t i = 0; i < size / 8; i++) {
			seed = seed * 6364136223846793005ull + 1442695040888963407ull;
			uint64_t r = seed >> 11;
			/* a mix: in-stack aligned, in-stack unaligned, near the edges, anywhere */
			switch (r & 3) {
			case 0: m.mem[i] = lo + ((r >> 2) % size & ~7ull); break;
			case 1: m.mem[i] = lo + (r >> 2) % (size + 64) - 32; break;
			case 2: m.mem[i] = m.hi - 16 + ((r >> 2) & 31) - 8; break;
			default: m.mem[i] = r; break;
			}
		}
		m.out_of_stack = false;
		m.fail_at = (round % 7 == 0) ? lo + ((seed >> 20) % size & ~7ull) : 0;
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		n = pw_frames(model_read, &m, m.lo, m.hi, m.mem[(seed >> 40) % (size / 8)], seed | 1, out);
		CHECK(n >= 1 && n <= PW_FRAMES);
		CHECK(!m.out_of_stack);
		if (failures) {
			break;
		}
	}
	free(m.mem);
}

/* ------------------------------------------------------------------------------------------------ fold and lines */
static struct pw_thread
port_wait(uint64_t event, int32_t on_pid, const char *on_name, uint64_t port, uint64_t wait_ms)
{
	struct pw_thread t = { .state = PW_TH_WAIT, .hint = 0x02, .wqtype = 3, .event_kind = PW_EV_PERM, .on_kind = PW_ON_PORT,
		               .on_pid = on_pid, .wait_ms = wait_ms, .event = event, .on_id = port, .cont = PW_NOADDR, .nbt = 3,
		               .bt = { 0x1a2b0, 0x1a000, 0x2f00 } };
	pw_copy_name(t.on_name, on_name);
	return t;
}

static struct pw_proc table;

static void
test_fold_and_lines(void)
{
	struct pw_out o;
	char line[PW_LINE];
	pw_out_begin(&o);
	pw_proc_begin(&table, 150, "opendirectoryd");

	/* three identical waits fold; the longest wait stays */
	struct pw_thread a = port_wait(0x55aa, 150, "opendirectoryd", 0x1503, 10);
	struct pw_thread b = a, c = a;
	b.wait_ms = 2500;
	c.wait_ms = 7;
	pw_fold(&table, &a, &o);
	pw_fold(&table, &b, &o);
	pw_fold(&table, &c, &o);
	CHECK(table.ngroups == 1 && table.g[0].count == 3 && table.g[0].t.wait_ms == 2500);
	pw_line_group(&table, &table.g[0], line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x3 state=W wait=2500 event=h:0x55aa kind=port_recv/port on=self/port:0x1503 "
	    "cont=- bt=t+0x1a2b0,t+0x1a000,t+0x2f00");

	/* a different event, owner or frame does not fold */
	struct pw_thread d = a;
	d.event = 0x66bb;
	pw_fold(&table, &d, &o);
	struct pw_thread e = a;
	e.bt[2] = 0x2f04;
	pw_fold(&table, &e, &o);
	CHECK(table.ngroups == 3);

	/* a sync RPC to another process: its thread is the inheritor */
	struct pw_thread f = port_wait(0x77cc, 111, "logd", 0, 31000);
	f.on_kind = PW_ON_THREAD;
	f.on_id = 4242;
	f.state = PW_TH_WAIT | PW_TH_UNINT;
	pw_fold(&table, &f, &o);
	pw_line_group(&table, &table.g[3], line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x1 state=WU wait=31000 event=h:0x77cc kind=port_recv/port on=logd[111]/thread:4242 "
	    "cont=- bt=t+0x1a2b0,t+0x1a000,t+0x2f00");

	/* parked workqueue threads: one event each, folded, event "*"; one alone keeps its event */
	struct pw_thread p1 = { .state = PW_TH_WAIT, .hint = 0x0f, .wqtype = 1, .event_kind = PW_EV_PERM, .on_pid = -1,
		                .event = 0x1000, .cont = 0x6c40, .wait_ms = 400 };
	struct pw_thread p2 = p1;
	p2.event = 0x2000;
	p2.wait_ms = 900;
	pw_fold(&table, &p1, &o);
	pw_fold(&table, &p2, &o);
	CHECK(table.ngroups == 5 && table.g[4].count == 2 && table.g[4].t.wait_ms == 900);
	pw_line_group(&table, &table.g[4], line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x2 state=W wait=900 event=* kind=parked_wq/queue on=- cont=t+0x6c40 bt=-");
	struct pw_group alone = { .t = p1, .count = 1 };
	pw_line_group(&table, &alone, line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x1 state=W wait=400 event=h:0x1000 kind=parked_wq/queue on=- cont=t+0x6c40 bt=-");

	/* a running thread: no wait facts; counted runnable, not blocked */
	struct pw_thread r = { .state = PW_TH_RUN, .on_pid = -1, .cont = PW_NOADDR, .wait_ms = 3 };
	pw_fold(&table, &r, &o);
	pw_line_group(&table, &table.g[5], line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x1 state=R wait=3 event=- kind=- on=- cont=- bt=-");
	CHECK(o.threads == 9 && o.blocked == 8 && o.runnable == 1);
	CHECK(o.longest_ms == 31000 && o.longest_pid == 150);   /* the self-port receives (2500) and parked ones are idle */

	/* idle waits never name the longest */
	struct pw_out idle;
	pw_out_begin(&idle);
	struct pw_thread own = port_wait(1, 150, "opendirectoryd", 0x1503, 99999), set = own;
	set.on_kind = PW_ON_PSET;
	set.on_pid = -1;
	pw_fold(&table, &own, &idle);
	pw_fold(&table, &set, &idle);
	pw_fold(&table, &p1, &idle);
	CHECK(idle.blocked == 3 && idle.longest_pid == -1);
	pw_line_summary(&idle, line, sizeof line);
	CHECK_STR(line, "waits: procs=0 threads=3 blocked=3 runnable=0 longest=-");
	struct pw_thread other = own;
	other.on_pid = 1;                                     /* a port another task receives is not idle */
	other.wait_ms = 5;
	pw_fold(&table, &other, &idle);
	CHECK(idle.longest_pid == 150 && idle.longest_ms == 5);

	/* the other owners and odd values */
	struct pw_thread q = { .state = PW_TH_WAIT | PW_TH_SUSP, .hint = 0x40, .wqtype = 9, .event_kind = PW_EV_TEXT,
		               .on_kind = PW_ON_WORKQ, .on_pid = -1, .event = (uint64_t)(int64_t)-0x40, .on_id = 0xabc,
		               .cont = PW_NOADDR, .nbt = 2, .bt = { PW_NOADDR, 0x10 } };
	struct pw_group gq = { .t = q, .count = 1 };
	pw_line_group(&table, &gq, line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x1 state=WS wait=0 event=t-0x40 kind=hint0x40/wq9 on=workq:0xabc cont=- bt=?,t+0x10");
	static const struct { uint8_t kind; int32_t pid; const char *want; } owners[] = {
		{ PW_ON_PSET, -1, "self/pset" }, { PW_ON_LOCKED_PORT, -1, "locked/port" }, { PW_ON_LOCKED_TS, -1, "locked/ts" },
		{ PW_ON_TS_UNKNOWN, -1, "ts:?" }, { PW_ON_UNREADABLE, -1, "unreadable" }, { PW_ON_PORT, -1, "?/port:0x7" },
		{ PW_ON_PORT, 1, "launchd[1]/port:0x7" }, { PW_ON_NONE, -1, "-" },
	};
	for (unsigned i = 0; i < sizeof owners / sizeof owners[0]; i++) {
		struct pw_group g = { .t = { .state = PW_TH_WAIT, .on_kind = owners[i].kind, .on_pid = owners[i].pid, .on_id = 7,
			                     .cont = PW_NOADDR }, .count = 1 };
		pw_copy_name(g.t.on_name, "launchd");
		char want[PW_LINE];
		snprintf(want, sizeof want, "waits: opendirectoryd[150] x1 state=W wait=0 event=- kind=none/- on=%s cont=- bt=-",
		    owners[i].want);
		pw_line_group(&table, &g, line, sizeof line);
		CHECK_STR(line, want);
	}

	/* a full table: the rest is counted on one line */
	pw_proc_begin(&table, 7, "busy");
	for (unsigned i = 0; i < PW_GROUPS + 5; i++) {
		struct pw_thread t = port_wait(0x100 + i, 7, "busy", 1, i);
		pw_fold(&table, &t, &o);
	}
	CHECK(table.ngroups == PW_GROUPS && table.other == 5 && table.other_wait_ms == PW_GROUPS + 4);
	pw_line_other(&table, line, sizeof line);
	CHECK_STR(line, "waits: busy[7] x5 not folded (more than 48 kinds of wait) longest wait=52");
	pw_line_note(&table, "task lock busy for 20 ms: threads not read", line, sizeof line);
	CHECK_STR(line, "waits: busy[7] task lock busy for 20 ms: threads not read");
}

static void
test_bounds_of_lines(void)
{
	/* the longest line fits PW_LINE; every smaller buffer is cut, never overrun (ASan), and stays terminated */
	struct pw_proc *p = &table;
	pw_proc_begin(p, INT32_MIN, "abcdefghijklmnopqrstuvwxyz0123456789");
	CHECK(strlen(p->name) == PW_NAME - 1);
	struct pw_group g = { .count = UINT32_MAX };
	g.t = (struct pw_thread){ .state = 0xffffffffu, .hint = 0xff, .wqtype = 0xff, .event_kind = PW_EV_PERM, .on_kind = PW_ON_THREAD,
		                  .on_pid = INT32_MAX, .wait_ms = UINT64_MAX, .event = UINT64_MAX, .on_id = UINT64_MAX,
		                  .cont = INT64_MAX, .nbt = PW_FRAMES };
	pw_copy_name(g.t.on_name, "zyxwvutsrqponmlkjihgfedcba98765");
	for (unsigned i = 0; i < PW_FRAMES; i++) {
		g.t.bt[i] = (i & 1) ? INT64_MAX : INT64_MIN + 1;
	}
	char big[PW_LINE];
	size_t len = pw_line_group(p, &g, big, sizeof big);
	CHECK(len == strlen(big) && len + 1 < PW_LINE);
	struct pw_group gr = g;
	gr.t.on_kind = PW_ON_REPLY;
	CHECK(pw_line_group(p, &gr, big, sizeof big) + 1 < PW_LINE);
	len = pw_line_group(p, &g, big, sizeof big);
	for (size_t size = 0; size < 64; size++) {
		char *small = malloc(size ? size : 1);
		assert(small);
		size_t n = pw_line_group(p, &g, small, size);
		if (size) {
			CHECK(n + 1 <= size && strlen(small) == n && !strncmp(small, big, n));
		} else {
			CHECK(n == 0);
		}
		free(small);
	}
	struct pw_out o;
	pw_out_begin(&o);
	o.procs = o.threads = o.blocked = o.runnable = UINT32_MAX;
	o.longest_ms = UINT64_MAX;
	o.longest_pid = INT32_MAX;
	pw_copy_name(o.longest_name, p->name);
	o.more_lines = UINT32_MAX;
	o.more_threads = UINT64_MAX;
	CHECK(pw_line_summary(&o, big, sizeof big) + 1 < PW_LINE);
	CHECK(pw_line_more(&o, big, sizeof big) + 1 < PW_LINE);
}

static void
test_caps_and_summary(void)
{
	struct pw_out o;
	char line[PW_LINE];
	pw_out_begin(&o);
	pw_line_summary(&o, line, sizeof line);
	CHECK_STR(line, "waits: procs=0 threads=0 blocked=0 runnable=0 longest=-");

	/* the line cap */
	unsigned taken = 0;
	for (unsigned i = 0; i < PW_MAX_LINES + 10; i++) {
		taken += pw_take(&o, 10, 2);
	}
	CHECK(taken == PW_MAX_LINES && o.more_lines == 10 && o.more_threads == 20 && o.capped);
	pw_line_more(&o, line, sizeof line);
	CHECK_STR(line, "waits: 10 more lines (20 threads) not printed: output cap (1200 lines, 163840 bytes)");

	/* the byte cap, and nothing after the first refusal even if it would fit */
	pw_out_begin(&o);
	CHECK(pw_take(&o, PW_MAX_BYTES - 101, 1));          /* + its newline */
	CHECK(pw_take(&o, 99, 1));                            /* exactly to the cap */
	CHECK(o.bytes == PW_MAX_BYTES);
	CHECK(!pw_take(&o, 0, 3));
	CHECK(!pw_take(&o, 0, 4));
	CHECK(o.more_lines == 2 && o.more_threads == 7);
	pw_out_begin(&o);
	CHECK(!pw_take(&o, PW_MAX_BYTES, 1));
	CHECK(!pw_take(&o, 1, 1));
	CHECK(o.lines == 0 && o.more_lines == 2);

	o.procs = 181;
	o.threads = 742;
	o.blocked = 731;
	o.runnable = 3;
	o.longest_pid = 150;
	o.longest_ms = 412000;
	pw_copy_name(o.longest_name, "opendirectoryd");
	pw_line_summary(&o, line, sizeof line);
	CHECK_STR(line, "waits: procs=181 threads=742 blocked=731 runnable=3 longest=opendirectoryd[150] 412000");
}

static void
test_names(void)
{
	CHECK(pw_name_match(NULL, "launchd"));
	CHECK(pw_name_match("", "launchd"));
	CHECK(pw_name_match("opendirectoryd", "opendirectoryd"));
	CHECK(pw_name_match("opendir", "opendirectoryd"));
	CHECK(!pw_name_match("opendirectoryd2", "opendirectoryd"));
	CHECK(!pw_name_match("logd", "launchd"));
	char kept[PW_NAME];
	pw_copy_name(kept, "com.apple.WebKit.WebContent.Captive");
	CHECK(strlen(kept) == PW_NAME - 1);
	CHECK(pw_name_match("com.apple.WebKit.WebContent.Captive", kept));   /* the filter is longer than what is kept */
	CHECK(!pw_name_match("com.apple.WebKit.WebCoX", kept));        /* a difference inside what is kept */
	pw_copy_name(kept, NULL);
	CHECK(kept[0] == 0);
	CHECK(pw_hint_name(0x22) && !strcmp(pw_hint_name(0x22), "vme_kunwire") && pw_hint_name(0x23) == NULL);
	CHECK(!strcmp(pw_hint_name(0x0f), "parked_wq") && !strcmp(pw_hint_name(0x15), "parked_bound_wq"));
	CHECK(!strcmp(pw_wqtype_name(6), "selset") && pw_wqtype_name(7) == NULL);
}

/* ------------------------------------------------------------------------------------------------ review 12-24 */
/* proc_name_kdp() as the k27 tree has it (bsd/kern/kern_proc.c:1700): nothing written for a NULL process. */
static unsigned kdp_calls;
static bool kdp_saw_dirty;

static void
model_kdp_name(void *proc, char *buf, int size)
{
	kdp_calls++;
	for (int i = 0; i < size; i++) {
		kdp_saw_dirty |= buf[i] != 0;
	}
	if (proc == NULL) {
		return;
	}
	snprintf(buf, (size_t)size, "%s", (const char *)proc);
}

static void
model_unterminated(void *proc, char *buf, int size)
{
	(void)proc;
	memset(buf, 'x', (size_t)size);           /* a name with no NUL in reach: cut, still terminated */
}

static void
test_review_names(void)
{
	/* 1: a task without a process prints "?", never what the buffer held before; a filter does not match it */
	char out[PW_NAME];
	memset(out, 0xa5, sizeof out);
	kdp_calls = 0;
	kdp_saw_dirty = false;
	pw_name_of(model_kdp_name, NULL, out);
	CHECK(out[0] == 0 && kdp_calls == 0);
	pw_name_of(model_kdp_name, "opendirectoryd", out);
	CHECK(!strcmp(out, "opendirectoryd") && kdp_calls == 1 && !kdp_saw_dirty);
	pw_name_of(model_unterminated, "x", out);
	CHECK(strlen(out) == PW_NAME - 1);
	pw_name_of(model_kdp_name, NULL, out);
	CHECK(out[0] == 0);
	CHECK(!pw_name_match("launchd", out) && pw_name_match(NULL, out));

	char line[PW_LINE];
	struct pw_thread t = port_wait(0x55aa, 0, "", 0x1503, 10);
	memset(t.on_name, 0xa5, sizeof t.on_name);
	pw_name_of(model_kdp_name, NULL, t.on_name);       /* a port the kernel task (no process) receives */
	pw_proc_begin(&table, 150, "opendirectoryd");
	struct pw_group g = { .t = t, .count = 1 };
	pw_line_group(&table, &g, line, sizeof line);
	CHECK_STR(line, "waits: opendirectoryd[150] x1 state=W wait=10 event=h:0x55aa kind=port_recv/port on=?[0]/port:0x1503 "
	    "cont=- bt=t+0x1a2b0,t+0x1a000,t+0x2f00");
}

/* 2: the console's emit: prints a line, or with NULL only answers; Ctrl-C at line abort_at. */
struct model_console {
	unsigned lines, polls, calls_after_stop, abort_at;
	bool stopped;
};

static int
model_emit(const char *line, void *ctx)
{
	struct model_console *c = ctx;
	if (c->stopped) {
		c->calls_after_stop++;
	}
	if (line) {
		c->lines++;
	} else {
		c->polls++;
	}
	if (c->lines + c->polls >= c->abort_at) {
		c->stopped = true;
		return 1;
	}
	return 0;
}

static void
test_review_cancel(void)
{
	char line[] = "waits: x";
	struct pw_out o;

	/* Ctrl-C after the cap: the suppressed lines poll, the walk stops at the first answer, nothing is called after it */
	struct model_console c = { .abort_at = PW_MAX_LINES + 50 };
	pw_out_begin(&o);
	unsigned sent = 0;
	for (; sent < PW_MAX_LINES + 400 && !o.stop; sent++) {
		pw_send(&o, line, strlen(line), 1, model_emit, &c);
	}
	CHECK(o.stop && c.lines == PW_MAX_LINES && c.polls == 50 && c.calls_after_stop == 0);
	CHECK(sent == PW_MAX_LINES + 50 && o.more_lines == 50 && o.capped);
	pw_send(&o, line, strlen(line), 1, model_emit, &c);   /* once stopped, emit is not called again */
	CHECK(c.calls_after_stop == 0 && c.polls == 50);

	/* before the cap: the answer to a printed line stops it */
	struct model_console d = { .abort_at = 3 };
	pw_out_begin(&o);
	for (unsigned i = 0; i < 10; i++) {
		pw_send(&o, line, strlen(line), 1, model_emit, &d);
	}
	CHECK(o.stop && d.lines == 3 && d.polls == 0 && o.lines == 3);

	/* no Ctrl-C: every line past the cap is one poll, none printed */
	struct model_console e = { .abort_at = UINT32_MAX };
	pw_out_begin(&o);
	for (unsigned i = 0; i < PW_MAX_LINES + 7; i++) {
		pw_send(&o, line, strlen(line), 2, model_emit, &e);
	}
	CHECK(!o.stop && e.lines == PW_MAX_LINES && e.polls == 7 && o.more_lines == 7 && o.more_threads == 14);
}

static void
test_review_reply(void)
{
	/* 3: a sync RPC on a special reply port with an empty inheritor chain was "self/port" and idle; now it names the server
	 * the port keeps and counts for longest= */
	char line[PW_LINE];
	struct pw_out o;
	pw_out_begin(&o);
	pw_proc_begin(&table, 163, "xpcproxy");
	struct pw_thread own = port_wait(0x5513c8, 163, "xpcproxy", 0x2a03, 370880);
	CHECK(pw_idle(&own, 163));                             /* an ordinary own-port receive stays idle */

	struct pw_thread rpc = own;
	CHECK(pw_reply_owner(&rpc, 150));
	pw_copy_name(rpc.on_name, "opendirectoryd");            /* piano_waits.c: pw_pid_name() under tasks_threads_lock */
	CHECK(!pw_idle(&rpc, 163));
	pw_fold(&table, &rpc, &o);
	CHECK(o.longest_pid == 163 && o.longest_ms == 370880);
	pw_line_group(&table, &table.g[0], line, sizeof line);
	CHECK_STR(line, "waits: xpcproxy[163] x1 state=W wait=370880 event=h:0x5513c8 kind=port_recv/port "
	    "on=opendirectoryd[150]/reply:0x2a03 cont=- bt=t+0x1a2b0,t+0x1a000,t+0x2f00");

	struct pw_thread gone = own;                            /* the pid is on no listed task */
	CHECK(pw_reply_owner(&gone, 4711));
	struct pw_group g = { .t = gone, .count = 1 };
	pw_line_group(&table, &g, line, sizeof line);
	CHECK(strstr(line, " on=?[4711]/reply:0x2a03 ") != NULL);

	struct pw_thread unset = own;                           /* no send-once right copied out yet: ip_pid 0 */
	CHECK(!pw_reply_owner(&unset, 0));
	CHECK(unset.on_pid == -1 && !pw_idle(&unset, 163));
	g.t = unset;
	pw_line_group(&table, &g, line, sizeof line);
	CHECK(strstr(line, " on=?/reply:0x2a03 ") != NULL);

	struct pw_thread self = own;                            /* an RPC to itself */
	CHECK(pw_reply_owner(&self, 163));
	g.t = self;
	pw_line_group(&table, &g, line, sizeof line);
	CHECK(strstr(line, " on=self/reply:0x2a03 ") != NULL && !pw_idle(&self, 163));

	struct pw_out only;                                     /* longest= names it although it is a wait on its own port */
	pw_out_begin(&only);
	pw_fold(&table, &own, &only);
	CHECK(only.longest_pid == -1);
	pw_fold(&table, &unset, &only);
	CHECK(only.longest_pid == 163);
}

/* ------------------------------------------------------------------------------------------------ a modelled stall */
struct sample_proc {
	int32_t pid;
	const char *name;
	unsigned nthreads;
	struct pw_thread t[6];
};

static int
print_line(const char *line, void *ctx)
{
	(void)ctx;
	printf("%s\n", line);
	return 0;
}

static void
sample(bool show)
{
	/* the 12-23 pad2 picture, as the analysis ranks it (candidate 1): logd waits on a lock, opendirectoryd waits for logd,
	 * xpcproxy (a non-root job) waits for opendirectoryd, launchd idles on its port set. Offsets are made up. */
	struct pw_thread pset = { .state = PW_TH_WAIT, .hint = 0x02, .wqtype = 5, .event_kind = PW_EV_PERM, .on_kind = PW_ON_PSET,
		                  .on_pid = -1, .event = 0x8a3f10, .cont = 0x5d1c48, .wait_ms = 371020 };
	struct pw_thread parked = { .state = PW_TH_WAIT, .hint = 0x0f, .wqtype = 1, .event_kind = PW_EV_PERM, .on_pid = -1,
		                    .event = 0x1, .cont = 0x81a5c0, .wait_ms = 369800 };
	struct pw_thread logd_lock = { .state = PW_TH_WAIT | PW_TH_UNINT, .hint = 0x01, .wqtype = 2, .event_kind = PW_EV_PERM,
		                       .on_kind = PW_ON_THREAD, .on_pid = 111, .on_id = 1893, .event = 0x9c2e40, .cont = PW_NOADDR,
		                       .wait_ms = 370950, .nbt = 8,
		                       .bt = { 0x2c3a1c, 0x2c1f80, 0x2d0044, 0x6a1e30, 0x6a0b14, 0x4f8800, 0x4f73c4, 0x1b0a0c } };
	pw_copy_name(logd_lock.on_name, "logd");
	struct pw_thread od_rpc = port_wait(0x5512a0, 111, "logd", 0, 370940);
	od_rpc.on_kind = PW_ON_THREAD;
	od_rpc.on_id = 1893;
	struct pw_thread xp_rpc = port_wait(0x5513c8, 150, "opendirectoryd", 0, 370880);
	xp_rpc.on_kind = PW_ON_THREAD;
	xp_rpc.on_id = 2011;
	pw_copy_name(xp_rpc.on_name, "opendirectoryd");
	pw_copy_name(od_rpc.on_name, "logd");
	struct sample_proc procs[] = {
		{ 1, "launchd", 5, { pset, parked, parked, parked, parked } },
		{ 111, "logd", 4, { logd_lock, logd_lock, parked, pset } },
		{ 150, "opendirectoryd", 3, { od_rpc, od_rpc, parked } },
		{ 163, "xpcproxy", 1, { xp_rpc } },
		{ 164, "xpcproxy", 1, { xp_rpc } },
	};
	struct pw_out o;
	char line[PW_LINE];
	pw_out_begin(&o);
	for (unsigned i = 0; i < sizeof procs / sizeof procs[0]; i++) {
		pw_proc_begin(&table, procs[i].pid, procs[i].name);
		o.procs++;
		for (unsigned j = 0; j < procs[i].nthreads; j++) {
			struct pw_thread t = procs[i].t[j];
			t.event += j;           /* each parked thread its own event */
			if (t.hint != 0x0f) {
				t.event -= j;
			}
			pw_fold(&table, &t, &o);
		}
		for (uint32_t k = 0; k < table.ngroups; k++) {
			size_t len = pw_line_group(&table, &table.g[k], line, sizeof line);
			if (pw_take(&o, len, table.g[k].count) && show) {
				print_line(line, NULL);
			}
		}
	}
	pw_line_summary(&o, line, sizeof line);
	if (show) {
		print_line(line, NULL);
	}
	CHECK(o.procs == 5 && o.threads == 14 && o.blocked == 14 && o.lines == 9);
	CHECK(o.longest_pid == 111 && o.longest_ms == 370950);   /* launchd's port set (371020) is idle */
}

int
main(int argc, char **argv)
{
	bool show = argc > 1 && !strcmp(argv[1], "--sample");
	test_frames();
	test_fold_and_lines();
	test_bounds_of_lines();
	test_caps_and_summary();
	test_names();
	test_review_names();
	test_review_cancel();
	test_review_reply();
	sample(show);
	if (failures) {
		fprintf(stderr, "test_piano_waits: %d failures\n", failures);
		return 1;
	}
	printf("test_piano_waits: frames (bounds, loops, faults, 20000 fuzzed stacks), fold, lines, caps, names, "
	    "unset names, Ctrl-C past the cap, special reply owner, sample: all passed\n");
	return 0;
}
