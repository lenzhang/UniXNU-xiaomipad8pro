// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host stand-ins for the EDK2 types used by SEC and DarwinBoot.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t   UINTN;
typedef char     CHAR8;
typedef bool     BOOLEAN;
typedef void     VOID;
#define TRUE  true
#define FALSE false


typedef int32_t INT32;
#define STATIC static
#define CONST const
#define OUT
#define MAX_UINTN SIZE_MAX
#define MAX_UINT64 UINT64_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define CopyMem memmove
#define CompareMem memcmp
#define ZeroMem(p,n) memset(p,0,n)
#define DEBUG(x) ((void)0)
#define MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT 128
#define MAX_MEMORY_REGION_NAME_LENGTH 32
enum {AddMem, AddDev, NoHob, MEM_RES, SYS_MEM, UNCACHEABLE, SYS_MEM_CAP, UNCACHED_UNBUFFERED_XN, WRITE_BACK_XN};
enum {Reserv = 0, BsData = 4, RtCode = 5, RtData = 6, EfiConventionalMemory = 7, MmIO = 11};
typedef struct {
    CHAR8 Name[MAX_MEMORY_REGION_NAME_LENGTH];
    UINT64 Address, Length;
    UINT32 HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttributes;
} EFI_MEMORY_REGION_DESCRIPTOR;
#include "MemoryMapLib.c"
#include "MemoryPlan.h"
#include "PianoMemoryAdt.inc"

static void store64(void *p, UINT64 v) { memcpy(p, &v, sizeof(v)); }
static void store32(void *p, UINT32 v) { memcpy(p, &v, sizeof(v)); }
#define WriteUnaligned64 store64
#define WriteUnaligned32 store32
#include "DarwinWrites.inc"

static uint8_t *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc((size_t)n + 1U);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1U, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

static UINTN slot(UINT8 *t, UINTN size, const char *child, const char *key, UINTN bytes)
{
    UINTN off;
    assert(piano_child(t, size, child, strlen(child) + 1, &off) && off != MAX_UINTN);
    UINTN count = darwin_le32(t + off);
    off += 8;
    for (UINTN i = 0; i < count; ++i) {
        UINTN length, pad;
        assert(darwin_adt_prop(t, size, off, &length, &pad));
        if (!strcmp((const char *)(t + off), key)) {
            assert(length == bytes);
            return off + 36;
        }
        off += 36 + pad;
    }
    abort();
}

int main(int argc, char **argv)
{
    assert(argc == 4);
    size_t n, size;
    uint8_t *fdt = read_file(argv[1], &n), *tree = read_file(argv[2], &size);
    assert(fdt && tree);
    // Exercise an entry blob inside a grant. SEC must protect every page
    // even when the blob starts in the middle of the page.
    const UINT64 pa = 0xa8123ff8;
    if (!BuildDynamicMemoryMap(fdt, n, pa)) {
        free(fdt);
        free(tree);
        puts("[]");
        return 0;
    }
    EFI_MEMORY_REGION_DESCRIPTOR *regions;
    UINT8 count;
    GetMemoryMap(&regions, &count);
    MEMORY_PLAN_EFI_RANGE efi[MEMORY_PLAN_MAX_EFI];
    printf("[");
    for (UINTN i = 0; i < count; ++i) {
        EFI_MEMORY_REGION_DESCRIPTOR *d = &regions[i];
        efi[i] = (MEMORY_PLAN_EFI_RANGE){d->Address, d->Length, 0, d->MemoryType, 0};
        printf("%s[\"%s\",%llu,%llu,%u]", i ? "," : "", d->Name,
               (unsigned long long)d->Address, (unsigned long long)d->Length, d->MemoryType);
        if (!strcmp(d->Name, "PIL_Reserved"))
            assert(d->ResourceType == MEM_RES && d->ArmAttributes == UNCACHED_UNBUFFERED_XN);
    }
    puts("]");
    MEMORY_PLAN plan;
    MemoryPlanBuild(&plan, fdt, n, pa, efi, count, 120 << 20, 0);
    assert(plan.level == MEMORY_PLAN_LEVEL_L0);
    UINTN cap = size + DARWIN_ADT_EXTRA_BYTES;
    tree = realloc(tree, cap);
    assert(tree && PianoMemoryAdt(tree, &size, cap));
    const size_t prepared = size;
    PianoGunyahAdt(tree, &size, cap, fdt, n);
    if (getenv("PIANO_MENU")) PianoMenuAdt(tree, &size, cap, getenv("PIANO_MENU"));
    assert(size == prepared);
    free(fdt);
    MEMORY_ADT_OFFSETS offsets = {0};
#define SLOT(field,key,n) offsets.field = slot(tree, size, "chosen", key, n)
    SLOT(Window, "darwinboot-memory-size", 8);
    SLOT(DramBase, "dram-base", 8);
    SLOT(DramSize, "dram-size", 8);
    SLOT(Banks, "darwinboot-dram-banks", 16 * MEMORY_PLAN_MAX_BANKS);
    SLOT(Excluded, "darwinboot-memory-excluded", 16 * MEMORY_PLAN_MAX_EXCLUDED);
    SLOT(Outside, "darwinboot-memory-outside", 16 * MEMORY_PLAN_MAX_OUTSIDE);
    SLOT(Kept, "darwinboot-memory-outside-kept", 16 * MEMORY_PLAN_MAX_KEPT);
    SLOT(Summary, "piano-memory-plan", MEMORY_PLAN_SUMMARY_BYTES);
    SLOT(Dma, "piano-inherited-dma", 4);
    offsets.Pram = slot(tree, size, "pram", "reg", 16);
    MemoryPlanAdtWrite(tree, &offsets, &plan);
    const MEMORY_PLAN_RANGE dma = {0xd5104001, 4096};
    assert(MemoryPlanFinalize(&plan, efi, count, &dma, 1));
    MemoryPlanAdtFinalize(tree, &offsets, &plan, 1);
    FILE *out = fopen(argv[3], "wb");
    assert(out && fwrite(tree, 1, size, out) == size && !fclose(out));
    free(tree);
    return 0;
}
