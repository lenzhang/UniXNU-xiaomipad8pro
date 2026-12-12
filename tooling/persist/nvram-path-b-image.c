// SPDX-License-Identifier: BSD-2-Clause-Patent
// Provision or capture a Path B extent using a regular offline LUN 0 image.
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include "PianoNvramDisk.h"

static _Noreturn void fail(const char *why)
{
    fprintf(stderr, "NVRAM image: %s\n", why);
    exit(1);
}

static uint32_t number(const char *text)
{
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno || end == text || *end || value > UINT32_MAX) fail("invalid LBA or partition number");
    return (uint32_t)value;
}

typedef struct {
    FILE *file;
    uint64_t blocks;
} Image;

static int read_blocks(void *context, pn64 lba, unsigned count, void *data)
{
    Image *image = context;
    return lba < image->blocks && count <= image->blocks - lba &&
           fseeko(image->file, (off_t)(lba * PN_BLOCK), SEEK_SET) == 0 &&
           fread(data, PN_BLOCK, count, image->file) == count;
}

static void output(const char *path, const void *bytes, size_t length)
{
    FILE *file = fopen(path, "wbx");
    if (!file) fail("output already exists or could not be created");
    if (fwrite(bytes, 1, length, file) != length || fclose(file)) fail("could not write output");
}

static void input(FILE *file, pn8 *bytes, size_t length)
{
    if (!file || fread(bytes, 1, length, file) != length || getc(file) != EOF || ferror(file))
        fail("invalid qualification input length");
    if (file != stdin) fclose(file);
}

// A capture is useful even if only one slot is readable. Activation also
// needs a known wear budget, a mergeable boot proxy and room to add/delete
// the 16-byte UTC timestamp, hyphen and 32 hexadecimal characters.
static void qualify(const char *binding, const char *region)
{
    pn8 bind[PN_BIND], slots[PN_REGION], proxy[PN_BANK], merged[PN_BANK], projected[PN_BANK];
    input(fopen(binding, "rb"), bind, sizeof(bind));
    input(fopen(region, "rb"), slots, sizeof(slots));
    input(stdin, proxy, sizeof(proxy));
    PnRecovery r = pn_recover(slots, bind);
    if (!pn_bind_valid(bind) || !pn_budget_allows(&r, 0) ||
        r.sequence > UINT64_MAX - 2 || r.budget > PN_ATTEMPTS_LIFE - 2 * PN_ATTEMPT_CHARGE)
        fail("cannot reserve two qualification transactions");
    pn64 excluded;
    pn32 room, used;
    pn8 receipt[8 + PN_QUAL_MAX];
    if (!pn_merge(proxy, slots + r.active * PN_SLOT + PN_BLOCK, r.sequence <= 2, merged, &excluded, &room) ||
        !pn_project(merged, projected, &excluded, &used))
        fail("invalid CHRP proxy or slot does not fit");
    if (pn_qualification(projected, r.sequence, receipt) != 8)
        fail("existing qualification marker must be reconciled first");
    if (used + sizeof(PN_QUAL_KEY "=") + 49 > room) fail("no space for qualification marker");
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "qualify")) {
        qualify(argv[2], argv[3]);
        return 0;
    }
    if (argc != 7 || (strcmp(argv[1], "prepare") && strcmp(argv[1], "install") && strcmp(argv[1], "capture"))) {
        fprintf(stderr, "usage: %s prepare|install|capture LUN0.img DATA_PARTITION_NUMBER DATA_LBA BINDING.bin REGION.bin\n", argv[0]);
        fprintf(stderr, "       %s qualify BINDING.bin REGION.bin < PROXY.bin\n", argv[0]);
        return 2;
    }
    int install = !strcmp(argv[1], "install");
    int capture = !strcmp(argv[1], "capture");
    struct stat st;
    if (lstat(argv[2], &st) || !S_ISREG(st.st_mode)) fail("a regular offline image is required");
    FILE *file = fopen(argv[2], install ? "r+b" : "rb");
    if (!file || fstat(fileno(file), &st) || !S_ISREG(st.st_mode) || st.st_size < 4096 * 6 ||
        st.st_size % PN_BLOCK || (uint64_t)st.st_size / PN_BLOCK > UINT32_MAX + UINT64_C(1))
        fail("a regular 4 KiB LBA disk image is required");
    Image image = {file, (uint64_t)st.st_size / PN_BLOCK};
    uint32_t index = number(argv[3]), data = number(argv[4]);
    if (index < 34 || index > 512 || data < 2) fail("invalid owner Data partition or store LBA");
    --index;

    uint8_t scratch[PN_BLOCK], bind[PN_BIND] = {0};
    if (!read_blocks(&image, 1, 1, scratch) || memcmp(scratch, "EFI PART", 8)) fail("no primary GPT");
    memcpy(bind, PN_MAP_MAGIC, 8);
    memcpy(bind + 8, scratch + 56, 16);
    unsigned stride = pn_get32(scratch + 84);
    if (stride < 128 || stride > PN_BLOCK || (stride & (stride - 1)) || index >= pn_get32(scratch + 80))
        fail("invalid GPT entry geometry");
    if (!read_blocks(&image, pn_get64(scratch + 72) + index / (PN_BLOCK / stride), 1, scratch))
        fail("cannot read owner partition entry");
    memcpy(bind + 24, scratch + index % (PN_BLOCK / stride) * stride + 16, 16);
    if (!read_blocks(&image, data, 1, scratch)) fail("cannot read Data header");
    memcpy(bind + 40, scratch + 24, 32);
    pn_put64(bind + 72, data);
    pn_put64(bind + 80, pn_get64(scratch + 16));
    pn_put32(bind + 88, pn_get32(scratch + 56));
    PnExtent extent;
    if (!pn_find_extent(read_blocks, &image, bind, NULL, image.blocks - 1, scratch, &extent))
        fail("GPT or Data binding does not qualify the reserved extent");
    uint8_t actual[PN_REGION], initial[PN_REGION], bank[PN_BANK];
    if (!read_blocks(&image, extent.nvram, PN_BLOCKS, actual)) fail("could not read old extent");
    if (capture) {
        if (pn_recover(actual, bind).active < 0) fail("no committed slot for this binding");
        output(argv[5], bind, sizeof(bind));
        output(argv[6], actual, sizeof(actual));
    } else {
        pn_empty_bank(bank);
        for (unsigned i = 0; i < PN_SLOTS; ++i) {
            pn_prepare(initial + i * PN_SLOT, bank, bind, i + 1, 0);
            pn_seal(initial + i * PN_SLOT);
        }
        if (install) {
            FILE *binding = fopen(argv[5], "rb"), *payload = fopen(argv[6], "rb");
            uint8_t got[PN_REGION], gotBind[PN_BIND];
            if (!binding || !payload || fread(gotBind, 1, sizeof(gotBind), binding) != sizeof(gotBind) ||
                getc(binding) != EOF || memcmp(gotBind, bind, sizeof(bind)) ||
                fread(got, 1, sizeof(got), payload) != sizeof(got) || getc(payload) != EOF ||
                memcmp(got, initial, sizeof(initial))) fail("provisioning files differ from this verified image's empty slots");
            fclose(binding);
            fclose(payload);
        }
        if (install && !memcmp(actual, initial, sizeof(actual))) {
            puts("Already provisioned");
        } else if (!pn_zero(actual, sizeof(actual))) {
            fail("the reserved extent is occupied");
        } else if (install) {
            if (fseeko(file, (off_t)(extent.nvram * PN_BLOCK), SEEK_SET) ||
                fwrite(initial, 1, sizeof(initial), file) != sizeof(initial) || fflush(file) || fsync(fileno(file)) ||
                !read_blocks(&image, extent.nvram, PN_BLOCKS, actual) || memcmp(initial, actual, sizeof(initial)))
                fail("could not write and verify the eight reserved blocks");
        } else {
            output(argv[5], bind, sizeof(bind));
            output(argv[6], initial, sizeof(initial));
        }
    }
    if (fclose(file)) fail("could not close disk image");
    printf("Owner NVRAM extent: LBA %llu, %u blocks\n", (unsigned long long)extent.nvram, PN_BLOCKS);
    return 0;
}
