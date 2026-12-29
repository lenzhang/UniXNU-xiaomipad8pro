/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* The host's side of npu_port.h, and the DSP system's names that also exist on this host. */
#ifndef NPU_MODEL_PORT_H
#define NPU_MODEL_PORT_H
#include <sched.h>
#include <stdint.h>
#include <time.h>
#include <hexagon_types.h>
#define pthread_create npu_model_thread_create
#define pthread_join npu_model_thread_join
static inline uint64_t read_pcycles(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static inline void npu_syncht(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void npu_pause(void) { sched_yield(); }
/* An unaligned load is made of two aligned ones that may reach past the data (the page is the data's own). Only the bytes
 * that are used must exist: npu_check_read reads those, and the loads around them are hidden from the address checks. */
#define npu_check_read(p, bytes) npu_model_read((p), (bytes))
static inline void npu_model_read(const void *p, uint32_t bytes)
{
    const volatile uint8_t *at = (const volatile uint8_t *)p;
    for (uint32_t i = 0; i < bytes; i += 8) (void)at[i];
    (void)at[bytes - 1];
}
#define npu_qf32_start() Q6_V_vsplat_R((int32_t)m_to_qf32(0x1p-60f))
__attribute__((noinline, no_sanitize("address"))) static HVX_Vector npu_load_around(const HVX_Vector *p) { return *p; }
#endif
