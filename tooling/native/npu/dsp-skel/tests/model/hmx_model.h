/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Copyright (c) 2026, Leo Zhang. All rights reserved.
 * A model of the matrix unit's float16 tile instructions as npu_hmx.h's wrappers use them, for the host tests. A tile is
 * 32 x 32 float16; element (row, column) is at (row / 2) * 64 + column * 2 + (row & 1). One load multiplies a run of
 * activation tiles [row][k] with as many weight tiles [k][column] into the accumulator; the store adds bias, scales and
 * saturates. The model stops the program where the unit would fault or read what nobody defined: outside the VTCM, a
 * run across its 4 MiB line, an unaligned tile, no lock, an accumulator that was not cleared.
 */
#ifndef NPU_MODEL_HMX_H
#define NPU_MODEL_HMX_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void npu_model_vtcm(uint8_t **base, uint32_t *bytes, int *hmx_locked);      /* skel_host.c */

static double m_acc[32][32];
static float m_scale[32], m_bias[32];
static int m_cleared, m_biased;

#if __has_feature(address_sanitizer)
void __sanitizer_print_stack_trace(void);
#else
#define __sanitizer_print_stack_trace() ((void)0)
#endif
static inline void m_need(int ok, const char *why)
{
    if (ok) return;
    fprintf(stderr, "hmx model: %s\n", why);
    __sanitizer_print_stack_trace();
    abort();
}
static inline void m_tile(const void *p, uint32_t bytes, const char *what)
{
    uint8_t *base; uint32_t size; int locked;
    npu_model_vtcm(&base, &size, &locked);
    const uint8_t *at = p;
    m_need(locked, "used without its lock");
    m_need(at >= base && at + bytes <= base + size, what);
    m_need(((uintptr_t)at & 2047u) == 0, "a tile that is not on a 2048-byte line");
    m_need((size_t)(at - base) >> 22 == (size_t)(at + bytes - 1 - base) >> 22, "a run of tiles across the VTCM's 4 MiB line");
}
static inline unsigned m_at(unsigned row, unsigned col) { return row / 2 * 64 + col * 2 + (row & 1); }

static inline void hmx_clracc_f16(void) { memset(m_acc, 0, sizeof m_acc); m_cleared = 1; }
static inline void hmx_set_bias_vtcm(const void *scales)
{
    const __fp16 *s = scales;                        /* a word per column: scale, bias */
    m_need(((uintptr_t)scales & 255u) == 0, "a bias table that is not on a 256-byte line");
    for (int c = 0; c < 32; c++) { m_scale[c] = s[2 * c]; m_bias[c] = s[2 * c + 1]; }
    m_biased = 1;
}
static inline void hmx_load_mpy_deep_f16(const void *act, const void *wt, uint32_t range)
{
    const uint32_t tiles = (range + 1u) / 2048u;
    m_need(m_cleared, "a product added to an accumulator nobody cleared");
    m_need((range & 2047u) == 2047u && tiles >= 1 && tiles <= 32, "a run that is not 1 to 32 whole tiles");
    m_tile(act, range + 1u, "activation tiles outside the VTCM");
    m_tile(wt, range + 1u, "weight tiles outside the VTCM");
    for (uint32_t t = 0; t < tiles; t++) {
        const __fp16 *a = (const __fp16 *)act + t * 1024u, *w = (const __fp16 *)wt + t * 1024u;
        float line[32][32];
        for (unsigned k = 0; k < 32; k++) for (unsigned c = 0; c < 32; c++) line[k][c] = w[m_at(k, c)];
        for (unsigned r = 0; r < 32; r++) for (unsigned k = 0; k < 32; k++) {
            const float v = a[m_at(r, k)];
            if (v != 0) for (unsigned c = 0; c < 32; c++) m_acc[r][c] += (double)(v * line[k][c]);
        }
    }
}
static inline void m_store(void *out, int positive)
{
    m_need(m_biased, "a store without a bias table");
    m_tile(out, 2048u, "an output tile outside the VTCM");
    for (unsigned r = 0; r < 32; r++) for (unsigned c = 0; c < 32; c++) {
        double v = m_acc[r][c] * (double)m_scale[c] + (double)m_bias[c];
        if (positive && v < 0) v = 0;
        ((__fp16 *)out)[m_at(r, c)] = (__fp16)(v > 65504 ? 65504 : v < -65504 ? -65504 : v);
    }
    m_cleared = 0;
}
static inline void hmx_store_after_f16(void *out, uint32_t scale_reg) { (void)scale_reg; m_store(out, 0); }
static inline void hmx_store_after_pos_f16(void *out, uint32_t scale_reg) { (void)scale_reg; m_store(out, 1); }

/* The 8-bit products (methods 8 and graph operation 2) are not used by the helper and not modelled. */
static inline void m_int8(void) { m_need(0, "the 8-bit instructions are not modelled"); }
static inline void hmx_clracc_int(void) { m_int8(); }
static inline void hmx_load_mpy_deep_u8_s8_sm(const void *a, uint32_t ar, const void *w, uint32_t wr) { (void)a; (void)ar; (void)w; (void)wr; m_int8(); }
static inline void hmx_cvt_ub(uint32_t ctrl) { (void)ctrl; m_int8(); }
static inline void hmx_store_cvt_sm(void *out, uint32_t range) { (void)out; (void)range; m_int8(); }
#endif
