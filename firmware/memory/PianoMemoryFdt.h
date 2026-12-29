// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_MEMORY_FDT_H
#define PIANO_MEMORY_FDT_H

typedef __UINT8_TYPE__  em_u8;
typedef __UINT32_TYPE__ em_u32;
typedef __UINT64_TYPE__ em_u64;
typedef __SIZE_TYPE__   em_size;

_Static_assert(sizeof(em_u8) == 1 && sizeof(em_u32) == 4 && sizeof(em_u64) == 8,
               "PianoMemoryFdt fixed-width integer sizes");

#define EM_PAGE_SIZE    4096ULL
#define EM_MAX_BANKS    16U
#define EM_MAX_MAIN     64U
#define EM_MAX_EXCLUDED 64U
#define EM_MAX_OUTSIDE  128U
#define EM_MAX_MPSS     2U
#define EM_MAX_FD_ROWS  128U
#define EM_MAX_FDT_SIZE (16U * 1024U * 1024U)

struct em_range {
    em_u64 start;
    em_u64 end;
};

struct em_run {
    em_u64 base;
    em_u64 size;
};

struct em_memory_layout {
    struct em_range banks[EM_MAX_BANKS];
    em_u32 bank_count;
    struct em_range main[EM_MAX_MAIN];
    em_u32 main_count;
    struct em_range excluded[EM_MAX_EXCLUDED];
    em_u32 excluded_count;
    struct em_range outside[EM_MAX_OUTSIDE];
    em_u32 outside_count;
    em_u64 granted_bytes;
    em_u64 dram_base;
    em_u64 dram_size;
    em_u64 main_base;
    em_u64 main_span;
    em_u64 main_usable;
    em_u32 fdt_total_size;
    em_u32 piano_compatible;
    // The reserved-memory mpss/mpss@ or stock mpss_region@<hex> child: the PIL gate (a) route (DarwinBoot 0006). The rows are
    // kept only when exactly one route candidate lies inside PIL_MODEM; stock rows without "disabled" are unproven and need the
    // before-EBS and hand-off MPSS surveys.
    struct em_range mpss[EM_MAX_MPSS];
    em_u32 mpss_count;
    em_u32 mpss_unproven;
    char mpss_node[32];
};

enum em_base_kind {
    EM_BASE_OTHER_USABLE = 0,
    EM_BASE_OTHER_FIXED  = 1,
    EM_BASE_DXE_HEAP     = 2,
    EM_BASE_SPLIT_BOOT   = 3,
};

struct em_base_region {
    em_u64 start;
    em_u64 end;
    em_u32 kind;
    em_u32 base_index;
};

enum em_fd_source {
    EM_FD_COPY_BASE   = 0,
    EM_FD_DXE_HEAP    = 1,
    EM_FD_SPLIT_HELD  = 2,
    EM_FD_SPLIT_BOOT  = 3,
    EM_FD_ABL_BOOT    = 4,
    EM_FD_XNU_RAM     = 5,
    EM_FD_RAMOOPS     = 6,
};

struct em_fd_entry {
    em_u64 start;
    em_u64 end;
    em_u32 source;
    em_u32 base_index;
    em_u32 sub_index;
};

struct em_fd_plan {
    struct em_fd_entry entries[EM_MAX_FD_ROWS];
    em_u32 entry_count;
    struct em_run outside_eligible[EM_MAX_OUTSIDE];
    em_u32 eligible_count;
};

// Parse a live ABL flattened device tree and combine with fixed board reserved
// intervals (from PianoBoard.h) into the XNU/UEFI physical RAM layout.
// fdt_address is the physical handoff address, or zero for an offline blob.
int em_parse_fdt(
    const void *fdt,
    em_size fdt_cap,
    em_u64 fdt_address,
    struct em_memory_layout *out);

// The message queues of the Gunyah resource manager, from the node that the hypervisor adds under /hypervisor: `reg` (the transmit
// and receive capabilities) and `interrupts` (three cells each), as they are in the tree. 0 without such a node.
#define EM_GUNYAH_RM_BYTES 40U
int em_find_gunyah_rm(const void *fdt, em_size fdt_cap, em_u8 out[EM_GUNYAH_RM_BYTES]);

// Apply the fd_map() policy (tests/bootram/memory_oracle.py) to a base UEFI descriptor table,
// returning the dynamic UEFI regions and the EFI-reclaimable outside RAM runs.
// Returns 1 on success.
int em_build_fd_plan(
    const struct em_memory_layout *layout,
    const struct em_base_region *base_regions,
    em_u32 base_count,
    em_u64 ramoops_start,
    em_u64 ramoops_end,
    struct em_fd_plan *out);

// Compute [start, end) minus all intervals in covered[0..covered_count) into out[0..out_cap).
// Returns count on success, or ~0U if out_cap is exceeded.
em_u32 em_subtract_single(
    em_u64 start,
    em_u64 end,
    const struct em_range *covered,
    em_u32 covered_count,
    struct em_range *out,
    em_u32 out_cap);

#endif
