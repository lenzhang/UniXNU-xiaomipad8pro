/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * piano-goodix-rpmb-macos.c
 * macOS IOKit transport implementing piano-goodix-rpmb.h over
 * PianoFingerprintUserClient (kPianoFpSelRpmb*).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "piano-goodix-rpmb.h"
#include "PianoFingerprintABI.h"

enum { FRAME_BYTES = 512, CALLBACK_BYTES = 20040, MAX_FRAMES = 39 };
enum { GET_COUNTER = 2, AUTH_WRITE = 3, AUTH_READ = 4 };
enum { FRAME_COUNTER = 500, FRAME_ADDRESS = 504, FRAME_COUNT = 506, FRAME_TYPE = 510 };

struct goodix_rpmb {
    io_connect_t conn;
    int failed;
    int hosted_by_keyboard;
    uint32_t sectors;
    uint32_t max_frames;
};

struct rpmb_tx {
    uint32_t command, version, frames, input_bytes, input_offset;
    uint16_t type;
};

static uint16_t frame_word(const uint8_t *frame, size_t off)
{
    return (uint16_t)(((uint16_t)frame[off] << 8) | frame[off + 1]);
}

int goodix_rpmb_open(struct goodix_rpmb **output)
{
    *output = NULL;
    if (geteuid() != 0)
        return -EACCES;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(PIANO_FP_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL)
        return -ENODEV;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS)
        return -EACCES;

    uint64_t info[3] = {0, 0, 0};
    uint32_t info_cnt = 3;
    kr = IOConnectCallScalarMethod(conn, kPianoFpSelRpmbInfo, NULL, 0, info, &info_cnt);
    if (kr != KERN_SUCCESS || info_cnt < 2 || !info[0] || !info[1]) {
        IOServiceClose(conn);
        return -EIO;
    }

    struct goodix_rpmb *rpmb = calloc(1, sizeof(*rpmb));
    if (!rpmb) {
        IOServiceClose(conn);
        return -ENOMEM;
    }
    rpmb->conn = conn;
    rpmb->hosted_by_keyboard = (info_cnt >= 3 && info[2] != 0) ? 1 : 0;
    rpmb->sectors = (uint32_t)info[0];
    rpmb->max_frames = (uint32_t)(info[1] > MAX_FRAMES ? MAX_FRAMES : info[1]);
    *output = rpmb;
    return 0;
}

int goodix_rpmb_hosted_by_keyboard(const struct goodix_rpmb *rpmb)
{
    return rpmb ? rpmb->hosted_by_keyboard : 0;
}

void goodix_rpmb_set_write_allow(struct goodix_rpmb *rpmb, int allow)
{
    if (!rpmb || rpmb->conn == IO_OBJECT_NULL)
        return;
    uint64_t val = allow ? 1u : 0u;
    (void)IOConnectCallScalarMethod(rpmb->conn, kPianoFpSelRpmbSetWriteAllow, &val, 1, NULL, NULL);
}

static int validate_tx(const struct goodix_rpmb *rpmb, const void *buffer,
                       size_t size, struct rpmb_tx *tx)
{
    uint32_t hdr[6];
    if (size < sizeof(hdr))
        return -EMSGSIZE;
    memcpy(hdr, buffer, sizeof(hdr));
    if ((hdr[0] != 0x102 && hdr[0] != 0x103) || (hdr[4] != 0 && hdr[4] != 0x100))
        return -EOPNOTSUPP;
    uint32_t frames = hdr[1], bytes = hdr[2], offset = hdr[3];
    if (!frames || frames > MAX_FRAMES || frames > rpmb->max_frames ||
        offset < sizeof(hdr) || offset > size || bytes > size - offset ||
        bytes > CALLBACK_BYTES || (bytes % FRAME_BYTES))
        return -EMSGSIZE;
    const uint8_t *in = (const uint8_t *)buffer + offset;
    if (bytes < FRAME_BYTES)
        return -EMSGSIZE;
    uint16_t type = frame_word(in, FRAME_TYPE);
    if (hdr[0] == 0x102) {
        if (bytes != FRAME_BYTES || (type != GET_COUNTER && type != AUTH_READ) ||
            (type == GET_COUNTER && frames != 1))
            return -EPERM;
    } else if (type != AUTH_WRITE || frames != hdr[5] || bytes != frames * FRAME_BYTES) {
        return -EPERM;
    }
    uint32_t out_bytes = (type == AUTH_WRITE ? 1u : frames) * FRAME_BYTES;
    if (size < 20 || out_bytes > size - 20)
        return -EMSGSIZE;
    for (size_t i = 0; i < bytes / FRAME_BYTES; ++i) {
        const uint8_t *f = in + i * FRAME_BYTES;
        uint32_t addr = frame_word(f, FRAME_ADDRESS);
        uint32_t cnt = frame_word(f, FRAME_COUNT);
        if (frame_word(f, FRAME_TYPE) != type)
            return -EPERM;
        if (type == AUTH_WRITE &&
            (cnt != frames || addr != frame_word(in, FRAME_ADDRESS) ||
             memcmp(f + FRAME_COUNTER, in + FRAME_COUNTER, 4)))
            return -EINVAL;
        if (type != GET_COUNTER &&
            (addr >= rpmb->sectors * 2u || frames > rpmb->sectors * 2u - addr ||
             (cnt && cnt != frames)))
            return -EINVAL;
    }
    *tx = (struct rpmb_tx){hdr[0], hdr[4], frames, bytes, offset, type};
    return 0;
}

int goodix_rpmb_dispatch(struct goodix_rpmb *rpmb, void *buffer, size_t size)
{
    uint32_t hdr[6] = {0}, rsp[5] = {0};
    struct rpmb_tx tx;
    int result = -EOPNOTSUPP;
    size_t out_bytes = 0;

    if (size < sizeof(rsp))
        return -EMSGSIZE;
    memcpy(hdr, buffer, size < sizeof(hdr) ? size : sizeof(hdr));
    rsp[0] = hdr[0];

    if (hdr[0] == 0x101) {
        rsp[1] = hdr[1];
        rsp[2] = rpmb->failed ? (uint32_t)-EIO : 0;
        rsp[3] = rpmb->sectors;
        rsp[4] = rpmb->max_frames;
        memcpy(buffer, rsp, sizeof(rsp));
        return 0;
    }
    if (hdr[0] == 0x104) {
        rsp[1] = (uint32_t)-EPERM;
        rsp[3] = 16;
        memcpy(buffer, rsp, 16);
        return 0;
    }

    result = rpmb->failed ? -EIO : validate_tx(rpmb, buffer, size, &tx);
    if (result)
        goto done;

    out_bytes = (tx.type == AUTH_WRITE ? 1u : tx.frames) * FRAME_BYTES;
    uint8_t *in_copy = malloc(tx.input_bytes);
    uint8_t *out_buf = calloc(1, out_bytes);
    if (!in_copy || !out_buf) {
        free(in_copy); free(out_buf);
        result = -ENOMEM;
        goto done;
    }
    memcpy(in_copy, (uint8_t *)buffer + tx.input_offset, tx.input_bytes);

    uint64_t frames_scalar = tx.frames;
    size_t out_sz = out_bytes;
    const uint32_t sel = (tx.type == AUTH_WRITE) ? kPianoFpSelRpmbWrite : kPianoFpSelRpmbRead;
    kern_return_t kr = IOConnectCallMethod(rpmb->conn, sel,
                                           &frames_scalar, 1,
                                           in_copy, tx.input_bytes,
                                           NULL, NULL,
                                           out_buf, &out_sz);
    if (kr == kIOReturnUnsupported) {
        result = -EOPNOTSUPP;
    } else if (kr != KERN_SUCCESS || out_sz != out_bytes) {
        result = -EIO;
        rpmb->failed = 1;
    } else {
        for (size_t i = 0; i < out_bytes / FRAME_BYTES; ++i) {
            if (frame_word(out_buf + i * FRAME_BYTES, FRAME_TYPE) != (uint16_t)(tx.type << 8)) {
                result = -EBADMSG;
                rpmb->failed = 1;
                break;
            }
        }
        if (!result)
            memcpy((uint8_t *)buffer + 20, out_buf, out_bytes);
    }
    explicit_bzero(in_copy, tx.input_bytes);
    explicit_bzero(out_buf, out_bytes);
    free(in_copy);
    free(out_buf);

done:
    rsp[1] = (uint32_t)result;
    rsp[2] = result ? 0u : (uint32_t)out_bytes;
    rsp[3] = sizeof(rsp);
    rsp[4] = hdr[4];
    memcpy(buffer, rsp, sizeof(rsp));
    return 0;
}

void goodix_rpmb_close(struct goodix_rpmb *rpmb)
{
    if (!rpmb)
        return;
    if (rpmb->conn != IO_OBJECT_NULL) {
        goodix_rpmb_set_write_allow(rpmb, 0);
        IOServiceClose(rpmb->conn);
    }
    explicit_bzero(rpmb, sizeof(*rpmb));
    free(rpmb);
}
