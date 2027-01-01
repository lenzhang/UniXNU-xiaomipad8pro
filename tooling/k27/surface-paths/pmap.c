// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 UniXNU-piano contributors
// pmap_enter_pte() of k27 0235, from the patched file (pmap.h), over a model of eight CPUs with a TLB each.
// The model is the worst the ARM ARM allows: a CPU keeps any valid entry it has used until a TLBI reaches it, and never holds an invalid one.
// After every step no CPU may hold an entry with a right or a page that the table no longer gives, and a write must get through after a few faults.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t pt_entry_t, vm_map_address_t, pmap_paddr_t;
typedef int16_t SInt16;
typedef struct { int none; } pt_attr_t;
typedef struct pmap { int type; uint16_t hw_asid; } *pmap_t;
enum { PMAP_TYPE_USER, PMAP_TYPE_NESTED };
enum { CPUS = 8, PAGE = 4096, PAGE_RATIO = 1, TEST_PAGE_RATIO_4 = 0, ISB_SY = 15, PMAP_LOCK_EXCLUSIVE = 1, acq_rel = 0 };
#define ARM_PTE_AP(x) ((uint64_t)(x) << 6)
#define ARM_PTE_APMASK (3ull << 6)
#define ARM_PTE_AF 0x400ull
#define ARM_PTE_HINT 0x0010000000000000ull
#define ARM_PTE_NX 0x0040000000000000ull
#define ARM_PTE_WIRED 0x0400000000000000ull
#define ARM_PTE_WRITEABLE 0x0800000000000000ull
#define ARM_PTE_IS_COMPRESSED(x, p) (((x) & 3) == 0 && ((x) >> 62) != 0)
#define RO ARM_PTE_AP(3)
#define RW ARM_PTE_AP(1)
#define PMAP_TRACE(...) ((void)0)
#define VM_KERNEL_ADDRHIDE(x) 0
#define OSAddAtomic16(n, p) (*(p) += (n))
#define pmap_ledger_credit(...) ((void)0)
#define pmap_ledger_debit(...) ((void)0)
#define pmap_assert_locked(...) ((void)0)
#define os_atomic_cmpxchgv(p, old, new, got, order) (*(got) = *(p), *(p) == (old) ? (*(p) = (new), true) : false)
struct info { int16_t wiredcnt; };

static struct pmap kernel, nested = {PMAP_TYPE_NESTED, 2}, user = {PMAP_TYPE_USER, 3};
static pmap_t kernel_pmap = &kernel;
static pt_attr_t attr;
static struct info info;
static pt_entry_t pte, tlb[CPUS];
static int self, told_all, told_self;

static const pt_attr_t *pmap_get_pt_attr(pmap_t p) { (void)p; return &attr; }
static uint64_t pt_attr_page_size(const pt_attr_t *a) { (void)a; return PAGE; }
static uint64_t pt_attr_leaf_ro(const pt_attr_t *a) { (void)a; return RO; }
static uint64_t pt_attr_leaf_rw(const pt_attr_t *a) { (void)a; return RW; }
static struct info *ptep_get_info(pt_entry_t *p) { (void)p; return &info; }
static bool pte_is_valid(pt_entry_t p) { return (p & 3) == 3; }
static pmap_paddr_t pte_to_pa(pt_entry_t p) { return p & 0x0000fffffffff000ull; }
static bool pa_valid(pmap_paddr_t p) { return p != 0; }
static void write_pte_fast(pt_entry_t *p, pt_entry_t v) { *p = v; }
#define FLUSH_PTE() ((void)0)
#define FLUSH_PTE_STRONG() ((void)0)
#define __builtin_arm_isb(x) ((void)0)
#define PMAP_UPDATE_TLBS(pmap, s, e, strong, last) do { (void)(strong); told_all++; memset(tlb, 0, sizeof tlb); } while (0)
#define piano_forget_here(pmap, va) do { (void)(va); told_self++; tlb[self] = 0; } while (0)
#include "pmap.h"

static unsigned long steps, quiet, wrong;
static void look(const char *what, pt_entry_t old, pt_entry_t new)
{
    for (int c = 0; c < CPUS; ++c) {
        const pt_entry_t t = tlb[c];
        if (!pte_is_valid(t) || t == pte) continue;
        // an older entry may live on only if the table gives all that it gives: the same page and attributes, and the write if it has one
        const bool fine = pte_is_valid(pte) && ((t ^ pte) & ~(ARM_PTE_APMASK | ARM_PTE_AF | ARM_PTE_WRITEABLE)) == 0 && !((t | pte) & ARM_PTE_HINT) &&
            !((t & ARM_PTE_APMASK) == RW && (pte & ARM_PTE_APMASK) != RW);
        if (!fine && wrong++ < 5) printf("%s: CPU %d keeps %llx, the table went from %llx to %llx\n", what, c, t, old, new);
    }
}

int main(void)
{
    pt_entry_t all[256]; int n = 0;
    all[n++] = 0; all[n++] = 1ull << 63 | 0x1000;
    for (int bits = 0; bits < 64; ++bits)
        all[n++] = 3 | (bits & 1 ? RW : RO) | (bits & 2 ? ARM_PTE_AF : 0) | (bits & 4 ? ARM_PTE_NX : 0) | (bits & 8 ? ARM_PTE_WIRED : 0) |
            (bits & 16 ? ARM_PTE_HINT : 0) | (bits & 32 ? 0x200000 : 0x100000) | (bits & 1 ? ARM_PTE_WRITEABLE : 0);
    pmap_t maps[] = {&user, &nested, &kernel};
    for (int m = 0; m < 3; ++m) for (int i = 0; i < n; ++i) for (int j = 0; j < n; ++j) for (self = 0; self < CPUS; self += 7) {
        pte = all[i]; pt_entry_t old = all[i], new = all[j];
        for (int c = 0; c < CPUS; ++c) tlb[c] = pte_is_valid(pte) && (pte & ARM_PTE_AF) ? pte : 0;
        told_all = told_self = 0; ++steps;
        if (!pte_is_valid(new)) continue;                      // pmap_enter() only ever enters valid ones
        if (!pmap_enter_pte(maps[m], &pte, &old, new, 0x4000)) { ++wrong; continue; }
        look("enter", all[i], new);
        quiet += !told_all;
        // everything but a program's own, unwired page speaks to all CPUs when an entry that was there changes
        if ((maps[m] != &user || ((all[i] | new) & ARM_PTE_WIRED)) && pte_is_valid(all[i]) && all[i] != new && !told_all) { ++wrong; printf("not told: %llx to %llx\n", all[i], new); }
        // a CPU with an old entry gets its write through: fault, the entry is as wanted, forget, again
        if (maps[m] == &user && (new & ARM_PTE_APMASK) == RW && (new & ARM_PTE_AF)) for (int c = 0; c < CPUS; ++c) {
            const int was = self; int faults = 0; self = c;
            for (; faults < 4; ++faults) {
                if (!pte_is_valid(tlb[c])) tlb[c] = pte;
                if ((tlb[c] & ARM_PTE_APMASK) == RW) break;
                pt_entry_t seen = pte;
                pmap_enter_pte(&user, &pte, &seen, new, 0x4000);
            }
            if (faults > 1) { if (wrong++ < 5) printf("CPU %d faults for ever, %llx to %llx\n", c, all[i], new); }
            self = was;
        }
    }
    printf("%lu steps, %lu without a word to the others, %lu wrong\n", steps, quiet, wrong);
    return wrong || !quiet;
}
