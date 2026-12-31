/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/* The request byte for byte and the judgement of answers. Writes the request to standard output for run_handler.py. */
#include <stdio.h>
#include <stdlib.h>
#include "../fp_message.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

int main(void)
{
    /* What mfp-daemon's CheckSensorID_GOODIX leaves in its buffer before sendCommand (0x29c1c..0x29d50). */
    static const uint8_t stock[56] = {[0x00] = 4, [0x08] = 1, [0x10] = 1};
    struct fp_message request = fp_chip_id_request(), a = request;
    CHECK(sizeof request == 0x38 && !memcmp(&request, stock, sizeof stock));

    CHECK(fp_judge(&a, 56) == FP_NO_READ);                 /* untouched: the SPI open or transfer failed */
    a.status = 1;
    a.chip_id = 0x05020231;
    CHECK(fp_judge(&a, 56) == FP_GF3656);
    CHECK(fp_judge(&a, 0x20) == FP_BAD_ANSWER && fp_judge(&a, 0) == FP_BAD_ANSWER);
    a.chip_id = 0;
    CHECK(fp_judge(&a, 56) == FP_OTHER_ID);
    a.chip_id = 0xffffffff;
    CHECK(fp_judge(&a, 56) == FP_OTHER_ID);
    a.chip_id = 0x100000000 | FP_CHIP_GF3656;              /* 64 bits are compared, as stock does */
    CHECK(fp_judge(&a, 56) == FP_OTHER_ID);
    a.status = 7;
    CHECK(fp_judge(&a, 56) == FP_BAD_ANSWER);
    CHECK(fwrite(&request, sizeof request, 1, stdout) == 1);
    fprintf(stderr, "ok message layout\n");
    return 0;
}
