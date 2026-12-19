// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// htp_iface.h: the host-side client API of ggml-hexagon's HTP interface — the declarations the qaic
// compiler would generate from ggml/src/ggml-hexagon/htp/htp_iface.idl (llama.cpp, MIT) for the host
// build (the NPU lane's S4; see UPSTREAM). The stub implementations ride this port's remote API; the
// DSP-side skeleton is the mini's Hexagon-SDK build of the same IDL (LLAMA-HEXAGON.md).
#ifndef HTP_IFACE_H
#define HTP_IFACE_H
#include <AEEStdDef.h>
#include <remote.h>
/* the IDL's scalar names: builtins on Hexagon, plain typedefs on the host (this shim is host-only —
 * the DSP-side skeleton is the mini's SDK build of the same IDL) */
typedef uint32_t uint32;
typedef uint64_t uint64;
#ifdef __cplusplus
extern "C" {
#endif

/* from the IDL: struct htp_iface_pmu_conf { uint32 events[8]; }; */
typedef struct {
    uint32 events[8];
} htp_iface_pmu_conf;

__QAIC_REMOTE_EXPORT int htp_iface_open(const char* uri, remote_handle64* ph) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_close(remote_handle64 h) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_start(remote_handle64 h, uint32 sess_id, uint64 dsp_queue_id,
                                         uint32 n_hvx, uint32 n_hmx, uint64 vtcm_size, uint64 max_vmem,
                                         uint32 power_mode) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_stop(remote_handle64 h) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_mmap(remote_handle64 h, uint32 fd, uint64 size) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_munmap(remote_handle64 h, uint32 fd) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_profiler(remote_handle64 h, uint32 mode,
                                            const htp_iface_pmu_conf* pmu) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_etm(remote_handle64 h, uint32 enable) __QAIC_REMOTE_ATTRIBUTE;
__QAIC_REMOTE_EXPORT int htp_iface_hwinfo(remote_handle64 h, uint32* n_threads, uint32* n_hvx,
                                          uint32* n_hmx, uint64* vtcm_size) __QAIC_REMOTE_ATTRIBUTE;

#ifdef __cplusplus
}
#endif
#endif /* HTP_IFACE_H */
