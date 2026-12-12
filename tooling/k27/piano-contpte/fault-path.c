// SPDX-License-Identifier: GPL-2.0-or-later
// Run staged XNU helpers with a synthetic per-CPU free list and user pmap.
// No real mappings, PVH operations, allocation, concurrency or page contents.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "pte-bits.h"

typedef unsigned vm_prot_t, vm_grab_options_t, scalable_counter_t;
typedef uint64_t vm_map_address_t, pmap_paddr_t, pt_entry_t;
typedef bool boolean_t;
typedef struct map {
    unsigned type;
    int *nested_region_unnested_table_bitmap;
    uint64_t nested_region_addr, nested_region_size;
} *pmap_t;
#define pt_attr_twig_shift(a) 21
#define UNNEST_BIT(index) (index)
#define testbit(index, map) ((void)(index), (void)(map), abort(), false)
typedef struct { pt_entry_t ro, rw; } pt_attr_t;
static const pmap_t kernel_pmap = NULL;
static bool modified;
enum { VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_EXECUTE = 4, PMAP_TYPE_NESTED = 1 };
#define XNU_VM_GUEST_TLB 1
#define pa_to_pte(pa) (pa)
#define pa_valid(pa) ((pa) != 0)
#define pmap_allows_xo(p) false
#define pt_attr_leaf_ro(a) ((a)->ro)
#define pt_attr_leaf_rw(a) ((a)->rw)
#define pt_attr_leaf_rona(a) ARM_PTE_AP(AP_RONA)
#define pt_attr_leaf_xn(a) (ARM_PTE_NX | ARM_PTE_PNX)
#define pt_attr_leaf_x(a) ARM_PTE_PNX
#define ppattr_pa_test_bits(pa, bits) (modified && ((bits) & PP_ATTR_MODIFIED))
#define pte_set_was_writeable(pte, value) do { assert(value); (pte) |= ARM_PTE_WRITEABLE; } while (0)
#define __improbable(x) (x)
#define panic(...) abort()

typedef struct page { struct page *next; bool zeroed; } *vm_page_t;
typedef struct magazine { vm_page_t free_pages, free_zero_page; } *vm_page_pcpu_t;
static struct magazine mag;
static unsigned preemption, clears, refills;
#define VM_PAGE_NULL NULL
#define PERCPU_GET(name) (&mag)
enum { VM_PAGE_GRAB_ZERO_FILL = 1, VM_PAGE_GRAB_PRIME = 2, VM_PAGE_GRAB_NOPAGEWAIT = 4 };
static void disable_preemption(void) { assert(!preemption); ++preemption; }
static void enable_preemption(void) { assert(preemption); --preemption; }
static void counter_dec_preemption_disabled(unsigned *n) { assert(preemption && *n); --*n; }
static vm_page_t _vm_page_list_pop(vm_page_t *list)
{
    assert(preemption);
    vm_page_t m = *list;
    if (m) *list = m->next;
    return m;
}
static void vm_page_zero_fill(vm_page_t m)
{
    assert(preemption && !m->zeroed);
    m->zeroed = true;
    ++clears;
}
static void vm_page_grab_slow(unsigned flags)
{
    assert(!preemption && flags == (VM_PAGE_GRAB_NOPAGEWAIT | VM_PAGE_GRAB_PRIME));
    ++refills; // Simulate a failed refill.
}
#include "fault-path.h"

static void test_magazine(void)
{
    struct page pages[4] = {0};
    for (unsigned i = 1; i < 4; ++i) pages[i-1].next = &pages[i];
    mag.free_pages = pages;
    vm_page_grab_prime();
    vm_page_grab_prime();
    assert(!preemption && clears == 1 && !refills);
    unsigned count = 4;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned options = VM_PAGE_GRAB_ZERO_FILL;
        disable_preemption();
        vm_page_t m = vm_page_grab_from_cpu(&options, &mag.free_zero_page, &mag.free_pages, &count);
        enable_preemption();
        assert(m == &pages[i] && m->zeroed == (i == 0));
        // vm_page_grab_finalize must still clear each unprimed neighbor.
        assert(options == (i ? VM_PAGE_GRAB_ZERO_FILL : 0));
    }
    assert(!count && !mag.free_pages && !mag.free_zero_page);
    vm_page_grab_prime();
    assert(refills == 1 && !preemption && clears == 1);
}

int main(void)
{
    test_magazine();
    struct map user_map = {0};
    const pt_attr_t attr = {ARM_PTE_AP(AP_RORO), ARM_PTE_AP(AP_RWRW)};
    unsigned cases = 0;
    for (unsigned dirty = 0; dirty < 2; ++dirty) {
        modified = dirty;
        for (unsigned fault = 0; fault <= (VM_PROT_READ | VM_PROT_WRITE); ++fault) {
            for (unsigned i = 0; i < 4; ++i) {
                uint16_t bits;
                uint64_t pa = 0x80000000ull + i * 4096;
                pt_entry_t pte = pmap_construct_pte(&user_map, 0x4000 + i * 4096, pa,
                    VM_PROT_READ | VM_PROT_WRITE, fault, false, &attr, 0, &bits);
                bool write = fault & VM_PROT_WRITE;
                bool track = !modified && !write;
                assert((pte & ARM_PTE_APMASK) == (track ? attr.ro : attr.rw));
                assert(!!(pte & ARM_PTE_WRITEABLE) == track);
                assert(bits == (PP_ATTR_REFERENCED |
                    (modified ? 0 : write ? PP_ATTR_MODIFIED : PP_ATTR_MODFAULT)));
                assert((pte & (ARM_PTE_HINT | ARM_PTE_AF | ARM_PTE_NG)) == (ARM_PTE_AF | ARM_PTE_NG));
                ++cases;
            }
        }
    }
    printf("Zero-fill magazine: 1 primed, 3 need clearing. PTE ref/mod cases: %u passed\n", cases);
}
