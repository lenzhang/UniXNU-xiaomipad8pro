// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The libcdsprpc port's host tests (the NPU lane's S4): a fake user client (the PfTransport ops backed by
// malloc) standing in for PianoFastrpc, and inside it a fake shell that answers the wire — the remotectl
// open/close (the well-known handle 0's primIn/primROut layouts), fastrpc_shell_unsigned_3's mod_table
// rules (parse_uri's _modver check, the file slot, the handle_invoke open/invoke/close), the calculator
// skel itself (tests/calculator_skel.c built for the host: add as method 2, two inline ints, one inline
// output), and the mapped-buffer echoes. Pinned: the remotectl wire shapes
// byte-exact, the invoke staging (fd/attr/length per arg, the sc), the retval mapping (the DSP's retval as
// data, transport errnos positive), rpcmem's alloc/map/free/to_fd registry, and the error paths (the
// driver absent, the load error, the oversize/secure allocations, the handle scalars, the bad lengths).
// The dspqueue step's kernel surface rides the same fake: the mem_map / mem_unmap selectors (a buffer
// registered with the DSP under its handle number: fastrpc_mmap, fastrpc_munmap and the queue packet paths'
// lookups through fastrpc_buffer_ref), the session controls the backend's session init makes (GET_URI,
// the effective domain, the unsigned-module switch), the capability query, and the invoke's wait form.
// The queue itself is tests/dspqueue_host.cpp's (a fake DSP answering the queue's own RPCs).
#include "../include/remote.h"
#include "../include/rpcmem.h"
#include "../include/cdsprpc_darwin.h"
#include "../include/AEEStdErr.h"
#include "../include/fastrpc_import.h"
#include "../src/transport.h"
#include "../../piano-fastrpc-hello/hello_module.h"
#include "calculator_skel.h"
#include "../llama-shim/htp_iface/htp_iface.h"
// the dspqueue port's tests (tests/dspqueue_host.cpp): a fake DSP behind the fake user client
void dspqueue_host_tests();
extern unsigned dspqueue_host_checks, dspqueue_host_failures;
#include <errno.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <functional>
#include <utility>
#include <vector>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
#define CHECK_EQ(a, b) do { const unsigned long long va_ = (unsigned long long)(unsigned)(a), vb_ = (unsigned long long)(unsigned)(b); \
    ++checks; if (va_ != vb_) { ++failures; printf("FAIL line %d: %s == %s (%#llx != %#llx)\n", __LINE__, #a, #b, va_, vb_); } } while (0)
#define CHECK_S(a, b) do { const long long va_ = (long long)(a), vb_ = (long long)(b); \
    ++checks; if (va_ != vb_) { ++failures; printf("FAIL line %d: %s == %s (%lld != %lld)\n", __LINE__, #a, #b, va_, vb_); } } while (0)

// ---- the fake user client ----
// The fake stands for PianoFastrpc + the DSP shell: the remotectl invokes are answered by the shell's
// rules, the calculator handle's invoke executes add, the mapped args read/write the fake buffers. The
// outputs travel exactly like the kernel's: the fake writes the output args' bytes and the retval; the
// port's staging (what the kernel would receive) is recorded for the assertions.
// The shell's mod_table_open (fastrpc_shell_unsigned_3 0x6bad8..0x6baf8): a file:/// URI's path is
// dlopened as given, any other name X as "lib" X "_skel.so". The fake's libdir holds the calculator only.
static void fakeModTable(const char *name, char *file, size_t bytes) {
    if (!strncmp(name, "file:///", 8)) {
        const char *q = strchr(name + 8, '?');
        const size_t n = q ? (size_t)(q - (name + 8)) : strlen(name + 8);
        snprintf(file, bytes, "%.*s", (int)n, name + 8);
        return;
    }
    snprintf(file, bytes, "lib%s_skel.so", name);
}

// The calculator's qaic-stub URI (hello_module.h's pf_hello_uri): the name every dynamic open here sends.
#define CALC_URI "file:///libcalculator_skel.so?calculator_skel_handle_invoke&_modver=1.0"
// What pad1 m194 sent (pf_hello_uri before _modver): the shell refuses it at parse_uri.
#define CALC_URI_M194 "file:///libcalculator_skel.so?calculator_skel_invoke"
// The shell's PD exit status (uprocess+0x38 set): what the process's pending calls get when it ends.
#define PD_EXITED ((int)0x8000040du)
// The shell's own codes, DSP-shaped (DSP_AEE_EOFFSET 0x80000400 + the AEE error), as they travel back.
#define DSP_EVERSIONNOTSUPPORT ((int)0x80000404u)   // parse_uri: a file:// URI without _modver=1.0 (0x6f9e0)
#define DSP_EUNABLETOLOAD ((int)0x80000406u)        // dlopen found no such file
#define DSP_ENOENTRY ((int)0x80000442u)             // mod_table_open: both dlsym slots NULL (0x6c2f4)
#define DSP_EUNSUPPORTED ((int)0x80000414u)

// fastrpc_shell_unsigned_3's parse_uri, for the parts the fake needs: "file:///<path>?<symbol>&_modver=<v>".
// The _modver check is the shell's: a length > 0 and std_strncmp(v, "1.0", length) == 0 (0x6f9c4..0x6f9dc).
struct FakeUri {
    char path[160], symbol[96];
    bool modverOk;
};

static void fakeParseUri(const char *name, FakeUri *u) {
    memset(u, 0, sizeof *u);
    const char *p = name + 8;                               // after "file:///"
    const char *q = strchr(p, '?');
    snprintf(u->path, sizeof u->path, "%.*s", (int)(q ? q - p : (ptrdiff_t)strlen(p)), p);
    if (!q) return;
    for (const char *t = q + 1; *t;) {
        const char *e = strchr(t, '&');
        const size_t n = e ? (size_t)(e - t) : strlen(t);
        if (n > 8 && !strncmp(t, "_modver=", 8)) {
            const size_t v = n - 8;
            u->modverOk = v > 0 && !strncmp(t + 8, "1.0", v);
        } else if (n && !u->symbol[0] && !memchr(t, '=', n)) {
            snprintf(u->symbol, sizeof u->symbol, "%.*s", (int)n, t);
        }
        if (!e) break;
        t = e + 1;
    }
}

static struct {
    struct PfDspInvokeIn lastIn;
    unsigned missingOpens, versionRefusals;
    // The open module (apps handle 21): plain skel_invoke (mod+0x4) or handle_invoke (mod+0x8) with the
    // skel's 64-bit handle (mod+0x38).
    bool handleInvoke;
    uint64_t skelHandle;
    unsigned skelOpens, skelCloses, skelInvokes;
    uint64_t lastClosedSkelHandle;
    // The shell's mod_table: the open's URI file slot (parse_uri, mod+0x44) is set only for a "file://"
    // name. mod_table_close hands that slot to hprt_get_leaked_blocks around the dlclose, which asserts
    // libname != NULL (0x4ec68) and raises a PD exception: a bare-name dynamic module kills the PD at close.
    bool openedWithoutFileSlot;
    bool pdExited;                              // the process is dead, and its client has not ended it yet
    unsigned pdExits, processEnds;
    bool oldKernel;                             // a kernel from before W-081: ten selectors, no END_PROCESS
    unsigned endProcessRefusals;
    uint32_t registered;                        // the MEM_MAP registrations of the process, a bit per handle
    unsigned invokeCalls, allocCalls, freeCalls, mapCalls, unmapCalls, infoCalls, closeCalls;
    bool noMemory;
    unsigned memMapCalls, memUnmapCalls, waitInvokeCalls;
    int32_t lastMapFd, lastUnmapFd;             // the MEM_MAP / MEM_UNMAP selectors' arguments
    uint32_t lastMapFlags, lastAllocFlags;
    uint64_t lastMapLength, lastUnmapVaddr, lastWaitTimeoutMs;
    int32_t memMapRefuse;                       // nonzero: the fake shell's status for the next MEM_MAP
    int nextTransportError;
    int32_t nextDspStatus;
    const char *dlerror;                        // the loader's text beside a refused open or close, dlerrorBytes of it
    size_t dlerrorBytes;
    int32_t closeRefuse;
    int32_t nextHandle;                 // the fake pool's handle space, from 1
    struct { void *mem; uint64_t bytes; unsigned used; } buf[16];
} gFake;

// The shell's mod_table_open for the fake's libdir (libcalculator_skel.so only); 0 or the DSP's code. The
// fake has one module slot (apps handle 21): only a successful open replaces it.
static int fakeModTableOpen(const char *name) {
    char file[160], symbol[96];
    bool fileSlot = false, handleInvoke = false;
    if (!strncmp(name, "file:///", 8)) {
        FakeUri u;
        fakeParseUri(name, &u);
        if (!u.modverOk) {                     // 0x6f9c4..0x6f9e0: refused before anything loads
            ++gFake.versionRefusals;
            return DSP_EVERSIONNOTSUPPORT;
        }
        snprintf(file, sizeof file, "%s", u.path);
        snprintf(symbol, sizeof symbol, "%s", u.symbol);
        fileSlot = true;
        handleInvoke = true;                   // _modver=1.0: the symbol goes to mod+0x8 (0x6c254)
    } else {
        fakeModTable(name, file, sizeof file);
        snprintf(symbol, sizeof symbol, "%s_skel_invoke", name);
    }
    if (strcmp(file, "libcalculator_skel.so")) {
        ++gFake.missingOpens;                  // the DSP's load error: dlopen found no such file
        return DSP_EUNABLETOLOAD;
    }
    const bool isHandleInvoke = !strcmp(symbol, "calculator_skel_handle_invoke");
    const bool isInvoke = !strcmp(symbol, "calculator_skel_invoke");
    if (!isHandleInvoke && !isInvoke) return DSP_ENOENTRY;
    if (handleInvoke) {
        // 0x6fbe4..0x6fc38: handle_invoke(0, 0x20001, {&len, 4}, {name, len}, out h64), h64 kept on 0.
        uint32_t len = (uint32_t)strlen(name) + 1;
        CalculatorArg pra[3];
        pra[0].buf.pv = &len; pra[0].buf.len = sizeof len;
        pra[1].buf.pv = (void *)name; pra[1].buf.len = len;
        pra[2].handle = 0;
        // The plain entry under _modver=1.0 is the Hexagon ABI mismatch: its (sc = r0, args = r1) are the
        // low and high words of h = 0, so it sees sc 0 and no args.
        const int rc = isHandleInvoke ? calculator_skel_handle_invoke(0, CALCULATOR_SC_OPEN, pra)
                                      : calculator_skel_invoke(0, nullptr);
        if (rc) return rc;
        ++gFake.skelOpens;
        gFake.skelHandle = pra[2].handle;
    } else if (!isInvoke) {
        return DSP_ENOENTRY;
    } else {
        gFake.skelHandle = 0;
    }
    gFake.handleInvoke = handleInvoke;
    gFake.openedWithoutFileSlot = !fileSlot;
    return 0;
}

static std::function<void()> gDuringOpen;       // what another thread does while the DSP opens a module
static int fakeInvoke(PfTransport *, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    gFake.lastIn = *in;
    ++gFake.invokeCalls;
    const uint32_t sc = in->sc;
    memset(out, 0, sizeof *out);
    if (gFake.pdExited) return ECONNRESET;     // the kernel's answer until the client ends the dead process
    if (gFake.nextTransportError || gFake.nextDspStatus) {
        const int error = gFake.nextTransportError;
        out->retval = gFake.nextDspStatus;
        gFake.nextTransportError = 0;
        gFake.nextDspStatus = 0;
        return error;
    }
    if (in->handle == 0 && REMOTE_SCALARS_METHOD(sc) == 0 &&
        REMOTE_SCALARS_INBUFS(sc) == 2 && REMOTE_SCALARS_OUTBUFS(sc) == 2) {   // remotectl open
        char name[128];
        memset(name, 0, sizeof name);
        const uint32_t inLen = *(const uint32_t *)(uintptr_t)in->args[0].ptr;
        CHECK(inLen == in->args[1].length);            // primIn[0]: the NUL-inclusive length
        CHECK_EQ(in->args[1].attr, 0);
        CHECK_EQ(in->args[2].attr, 1);
        CHECK_EQ(in->args[3].attr, 1);
        CHECK_EQ(*(const uint32_t *)((uintptr_t)in->args[0].ptr + 4), 255);   // primIn[1]: dlerrorLen
        CHECK_EQ(in->args[3].length, 255);
        memcpy(name, (const void *)(uintptr_t)in->args[1].ptr, in->args[1].length < 128 ? in->args[1].length : 127);
        uint32_t primROut[2] = {0, 0};
        if (gDuringOpen) std::exchange(gDuringOpen, nullptr)();
        primROut[1] = (uint32_t)fakeModTableOpen(name);
        if (!primROut[1]) primROut[0] = 21;
        else if (gFake.dlerror) memcpy((void *)(uintptr_t)in->args[3].ptr, gFake.dlerror, gFake.dlerrorBytes);
        memcpy((void *)(uintptr_t)in->args[2].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle == 0 && REMOTE_SCALARS_METHOD(sc) == 1 &&
        REMOTE_SCALARS_INBUFS(sc) == 1 && REMOTE_SCALARS_OUTBUFS(sc) == 2) {   // remotectl close
        CHECK_EQ(*(const uint32_t *)(uintptr_t)in->args[0].ptr, 21);   // primIn[0]: the handle
        CHECK_EQ(*((const uint32_t *)(uintptr_t)in->args[0].ptr + 1), 255);   // primIn[1]: dlerrorLen
        if (gFake.openedWithoutFileSlot) {      // Assertion libname failed -> qurt_exception_raise_nonfatal
            gFake.pdExited = true;
            ++gFake.pdExits;
            out->retval = PD_EXITED;
            return 0;
        }
        if (gFake.handleInvoke && gFake.skelHandle) {   // 0x6d670..0x6d680 -> 0x6e654: the skel's close
            CalculatorArg pra[1];
            pra[0].handle = gFake.skelHandle;
            CHECK_S(calculator_skel_handle_invoke(0, CALCULATOR_SC_CLOSE, pra), 0);   // ignored by the shell
            gFake.lastClosedSkelHandle = gFake.skelHandle;
            ++gFake.skelCloses;
        }
        gFake.handleInvoke = false;
        gFake.skelHandle = 0;
        uint32_t primROut[1] = {(uint32_t)gFake.closeRefuse};
        if (gFake.closeRefuse && gFake.dlerror) memcpy((void *)(uintptr_t)in->args[2].ptr, gFake.dlerror, gFake.dlerrorBytes);
        memcpy((void *)(uintptr_t)in->args[1].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle == 21 && REMOTE_SCALARS_METHOD(sc) == 1 && REMOTE_SCALARS_INHANDLES(sc) == 0 &&
        REMOTE_SCALARS_INBUFS(sc) + REMOTE_SCALARS_OUTBUFS(sc) == 1) {
        // The fake's own echo through a mapped buffer (a stand-in for a module reading a DMA buffer),
        // answered before the skel: the calculator has no such method.
        const int32_t fd = in->args[0].fd;
        CHECK(fd > 0);
        if (fd > 0 && fd <= 16 && gFake.buf[fd - 1].used) {
            const uint64_t len = in->args[0].length;
            unsigned *mem = (unsigned *)gFake.buf[fd - 1].mem;
            mem[0] = mem[1] + (unsigned)len;           // answers from the buffer's own bytes
        }
        return 0;
    }
    if (in->handle == 21) {                    // mod_table_invoke (0x6d0d4..0x6d0f0): the skel, sc unchanged
        CalculatorArg pra[32];
        memset(pra, 0, sizeof pra);
        for (unsigned i = 0; i < in->n && i < 32; ++i) {
            CHECK_EQ(in->args[i].fd, 0);       // the calculator's args travel inline
            pra[i].buf.pv = (void *)(uintptr_t)in->args[i].ptr;
            pra[i].buf.len = (size_t)in->args[i].length;
        }
        ++gFake.skelInvokes;
        out->retval = gFake.handleInvoke ? calculator_skel_handle_invoke(gFake.skelHandle, sc, pra)
                                         : calculator_skel_invoke(sc, pra);
        return 0;
    }
    out->retval = DSP_EUNSUPPORTED;
    return 0;
}

static int fakeAlloc(PfTransport *, uint32_t bytes, uint32_t flags, int32_t *handle) {
    ++gFake.allocCalls;
    gFake.lastAllocFlags = flags;
    if (!bytes) return EINVAL;
    if (gFake.noMemory) return ENOMEM;
    for (unsigned i = 0; i < 16; ++i)
        if (!gFake.buf[i].used) {
            // Model a large zeroed mapping without wiring or touching all its pages on the host.
            void *mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (mem == MAP_FAILED) return ENOMEM;
            gFake.buf[i].mem = mem;
            gFake.buf[i].bytes = bytes;
            gFake.buf[i].used = 1;
            *handle = (int32_t)(i + 1);
            ++gFake.nextHandle;
            return 0;
        }
    return ENOMEM;
}

static int fakeFree(PfTransport *, int32_t handle) {
    ++gFake.freeCalls;
    if (handle <= 0 || handle > 16 || !gFake.buf[handle - 1].used) return EINVAL;
    munmap(gFake.buf[handle - 1].mem, gFake.buf[handle - 1].bytes);
    gFake.buf[handle - 1] = {nullptr, 0, 0};
    return 0;
}

static int fakeMap(PfTransport *, int32_t handle, void **addr, uint64_t *bytes) {
    ++gFake.mapCalls;
    if (handle <= 0 || handle > 16 || !gFake.buf[handle - 1].used) return EINVAL;
    *addr = gFake.buf[handle - 1].mem;
    *bytes = gFake.buf[handle - 1].bytes;
    return 0;
}

static int fakeUnmap(PfTransport *, int32_t handle, void *addr, uint64_t bytes) {
    ++gFake.unmapCalls;
    if (handle <= 0 || handle > 16 || !gFake.buf[handle - 1].used) return EINVAL;
    if (addr != gFake.buf[handle - 1].mem || bytes != gFake.buf[handle - 1].bytes) return EINVAL;
    return 0;
}

static int fakeGetInfo(PfTransport *, uint32_t attribute_id, uint32_t *capability) {
    ++gFake.infoCalls;
    if (attribute_id >= 256) return EINVAL;
    *capability = attribute_id == ARCH_VER ? 0x400079 : 0x12345678;
    return 0;
}

// The kernel's MEM_MAP selector over a fake pool buffer: the span must lie inside the buffer, and the DSP's
// answer is a 64-bit address of its own (bits above 31 set: the shell's tables hold more than 32 bits).
static uint64_t fakeDspVaddr(int32_t handle) {return 0x100000000ull + (uint64_t)handle * 0x100000ull;}
static int fakeMemMap(PfTransport *, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length,
                      uint64_t *vaddrout, int32_t *dspStatus) {
    ++gFake.memMapCalls;
    if (handle <= 0 || handle > 16 || !gFake.buf[handle - 1].used) return EINVAL;
    if (!length || offset > gFake.buf[handle - 1].bytes || length > gFake.buf[handle - 1].bytes - offset) return EINVAL;
    gFake.lastMapFd = handle;
    gFake.lastMapFlags = flags;
    gFake.lastMapLength = length;
    if (gFake.memMapRefuse) {
        *dspStatus = gFake.memMapRefuse;
        gFake.memMapRefuse = 0;
        return EIO;
    }
    if (gFake.pdExited) return ECONNRESET;
    CHECK(!(gFake.registered & 1u << handle));
    gFake.registered |= 1u << handle;
    *vaddrout = fakeDspVaddr(handle);
    return 0;
}
static int fakeMemUnmap(PfTransport *, int32_t handle, uint64_t vaddrout, uint64_t length, int32_t *) {
    ++gFake.memUnmapCalls;
    if (gFake.nextTransportError) {
        const int error = gFake.nextTransportError;
        gFake.nextTransportError = 0;
        return error;
    }
    if (handle <= 0 || handle > 16 || !gFake.buf[handle - 1].used) return EINVAL;
    if (gFake.pdExited) return ECONNRESET;
    if (vaddrout != fakeDspVaddr(handle) || length != gFake.buf[handle - 1].bytes) return EINVAL;
    if (!(gFake.registered & 1u << handle)) return EINVAL;
    gFake.registered &= ~(1u << handle);
    gFake.lastUnmapFd = handle;
    gFake.lastUnmapVaddr = vaddrout;
    return 0;
}
static int fakeWaitInvoke(PfTransport *t, const struct PfDspInvokeIn *in, uint32_t timeout_ms, struct PfDspInvokeOut *out) {
    ++gFake.waitInvokeCalls;
    gFake.lastWaitTimeoutMs = timeout_ms;
    return fakeInvoke(t, in, out);
}

// The kernel's END_PROCESS: the module, the registrations and the dead state go, the client and its buffers stay.
static int fakeEndProcess(PfTransport *) {
    // An old kernel's dispatcher answers selector 10 kIOReturnUnsupported, which the transport reads as ENOTTY.
    if (gFake.oldKernel) {++gFake.endProcessRefusals; return ENOTTY;}
    ++gFake.processEnds;
    gFake.pdExited = gFake.openedWithoutFileSlot = gFake.handleInvoke = false;
    gFake.skelHandle = 0;
    gFake.registered = 0;
    return 0;
}

// Read-only imports: the kernel's checks as far as the library must pass them on. A window is a buffer handle, 15 or 16 here.
static struct {struct PfDspImportReadIn in; int live; int refuse;} gImport;
static int fakeImportRead(PfTransport *, const struct PfDspImportReadIn *in, struct PfDspImportReadOut *out) {
    if (gImport.refuse) return gImport.refuse;
    gImport.in = *in;
    gImport.live = 1;
    *out = {0x10000, 7, 9, 0};
    return 0;
}
static int fakeImportRelease(PfTransport *, int32_t import) {
    if (import != 0x10000 || !gImport.live) return EINVAL;
    if (gFake.buf[14].used || gFake.buf[15].used) return EBUSY;
    gImport.live = 0;
    return 0;
}
static int fakeWindowMap(PfTransport *, const struct PfDspWindowMapIn *in, struct PfDspWindowMapOut *out) {
    if (in->import != 0x10000 || in->flags || in->offset > gImport.in.bytes || in->length > gImport.in.bytes - in->offset) return EINVAL;
    const int i = gFake.buf[14].used ? 15 : 14;
    if (gFake.buf[i].used) return ENOSPC;
    gFake.buf[i].mem = mmap(nullptr, in->length, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    gFake.buf[i].bytes = in->length;
    gFake.buf[i].used = 1;
    *out = {i + 1, 0, 0x140000000ull + in->offset};
    return 0;
}

static void fakeClose(PfTransport *) {++gFake.closeCalls;}

static PfTransport gFakeTransport;    // the fake with every op (makeFake fills it)

static PfTransport makeFake() {
    memset(&gFake, 0, sizeof gFake);
    gFakeTransport = {0, fakeInvoke, fakeAlloc, fakeFree, fakeMap, fakeUnmap, fakeGetInfo, fakeClose, fakeMemMap,
                      fakeMemUnmap, fakeWaitInvoke, fakeEndProcess, fakeImportRead, fakeImportRelease, fakeWindowMap};
    return gFakeTransport;
}

// ---- the sections ----

static void absent_driver(void)
{
    // Nothing set and nothing openable yet: pthread_once runs pf_darwin_open once (no PianoFastrpc on the
    // host) and caches NULL; the calls answer the connection-refused code.
    char name[64] = "calculator";
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(name, &h), AEE_ECONNREFUSED);
    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = 4;
    pra[1].buf.pv = &b; pra[1].buf.nLen = 4;
    pra[2].buf.pv = &c; pra[2].buf.nLen = 4;
    CHECK_S(remote_handle_invoke(21, REMOTE_SCALARS_MAKE(0, 2, 1), pra), AEE_ECONNREFUSED);
    void *p = rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    CHECK(!p);
}

static void open_close(void)
{
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    CHECK_EQ(h, 21);
    CHECK_EQ(gFake.invokeCalls, 1);
    // the open's wire, byte-exact: primIn {namelen incl NUL, 255}, the name's bytes, the outputs marked
    CHECK_EQ(gFake.lastIn.handle, 0);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 0, 2, 2, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 4);
    CHECK_S(gFake.lastIn.args[0].length, 8);
    CHECK_S(gFake.lastIn.args[1].length, strlen(CALC_URI) + 1);
    CHECK(!memcmp((const void *)(uintptr_t)gFake.lastIn.args[1].ptr, CALC_URI, strlen(CALC_URI) + 1));
    CHECK_EQ(gFake.lastIn.args[2].length, 8);
    CHECK_EQ(gFake.lastIn.args[3].length, 255);
    // the load error travels as the DSP's code, the handle stays untouched
    h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("libmissing.so", &h), DSP_EUNABLETOLOAD);
    CHECK_EQ(h, INVALID_HANDLE);
    // the client-side guards
    CHECK_S(remote_handle_open(nullptr, &h), AEE_EBADPARM);
    CHECK_S(remote_handle_open("calculator", nullptr), AEE_EBADPARM);
    CHECK_S(remote_handle_open("'geteventfd", &h), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle_open("'createstaticpd:audiopd", &h), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle64_open("calculator", nullptr), AEE_EBADPARM);
    // the close's wire
    CHECK_S(remote_handle_close(21), 0);
    CHECK_EQ(gFake.skelCloses, 1);             // the shell's handle close reached the skel
    CHECK(gFake.lastClosedSkelHandle == CALCULATOR_SKEL_HANDLE);
    CHECK_EQ(gFake.lastIn.handle, 0);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 1, 1, 2, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 3);
    CHECK_EQ(gFake.lastIn.args[0].length, 8);
    CHECK_S(remote_handle_close(INVALID_HANDLE), AEE_EINVHANDLE);
}

// The loader's text beside a refused open or close: kept for the caller, bounded, printable, gone after the next good one.
static void load_error_text(void)
{
    remote_handle h = INVALID_HANDLE;
    gFake.dlerror = "bad elf magic in libmissing.so";
    gFake.dlerrorBytes = strlen(gFake.dlerror) + 1;
    CHECK_S(remote_handle_open("libmissing.so", &h), DSP_EUNABLETOLOAD);
    CHECK(!strcmp(pf_remote_dlerror(), "bad elf magic in libmissing.so"));
    // a good open and its close leave no text behind
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    CHECK_EQ(strlen(pf_remote_dlerror()), 0);
    CHECK_S(remote_handle_open("libmissing.so", &h), DSP_EUNABLETOLOAD);
    CHECK_S(remote_handle_close(21), 0);
    CHECK_EQ(strlen(pf_remote_dlerror()), 0);
    // 255 bytes without a NUL, some of them not printable
    char full[255];
    memset(full, 'x', sizeof full);
    full[0] = '\n'; full[1] = (char)0xff; full[2] = 0x7f; full[3] = 0x1b;
    gFake.dlerror = full;
    gFake.dlerrorBytes = sizeof full;
    CHECK_S(remote_handle_open("libmissing.so", &h), DSP_EUNABLETOLOAD);
    CHECK_EQ(strlen(pf_remote_dlerror()), 255);
    CHECK(!strncmp(pf_remote_dlerror(), "????xxxx", 8));
    // a transport error is no loader error: no text of an earlier call may stand beside it
    gFake.nextTransportError = ETIMEDOUT;
    CHECK(remote_handle_open(CALC_URI, &h) != 0);
    CHECK_EQ(strlen(pf_remote_dlerror()), 0);
    // the close's text
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    gFake.dlerror = "close refused";
    gFake.dlerrorBytes = strlen(gFake.dlerror) + 1;
    gFake.closeRefuse = DSP_EUNABLETOLOAD;
    CHECK_S(remote_handle_close(21), DSP_EUNABLETOLOAD);
    CHECK(!strcmp(pf_remote_dlerror(), "close refused"));
    gFake.closeRefuse = 0;
    gFake.dlerror = nullptr;
    CHECK_S(remote_handle_open("libmissing.so", &h), DSP_EUNABLETOLOAD);
    CHECK_EQ(strlen(pf_remote_dlerror()), 0);        // refused without a text
}

// The hello's module argument (hello_module.h): pad1 m180 ran the CLI's old default "libcalculator.so",
// which the shell turned into liblibcalculator.so_skel.so (reverse method 36, in 110, result 1).
static void hello_module(void)
{
    char m[32];
    CHECK_S(pf_hello_module(nullptr, m, sizeof m), 0);
    CHECK(!strcmp(m, "calculator"));
    CHECK_S(pf_hello_module("", m, sizeof m), 0);
    CHECK(!strcmp(m, "calculator"));
    CHECK_S(pf_hello_module("libcalculator.so", m, sizeof m), 0);
    CHECK(!strcmp(m, "calculator"));
    CHECK_S(pf_hello_module("libcalculator_skel.so", m, sizeof m), 0);
    CHECK(!strcmp(m, "calculator"));
    CHECK_S(pf_hello_module("calculator", m, sizeof m), 0);
    CHECK(!strcmp(m, "calculator"));
    CHECK_S(pf_hello_module("lib.so", m, sizeof m), -1);          // nothing left of the name
    CHECK_S(pf_hello_module("lib_skel.so", m, sizeof m), -1);
    CHECK_S(pf_hello_module("libX.so", m, 1), -1);                // does not fit
    CHECK_S(pf_hello_module("libX.so", nullptr, 8), -1);
    CHECK_S(pf_hello_module("abcdefgh", m, 8), -1);               // 8 bytes + NUL > 8
    CHECK_S(pf_hello_module("abcdefg", m, 8), 0);
    char uri[96];
    CHECK_S(pf_hello_module("file:///libcalculator_skel.so?calculator_skel_invoke&_modver=1.0", uri, sizeof uri), 0);
    CHECK(!strcmp(uri, "file:///libcalculator_skel.so?calculator_skel_invoke&_modver=1.0"));
    CHECK_S(pf_hello_module("./libcalculator.so", m, sizeof m), 0);   // a path is left alone
    CHECK(!strcmp(m, "./libcalculator.so"));
    char file[64];
    fakeModTable("libcalculator.so", file, sizeof file);
    CHECK(!strcmp(file, "liblibcalculator.so_skel.so"));
    fakeModTable("calculator", file, sizeof file);
    CHECK(!strcmp(file, "libcalculator_skel.so"));
    fakeModTable("file:///libcalculator_skel.so?calculator_skel_invoke&_modver=1.0", file, sizeof file);
    CHECK(!strcmp(file, "libcalculator_skel.so"));
    // the open's name: the module's qaic-stub URI with _modver=1.0 (handle_invoke, mod+0x8)
    CHECK_S(pf_hello_uri("calculator", uri, sizeof uri), 0);
    CHECK(!strcmp(uri, CALC_URI));
    CHECK(!strcmp(uri + strlen(uri) - strlen("&_modver=1.0"), "&_modver=1.0"));
    CHECK_EQ(PF_HELLO_ADD_METHOD, 2);
    fakeModTable(uri, file, sizeof file);
    CHECK(!strcmp(file, "libcalculator_skel.so"));
    FakeUri u;
    fakeParseUri(uri, &u);
    CHECK(!strcmp(u.path, "libcalculator_skel.so"));
    CHECK(!strcmp(u.symbol, "calculator_skel_handle_invoke"));
    CHECK(u.modverOk);
    fakeParseUri(CALC_URI_M194, &u);
    CHECK(!u.modverOk);
    CHECK(!strcmp(u.symbol, "calculator_skel_invoke"));
    CHECK_S(pf_hello_uri("file:///libx_skel.so?x_skel_invoke", uri, sizeof uri), 0);   // a URI passes
    CHECK(!strcmp(uri, "file:///libx_skel.so?x_skel_invoke"));
    CHECK_S(pf_hello_uri("x", uri, 54), 0);                        // 53 bytes + NUL: fits exactly
    CHECK(!strcmp(uri, "file:///libx_skel.so?x_skel_handle_invoke&_modver=1.0"));
    CHECK_S(pf_hello_uri("x", uri, 53), -1);
    CHECK_S(pf_hello_uri("", uri, sizeof uri), -1);
    CHECK_S(pf_hello_uri(nullptr, uri, sizeof uri), -1);
    CHECK_S(pf_hello_uri("x", nullptr, 64), -1);
}

// pad1 m187/m193: the hello opened the bare name "calculator", added 2 + 3 = 5, and the close answered
// 0x8000040d with the PD gone (every later loop: driver absent). The fake shell models mod_table_close's
// NULL-libname assertion; the hello's _modver=1.0 URI opens, adds as method 2 and closes cleanly, 100 times,
// with the process alive and the skel's handle opened and closed by the shell each time.
static void close_keeps_process_alive(void)
{
    // the bug, modelled: the bare name's close kills the process
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("calculator", &h), 0);
    {
        int a = 2, b = 3, c = 0;                             // the plain skel_invoke still adds (m187)
        remote_arg pra[3];
        pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
        pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
        pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
        CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra), 0);
        CHECK_EQ(c, 5);
    }
    CHECK_S(remote_handle_close(h), PD_EXITED);
    CHECK_EQ(gFake.pdExits, 1);
    CHECK_EQ(gFake.processEnds, 1);                          // nothing was open in it any more: ended, the next open gets a new one
    // the fix: the hello's own path, open/add/close 100 times
    const unsigned opens = gFake.skelOpens, closes = gFake.skelCloses, invokes = gFake.skelInvokes;
    const unsigned missing = gFake.missingOpens, refused = gFake.versionRefusals;
    for (unsigned loop = 0; loop < 100; ++loop) {
        char m[32], uri[96];
        CHECK_S(pf_hello_module(nullptr, m, sizeof m), 0);
        CHECK_S(pf_hello_uri(m, uri, sizeof uri), 0);
        h = INVALID_HANDLE;
        CHECK_S(remote_handle_open(uri, &h), 0);
        CHECK_EQ(h, 21);
        CHECK(gFake.handleInvoke);
        CHECK(gFake.skelHandle == CALCULATOR_SKEL_HANDLE);
        int a = 2, b = 3, c = 0;
        remote_arg pra[3];
        pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
        pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
        pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
        CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(PF_HELLO_ADD_METHOD, 2, 1), pra), 0);
        CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKE(2, 2, 1));
        CHECK_EQ(c, 5);
        CHECK_S(remote_handle_close(h), 0);
        CHECK(gFake.lastClosedSkelHandle == CALCULATOR_SKEL_HANDLE);
    }
    CHECK_EQ(gFake.skelOpens - opens, 100u);
    CHECK_EQ(gFake.skelInvokes - invokes, 100u);
    CHECK_EQ(gFake.skelCloses - closes, 100u);
    CHECK_EQ(gFake.missingOpens, missing);
    CHECK_EQ(gFake.versionRefusals, refused);
    CHECK_EQ(gFake.pdExits, 1);
    CHECK(!gFake.pdExited);
    CHECK_EQ(gFake.processEnds, 1);                          // a 32-bit handle's close never ends it
}

// ---- the DSP process of the client: what ends it, and what an end takes along ----
static void process_ends(void)
{
    const unsigned ends = gFake.processEnds;
    const auto ended = [&] {return gFake.processEnds - ends;};
    remote_handle64 a = 0, b = 0;
    remote_handle narrow = INVALID_HANDLE;
    unsigned char *m = (unsigned char *)rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    const int fd = rpcmem_to_fd(m);
    // Two handles: the first close is the module's, the last one is the process's end. The registrations go with it.
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle64_open(CALC_URI, &b), 0);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, m, 0, 4096, FASTRPC_MAP_FD), 0);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fd, 1, nullptr, nullptr), 0);     // a packet's reference holds nothing up
    unsigned calls = gFake.invokeCalls;
    CHECK_S(remote_handle64_close(a), 0);
    CHECK_EQ(gFake.invokeCalls, calls + 1);
    CHECK_EQ(ended(), 0);
    CHECK(gFake.registered != 0);
    CHECK_S(remote_handle64_close(b), 0);
    CHECK_EQ(gFake.invokeCalls, calls + 1);              // no close goes to a process that ends anyway
    CHECK_EQ(ended(), 1);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, m, 4096), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, m, 0, 4096, FASTRPC_MAP_FD), 0);    // the buffer registers with the next one
    // A handle nobody opened, or closed before, is the DSP's to judge and ends nothing.
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle64_close(INVALID_HANDLE), AEE_EINVHANDLE);
    CHECK_S(remote_handle64_close(a), 0);
    CHECK_EQ(ended(), 2);
    calls = gFake.invokeCalls;
    CHECK_S(remote_handle64_close(a), 0);
    CHECK_EQ(gFake.invokeCalls, calls + 1);
    CHECK_EQ(ended(), 2);
    // An open 32-bit handle keeps the process, and its close does not end it (the reference's rule).
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle_open(CALC_URI, &narrow), 0);
    CHECK_S(remote_handle64_close(a), 0);
    CHECK_EQ(ended(), 2);
    CHECK_S(remote_handle_close(narrow), 0);
    CHECK_EQ(ended(), 2);
    // The process dies under open handles: every call says so, the last close ends it, and the next open is a new one's.
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle64_open(CALC_URI, &b), 0);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, m, 0, 4096, FASTRPC_MAP_FD), 0);
    gFake.pdExited = true;
    remote_arg none[1] = {};
    CHECK_S(remote_handle64_invoke(a, REMOTE_SCALARS_MAKE(2, 0, 0), none), AEE_ECONNRESET);
    CHECK_S(pf_invoke_wait(a, REMOTE_SCALARS_MAKE(2, 0, 0), none, 0), AEE_ECONNRESET);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fd, m, 4096), AEE_ECONNRESET);
    remote_handle64 c = 77;
    CHECK_S(remote_handle64_open(CALC_URI, &c), AEE_ECONNRESET);     // handles are left: they must learn it first
    CHECK_EQ(c, 77);
    CHECK_EQ(ended(), 2);
    CHECK_S(remote_handle64_close(a), AEE_ECONNRESET);
    CHECK_EQ(ended(), 2);
    CHECK_S(remote_handle64_close(b), 0);
    CHECK_EQ(ended(), 3);
    CHECK_S(remote_handle64_open(CALC_URI, &c), 0);
    // It dies with nothing open in it: the open that finds that out fails, the next one does not. Same after a 32-bit close.
    CHECK_S(remote_handle64_close(c), 0);
    gFake.pdExited = true;
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fd, m, 0, 4096, FASTRPC_MAP_FD), AEE_ECONNRESET);
    CHECK_S(remote_handle_open(CALC_URI, &narrow), AEE_ECONNRESET);
    CHECK_S(remote_handle_open(CALC_URI, &narrow), 0);
    gFake.pdExited = true;
    CHECK_S(remote_handle_close(narrow), AEE_ECONNRESET);
    CHECK_S(remote_handle_open(CALC_URI, &narrow), 0);
    CHECK_S(remote_handle_close(narrow), 0);
    CHECK_EQ(ended(), 6);
    // The last known handle is closed while another open is on its way: that one keeps the process.
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    gDuringOpen = [&] {CHECK_S(remote_handle64_close(a), 0);};
    CHECK_S(remote_handle64_open(CALC_URI, &b), 0);
    CHECK_EQ(ended(), 6);
    CHECK_S(remote_handle64_close(b), 0);
    CHECK_EQ(ended(), 7);
    // More handles than the list's first room.
    std::vector<remote_handle64> many(50);
    for (remote_handle64 &h : many) CHECK_S(remote_handle64_open(CALC_URI, &h), 0);
    for (size_t i = 0; i < many.size(); ++i) {
        CHECK_S(remote_handle64_close(many[i]), 0);
        CHECK_EQ(ended(), i + 1 == many.size() ? 8 : 7);
    }
    rpcmem_free(m);
}

// W-128, this library on a kernel from before W-081 (ten selectors, one DSP process for all clients). What happens today: the
// last close asks for END_PROCESS, the kernel does not know it, and the close reports success without sending the module's
// close (the end was to take its place). The module stays open in the kernel's shared process for as long as that lives;
// only stderr says so. abi-match.py refuses that pair before flashing: this header and the kernel's differ.
static void old_kernel(void)
{
    const unsigned ends = gFake.processEnds, closes = gFake.skelCloses, calls = gFake.invokeCalls;
    remote_handle64 a = 0;
    gFake.oldKernel = true;
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle64_close(a), 0);                    // reported as done
    CHECK_EQ(gFake.endProcessRefusals, 1u);
    CHECK_EQ(gFake.processEnds, ends);                       // nothing ended
    CHECK_EQ(gFake.skelCloses, closes);                      // and no close went: the module stays open
    CHECK(gFake.skelHandle != 0);
    CHECK_EQ(gFake.invokeCalls, calls + 1);                  // the open only
    // On this driver the same close ends the process, which takes the module along.
    gFake.oldKernel = false;
    CHECK_S(remote_handle64_open(CALC_URI, &a), 0);
    CHECK_S(remote_handle64_close(a), 0);
    CHECK_EQ(gFake.processEnds, ends + 1);
}

// pad1 m194: the hello sent "file:///libcalculator_skel.so?calculator_skel_invoke" (no _modver) and every
// open answered 0x80000404 with 0 reverse calls: parse_uri refuses a file:// URI whose _modver is missing
// or not "1.0" before dlopen, so even a missing module answers 0x80000404 rather than 0x80000406. The
// run's negatives (pf_hello_uri("libmissing")) did the same. With _modver=1.0 the symbol must be a
// handle_invoke; the 5 missing-module negatives answer 0x80000406; the next good open still works.
static void modver_required(void)
{
    const unsigned missing = gFake.missingOpens, opens = gFake.skelOpens;
    const char *refused[] = {
        CALC_URI_M194,
        "file:///libcalculator_skel.so?calculator_skel_handle_invoke",
        "file:///libcalculator_skel.so?calculator_skel_handle_invoke&_modver=2.0",
        "file:///libcalculator_skel.so?calculator_skel_handle_invoke&_modver=1.0.1",
        "file:///liblibmissing_skel.so?libmissing_skel_invoke",           // m194's negative, verbatim
        "file:///libcalculator_skel.so",
    };
    for (const char *name : refused) {
        remote_handle h = INVALID_HANDLE;
        CHECK_S(remote_handle_open(name, &h), DSP_EVERSIONNOTSUPPORT);
        CHECK_EQ(h, INVALID_HANDLE);
    }
    CHECK_EQ(gFake.missingOpens, missing);         // nothing reached dlopen
    CHECK_EQ(gFake.skelOpens, opens);
    CHECK(!gFake.pdExited);
    // _modver=1.0 with the plain entry: the shell calls it as handle_invoke(0, 0x20001, pra), which the
    // invoke-only entry reads as sc 0 with no args and refuses; an unknown symbol leaves both slots NULL.
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("file:///libcalculator_skel.so?calculator_skel_invoke&_modver=1.0", &h),
            CALCULATOR_EBADPARM);
    CHECK_S(remote_handle_open("file:///libcalculator_skel.so?calculator_skel_nope&_modver=1.0", &h),
            DSP_ENOENTRY);
    CHECK_EQ(h, INVALID_HANDLE);
    // the 5 missing-module negatives through the hello's own name mapping
    const char *absent[] = {
        "libmissing", "missing", "libnothere.so", "libnothere_skel.so",
        "file:///libmissing_skel.so?missing_skel_handle_invoke&_modver=1.0",
    };
    for (const char *arg : absent) {
        char m[96], uri[160];
        CHECK_S(pf_hello_module(arg, m, sizeof m), 0);
        CHECK_S(pf_hello_uri(m, uri, sizeof uri), 0);
        CHECK(strstr(uri, "&_modver=1.0") != nullptr);
        h = INVALID_HANDLE;
        CHECK_S(remote_handle_open(uri, &h), DSP_EUNABLETOLOAD);
        CHECK_EQ(h, INVALID_HANDLE);
    }
    CHECK_EQ(gFake.missingOpens - missing, 5u);
    // recovery: the next hello open/add/close is green
    char m[32], uri[96];
    CHECK_S(pf_hello_module(nullptr, m, sizeof m), 0);
    CHECK_S(pf_hello_uri(m, uri, sizeof uri), 0);
    CHECK_S(remote_handle_open(uri, &h), 0);
    int a = 40, b = 2, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
    pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
    pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(PF_HELLO_ADD_METHOD, 2, 1), pra), 0);
    CHECK_EQ(c, 42);
    CHECK_S(remote_handle_close(h), 0);
    CHECK(!gFake.pdExited);
}

// The skel's contract as the shell drives it (calculator_skel.c, the same source as the Hexagon build).
static void skel_contract(void)
{
    uint32_t len = 4, a = 7, b = 5, c = 0;
    char name[] = "abc";
    CalculatorArg open[3];
    open[0].buf.pv = &len; open[0].buf.len = 4;
    open[1].buf.pv = name; open[1].buf.len = sizeof name;
    open[2].handle = 0;
    CHECK_S(calculator_skel_handle_invoke(0, CALCULATOR_SC_OPEN, open), 0);
    CHECK(open[2].handle == CALCULATOR_SKEL_HANDLE);
    CHECK(open[2].handle != 0);
    CHECK_S(calculator_skel_handle_invoke(0, CALCULATOR_SC_OPEN, nullptr), CALCULATOR_EBADPARM);
    CHECK_EQ(CALCULATOR_SC_OPEN, REMOTE_SCALARS_MAKEX(0, 0, 2, 0, 0, 1));
    CHECK_EQ(CALCULATOR_SC_CLOSE, REMOTE_SCALARS_MAKEX(0, 1, 0, 0, 1, 0));
    CalculatorArg close[1];
    close[0].handle = CALCULATOR_SKEL_HANDLE;
    CHECK_S(calculator_skel_handle_invoke(0, CALCULATOR_SC_CLOSE, close), 0);
    CalculatorArg add[3];
    add[0].buf.pv = &a; add[0].buf.len = 4;
    add[1].buf.pv = &b; add[1].buf.len = 4;
    add[2].buf.pv = &c; add[2].buf.len = 4;
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(2, 2, 1), add), 0);
    CHECK_EQ(c, 12);
    c = 0;
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(0, 2, 1), add), 0);
    CHECK_EQ(c, 12);
    c = 0;
    CHECK_S(calculator_skel_invoke(REMOTE_SCALARS_MAKE(0, 2, 1), add), 0);
    CHECK_EQ(c, 12);
    CHECK_S(calculator_skel_invoke(REMOTE_SCALARS_MAKE(2, 2, 1), add), CALCULATOR_EUNSUPPORTED);
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(3, 2, 1), add),
            CALCULATOR_EUNSUPPORTED);
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(2, 1, 1), add),
            CALCULATOR_EBADPARM);
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(2, 2, 0), add),
            CALCULATOR_EBADPARM);
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(2, 2, 1), nullptr),
            CALCULATOR_EBADPARM);
    add[2].buf.len = 2;
    CHECK_S(calculator_skel_handle_invoke(CALCULATOR_SKEL_HANDLE, REMOTE_SCALARS_MAKE(2, 2, 1), add),
            CALCULATOR_EBADPARM);
}

// Repeated missing-module opens: each answers the DSP's load error and leaves the handle alone, and the
// next good open still loads and adds (the port keeps no state from a failed open).
static void missing_module_loops(void)
{
    const unsigned before = gFake.missingOpens;
    for (unsigned loop = 0; loop < 100; ++loop) {
        remote_handle h = INVALID_HANDLE;
        CHECK_S(remote_handle_open("libcalculator.so", &h), DSP_EUNABLETOLOAD);
        CHECK_EQ(h, INVALID_HANDLE);
    }
    CHECK_EQ(gFake.missingOpens - before, 100u);
    for (unsigned loop = 0; loop < 100; ++loop) {
        char m[32];
        char uri[96];
        CHECK_S(pf_hello_module("libcalculator.so", m, sizeof m), 0);
        CHECK_S(pf_hello_uri(m, uri, sizeof uri), 0);
        remote_handle h = INVALID_HANDLE;
        CHECK_S(remote_handle_open(uri, &h), 0);
        int a = 2, b = 3, c = 0;
        remote_arg pra[3];
        pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
        pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
        pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
        CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(PF_HELLO_ADD_METHOD, 2, 1), pra), 0);
        CHECK_EQ(c, 5);
        CHECK_S(remote_handle_close(h), 0);
    }
}

static void invoke_round_trip(int closeError = 0)
{
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    // the sample's own case: calculator_add(2, 3) -> 5, all inline, method 2 after the handle's open/close
    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
    pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
    pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(2, 2, 1), pra), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.lastIn.handle, 21);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKE(2, 2, 1));
    CHECK_EQ(gFake.lastIn.args[0].length, 4);
    CHECK_EQ(gFake.lastIn.args[2].length, 4);
    c = 0;                                     // method 0 with the add's shape adds too (the skel's alias)
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.lastIn.n, 3);
    CHECK_EQ(gFake.lastIn.args[2].attr, 1);
    CHECK_EQ(gFake.lastIn.args[0].attr, 0);
    // the DSP's own failure names itself: the fake answers the DSP-shaped refusal for unknown methods
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(4, 2, 1), pra), (int)0x80000414u);
    // the client-side guards
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(2, 2, 1), nullptr), AEE_EBADPARM);
    remote_arg hpra[1];
    hpra[0].buf.pv = &a; hpra[0].buf.nLen = 4;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKEX(0, 0, 1, 0, 1, 0), hpra), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKEX(0, 0, 1, 0, 0, 1), hpra), AEE_EUNSUPPORTED);
    // over the kernel's 32-arg bound
    remote_arg many[40];
    memset(many, 0, sizeof many);
    for (unsigned i = 0; i < 40; ++i) {many[i].buf.pv = &a; many[i].buf.nLen = 4;}
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 40, 0), many), AEE_EBADPARM);
    gFake.nextTransportError = closeError;
    CHECK_S(remote_handle_close(h), closeError);
}

static void mapped_args(void)
{
    rpcmem_init();
    unsigned char *m = (unsigned char *)rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 1024);
    CHECK(m);
    CHECK_EQ(rpcmem_to_fd(m), 1);              // the first fake handle
    m[0] = 0xde; m[1] = 0xad; m[4] = 0x40;
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    // the echo method: one mapped in arg, the DSP answers from the buffer's bytes
    remote_arg pra[1];
    pra[0].buf.pv = m; pra[0].buf.nLen = 512;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(1, 1, 0), pra), 0);
    CHECK_EQ(gFake.lastIn.args[0].fd, 1);      // mapped: the handle rides the fd field
    CHECK_EQ(gFake.lastIn.args[0].attr, 0);
    CHECK_S(gFake.lastIn.args[0].length, 512);
    unsigned *mem = (unsigned *)m;
    CHECK_EQ(mem[0], mem[1] + 512u);           // the fake answered from the buffer's own memory
    // the length must fit the buffer
    pra[0].buf.nLen = 2048;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(1, 1, 0), pra), AEE_EBADPARM);
    // a second buffer: the registry tells the handles apart
    unsigned char *m2 = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_CONTIG, RPCMEM_FLAG_UNCACHED, 2048);
    CHECK(m2);
    CHECK_EQ(rpcmem_to_fd(m2), 2);
    // the output lands in a mapped buffer too (attr 1, no bounce on the kernel side)
    pra[0].buf.pv = m2; pra[0].buf.nLen = 1024;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(1, 0, 1), pra), 0);
    CHECK_EQ(gFake.lastIn.args[0].fd, 2);
    CHECK_EQ(gFake.lastIn.args[0].attr, 1);
    // free: unmap then free, in that order, and the registry forgets
    const unsigned unmaps = gFake.unmapCalls, frees = gFake.freeCalls;
    rpcmem_free(m);
    CHECK_EQ(rpcmem_to_fd(m), -1);
    CHECK_EQ(gFake.unmapCalls, unmaps + 1);
    CHECK_EQ(gFake.freeCalls, frees + 1);
    rpcmem_free(m);                            // invalid buffers are ignored
    CHECK_EQ(gFake.freeCalls, frees + 1);
    // an unmap that fails does not keep the free back: the driver ends the mapping with the connection
    gFake.buf[1].bytes += 1;
    rpcmem_free(m2);
    CHECK_EQ(gFake.unmapCalls, unmaps + 2);
    CHECK_EQ(gFake.freeCalls, frees + 2);
    CHECK_S(remote_handle_close(h), 0);
    rpcmem_deinit();
}

static void reconnect_after_invoke_errors(const PfTransport &server)
{
    PfTransport first = server;
    pf_transport_override = &first;
    remote_handle h = INVALID_HANDLE;
    gFake.nextDspStatus = 5;
    CHECK_S(remote_handle_open(CALC_URI, &h), 5);
    CHECK_EQ(h, INVALID_HANDLE);
    gFake.nextTransportError = ETIMEDOUT;
    CHECK_S(remote_handle_open(CALC_URI, &h), ETIMEDOUT);
    CHECK_EQ(h, INVALID_HANDLE);
    invoke_round_trip(ETIMEDOUT);
    first.close(&first);
    for (unsigned i = 0; i < 2; ++i) {
        PfTransport reopened = server;
        pf_transport_override = &reopened;
        invoke_round_trip();
        reopened.close(&reopened);
    }
    CHECK_EQ(gFake.closeCalls, 3);
    pf_transport_override = nullptr;
}

static void rpcmem_errors(void)
{
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SECURE, RPCMEM_DEFAULT_FLAGS, 4096));   // the secure heap is refused
    for (const uint32_t flags : {0u, (uint32_t)RPCMEM_DEFAULT_FLAGS, ~0u & ~0x100u, 0x100u, ~0u}) {   // one flag reaches the driver
        void *any = rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, flags, 4096);
        CHECK(any);
        CHECK_EQ(gFake.lastAllocFlags, flags & 0x100u);
        rpcmem_free(any);
    }
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 0));
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, -4));
    constexpr size_t outputWeightBytes = 9792000;  // stories15M output.weight on pad2
    constexpr size_t modelBytes = 380 * 1024 * 1024;
    void *big = rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, outputWeightBytes);
    CHECK(big);
    void *model = rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, modelBytes);
    CHECK(model);
    const int modelFd = rpcmem_to_fd(model);
    CHECK(modelFd > 0);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, modelFd, model, 0, modelBytes, FASTRPC_MAP_FD_DELAYED), 0);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, modelFd, model, modelBytes), 0);
    rpcmem_free(model);
    rpcmem_free(big);
    const unsigned allocs = gFake.allocCalls;
    CHECK(!rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, (size_t)UINT32_MAX + 4097));
    CHECK_EQ(gFake.allocCalls, allocs);
    CHECK_EQ(rpcmem_to_fd(nullptr), -1);
    // The driver has no memory or no address left: NULL, nothing mapped or freed, and the next request is served.
    const unsigned maps = gFake.mapCalls, frees = gFake.freeCalls;
    gFake.noMemory = true;
    CHECK(!rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 64u << 20));
    CHECK_EQ(gFake.allocCalls, allocs + 1);
    CHECK(gFake.mapCalls == maps && gFake.freeCalls == frees);
    gFake.noMemory = false;
    void *after = rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    CHECK(after && rpcmem_to_fd(after) > 0);
    rpcmem_free(after);
}

static void controls_and_info(void)
{
    uint32_t v = 0;
    CHECK_S(remote_handle_control(1, &v, 4), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle64_control(21, 1, &v, 4), AEE_EUNSUPPORTED);
    CHECK_S(remote_session_control(1, &v, 4), AEE_EUNSUPPORTED);
    remote_register_buf(&v, 4, 0);             // the no-ops stay silent
    remote_register_buf_attr(&v, 4, 0, 0);
    // the capabilities query rides the utilities handle's selector
    PfTransport *t = pf_transport_override;
    CHECK(t && t->get_info);
    CHECK_S(t->get_info(t, 0x42, &v), 0);
    CHECK_EQ(v, 0x12345678);
    CHECK_EQ(gFake.infoCalls, 1);

    // This is the public query used by the pinned llama.cpp's htpdrv_get_arch.
    struct {
        fastrpc_capability query;
        uint32_t trailer;
    } arch = {{CDSP_DOMAIN_ID, ARCH_VER, 0}, 0xfeed};
    CHECK_S(remote_handle_control(DSPRPC_GET_DSP_INFO, &arch, sizeof arch), 0);
    CHECK_EQ(arch.query.capability, 0x400079);
    CHECK_EQ(arch.trailer, 0xfeed);
    CHECK_EQ(gFake.infoCalls, 2);
    CHECK_S(remote_handle_control(DSPRPC_GET_DSP_INFO, &arch, sizeof(fastrpc_capability) - 1), AEE_EBADPARM);
    CHECK_S(remote_handle_control(DSPRPC_GET_DSP_INFO, nullptr, sizeof arch), AEE_EBADPARM);
    arch.query.domain = ADSP_DOMAIN_ID;
    CHECK_S(remote_handle_control(DSPRPC_GET_DSP_INFO, &arch, sizeof arch), AEE_EBADPARM);
    CHECK_EQ(gFake.infoCalls, 2);
    arch.query.domain = CDSP_DOMAIN_ID;
    arch.query.attribute_ID = 258;
    CHECK_S(remote_handle_control(DSPRPC_GET_DSP_INFO, &arch, sizeof arch), EINVAL);
    CHECK_EQ(arch.query.capability, 0);
}

// ---- the buffer registrations the queue library rides (fastrpc_mmap / fastrpc_munmap / fastrpc_buffer_ref) ----
// The first port's fastrpc_mmap answered 0 and did nothing: the DSP shell never learned the buffer under its fd,
// so nothing could find a queue's buffer by that number. The real one is the kernel's MEM_MAP selector with the
// buffer's handle, the caller's flags and the asked length; munmap is MEM_UNMAP with the handle and the DSP's
// own address from the map.
static void buffer_maps(void)
{
    const unsigned initialMaps = gFake.memMapCalls;
    unsigned char *a = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    unsigned char *b = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 8192);
    unsigned char *c = (unsigned char *)rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 4096);
    CHECK(a && b && c);
    const int fa = rpcmem_to_fd(a), fb = rpcmem_to_fd(b), fc = rpcmem_to_fd(c);
    uint64_t bytes = 0;
    CHECK_S(pf_rpcmem_by_handle(fa, &bytes), 0);
    CHECK_EQ(bytes, 4096);
    CHECK_S(pf_rpcmem_by_handle(fb, &bytes), 0);
    CHECK_EQ(bytes, 8192);
    CHECK(pf_rpcmem_by_handle(99, &bytes) != 0);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fa, a, 0, 4096, FASTRPC_MAP_FD), 0);
    CHECK_EQ(gFake.memMapCalls, initialMaps + 1);
    CHECK_EQ(gFake.lastMapFd, fa);
    CHECK_EQ(gFake.lastMapFlags, 2);                     // FASTRPC_MAP_FD reaches the kernel as it is
    CHECK_EQ(gFake.lastMapLength, 4096);
    // the queue's own buffers: the current domain (-1), the system heap's internal entry the reference uses
    void *noreg = rpcmem_alloc_internal(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS | RPCMEM_HEAP_NOREG, 1024);
    CHECK(noreg);
    CHECK(((uintptr_t)noreg & 4095) == 0);               // the alignment dspqueue checks for
    CHECK(rpcmem_to_fd(noreg) > 0);
    CHECK_S(fastrpc_mmap(-1, rpcmem_to_fd(noreg), noreg, 0, 1024, FASTRPC_MAP_FD), 0);
    CHECK_EQ(gFake.lastMapFd, rpcmem_to_fd(noreg));
    // the other flags ggml-hexagon asks for: the delayed map (tensor buffers and the fence), its extended form
    // (weights) and the unmapped CPU side
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fb, b, 0, 8192, FASTRPC_MAP_FD_DELAYED), 0);
    CHECK_EQ(gFake.lastMapFlags, 3);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fb, b, 0, 8192, FASTRPC_MAP_FD_DELAYED), AEE_EALREADY);   // once per fd
    CHECK_EQ(gFake.memMapCalls, initialMaps + 3);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD_DELAYED_EXTENDED), 0);
    CHECK_EQ(gFake.lastMapFlags, 0x103);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fc, c, 4096), 0);
    CHECK_EQ(gFake.lastUnmapFd, fc);
    CHECK_EQ(gFake.lastUnmapVaddr, 0x100000000ull + (uint64_t)fc * 0x100000ull);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD_NOMAP), 0);
    CHECK_EQ(gFake.lastMapFlags, 16);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fc, c, 4096), 0);
    // the client-side guards (the reference library's): the domain, the fd, the offset, the length, the flags
    const unsigned calls = gFake.memMapCalls;
    CHECK_S(fastrpc_mmap(ADSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), AEE_EBADPARM);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, -1, c, 0, 4096, FASTRPC_MAP_FD), AEE_EBADPARM);
    // fd 0 is no buffer handle: the kernel refuses it, and it never matches a free registration slot
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, 0, c, 0, 4096, FASTRPC_MAP_FD), AEE_EBADPARM);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, 0, 0, nullptr, nullptr), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, 0, c, 4096), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 4096, 4096, FASTRPC_MAP_FD), AEE_EBADPARM);   // the reference's own rule: offset 0
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 0, FASTRPC_MAP_FD), AEE_EBADPARM);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_RESERVED), AEE_EBADPARM);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, (enum fastrpc_map_flags)17), AEE_EBADPARM);
    CHECK_S(fastrpc_munmap(ADSP_DOMAIN_ID, fa, a, 4096), AEE_EBADPARM);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, -1, a, 4096), AEE_EBADPARM);
    CHECK_EQ(gFake.memMapCalls, calls);
    // a kernel without the selectors (the S3 user client): unsupported, and nothing is registered
    PfTransport old = *pf_transport_override;
    old.mem_map = nullptr;
    old.mem_unmap = nullptr;
    pf_transport_override = &old;
    void *va = nullptr;
    size_t size = 0;
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), AEE_EUNSUPPORTED);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fc, 0, &va, &size), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fb, b, 8192), AEE_EUNSUPPORTED);
    // the diagnostic switch (PIANO_FASTRPC_MMAP=skip), the measurement of whether the kernel's MEM_MAP is needed at
    // all: the registration lives in the port's table only and the kernel is not asked, even a kernel that has no
    // selector, and the buffer lookups the queue makes still answer
    setenv("PIANO_FASTRPC_MMAP", "skip", 1);
    const unsigned mapsBefore = gFake.memMapCalls, unmapsBefore = gFake.memUnmapCalls;
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), 0);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fc, 0, &va, &size), 0);
    CHECK(va == c);
    CHECK_EQ(size, 4096);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), AEE_EALREADY);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fc, c, 4096), 0);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fc, 0, &va, &size), AEE_ENOSUCHMAP);
    unsetenv("PIANO_FASTRPC_MMAP");
    CHECK_EQ(gFake.memMapCalls, mapsBefore);
    CHECK_EQ(gFake.memUnmapCalls, unmapsBefore);
    pf_transport_override = &gFakeTransport;
    // the shell's refusal names itself: unsupported or failed, and no registration stays behind
    gFake.memMapRefuse = DSP_EUNSUPPORTED;
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), AEE_EUNSUPPORTED);
    gFake.memMapRefuse = (int)0x80000406u;
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 4096, FASTRPC_MAP_FD), AEE_EFAILED);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, fc, c, 0, 8192, FASTRPC_MAP_FD), AEE_EBADPARM);   // over the buffer: EINVAL
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fc, 0, &va, &size), AEE_ENOSUCHMAP);
    // fastrpc_buffer_ref: the lookup the queue packet paths make (the address and the length as mapped), and
    // the references a packet's REF/DEREF flags move. The mmap itself holds one.
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, 0, &va, &size), 0);
    CHECK(va == a);
    CHECK_S(size, 4096);
    CHECK_S(fastrpc_buffer_ref(-1, 99, 0, &va, &size), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_buffer_ref(ADSP_DOMAIN_ID, fa, 0, &va, &size), AEE_EBADPARM);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, 1, nullptr, nullptr), 0);              // REF
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fa, a, 4096), AEE_EBADPARM);                   // a packet still holds it
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, -1, nullptr, nullptr), 0);             // DEREF
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, -1, nullptr, nullptr), AEE_EBADPARM);  // not the mmap's own
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, 2, nullptr, nullptr), AEE_ERPC);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fa, a, 4096), 0);
    CHECK_EQ(gFake.lastUnmapFd, fa);
    CHECK_EQ(gFake.lastUnmapVaddr, 0x100000000ull + (uint64_t)fa * 0x100000ull);
    CHECK_EQ(gFake.lastMapLength, 4096);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fa, 0, &va, &size), AEE_ENOSUCHMAP);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fa, a, 4096), AEE_ENOSUCHMAP);
    // the fake shell refuses the unmap: failed, and the registration stays (the kernel keeps the buffer too)
    gFake.nextTransportError = EIO;
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fb, b, 8192), AEE_EFAILED);
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, fb, 0, &va, &size), 0);
    CHECK(va == b);
    CHECK_S(size, 8192);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, fb, b, 8192), 0);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, rpcmem_to_fd(noreg), noreg, 1024), 0);
    // the registry by handle follows the free
    rpcmem_free(noreg);
    CHECK(pf_rpcmem_by_handle(fc, &bytes) == 0);
    rpcmem_free(a);
    rpcmem_free(b);
    rpcmem_free(c);
    CHECK(pf_rpcmem_by_handle(fc, &bytes) != 0);
}

// ---- the session controls ggml-hexagon's session init makes, and the capability query ----
// The first port answered every session control AEE_EUNSUPPORTED. The backend's session init needs four of
// them before it opens its module: the unsigned-module switch (it gives up on an error), the effective domain
// (tolerated), the session URI (it then builds its own with domain and session keys the shell was never shown)
// and, later, the dspsignal capabilities (unsupported ones are only warned about).
static void session_controls(void)
{
    struct remote_rpc_control_unsigned_module um = {CDSP_DOMAIN_ID, 1};
    CHECK_S(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof um), 0);
    um.domain = -1;
    CHECK_S(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof um), 0);
    um.domain = ADSP_DOMAIN_ID;
    CHECK_S(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof um), AEE_EBADPARM);   // the one DSP
    CHECK_S(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &um, sizeof um - 1), AEE_EBADPARM);
    CHECK_S(remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, nullptr, sizeof um), AEE_EBADPARM);

    remote_rpc_effective_domain_id_t eff = {};
    eff.domain_name = const_cast<char *>(CDSP_DOMAIN_NAME);
    eff.domain_name_len = 4;
    eff.effective_domain_id = 0xdeadbeef;
    CHECK_S(remote_session_control(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof eff), 0);
    CHECK_EQ(eff.effective_domain_id, CDSP_DOMAIN_ID);
    eff.session_id = 1;
    CHECK_S(remote_session_control(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof eff), AEE_ENOSESSION);
    eff.session_id = 0;
    eff.domain_name = const_cast<char *>("adsp");
    CHECK_S(remote_session_control(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof eff), AEE_EBADPARM);
    eff.domain_name = nullptr;
    CHECK_S(remote_session_control(FASTRPC_GET_EFFECTIVE_DOMAIN_ID, &eff, sizeof eff), AEE_EBADPARM);

    // GET_URI: the one PD's URI is the module's own (the reference appends &_dom= and &_session= and strips
    // them before the open); the size rule is the reference's
    const char *htp = "file:///libggml-htp-v79.so?htp_iface_skel_handle_invoke&_modver=1.0";
    char uri[160];
    memset(uri, 'x', sizeof uri);
    remote_rpc_get_uri_t u = {};
    u.domain_name = const_cast<char *>(CDSP_DOMAIN_NAME);
    u.domain_name_len = 4;
    u.module_uri = const_cast<char *>(htp);
    u.module_uri_len = (uint32_t)strlen(htp);
    u.uri = uri;
    u.uri_len = sizeof uri;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), 0);
    CHECK(!strcmp(uri, htp));
    CHECK_EQ(strlen(uri), strlen(htp));
    u.uri_len = strlen(htp);
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_EBADSIZE);        // no room for the NUL
    u.uri_len = (uint32_t)strlen(htp) + 1;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), 0);
    u.uri_len = 0;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_EBADSIZE);
    u.uri_len = sizeof uri;
    u.uri = nullptr;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_EBADPARM);
    u.uri = uri;
    u.session_id = 2;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_ENOSESSION);
    u.session_id = 0;
    u.domain_name = const_cast<char *>("cdsp1");
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_EBADPARM);
    u.domain_name = const_cast<char *>(CDSP_DOMAIN_NAME);
    u.module_uri = nullptr;
    CHECK_S(remote_session_control(FASTRPC_GET_URI, &u, sizeof u), AEE_EBADPARM);
    // everything else stays unsupported (dspqueue only warns about the status notifications)
    remote_rpc_notif_register_t reg = {};
    reg.domain = CDSP_DOMAIN_ID;
    CHECK_S(remote_session_control(FASTRPC_REGISTER_STATUS_NOTIFICATIONS, &reg, sizeof reg), AEE_EUNSUPPORTED);
    uint32_t v = 0;
    CHECK_S(remote_session_control(FASTRPC_THREAD_PARAMS, &v, 4), AEE_EUNSUPPORTED);
    CHECK_S(remote_session_control(FASTRPC_RESERVE_NEW_SESSION, &v, 4), AEE_EUNSUPPORTED);
    CHECK_S(remote_session_control(999, &v, 4), AEE_EUNSUPPORTED);
    // fastrpc_get_cap: the driver's own dspsignal attribute is answered here (there is none, so dspqueue takes
    // its FastRPC-signal path); a DSP attribute goes through the capability query
    const unsigned infos = gFake.infoCalls;
    uint32_t cap = 1;
    CHECK_S(fastrpc_get_cap(CDSP_DOMAIN_ID, 259, &cap), 0);        // DSPSIGNAL_DRIVER_SUPPORT
    CHECK_EQ(cap, 0);
    CHECK_EQ(gFake.infoCalls, infos);
    CHECK_S(fastrpc_get_cap((uint32_t)-1, 259, &cap), 0);
    cap = 0;
    CHECK_S(fastrpc_get_cap(CDSP_DOMAIN_ID, 130, &cap), 0);        // DSPSIGNAL_DSP_SUPPORT: the DSP's word
    CHECK_EQ(cap, 0x12345678);
    CHECK_EQ(gFake.infoCalls, infos + 1);
    CHECK_S(fastrpc_get_cap(ADSP_DOMAIN_ID, 130, &cap), AEE_EBADPARM);
    CHECK_S(fastrpc_get_cap(CDSP_DOMAIN_ID, 260, &cap), AEE_EBADPARM);
    CHECK_S(fastrpc_get_cap(CDSP_DOMAIN_ID, 130, nullptr), AEE_EBADPARM);
}

// ---- the invoke's wait form (the queue library's signal wait) ----
static void wait_invoke(void)
{
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = 4;
    pra[1].buf.pv = &b; pra[1].buf.nLen = 4;
    pra[2].buf.pv = &c; pra[2].buf.nLen = 4;
    const unsigned waits = gFake.waitInvokeCalls;
    // it rides the transport's wait form with the limit it was given, staged like any invoke
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(2, 2, 1), pra, 0), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.waitInvokeCalls, waits + 1);
    CHECK_EQ(gFake.lastWaitTimeoutMs, 0);                 // no limit
    CHECK_EQ(gFake.lastIn.handle, 21);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKE(2, 2, 1));
    CHECK_EQ(gFake.lastIn.args[2].attr, 1);
    c = 0;
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(2, 2, 1), pra, 4000), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.lastWaitTimeoutMs, 4000);
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(0, 0, 1), nullptr, 0), AEE_EBADPARM);   // an out arg needs its array
    // a transport without the wait form (the S3 user client's port): the plain invoke answers the same
    PfTransport old = *pf_transport_override;
    old.invoke_wait = nullptr;
    pf_transport_override = &old;
    c = 0;
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(2, 2, 1), pra, 0), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.waitInvokeCalls, waits + 2);
    pf_transport_override = &gFakeTransport;
    // the transport's errors come back as they are, and so does the DSP's status
    gFake.nextTransportError = ETIMEDOUT;
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(2, 2, 1), pra, 0), ETIMEDOUT);
    CHECK_S(pf_invoke_wait(h, REMOTE_SCALARS_MAKE(4, 2, 1), pra, 0), (int)0x80000414u);
    CHECK_S(remote_handle_close(h), 0);
}

// ggml-hexagon's HTP interface on the wire (llama-shim/htp_iface/htp_iface_stub.c): htp_iface derives from
// remote_handle64, so its methods start at 2 (0/1 are the handle's open/close; dspqueue_rpc's
// init_process_state is 2 on the tablet). The stub sent start as method 0 (= open) before 12-20.
static void htp_iface_wire(void)
{
    remote_handle64 h = 0;
    CHECK_S(remote_handle64_open(CALC_URI, &h), 0);
    // the fake's skel answers only its own methods; the request's shape is what is checked here
    (void)htp_iface_start(h, 0, 0x400000000ull, 4, 0, 8u << 20, 1u << 30, 3);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 2, 1, 0, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 1);
    CHECK_EQ(gFake.lastIn.args[0].length, 44);
    (void)htp_iface_stop(h);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 3, 0, 0, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 0);
    (void)htp_iface_mmap(h, 7, 1u << 20);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 4, 1, 0, 0, 0));
    CHECK_EQ(gFake.lastIn.args[0].length, 16);
    (void)htp_iface_munmap(h, 7);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 5, 1, 0, 0, 0));
    CHECK_EQ(gFake.lastIn.args[0].length, 4);
    htp_iface_pmu_conf pmu;
    memset(&pmu, 0, sizeof pmu);
    (void)htp_iface_profiler(h, 1, &pmu);   // a by-value struct is packed into the primIn
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 6, 1, 0, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 1);
    CHECK_EQ(gFake.lastIn.args[0].length, 36);
    (void)htp_iface_etm(h, 0);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 7, 1, 0, 0, 0));
    uint32_t threads = 0, hvx = 0, hmx = 0;
    uint64_t vtcm = 0;
    (void)htp_iface_hwinfo(h, &threads, &hvx, &hmx, &vtcm);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 8, 0, 1, 0, 0));
    CHECK_EQ(gFake.lastIn.args[0].length, 24);
    CHECK_EQ(gFake.lastIn.args[0].attr, 1);
    CHECK_S(remote_handle64_close(h), 0);
}

// fastrpc_import.h: what reaches the kernel, and that a window goes through fastrpc_mmap like any fd.
static void read_imports()
{
    static const uint8_t file[4096] = {1};              // only its address matters to the fake
    constexpr uint64_t bytes = 18600001536ull, offset = 16ull << 30, part = 520ull << 20;
    int import = -1, a = -1, b = -1, c = -1;
    fastrpc_import_info info = {};
    uint64_t dsp = 0;
    for (const int refused : {EFAULT, ENOMEM, EBUSY, ENOTSUP}) {
        gImport.refuse = refused;
        CHECK_S(fastrpc_import_readonly(file, bytes, &import, &info), refused);
        CHECK_S(import, -1);
    }
    gImport.refuse = 0;
    CHECK_S(fastrpc_import_readonly(nullptr, bytes, &import, &info), EINVAL);
    CHECK_S(fastrpc_import_readonly(file, 0, &import, &info), EINVAL);
    CHECK_S(fastrpc_import_readonly(file, bytes, nullptr, &info), EINVAL);
    CHECK_S(fastrpc_import_readonly(file, bytes, &import, &info), 0);
    CHECK(gImport.in.address == (uint64_t)(uintptr_t)file && gImport.in.bytes == bytes && gImport.in.flags == 0);
    CHECK(import == 0x10000 && info.large_blocks == 7 && info.tables == 9);
    CHECK_S(fastrpc_window_map(import, offset, part, &a, &dsp), 0);      // past 4 GiB: 64 bits all the way
    CHECK(dsp == 0x140000000ull + offset);
    CHECK_S(fastrpc_window_map(import, 0, part, &b, nullptr), 0);
    CHECK(a != b);
    CHECK_S(fastrpc_window_map(import, 0, part, &c, nullptr), ENOSPC);
    CHECK_S(fastrpc_window_map(import, bytes, part, &c, nullptr), EINVAL);
    CHECK_S(fastrpc_window_map(import, 0, 0, &c, nullptr), EINVAL);
    CHECK_S(c, -1);
    // By domain: session 0 under both its names is the same connection, and there is no other one.
    CHECK_S(fastrpc_window_unmap_domain(CDSP_DOMAIN_ID, b), 0);
    for (const int domain : {CDSP_DOMAIN_ID, -1}) {
        CHECK_S(fastrpc_window_map_domain(domain, import, 0, part, &b, &dsp), 0);
        CHECK(a != b && dsp == 0x140000000ull);
        CHECK_S(fastrpc_window_map_domain(domain, import, 0, part, &c, nullptr), ENOSPC);
        CHECK_S(fastrpc_window_map_domain(domain, import, 0, 0, &c, nullptr), EINVAL);
        CHECK_S(fastrpc_window_map_domain(domain, import, 0, part, nullptr, nullptr), EINVAL);
        if (domain != -1) CHECK_S(fastrpc_window_unmap_domain(domain, b), 0);
    }
    for (const int domain : {0, 1, 2, 4, 3 + 8, -2}) {
        CHECK_S(fastrpc_window_map_domain(domain, import, 0, part, &c, nullptr), EINVAL);
        CHECK_S(fastrpc_window_unmap_domain(domain, b), EINVAL);
    }
    CHECK_S(c, -1);
    void *const at = const_cast<uint8_t *>(file);
    CHECK_S(fastrpc_mmap(CDSP_DOMAIN_ID, a, at, 0, part, FASTRPC_MAP_FD), 0);
    CHECK(gFake.lastMapFd == a && gFake.lastMapLength == part);
    void *va = nullptr;
    size_t size = 0;
    CHECK_S(fastrpc_buffer_ref(CDSP_DOMAIN_ID, a, 0, &va, &size), 0);    // a queue packet finds the window by its fd
    CHECK(va == at && size == part);
    CHECK_S(fastrpc_munmap(CDSP_DOMAIN_ID, a, at, part), 0);
    CHECK_S(fastrpc_import_release(import), EBUSY);
    CHECK_S(fastrpc_window_unmap(a), 0);
    CHECK_S(fastrpc_window_unmap(a), EINVAL);
    CHECK_S(fastrpc_window_unmap(b), 0);
    CHECK_S(fastrpc_import_release(import), 0);
    CHECK_S(fastrpc_import_release(import), EINVAL);
    // A transport that was built before them.
    PfTransport old = *pf_transport_override;
    old.import_read = nullptr;
    old.import_release = nullptr;
    old.window_map = nullptr;
    PfTransport *const now = pf_transport_override;
    pf_transport_override = &old;
    CHECK_S(fastrpc_import_readonly(file, bytes, &import, nullptr), ENOTTY);
    CHECK_S(fastrpc_window_map(import, 0, part, &a, nullptr), ENOTTY);
    CHECK_S(fastrpc_window_map_domain(CDSP_DOMAIN_ID, import, 0, part, &a, nullptr), ENOTTY);
    CHECK_S(fastrpc_import_release(import), ENOTTY);
    pf_transport_override = now;
}

int main()
{
    absent_driver();          // first: pins the no-driver path before anything caches a transport
    PfTransport fake = makeFake();
    pf_transport_override = &fake;
    open_close();
    load_error_text();
    hello_module();
    skel_contract();
    close_keeps_process_alive();
    process_ends();
    old_kernel();
    modver_required();
    missing_module_loops();
    invoke_round_trip();
    mapped_args();
    rpcmem_errors();
    controls_and_info();
    buffer_maps();
    read_imports();
    session_controls();
    wait_invoke();
    htp_iface_wire();
    reconnect_after_invoke_errors(fake);
    pf_transport_override = nullptr;
    // the seam cleared: the cached no-driver transport answers again
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("calculator", &h), AEE_ECONNREFUSED);
    // the queue library, against its own fake DSP (tests/dspqueue_host.cpp; it installs a transport and clears it)
    dspqueue_host_tests();
    checks += dspqueue_host_checks;
    failures += dspqueue_host_failures;
    printf("fastrpc port host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
