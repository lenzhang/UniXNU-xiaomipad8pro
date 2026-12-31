/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See DevauthImage.h. The volume is untrusted: FatVolume.c and QcomMdt.c check every offset and chain they follow; the sizes of the
 * pieces are checked here against the program headers. */
#include <string.h>
#include "DevauthImage.h"

enum {PtLoad = 1};

static uint32_t rd32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static int fault(int fat) {return fat == FatNotFound || fat == FatNotDirectory || fat == FatIsDirectory ? DevauthImageMissing : DevauthImageRead;}

static int find(FatVolume *v, const char *path, FatFile *file)
{
    const int rc = fat_open(v, path, file);
    if (rc) return fault(rc);
    return file->directory ? DevauthImageMissing : DevauthImageOk;
}

/* p_type of program header i; qcom_mdt_split has checked that the table lies inside the headers. */
static uint32_t segment_type(const uint8_t *headers, unsigned i)
{
    const int elf64 = headers[4] == 2;
    const uint8_t *off = headers + (elf64 ? 32 : 28);   /* e_phoff: its low half is enough inside scratch */
    return rd32(headers + rd32(off) + (elf64 ? 56u : 32u) * i);
}

int piano_devauth_image_open(struct piano_devauth_image *image, FatVolume *volume, uint8_t *scratch, uint32_t scratch_bytes,
                             uint32_t limit)
{
    char path[] = "image/devauth.b00";
    FatFile headers;
    int rc;
    if (!image || !volume || !scratch || scratch_bytes < 64) return DevauthImageFormat;
    memset(image, 0, sizeof *image);
    image->volume = volume;
    rc = find(volume, "image/devauth.mdt", &headers);
    if (rc == DevauthImageMissing) rc = find(volume, path, &headers);
    if (rc == DevauthImageMissing) {
        rc = find(volume, "image/devauth.mbn", &image->piece[0]);
        if (rc) return rc;
        if (image->piece[0].size < 64) return DevauthImageFormat;
        if (image->piece[0].size > limit) return DevauthImageTooBig;
        image->bytes = image->piece[0].size;
        return DevauthImageOk;
    }
    if (rc) return rc;
    const uint32_t have = headers.size < scratch_bytes ? headers.size : scratch_bytes;
    memset(scratch, 0, scratch_bytes);
    if (fat_read(volume, &headers, 0, scratch, have)) return DevauthImageRead;
    if (qcom_mdt_split(&image->split, scratch, have)) return DevauthImageFormat;
    if (image->split.size > limit) return DevauthImageTooBig;
    /* Program header 0 is the headers themselves: the start of the .mdt, or all of the .b00. */
    if (headers.size < image->split.piece[0].size) return DevauthImageFormat;
    image->piece[0] = headers;
    for (unsigned i = 1; i < image->split.count; ++i) {
        const uint64_t size = image->split.piece[i].size;
        if (!size) continue;
        path[sizeof path - 3] = (char)('0' + i / 10);
        path[sizeof path - 2] = (char)('0' + i % 10);
        rc = find(volume, path, &image->piece[i]);
        /* As the installer's stage-firmware joins it: a segment that is not loaded may have no file and reads as zeros. */
        if (rc == DevauthImageMissing && segment_type(scratch, i) != PtLoad) {image->split.piece[i].size = 0; continue;}
        if (rc) return rc;
        if (image->piece[i].size != size) return DevauthImageFormat;
    }
    image->bytes = (uint32_t)image->split.size;
    return DevauthImageOk;
}

static int piece_read(void *context, unsigned piece, uint64_t offset, void *to, size_t length)
{
    const struct piano_devauth_image *image = context;
    return fat_read(image->volume, &image->piece[piece], offset, to, length);
}

int piano_devauth_image_read(const struct piano_devauth_image *image, uint8_t *to)
{
    if (!image || !image->volume || !image->bytes || !to) return DevauthImageFormat;
    if (!image->split.count) return fat_read(image->volume, &image->piece[0], 0, to, image->bytes) ? DevauthImageRead : DevauthImageOk;
    return qcom_mdt_split_read(&image->split, piece_read, (void *)(uintptr_t)image, 0, to, image->bytes) ? DevauthImageRead : DevauthImageOk;
}
