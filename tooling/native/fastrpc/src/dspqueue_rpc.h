// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// dspqueue_rpc.h: the host-side client API of the queue library's own RPC interface — dspqueue_rpc.idl of
// qualcomm/fastrpc (@ 8f59273, BSD-3-Clause; the method order and the parameter kinds are taken as data, like
// the S4 port took remotectl's). The interface is implemented statically in the FastRPC shell; the stub is
// ours (dspqueue_rpc_stub.c), written to the qaic conventions the way htp_iface_stub.c is.
#ifndef DSPQUEUE_RPC_H
#define DSPQUEUE_RPC_H
#include <AEEStdDef.h>
#include <remote.h>
#ifdef __cplusplus
extern "C" {
#endif

/* open/close: the remote API's own (the shell answers the URI: a static interface, no file is fetched). */
int dspqueue_rpc_open(const char *uri, remote_handle64 *h);
int dspqueue_rpc_close(remote_handle64 h);

AEEResult dspqueue_rpc_init_process_state(remote_handle64 h, int32_t process_state_fd);
AEEResult dspqueue_rpc_create_queue(remote_handle64 h, uint32_t id, int32_t queue_fd, uint32_t count,
                                     uint64_t *queue_id);
AEEResult dspqueue_rpc_destroy_queue(remote_handle64 h, uint64_t queue_id);
AEEResult dspqueue_rpc_is_imported(remote_handle64 h, uint64_t queue_id, int32_t *imported);
/* Blocks until the DSP signals the caller (signal 0) or cancels the wait (signal -1): the wait has no limit of
 * its own. Returns the DSP's status, or a positive errno when the wait ended without an answer. */
AEEResult dspqueue_rpc_wait_signal(remote_handle64 h, int32_t *signal);
AEEResult dspqueue_rpc_cancel_wait_signal(remote_handle64 h);
AEEResult dspqueue_rpc_signal(remote_handle64 h);

/* The interface's URI (the generated header's dspqueue_rpc_URI). */
#define dspqueue_rpc_URI "file:///libdspqueue_rpc_skel.so?dspqueue_rpc_skel_handle_invoke&_modver=1.0"

#ifdef __cplusplus
}
#endif
#endif /* DSPQUEUE_RPC_H */
