// SPDX-License-Identifier: BSD-2-Clause-Patent
// RPMB listener (0x2000) command dispatcher. The secure world asks the normal world, through a shared buffer, to read and write the UFS
// RPMB partition for it. Pure C shared by the host tests and the kernel; storage is injected. From UniXNU-sheng's ShengRpmb.h (see
// UPSTREAM). Read only here: a WRITE is answered with an error and counted (stats.writes), and nothing reaches the device.
#ifndef PIANO_RPMB_H
#define PIANO_RPMB_H

#include <stddef.h>
#include <stdint.h>

#define PIANO_RPMB_LISTENER 0x2000u
#define PIANO_RPMB_BUF_LEN 20040u          /* TZ_MAX_BUF_LEN */
#define PIANO_RPMB_FRAME 512u
#define PIANO_RPMB_REQUESTS ((PIANO_RPMB_BUF_LEN - 20u) / PIANO_RPMB_FRAME * PIANO_RPMB_FRAME)   /* the request frames of the largest READ */

struct piano_rpmb_storage {
    void *ctx;
    /* The RPMB size and frames per command; asked for INIT and again for every READ. 0 or an error. */
    int (*info)(void *ctx, uint32_t *sectors512, uint32_t *rel_wr_count);
    /* One authenticated read: the request frame to the device, then `frames` response frames of 512 bytes into `to`. The request is
     * taken before `to` is written: the two may overlap. 0 or an error. There is no write operation, on purpose. */
    int (*read)(void *ctx, const uint8_t request[PIANO_RPMB_FRAME], uint8_t *to, uint32_t frames);
    /* Room of its own for the request frames of a READ that takes several commands: they lie where the response goes, and the secure
     * world chooses both places, so an overlap cannot be ruled out. PIANO_RPMB_REQUESTS bytes; a READ that needs more is refused. */
    uint8_t *requests;
    uint32_t requests_size;
};

struct piano_rpmb_stats {uint32_t inits, reads, writes, partitions, errors, last_cmd; int32_t last_status;};

/* One listener request at buf[0..len) (request and response in place). Returns 0 (a response was written) or -1 (unknown command,
 * buffer too small); the response status carries storage errors. One call at a time per storage (its requests). */
int piano_rpmb_dispatch(const struct piano_rpmb_storage *st, uint8_t *buf, uint32_t len, struct piano_rpmb_stats *stats);

#endif
