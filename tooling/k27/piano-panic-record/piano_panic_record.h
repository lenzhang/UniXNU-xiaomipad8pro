/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 Leo Zhang.
 * The retained mailbox in the cvp carve-out (0x9cb00000, 7 MiB): the console ring and the panic record.
 * Plain C, no kernel service: compiled by osfmk/console/serial_console.c and by the host tests.
 *
 * What a reset does to this RAM (measured, 482 recorded mailboxes): a 1 bit is lost with probability 0.10 to 0.70 (median
 * 0.47, one value per reset), a 0 bit reads as 1 with probability 1/128 always. The same cells fail again at the next reset,
 * so several resets in a row cost little more than the worst one. A majority of the copies is therefore the wrong vote:
 * every reader here puts its threshold between the two measured rates.
 *
 *   0x000000  the ring's header, then the ring PPR_RING_COPIES times (PPR_RING_BYTES in all)
 *   0x510000  from a panic on: PPR_FRAMES frames of the record, over the ring's last copies
 *
 * One frame holds both slots once: BEGIN (the panic string and the console before it, written on entry to panic) and LOG
 * (the panic log, written when it is complete; a second panic before that writes its own string there).
 */
#ifndef PIANO_PANIC_RECORD_H
#define PIANO_PANIC_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PPR_CVP_BASE            0x9cb00000ull
#define PPR_CVP_BYTES           0x700000u
#define PPR_RING_BYTES          0x6f0000u
#define PPR_RING_HDR            256u
#define PPR_RING_COPIES         11u
#define PPR_RING_PANIC_COPIES   8u              /* what the record leaves of them */
#define PPR_RING_CAP            ((PPR_RING_BYTES - PPR_RING_HDR) / PPR_RING_COPIES)
#define PPR_RING_SIG            0x52474244u     /* "DBGR" */
#define PPR_RING_PAIRS          27u             /* {start, size} at words 4 + 2k */
#define PPR_AREA                0x510000u
#define PPR_FRAME               0x4000u
#define PPR_FRAMES              124u
#define PPR_FRAMES_SURE         12u
#define PPR_VERSION             1u
#define PPR_STRING_BYTES        1024u           /* the panic string with its NUL */

enum ppr_slot { PPR_BEGIN, PPR_LOG, PPR_SLOTS };
#define PPR_BEGIN_BYTES         0x1000u
#define PPR_LOG_BYTES           0x3000u
#define PPR_HEAD_BYTES          64u
#define PPR_BEGIN_TEXT          (PPR_BEGIN_BYTES - PPR_HEAD_BYTES)
#define PPR_LOG_TEXT            (PPR_LOG_BYTES - PPR_HEAD_BYTES)

_Static_assert(PPR_AREA + PPR_FRAMES * PPR_FRAME == PPR_CVP_BYTES, "the frames end with the carve-out");
_Static_assert(PPR_RING_HDR + PPR_RING_PANIC_COPIES * PPR_RING_CAP <= PPR_AREA, "the kept ring copies end below the frames");
_Static_assert(PPR_BEGIN_BYTES + PPR_LOG_BYTES == PPR_FRAME, "the slots fill a frame");
_Static_assert(4 + 2 * PPR_RING_PAIRS <= 58, "the pairs end below the boot mark's words");

struct ppr_head {
	uint64_t calib[2];      /* 64 ones and 64 zeros: which frames count, and where the vote's threshold is */
	uint32_t version;
	uint32_t boot;          /* the ring header's boot mark at the time */
	uint32_t uptime_ms;
	uint32_t panics;        /* 1 the first panic, 2 a second one's string or log in LOG */
	uint32_t bytes;         /* text in the slot */
	uint32_t total;         /* text there was */
	uint32_t string;        /* BEGIN: the panic string's part of the text, the console follows */
	uint32_t text_crc;
	uint32_t spare[3];
	uint32_t head_crc;
};
_Static_assert(sizeof(struct ppr_head) == PPR_HEAD_BYTES, "the head's layout");
_Static_assert(offsetof(struct ppr_head, head_crc) == PPR_HEAD_BYTES - 4, "the CRC is the last word");

#define PPR_CALIB0              0xc3a55a3c96f0690full
#define PPR_CALIB1              0x3c5aa5c3690f96f0ull   /* its complement: 128 cells, half of them ones */

/* The includer defines PPR_NOW(), a clock for ppr_log_claim(). The tests replace the store to stop a writer at any point. */
#ifndef PPR_STORE
#define PPR_STORE(p, v)         (*(p) = (v))
#endif
#ifndef PPR_BARRIER
#if defined(__aarch64__) || defined(__arm64__)
#define PPR_BARRIER()           __asm__ volatile ("dsb sy" ::: "memory")
#else
#define PPR_BARRIER()           __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
#endif

static inline uint32_t
ppr_crc(const void *data, uint32_t bytes)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = ~0u;
	for (uint32_t i = 0; i < bytes; ++i) {
		crc ^= p[i];
		for (unsigned b = 0; b < 8; ++b) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

static inline uint32_t
ppr_slot_text(enum ppr_slot slot)
{
	return slot == PPR_BEGIN ? PPR_BEGIN_TEXT : PPR_LOG_TEXT;
}

static inline volatile uint64_t *
ppr_at(volatile uint64_t *area, uint32_t frame, enum ppr_slot slot)
{
	return area + (frame * PPR_FRAME + (slot == PPR_BEGIN ? 0 : PPR_BEGIN_BYTES)) / 8;
}

/* `text` is 8-byte aligned and holds the slot's text size. A frame's calibration is stored last, so a writer that is stopped
 * leaves whole frames and at most one the reader does not count. */
static inline void
ppr_write(volatile uint64_t *area, enum ppr_slot slot, struct ppr_head *head, const uint8_t *text)
{
	union { struct ppr_head h; uint64_t w[PPR_HEAD_BYTES / 8]; } u;
	const uint64_t *body = (const uint64_t *)(const void *)text;
	const uint32_t words = (head->bytes + 7) / 8;

	head->calib[0] = PPR_CALIB0;
	head->calib[1] = PPR_CALIB1;
	head->version = PPR_VERSION;
	head->text_crc = ppr_crc(text, head->bytes);
	head->head_crc = ppr_crc(head, offsetof(struct ppr_head, head_crc));
	u.h = *head;
	for (uint32_t f = 0; f < PPR_FRAMES; ++f) {
		volatile uint64_t *p = ppr_at(area, f, slot);
		PPR_STORE(p, 0);
		PPR_STORE(p + 1, 0);
		PPR_BARRIER();
		for (uint32_t w = 0; w < words; ++w) {
			PPR_STORE(p + PPR_HEAD_BYTES / 8 + w, body[w]);
		}
		for (uint32_t w = 2; w < PPR_HEAD_BYTES / 8; ++w) {
			PPR_STORE(p + w, u.w[w]);
		}
		PPR_BARRIER();
		PPR_STORE(p + 1, u.w[1]);
		PPR_STORE(p, u.w[0]);
		PPR_BARRIER();
	}
}

/* ---- which CPU writes what. The first panic has BEGIN. LOG has one writer at a time, and the finished log is its last. */

struct ppr_gate {
	uint64_t first;         /* the thread of the first panic (it can still change its CPU) */
	uint32_t panics;        /* entries to panic */
	uint32_t owner;         /* LOG and the buffer of its text are taken */
	uint32_t done;          /* LOG holds the finished panic log */
};

/* The how-manieth panic this is. */
static inline uint32_t
ppr_enter(struct ppr_gate *g, uint64_t thread)
{
	uint32_t nth = __atomic_add_fetch(&g->panics, 1, __ATOMIC_RELAXED);
	if (nth == 1) {
		__atomic_store_n(&g->first, thread, __ATOMIC_RELEASE);
	}
	return nth;
}

/* The log's `panics`: a later panic can reach the debugger before the first one, and then the only log there is is its own. */
static inline uint32_t
ppr_log_panics(const struct ppr_gate *g, uint64_t thread)
{
	uint64_t first = __atomic_load_n(&g->first, __ATOMIC_ACQUIRE);
	return first && first != thread ? 2 : 1;
}

/* LOG for the caller, until PPR_NOW() is `limit` (0: no wait). Without it the caller writes nothing: the log is finished, or
 * another CPU is in the middle of its text. */
static inline bool
ppr_log_claim(struct ppr_gate *g, uint64_t limit)
{
	for (;;) {
		uint32_t none = 0;
		if (__atomic_load_n(&g->done, __ATOMIC_ACQUIRE)) {
			return false;
		}
		if (__atomic_compare_exchange_n(&g->owner, &none, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			break;
		}
		if (PPR_NOW() >= limit) {
			return false;
		}
	}
	/* The owner before may have finished the log after the look at `done`. */
	if (__atomic_load_n(&g->done, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g->owner, 0, __ATOMIC_RELEASE);
		return false;
	}
	return true;
}

static inline void
ppr_log_release(struct ppr_gate *g, bool finished)
{
	if (finished) {
		__atomic_store_n(&g->done, 1, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&g->owner, 0, __ATOMIC_RELEASE);
}

/* After reading: no later boot can take the record for its predecessor's. */
static inline void
ppr_clear(volatile uint64_t *area)
{
	for (uint32_t f = 0; f < PPR_FRAMES; ++f) {
		for (uint32_t s = 0; s < PPR_SLOTS; ++s) {
			for (uint32_t w = 0; w < PPR_HEAD_BYTES / 8; ++w) {
				PPR_STORE(ppr_at(area, f, (enum ppr_slot)s) + w, 0);
			}
		}
	}
	PPR_BARRIER();
}

/* The vote's threshold for `n` copies when a 1 bit is expected in `one` of them and a 0 bit in `zero` (both times 64): the
 * likelihood ratio's crossing lies 0.25 to 0.32 of the way up for every survival rate from 0.1 to 0.9. */
static inline uint32_t
ppr_threshold(uint32_t zero64, uint32_t one64)
{
	uint32_t t = (72 * zero64 + 28 * one64) / 6400 + 1;
	return t < 2 ? 2 : t;
}

/* Bits of a word set in at least `need` of the frames in `use`. */
static inline uint64_t
ppr_vote(volatile uint64_t *area, enum ppr_slot slot, uint32_t word, const uint8_t *use, uint32_t need)
{
	uint64_t n[7] = { 0 }, more = 0, equal = ~0ull;
	for (uint32_t f = 0; f < PPR_FRAMES; ++f) {
		if (!use[f]) {
			continue;
		}
		uint64_t carry = ppr_at(area, f, slot)[word];
		for (unsigned b = 0; b < 7 && carry; ++b) {
			uint64_t next = n[b] & carry;
			n[b] ^= carry;
			carry = next;
		}
	}
	for (unsigned b = 7; b-- > 0;) {
		if ((need >> b) & 1) {
			equal &= n[b];
		} else {
			more |= equal & n[b];
			equal &= ~n[b];
		}
	}
	return more | equal;
}

enum ppr_state {
	PPR_NONE,       /* no record */
	PPR_DAMAGED,    /* a record whose head or text fails its CRC: `text` is the best reading */
	PPR_INTACT,
};

struct ppr_reading {
	struct ppr_head head;   /* zero when it fails its CRC */
	uint32_t frames;        /* that carry the record */
	uint32_t bytes;         /* in `text` */
	enum ppr_state state;
};

/* `text` is 8-byte aligned and holds the slot's text size. */
static inline struct ppr_reading
ppr_read(volatile uint64_t *area, enum ppr_slot slot, uint8_t *text)
{
	struct ppr_reading r = { .state = PPR_NONE };
	union { struct ppr_head h; uint64_t w[PPR_HEAD_BYTES / 8]; } u;
	uint64_t *body = (uint64_t *)(void *)text;
	uint8_t use[PPR_FRAMES];
	uint32_t ones = 0, zeros = 0;

	for (uint32_t f = 0; f < PPR_FRAMES; ++f) {
		volatile uint64_t *p = ppr_at(area, f, slot);
		uint64_t a = p[0], b = p[1];
		uint32_t one = (uint32_t)(__builtin_popcountll(a & PPR_CALIB0) + __builtin_popcountll(b & PPR_CALIB1));
		uint32_t zero = (uint32_t)(__builtin_popcountll(a & ~PPR_CALIB0) + __builtin_popcountll(b & ~PPR_CALIB1));
		use[f] = one >= 6 && one >= 4 * zero;   /* console text sets both halves alike */
		if (use[f]) {
			ones += one;
			zeros += zero;
			++r.frames;
		}
	}
	if (!r.frames) {
		return r;
	}

	const uint32_t best = ppr_threshold(zeros, ones);
	uint32_t need = best;
	bool head_ok = false;
	for (uint32_t k = 0; k < 9 && !head_ok; ++k) {
		/* best, then one and more steps to either side */
		uint32_t step = (k + 1) / 2;
		if ((k & 1) && best <= step) {
			continue;
		}
		need = (k & 1) ? best - step : best + step;
		for (uint32_t w = 0; w < PPR_HEAD_BYTES / 8; ++w) {
			u.w[w] = ppr_vote(area, slot, w, use, need);
		}
		head_ok = u.h.head_crc == ppr_crc(&u.h, offsetof(struct ppr_head, head_crc)) &&
		    u.h.version == PPR_VERSION && u.h.bytes <= ppr_slot_text(slot) && u.h.string <= u.h.bytes;
	}
	/* Old console text that decayed for many boots passes for a few frames by chance: those need the CRC. */
	if (!head_ok && r.frames < PPR_FRAMES_SURE) {
		return r;
	}
	r.state = PPR_DAMAGED;
	if (head_ok) {
		r.head = u.h;
	}
	r.bytes = head_ok ? u.h.bytes : ppr_slot_text(slot);

	/* The best threshold last: its reading stays when no other passes the CRC. */
	static const int8_t turn[] = { 0, -1, 1, -2, 2, 0 };
	const uint32_t words = (r.bytes + 7) / 8;
	for (uint32_t k = head_ok ? 0 : 5; k < 6; ++k) {
		if ((int32_t)best + turn[k] < 1) {
			continue;
		}
		need = (uint32_t)((int32_t)best + turn[k]);
		for (uint32_t w = 0; w < words; ++w) {
			body[w] = ppr_vote(area, slot, PPR_HEAD_BYTES / 8 + w, use, need);
		}
		if (head_ok && ppr_crc(text, r.bytes) == u.h.text_crc) {
			r.state = PPR_INTACT;
			break;
		}
	}
	return r;
}

/* ---- the ring's header: word 0 the signature, 1..3 and 58..63 the boot mark, from 4 on the {start, size} pairs */

static const uint8_t ppr_mark_word[] = { 1, 2, 3, 58, 59, 60, 61, 62, 63 };

/* The record's boot is the one that wrote the ring last. A kernel without the mark clears these words. */
static inline bool
ppr_mark_present(const volatile uint32_t *hdr, uint32_t mark)
{
	uint32_t ones = 0, zeros = 0, set = (uint32_t)__builtin_popcount(mark);
	for (uint32_t k = 0; k < sizeof(ppr_mark_word); ++k) {
		uint32_t w = hdr[ppr_mark_word[k]];
		ones += (uint32_t)__builtin_popcount(w & mark);
		zeros += (uint32_t)__builtin_popcount(w & ~mark);
	}
	return ones >= 8 && ones * (32 - set) > 4 * zeros * set;
}

static inline void
ppr_ring_header(volatile uint32_t *hdr, uint64_t total, uint32_t cap)
{
	uint32_t start = (uint32_t)(total % cap), size = (uint32_t)(total < cap ? total : cap);
	for (uint32_t k = 0; k < PPR_RING_PAIRS; ++k) {
		PPR_STORE(hdr + 4 + 2 * k, start);
		PPR_STORE(hdr + 5 + 2 * k, size);
	}
}

struct ppr_ring_pos { uint32_t start, size, one64; bool sure; };        /* one64: of 64 ones, how many survived */

/* A word from the summed votes of its bits; the threshold comes from the bits that are clearly set. */
static inline uint32_t
ppr_ring_word(const uint8_t *votes, uint32_t copies, uint32_t *one64)
{
	uint32_t sum = 0, set = 0, value = 0;
	for (unsigned b = 0; b < 24; ++b) {
		if (votes[b] >= 2 + copies / 32) {
			sum += votes[b];
			++set;
		}
	}
	*one64 = set ? 64 * sum / (set * copies) : 0;
	uint32_t need = ppr_threshold(copies / 2, copies * *one64);
	for (unsigned b = 0; b < 24; ++b) {
		value |= votes[b] >= need ? 1u << b : 0;
	}
	return value;
}

/* Before the ring wraps both words are the byte count, afterwards the size is the capacity: whichever the size's votes are
 * nearer to. Every reading gives a position; `sure` says that the two words agree with one of the two shapes. */
static inline struct ppr_ring_pos
ppr_ring_find(const volatile uint32_t *hdr, uint32_t cap)
{
	uint8_t start[24] = { 0 }, size[24] = { 0 }, both[24];
	struct ppr_ring_pos p = { 0, 0, 0, false };
	for (uint32_t k = 0; k < PPR_RING_PAIRS; ++k) {
		uint32_t s = hdr[4 + 2 * k], n = hdr[5 + 2 * k];
		for (unsigned b = 0; b < 24; ++b) {
			start[b] = (uint8_t)(start[b] + ((s >> b) & 1));
			size[b] = (uint8_t)(size[b] + ((n >> b) & 1));
		}
	}
	for (unsigned b = 0; b < 24; ++b) {
		both[b] = (uint8_t)(start[b] + size[b]);
	}
	uint32_t rate, both_word = ppr_ring_word(both, 2 * PPR_RING_PAIRS, &p.one64);
	uint32_t s = ppr_ring_word(start, PPR_RING_PAIRS, &rate), n = ppr_ring_word(size, PPR_RING_PAIRS, &rate);
	uint32_t wrapped = (uint32_t)__builtin_popcount(n ^ cap), flat = (uint32_t)__builtin_popcount(n ^ s);
	if (wrapped < flat) {
		p.start = s;
		p.size = cap;
		p.sure = wrapped <= 1;
	} else {
		p.start = p.size = both_word;
		p.sure = flat <= 1;
	}
	if (p.start >= cap || p.size > cap) {
		p.start = p.size = 0;
		p.sure = false;
	}
	return p;
}

/* The last `room` bytes of the console, NUL-terminated (`tail` holds one more). Copies past `copies` are the record's. */
static inline uint32_t
ppr_ring_tail(const volatile uint8_t *ring, uint32_t cap, uint32_t copies, struct ppr_ring_pos p, char *tail, uint32_t room)
{
	uint32_t len = p.size < room ? p.size : room, pos = (p.start + cap - len) % cap;
	const uint32_t need = ppr_threshold(copies / 2, copies * p.one64);
	for (uint32_t i = 0; i < len; ++i) {
		uint8_t n[4] = { 0 };           /* a byte's eight counts, one bit of them each */
		for (uint32_t k = 0; k < copies; ++k) {
			uint8_t carry = ring[k * cap + pos];
			for (unsigned b = 0; b < 4 && carry; ++b) {
				uint8_t next = n[b] & carry;
				n[b] ^= carry;
				carry = next;
			}
		}
		uint8_t more = 0, equal = 0xff;
		for (unsigned b = 4; b-- > 0;) {
			if ((need >> b) & 1) {
				equal &= n[b];
			} else {
				more |= equal & n[b];
				equal &= (uint8_t)~n[b];
			}
		}
		tail[i] = (char)(more | equal);
		pos = pos + 1 == cap ? 0 : pos + 1;
	}
	tail[len] = '\0';
	return len;
}

/* ---- what the next boot shows */

struct ppr_summary {
	bool panicked;          /* there is a record */
	bool older;             /* of a boot before the previous one */
	enum ppr_state state;   /* of its first slot */
	uint32_t frames, uptime_ms, tail;
	char string[200];       /* the panic string's first line */
};

struct ppr_out { char *text; uint32_t room, used; };

/* Kernel text only: a damaged byte shows as '~', carriage returns and the NULs at the end go. A NUL inside is a space that
 * lost its one bit. */
static inline uint32_t
ppr_put(struct ppr_out *o, const char *text, uint32_t bytes)
{
	uint32_t bad = 0;
	while (bytes && text[bytes - 1] == '\0') {
		--bytes;
	}
	for (uint32_t i = 0; i < bytes; ++i) {
		char c = text[i];
		if (c == '\r') {
			continue;
		}
		if (c == '\0') {
			c = ' ';
			++bad;
		}
		bool plain = (c >= ' ' && c <= '~') || c == '\n' || c == '\t';
		bad += !plain;
		if (o->used + 1 < o->room) {
			o->text[o->used++] = plain ? c : '~';
		}
	}
	o->text[o->used] = '\0';
	return bad;
}

static inline void
ppr_say(struct ppr_out *o, const char *line)
{
	uint32_t n = 0;
	while (line[n]) {
		++n;
	}
	if (o->used && o->text[o->used - 1] != '\n') {
		ppr_put(o, "\n", 1);
	}
	ppr_put(o, line, n);
}

/* Everything the previous boot left, as one text: the panic record if there is one, then the console's tail, shorter after a
 * full record. `area` is NULL where the ring is not the carve-out's. `out` is 8-byte aligned and holds PPR_REPORT_BYTES; its end
 * takes each slot's text before that moves down to its place. Nothing is modified: the caller clears the record and restarts
 * the ring afterwards. */
#define PPR_TAIL_BYTES          0x4000u
#define PPR_REPORT_BYTES        0x6000u
#define PPR_SCRATCH             (PPR_REPORT_BYTES - PPR_LOG_TEXT - 8u)
_Static_assert(PPR_BEGIN_TEXT + 1024 < PPR_SCRATCH && PPR_SCRATCH % 8 == 0, "the first slot's text ends below the second one's");

static inline struct ppr_summary
ppr_collect(const volatile uint32_t *hdr, uint32_t cap, volatile uint64_t *area, char *out)
{
	struct ppr_summary sum = { .state = PPR_NONE };
	struct ppr_out o = { out, PPR_REPORT_BYTES, 0 };
	static const char *const condition[] = { "", "DAMAGED", "intact" };
	uint8_t *const scratch = (uint8_t *)out + PPR_SCRATCH;
	uint32_t boot = 0;
	char line[160];

	out[0] = '\0';
	for (uint32_t s = 0; area && s < PPR_SLOTS; ++s) {
		struct ppr_reading r = ppr_read(area, (enum ppr_slot)s, scratch);
		const char *text = (const char *)scratch;
		if (r.state == PPR_NONE || (boot && r.head.boot && r.head.boot != boot)) {
			continue;       /* a slot of another panic than the first one's */
		}
		if (!sum.panicked) {
			sum.panicked = true;
			sum.state = r.state;
			sum.frames = r.frames;
			sum.uptime_ms = r.head.uptime_ms;
			boot = r.head.boot;
			sum.older = boot && !ppr_mark_present(hdr, boot);
			snprintf(line, sizeof(line), "== PANIC of %s, %u ms after its start ==\n",
			    sum.older ? "an OLDER boot (a kernel that does not read this record ran after it)" :
			    boot ? "the previous boot" : "an earlier boot (the record's head is damaged)", sum.uptime_ms);
			ppr_say(&o, line);
			struct ppr_out string = { sum.string, sizeof(sum.string), 0 };
			uint32_t first = 0, end = s == PPR_BEGIN && r.head.string ? r.head.string : r.bytes;
			while (first < end && text[first] != '\n' && text[first] != '\0') {
				++first;
			}
			ppr_put(&string, text, first);
		}
		if (s == PPR_BEGIN) {
			uint32_t string = r.head.string ? r.head.string : r.bytes;
			ppr_put(&o, text, string);
			snprintf(line, sizeof(line), "== the console before the panic (%u of %u copies, %s) ==\n", r.frames, PPR_FRAMES,
			    condition[r.state]);
			ppr_say(&o, line);
			ppr_put(&o, text + string, r.bytes - string);
		} else {
			snprintf(line, sizeof(line), "== %s (%u of %u bytes, %u of %u copies, %s) ==\n",
			    r.head.panics == 2 ? "a second panic before the panic log was complete" : "the panic log",
			    r.bytes, r.head.total ? r.head.total : r.bytes, r.frames, PPR_FRAMES, condition[r.state]);
			ppr_say(&o, line);
			ppr_put(&o, text, r.bytes);
		}
	}

	struct ppr_ring_pos p = ppr_ring_find(hdr, cap);
	if (sum.panicked || (p.size && !p.sure)) {
		snprintf(line, sizeof(line), "== the previous boot's last console lines%s ==\n", p.sure ? "" :
		    " (their position is uncertain)");
		ppr_say(&o, line);
	}
	uint32_t room = o.room - o.used - 1, before = o.used;
	uint32_t tail = ppr_ring_tail((const volatile uint8_t *)hdr + PPR_RING_HDR, cap,
	    sum.panicked && !sum.older ? PPR_RING_PANIC_COPIES : PPR_RING_COPIES, p, out + o.used,
	    room < PPR_TAIL_BYTES ? room : PPR_TAIL_BYTES);
	/* ppr_put compacts in place. RAM that never held a console (a power-on) reads as noise. */
	uint32_t bad = ppr_put(&o, out + o.used, tail);
	if (bad > tail / 4) {
		o.used = sum.panicked ? before : 0;
		out[o.used] = '\0';
	}
	sum.tail = o.used - before;
	return sum;
}

#endif
