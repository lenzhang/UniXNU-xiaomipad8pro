// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// rpcmem_darwin.c: the RPCMEM API on the PianoFastrpc user client (the NPU lane's S4 port of
// qualcomm/fastrpc's src/rpcmem_linux.c; see UPSTREAM). alloc = the ALLOC_DMA_BUFF selector + a
// IOConnectMapMemory64 of the DMA buffer (uncached both sides — the dma-heap/mmap pair of upstream);
// to_fd = the user client's buffer handle, the value an invoke arg's fd field carries. The heap id and
// the cached/uncached flags are accepted and ignored. DMA mappings use write combining.
#include "rpcmem.h"
#include "cdsprpc_darwin.h"
#include "transport.h"
#include <pthread.h>
#include <string.h>

#define PF_RPCMEM_SLOTS 128u
#define PF_RPCMEM_MAX_BYTES (8u * 1024u * 1024u)   /* the kernel's per-allocation ceiling */

struct PfRpcmemRec {
    void *buf;
    int32_t handle;
    uint64_t bytes;
    unsigned used;
};
static struct PfRpcmemRec gRec[PF_RPCMEM_SLOTS];
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;

static struct PfRpcmemRec *recOf(const void *buf) {
    for (unsigned i = 0; i < PF_RPCMEM_SLOTS; ++i)
        if (gRec[i].used && gRec[i].buf == buf) return &gRec[i];
    return NULL;
}

int pf_rpcmem_lookup(const void *buf, int32_t *handle, uint64_t *bytes) {
    pthread_mutex_lock(&gLock);
    const struct PfRpcmemRec *r = recOf(buf);
    if (r && handle) *handle = r->handle;
    if (r && bytes) *bytes = r->bytes;
    pthread_mutex_unlock(&gLock);
    return r ? 0 : -1;
}

/* The same registry by the user client's handle (rpcmem_to_fd's value): the number a DSP-side table knows the
 * buffer by once fastrpc_mmap registered it. */
int pf_rpcmem_by_handle(int32_t handle, uint64_t *bytes) {
    pthread_mutex_lock(&gLock);
    const struct PfRpcmemRec *r = NULL;
    for (unsigned i = 0; i < PF_RPCMEM_SLOTS; ++i)
        if (gRec[i].used && gRec[i].handle == handle) {r = &gRec[i]; break;}
    if (r && bytes) *bytes = r->bytes;
    pthread_mutex_unlock(&gLock);
    return r ? 0 : -1;
}

void rpcmem_init(void) {}
void rpcmem_deinit(void) {}

static void *allocInternal(int heapid, uint32_t flags, size_t size) {
    (void)flags;                          /* DMA mappings use write combining */
    if (heapid == RPCMEM_HEAP_ID_SECURE) return NULL;
    if (!size || size > PF_RPCMEM_MAX_BYTES) return NULL;
    PfTransport *t = pf_port_transport();
    if (!t || !t->alloc || !t->map) return NULL;
    int32_t handle = -1;
    if (t->alloc(t, (uint32_t)size, 0, &handle)) return NULL;
    void *addr = NULL;
    uint64_t bytes = 0;
    if (t->map(t, handle, &addr, &bytes)) {
        t->free(t, handle);
        return NULL;
    }
    pthread_mutex_lock(&gLock);
    struct PfRpcmemRec *slot = NULL;
    for (unsigned i = 0; i < PF_RPCMEM_SLOTS; ++i)
        if (!gRec[i].used) {slot = &gRec[i]; break;}
    if (!slot) {
        pthread_mutex_unlock(&gLock);
        t->unmap(t, handle, addr, bytes);
        t->free(t, handle);
        return NULL;
    }
    slot->buf = addr;
    slot->handle = handle;
    slot->bytes = bytes;
    slot->used = 1;
    pthread_mutex_unlock(&gLock);
    return addr;
}

void *rpcmem_alloc(int heapid, uint32_t flags, int size) {
    if (size <= 0) return NULL;
    return allocInternal(heapid, flags, (size_t)size);
}

void *rpcmem_alloc2(int heapid, uint32_t flags, size_t size) {
    return allocInternal(heapid, flags, size);
}

/* The reference library's internal entry (rpcmem_internal.h's), the one dspqueue allocates its process state and
 * queue buffers with: RPCMEM_HEAP_NOREG says "do not register it with every session", which on this port is the
 * only behaviour there is (a buffer is DSP-reachable from its mapping on, flags are accepted and ignored), and the
 * 4 KiB alignment the queue checks for is the mapping's. */
void *rpcmem_alloc_internal(int heapid, uint32_t flags, size_t size) {
    return allocInternal(heapid, flags, size);
}

void rpcmem_free(void *po) {
    if (!po) return;
    PfTransport *t = pf_port_transport();
    if (!t) return;
    pthread_mutex_lock(&gLock);
    struct PfRpcmemRec *r = recOf(po);
    if (r) {
        const int32_t handle = r->handle;
        const uint64_t bytes = r->bytes;
        memset(r, 0, sizeof *r);
        pthread_mutex_unlock(&gLock);
        if (t->unmap) t->unmap(t, handle, po, bytes);
        if (t->free) t->free(t, handle);
        return;
    }
    pthread_mutex_unlock(&gLock);         /* invalid buffers are ignored, upstream's rule */
}

int rpcmem_to_fd(void *po) {
    if (!po) return -1;
    int32_t handle = -1;
    pthread_mutex_lock(&gLock);
    const struct PfRpcmemRec *r = recOf(po);
    if (r) handle = r->handle;
    pthread_mutex_unlock(&gLock);
    return (int)handle;
}
