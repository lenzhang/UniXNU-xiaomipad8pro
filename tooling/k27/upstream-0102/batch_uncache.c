// SPDX-License-Identifier: GPL-2.0-or-later
// k27 0240: the kernel's own passes over a list of pages, on a model of a cache. Every page of memory starts with dirty lines;
// a page whose new attributes bypass the cache must have none left, and each page is cleaned between a pair of barriers with
// preemption off. Pages that were not cacheable, or stay as they are, are left alone.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define PAGE_SIZE 4096ul
#define MMU_CLINE 6
#define PAGES 400
#define LINES (PAGE_SIZE >> MMU_CLINE)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MARK_AS_PMAP_TEXT
#define __assert_only __attribute__((unused))
#define __improbable(x) (x)
#define PMAP_TRACE(...) ((void)0)
#define panic(...) assert(!"panic")
#define VM_WIMG_MASK 0xff
#define VM_WIMG_USE_DEFAULT 0x10000
#define PP_ATTR_WIMG_MASK 0xff
#define PP_ATTR_WIMG(x) ((x) & 0xff)
enum { VM_WIMG_COPYBACK = 2, VM_WIMG_WCOMB = 6, VM_WIMG_IO = 7, VM_WIMG_WTHRU = 0xb, VM_WIMG_INNERWBACK = 0x12, VM_WIMG_RT = 0x16,
	   VM_WIMG_POSTED = 0x27, VM_WIMG_DEFAULT = VM_WIMG_COPYBACK };
enum { PMAP_BATCH_SET_CACHE_ATTRIBUTES_UPDATE_PASS, PMAP_BATCH_SET_CACHE_ATTRIBUTES_TLBFLUSH_PASS,
	   PMAP_BATCH_SET_CACHE_ATTRIBUTES_CACHEFLUSH_PASS, PMAP_BATCH_SET_CACHE_ATTRIBUTES_DONE };
typedef uint32_t ppnum_t;
typedef uint64_t pmap_paddr_t, vm_offset_t;
typedef uint16_t pp_attr_t;
typedef struct { ppnum_t phys_addr; } upl_page_info_t, *upl_page_info_array_t;

static pp_attr_t pp_attr_table[PAGES];
static uint8_t dirty[PAGES][LINES];
static int off, barrier, cleaned, longest, tlb, locked;
#define ptoa(pn) ((pmap_paddr_t)(pn) * PAGE_SIZE)
#define pa_valid(pa) ((pa) < PAGES * PAGE_SIZE)
#define pa_index(pa) ((unsigned)((pa) / PAGE_SIZE))
#define phystokv(pa) (pa)
#define FLUSH_PTE_STRONG() ((void)0)
#define arm64_sync_tlb(strong) ((void)(strong))
#define __builtin_arm_dmb(x) (barrier = 1, longest = 0)
#define __builtin_arm_dsb(x) (barrier = 0)
#define DMB_SY 0
#define DSB_SY 0
static void disable_preemption(void) { off++; }
static void enable_preemption(void) { assert(off == 1 && !barrier); off--; }
static void pmap_verify_preemptible(void) { assert(!off); }
static void piano_lock_for_update(unsigned pai) { assert(pai < PAGES && !locked++); }
static void pvh_lock(unsigned pai) { assert(pai < PAGES && !locked++); }
static void pvh_unlock(unsigned pai) { assert(pai < PAGES && locked--); }
static bool pmap_update_cache_attributes_locked(ppnum_t pn, unsigned attr, bool sync) { (void)attr; return pn % 3 == 0 && !sync; }
static void pmap_update_pp_attr_wimg_bits_locked(unsigned pai, unsigned attr) { pp_attr_table[pai] = PP_ATTR_WIMG(attr); }
static void pmap_flush_tlb_for_paddr_locked_async(pmap_paddr_t pa) { (void)pa; tlb++; }
static void
civac(vm_offset_t va)
{
	assert(off == 1 && barrier && va < PAGES * PAGE_SIZE && !(va & 63));
	dirty[va / PAGE_SIZE][va % PAGE_SIZE >> MMU_CLINE] = 0;
	cleaned++;
	longest++;
	assert(longest <= (int)(64 * LINES));	// preemption is off for 64 pages at most
}

#include "batch.h"	// the kernel's state, its test and its two functions

static bool cacheable(unsigned wimg) { return wimg == VM_WIMG_COPYBACK || wimg == VM_WIMG_INNERWBACK || wimg == VM_WIMG_WTHRU; }

int
main(void)
{
	static const unsigned kinds[] = {VM_WIMG_COPYBACK, VM_WIMG_WCOMB, VM_WIMG_IO, VM_WIMG_WTHRU, VM_WIMG_INNERWBACK, VM_WIMG_RT, VM_WIMG_POSTED};
	static const unsigned counts[] = {1, 63, 64, 65, 128, 300};
	for (unsigned from = 0; from < 7; from++) {
		for (unsigned to = 0; to < 7; to++) {
			for (unsigned c = 0; c < 6; c++) {
				upl_page_info_t pages[300];
				const unsigned count = counts[c], first = 17;
				memset(dirty, 1, sizeof(dirty));
				cleaned = 0;
				for (unsigned i = 0; i < count; i++) {
					pages[i].phys_addr = first + (i * 7) % count * (count % 7 != 0) + i * (count % 7 == 0);
					pp_attr_table[pages[i].phys_addr] = PP_ATTR_WIMG(kinds[from]);
				}
				pmap_batch_set_cache_attributes_array(pages, count, kinds[to]);
				assert(!off && !barrier && !locked);
				const bool leaves = cacheable(kinds[from]) && !cacheable(kinds[to]);
				for (unsigned pn = 0; pn < PAGES; pn++) {
					const bool in = pn >= first && pn < first + count;
					int left = 0;
					for (unsigned l = 0; l < LINES; l++) {
						left += dirty[pn][l];
					}
					assert(!in || (pp_attr_table[pn] & 0xff) == kinds[to]);
					assert(!(in && leaves) || left == 0);
					assert(in || left == (int)LINES);
				}
				if (from == to || (!cacheable(kinds[from]) && kinds[to] != VM_WIMG_RT)) {
					assert(cleaned == 0);
				}
			}
		}
	}
	return tlb > 0 ? 0 : 1;
}
