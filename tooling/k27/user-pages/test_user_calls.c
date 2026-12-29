// SPDX-License-Identifier: BSD-2-Clause-Patent
// madvise() and mincore() of a process with 16 KiB pages on a kernel with 4 KiB pages, the counts of pages user space reads, and
// how far a block of contiguous device memory is mapped. calls.h holds the kernel's own functions; the VM below them is a stand-in.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE 4096
#define PAGE_MASK 4095
#define PAGE_MAX_SHIFT 14
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define __improbable(x) (x)
#undef __unused
#define __unused __attribute__((unused))

typedef uint64_t mach_vm_offset_t, mach_vm_size_t, user_addr_t, vm_map_offset_t, vm_object_offset_t, vm_object_size_t;
typedef uint64_t vm_addr_struct_t, vm_size_struct_t, mach_vm_offset_ut, mach_vm_size_ut;
typedef int kern_return_t, proc_t;
typedef unsigned mach_msg_type_number_t;
typedef struct { int shift; } *vm_map_t;
#define VM_MAP_NULL NULL
#define vm_map_page_shift(map) ((map)->shift)
#define vm_map_page_size(map) (1 << (map)->shift)
#define vm_map_page_mask(map) (vm_map_page_size(map) - 1)
static __typeof__(*(vm_map_t)0) process = {14};
#define current_map() (&process)

enum { KERN_SUCCESS, KERN_MEMORY_ERROR = 10, EINVAL = 22, ENOMEM = 12, EFAULT = 14, Z_WAITOK = 1, Z_ZERO = 2 };
enum { VM_SANITIZE_CALLER_MADVISE, VM_SANITIZE_CALLER_MINCORE, VM_SANITIZE_FLAGS_SIZE_ZERO_FALLTHROUGH, VM_SANITIZE_FLAGS_SIZE_ZERO_SUCCEEDS };
#define vm_sanitize_get_kr(kr) (kr)
#define kalloc_data(size, flags) calloc(1, size)
#define kfree_data(pointer, size) free(pointer)

// The header's two forms: with a mask, and with the map's.
static kern_return_t
sanitize(uint64_t address, uint64_t size, uint64_t mask, uint64_t *start, uint64_t *end, uint64_t *bytes)
{
	*start = address & ~mask;
	*end = (address + size + mask) & ~mask;
	*bytes = *end - *start;
	return KERN_SUCCESS;
}
#define SANITIZE_9(a, s, caller, mask, map, flags, start, end, size) sanitize(a, s, mask, start, end, size)
#define SANITIZE_8(a, s, caller, map, flags, start, end, size) sanitize(a, s, vm_map_page_mask(map), start, end, size)
#define PICK(a, b, c, d, e, f, g, h, i, name, ...) name
#define vm_sanitize_addr_size(...) PICK(__VA_ARGS__, SANITIZE_9, SANITIZE_8, 0)(__VA_ARGS__)

#define MAX_PAGE_RANGE_QUERY (1 << 22)
enum { VM_PAGE_QUERY_PAGE_PRESENT = 1, VM_PAGE_QUERY_PAGE_REF = 4, VM_PAGE_QUERY_PAGE_DIRTY = 8, VM_PAGE_QUERY_PAGE_PAGED_OUT = 16,
	   VM_PAGE_QUERY_PAGE_COPIED = 32, VM_PAGE_QUERY_PAGE_EXTERNAL = 64 };
enum { MINCORE_INCORE = 1, MINCORE_REFERENCED = 2, MINCORE_MODIFIED = 4, MINCORE_PAGED_OUT = 32, MINCORE_COPIED = 64, MINCORE_ANONYMOUS = 128 };
enum { VM_PAGE_INFO_BASIC = 1, VM_PAGE_INFO_BASIC_COUNT = 1 };
typedef struct vm_page_info_basic { int disposition; } *vm_page_info_basic_t;
typedef void *vm_page_info_t;
struct mincore_args { uint64_t addr, len; user_addr_t vec; };

// Every other page of the process is there.
static kern_return_t
vm_map_page_range_info_internal(vm_map_t map, uint64_t start, uint64_t end, int shift, int flavor, vm_page_info_t info, unsigned *count)
{
	(void)map; (void)flavor; (void)count;
	for (uint64_t at = start; at < end; at += 1ull << shift) {
		((vm_page_info_basic_t)info)[(at - start) >> shift].disposition =
		    VM_PAGE_QUERY_PAGE_EXTERNAL | (at >> 14 & 1 ? VM_PAGE_QUERY_PAGE_PRESENT : 0);
	}
	return KERN_SUCCESS;
}

static char vector[4096];
static size_t copied;
static int
copyout(const void *from, user_addr_t to, size_t size)
{
	assert(to + size <= sizeof(vector));
	memcpy(vector + to, from, size);
	copied += size;
	return 0;
}

#include "calls.h"

static void
advise(void)
{
	// malloc() gives back a piece in the kernel's pages: nothing outside of it, and nothing of it is left out.
	for (process.shift = 12; process.shift <= 14; process.shift += 2) {
		for (uint64_t at = 0x100000; at < 0x108000; at += PAGE_SIZE) {
			for (uint64_t length = PAGE_SIZE; length < 0x9000; length += PAGE_SIZE) {
				uint64_t start, end, size;
				assert(madvise_sanitize(&process, at, length, &start, &end, &size) == KERN_SUCCESS);
				assert(start == at && end == at + length && size == length);
			}
		}
	}
}

static void
resident(void)
{
	process.shift = 14;
	for (uint64_t pages = 1; pages <= 700; pages += 233) {		// more than one chunk of MAX_PAGE_RANGE_QUERY
		struct mincore_args arguments = {0x100000, pages * 16384, 0};
		memset(vector, 0x55, sizeof(vector));
		copied = 0;
		assert(!mincore(0, &arguments, NULL));
		assert(copied == pages && vector[pages] == 0x55);	// the vector a program sizes by getpagesize()
		for (uint64_t i = 0; i < pages; i++) {
			assert(vector[i] == (i & 1 ? MINCORE_INCORE : 0));
		}
	}
}

static void
counts(void)
{
	assert(VM_USER_PAGES(1024u) == 256 && VM_USER_PAGES((uint64_t)7) == 1 && VM_USER_PAGES(0u) == 0);
	assert(VM_USER_PAGES_ROUND(0) == 0 && VM_USER_PAGES_ROUND(1) == 1 && VM_USER_PAGES_ROUND(4) == 1 && VM_USER_PAGES_ROUND(5) == 2);
}

// A program touches an address of an entry of whole 16 KiB pages over contiguous device memory. block.h is the branch of
// vm_fault_internal() that maps such memory in one go; below it is a pmap that notes what physical memory the program got.
typedef uint64_t addr64_t, pmap_paddr_t;
typedef unsigned ppnum_t, vm_prot_t;
typedef struct pmap { uint64_t va, pa, pages; int calls; } *pmap_t;
typedef struct { uint64_t vo_size, vo_shadow_offset; bool pager_created, phys_contiguous; unsigned wimg_bits; } *vm_object_t;
typedef struct { uint64_t vme_start, vme_end, offset; vm_object_t object; } *vm_map_entry_t;
struct real_map { pmap_t pmap; };
#define VM_OBJECT_NULL NULL
#define VME_OBJECT(entry) ((entry)->object)
#define VME_OFFSET(entry) ((entry)->offset)
#define VM_MAP_PAGE_ALIGNED(address, mask) (!((address) & (mask)))
#define vm_map_lock_ctx_from_parent_address(ctx, address) ((void)(ctx), (address))
enum { VM_WIMG_MASK = 0xff, VM_MEM_SUPERPAGE = 0x100, ENTRY = 0x10000000, MEMORY = 0x80000000 };

static kern_return_t
pmap_map_block_addr(pmap_t pmap, addr64_t va, pmap_paddr_t pa, uint32_t pages, vm_prot_t prot, int attributes, unsigned flags)
{
	(void)prot; (void)attributes; (void)flags;
	*pmap = (struct pmap){va, pa, pages, pmap->calls + 1};
	return KERN_SUCCESS;
}

static kern_return_t
block_fault(vm_map_entry_t entry, vm_object_t object, struct real_map *real_map, uint64_t vaddr, pmap_t caller_pmap,
    uint64_t caller_pmap_addr, ppnum_t *physpage_p)
{
	const int fault_page_shift = PAGE_SHIFT;
	const vm_prot_t prot = 3;
	void *ctx = NULL;
	kern_return_t kr;
#include "block.h"
	kr = KERN_SUCCESS;
cleanup:
	return kr;
}

static void
touch(uint64_t object_pages, uint64_t entry_offset, uint64_t at)
{
	__typeof__(*(vm_object_t)0) object = {object_pages * PAGE_SIZE, MEMORY, false, true, 0};
	const uint64_t whole = (object.vo_size + 16383) & ~16383ull;
	__typeof__(*(vm_map_entry_t)0) entry = {ENTRY, ENTRY + whole, entry_offset, &object};
	for (int caller = 0; caller < 2; caller++) {			// the program's own pmap, and one the caller names
		struct pmap pmap = {0, 0, 0, 0};
		struct real_map map = {&pmap};
		ppnum_t physical = 0;
		const kern_return_t kr = block_fault(&entry, &object, &map, ENTRY + at, caller ? &pmap : NULL, ENTRY + at, &physical);
		if (entry_offset + at >= object.vo_size) {
			// Nothing is mapped and the program gets an error: with KERN_SUCCESS it would touch the address again for ever.
			assert(kr == KERN_MEMORY_ERROR && !pmap.calls && !physical);
			continue;
		}
		assert(kr == KERN_SUCCESS && pmap.calls == 1);
		assert(pmap.va == ENTRY && pmap.pa == MEMORY + entry_offset);
		const uint64_t end = pmap.pages * PAGE_SIZE;
		assert(at < end && end <= whole);				// the address touched is there, and nothing behind the entry
		assert(pmap.pa + end == MEMORY + MIN(entry_offset + whole, object.vo_size));	// up to the end of the object
	}
}

static void
device(void)
{
	touch(3, 0, 0x3000);						// offset == size: 12 KiB in an entry of 16
	touch(1, 0, 0x2000);						// offset > size
	touch(4, 0, 0x3000);						// a whole page of the program, mapped as before
	for (uint64_t object = 1; object <= 12; object++) {
		const uint64_t whole = (object * PAGE_SIZE + 16383) & ~16383ull;
		for (uint64_t offset = 0; offset <= whole; offset += 16384) {	// also entries that begin inside or behind the object
			for (uint64_t at = 0; at < whole; at += PAGE_SIZE) {
				touch(object, offset, at);
			}
		}
	}
}

int
main(void)
{
	advise();
	resident();
	counts();
	device();
	return 0;
}
