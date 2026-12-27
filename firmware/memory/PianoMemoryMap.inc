// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by the board MemoryMapLib. SEC builds the live map from ABL's FDT
// before MMU setup; DXE consumers (UniXNU.efi) read the static base table.
#include "PianoBoard.h"

STATIC EFI_MEMORY_REGION_DESCRIPTOR gMemoryDescriptor[MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT];
STATIC UINT8 mRegionCount = 0;

static BOOLEAN em_name_eq(const CHAR8 *a, const CHAR8 *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static VOID em_format_name(CHAR8 dst[MAX_MEMORY_REGION_NAME_LENGTH], const CHAR8 *prefix, const CHAR8 *suffix, UINT32 idx, BOOLEAN omitZero)
{
    UINTN p = 0;
    while (prefix && *prefix && p + 1 < MAX_MEMORY_REGION_NAME_LENGTH) dst[p++] = *prefix++;
    while (suffix && *suffix && p + 1 < MAX_MEMORY_REGION_NAME_LENGTH) dst[p++] = *suffix++;
    if (!(omitZero && idx == 0U)) {
        CHAR8 digits[12];
        UINTN d = 0;
        UINT32 v = idx;
        do {
            digits[d++] = (CHAR8)('0' + (v % 10U));
            v /= 10U;
        } while (v != 0U && d < sizeof(digits));
        while (d > 0U && p + 1 < MAX_MEMORY_REGION_NAME_LENGTH) dst[p++] = digits[--d];
    }
    while (p < MAX_MEMORY_REGION_NAME_LENGTH) dst[p++] = '\0';
}

BOOLEAN
BuildDynamicMemoryMap(CONST VOID *Fdt, UINTN FdtBytes, UINT64 FdtAddress)
{
    struct em_memory_layout layout;
    if (!em_parse_fdt(Fdt, FdtBytes, FdtAddress, &layout))
        return FALSE;

    UINT32 baseCount = (UINT32)ARRAY_SIZE(mBaseMemoryDescriptor);
    if (baseCount > MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT)
        return FALSE;

    struct em_base_region baseRegs[MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT];
    for (UINT32 i = 0; i < baseCount; ++i) {
        CONST EFI_MEMORY_REGION_DESCRIPTOR *r = &mBaseMemoryDescriptor[i];
        baseRegs[i].start = r->Address;
        baseRegs[i].end = r->Address + r->Length;
        baseRegs[i].base_index = i;
        if (em_name_eq(r->Name, "DXE_Heap")) {
            baseRegs[i].kind = EM_BASE_DXE_HEAP;
        } else if (em_name_eq(r->Name, "Kernel")) {
            // Piano protects PIL_Reserved with an XPU during DXE (see
            // tooling/switch/check-fd-patch.py). Keep its base attributes.
            baseRegs[i].kind = EM_BASE_SPLIT_BOOT;
        } else if (r->HobOption == NoHob || r->HobOption == AddDev ||
                   r->MemoryType == Reserv || r->MemoryType == RtData ||
                   r->MemoryType == RtCode || r->MemoryType == MmIO) {
            baseRegs[i].kind = EM_BASE_OTHER_FIXED;
        } else {
            baseRegs[i].kind = EM_BASE_OTHER_USABLE;
        }
    }

    struct em_fd_plan plan;
    if (!em_build_fd_plan(&layout, baseRegs, baseCount,
                          PIANO_RAMOOPS_BASE, PIANO_RAMOOPS_END, &plan))
        return FALSE;
    if (plan.entry_count >= MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT)
        return FALSE;

    UINT8 count = 0;
    for (UINT32 i = 0; i < plan.entry_count; ++i) {
        CONST struct em_fd_entry *e = &plan.entries[i];
        EFI_MEMORY_REGION_DESCRIPTOR *dst = &gMemoryDescriptor[count++];
        if (e->source == EM_FD_COPY_BASE) {
            *dst = mBaseMemoryDescriptor[e->base_index];
        } else if (e->source == EM_FD_DXE_HEAP) {
            *dst = mBaseMemoryDescriptor[e->base_index];
            em_format_name(dst->Name, "DXE_Heap", NULL, e->sub_index, TRUE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
        } else if (e->source == EM_FD_SPLIT_HELD) {
            *dst = mBaseMemoryDescriptor[e->base_index];
            dst->MemoryType = Reserv;
            em_format_name(dst->Name, mBaseMemoryDescriptor[e->base_index].Name, "Held", e->sub_index, FALSE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
        } else if (e->source == EM_FD_SPLIT_BOOT) {
            if (baseRegs[e->base_index].kind == EM_BASE_OTHER_USABLE) {
                *dst = mBaseMemoryDescriptor[e->base_index];
                em_format_name(dst->Name, mBaseMemoryDescriptor[e->base_index].Name, NULL, e->sub_index, TRUE);
                dst->Address = e->start;
                dst->Length = e->end - e->start;
                continue;
            }
            em_format_name(dst->Name, mBaseMemoryDescriptor[e->base_index].Name, "Boot", e->sub_index, FALSE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
            dst->HobOption = AddMem;
            dst->ResourceType = SYS_MEM;
            dst->ResourceAttribute = SYS_MEM_CAP;
            dst->MemoryType = BsData;
            dst->ArmAttributes = WRITE_BACK_XN;
        } else if (e->source == EM_FD_ABL_BOOT) {
            em_format_name(dst->Name, "ABL_Boot", NULL, e->sub_index, FALSE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
            dst->HobOption = AddMem;
            dst->ResourceType = SYS_MEM;
            dst->ResourceAttribute = SYS_MEM_CAP;
            dst->MemoryType = BsData;
            dst->ArmAttributes = WRITE_BACK_XN;
        } else if (e->source == EM_FD_XNU_RAM) {
            em_format_name(dst->Name, "XNU_RAM", NULL, e->sub_index, TRUE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
            dst->HobOption = AddMem;
            dst->ResourceType = SYS_MEM;
            dst->ResourceAttribute = SYS_MEM_CAP;
            // DarwinBoot takes each high run with AllocateAddress before copying.
            dst->MemoryType = Conv;
            dst->ArmAttributes = WRITE_BACK_XN;
        } else if (e->source == EM_FD_RAMOOPS) {
            em_format_name(dst->Name, "Ramoops", NULL, e->sub_index, TRUE);
            dst->Address = e->start;
            dst->Length = e->end - e->start;
            dst->HobOption = AddMem;
            dst->ResourceType = MEM_RES;
            dst->ResourceAttribute = UNCACHEABLE;
            dst->MemoryType = Reserv;
            dst->ArmAttributes = UNCACHED_UNBUFFERED_XN;
        } else {
            return FALSE;
        }
    }
    // Keep the entry argument mapped across MMU enable for the DXE HOB reader.
    UINT64 fdtAddr = FdtAddress;
    UINT64 fdtStart = fdtAddr & ~4095ULL;
    if (fdtAddr > MAX_UINT64 - (UINT64)layout.fdt_total_size)
        return FALSE;
    UINT64 fdtRawEnd = fdtAddr + (UINT64)layout.fdt_total_size;
    if (fdtRawEnd > MAX_UINT64 - 4095ULL)
        return FALSE;
    UINT64 fdtEnd = (fdtRawEnd + 4095ULL) & ~4095ULL;
    struct em_range mapped[MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT];
    for (UINT8 i = 0; i < count; ++i) {
        mapped[i].start = gMemoryDescriptor[i].Address;
        mapped[i].end = gMemoryDescriptor[i].Address + gMemoryDescriptor[i].Length;
    }
    struct em_range fdtGaps[16];
    em_u32 gapCount = em_subtract_single(fdtStart, fdtEnd, mapped, count, fdtGaps, 16U);
    if (gapCount == ~0U || (UINT32)count + gapCount >= MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT)
        return FALSE;
    for (em_u32 i = 0; i < gapCount; ++i) {
        EFI_MEMORY_REGION_DESCRIPTOR *dst = &gMemoryDescriptor[count++];
        em_format_name(dst->Name, "ABL_FDT", NULL, i, TRUE);
        dst->Address = fdtGaps[i].start;
        dst->Length = fdtGaps[i].end - fdtGaps[i].start;
        dst->HobOption = AddMem;
        dst->ResourceType = MEM_RES;
        dst->ResourceAttribute = SYS_MEM_CAP;
        dst->MemoryType = Reserv;
        dst->ArmAttributes = WRITE_BACK_XN;
    }
    mRegionCount = count;
    return TRUE;
}

VOID
GetMemoryMap(OUT EFI_MEMORY_REGION_DESCRIPTOR **Regions, OUT UINT8 *Count)
{
    *Regions = mRegionCount ? gMemoryDescriptor : mBaseMemoryDescriptor;
    *Count = mRegionCount ? mRegionCount : (UINT8)ARRAY_SIZE(mBaseMemoryDescriptor);
}
