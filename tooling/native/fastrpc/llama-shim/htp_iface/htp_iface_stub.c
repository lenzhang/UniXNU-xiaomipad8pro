// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// htp_iface_stub.c: the host-side client stub of ggml-hexagon's HTP interface (the NPU lane's S4) — the
// invocations qaic would generate from ggml/src/ggml-hexagon/htp/htp_iface.idl (llama.cpp, MIT), written
// to the generated stubs' conventions (the BSD-3 reference stubs of qualcomm/fastrpc: primIn packing at
// natural alignment, a fixed-size struct passed by value packed into the primIn, primIn counts in the sc's
// nIn, primROut the nOut; a rout-only method carries the primROut as pra[0], an empty method no args at all).
// Method ids: htp_iface derives from remote_handle64, whose open and close are methods 0 and 1, so the IDL's
// own methods follow from 2 in declaration order: 2 start, 3 stop, 4 mmap, 5 munmap, 6 profiler, 7 etm,
// 8 hwinfo (the same rule as dspqueue_rpc: init_process_state is 2, measured on the tablet as sc 0x2010000).
// The DSP side is llama.cpp's libggml-htp-v79.so (the qaic skel of the same IDL).
#include "htp_iface.h"
#include <string.h>

#define _HTP_COPY(dst, doff, src, soff, len) memcpy((uint8_t *)(dst) + (doff), (const uint8_t *)(src) + (soff), (len))

/* start(in uint32 sess_id, in uint64 dsp_queue_id, in uint32 n_hvx, in uint32 n_hmx,
 *       in uint64 vtcm_size, in uint64 max_vmem, in uint32 power_mode):
 * primIn 44 bytes: u32@0, u64@8, u32@16, u32@20, u64@24, u64@32, u32@40; sc = MAKE(0, 2, 1, 0). */
int htp_iface_start(remote_handle64 h, uint32 sess_id, uint64 dsp_queue_id, uint32 n_hvx, uint32 n_hmx,
                    uint64 vtcm_size, uint64 max_vmem, uint32 power_mode) {
    uint8_t primIn[44] = {0};
    _HTP_COPY(primIn, 0, &sess_id, 0, 4);
    _HTP_COPY(primIn, 8, &dsp_queue_id, 0, 8);
    _HTP_COPY(primIn, 16, &n_hvx, 0, 4);
    _HTP_COPY(primIn, 20, &n_hmx, 0, 4);
    _HTP_COPY(primIn, 24, &vtcm_size, 0, 8);
    _HTP_COPY(primIn, 32, &max_vmem, 0, 8);
    _HTP_COPY(primIn, 40, &power_mode, 0, 4);
    remote_arg pra[1];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 2, 1, 0, 0, 0), pra);
}

/* stop(): no args; sc = MAKE(0, 3, 0, 0). */
int htp_iface_stop(remote_handle64 h) {
    remote_arg pra[1] = {{0}};
    (void)pra;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 3, 0, 0, 0, 0), pra);
}

/* mmap(in uint32 fd, in uint64 size): primIn 16 bytes: u32@0, u64@8 (natural alignment);
 * sc = MAKE(0, 4, 1, 0). */
int htp_iface_mmap(remote_handle64 h, uint32 fd, uint64 size) {
    uint8_t primIn[16] = {0};
    _HTP_COPY(primIn, 0, &fd, 0, 4);
    _HTP_COPY(primIn, 8, &size, 0, 8);
    remote_arg pra[1];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 4, 1, 0, 0, 0), pra);
}

/* munmap(in uint32 fd): primIn 4 bytes; sc = MAKE(0, 5, 1, 0). */
int htp_iface_munmap(remote_handle64 h, uint32 fd) {
    uint8_t primIn[4] = {0};
    _HTP_COPY(primIn, 0, &fd, 0, 4);
    remote_arg pra[1];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 5, 1, 0, 0, 0), pra);
}

/* profiler(in uint32 mode, in htp_iface_pmu_conf pmu): the struct (8 x u32, no pointers) is passed by value,
 * so it is packed into the primIn after the mode: 36 bytes, u32@0, events@4; sc = MAKE(0, 6, 1, 0). */
int htp_iface_profiler(remote_handle64 h, uint32 mode, const htp_iface_pmu_conf* pmu) {
    uint8_t primIn[4 + sizeof(htp_iface_pmu_conf)] = {0};
    _HTP_COPY(primIn, 0, &mode, 0, 4);
    if (pmu) _HTP_COPY(primIn, 4, pmu, 0, sizeof(*pmu));
    remote_arg pra[1];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 6, 1, 0, 0, 0), pra);
}

/* etm(in uint32 enable): primIn 4 bytes; sc = MAKE(0, 7, 1, 0). */
int htp_iface_etm(remote_handle64 h, uint32 enable) {
    uint8_t primIn[4] = {0};
    _HTP_COPY(primIn, 0, &enable, 0, 4);
    remote_arg pra[1];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 7, 1, 0, 0, 0), pra);
}

/* hwinfo(rout uint32 n_threads, rout uint32 n_hvx, rout uint32 n_hmx, rout uint64 vtcm_size):
 * primROut 24 bytes: u32@0, u32@4, u32@8, u64@16; sc = MAKE(0, 8, 0, 1) — the primROut rides pra[0]
 * (the rout-only method's shape in the generated stubs). */
int htp_iface_hwinfo(remote_handle64 h, uint32* n_threads, uint32* n_hvx, uint32* n_hmx, uint64* vtcm_size) {
    uint8_t primROut[24] = {0};
    remote_arg pra[1];
    pra[0].buf.pv = primROut;
    pra[0].buf.nLen = sizeof primROut;
    const int rc = remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 8, 0, 1, 0, 0), pra);
    if (rc) return rc;
    _HTP_COPY(n_threads, 0, primROut, 0, 4);
    _HTP_COPY(n_hvx, 0, primROut, 4, 4);
    _HTP_COPY(n_hmx, 0, primROut, 8, 4);
    _HTP_COPY(vtcm_size, 0, primROut, 16, 8);
    return 0;
}

/* open/close: the remote API's own (the shell's dynamic loader answers the URI). */
int htp_iface_open(const char* uri, remote_handle64* ph) {
    return remote_handle64_open(uri, ph);
}
int htp_iface_close(remote_handle64 h) {
    return remote_handle64_close(h);
}
