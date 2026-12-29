/* SPDX-License-Identifier: MIT */
#ifndef ARM_SMMU_4K_H
#define ARM_SMMU_4K_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ArmSmmu4KSuccess = 0, ArmSmmu4KArgument, ArmSmmu4KBadRange,
    ArmSmmu4KOverlap, ArmSmmu4KCapacity, ArmSmmu4KBudget,
    ArmSmmu4KUnsupported, ArmSmmu4KStateMismatch,
    ArmSmmu4KIoError, ArmSmmu4KTimeout, ArmSmmu4KBusy, ArmSmmu4KFault
} ArmSmmu4KStatus;
typedef struct {
    unsigned input_bits;           /* 32..48, low-address TTBR0 profile. */
    unsigned output_bits;          /* 32,36,40,42,44,48. */
    uint64_t table_physical;        /* Caller-owned contiguous pool, aligned 4K. */
    size_t leaf_budget;            /* Explicit upper bound on mapping work. */
} ArmSmmu4KConfig;
enum {ArmSmmu4KRead=1,ArmSmmu4KWrite=2,ArmSmmu4KExecute=4,ArmSmmu4KPrivileged=8};
/* The Contiguous hint of the ARMv8 long-descriptor format: ARM DDI 0487 D8.6.1 ("Contiguous, [52]"). It says the translation is one
 * of an aligned, physically contiguous set of translations with the same attributes, which a TLB may hold as ONE entry. Bits [15:12]
 * are RES0 in this format: the REA's "bits [15:12]" is the legacy ARMv8.0 implementation-defined hint, which MMU-500 merges only when
 * ACTLR.CH1EN is set - and the MMU-500 TRM (3.6.1) identifies ACTLR bit 0 as CMTLB and bit 1 as CPRE, so the GPU context banks' vendor
 * ACTLR of 0x303 does not show CH1EN and this lane changes no ACTLR.
 * No Linux precedent backs this: upstream drivers/iommu/io-pgtable-arm.c defines ARM_LPAE_PTE_CONT but never installs contiguous
 * groups, and arm-smmu-qcom.c does not add them. What is architecturally valid is the bit itself - MMU-500 erratum 841119 discusses
 * exactly these 4 KiB pages carrying the hint. Whether the hint shortens the walk on SM8750, and by how much, is to be measured on
 * the pad; nothing here claims a TLB-reach gain that has not been measured. */
#define ArmSmmu4KContiguous UINT64_C(0x0010000000000000)
#define ArmSmmu4KHintBytes UINT64_C(65536)    /* 16 4 KiB leaves, one TLB entry */
/* The level-2 block descriptor of the same long-descriptor format (ARM DDI 0487 D8.3, VMSAv8-64, 4 KiB granule): bits [1:0] are
 * 0b01 and the output address is 2 MiB aligned in bits [47:21] (D8.3.3: bits [20:12] are RES0 in a block descriptor). An SMMU-500
 * stage-1 context with TCR.TG0 = 0b00 (4 KiB, A830SmmuAnnibaleTcr and the kit's encoder) walks block descriptors at level 2 without
 * any TCR or other register change; they are pure table entries, so nothing touches the hypervisor-emulated global space. A
 * block's attributes are the leaf attributes (AF, nG, AP, SH, AttrIndx, PXN/UXN) with the low two bits 0b01 instead of 0b11. */
#define ArmSmmu4KBlockBytes (UINT64_C(2)<<20)
#define ArmSmmu4KBlockPA UINT64_C(0x0000ffffffe00000)   /* block descriptor output address, PA[47:21] */
#define ArmSmmu4KBlockLow UINT64_C(0x00000000001ff000)  /* RES0 PA[20:12] of a block descriptor */
/* Whether the 4 KiB leaf of va takes the hint in the physically contiguous mapping [iova, iova + bytes) starting at
 * physical: its whole 64 KiB block lies inside the mapping and the block's physical start is 64 KiB aligned. The bit goes on
 * all 16 leaves of the aligned block: it describes the whole set, so a leaf that leaves it off does not join the set. */
static inline int ArmSmmu4KHintLeaf(uint64_t iova,uint64_t physical,uint64_t bytes,uint64_t va)
{
    if(bytes<ArmSmmu4KHintBytes)return 0;
    const uint64_t block=va&~(ArmSmmu4KHintBytes-1);
    return block>=iova && bytes-(block-iova)>=ArmSmmu4KHintBytes &&
        !((physical+(block-iova))&(ArmSmmu4KHintBytes-1));
}
typedef struct {
    uint64_t iova, physical, bytes;
    unsigned permissions;          /* Read required; optional Write/Execute/Privileged. */
    unsigned writeback;            /* 0=normal NC, 1=normal WB/WA. */
    unsigned shareability;         /* 2=outer, 3=inner; explicit, no default. */
} ArmSmmu4KRange;
typedef struct {
    uint64_t root_physical;
    uint64_t mair;                 /* NC at index 0, WB/WA at index 1. */
    size_t table_pages, leaf_pages;
    unsigned start_level;
    unsigned upper_region;        /* 0=Build TTBR0, 1=BuildUpper TTBR1. */
} ArmSmmu4KResult;

/* Build inactive ARM LPAE stage-1 tables with 4K level-3 leaves, and a 2 MiB level-2 block descriptor for a whole aligned block
 * whose IOVA, PA and length are 2 MiB aligned and physically contiguous (block descriptors carry no 64 KiB hint bit).
 * Sorted disjoint low IOVA ranges; no sign extension or input conversion.
 * No resource may map the table pool. Conflicting cache/shareability/privilege
 * aliases refuse. Default 1/3 retains unprivileged PXN/UXN behavior. Execute
 * and Privileged explicitly describe DEVICE-stage1 accesses (e.g. firmware),
 * never CPU permissions or authorization to execute unauthenticated images.
 * All validation/capacity checks precede table writes. Failure zeros result
 * and leaves tables untouched. Success writes only result.table_pages pages.
 * Caller guarantees real accessible, disjoint storage, immutable inputs,
 * native-endian uint64_t table storage aligned to at least 8 bytes, actual
 * physical ownership and matching CPU attributes/cache maintenance.
 * NO MMIO, allocation, barriers, TLB operations or activation. This does NOT
 * prove hardware support, coherent walks or a live isolated GPU context. */
ArmSmmu4KStatus ArmSmmu4KBuild(const ArmSmmu4KConfig *config,
    const ArmSmmu4KRange *ranges, size_t range_count, uint64_t *tables,
    size_t table_capacity_pages, ArmSmmu4KResult *result);
/* Same native 4K format for TTBR1's upper, sign-extended address region.
 * IOVAs must already be in [2^64-2^input_bits,2^64); truncated low addresses
 * refuse. Uses the architectural partial-root index width. No lower-region
 * remapping, page-size conversion, MMIO or translation activation occurs. */
ArmSmmu4KStatus ArmSmmu4KBuildUpper(const ArmSmmu4KConfig *config,
    const ArmSmmu4KRange *ranges, size_t range_count, uint64_t *tables,
    size_t table_capacity_pages, ArmSmmu4KResult *result);
#ifdef __cplusplus
}
#endif
#endif
