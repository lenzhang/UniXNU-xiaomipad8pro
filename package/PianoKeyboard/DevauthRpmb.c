// SPDX-License-Identifier: BSD-2-Clause-Patent
// RPMB listener command dispatcher, read only; see DevauthRpmb.h. Field order and framing follow the QTEE RPMB listener protocol.
#include <string.h>
#include "DevauthRpmb.h"

enum {CMD_INIT = 0x101, CMD_READ = 0x102, CMD_WRITE = 0x103, CMD_PARTITION = 0x104};
enum {RSP_HDR = 20, RW_REQ_HDR = 24, DEV_TYPE_UFS = 9, DEV_TYPE_NONE = 0x7fffffff};

static uint32_t get32(const uint8_t *p, uint32_t off) {uint32_t v; memcpy(&v, p + off, 4); return v;}
static void put32(uint8_t *p, uint32_t off, uint32_t v) {memcpy(p + off, &v, 4);}

static void init_response(const struct piano_rpmb_storage *st, uint8_t *buf, struct piano_rpmb_stats *stats)
{
    uint32_t version = get32(buf, 4), sectors = 0, rel = 0;
    int32_t status = 0;
    if (version == 0 || st->info(st->ctx, &sectors, &rel) != 0) {status = -1; sectors = rel = 0;}
    uint32_t out_version = version >= 2 ? 2 : 1;
    uint32_t size = version >= 2 ? 40 : 20;
    memset(buf, 0, size);
    put32(buf, 0, CMD_INIT);
    put32(buf, 4, out_version);
    put32(buf, 8, (uint32_t)status);
    put32(buf, 12, sectors);
    put32(buf, 16, rel);
    if (version >= 2) put32(buf, 20, status == 0 ? DEV_TYPE_UFS : DEV_TYPE_NONE);
    stats->last_status = status;
}

static void rw_response(uint8_t *buf, uint32_t cmd, uint32_t version, int32_t status, uint32_t res_len, struct piano_rpmb_stats *stats)
{
    put32(buf, 0, cmd);
    put32(buf, 4, (uint32_t)status);
    put32(buf, 8, status == 0 ? res_len : 0);
    put32(buf, 12, RSP_HDR);
    put32(buf, 16, version);
    stats->last_status = status;
}

/* Request frames of a multi-batch READ whose request area overlaps the response data. File scope: the kernel thread's stack is small. */
static uint8_t req_cache[(PIANO_RPMB_BUF_LEN - RSP_HDR) / PIANO_RPMB_FRAME * PIANO_RPMB_FRAME];

/* READ: the secure world supplies one request frame per batch, back to back at req_buff_offset (as the Linux listener consumes them);
 * each batch is one storage read of that frame's up to rel frames into the response data. */
static int32_t do_read(const struct piano_rpmb_storage *st, uint8_t *buf, uint32_t len, uint32_t num, uint32_t off)
{
    uint32_t sectors, rel;
    if (num == 0 || off < RW_REQ_HDR || st->info(st->ctx, &sectors, &rel) != 0 || rel == 0) return -1;
    if (num > len / PIANO_RPMB_FRAME) return -1;
    uint32_t batches = num / rel + (num % rel != 0);
    uint64_t req_end = (uint64_t)off + (uint64_t)batches * PIANO_RPMB_FRAME;
    uint64_t rsp_end = (uint64_t)RSP_HDR + (uint64_t)num * PIANO_RPMB_FRAME;
    if (req_end > len || rsp_end > len) return -1;

    /* The response overwrites the request in place. Within a batch the request is taken first, so only later batches' frames are at risk. */
    const uint8_t *req = buf + off;
    if (batches > 1 && off < rsp_end && RSP_HDR < req_end) {
        if ((size_t)batches * PIANO_RPMB_FRAME > sizeof req_cache) return -1;
        memcpy(req_cache, req, (size_t)batches * PIANO_RPMB_FRAME);
        req = req_cache;
    }

    uint32_t done = 0;
    for (uint32_t i = 0; i < batches; ++i) {
        uint32_t n = num - done < rel ? num - done : rel;
        if (st->read(st->ctx, req + (size_t)i * PIANO_RPMB_FRAME, buf + RSP_HDR + (size_t)done * PIANO_RPMB_FRAME, n) != 0) return -1;
        done += n;
    }
    return 0;
}

int piano_rpmb_dispatch(const struct piano_rpmb_storage *st, uint8_t *buf, uint32_t len, struct piano_rpmb_stats *stats)
{
    if (!st || !st->info || !st->read || !buf || !stats || len < PIANO_RPMB_BUF_LEN) return -1;
    uint32_t cmd = get32(buf, 0);
    switch (cmd) {
    case CMD_INIT:
        ++stats->inits;
        stats->last_cmd = cmd;
        init_response(st, buf, stats);
        if (stats->last_status != 0) ++stats->errors;
        return 0;
    case CMD_READ:
    case CMD_WRITE: {
        uint32_t num = get32(buf, 4), off = get32(buf, 12), version = get32(buf, 16);
        stats->last_cmd = cmd;
        int32_t status;
        if (cmd == CMD_READ) {++stats->reads; status = do_read(st, buf, len, num, off);}
        else {++stats->writes; status = -1;}   /* refused: this side never writes RPMB */
        rw_response(buf, cmd, version, status, num * PIANO_RPMB_FRAME, stats);
        if (status != 0) ++stats->errors;
        return 0;
    }
    case CMD_PARTITION:
        ++stats->partitions;
        stats->last_cmd = cmd;
        put32(buf, 0, CMD_PARTITION);
        put32(buf, 4, (uint32_t)-1);
        put32(buf, 8, 0);
        put32(buf, 12, 16);
        stats->last_status = -1;
        return 0;
    default:
        stats->last_cmd = cmd;
        stats->last_status = -1;
        ++stats->errors;
        return -1;
    }
}
