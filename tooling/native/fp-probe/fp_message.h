/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * The one command fp-probe sends to the stock trusted app fpapp: "read the chip id". Offsets as tz_app_cmd_handler reads them
 * (fpapp of OS3.0.303.0, address of the instruction in brackets; FPAPP_SHA256 is that build as stage-firmware's squash_mdt joins it):
 *   request length above 0x37, else "Invalid data cmdlen"                                  [4a14]
 *   +0x00 u8  how many id bytes the SPI read returns                                       [4a84, 4044]
 *   +0x08 u64 command: 1 Goodix, 2 FPC, 3 Jvper, 4 Qualcomm; anything else only logs      [4a78]
 *   +0x10 u32 only logged, as "cmdlen"; mfp-daemon sends 1                                 [4a68]
 *   answer +0x18 u64 the id; +0x20 u32 1 once an id was read, untouched otherwise          [4b80, 4b84]
 * The handler returns nothing: a failed SPI transfer shows only as status 0.
 * The id is register 0 of the reader, all four bytes as the wire has them (05 05 02 01), first byte highest; no mask, and stock compares
 * all 64 bits. gfpia reads the same register as two halves, low half first, and knows it as 0x02010505 (GF3656ZS1).
 * mfp-daemon (CheckSensorID_GOODIX) sends one 56-byte buffer as both request and answer, so the answer starts as the request.
 */
#ifndef FP_MESSAGE_H
#define FP_MESSAGE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define FPAPP_SHA256 "6269d3c63447469a6fb87167cb509cf646c6c25454d8ec0d3c5c90c840521dd9"
#define FP_MESSAGE_SIZE 56
#define FP_COMMAND_GOODIX 1
#define FP_CHIP_GF3656 0x05050201u   /* mfp-daemon's table, key 142: device tree p81_n1_142 -> goodix, gf3656 */

struct fp_message {
    uint8_t id_bytes;
    uint8_t zero1[7];
    uint64_t command;
    uint32_t cmdlen;
    uint32_t zero2;
    uint64_t chip_id;
    uint32_t status;
    uint8_t zero3[20];
};

_Static_assert(sizeof(struct fp_message) == FP_MESSAGE_SIZE, "size");
_Static_assert(offsetof(struct fp_message, command) == 0x08, "command");
_Static_assert(offsetof(struct fp_message, cmdlen) == 0x10, "cmdlen");
_Static_assert(offsetof(struct fp_message, chip_id) == 0x18, "chip_id");
_Static_assert(offsetof(struct fp_message, status) == 0x20, "status");

static inline struct fp_message fp_chip_id_request(void)
{
    struct fp_message m;
    memset(&m, 0, sizeof m);
    m.id_bytes = 4;   /* mfp-daemon: half the hex digits of the expected id, rounded up */
    m.command = FP_COMMAND_GOODIX;
    m.cmdlen = 1;
    return m;
}

enum fp_verdict { FP_GF3656, FP_OTHER_ID, FP_NO_READ, FP_BAD_ANSWER };

static inline enum fp_verdict fp_judge(const struct fp_message *answer, size_t length)
{
    if (length < offsetof(struct fp_message, zero3))
        return FP_BAD_ANSWER;
    if (answer->status == 0)
        return FP_NO_READ;
    if (answer->status != 1)
        return FP_BAD_ANSWER;
    return answer->chip_id == FP_CHIP_GF3656 ? FP_GF3656 : FP_OTHER_ID;
}

#endif
