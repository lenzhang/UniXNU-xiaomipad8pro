/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Runs pmap_nest_internal and pmap_unnest_options_internal twice on the same random region: as patched (k27 0237) and
 * with a walk from the root for every twig, as before (new.h and old.h, cut out of the patched tree). The tables, the
 * return values and the interruptions must be the same; only the number of walks may differ.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t tt_entry_t, pt_entry_t, addr64_t, vm_map_offset_t, vm_map_address_t, mach_vm_offset_t, pmap_paddr_t;
typedef int kern_return_t, boolean_t;
typedef struct { int unused; } pt_attr_t;
typedef struct pmap {
	tt_entry_t *l1[16];
	uint64_t min, max, nested_region_addr, nested_region_size, nested_region_true_start, nested_region_true_end;
	struct pmap *nested_pmap;
	int locked, nested_bounds_set, nested_no_bounds_refcnt, nested_no_bounds_ref_state;
	unsigned *nested_region_unnested_table_bitmap;
} *pmap_t;
#define TWIG 0x200000ULL
#define GIB 0x40000000ULL
#define TT_ENTRY_NULL ((tt_entry_t *)0)
#define PT_ENTRY_NULL ((pt_entry_t *)0)
enum { KERN_SUCCESS, KERN_FAILURE = 5, KERN_ABORTED = 14, FALSE = 0, TRUE = 1, PMAP_LOCK_EXCLUSIVE = 1, PMAP_NEST_GRAND = 1,
       PMAP_UNNEST_CLEAN = 1, PMAP_TT_L2_LEVEL = 2, NESTED_NO_BOUNDS_REF_NONE = 0, NESTED_NO_BOUNDS_REF_BEFORE_AND_AFTER = 1,
       PMAP_DEFAULT_PREEMPTION_CHECK_PAGE_INTERVAL = 64, PAGE_RATIO = 1, ARM_TTE_EMPTY = 0, ARM_TTE_TYPE_FAULT = 0, ISB_SY = 15 };
#define ARM_PTE_NG 0x800ULL
#define MARK_AS_PMAP_TEXT
#define __improbable(x) (x)
#define __probable(x) (x)
#define __builtin_arm_isb(x) ((void)0)
#define FLUSH_PTE() ((void)0)
#define FLUSH_PTE_STRONG() ((void)0)
#define os_add_overflow __builtin_add_overflow
#define os_atomic_cmpxchg(p, o, n, m) (*(p) == (o) ? (*(p) = (n), true) : false)
#define panic(...) (printf(__VA_ARGS__), abort())
#define validate_pmap_mutable(p) ((void)(p))
#define validate_pmap(p) ((void)(p))
#define pmap_get_pt_attr(p) ((const pt_attr_t *)(p))
#define pt_attr_leaf_table_offmask(a) (TWIG - 1)
#define pt_attr_twig_offmask(a) (TWIG - 1)
#define pt_attr_twig_size(a) TWIG
#define pt_attr_twig_shift(a) 21
#define pt_attr_leaf_level(a) 3
#define pt_attr_twig_level(a) 2
#define pt_attr_page_size(a) 4096
#define ttn_index(a, va, level) (((va) >> 21) & 511)
/* The part that is not clean marks the nested pmap's leaves; its loops are as they were, and nothing here enters it. */
#define UNNEST_BIT(x) (2 * (x))
#define UNNEST_IN_PROGRESS_BIT(x) (2 * (x) + 1)
#define testbit(b, m) (abort(), (void)(m), (b))
#define setbit(b, m) (abort(), (void)(m), (void)(b))
#define clrbit(b, m) (abort(), (void)(m), (void)(b))
#define pmap_pte(p, a) (abort(), (void)(p), (void)(a), (pt_entry_t *)0)
#define pte_is_valid(p) ((p) & 1)
#define ARM_PTE_IS_COMPRESSED(p, q) ((void)(q), (p) & 2)
#define pte_to_pa(p) (p)
#define pa_valid(p) (p)
#define pa_index(p) ((unsigned)(p))
#define pvh_lock(p) ((void)(p))
#define pvh_unlock(p) ((void)(p))
#define pvh_assert_locked(p) ((void)(p))
#define write_pte_fast(p, v) (*(p) = (v))

static unsigned walks, flushes;
static uint64_t flush_from, flush_to;
static unsigned seed;
static unsigned rnd(void) { return seed = seed * 1103515245u + 12345u, seed >> 8; }
#define PMAP_UPDATE_TLBS(p, a, b, c, d) (flushes++, flush_from = (a), flush_to = (b))
static bool pmap_pending_preemption(void) { return rnd() % 8 == 0; }
static void pmap_lock(pmap_t p, int m) { (void)m; assert(!p->locked); p->locked = 1; }
static void pmap_unlock(pmap_t p, int m) { (void)m; assert(p->locked); p->locked = 0; }
static bool pmap_lock_preempt(pmap_t p, int m) { if (rnd() % 16 == 0) return false; pmap_lock(p, m); return true; }
static tt_entry_t *pmap_tte(pmap_t p, uint64_t va)
{
	walks++;
	if (va < p->min || va >= p->max || !p->l1[va / GIB]) return 0;
	return &p->l1[va / GIB][(va >> 21) & 511];
}
#define pmap_tt2e pmap_tte
static uint64_t trim_to;
/* The lock is dropped here: a table may move, and the region may be trimmed, before the caller has it again. */
static kern_return_t pmap_expand(pmap_t p, uint64_t va, int options, int level)
{
	(void)options;
	assert(!p->locked);
	if (rnd() % 32 == 0) return KERN_FAILURE;
	tt_entry_t *fresh = calloc(512, sizeof *fresh);
	if (p->l1[va / GIB]) {
		memcpy(fresh, p->l1[va / GIB], 512 * sizeof *fresh);
		memset(p->l1[va / GIB], 0xee, 512 * sizeof *fresh);
		free(p->l1[va / GIB]);
	}
	p->l1[va / GIB] = fresh;
	if (level == 3) fresh[(va >> 21) & 511] = va | 3;
	if (trim_to && p->nested_pmap) { p->nested_region_true_end = trim_to; }
	return KERN_SUCCESS;
}

#include "new.h"
#include "old.h"

typedef uint64_t (*nest_t)(pmap_t, pmap_t, uint64_t, uint64_t, uint64_t, kern_return_t *);
typedef uint64_t (*unnest_t)(pmap_t, uint64_t, uint64_t, uint64_t, unsigned);
struct result { uint64_t log[4096], tables[8192]; unsigned n, walks; };

static void note(struct result *r, uint64_t v) { assert(r->n < 4096); r->log[r->n++] = v; }

static void run(unsigned which, nest_t nest, unnest_t unnest, struct result *r)
{
	struct pmap grand = {0}, subord = {0};
	memset(r, 0, sizeof *r);
	seed = which * 7919 + 1;
	uint64_t base = GIB * (1 + rnd() % 2), start = base + TWIG * (rnd() % 700), size = TWIG * (1 + rnd() % 1500);
	uint64_t end = start + size;
	grand.max = subord.max = rnd() % 4 ? 16 * GIB : end + TWIG * (rnd() % 3);
	subord.nested_region_addr = base; subord.nested_region_size = 8 * GIB;
	subord.nested_bounds_set = rnd() % 2;
	subord.nested_region_true_start = rnd() % 2 ? base : start + TWIG * (rnd() % (size / TWIG < 40 ? size / TWIG : 40));
	subord.nested_region_true_end = rnd() % 2 ? base + 8 * GIB : end - TWIG * (rnd() % (size / TWIG));
	if (subord.nested_region_true_end < subord.nested_region_true_start) subord.nested_region_true_end = subord.nested_region_true_start;
	grand.nested_pmap = &subord;
	grand.nested_region_true_start = subord.nested_region_true_start;
	grand.nested_region_true_end = subord.nested_region_true_end;
	trim_to = rnd() % 4 ? 0 : start + size / 2 / TWIG * TWIG;
	for (uint64_t va = start; va < end; va += TWIG) {
		if (rnd() % 3 == 0 && va < subord.max) { while (pmap_expand(&subord, va, 0, rnd() % 4 ? 3 : 2)) {} }
	}
	if (rnd() % 2) grand.l1[start / GIB] = calloc(512, sizeof(tt_entry_t));    /* a range nested before this one */
	walks = 0;
	uint64_t at = start;
	for (int i = 0; i < 1000 && at != (end | PMAP_NEST_GRAND); i++) {
		kern_return_t kr = KERN_SUCCESS;
		at = nest(&grand, &subord, start, size, at, &kr);
		note(r, at); note(r, (uint64_t)kr);
		assert(!grand.locked && !subord.locked);
	}
	assert(at == (end | PMAP_NEST_GRAND));
	for (int k = 0; k < 2; k++) {
		if (k) {
			uint64_t from = start + TWIG * (rnd() % (size / TWIG)), bytes = TWIG * (1 + rnd() % ((end - from) / TWIG));
			at = from;
			if (rnd() % 4 == 0) grand.max = start + TWIG * (rnd() % (size / TWIG));    /* no entries behind it */
			for (int i = 0; i < 1000 && at != ((from + bytes) | PMAP_NEST_GRAND); i++) {
				flushes = 0;
				at = unnest(&grand, from, bytes, at, PMAP_UNNEST_CLEAN);
				note(r, at); note(r, flushes ? flush_from ^ flush_to << 1 : 0);
				assert(!grand.locked && !subord.locked);
			}
			assert(at == ((from + bytes) | PMAP_NEST_GRAND));
		}
		for (int i = 0; i < 16; i++) {
			for (int j = 0; j < 512; j++) {
				r->tables[i * 512 + j] = r->tables[i * 512 + j] * 31 + (grand.l1[i] ? grand.l1[i][j] : 9) * 3 + (subord.l1[i] ? subord.l1[i][j] : 9);
			}
		}
	}
	r->walks = walks;
	for (int i = 0; i < 16; i++) { free(grand.l1[i]); free(subord.l1[i]); }
}

int main(void)
{
	static struct result a, b;
	uint64_t before = 0, after = 0;
	for (unsigned i = 0; i < 3000; i++) {
		run(i, pmap_nest_internal, pmap_unnest_options_internal, &a);
		run(i, old_pmap_nest_internal, old_pmap_unnest_options_internal, &b);
		if (a.n != b.n || memcmp(a.log, b.log, sizeof a.log) || memcmp(a.tables, b.tables, sizeof a.tables)) {
			printf("case %u differs\n", i);
			return 1;
		}
		after += a.walks; before += b.walks;
	}
	printf("3000 regions, walks from the root %llu -> %llu\n", (unsigned long long)before, (unsigned long long)after);
	return after * 3 < before ? 0 : 1;
}
