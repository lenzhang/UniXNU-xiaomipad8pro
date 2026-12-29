/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 * The few instructions of npu_skel.c that no intrinsic covers, moved out of it so that the host tests can compile the
 * same operators against a model of the vector unit (tests/model). The three sequences are upstream's.
 */
#ifndef PIANO_NPU_PORT_H
#define PIANO_NPU_PORT_H
#include <stdint.h>

#ifdef NPU_SKEL_HOST_MODEL
#include <port_model.h>
#else
static inline uint64_t read_pcycles(void) {
    uint64_t c = 0;
    __asm__ volatile("%0 = c15:14\n" : "=r"(c));
    return c;
}
static inline void npu_syncht(void) { __asm__ volatile("syncht\n" ::: "memory"); }
static inline void npu_pause(void) { __asm__ volatile("pause(#64)\n" ::: "memory"); }
/* One of the two aligned loads around an unaligned address; the host model checks only the bytes that are used. */
#define npu_load_around(p) (*(p))
#define npu_check_read(p, bytes) ((void)0)
/* What a sum in the 32-bit qfloat format starts from: 2^-60, not Q6_V_vzero(). Zeros added to all-zero bits push the
 * exponent below the 8 bits the format has; the register still holds it, but a copy or a spill the compiler makes does not,
 * and the sum becomes 2^106: infinity in the output (measured on the V79 DSP: UPSTREAM). 2^-60 is far below the last bit
 * of any float16 product but 0, stays as it is when zeros are added, and is 0 in float16. */
#define npu_qf32_start() Q6_V_vsplat_R(0x40000043)
#endif
#endif
