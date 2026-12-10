// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// domain.h: the compile shim for ggml-hexagon's host side (the NPU lane's S4). The Hexagon SDK's header
// of the same name is proprietary and stays out of the tree (RESEARCH.md section 3); the handful of
// declarations the backend's host code reads are re-declared here from the public API's shapes:
// `domain`/`domain_t` and the domain ids/URIs are remote.h's own; `system_req_payload`/`fastrpc_domain`
// carry exactly the fields ggml-hexagon.cpp's device-discovery path touches (ggml_hexagon_discover_devices)
// — a path this port answers with AEE_EUNSUPPORTEDAPI (the kernel driver exposes the CDSP alone), so the
// constants and the flags macro are compile-shape only, not wire values.
#ifndef FASTRPC_LLAMA_SHIM_DOMAIN_H
#define FASTRPC_LLAMA_SHIM_DOMAIN_H
#include <stdint.h>
#include <remote.h>

typedef domain_t domain;

/* The SDK's supported_domains table (remote.h's ids and URI suffixes; CDSP is the one this stack drives). */
static domain supported_domains[] = {
    {ADSP_DOMAIN_ID,  ADSP_DOMAIN},
    {MDSP_DOMAIN_ID,  MDSP_DOMAIN},
    {SDSP_DOMAIN_ID,  SDSP_DOMAIN},
    {CDSP_DOMAIN_ID,  CDSP_DOMAIN},
    {CDSP1_DOMAIN_ID, CDSP1_DOMAIN},
};

#endif
