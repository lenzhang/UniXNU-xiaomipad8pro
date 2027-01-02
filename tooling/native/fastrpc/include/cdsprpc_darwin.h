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
#if __has_include("PianoFastrpcWire.h")
#include "PianoFastrpcWire.h"
#else
#include "../../../../package/PianoFastrpc/PianoFastrpcWire.h"
#endif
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
#define PF_UC_SEL_MEM_MAP 8u         /* FASTRPC_IOCTL_MEM_MAP: a buffer registered with the DSP under its handle */
#define PF_UC_SEL_MEM_UNMAP 9u       /* FASTRPC_IOCTL_MEM_UNMAP */
#define PF_UC_SEL_END_PROCESS 10u    /* only success fences DSP access and pending cache invalidations */
#define PF_UC_SEL_IMPORT 11u         /* zero-copy import of the caller's wired pages; returns a buffer handle */
#define PF_UC_SEL_IMPORT_READ 12u    /* wires a range for reading and builds its tables; returns an import id, takes no DSP addresses */
#define PF_UC_SEL_IMPORT_RELEASE 13u /* ends an import (PfDspFreeIn with its id); busy while it has a window in any connection of the process */
#define PF_UC_SEL_WINDOW_MAP 14u     /* maps a span of an import into the DSP's space; returns a buffer handle, FREE unmaps it */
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
struct PfDspInvokeOpt {      /* the wait option: right after the n args (never after the whole fixed structure) */
    uint32_t timeout_ms;     /* the wait's limit; 0: none (the connection's close ends it) */
    uint32_t flags;          /* 0 */
};
/* Indirect DSP access uses PfDspInvokeIndirect and PF_INVOKE_INDIRECT from package/PianoFastrpc/PianoFastrpcWire.h,
 * appended immediately after n args instead of PfDspInvokeOpt with bit (fd - 1) set per referenced MEM_MAP handle. */
struct PfDspInvokeOut { int32_t retval; uint32_t pad; };
struct PfDspAllocIn { uint32_t size; uint32_t flags; };          /* flags must be 0 */
/* The whole range is DSP-owned during a call using this handle or its registered DSP VA. Wait for a reply
 * or confirmed process teardown before CPU access, including after timeout. */
struct PfDspImportIn { uint64_t address; uint64_t bytes; };      /* 4 KiB aligned range of the calling task */
struct PfDspImportReadIn { uint64_t address; uint64_t bytes; uint64_t flags; };   /* whole 4 KiB pages; flags 0 */
struct PfDspImportReadOut {
    int32_t import;          /* the id: 0x10000 and up, never a buffer handle */
    uint32_t large;          /* 2 MiB blocks that are one entry each: contiguous and aligned in memory */
    uint32_t tables;         /* level-3 tables of the others, 4 KiB each */
    uint32_t pad;
};
struct PfDspWindowMapIn { int32_t import; uint32_t flags; uint64_t offset; uint64_t length; };   /* whole 4 KiB pages; flags 0 */
struct PfDspWindowMapOut { int32_t fd; uint32_t pad; uint64_t dsp; };
struct PfDspAllocOut { int32_t fd; uint32_t pad; };
struct PfDspFreeIn { int32_t fd; uint32_t pad; };
struct PfDspSimpleIn { uint32_t a, b; };
struct PfDspSimpleOut { int32_t rc; uint32_t value; };
struct PfDspMemMapIn { int32_t fd; uint32_t flags; uint64_t offset; uint64_t length; };
struct PfDspMemMapOut { int32_t rc; uint32_t dsp; uint64_t vaddrout; };   /* rc: the errno negated; dsp: the DSP's status */
struct PfDspMemUnmapIn { int32_t fd; uint32_t pad; uint64_t vaddrout; uint64_t length; };

/* ---- the transport: what remote/rpcmem drive ----
 * Every call answers 0 or a positive errno (EINVAL, EIO, ETIMEDOUT, EPIPE; ECONNRESET: the client's DSP process has ended;
 * EBUSY: as many processes live as the DSP can have); the DSP's retval travels in
 * PfDspInvokeOut.retval on success, including small positive DSP errors. The real transport (transport_ioconnect.c) wraps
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
    /* The dspqueue step's three (added at the end: a fake built before them has them NULL and the port falls
     * back or answers AEE_EUNSUPPORTED):
     *   mem_map: the MEM_MAP selector; vaddrout receives the DSP's answer, dspStatus its status when it refused
     *            (the return is still the errno: EIO, or 0 when it did not).
     *   mem_unmap: the MEM_UNMAP selector of a registration (its handle and the DSP's address).
     *   invoke_wait: an invoke with the wait option (timeout_ms, 0: no limit). */
    int (*mem_map)(struct PfTransport *, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length,
                   uint64_t *vaddrout, int32_t *dspStatus);
    int (*mem_unmap)(struct PfTransport *, int32_t handle, uint64_t vaddrout, uint64_t length, int32_t *dspStatus);
    int (*invoke_wait)(struct PfTransport *, const struct PfDspInvokeIn *, uint32_t timeout_ms,
                       struct PfDspInvokeOut *);
    int (*end_process)(struct PfTransport *);        /* the END_PROCESS selector */
    /* Read-only imports (fastrpc_import.h). Also EFAULT (the range cannot be read) and ENOSPC (no DSP addresses). */
    int (*import_read)(struct PfTransport *, const struct PfDspImportReadIn *, struct PfDspImportReadOut *);
    int (*import_release)(struct PfTransport *, int32_t import);
    int (*window_map)(struct PfTransport *, const struct PfDspWindowMapIn *, struct PfDspWindowMapOut *);
} PfTransport;

/* Opens the PianoFastrpc user client (the real transport). NULL when the driver is absent — the caller
 * decides what that means (the CLI prints, the library answers AEE_ECONNREFUSED, llama.cpp falls back). */
PfTransport *pf_darwin_open(void);

/* The seam the port runs through (remote/rpcmem read it; NULL means "open the real transport on first use").
 * The host tests set it to a fake before any call and clear it after. Not thread-safe by design: assign it
 * once, before the first remote/rpcmem call. */
extern PfTransport *pf_transport_override;

/* The DSP loader's text for the calling thread's last remote_handle_open or remote_handle_close, "" when it was not
 * refused. Only the bytes are the DSP's; the library has already logged them. */
const char *pf_remote_dlerror(void);

/* The rpcmem registry (rpcmem_darwin.c): the user pointer's facts. 0 ok, -1 unknown pointer. */
int pf_rpcmem_lookup(const void *buf, int32_t *handle, uint64_t *bytes);
/* The rpcmem registry by handle: the buffer's size in bytes. 0 ok, -1 no live allocation with that handle. */
int pf_rpcmem_by_handle(int32_t handle, uint64_t *bytes);

/* ---- the queue library's API into the port (dspqueue_darwin.c reads these; the dylib exports the two public ones) ----
 * fastrpc_mmap/fastrpc_munmap (remote.h) register an rpcmem buffer with the DSP under its handle number; the
 * registration lives until the munmap. */
int fastrpc_buffer_ref(int domain, int fd, int ref, void **va, size_t *size);   /* the fastrpc_mem.h contract */
int fastrpc_get_cap(uint32_t domain, uint32_t attributeID, uint32_t *capability); /* the fastrpc_cap.h contract */

#ifdef __cplusplus
}
#endif
#endif
