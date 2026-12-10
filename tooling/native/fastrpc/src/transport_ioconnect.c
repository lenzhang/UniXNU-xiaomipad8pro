// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// transport_ioconnect.c: the real transport — the file this port replaces upstream's ioctl wrapper with
// (the NPU lane's S4; see UPSTREAM). IOServiceOpen on the PianoFastrpc driver, one IOConnectCallMethod per
// user-client selector, the pool buffers through IOConnectMapMemory64 (uncached: kIOMapWriteCombineCache, the
// clientMemoryForType contract). Error mapping: IOReturn → errno (kIOReturnError answers EIO; the DSP's
// retval only travels on success — the kernel ABI's small-positive/remote split).
#include "cdsprpc_darwin.h"
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <sys/errno.h>

static int krErr(kern_return_t kr) {
    switch (kr) {
    case KERN_SUCCESS: return 0;
    case kIOReturnBadArgument: return EINVAL;
    case kIOReturnTimeout: return ETIMEDOUT;
    case kIOReturnUnsupported: return ENOTTY;
    default: return EIO;
    }
}

static int tInvoke(PfTransport *t, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    size_t outSize = sizeof *out;
    const kern_return_t kr = IOConnectCallMethod((io_connect_t)t->ctx, PF_UC_SEL_INVOKE, NULL, 0, in,
                                                 sizeof *in, NULL, NULL, out, &outSize);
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
    if (rc) return rc;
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
    return krErr(kr);
}

static int tMap(PfTransport *t, int32_t handle, void **addr, uint64_t *bytes) {
    mach_vm_address_t address = 0;
    mach_vm_size_t len = 0;
    const kern_return_t kr = IOConnectMapMemory64((io_connect_t)t->ctx, (uint32_t)handle, mach_task_self(),
                                                  &address, &len, kIOMapAnywhere | kIOMapWriteCombineCache);
    const int rc = krErr(kr);
    if (rc) return rc;
    *addr = (void *)(uintptr_t)address;
    *bytes = (uint64_t)len;
    return 0;
}

static int tUnmap(PfTransport *t, int32_t handle, void *addr, uint64_t bytes) {
    (void)bytes;
    const kern_return_t kr = IOConnectUnmapMemory64((io_connect_t)t->ctx, (uint32_t)handle,
                                                    mach_task_self(), (mach_vm_address_t)(uintptr_t)addr);
    return krErr(kr);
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
    PfTransport *t = (PfTransport *)malloc(sizeof *t);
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
    return t;
}
