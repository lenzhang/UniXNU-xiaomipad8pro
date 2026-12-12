// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal UEFI services for running the production restore against an image.
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t UINTN;
typedef char CHAR8;
typedef int EFI_STATUS;
typedef int BOOLEAN;
typedef void *EFI_HANDLE;
#define CONST const
#define STATIC static
#define VOID void
#define EFI_ERROR(s) ((s) != 0)
#define OFFSET_OF(t, f) offsetof(t, f)
#define EFI_SIZE_TO_PAGES(n) (((n) + 4095) / 4096)
#define CopyMem(d,s,n) memmove(d,s,n)
#define ZeroMem(d,n) memset(d,0,n)
#define CompareMem(a,b,n) memcmp(a,b,n)

typedef struct {
    UINT8 type, subtype;
    uint16_t size;
} EFI_DEVICE_PATH_PROTOCOL;
typedef struct __attribute__((packed)) {
    EFI_DEVICE_PATH_PROTOCOL Header;
    UINT32 PartitionNumber;
    UINT64 PartitionStart, PartitionSize;
    UINT8 Signature[16], MBRType, SignatureType;
} HARDDRIVE_DEVICE_PATH;
enum { MEDIA_DEVICE_PATH = 4, MEDIA_HARDDRIVE_DP = 1, MBR_TYPE_EFI_PARTITION_TABLE_HEADER = 2,
       SIGNATURE_TYPE_GUID = 2 };
static unsigned DevicePathType(EFI_DEVICE_PATH_PROTOCOL *p) { return p->type; }
static unsigned DevicePathSubType(EFI_DEVICE_PATH_PROTOCOL *p) { return p->subtype; }
static unsigned DevicePathNodeLength(EFI_DEVICE_PATH_PROTOCOL *p) { return p->size; }
static int IsDevicePathEnd(EFI_DEVICE_PATH_PROTOCOL *p) { return p->type == 0x7f; }
static EFI_DEVICE_PATH_PROTOCOL *NextDevicePathNode(EFI_DEVICE_PATH_PROTOCOL *p)
{
    return (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)p + p->size);
}
static int IsDevicePathValid(EFI_DEVICE_PATH_PROTOCOL *p, UINTN ignored)
{
    (void)ignored;
    return p->size >= 4;
}
static void SetDevicePathEndNode(void *p)
{
    EFI_DEVICE_PATH_PROTOCOL end = {0x7f, 0xff, 4};
    memcpy(p, &end, sizeof(end));
}
static struct __attribute__((packed)) {
    EFI_DEVICE_PATH_PROTOCOL parent;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
} efi_path;

static int volume, parent, gEfiBlockIoProtocolGuid;
static int resolves_parent = 1;
static unsigned calls, reads;
static EFI_DEVICE_PATH_PROTOCOL *DevicePathFromHandle(EFI_HANDLE handle)
{
    assert(handle == &volume);
    ++calls;
    return (EFI_DEVICE_PATH_PROTOCOL *)(void *)&efi_path;
}
static EFI_DEVICE_PATH_PROTOCOL *DuplicateDevicePath(EFI_DEVICE_PATH_PROTOCOL *p)
{
    void *copy = malloc(sizeof(efi_path));
    assert(copy);
    return memcpy(copy, p, sizeof(efi_path));
}
static EFI_STATUS locate(void *guid, EFI_DEVICE_PATH_PROTOCOL **remaining, EFI_HANDLE *handle)
{
    assert(guid == &gEfiBlockIoProtocolGuid);
    if (!resolves_parent) return 1;
    assert(!memcmp(*remaining, &efi_path.parent, sizeof(efi_path.parent)));
    *remaining = NextDevicePathNode(*remaining);
    assert(IsDevicePathEnd(*remaining));
    *handle = &parent;
    return 0;
}

typedef struct {
    unsigned IoAlign, BlockSize, MediaId;
    UINT64 LastBlock;
    int MediaPresent, LogicalPartition, RemovableMedia, ReadOnly;
} MockMedia;
typedef struct EFI_BLOCK_IO_PROTOCOL {
    MockMedia *Media;
    EFI_STATUS (*ReadBlocks)(struct EFI_BLOCK_IO_PROTOCOL *, unsigned, UINT64, UINTN, void *);
} EFI_BLOCK_IO_PROTOCOL;

static FILE *file;
static EFI_STATUS read_blocks(EFI_BLOCK_IO_PROTOCOL *io, unsigned id, UINT64 lba, UINTN bytes, void *out)
{
    assert(id == io->Media->MediaId && bytes && bytes % 4096 == 0);
    assert((uintptr_t)out % io->Media->IoAlign == 0);
    ++reads;
    return fseeko(file, (off_t)(lba * 4096), SEEK_SET) || fread(out, 1, bytes, file) != bytes;
}
static MockMedia media = { 65536, 4096, 5, 0, 1, 0, 0, 0 };
static EFI_BLOCK_IO_PROTOCOL block = { &media, read_blocks };
static EFI_STATUS protocol(EFI_HANDLE handle, void *guid, void **out)
{
    assert(handle == &parent && guid == &gEfiBlockIoProtocolGuid);
    *out = &block;
    return 0;
}
static const struct {
    EFI_STATUS (*LocateDevicePath)(void *, EFI_DEVICE_PATH_PROTOCOL **, EFI_HANDLE *);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE, void *, void **);
} services = {locate, protocol}, *gBS = &services;
static void *AllocateAlignedPages(UINTN pages, UINTN align)
{
    void *memory = NULL;
    assert(!posix_memalign(&memory, align, pages * 4096));
    return memory;
}
static void FreeAlignedPages(void *p, UINTN pages) { (void)pages; free(p); }
static void FreePool(void *p) { free(p); }

#include "PianoNvramEfi.h"

static unsigned checked;
#define CHECK(x) do { assert(x); ++checked; } while (0)

static pn8 chosen[PN_BANK + PN_HANDOFF + 1024];
static unsigned chosenAt;
static pn8 *property(const char *name, const void *bytes, unsigned length)
{
    pn8 *p = chosen + chosenAt;
    assert(strlen(name) < 32);
    memcpy(p, name, strlen(name));
    pn_put32(p + 32, length);
    memcpy(p + 36, bytes, length);
    pn_put32(chosen, pn_get32(chosen) + 1);
    chosenAt += 36 + ((length + 3) & ~3u);
    return p + 36;
}
static void add(pn8 *bank, unsigned *at, const char *name, const char *val)
{
    assert(pn_append(bank + 48, PN_BANK - 48, at, name, (unsigned)strlen(name),
                     (const pn8 *)val, (unsigned)strlen(val)));
    pn_put32(bank + 16, pn_adler(bank));
}
static int has(const pn8 *bank, const char *name, const char *value)
{
    PnChrp c;
    assert(pn_chrp(bank, &c));
    unsigned at = 0;
    PnRecord r;
    while (pn_record(bank + c.common, c.commonBytes, &at, &r) > 0)
        if (pn_str(r.name, r.nameBytes, name) && pn_str(r.value, r.valueBytes, value)) return 1;
    return 0;
}
static void load_proxy(char *args)
{
    PianoNvramRestore(&volume, chosen, chosenAt, args, strlen(args) + 1);
}
static void put_file(pn64 at, const void *src, size_t bytes)
{
    assert(!fseeko(file, (off_t)(at * PN_BLOCK), SEEK_SET));
    assert(fwrite(src, 1, bytes, file) == bytes && !fflush(file));
}

int main(int argc, char **argv)
{
    assert(argc == 4);
    file = fopen(argv[1], "r+b");
    assert(file && !fseeko(file, 0, SEEK_END));
    media.LastBlock = (UINT64)ftello(file) / 4096 - 1;
    FILE *input = fopen(argv[2], "rb");
    pn8 handoff[PN_HANDOFF] = {0};
    assert(input && fread(handoff, 1, PN_BIND, input) == PN_BIND && !fclose(input));
    pn8 table[4096];
    assert(!fseeko(file, 3 * PN_BLOCK, SEEK_SET) && fread(table, 1, sizeof(table), file) == sizeof(table));
    memcpy(efi_path.hd.Signature, table + (34 - 32) * 128 + 16, 16); // synthetic ESP entry 35
    efi_path.parent = (EFI_DEVICE_PATH_PROTOCOL){3, 25, 4};
    efi_path.hd.Header = (EFI_DEVICE_PATH_PROTOCOL){MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, sizeof(efi_path.hd)};
    efi_path.hd.PartitionStart = 4000;
    efi_path.hd.PartitionSize = 12001;
    efi_path.hd.MBRType = MBR_TYPE_EFI_PARTITION_TABLE_HEADER;
    efi_path.hd.SignatureType = SIGNATURE_TYPE_GUID;
    SetDevicePathEndNode(&efi_path.end);

    pn8 base[PN_BANK], saved[PN_BANK], slot[PN_SLOT], value[4];
    pn_empty_bank(base);
    unsigned at = 0;
    add(base, &at, "boot-args", "configured");
    add(base, &at, "csr-active-config", "configured-csr");
    add(base, &at, "boot-nonce", "configured-nonce");
    chosenAt = 8;
    pn8 *map = property(PN_MAP_PROPERTY, handoff, sizeof(handoff));
    pn8 *proxy = property("nvram-proxy-data", base, sizeof(base));
    pn_put32(value, PN_BANK);
    property("nvram-bank-size", value, 4);
    pn_put32(value, 1);
    property("nvram-bank-count", value, 4);
    const char override[] = "data-persist=1";
    property("piano-boot-args-ram", override, sizeof(override));

    load_proxy("native-ufs-root=1 native-ufs-pool-only=1 data-persist=0");
    load_proxy("native-ufs-root=1 native-ufs-pool-only=1 data-persist=1");
    load_proxy("native-ufs-root=1 native-ufs-pool-only=1 data-persist=2 piano-boot-args=ram");
    char clipped[1100];
    memset(clipped, ' ', 1023);
    strcpy(clipped + 1023, "native-ufs-root=1 native-ufs-pool-only=1 data-persist=2");
    load_proxy(clipped);
    load_proxy("native-ufs-root=1 native-ufs-pool-only=1 data-persist=1 data-persist=2");
    CHECK(!calls && !reads && !memcmp(proxy, base, PN_BANK) && !pn_get64(map + 96));
    char daily[] = "native-ufs-root=1 native-ufs-pool-only=1 data-persist=2";
    resolves_parent = 0;
    load_proxy(daily);
    CHECK(calls == 1 && !reads && !pn_get64(map + 96));
    resolves_parent = 1;
    load_proxy(daily);
    CHECK(calls == 2 && reads && pn_get64(map + 96) == 2);

    memcpy(map, handoff, PN_HANDOFF);
    map[PN_NEED_FLATTENED] = 1;
    load_proxy(daily);
    CHECK(!pn_get64(map + 96)); // alternate seed may not borrow a kept store
    pn64 dataLba = pn_get64(handoff + 72);
    assert(!fseeko(file, (off_t)(dataLba * PN_BLOCK), SEEK_SET) &&
           fread(table, 1, sizeof(table), file) == sizeof(table));
    pn_put32(table + 72, pn_get32(table + 72) | 1);
    pn_put32(table + 124, pn_ieee(table + 64, 60, pn_ieee(table, 60, 0)));
    put_file(dataLba, table, sizeof(table));
    map[PN_NEED_FLATTENED] = 1;
    load_proxy(daily);
    CHECK(pn_get64(map + 96) == 2);

    // Simulate a hostile writer with a valid outer envelope. DarwinBoot
    // independently filters disk bytes before they can reach the proxy.
    pn_empty_bank(saved);
    at = 0;
    add(saved, &at, "battery-health", "earlier-boots-history");
    add(saved, &at, "UANVRAM", "accessibility");
    add(saved, &at, "prev-lang:kbd", "en-US:0");
    add(saved, &at, "SystemAudioVolume", "quiet");
    add(saved, &at, "backlight-level", "dim");
    add(saved, &at, "time-zone", "UTC");
    add(saved, &at, "LocationServicesEnabled", "1");
    add(saved, &at, "piano-next-boot-target", "linux");
    add(saved, &at, "preferred-networks", "protected");
    add(saved, &at, "efi-boot-device", "unexpected");
    add(saved, &at, PN_QUAL_KEY, "20261210T160000Z-0123456789abcdef");
    add(saved, &at, "boot-args", "tampered");
    add(saved, &at, "csr-active-config", "tampered-csr");
    add(saved, &at, "boot-nonce", "tampered-nonce");
    pn_prepare(slot, saved, map, 3, PN_ATTEMPT_CHARGE);
    pn_seal(slot);
    pn64 nvram = strtoull(argv[3], NULL, 10);
    put_file(nvram, slot, sizeof(slot));
    memcpy(proxy, base, PN_BANK);
    load_proxy(daily);
    CHECK(pn_get64(map + 96) == 3);
    CHECK(has(proxy, "battery-health", "earlier-boots-history") && has(proxy, "UANVRAM", "accessibility"));
    CHECK(has(proxy, "prev-lang:kbd", "en-US:0") && has(proxy, "time-zone", "UTC"));
    CHECK(has(proxy, "SystemAudioVolume", "quiet") && has(proxy, "backlight-level", "dim"));
    CHECK(has(proxy, "LocationServicesEnabled", "1") && has(proxy, "piano-next-boot-target", "linux"));
    CHECK(!has(proxy, "preferred-networks", "protected") && !has(proxy, "efi-boot-device", "unexpected"));
    CHECK(has(proxy, PN_QUAL_KEY, "20261210T160000Z-0123456789abcdef"));
    CHECK(has(proxy, "boot-args", "configured") && has(proxy, "csr-active-config", "configured-csr") &&
          has(proxy, "boot-nonce", "configured-nonce"));
    slot[PN_BLOCK + 47] ^= 1;
    put_file(nvram, slot, sizeof(slot));
    memcpy(proxy, base, PN_BANK);
    load_proxy(daily);
    CHECK(pn_get64(map + 96) == 2 && !memcmp(proxy, base, PN_BANK));
    put_file(nvram + 5, "bad", 3);
    load_proxy(daily);
    CHECK(!pn_get64(map + 96) && !memcmp(proxy, base, PN_BANK));

    memcpy(map, handoff, PN_HANDOFF);
    map[8] ^= 1;
    load_proxy(daily);
    CHECK(!pn_get64(map + 96) && !memcmp(proxy, base, PN_BANK));
    CHECK(!fclose(file));
    printf("DarwinBoot EFI restore shim: %u checks passed\n", checked);
    return 0;
}
