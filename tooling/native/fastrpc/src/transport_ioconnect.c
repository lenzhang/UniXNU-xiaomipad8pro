// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// transport_ioconnect.c: the real transport — the file this port replaces upstream's ioctl wrapper with
// (the NPU lane's S4; see UPSTREAM). IOServiceOpen on the PianoFastrpc driver, one IOConnectCallMethod per
// user-client selector, the pool buffers through IOConnectMapMemory64 (uncached: kIOMapWriteCombineCache, the
// clientMemoryForType contract). Error mapping: IOReturn → errno (kIOReturnError answers EIO; the DSP's
// retval travels separately from the IOReturn transport status).
// The dspqueue step adds the kernel's two new selectors (mem map / mem unmap: selectors 8 and 9) and the
// invoke's wait option (an 8-byte trailer after the args, passed with the structure's exact size), and names
// a failed allocation's leg under PIANO_FASTRPC_TRACE=1 (pad2's D2 r2 run could not say whether ALLOC or the
// mapping failed).
#include "cdsprpc_darwin.h"
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/errno.h>

static int krErr(kern_return_t kr) {
    switch (kr) {
    case KERN_SUCCESS: return 0;
    case kIOReturnBadArgument: return EINVAL;
    case kIOReturnTimeout: return ETIMEDOUT;
    case kIOReturnUnsupported: return ENOTTY;
    case kIOReturnBusy: return EBUSY;
    case kIOReturnNoMemory: return ENOMEM;
    case kIOReturnNotFound: return ENOENT;       /* no DSP shell file on this system */
    case kIOReturnNotReady: return EPIPE;        /* the DSP is not there */
    case kIOReturnNotOpen: return ENOTCONN;
    case kIOReturnAborted: return ECONNRESET;    /* this client's DSP process has ended */
    case kIOReturnVMError: return EFAULT;        /* a read-only import of a range that cannot be read */
    case kIOReturnNoSpace: return ENOSPC;        /* a window: no run of DSP addresses is free */
    case kIOReturnNotPermitted: return EPERM;
    case kIOReturnUnsupportedMode: return ENOTSUP;   /* a read-only import of a copy-on-write mapping */
    default: return EIO;
    }
}

static int traceEnabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("PIANO_FASTRPC_TRACE");
        cached = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return cached;
}

static int tInvoke(PfTransport *t, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    size_t outSize = sizeof *out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_INVOKE, NULL, 0, in,
                                                 sizeof *in, NULL, NULL, out, &outSize);
    if (kr == KERN_SUCCESS && outSize < sizeof *out) return EINVAL;
    return krErr(kr);
}

/* The wait form: the same selector, the structure cut to its exact size (header, the args, the option), which is
 * how the kernel tells the option is there. */
static int tInvokeWait(PfTransport *t, const struct PfDspInvokeIn *in, uint32_t timeout_ms, struct PfDspInvokeOut *out) {
    struct PfDspInvokeOpt opt = {timeout_ms, 0};
    size_t inSize = offsetof(struct PfDspInvokeIn, args) + in->n * sizeof(struct PfDspArg) + sizeof opt;
    uint8_t buffer[offsetof(struct PfDspInvokeIn, args) + PF_UC_MAX_ARGS * sizeof(struct PfDspArg) + sizeof opt];
    if (in->n > PF_UC_MAX_ARGS) return EINVAL;
    memcpy(buffer, in, offsetof(struct PfDspInvokeIn, args) + in->n * sizeof(struct PfDspArg));
    memcpy(buffer + offsetof(struct PfDspInvokeIn, args) + in->n * sizeof(struct PfDspArg), &opt, sizeof opt);
    size_t outSize = sizeof *out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_INVOKE, NULL, 0, buffer, inSize,
                                                 NULL, NULL, out, &outSize);
    if (kr == KERN_SUCCESS && outSize < sizeof *out) return EINVAL;
    return krErr(kr);
}

static int tAlloc(PfTransport *t, uint32_t bytes, uint32_t flags, int32_t *handle) {
    const struct PfDspAllocIn in = {bytes, flags};
    struct PfDspAllocOut out = {-1, 0};
    size_t outSize = sizeof out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_ALLOC, NULL, 0, &in,
                                                 sizeof in, NULL, NULL, &out, &outSize);
    const int rc = krErr(kr);
    if (rc) {
        if (traceEnabled()) fprintf(stderr, "fastrpc-user: ALLOC(%u) failed: kr=0x%x errno=%d\n", bytes, kr, rc);
        return rc;
    }
    if (outSize < sizeof out || out.fd <= 0) return EINVAL;
    *handle = out.fd;
    return 0;
}

static int tFree(PfTransport *t, int32_t handle) {
    const struct PfDspFreeIn in = {handle, 0};
    struct PfDspSimpleOut out = {0, 0};
    size_t outSize = sizeof out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_FREE, NULL, 0, &in,
                                                 sizeof in, NULL, NULL, &out, &outSize);
    const int rc = krErr(kr);
    if (rc && traceEnabled()) fprintf(stderr, "fastrpc-user: FREE(handle %d) failed: kr=0x%x errno=%d\n", handle, kr, rc);
    return rc;
}

static int tMap(PfTransport *t, int32_t handle, void **addr, uint64_t *bytes) {
    mach_vm_address_t address = 0;
    mach_vm_size_t len = 0;
    const kern_return_t kr = IOConnectMapMemory64((io_connect_t)t->ctx, (uint32_t)handle, mach_task_self(),
                                                  &address, &len, kIOMapAnywhere | kIOMapWriteCombineCache);
    const int rc = krErr(kr);
    if (rc) {
        if (traceEnabled()) fprintf(stderr, "fastrpc-user: MAP(handle %d) failed: kr=0x%x errno=%d\n", handle, kr, rc);
        return rc;
    }
    *addr = (void *)(uintptr_t)address;
    *bytes = (uint64_t)len;
    return 0;
}

static int tUnmap(PfTransport *t, int32_t handle, void *addr, uint64_t bytes) {
    const kern_return_t kr = IOConnectUnmapMemory64((io_connect_t)t->ctx, (uint32_t)handle,
                                                    mach_task_self(), (mach_vm_address_t)(uintptr_t)addr);
    const int rc = krErr(kr);
    if (rc && traceEnabled())
        fprintf(stderr, "fastrpc-user: UNMAP(handle %d, %llu bytes) failed: kr=0x%x errno=%d\n", handle,
                (unsigned long long)bytes, kr, rc);
    return rc;
}

static int tGetInfo(PfTransport *t, uint32_t attribute_id, uint32_t *capability) {
    const struct PfDspSimpleIn in = {attribute_id, 0};
    struct PfDspSimpleOut out = {0, 0};
    size_t outSize = sizeof out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_GET_INFO, NULL, 0, &in,
                                                 sizeof in, NULL, NULL, &out, &outSize);
    const int rc = krErr(kr);
    if (rc) return rc;
    if (outSize < sizeof out) return EINVAL;
    *capability = out.value;
    return 0;
}

static int tMemMap(PfTransport *t, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length,
                   uint64_t *vaddrout, int32_t *dspStatus) {
    const struct PfDspMemMapIn in = {handle, flags, offset, length};
    struct PfDspMemMapOut out = {0, 0, 0};
    size_t outSize = sizeof out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_MEM_MAP, NULL, 0, &in, sizeof in,
                                                 NULL, NULL, &out, &outSize);
    const int rc = krErr(kr);
    if (rc == EIO && outSize >= sizeof out && out.dsp) {
        if (traceEnabled())
            fprintf(stderr, "fastrpc-user: MEM_MAP(handle %d, flags %#x, %llu bytes) refused by the DSP: 0x%x\n",
                    handle, flags, (unsigned long long)length, (unsigned)out.dsp);
        *dspStatus = (int32_t)out.dsp;
    }
    if (rc) return rc;
    if (outSize < sizeof out) return EINVAL;
    *vaddrout = out.vaddrout;
    return 0;
}

static int tMemUnmap(PfTransport *t, int32_t handle, uint64_t vaddrout, uint64_t length, int32_t *dspStatus) {
    const struct PfDspMemUnmapIn in = {handle, 0, vaddrout, length};
    struct PfDspSimpleOut out = {0, 0};
    size_t outSize = sizeof out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_MEM_UNMAP, NULL, 0, &in, sizeof in,
                                                 NULL, NULL, &out, &outSize);
    const int rc = krErr(kr);
    if (rc == EIO && outSize >= sizeof out && out.value) *dspStatus = (int32_t)out.value;
    return rc;
}

static int tEndProcess(PfTransport *t) {
    struct PfDspSimpleOut out = {0, 0};
    size_t outSize = sizeof out;
    return krErr(IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_END_PROCESS, NULL, 0, NULL, 0, NULL, NULL, &out, &outSize));
}

/* One structure in, one out. A kernel without the selector answers ENOTTY. */
static int tCall(PfTransport *t, uint32_t selector, const void *in, size_t inSize, void *out, size_t outBytes) {
    size_t outSize = outBytes;
    const int rc = krErr(IOConnectCallMethod((io_connect_t)t->ctx, selector, NULL, 0, in, inSize, NULL, NULL, out, &outSize));
    return rc ? rc : outSize < outBytes ? EINVAL : 0;
}
static int tImportRead(PfTransport *t, const struct PfDspImportReadIn *in, struct PfDspImportReadOut *out) {
    return tCall(t, PF_UC_SEL_IMPORT_READ, in, sizeof *in, out, sizeof *out);
}
static int tImportRelease(PfTransport *t, int32_t import) {
    const struct PfDspFreeIn in = {import, 0};
    struct PfDspSimpleOut out = {0, 0};
    return tCall(t, PF_UC_SEL_IMPORT_RELEASE, &in, sizeof in, &out, sizeof out);
}
static int tWindowMap(PfTransport *t, const struct PfDspWindowMapIn *in, struct PfDspWindowMapOut *out) {
    return tCall(t, PF_UC_SEL_WINDOW_MAP, in, sizeof *in, out, sizeof *out);
}

static void tClose(PfTransport *t) {
    if (t->ctx) IOServiceClose((io_connect_t)t->ctx);
    t->ctx = 0;
}

PfTransport *pf_darwin_open(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoFastrpc"));
    if (!service) return NULL;
    io_connect_t connect = 0;
    const kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connect);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) return NULL;
    PfTransport *t = (PfTransport *)calloc(1, sizeof *t);
    if (!t) {
        IOServiceClose(connect);
        return NULL;
    }
    t->ctx = (uintptr_t)connect;
    t->invoke = tInvoke;
    t->alloc = tAlloc;
    t->free = tFree;
    t->map = tMap;
    t->unmap = tUnmap;
    t->get_info = tGetInfo;
    t->close = tClose;
    t->mem_map = tMemMap;
    t->mem_unmap = tMemUnmap;
    t->invoke_wait = tInvokeWait;
    t->end_process = tEndProcess;
    t->import_read = tImportRead;
    t->import_release = tImportRelease;
    t->window_map = tWindowMap;
    return t;
}
