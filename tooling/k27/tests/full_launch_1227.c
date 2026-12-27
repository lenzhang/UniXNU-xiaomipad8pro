// SPDX-License-Identifier: GPL-2.0-or-later
// Host stand-ins around the production split-slide branch and its two helpers.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { PAGE_SHIFT = 12, PAGE_SIZE = 1 << PAGE_SHIFT, SLIDE = 16384, N = SLIDE / PAGE_SIZE };
enum { FALSE, VM_PROT_READ, Z_WAITOK };
enum { KERN_SUCCESS, KERN_MEMORY_ERROR, KERN_ALREADY_WAITING, MACH_SEND_INTERRUPTED };
enum { VM_FAULT_SUCCESS, VM_FAULT_RETRY, VM_FAULT_INTERRUPTED, VM_FAULT_BUSY,
       VM_FAULT_MEMORY_SHORTAGE, VM_FAULT_MEMORY_ERROR, VM_FAULT_SUCCESS_NO_VM_PAGE };
typedef int kern_return_t, vm_prot_t;
typedef uintptr_t vm_offset_t, vm_object_offset_t, mach_vm_offset_t, pmap_paddr_t;
typedef struct object { int locked, paging; } *vm_object_t;
typedef struct page { vm_object_t object; unsigned index; bool busy; } *vm_page_t;
struct vm_object_fault_info {
    vm_object_offset_t lo_offset, hi_offset;
    int interruptible;
};
struct slide { vm_object_offset_t si_start, si_end; bool si_ptrauth; };
typedef struct pager {
    vm_object_t srp_backing_object;
    vm_object_offset_t srp_backing_offset;
    struct slide *srp_slide_info;
    int srp_jop_key;
} *shared_region_pager_t;

#define VM_PAGE_NULL NULL
#define VM_PAGE_OBJECT(p) ((p)->object)
#define VM_PAGE_GET_PHYS_PAGE(p) ((p)->index)
#define OS_FALLTHROUGH __attribute__((fallthrough))
#define phystokv(addr) (source + (addr))

// Second slide, deliberately not aligned to SLIDE in the backing object.
static const uintptr_t start = 5 * PAGE_SIZE, base = start + SLIDE;
static const uintptr_t slide_start_address = 0x100000000ULL;
static struct object backing, shadow;
static struct page pages[N], placeholder;
static unsigned char source[SLIDE], output[PAGE_SIZE], original[SLIDE];
static unsigned resident, reads, bytes, faults, waits, slides, buffers, releases;
static unsigned shared_region_pager_copied, shared_region_pager_slid, shared_region_pager_slid_error;
static int inject, slide_result;
static unsigned inject_at = 1;
static bool resume, bounds_ok, retried_clean, finished;

static void vm_object_lock(vm_object_t o) { assert(!o->locked); o->locked = 1; }
static void vm_object_unlock(vm_object_t o) { assert(o->locked); o->locked = 0; }
static void vm_object_paging_begin(vm_object_t o) { assert(o->locked && !o->paging); o->paging++; }
static void vm_object_paging_end(vm_object_t o) { assert(o->locked && o->paging); o->paging--; }
static void vm_page_wakeup_done(vm_object_t o, vm_page_t p)
{
    assert(o == p->object && o->locked && o->paging && p->busy);
    p->busy = false;
    releases++;
}
static void VM_PAGE_FREE(vm_page_t p)
{
    assert(p == &placeholder && p->busy && backing.locked && backing.paging);
    p->busy = false;
}
static void *kalloc_data(size_t n, int how)
{
    assert(how == Z_WAITOK && n == SLIDE && !buffers);
    buffers++;
    return malloc(n);
}
static void kfree_data(void *p, size_t n)
{
    assert(buffers == 1 && n == SLIDE);
    free(p);
    buffers--;
}
static bool vm_page_wait(int interruptible)
{
    assert(!backing.locked && !backing.paging && interruptible);
    waits++;
    return resume;
}

static int vm_fault_page(vm_object_t o, uintptr_t off, int access, int resident_only,
                         int lookup, int *prot, vm_page_t *page, vm_page_t *top,
                         void *type, int *error, int wire, struct vm_object_fault_info *info, void *ctx)
{
    assert(o == &backing && o->locked && o->paging && !placeholder.busy);
    assert(!shadow.locked && !shadow.paging && buffers == 1);
    assert(!resident_only && !lookup && !type && !wire && !ctx);
    assert(access == VM_PROT_READ && *prot == access && !*page && !*error);
    assert(off >= base && off < base + SLIDE && off % PAGE_SIZE == 0);
    unsigned i = (off - base) / PAGE_SIZE;
    assert(!pages[i].busy);
    bool clean = info->lo_offset == base && info->hi_offset == base + SLIDE;
    bounds_ok &= clean;
    if (faults == 1) retried_clean = clean;
    faults++;
    // Emulate a contiguous forward page-in inside the bounds supplied by VM.
    // A fault itself must be satisfied even if only the primary range was passed.
    if (!(resident & (1u << i)) && (faults != inject_at || inject == VM_FAULT_SUCCESS)) {
        reads++;
        for (unsigned j = i; j < N && !(resident & (1u << j)); ++j) {
            if (j != i && (off < info->lo_offset || base + j * PAGE_SIZE >= info->hi_offset)) break;
            resident |= 1u << j;
            bytes += PAGE_SIZE;
        }
    }
    // A walk into a shadow can shift both bounds, including on VM_FAULT_RETRY.
    info->lo_offset += SLIDE;
    info->hi_offset += SLIDE;
    if (faults == inject_at && inject != VM_FAULT_SUCCESS) {
        if (inject != VM_FAULT_SUCCESS_NO_VM_PAGE) {
            vm_object_paging_end(o);
            vm_object_unlock(o);
        }
        if (inject == VM_FAULT_MEMORY_ERROR) *error = KERN_MEMORY_ERROR;
        return inject;
    }
    *page = &pages[i];
    (*page)->busy = true;
    *top = NULL;
    if ((*page)->object == &shadow) {
        *top = &placeholder;
        placeholder.busy = true;
        vm_object_unlock(o);
        vm_object_lock(&shadow);
        vm_object_paging_begin(&shadow);
    }
    return VM_FAULT_SUCCESS;
}

static int vm_shared_region_slide_page(struct slide *s, uintptr_t va, uintptr_t address,
                                       uint32_t number, int key)
{
    assert(address == slide_start_address + SLIDE && number == 1 && !key);
    assert(!backing.paging && !shadow.paging && buffers == 1);
    unsigned char *window = (unsigned char *)va;
    for (unsigned i = 0; i < SLIDE; ++i) {
        assert(window[i] == (base + i < s->si_end ? original[i] : 0));
        window[i] ^= 0x5a;
    }
    slides++;
    return slide_result;
}

#include "pager_helpers.inc"

static int request(unsigned primary, unsigned count)
{
    struct slide slide = {start, base + count * PAGE_SIZE, false};
    struct pager state = {&backing, PAGE_SIZE, &slide, 0};
    shared_region_pager_t pager = &state;
    vm_object_t src_top_object = &backing, src_page_object = &shadow;
    vm_page_t src_page = &pages[primary], top_page = &placeholder;
    uintptr_t offset = base - state.srp_backing_offset, cur_offset = primary * PAGE_SIZE;
    uintptr_t src_vaddr = (uintptr_t)(source + cur_offset), dst_vaddr = (uintptr_t)output;
    vm_offset_t slide_info_page_size = SLIDE;
    struct vm_object_fault_info fault_info = {base + cur_offset, base + cur_offset + PAGE_SIZE, 1};
    int kr, retval = KERN_SUCCESS;
    backing.paging = shadow.paging = 1;
    src_page->object = &shadow;
    src_page->busy = top_page->busy = true;
    resident |= 1u << primary;

#include "pager_request.inc"
    finished = true;
done:
    assert(!src_page && !top_page && !buffers && !placeholder.busy);
    assert(!backing.paging && !shadow.paging && !backing.locked && !shadow.locked);
    for (unsigned i = 0; i < N; ++i) assert(!pages[i].busy);
    assert(!memcmp(source, original, SLIDE));
    bounds_ok &= fault_info.lo_offset == base + cur_offset &&
                 fault_info.hi_offset == base + cur_offset + PAGE_SIZE;
    return retval;
}

static bool run(const char *name, unsigned primary, unsigned count, unsigned warm,
                int fault, bool can_wait, int slide_status, int expected, unsigned io)
{
    for (unsigned i = 0; i < N; ++i)
        pages[i] = (struct page){i % 2 ? &shadow : &backing, i, false};
    memset(output, 0xa5, sizeof(output));
    resident = warm;
    reads = bytes = faults = waits = slides = releases = 0;
    shared_region_pager_copied = shared_region_pager_slid = shared_region_pager_slid_error = 0;
    inject = fault;
    resume = can_wait;
    slide_result = slide_status;
    bounds_ok = true;
    retried_clean = finished = false;
    int result = request(primary, count);
    bool retry = fault == VM_FAULT_RETRY || (fault == VM_FAULT_MEMORY_SHORTAGE && resume);
    bool transient = expected == KERN_ALREADY_WAITING || expected == MACH_SEND_INTERRUPTED;
    bool gathered = fault == VM_FAULT_SUCCESS || retry;
    unsigned missing = count - 1 - __builtin_popcount(warm & ~(1u << primary));
    unsigned read_bytes = gathered ? missing * PAGE_SIZE : (inject_at - 1) * PAGE_SIZE;
    bool ok = bytes == read_bytes && result == expected && finished != transient && bounds_ok && reads == io &&
              (!retry || retried_clean) && waits == (fault == VM_FAULT_MEMORY_SHORTAGE) &&
              faults == (gathered ? count - 1 + retry : inject_at) &&
              releases == (gathered ? count : inject_at) &&
              slides == gathered && shared_region_pager_copied == 0 &&
              shared_region_pager_slid == (expected == KERN_SUCCESS) &&
              shared_region_pager_slid_error == (expected == KERN_MEMORY_ERROR);
    for (unsigned i = 0; i < PAGE_SIZE; ++i)
        ok &= output[i] == (expected ? 0xa5 : (original[primary * PAGE_SIZE + i] ^ 0x5a));
    printf("%s %-16s faults=%u reads=%u bytes=%u result=%d bounds=%d hard=%u\n",
           ok ? "PASS" : "FAIL", name, faults, reads, bytes, result, bounds_ok,
           shared_region_pager_slid_error);
    return !ok;
}

int main(void)
{
    for (unsigned i = 0; i < SLIDE; ++i) source[i] = original[i] = (i / PAGE_SIZE) * 17 + i;
    int bad = 0;
    bad += run("cold", 0, N, 0, VM_FAULT_SUCCESS, false, 0, KERN_SUCCESS, 1);
    bad += run("middle", 1, N, 0, VM_FAULT_SUCCESS, false, 0, KERN_SUCCESS, 2);
    bad += run("resident", 2, N, 15, VM_FAULT_SUCCESS, false, 0, KERN_SUCCESS, 0);
    bad += run("last", 3, N, 0, VM_FAULT_SUCCESS, false, 0, KERN_SUCCESS, 1);
    bad += run("zero-tail", 1, 2, 0, VM_FAULT_SUCCESS, false, 0, KERN_SUCCESS, 1);
    bad += run("shadow-retry", 0, N, 0, VM_FAULT_RETRY, false, 0, KERN_SUCCESS, 1);
    bad += run("wait-resume", 0, N, 0, VM_FAULT_MEMORY_SHORTAGE, true, 0, KERN_SUCCESS, 1);
    bad += run("wait-interrupt", 0, N, 0, VM_FAULT_MEMORY_SHORTAGE, false, 0, MACH_SEND_INTERRUPTED, 0);
    bad += run("interrupted", 0, N, 0, VM_FAULT_INTERRUPTED, false, 0, MACH_SEND_INTERRUPTED, 0);
    bad += run("busy", 0, N, 0, VM_FAULT_BUSY, false, 0, KERN_ALREADY_WAITING, 0);
    bad += run("no-page", 0, N, 0, VM_FAULT_SUCCESS_NO_VM_PAGE, false, 0, KERN_MEMORY_ERROR, 0);
    bad += run("memory-error", 0, N, 0, VM_FAULT_MEMORY_ERROR, false, 0, KERN_MEMORY_ERROR, 0);
    bad += run("slide-error", 0, N, 0, VM_FAULT_SUCCESS, false, KERN_MEMORY_ERROR, KERN_MEMORY_ERROR, 1);
    // A completed neighbour must not hide the failure in the second cold run.
    inject_at = 2;
    bad += run("late-busy", 1, N, 0, VM_FAULT_BUSY, false, 0, KERN_ALREADY_WAITING, 1);
    bad += run("late-error", 1, N, 0, VM_FAULT_MEMORY_ERROR, false, 0, KERN_MEMORY_ERROR, 1);
    return bad != 0;
}
