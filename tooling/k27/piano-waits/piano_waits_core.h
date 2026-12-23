// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * k27 0177: the pure part of piano_print_waits() (piano_waits.c): the kernel frame walk inside the thread's own stack, the fold
 * of identical threads, the lines and the output caps. Integers and characters only: the host test (UniXNU-piano
 * tooling/k27/piano-waits) compiles this header byte for byte, with the kernel's reads replaced by a model.
 *
 * One line per folded group, then at most one "more" line and the summary:
 *   waits: <proc>[pid] x<threads> state=<RWUSTI> wait=<ms> event=<t+off|h:perm|-> kind=<hint>/<waitq> on=<owner> cont=<t+off|->
 *          bt=<t+off,...|->
 *   waits: N more lines (M threads) not printed: output cap (L lines, B bytes)
 *   waits: procs=N threads=N blocked=N runnable=N longest=<proc>[pid] <ms>   (the longest wait that is not idle: pw_idle)
 * t+off is an offset from the kernel's text base (vm_kernel_stext): add the unstripped kernel's __TEXT address to symbolicate.
 * h:perm is a heap address as stackshot gives it (VM_KERNEL_UNSLIDE_OR_PERM). on= is self/port:NAME (the thread's own task
 * receives), proc[pid]/port:NAME (another task receives), proc[pid]/thread:TID (a turnstile's inheritor thread),
 * proc[pid]/reply:NAME (a sync RPC on the special reply port NAME, its inheritor chain empty: the server is the pid the port
 * keeps; ?[pid] when that pid is on no listed task, ?/reply:NAME when the port keeps none), self/pset, workq:perm, locked/port,
 * locked/ts (the wait queue's lock was held when read), ts:? (no inheritor), unreadable, or -.
 */
#ifndef PIANO_WAITS_CORE_H
#define PIANO_WAITS_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PW_FRAMES     8u                 /* kernel return addresses per thread */
#define PW_NAME       24u                /* bytes of a process name kept, with its NUL */
#define PW_GROUPS     48u                /* folded lines per process; the threads beyond are counted on one line */
#define PW_HOPS       8u                 /* turnstile inheritor hops followed */
#define PW_LINE       448u               /* the longest line, with its NUL */
#define PW_MAX_LINES  1200u              /* output caps, then one "more" line */
#define PW_MAX_BYTES  (160u * 1024u)
#define PW_MAX_THREADS 16384u            /* threads read in one call */
#define PW_NOADDR     INT64_MIN          /* an address outside the kernel collection */

/* thread->state bits (osfmk/kern/thread.h TH_*; piano_waits.c asserts they agree) */
#define PW_TH_WAIT    0x01u
#define PW_TH_SUSP    0x02u
#define PW_TH_RUN     0x04u
#define PW_TH_UNINT   0x08u
#define PW_TH_TERM    0x10u
#define PW_TH_IDLE    0x80u

enum pw_event_kind { PW_EV_NONE, PW_EV_TEXT, PW_EV_PERM };
enum pw_on { PW_ON_NONE, PW_ON_PORT, PW_ON_PSET, PW_ON_THREAD, PW_ON_WORKQ, PW_ON_LOCKED_PORT, PW_ON_LOCKED_TS, PW_ON_TS_UNKNOWN,
	     PW_ON_UNREADABLE, PW_ON_REPLY };

/* One thread as the walk read it. Everything but wait_ms is the fold key. */
struct pw_thread {
	uint32_t state;              /* PW_TH_* */
	uint8_t  hint;               /* block_hint_t (osfmk/kern/block_hint.h) */
	uint8_t  wqtype;             /* WQT_* of the wait queue, 0 without one */
	uint8_t  event_kind;         /* enum pw_event_kind */
	uint8_t  on_kind;            /* enum pw_on */
	uint8_t  nbt;
	int32_t  on_pid;             /* the owner's pid, -1 when it is no live task (PW_ON_REPLY: the pid the port keeps, or -1) */
	uint64_t wait_ms;            /* blocked: since it was switched off; otherwise since it was made runnable */
	uint64_t event;              /* a text offset (PW_EV_TEXT, as int64) or the permuted value (PW_EV_PERM) */
	uint64_t on_id;              /* port name, thread id, or the permuted workqueue */
	int64_t  cont;               /* text offset of the continuation, PW_NOADDR without one */
	int64_t  bt[PW_FRAMES];      /* text offsets */
	char     on_name[PW_NAME];
};

struct pw_group {
	struct pw_thread t;          /* the first thread's facts, t.wait_ms the longest */
	uint32_t count;
};

/* The fold table of one process. */
struct pw_proc {
	int32_t  pid;
	char     name[PW_NAME];
	uint32_t ngroups;
	uint32_t other;              /* threads that found the table full */
	uint64_t other_wait_ms;
	struct pw_group g[PW_GROUPS];
};

/* The output budget and the summary's totals over one call. */
struct pw_out {
	uint32_t lines, bytes;
	uint32_t more_lines;
	uint64_t more_threads;
	bool     capped, stop;
	uint32_t procs, threads, blocked, runnable;
	uint64_t longest_ms;
	int32_t  longest_pid;
	char     longest_name[PW_NAME];
};

/* ------------------------------------------------------------------------------------------------ bounded text */
struct pw_buf {
	char  *p;
	size_t size, len;            /* len < size always; p[len] == 0 */
};

static inline void
pw_c(struct pw_buf *b, char c)
{
	if (b->len + 1 < b->size) {
		b->p[b->len++] = c;
		b->p[b->len] = 0;
	}
}

static inline void
pw_s(struct pw_buf *b, const char *s)
{
	for (size_t i = 0; s[i]; i++) {
		pw_c(b, s[i]);
	}
}

static inline void
pw_u(struct pw_buf *b, uint64_t v)
{
	char d[21];
	unsigned n = 0;
	do {
		d[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && n < sizeof d);
	while (n) {
		pw_c(b, d[--n]);
	}
}

static inline void
pw_x(struct pw_buf *b, uint64_t v)
{
	char d[17];
	unsigned n = 0;
	do {
		d[n++] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v && n < sizeof d);
	pw_s(b, "0x");
	while (n) {
		pw_c(b, d[--n]);
	}
}

static inline void
pw_i(struct pw_buf *b, int64_t v)
{
	if (v < 0) {
		pw_c(b, '-');
		pw_u(b, (uint64_t)0 - (uint64_t)v);
	} else {
		pw_u(b, (uint64_t)v);
	}
}

/* A text offset: t+0x1234, t-0x10 (below the text base), ? (outside the collection). */
static inline void
pw_off(struct pw_buf *b, int64_t off)
{
	if (off == PW_NOADDR) {
		pw_c(b, '?');
	} else if (off < 0) {
		pw_s(b, "t-");
		pw_x(b, (uint64_t)0 - (uint64_t)off);
	} else {
		pw_s(b, "t+");
		pw_x(b, (uint64_t)off);
	}
}

/* ------------------------------------------------------------------------------------------------ names */
static inline const char *
pw_hint_name(uint8_t hint)
{
	/* kThreadWait* in osfmk/kern/block_hint.h, by value 0x00..0x22 */
	static const char *const names[] = {
		"none", "kmutex", "port_recv", "pset_recv", "port_send", "port_send_transit", "semaphore", "krwlock_read",
		"krwlock_write", "krwlock_upgrade", "ulock", "pthread_mutex", "pthread_rwlock_read", "pthread_rwlock_write",
		"pthread_cond", "parked_wq", "workloop_sync", "on_process", "sleep_inheritor", "eventlink", "compressor",
		"parked_bound_wq", "page_busy", "plreq", "pager_ready", "paging_activity", "mapping", "memory_blocked", "paging",
		"pagein_throttle", "exclave_core", "exclave_kit", "vme_excl", "vme_shared", "vme_kunwire",
	};
	return hint < sizeof names / sizeof names[0] ? names[hint] : NULL;
}

static inline const char *
pw_wqtype_name(uint8_t type)
{
	/* WQT_* in osfmk/kern/waitq.h */
	static const char *const names[] = { "-", "queue", "turnstile", "port", "select", "pset", "selset" };
	return type < sizeof names / sizeof names[0] ? names[type] : NULL;
}

static inline void
pw_state(struct pw_buf *b, uint32_t st)
{
	size_t at = b->len;
	if (st & PW_TH_RUN) {
		pw_c(b, 'R');
	}
	if (st & PW_TH_WAIT) {
		pw_c(b, 'W');
	}
	if (st & PW_TH_UNINT) {
		pw_c(b, 'U');
	}
	if (st & PW_TH_SUSP) {
		pw_c(b, 'S');
	}
	if (st & PW_TH_TERM) {
		pw_c(b, 'T');
	}
	if (st & PW_TH_IDLE) {
		pw_c(b, 'I');
	}
	if (b->len == at) {
		pw_c(b, '-');
	}
}

/* A process filter: NULL or "" takes all, else a prefix of the name (of its first PW_NAME - 1 characters). */
static inline bool
pw_name_match(const char *filter, const char *name)
{
	if (filter == NULL) {
		return true;
	}
	for (size_t i = 0; filter[i]; i++) {
		if (i + 1 >= PW_NAME) {
			return true;         /* the kept name ends here */
		}
		if (name[i] != filter[i]) {
			return false;
		}
	}
	return true;
}

static inline void
pw_copy_name(char dst[PW_NAME], const char *src)
{
	size_t i = 0;
	for (; src != NULL && src[i] && i + 1 < PW_NAME; i++) {
		dst[i] = src[i];
	}
	dst[i] = 0;
}

/*
 * A task's name into out: "" when it has no process. fn is proc_name_kdp(), which returns without writing anything for a NULL
 * process (bsd/kern/kern_proc.c:1700), so the buffer starts zeroed and fn is called only with a process.
 */
typedef void (*pw_name_fn)(void *proc, char *buf, int size);

static inline void
pw_name_of(pw_name_fn fn, void *proc, char out[PW_NAME])
{
	char raw[PW_NAME] = { 0 };
	if (proc != NULL) {
		fn(proc, raw, (int)sizeof raw);
	}
	raw[PW_NAME - 1] = 0;
	pw_copy_name(out, raw);
}

/* ------------------------------------------------------------------------------------------------ frames */
/*
 * The kernel frame chain of a blocked thread, inside its own kernel stack [lo, hi): lr is the return address saved at the
 * switch, fp the saved frame pointer. A frame record {next fp, lr} is read only when it lies wholly inside the stack, is 8-byte
 * aligned and above the previous one (the stack grows down, so a caller's frame is higher); read() may fail (nofault copy), and
 * then the walk ends. Returns the addresses stored in out, at most PW_FRAMES.
 */
typedef bool (*pw_read_pair_fn)(void *ctx, uint64_t addr, uint64_t pair[2]);

static inline unsigned
pw_frames(pw_read_pair_fn read, void *ctx, uint64_t lo, uint64_t hi, uint64_t fp, uint64_t lr, uint64_t out[PW_FRAMES])
{
	unsigned n = 0;
	uint64_t prev = 0;
	if (lr == 0 || hi <= lo || hi - lo < 16) {
		return 0;
	}
	out[n++] = lr;
	while (n < PW_FRAMES) {
		uint64_t pair[2];
		if (fp == 0 || (fp & 7) || fp < lo || fp > hi - 16 || (prev && fp <= prev)) {
			break;
		}
		if (!read(ctx, fp, pair) || pair[1] == 0) {
			break;
		}
		out[n++] = pair[1];
		prev = fp;
		fp = pair[0];
	}
	return n;
}

/* ------------------------------------------------------------------------------------------------ fold */
static inline void
pw_proc_begin(struct pw_proc *p, int32_t pid, const char *name)
{
	p->pid = pid;
	pw_copy_name(p->name, name);
	p->ngroups = 0;
	p->other = 0;
	p->other_wait_ms = 0;
}

/* Parked workqueue threads each wait on an event of their own: their event is not part of the key. */
static inline bool
pw_event_in_key(const struct pw_thread *t)
{
	return t->hint != 0x0f && t->hint != 0x15;   /* kThreadWaitParkedWorkQueue, kThreadWaitParkedBoundWorkQueue */
}

static inline bool
pw_same(const struct pw_thread *a, const struct pw_thread *b)
{
	if (a->state != b->state || a->hint != b->hint || a->wqtype != b->wqtype || a->event_kind != b->event_kind ||
	    a->on_kind != b->on_kind || a->on_pid != b->on_pid || a->on_id != b->on_id || a->cont != b->cont || a->nbt != b->nbt) {
		return false;
	}
	if (pw_event_in_key(a) && a->event != b->event) {
		return false;
	}
	for (unsigned i = 0; i < a->nbt && i < PW_FRAMES; i++) {
		if (a->bt[i] != b->bt[i]) {
			return false;
		}
	}
	for (unsigned i = 0; i < PW_NAME; i++) {
		if (a->on_name[i] != b->on_name[i]) {
			return false;
		}
		if (!a->on_name[i]) {
			break;
		}
	}
	return true;
}

/*
 * An idle wait: a parked workqueue thread, or a receive on a port set or on a port the thread's own task receives (a server
 * waiting for work). The summary's longest= leaves these out, so it names the longest wait for someone else. A wait on a
 * special reply port (PW_ON_REPLY) is an outstanding RPC, never idle, whether or not its server was found.
 */
static inline bool
pw_idle(const struct pw_thread *t, int32_t pid)
{
	return !pw_event_in_key(t) || t->on_kind == PW_ON_PSET || (t->on_kind == PW_ON_PORT && t->on_pid == pid);
}

/*
 * A wait on a special reply port whose receive turnstile's inheritor chain gave no answer (piano_waits.c, as stackshot's
 * kdp_turnstile_traverse_inheritor_chain falls back, kern/turnstile.c:3388): the server is the pid the port keeps (ip_pid, 0
 * before a send-once right was copied out). Returns whether that pid is to be named.
 */
static inline bool
pw_reply_owner(struct pw_thread *t, int32_t reply_pid)
{
	t->on_kind = PW_ON_REPLY;
	t->on_pid = reply_pid > 0 ? reply_pid : -1;
	t->on_name[0] = 0;
	return reply_pid > 0;
}

static inline void
pw_fold(struct pw_proc *p, const struct pw_thread *t, struct pw_out *o)
{
	bool blocked = (t->state & PW_TH_WAIT) && !(t->state & PW_TH_RUN);
	o->threads++;
	if (blocked) {
		o->blocked++;
		if (!pw_idle(t, p->pid) && (t->wait_ms > o->longest_ms || o->longest_pid < 0)) {
			o->longest_ms = t->wait_ms;
			o->longest_pid = p->pid;
			pw_copy_name(o->longest_name, p->name);
		}
	} else if (t->state & PW_TH_RUN) {
		o->runnable++;
	}
	for (uint32_t i = 0; i < p->ngroups; i++) {
		struct pw_group *g = &p->g[i];
		if (pw_same(&g->t, t)) {
			g->count++;
			if (t->wait_ms > g->t.wait_ms) {
				g->t.wait_ms = t->wait_ms;
			}
			return;
		}
	}
	if (p->ngroups < PW_GROUPS) {
		p->g[p->ngroups].t = *t;
		p->g[p->ngroups].count = 1;
		p->ngroups++;
	} else {
		p->other++;
		if (t->wait_ms > p->other_wait_ms) {
			p->other_wait_ms = t->wait_ms;
		}
	}
}

/* ------------------------------------------------------------------------------------------------ lines */
static inline void
pw_proc_tag(struct pw_buf *b, const char *name, int32_t pid)
{
	pw_s(b, name[0] ? name : "?");
	pw_c(b, '[');
	pw_i(b, pid);
	pw_c(b, ']');
}

static inline void
pw_on(struct pw_buf *b, const struct pw_proc *p, const struct pw_thread *t)
{
	bool self = t->on_pid >= 0 && t->on_pid == p->pid;
	switch (t->on_kind) {
	case PW_ON_PORT:
	case PW_ON_THREAD:
	case PW_ON_REPLY:
		if (self) {
			pw_s(b, "self");
		} else if (t->on_pid >= 0) {
			pw_proc_tag(b, t->on_name, t->on_pid);
		} else {
			pw_c(b, '?');
		}
		if (t->on_kind == PW_ON_PORT) {
			pw_s(b, "/port:");
			pw_x(b, t->on_id);
		} else if (t->on_kind == PW_ON_REPLY) {
			pw_s(b, "/reply:");
			pw_x(b, t->on_id);
		} else {
			pw_s(b, "/thread:");
			pw_u(b, t->on_id);
		}
		break;
	case PW_ON_PSET:
		pw_s(b, "self/pset");
		break;
	case PW_ON_WORKQ:
		pw_s(b, "workq:");
		pw_x(b, t->on_id);
		break;
	case PW_ON_LOCKED_PORT:
		pw_s(b, "locked/port");
		break;
	case PW_ON_LOCKED_TS:
		pw_s(b, "locked/ts");
		break;
	case PW_ON_TS_UNKNOWN:
		pw_s(b, "ts:?");
		break;
	case PW_ON_UNREADABLE:
		pw_s(b, "unreadable");
		break;
	default:
		pw_c(b, '-');
		break;
	}
}

static inline size_t
pw_line_group(const struct pw_proc *p, const struct pw_group *g, char *buf, size_t size)
{
	struct pw_buf b = { buf, size, 0 };
	const struct pw_thread *t = &g->t;
	const char *name;
	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	pw_s(&b, "waits: ");
	pw_proc_tag(&b, p->name, p->pid);
	pw_s(&b, " x");
	pw_u(&b, g->count);
	pw_s(&b, " state=");
	pw_state(&b, t->state);
	pw_s(&b, " wait=");
	pw_u(&b, t->wait_ms);
	pw_s(&b, " event=");
	if (t->event_kind == PW_EV_TEXT) {
		pw_off(&b, (int64_t)t->event);
	} else if (t->event_kind == PW_EV_PERM && !pw_event_in_key(t) && g->count > 1) {
		pw_s(&b, "*");               /* folded parked threads: each had its own */
	} else if (t->event_kind == PW_EV_PERM) {
		pw_s(&b, "h:");
		pw_x(&b, t->event);
	} else {
		pw_c(&b, '-');
	}
	pw_s(&b, " kind=");
	if (t->state & PW_TH_WAIT) {
		if ((name = pw_hint_name(t->hint)) != NULL) {
			pw_s(&b, name);
		} else {
			pw_s(&b, "hint");
			pw_x(&b, t->hint);
		}
		pw_c(&b, '/');
		if ((name = pw_wqtype_name(t->wqtype)) != NULL) {
			pw_s(&b, name);
		} else {
			pw_s(&b, "wq");
			pw_u(&b, t->wqtype);
		}
	} else {
		pw_c(&b, '-');
	}
	pw_s(&b, " on=");
	pw_on(&b, p, t);
	pw_s(&b, " cont=");
	if (t->cont == PW_NOADDR) {
		pw_c(&b, '-');
	} else {
		pw_off(&b, t->cont);
	}
	pw_s(&b, " bt=");
	if (t->nbt == 0) {
		pw_c(&b, '-');
	}
	for (unsigned i = 0; i < t->nbt && i < PW_FRAMES; i++) {
		if (i) {
			pw_c(&b, ',');
		}
		pw_off(&b, t->bt[i]);
	}
	return b.len;
}

static inline size_t
pw_line_other(const struct pw_proc *p, char *buf, size_t size)
{
	struct pw_buf b = { buf, size, 0 };
	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	pw_s(&b, "waits: ");
	pw_proc_tag(&b, p->name, p->pid);
	pw_s(&b, " x");
	pw_u(&b, p->other);
	pw_s(&b, " not folded (more than ");
	pw_u(&b, PW_GROUPS);
	pw_s(&b, " kinds of wait) longest wait=");
	pw_u(&b, p->other_wait_ms);
	return b.len;
}

static inline size_t
pw_line_note(const struct pw_proc *p, const char *what, char *buf, size_t size)
{
	struct pw_buf b = { buf, size, 0 };
	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	pw_s(&b, "waits: ");
	pw_proc_tag(&b, p->name, p->pid);
	pw_c(&b, ' ');
	pw_s(&b, what);
	return b.len;
}

static inline size_t
pw_line_more(const struct pw_out *o, char *buf, size_t size)
{
	struct pw_buf b = { buf, size, 0 };
	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	pw_s(&b, "waits: ");
	pw_u(&b, o->more_lines);
	pw_s(&b, " more lines (");
	pw_u(&b, o->more_threads);
	pw_s(&b, " threads) not printed: output cap (");
	pw_u(&b, PW_MAX_LINES);
	pw_s(&b, " lines, ");
	pw_u(&b, PW_MAX_BYTES);
	pw_s(&b, " bytes)");
	return b.len;
}

static inline size_t
pw_line_summary(const struct pw_out *o, char *buf, size_t size)
{
	struct pw_buf b = { buf, size, 0 };
	if (size == 0) {
		return 0;
	}
	buf[0] = 0;
	pw_s(&b, "waits: procs=");
	pw_u(&b, o->procs);
	pw_s(&b, " threads=");
	pw_u(&b, o->threads);
	pw_s(&b, " blocked=");
	pw_u(&b, o->blocked);
	pw_s(&b, " runnable=");
	pw_u(&b, o->runnable);
	pw_s(&b, " longest=");
	if (o->longest_pid >= 0) {
		pw_proc_tag(&b, o->longest_name, o->longest_pid);
		pw_c(&b, ' ');
		pw_u(&b, o->longest_ms);
	} else {
		pw_c(&b, '-');
	}
	return b.len;
}

static inline void
pw_out_begin(struct pw_out *o)
{
	*o = (struct pw_out){ .longest_pid = -1 };
}

/*
 * Whether a line of len bytes may still go out; once one did not fit, none does (the count goes to the "more" line).
 * nthreads: the threads the line stands for.
 */
static inline bool
pw_take(struct pw_out *o, size_t len, uint64_t nthreads)
{
	if (!o->capped && o->lines < PW_MAX_LINES && (uint64_t)o->bytes + len + 1 <= PW_MAX_BYTES) {
		o->lines++;
		o->bytes += (uint32_t)(len + 1);
		return true;
	}
	o->capped = true;
	o->more_lines++;
	o->more_threads += nthreads;
	return false;
}

/*
 * One line to emit, or past the cap a poll: emit(NULL, ctx) prints nothing and only answers whether to stop, so Ctrl-C still
 * ends a walk whose lines no longer go out. A nonzero answer stops the walk (o->stop).
 */
typedef int (*pw_emit_fn)(const char *line, void *ctx);

static inline void
pw_send(struct pw_out *o, const char *line, size_t len, uint64_t nthreads, pw_emit_fn emit, void *ctx)
{
	if (o->stop) {
		return;
	}
	if (emit(pw_take(o, len, nthreads) ? line : NULL, ctx)) {
		o->stop = true;
	}
}

#endif /* PIANO_WAITS_CORE_H */
