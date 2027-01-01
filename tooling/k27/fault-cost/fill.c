/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Runs the kernel's piano_fill_user_page (k27 0236, cut out of the patched tree into fill.h) on a model object. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SIZE 4096ULL
typedef uint64_t vm_map_offset_t, vm_object_offset_t;
typedef int vm_prot_t, kern_return_t, vm_external_state_t;
struct link { void *next, *prev; };      /* as in the kernel: a page's neighbours, or the queue itself */
typedef struct link *vm_page_queue_entry_t;
typedef struct page { struct link vmp_listq; vm_object_offset_t vmp_offset; bool used, busy, vmp_pmapped, wpmapped; int queued; } *vm_page_t;
typedef struct { int id; } *pmap_t;
typedef struct { pmap_t pmap; uint64_t size; } *vm_map_t;
typedef struct entry {
	vm_map_offset_t vme_start, vme_end; vm_object_offset_t offset;
	bool is_sub_map, needs_copy, wired_count, user_wired_count, iokit_acct, no_cache, used_for_jit, used_for_tpro,
	    csm_associated, superpage_size, zero_wired_pages, vme_resilient_codesign, vme_resilient_media,
	    vme_xnu_user_debug, translated_allow_execute, vme_kernel_object;
} *vm_map_entry_t;
typedef struct object {
	struct link memq; struct page *memq_hint; void *pager; uint64_t paging_offset;
	uint64_t vo_size;
	bool pager_created, internal, alive, terminating, private, pageout, shadow, shadow_severed, vo_copy, phys_contiguous,
	    blocked_access, code_signed, all_reusable, for_realtime;
	int purgable, wimg_bits;
} *vm_object_t;
typedef struct info { int pmap_options; bool cs_bypass, fi_change_wiring, no_cache, fi_xnu_user_debug, resilient_media; } *vm_object_fault_info_t;
enum { FALSE, TRUE, VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_DEFAULT = 3, VM_PURGABLE_DENY = 9, VM_WIMG_USE_DEFAULT = 0x80,
       VM_WIMG_DEFAULT = 2, KERN_SUCCESS = 0, PMAP_OPTIONS_NOWAIT = 1, VM_PAGE_GRAB_ZERO_FILL = 4, VM_PAGE_GRAB_NOPAGEWAIT = 2, DBG_ZERO_FILL_FAULT = 1,
       VM_KERN_MEMORY_NONE = 0 };
#define VM_PAGE_NULL ((vm_page_t)0)
#define VME_OFFSET(e) ((e)->offset)
#define VM_MAP_PAGE_MASK(m) ((m)->size - 1)
#define VM_DYNAMIC_PAGING_ENABLED() paging
#define PIANO_VM_COUNT(x) ((void)0)
#define vm_page_queue_prev(link) ((link)->prev)
#define vm_page_queue_end(queue, entry) ((queue) == (entry))
#define __probable(x) (x)
#define vm_object_lock_assert_held(o) assert(o)
#define vm_object_lock_assert_exclusive(o) assert(o)

static struct page pages[64];
static unsigned grabs, grab_limit;
static uint64_t paged_out;
static bool paging;
static unsigned vm_page_free_count, vm_page_free_target;
static int prepare_fails, enter_fails, entered;
static uint64_t mapped[64];
static struct { int t_page_creation_count; } thread;
#define current_thread() (&thread)

/* What the compressor says of a page that it may have; the question before it is the kernel's (pager.h). */
#include "states.h"
static const bool not_in_kdp = true;
static vm_external_state_t vm_compressor_pager_state_get(void *pager, uint64_t off)
{
	assert(pager);
	return off == paged_out ? VM_EXTERNAL_STATE_EXISTS : VM_EXTERNAL_STATE_ABSENT;
}
#include "pager.h"

static vm_page_t vm_page_lookup(vm_object_t o, uint64_t off)
{
	(void)o;
	for (int i = 0; i < 64; i++) if (pages[i].used && pages[i].vmp_offset == off) return &pages[i];
	return VM_PAGE_NULL;
}
static vm_page_t vm_page_grab_options(int options)
{
	/* The object is locked and nobody waits for this page: never sleep for memory. */
	assert(options == (VM_PAGE_GRAB_ZERO_FILL | VM_PAGE_GRAB_NOPAGEWAIT));
	if (grabs == grab_limit) return VM_PAGE_NULL;
	vm_page_t m = &pages[32 + grabs++];
	memset(m, 0, sizeof *m);
	m->busy = true;
	return m;
}
static void vm_page_insert(vm_page_t m, vm_object_t o, uint64_t off)
{
	assert(!vm_page_lookup(o, off) && off + PAGE_SIZE <= o->vo_size);
	m->used = true; m->vmp_offset = off;
	vm_page_t last = o->memq.prev;
	m->vmp_listq = (struct link){ &o->memq, last };
	if ((void *)last == &o->memq) o->memq.next = m; else last->vmp_listq.next = m;
	o->memq.prev = o->memq_hint = m;
}
static void vm_fault_cs_clear(vm_page_t m) { (void)m; }
static kern_return_t vm_fault_enter_prepare(vm_page_t m, pmap_t p, uint64_t va, vm_prot_t *prot, vm_prot_t caller, uint64_t size,
    uint64_t phys, vm_prot_t type, vm_object_fault_info_t info, int *kind, bool *sync, bool *sleep)
{
	(void)p; (void)va; (void)info;
	assert(m->used && m->busy && size == PAGE_SIZE && !phys && *kind == DBG_ZERO_FILL_FAULT && caller == type && *prot == VM_PROT_DEFAULT);
	*sync = *sleep = false;
	if (prepare_fails) return 5;
	m->wpmapped = type & VM_PROT_WRITE;
	return KERN_SUCCESS;
}
static kern_return_t pmap_enter_options_check(pmap_t p, uint64_t va, uint64_t phys, vm_page_t m, vm_prot_t prot, vm_prot_t type,
    int wired, unsigned options)
{
	(void)p;
	/* No waiting: the object is locked. A write mapping needs the page marked as written. */
	assert(options == PMAP_OPTIONS_NOWAIT && !wired && !phys && m->vmp_pmapped && m->wpmapped && prot == VM_PROT_DEFAULT && (type & VM_PROT_WRITE));
	if (enter_fails) return 6;
	mapped[entered++] = va - m->vmp_offset;
	return KERN_SUCCESS;
}
static void vm_fault_enqueue_throttled(vm_object_t o, vm_page_t m) { (void)o; (void)m; }
static void vm_fault_enqueue_page(vm_object_t o, vm_page_t m, bool wired, bool change, int tag, bool no_cache, int *type, kern_return_t kr)
{
	(void)o; assert(!wired && !change && !tag && !no_cache && *type == DBG_ZERO_FILL_FAULT && !kr);
	m->queued++;
}
static void vm_page_wakeup_done(vm_object_t o, vm_page_t m) { (void)o; assert(m->busy); m->busy = false; }

#include "fill.h"

static struct entry E;
static struct object O;
static struct info I;
static struct { int id; } P;
static vm_map_t M = &(typeof(*(vm_map_t)0)){0};
#define VA 0x100000000ULL
#define OFF 0x40000ULL      /* the entry starts inside the object */

static void reset(void)
{
	memset(pages, 0, sizeof pages);
	grabs = 0; grab_limit = 32; paged_out = ~0ULL; paging = true; vm_page_free_count = 1000; vm_page_free_target = 100;
	prepare_fails = enter_fails = entered = 0; thread.t_page_creation_count = 0;
	E = (struct entry){ .vme_start = VA, .vme_end = VA + 0x10000, .offset = OFF };
	O = (struct object){ .vo_size = OFF + 0x10000, .internal = true, .alive = true, .purgable = VM_PURGABLE_DENY, .wimg_bits = VM_WIMG_USE_DEFAULT };
	O.memq = (struct link){ &O.memq, &O.memq };
	memset(&I, 0, sizeof I);
	M->pmap = (pmap_t)&P; M->size = 16384;
}
static void resident(unsigned page)
{
	static unsigned n;
	vm_page_t m = &pages[n++ % 32];
	memset(m, 0, sizeof *m);
	vm_page_insert(m, &O, OFF + page * PAGE_SIZE);
}
/* The object has been in the compressor, and the page at AT still is. */
static void compressed(uint64_t at) { O.pager_created = true; O.pager = &O; O.paging_offset = 0; paged_out = at; }

/* The faults of a program that writes every STEP-th kernel page of new memory, one after the other. */
static void faults(unsigned step, unsigned want, int line)
{
	unsigned n = 0;
	for (unsigned page = 0; page < 16; page += step) {
		if (vm_page_lookup(&O, OFF + page * PAGE_SIZE)) continue;
		n++;
		piano_fill_user_page(M, &E, &O, VA + page * PAGE_SIZE, OFF + page * PAGE_SIZE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, &I);
		resident(page);
	}
	if (n != want) { printf("line %d: %u faults, wanted %u\n", line, n, want); exit(1); }
}

/* A write at kernel page PAGE of the entry: what was filled must be WANT pages in a row behind it, each complete. */
static void expect(unsigned page, unsigned want, int line)
{
	piano_fill_user_page(M, &E, &O, VA + page * PAGE_SIZE, OFF + page * PAGE_SIZE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, &I);
	bool good = grabs == want && thread.t_page_creation_count == (int)want;
	for (unsigned i = 0; i < grabs; i++) {
		vm_page_t m = &pages[32 + i];
		good &= m->used && !m->busy && m->queued == 1 && m->vmp_offset == OFF + (page + 1 + i) * PAGE_SIZE;
	}
	good &= entered == (prepare_fails || enter_fails ? 0 : (int)want);
	for (int i = 0; i < entered; i++) good &= mapped[i] == VA - OFF;
	if (!good) { printf("line %d: %u pages, wanted %u\n", line, grabs, want); exit(1); }
}
#define EXPECT(page, want) expect(page, want, __LINE__)
#define REFUSED(change) do { reset(); resident(4); change; EXPECT(5, 0); } while (0)

int main(void)
{
	/* New memory, which has no pager: one fault for each 16 KiB, and one more at the start. Not in a run: nothing is filled. */
	reset(); faults(1, 5, __LINE__);
	reset(); compressed(~0ULL); faults(1, 5, __LINE__);
	reset(); faults(4, 4, __LINE__);
	if (grabs) { puts("filled for single touches"); return 1; }
	/* A run: the first page of a mapping takes one fault, its second fills the rest, and then one fault a page. */
	reset(); EXPECT(0, 0);
	reset(); resident(0); EXPECT(1, 2);
	reset(); resident(3); EXPECT(4, 3);
	reset(); resident(5); EXPECT(6, 1);
	reset(); resident(6); EXPECT(7, 0);
	/* Not a run; a page before the entry is somebody else's. */
	reset(); EXPECT(5, 0);
	reset(); E.offset = OFF; vm_page_insert(&pages[0], &O, OFF - PAGE_SIZE); EXPECT(0, 0);
	/* A 32-bit process has the kernel's page size. */
	reset(); resident(4); M->size = 4096; EXPECT(5, 0);
	/* What is there already stays: in memory, or in the compressor. */
	reset(); resident(3); resident(6); EXPECT(4, 1);
	reset(); resident(3); compressed(OFF + 5 * PAGE_SIZE); EXPECT(4, 0);
	reset(); resident(3); compressed(OFF + 7 * PAGE_SIZE); EXPECT(4, 2);
	/* The end of the object and of the entry. */
	reset(); resident(3); O.vo_size = OFF + 6 * PAGE_SIZE; EXPECT(4, 1);
	reset(); resident(3); E.vme_end = VA + 6 * PAGE_SIZE; EXPECT(4, 1);
	/* A pager that is being made cannot be asked yet. */
	reset(); resident(3); O.pager_created = true; EXPECT(4, 0);
	/* Memory runs out. */
	reset(); resident(3); grab_limit = 1; EXPECT(4, 1);
	REFUSED(vm_page_free_count = vm_page_free_target);
	REFUSED(paging = false);
	/* A page that cannot be mapped is kept, complete, and ends the run. */
	reset(); resident(3); prepare_fails = 1; EXPECT(4, 1);
	reset(); resident(3); enter_fails = 1; EXPECT(4, 1);
	/* Everything that is not plain private memory takes the old way. */
	REFUSED(E.is_sub_map = 1); REFUSED(E.needs_copy = 1); REFUSED(E.wired_count = 1); REFUSED(E.user_wired_count = 1);
	REFUSED(E.iokit_acct = 1); REFUSED(E.no_cache = 1); REFUSED(E.used_for_jit = 1); REFUSED(E.used_for_tpro = 1);
	REFUSED(E.csm_associated = 1); REFUSED(E.superpage_size = 1); REFUSED(E.zero_wired_pages = 1);
	REFUSED(E.vme_resilient_codesign = 1); REFUSED(E.vme_resilient_media = 1); REFUSED(E.vme_xnu_user_debug = 1);
	REFUSED(E.translated_allow_execute = 1); REFUSED(E.vme_kernel_object = 1);
	REFUSED((&O)->internal = 0); REFUSED(O.alive = 0); REFUSED(O.terminating = 1); REFUSED((&O)->private = 1); REFUSED(O.pageout = 1);
	REFUSED(O.shadow = 1); REFUSED(O.shadow_severed = 1); REFUSED(O.vo_copy = 1); REFUSED(O.phys_contiguous = 1);
	REFUSED(O.blocked_access = 1); REFUSED(O.code_signed = 1); REFUSED(O.all_reusable = 1); REFUSED(O.for_realtime = 1);
	REFUSED(O.purgable = 0); REFUSED(O.wimg_bits = 7);
	REFUSED(I.pmap_options = 1); REFUSED(I.cs_bypass = 1); REFUSED(I.fi_change_wiring = 1); REFUSED(I.no_cache = 1);
	REFUSED(I.fi_xnu_user_debug = 1); REFUSED(I.resilient_media = 1);
	reset(); resident(4);
	piano_fill_user_page(M, &E, &O, VA + 5 * PAGE_SIZE, OFF + 5 * PAGE_SIZE, 7, VM_PROT_DEFAULT, &I);
	if (grabs) { puts("executable memory filled"); return 1; }
	return 0;
}
