/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* transport.h: the port's internal seam — the lazy transport resolution shared by the remote core and
 * rpcmem (remote_darwin.c owns it; rpcmem_darwin.c and the tests read it). */
#ifndef FASTRPC_PORT_TRANSPORT_H
#define FASTRPC_PORT_TRANSPORT_H
#include "cdsprpc_darwin.h"

/* pf_transport_override when set, else the real transport opened on first use and cached. NULL when the
 * PianoFastrpc driver is absent (the callers map that to AEE_ECONNREFUSED). */
PfTransport *pf_port_transport(void);

/* AEE codes the port answers with (include/AEEStdErr.h's values; spelled here for the read). */
#define PF_AEE_ECONNREFUSED AEE_ECONNREFUSED   /* (AEE_EOFFSET + 0x072) */
#define PF_AEE_EINVHANDLE   AEE_EINVHANDLE     /* (AEE_EOFFSET + 0x02C) */
#endif
