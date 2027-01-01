// Copyright (c) 2027, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// rpcmem_free_host.c: rpcmem_free over the real transport, with a kernel that refuses. An unmap or a free that fails is one line
// on stderr under PIANO_FASTRPC_TRACE=1, nothing without it, and a failed unmap does not keep the free back.
#include <IOKit/IOKitLib.h>

static kern_return_t gUnmapResult, gFreeResult;
static unsigned gUnmaps, gFrees;
static char gPages[4096];
static kern_return_t testCall(io_connect_t c, uint32_t selector, const uint64_t *s, uint32_t n, const void *in, size_t inSize,
                              uint64_t *so, uint32_t *sn, void *out, size_t *outSize);
static kern_return_t testMap(io_connect_t c, uint32_t type, task_port_t task, mach_vm_address_t *at, mach_vm_size_t *size, IOOptionBits o) {
    (void)c; (void)type; (void)task; (void)o;
    *at = (mach_vm_address_t)(uintptr_t)gPages;
    *size = sizeof gPages;
    return KERN_SUCCESS;
}
static kern_return_t testUnmap(io_connect_t c, uint32_t type, task_port_t task, mach_vm_address_t at) {
    (void)c; (void)task;
    ++gUnmaps;
    return type == 7 && at == (mach_vm_address_t)(uintptr_t)gPages ? gUnmapResult : kIOReturnInternalError;
}
#define IOConnectCallMethod testCall
#define IOConnectMapMemory64 testMap
#define IOConnectUnmapMemory64 testUnmap
#include "../src/transport_ioconnect.c"
#include "../src/rpcmem_darwin.c"
#include <sys/wait.h>
#include <unistd.h>

static kern_return_t testCall(io_connect_t c, uint32_t selector, const uint64_t *s, uint32_t n, const void *in, size_t inSize,
                              uint64_t *so, uint32_t *sn, void *out, size_t *outSize) {
    (void)c; (void)s; (void)n; (void)inSize; (void)so; (void)sn; (void)outSize;
    if (selector == PF_UC_SEL_ALLOC) {((struct PfDspAllocOut *)out)->fd = 7; return KERN_SUCCESS;}
    if (selector != PF_UC_SEL_FREE || ((const struct PfDspFreeIn *)in)->fd != 7) return kIOReturnInternalError;
    ++gFrees;
    return gFreeResult;
}
static PfTransport gReal = {.alloc = tAlloc, .free = tFree, .map = tMap, .unmap = tUnmap};
PfTransport *pf_port_transport(void) {return &gReal;}

static unsigned checks, failures;
#define CHECK(x) do {++checks; if (!(x)) {++failures; printf("FAIL line %d: %s\n", __LINE__, #x);}} while (0)

// What one rpcmem_free writes to stderr.
static const char *freeSays(kern_return_t unmapResult, kern_return_t freeResult) {
    static char text[512];
    gUnmapResult = unmapResult;
    gFreeResult = freeResult;
    gUnmaps = gFrees = 0;
    void *const buffer = rpcmem_alloc2(25, 0, sizeof gPages);
    CHECK(buffer == gPages);
    int ends[2];
    fflush(stderr);
    const int before = dup(2);
    if (pipe(ends) || before < 0 || dup2(ends[1], 2) < 0) abort();
    rpcmem_free(buffer);
    fflush(stderr);
    dup2(before, 2);
    close(before);
    close(ends[1]);
    const ssize_t got = read(ends[0], text, sizeof text - 1);
    close(ends[0]);
    text[got > 0 ? got : 0] = 0;
    CHECK(gUnmaps == 1 && gFrees == 1 && rpcmem_to_fd(buffer) == -1);
    return text;
}

int main(void) {
    const pid_t child = fork();              // the library reads the variable once: each setting has its own process
    if (child < 0) return 1;
    setenv("PIANO_FASTRPC_TRACE", child ? "1" : "0", 1);
    const char *const unmap = child ? "fastrpc-user: UNMAP(handle 7, 4096 bytes) failed: kr=0xe00002c2 errno=22\n" : "";
    const char *const release = child ? "fastrpc-user: FREE(handle 7) failed: kr=0xe00002d5 errno=16\n" : "";
    CHECK(!strcmp(freeSays(0, 0), ""));
    CHECK(!strcmp(freeSays(kIOReturnBadArgument, 0), unmap));
    CHECK(!strcmp(freeSays(0, kIOReturnBusy), release));
    char both[256];
    snprintf(both, sizeof both, "%s%s", unmap, release);
    CHECK(!strcmp(freeSays(kIOReturnBadArgument, kIOReturnBusy), both));
    if (!child) {fflush(stdout); _exit(failures != 0);}
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && !status);
    printf("rpcmem free tests: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
