// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// cdsprpc_darwin.h: the Darwin side of the libcdsprpc port (the NPU lane's S4) — the PianoFastrpc user
// client's ABI as the port speaks it, and the transport seam the host tests drive with a fake user client.
// The kernel side of every structure lives in package/PianoFastrpc/PianoFastrpcUserClient.cpp; the layouts
// must stay byte-identical with it.
#ifndef CDSPRPC_DARWIN_H
#define CDSPRPC_DARWIN_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- the user client's external methods (selector order and structures = the kernel's) ---- */
#define PF_UC_SEL_INVOKE 0u
#define PF_UC_SEL_ALLOC 1u
#define PF_UC_SEL_FREE 2u
#define PF_UC_SEL_MMAP 3u
#define PF_UC_SEL_MUNMAP 4u
#define PF_UC_SEL_SET_OPTION 5u
#define PF_UC_SEL_GET_INFO 6u
#define PF_UC_MAX_ARGS 32u

struct PfDspArg {            /* one invoke arg: inline (fd 0) or a DMA buffer (fd = the handle) */
    uint64_t ptr;            /* inline: the caller's address; mapped: ignored by the kernel */
    uint64_t length;
    int32_t fd;              /* > 0: a DMA buffer handle (rpcmem_to_fd's value); the kernel checks length */
    uint32_t attr;           /* bit 0: the DSP writes this arg (the port derives it from the sc) */
};
struct PfDspInvokeIn {
    uint32_t handle;
    uint32_t sc;
    uint32_t n;
    uint32_t pad;
    struct PfDspArg args[PF_UC_MAX_ARGS];
};
struct PfDspInvokeOut { int32_t retval; uint32_t pad; };
struct PfDspAllocIn { uint32_t size; uint32_t flags; };          /* flags must be 0 */
struct PfDspAllocOut { int32_t fd; uint32_t pad; };
struct PfDspFreeIn { int32_t fd; uint32_t pad; };
struct PfDspSimpleIn { uint32_t a, b; };
struct PfDspSimpleOut { int32_t rc; uint32_t value; };

/* ---- the transport: what remote/rpcmem drive ----
 * Every call answers 0 or a positive errno (EINVAL, EIO, ETIMEDOUT, EPIPE); the DSP's retval travels in
 * PfDspInvokeOut.retval on success (0, a negative AEE code, or a DSP-shaped 0x8000xxxx — the ABI
 * pf_uc_invoke_result pins on the kernel side). The real transport (transport_ioconnect.c) wraps
 * IOServiceOpen("PianoFastrpc") + IOConnectCallMethod + IOConnectMapMemory64; the host tests install a fake. */
struct PfTransport;
typedef struct PfTransport {
    uintptr_t ctx;           /* the transport's handle (the io_connect_t of the real one; the tests ignore it) */
    int (*invoke)(struct PfTransport *, const struct PfDspInvokeIn *, struct PfDspInvokeOut *);
    int (*alloc)(struct PfTransport *, uint32_t bytes, uint32_t flags, int32_t *handle);
    int (*free)(struct PfTransport *, int32_t handle);
    int (*map)(struct PfTransport *, int32_t handle, void **addr, uint64_t *bytes);
    int (*unmap)(struct PfTransport *, int32_t handle, void *addr, uint64_t bytes);
    int (*get_info)(struct PfTransport *, uint32_t attribute_id, uint32_t *capability);
    void (*close)(struct PfTransport *);
} PfTransport;

/* Opens the PianoFastrpc user client (the real transport). NULL when the driver is absent — the caller
 * decides what that means (the CLI prints, the library answers AEE_ECONNREFUSED, llama.cpp falls back). */
PfTransport *pf_darwin_open(void);

/* The seam the port runs through (remote/rpcmem read it; NULL means "open the real transport on first use").
 * The host tests set it to a fake before any call and clear it after. Not thread-safe by design: assign it
 * once, before the first remote/rpcmem call. */
extern PfTransport *pf_transport_override;

/* The rpcmem registry (rpcmem_darwin.c): the user pointer's facts. 0 ok, -1 unknown pointer. */
int pf_rpcmem_lookup(const void *buf, int32_t *handle, uint64_t *bytes);

#ifdef __cplusplus
}
#endif
#endif
