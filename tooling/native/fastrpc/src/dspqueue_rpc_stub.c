// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// dspqueue_rpc_stub.c: the host-side client stub of the queue library's RPC interface — what qaic generates
// from qualcomm/fastrpc's idl/dspqueue_rpc.idl (@ 8f59273; BSD-3-Clause), written by hand to the generated
// stub's conventions (src/dspqueue_rpc_stub.c there, read as data: primIn packed at natural alignment and
// counted in the sc's nIn, a rout parameter its own primROut buffer, a rout-only method carrying the primROut
// as pra[0], an empty method no args at all). Method ids follow the IDL's declaration order after the
// interface's own open (0) and close (1): 2 init_process_state, 3 create_queue, 4 destroy_queue,
// 5 is_imported, 6 wait_signal, 7 cancel_wait_signal, 8 signal. The DSP side is the shell's static
// implementation, which reads exactly these shapes.
#include "dspqueue_rpc.h"
#include "transport.h"
#include <string.h>

/* init_process_state(in int32 process_state_fd): primIn 4 bytes; sc = MAKE(0, 2, 1, 0). */
AEEResult dspqueue_rpc_init_process_state(remote_handle64 h, int32_t process_state_fd) {
    remote_arg pra[1];
    pra[0].buf.pv = &process_state_fd;
    pra[0].buf.nLen = sizeof process_state_fd;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 2, 1, 0, 0, 0), pra);
}

/* create_queue(in uint32 id, in int32 queue_fd, in uint32 count; rout uint64 queue_id): primIn 12 bytes
 * (u32 @0, @4, @8), primROut 8 bytes; sc = MAKE(0, 3, 1, 1). */
AEEResult dspqueue_rpc_create_queue(remote_handle64 h, uint32_t id, int32_t queue_fd, uint32_t count,
                                     uint64_t *queue_id) {
    uint8_t primIn[12];
    uint64_t primROut = 0;
    memcpy(primIn, &id, 4);
    memcpy(primIn + 4, &queue_fd, 4);
    memcpy(primIn + 8, &count, 4);
    remote_arg pra[2];
    pra[0].buf.pv = primIn;
    pra[0].buf.nLen = sizeof primIn;
    pra[1].buf.pv = &primROut;
    pra[1].buf.nLen = sizeof primROut;
    const AEEResult nErr = remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 3, 1, 1, 0, 0), pra);
    if (queue_id) *queue_id = primROut;            /* the generated stub copies before it checks */
    return nErr;
}

/* destroy_queue(in uint64 queue_id): primIn 8 bytes; sc = MAKE(0, 4, 1, 0). */
AEEResult dspqueue_rpc_destroy_queue(remote_handle64 h, uint64_t queue_id) {
    remote_arg pra[1];
    pra[0].buf.pv = &queue_id;
    pra[0].buf.nLen = sizeof queue_id;
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 4, 1, 0, 0, 0), pra);
}

/* is_imported(in uint64 queue_id; rout int32 imported): primIn 8 bytes, primROut 4 bytes; sc = MAKE(0, 5, 1, 1). */
AEEResult dspqueue_rpc_is_imported(remote_handle64 h, uint64_t queue_id, int32_t *imported) {
    uint32_t primROut = 0;
    remote_arg pra[2];
    pra[0].buf.pv = &queue_id;
    pra[0].buf.nLen = sizeof queue_id;
    pra[1].buf.pv = &primROut;
    pra[1].buf.nLen = sizeof primROut;
    const AEEResult nErr = remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 5, 1, 1, 0, 0), pra);
    if (imported) *imported = (int32_t)primROut;
    return nErr;
}

/* wait_signal(rout int32 signal): no primIn, primROut 4 bytes; sc = MAKE(0, 6, 0, 1). The invoke is the
 * port's wait form: it has no limit of its own, and the DSP's signal is the only thing that ends it. */
AEEResult dspqueue_rpc_wait_signal(remote_handle64 h, int32_t *signal) {
    uint32_t primROut = 0;
    remote_arg pra[1];
    pra[0].buf.pv = &primROut;
    pra[0].buf.nLen = sizeof primROut;
    const AEEResult nErr = pf_invoke_wait(h, REMOTE_SCALARS_MAKEX(0, 6, 0, 1, 0, 0), pra, 0);
    if (signal) *signal = (int32_t)primROut;
    return nErr;
}

/* cancel_wait_signal() and signal(): no args at all (the generated stub passes none; the port's invoke takes an
 * empty array, as the htp_iface stub does); sc = MAKE(0, 7, 0, 0) and MAKE(0, 8, 0, 0). */
AEEResult dspqueue_rpc_cancel_wait_signal(remote_handle64 h) {
    remote_arg none[1] = {{0}};
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 7, 0, 0, 0, 0), none);
}
AEEResult dspqueue_rpc_signal(remote_handle64 h) {
    remote_arg none[1] = {{0}};
    return remote_handle64_invoke(h, REMOTE_SCALARS_MAKEX(0, 8, 0, 0, 0, 0), none);
}

/* open/close: the remote API's own (the shell's dynamic loader answers the URI). */
int dspqueue_rpc_open(const char *uri, remote_handle64 *ph) {
    return remote_handle64_open(uri, ph);
}
int dspqueue_rpc_close(remote_handle64 h) {
    return remote_handle64_close(h);
}
