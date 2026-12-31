/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The devauth application as the tablet's own firmware partition keeps it: image/devauth.mdt (the ELF and program headers; or
 * devauth.b00) and one devauth.bNN for each segment, read in place through PianoPower's FatVolume.h and laid out as one ELF by its
 * QcomMdt.h; or image/devauth.mbn, already joined. It is a vendor file: never in this repository or a build, never written anywhere,
 * only handed to the secure world, which checks its signature. Pure C over a mounted volume, shared by the kernel and the host test. */
#ifndef DEVAUTH_IMAGE_H
#define DEVAUTH_IMAGE_H
#include <stdint.h>
#include "FatVolume.h"
#include "QcomMdt.h"

enum {
    DevauthImageOk = 0,
    DevauthImageMissing = -1,   /* no devauth on this volume, or a loadable segment's file is not there */
    DevauthImageRead = -2,      /* the volume could not be read */
    DevauthImageFormat = -3,    /* not an ELF this reader takes, or a file of the wrong size */
    DevauthImageTooBig = -4,    /* larger than the caller's limit */
};

struct piano_devauth_image {
    FatVolume *volume;
    QcomMdtSplit split;                      /* a split image; count 0: joined, piece[0] is the whole file */
    FatFile piece[QCOM_MDT_MAX_SEGMENTS];
    uint32_t bytes;                          /* of the joined image */
};

/* Finds the image and every piece it needs. scratch holds the headers while it runs (scratch_bytes: 4096 is plenty). */
int piano_devauth_image_open(struct piano_devauth_image *image, FatVolume *volume, uint8_t *scratch, uint32_t scratch_bytes,
                             uint32_t limit);
/* The whole joined image: image->bytes bytes. */
int piano_devauth_image_read(const struct piano_devauth_image *image, uint8_t *to);

#endif
