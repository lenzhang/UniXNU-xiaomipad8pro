// SPDX-License-Identifier: GPL-2.0-or-later
// Host-only counterexamples and transaction model. No live mappings or TLBI.
// The fixtures supply the 4K case, with hardware and ledger calls instrumented.
// Nothing here serializes a real PVH, reader, page lifetime or reverse mapping.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pte-bits.h"

enum { PAGE = 4096, N = ARM_PTE_HINT_ENTRIES, SPAN = PAGE * N };
_Static_assert(N == 16 && ARM_PTE_HINT == (1ull << 52), "model requires 4K leaves");

typedef uint64_t pt_entry_t, vm_map_address_t;
typedef int16_t SInt16;
typedef bool boolean_t;
typedef struct { unsigned page_size; } pt_attr_t;
typedef struct user_map { pt_attr_t attr; } *pmap_t;
static struct { unsigned short wiredcnt; } table;
static const pmap_t kernel_pmap = NULL;
static uint64_t flush_start, flush_end;
#define PAGE_RATIO 1
#define TEST_PAGE_RATIO_4 false
#ifndef __unreachable_ok_push
#define __unreachable_ok_push
#define __unreachable_ok_pop
#endif
#define panic(...) abort()
#define __improbable(x) (x)
#define pmap_assert_locked(...) abort()
#define pte_to_pa(pte) ((pte) & ARM_PTE_PAGE_MASK)
#define pa_valid(pa) ((pa) != 0)
#define pte_is_valid(pte) (((pte) & ARM_PTE_TYPE_MASK) == ARM_PTE_TYPE_VALID)
#define pmap_get_pt_attr(p) (&(p)->attr)
#define pt_attr_page_size(a) ((a)->page_size)
#define ptep_get_info(p) (&table)
#define os_atomic_add(p, n, order) __atomic_fetch_add(p, n, __ATOMIC_RELAXED)
#define os_atomic_sub_orig(p, n, order) __atomic_fetch_sub(p, n, __ATOMIC_RELAXED)
#define os_atomic_cmpxchgv(p, old, val, out, order) \
    __atomic_compare_exchange_n(p, out, val, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
#define ARM_PTE_IS_COMPRESSED(x, p) (!pte_is_valid(x) && ((x) & ARM_PTE_COMPRESSED))
#define PMAP_UPDATE_TLBS(p, s, e, strong, leaf) do { \
    (void)(strong); flush_start = (s); flush_end = (e); \
} while (0)
#define FLUSH_PTE_STRONG() ((void)0)
#define FLUSH_PTE() ((void)0)
#define __builtin_arm_isb(x) ((void)0)
#define OSAddAtomic16(n, p) ((void)(p), abort())
#define pmap_ledger_credit(...) abort()
#define pmap_ledger_debit(...) abort()
#define PMAP_TRACE(...) ((void)0)
#include "pte-writers.h"

static const uint64_t va = 0x1f0000, pa = 0x80000000;
static const uint64_t attrs = ARM_PTE_TYPE_VALID | ARM_PTE_AP(AP_RWRW) |
    ARM_PTE_AF | ARM_PTE_NG | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_PNX | ARM_PTE_NX;

struct group {
    uint64_t base, leaf[N];
    uint16_t referenced, modified;
};
static struct group fixture(void)
{
    struct group g = {.base = va};
    for (unsigned i = 0; i < N; ++i) g.leaf[i] = (pa + i * PAGE) | attrs;
    return g;
}

// This models only initialized private anonymous writes with ordinary WB
// attributes. VM eligibility and PVH ownership must be proven separately.
enum outcome { ELIGIBLE, INCOMPLETE, MISALIGNED, FRAGMENTED, ATTRIBUTES, OUTCOMES };
static enum outcome classify(const struct group *g, bool hinted)
{
    uint64_t first = pte_to_pa(g->leaf[0]);
    for (unsigned i = 0; i < N; ++i)
        if (!pte_is_valid(g->leaf[i])) return INCOMPLETE;
    if ((g->base | first) & (SPAN - 1)) return MISALIGNED;
    for (unsigned i = 0; i < N; ++i) {
        if (pte_to_pa(g->leaf[i]) != first + i * PAGE) return FRAGMENTED;
        if ((g->leaf[i] & ~ARM_PTE_PAGE_MASK) != (attrs | (hinted ? ARM_PTE_HINT : 0)))
            return ATTRIBUTES;
    }
    return ELIGIBLE;
}

static bool uniform(const struct group *g, bool hinted)
{
    return classify(g, hinted) == ELIGIBLE;
}

// One shared sample per (leaf table, aligned slot, generation). The caller
// supplies a serialized snapshot and the counter bank for the current CPU.
// First observation and first complete observation have separate denominators.
struct sample { bool seen, complete; };
struct counts { unsigned windows, first_full[OUTCOMES]; };
static void observe(bool enabled, struct sample *s, struct counts *cpu, const struct group *g)
{
    if (!enabled || s->complete) return;
    if (!s->seen) {
        ++cpu->windows;
        s->seen = true;
    }
    enum outcome why = classify(g, false);
    if (why != INCOMPLETE) {
        ++cpu->first_full[why];
        s->complete = true;
    }
}

static void exercise_counts(void)
{
    struct counts cpu[2] = {0};
    struct group full = fixture(), g = {.base = va};
    struct sample s = {0};
    observe(false, &s, &cpu[0], &full);
    assert(!s.seen && !s.complete && !cpu[0].windows);
    for (unsigned i = 0; i < N; ++i) {
        g.leaf[i] = full.leaf[i];
        observe(true, &s, &cpu[i % 2], &g);
        assert(s.seen && s.complete == (i == N - 1));
    }
    observe(true, &s, &cpu[0], &full);
    assert(cpu[0].windows == 1 && cpu[1].windows == 0);
    assert(cpu[0].first_full[ELIGIBLE] == 0 && cpu[1].first_full[ELIGIBLE] == 1);
    for (enum outcome why = INCOMPLETE; why < OUTCOMES; ++why) {
        s = (struct sample){0};
        g = full;
        switch (why) {
        case INCOMPLETE: g.leaf[7] = ARM_PTE_COMPRESSED; break;
        case MISALIGNED: for (unsigned i = 0; i < N; ++i) g.leaf[i] += PAGE; break;
        case FRAGMENTED: g.leaf[7] += SPAN; break;
        case ATTRIBUTES: g.leaf[7] ^= ARM_PTE_AF; break;
        default: abort();
        }
        for (unsigned i = 0; i < N; ++i) observe(true, &s, &cpu[0], &g);
        assert(s.complete == (why != INCOMPLETE));
        assert(cpu[0].first_full[why] == (why != INCOMPLETE));
    }
    assert(cpu[0].windows == 5);
    puts("sampled windows=5 first complete=4 eligible=1");
}

static bool has_hint(const struct group *g)
{
    for (unsigned i = 0; i < N; ++i)
        if (g->leaf[i] & ARM_PTE_HINT) return true;
    return false;
}

// A trace represents the observable obligations of one serialized transaction.
// The verifier is independent of the generator. An event denotes completion.
enum kind { BREAK, ORDER, INVALIDATE, SYNC, MAKE, PUBLISH };
struct event { enum kind kind; unsigned index; uint64_t value; };
enum { LENGTH = 2 * N + 4 };
struct trace { struct event events[LENGTH]; };

static struct trace transition(const struct group *g, bool fold)
{
    assert(uniform(g, !fold));
    struct trace t = {0};
    unsigned n = 0;
    for (unsigned i = 0; i < N; ++i) t.events[n++] = (struct event){BREAK, i, 0};
    t.events[n++] = (struct event){.kind = ORDER};
    t.events[n++] = (struct event){INVALIDATE, SPAN, g->base};
    t.events[n++] = (struct event){.kind = SYNC};
    for (unsigned i = 0; i < N; ++i)
        t.events[n++] = (struct event){MAKE, i, g->leaf[i] ^ ARM_PTE_HINT};
    t.events[n++] = (struct event){.kind = PUBLISH};
    assert(n == LENGTH);
    return t;
}

static bool replay(struct group *g, const struct trace *t, bool fold)
{
    struct group next = *g;
    unsigned broken = 0, made = 0;
    enum kind phase = BREAK;
    for (unsigned i = 0; i < LENGTH; ++i) {
        struct event e = t->events[i];
        if (e.kind != phase) return false;
        switch (phase) {
        case BREAK:
            if (e.index >= N || !next.leaf[e.index] || e.value) return false;
            next.leaf[e.index] = ARM_PTE_EMPTY;
            if (++broken == N) phase = ORDER;
            break;
        case ORDER:
            phase = INVALIDATE;
            break;
        case INVALIDATE:
            if (e.value != g->base || e.index != SPAN) return false;
            phase = SYNC;
            break;
        case SYNC:
            if (!fold) {
                if (next.referenced) next.referenced = UINT16_MAX;
                if (next.modified) next.modified = UINT16_MAX;
            }
            phase = MAKE;
            break;
        case MAKE:
            if (e.index >= N || next.leaf[e.index] ||
                (e.value ^ ARM_PTE_HINT) != g->leaf[e.index]) return false;
            next.leaf[e.index] = e.value;
            if (++made == N) phase = PUBLISH;
            break;
        case PUBLISH:
            if (i + 1 != LENGTH || !uniform(&next, fold)) return false;
            *g = next;
            return true;
        }
    }
    return false;
}

static unsigned bad_traces;
static void exercise_transition(struct group *g, bool fold)
{
    struct trace t = transition(g, fold);
    for (unsigned i = 0; i < LENGTH; ++i) {
        struct trace wrong = t;
        // Drop one event, including each individual break and make.
        memmove(&wrong.events[i], &t.events[i+1], (LENGTH-i-1) * sizeof(struct event));
        wrong.events[LENGTH-1].kind = BREAK;
        assert(!replay(g, &wrong, fold));
        ++bad_traces;
    }
    struct trace wrong = t;
    wrong.events[N+1].index = PAGE;
    assert(!replay(g, &wrong, fold));
    wrong = t;
    wrong.events[N+1].value += PAGE;
    assert(!replay(g, &wrong, fold));
    wrong = t;
    wrong.events[N+3].value ^= ARM_PTE_AF;
    assert(!replay(g, &wrong, fold));
    bad_traces += 3;
    assert(replay(g, &t, fold));
}

// These are writer primitives, not reimplementations of their VM callers.
// Inject a synthetic promoted group immediately before the original writer.
// Compare to the same operation on a completely demoted group.
enum mutation { ENTER, WIRE, REMOVE, COMPRESS, PROTECT, CLEAR_AF, WIMG, MUTATIONS };
static void single_leaf(struct group *g, unsigned i, enum mutation op)
{
    struct user_map user = {{PAGE}};
    pmap_t map = &user;
    uint64_t *p = &g->leaf[i], old = *p;
    uint64_t ro = (old & ~ARM_PTE_AP(3ull)) | ARM_PTE_AP(AP_RORO);
    switch (op) {
    case ENTER:
        flush_start = flush_end = 0;
        assert(pmap_enter_pte(map, p, &old, ro & ~ARM_PTE_HINT, g->base + i * PAGE));
        assert(flush_start == g->base + i * PAGE && flush_end - flush_start == PAGE);
        break;
    case WIRE:
        table.wiredcnt = 0;
        pte_set_wired(map, p, true);
        assert(table.wiredcnt == 1);
        break;
    case REMOVE: write_pte_fast(p, ARM_PTE_EMPTY); break;
    case COMPRESS: write_pte_fast(p, ARM_PTE_COMPRESSED); break;
    case PROTECT: write_pte_fast(p, ro); break;
    case CLEAR_AF: write_pte_fast(p, old & ~ARM_PTE_AF); break;
    case WIMG: write_pte_fast(p, old | (1ull << 2)); break;
    default: abort();
    }
}

int main(void)
{
    exercise_counts();
    struct group orig = fixture(), hinted = orig;
    assert(uniform(&orig, false));
    orig.base += PAGE;
    assert(!uniform(&orig, false));
    orig = fixture();
    for (unsigned i = 0; i < N; ++i) {
        for (unsigned b = 0; b < 64; ++b) {
            struct group changed = orig;
            changed.leaf[i] ^= 1ull << b;
            assert(!uniform(&changed, false));
        }
    }
    // Consecutive but misaligned PA.
    for (unsigned i = 0; i < N; ++i) orig.leaf[i] += PAGE;
    assert(!uniform(&orig, false));
    orig = fixture();
    exercise_transition(&hinted, true);
    unsigned violations = 0;
    for (unsigned i = 0; i < N; ++i) {
        for (enum mutation m = ENTER; m < MUTATIONS; ++m) {
            struct group broken = hinted, safe = hinted, reference = orig;
            single_leaf(&broken, i, m);
            assert(has_hint(&broken) && !uniform(&broken, true));
            ++violations;
            safe.referenced = 1u << i;
            safe.modified = 1u << ((i+1) % N);
            struct trace demote = transition(&safe, false);
            assert(replay(&safe, &demote, false));
            assert(safe.referenced == UINT16_MAX && safe.modified == UINT16_MAX);
            single_leaf(&safe, i, m);
            single_leaf(&reference, i, m);
            assert(!has_hint(&safe) && !memcmp(safe.leaf, reference.leaf, sizeof(safe.leaf)));
        }
    }
    exercise_transition(&hinted, false);
    assert(!memcmp(hinted.leaf, orig.leaf, sizeof(orig.leaf)));
    printf("descriptor mutants=%u trace mutants=%u partial writes violating group=%u demoted controls=%u\n",
           N * 64, bad_traces, violations, violations);
}
