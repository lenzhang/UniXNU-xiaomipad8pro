/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* transport.h: the port's internal seam — the lazy transport resolution shared by the remote core and
 * rpcmem (remote_darwin.c owns it; rpcmem_darwin.c and the tests read it). */
#ifndef FASTRPC_PORT_TRANSPORT_H
#define FASTRPC_PORT_TRANSPORT_H
#include "cdsprpc_darwin.h"
#include "remote.h"
#ifdef __cplusplus
extern "C" {
#endif

/* pf_transport_override when set, else the real transport opened on first use and cached. NULL when the
 * PianoFastrpc driver is absent (the callers map that to AEE_ECONNREFUSED). */
PfTransport *pf_port_transport(void);

/* An invoke that waits as long as it is asked to (timeout_ms, 0: no limit; the connection's close ends it)
 * without holding the other invokes back: the transport's invoke_wait, else a plain invoke. The return is the
 * DSP's status, or a positive errno. (The queue library's signal wait: dspqueue_rpc_stub.c.) */
int pf_invoke_wait(remote_handle64 h, uint32_t sc, remote_arg *pra, uint32_t timeout_ms);

/* AEE codes the port answers with (include/AEEStdErr.h's values; spelled here for the read). */
#define PF_AEE_ECONNREFUSED AEE_ECONNREFUSED   /* (AEE_EOFFSET + 0x072) */
#define PF_AEE_EINVHANDLE   AEE_EINVHANDLE     /* (AEE_EOFFSET + 0x02C) */
/* The DSP's own answer to every message that a process leaves behind when it ends. */
#define PF_DSP_PROCESS_EXITING ((int)0x8000040d)

#ifdef __cplusplus
}
#endif
#endif
