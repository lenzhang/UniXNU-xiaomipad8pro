/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The compressor's kernel VA, as the boot settles it: vm_compressor_set_size() and vm_compressor_fit_kva() of
 * vm_compressor.c and their caller kmem_add_extra_claims() of vm_kern.c, taken from the patched tree
 * (claim_part.h, claim_kern_part.h) and run on one unit's managed memory, kernel map window and other claims.
 *
 *   test_compressor_claim MAX_MEM WINDOW OTHER_CLAIMS [VM_COMPRESSION_LIMIT_PAGES]
 */
#include "swap_backing_env.h"
#include <vm/piano_vm_budget.h>
#undef printf

_Noreturn void
panic(const char *fmt, ...)
{
	fprintf(stderr, "panic: %s\n", fmt);
	exit(99);
}
int klog(const char *fmt, ...) { (void)fmt; return 0; }

#define ptoa_64(p) ((uint64_t)(p) << PAGE_SHIFT)
#define round_page(x) (((x) + PAGE_MASK) & ~(vm_map_size_t)PAGE_MASK)
#define trunc_page(x) ((x) & ~(vm_map_size_t)PAGE_MASK)
#define VM_MAP_PAGE_MASK(m) PAGE_MASK
#define VM_MAP_PAGE_SIZE(m) PAGE_SIZE
#define vm_map_round_page(x, m) (((x) + (m)) & ~(vm_size_t)(m))
#define C_SEG_BYTES_TO_OFFSET(bytes) ((bytes) / (int) sizeof(int32_t))
#define C_SEG_MAX_LIMIT (UINT_MAX)
#define C_SEG_BUFSIZE_DEFAULT 65536             /* vm_compressor.c: arm64 OSX */
#define C_SEG_BUFSIZE_ARM_SWAP 65536
#define VM_COMPRESSOR_MAX_POOL_SIZE (192ULL << 30)

struct c_slot_mapping { uint32_t s_cseg:22, s_cindx:10; };
union c_segu { void *c_seg; uintptr_t c_segno; };
static vm_map_t kernel_map;
static uint64_t max_mem, compressor_pool_size, compressor_pool_max_size;
static uint32_t vm_compression_limit, compressor_pool_multiplier;
static uint32_t c_seg_bufsize, c_seg_allocsize, c_seg_max_pages, c_seg_off_limit, c_seg_slot_var_array_min_len;
static uint32_t c_segments_limit, c_segments_nearing_limit, c_segments_incore_limit;
static uint32_t c_segment_pages_compressed_limit, c_segment_pages_compressed_nearing_limit;
static vm_map_size_t compressor_size;
static vm_size_t c_buffers_size;
bool memorystatus_swap_all_apps, freezer_incore_cseg_acct = true, piano_vm_budget = true;
static void vm_compressor_swap_init_swap_file_limit(void) {}
static uint64_t vm_swap_get_max_configured_space(void) { return (uint64_t)VM_MAX_SWAP_FILE_NUM << 30; }

#include "claim_part.h"                         /* vm_compressor_set_size(), vm_compressor_fit_kva() */

/* vm_kern.c's claim list, with the compressor's own claim among the others */
struct mach_vm_range { uint64_t min_address, max_address; };
#define mach_vm_range_size(r) ((r)->max_address - (r)->min_address)
struct kmem_range_startup_spec { const char *kc_name; struct mach_vm_range *kc_range; vm_map_size_t kc_size; int kc_flags; };
enum { KMEM_RANGE_ID_PTR_0, KMEM_RANGE_ID_PTR_1, KMEM_RANGE_ID_PTR_2, KMEM_RANGE_ID_DATA_PRIVATE,
       KMEM_RANGE_ID_DATA_SHARED, KMEM_RANGE_ID_IO, KMEM_RANGE_ID_NUM_PTR = 3 };
#define KC_NO_ENTRY 1
#define kmem_range(id) ((void)(id), (struct mach_vm_range *)0)
#define ZSECURITY_CONFIG(x) 0                   /* no KTRR or CTRR: one pointer range (vm_kern.c) */
static struct kmem_range_startup_spec kmem_claims[50];
static uint32_t kmem_claim_count;
static vm_map_size_t data_range_size, shared_data_range_size, ptr_range_size;
static vm_map_size_t kmem_claim_to_allocation_size(vm_map_size_t s, bool last) { (void)last; return s; }
static vm_map_size_t kmem_allocation_to_claim_size(vm_map_size_t s) { return s; }

#include "claim_kern_part.h"                    /* kmem_add_extra_claims() */

int
main(int argc, char **argv)
{
	struct mach_vm_range window = { 0, 0 };
	uint64_t total = 0;

	if (argc < 4) {
		return 2;
	}
	max_mem = strtoull(argv[1], NULL, 10);
	window.max_address = strtoull(argv[2], NULL, 10);
	vm_compression_limit = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 10) : 0;
	vm_compressor_set_size();
	kmem_claims[kmem_claim_count++] = (struct kmem_range_startup_spec){ .kc_name = "zones and the fixed maps",
		.kc_size = strtoull(argv[3], NULL, 10) };
	kmem_claims[kmem_claim_count++] = (struct kmem_range_startup_spec){ .kc_name = "compressor",
		.kc_size = compressor_size };
	kmem_add_extra_claims(window);
	for (uint32_t i = 0; i < kmem_claim_count; i++) {
		total += kmem_claims[i].kc_size;
	}
	assert(total <= window.max_address && kmem_claims[1].kc_size == compressor_size);
	printf("%u %u %u %llu %llu %llu\n", c_segments_limit, c_segments_nearing_limit, c_segment_pages_compressed_limit,
	    (unsigned long long)compressor_size, (unsigned long long)ptr_range_size, (unsigned long long)data_range_size);
	return 0;
}
