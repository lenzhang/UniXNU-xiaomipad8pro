// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The libcdsprpc port's host tests (the NPU lane's S4): a fake user client (the PfTransport ops backed by
// malloc) standing in for PianoFastrpc, and inside it a fake shell that answers the wire — the remotectl
// open/close (the well-known handle 0's primIn/primROut layouts), the calculator's add (method 0, two
// inline ints, one inline output), and the mapped-buffer echoes. Pinned: the remotectl wire shapes
// byte-exact, the invoke staging (fd/attr/length per arg, the sc), the retval mapping (the DSP's retval as
// data, transport errnos positive), rpcmem's alloc/map/free/to_fd registry, and the error paths (the
// driver absent, the load error, the oversize/secure allocations, the handle scalars, the bad lengths).
#include "../include/remote.h"
#include "../include/rpcmem.h"
#include "../include/cdsprpc_darwin.h"
#include "../include/AEEStdErr.h"
#include "../../piano-fastrpc-hello/hello_module.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
#define CALC_URI "file:///libcalculator_skel.so?calculator_skel_invoke"
// The shell's PD exit status (uprocess+0x38 set): what every invoke answers once the PD is gone.
#define PD_EXITED ((int)0x8000040du)

static struct {
    struct PfDspInvokeIn lastIn;
    unsigned missingOpens;
    // The shell's mod_table: the open's URI file slot (parse_uri, mod+0x44) is set only for a "file://"
    // name. mod_table_close hands that slot to hprt_get_leaked_blocks around the dlclose, which asserts
    // libname != NULL (0x4ec68) and raises a PD exception: a bare-name dynamic module kills the PD at close.
    bool openedWithoutFileSlot;
    bool pdExited;
    unsigned pdExits;
    unsigned invokeCalls, allocCalls, freeCalls, mapCalls, unmapCalls, infoCalls, closeCalls;
    int nextTransportError;
    int32_t nextDspStatus;
    int32_t nextHandle;                 // the fake pool's handle space, from 1
    struct { void *mem; uint64_t bytes; unsigned used; } buf[16];
} gFake;

static int fakeInvoke(PfTransport *, const struct PfDspInvokeIn *in, struct PfDspInvokeOut *out) {
    gFake.lastIn = *in;
    ++gFake.invokeCalls;
    const uint32_t sc = in->sc;
    memset(out, 0, sizeof *out);
    if (gFake.pdExited) {                      // the PD is gone: every invoke answers its exit status
        out->retval = PD_EXITED;
        return 0;
    }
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
        CHECK_EQ(*(const uint32_t *)((uintptr_t)in->args[0].ptr + 4), 64);   // primIn[1]: dlerrorLen
        memcpy(name, (const void *)(uintptr_t)in->args[1].ptr, in->args[1].length < 128 ? in->args[1].length : 127);
        uint32_t primROut[2] = {0, 0};
        char file[160];
        fakeModTable(name, file, sizeof file);
        if (!strcmp(file, "libcalculator_skel.so")) {
            primROut[0] = 21;
            gFake.openedWithoutFileSlot = strncmp(name, "file://", 7) != 0;
        } else {
            primROut[1] = AEE_EUNABLETOLOAD;           // the DSP's load error: dlopen found no such file
            ++gFake.missingOpens;
        }
        memcpy((void *)(uintptr_t)in->args[2].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle == 0 && REMOTE_SCALARS_METHOD(sc) == 1 &&
        REMOTE_SCALARS_INBUFS(sc) == 1 && REMOTE_SCALARS_OUTBUFS(sc) == 2) {   // remotectl close
        CHECK_EQ(*(const uint32_t *)(uintptr_t)in->args[0].ptr, 21);   // primIn[0]: the handle
        CHECK_EQ(*((const uint32_t *)(uintptr_t)in->args[0].ptr + 1), 64);   // primIn[1]: dlerrorLen
        if (gFake.openedWithoutFileSlot) {      // Assertion libname failed -> qurt_exception_raise_nonfatal
            gFake.pdExited = true;
            ++gFake.pdExits;
            out->retval = PD_EXITED;
            return 0;
        }
        uint32_t primROut[1] = {0};
        memcpy((void *)(uintptr_t)in->args[1].ptr, primROut, sizeof primROut);
        return 0;
    }
    if (in->handle == 21 && REMOTE_SCALARS_METHOD(sc) == 0 &&
        REMOTE_SCALARS_INBUFS(sc) == 2 && REMOTE_SCALARS_OUTBUFS(sc) == 1) {   // calculator_add(a, b, &c)
        const int a = *(const int *)(uintptr_t)in->args[0].ptr;
        const int b = *(const int *)(uintptr_t)in->args[1].ptr;
        CHECK_EQ(in->args[0].length, 4);
        CHECK_EQ(in->args[1].length, 4);
        CHECK_EQ(in->args[2].length, 4);
        CHECK_EQ(in->args[2].attr, 1);                 // the output arg
        CHECK_EQ(in->args[0].fd, 0);
        CHECK_EQ(in->args[1].fd, 0);
        *(int *)(uintptr_t)in->args[2].ptr = a + b;
        return 0;
    }
    if (in->handle == 21 && REMOTE_SCALARS_METHOD(sc) == 1 &&
        REMOTE_SCALARS_INBUFS(sc) + REMOTE_SCALARS_OUTBUFS(sc) == 1) {         // echo through a mapped buffer
        const int32_t fd = in->args[0].fd;
        CHECK(fd > 0);
        if (fd > 0 && fd <= 16 && gFake.buf[fd - 1].used) {
            const uint64_t len = in->args[0].length;
            unsigned *mem = (unsigned *)gFake.buf[fd - 1].mem;
            mem[0] = mem[1] + (unsigned)len;           // answers from the buffer's own bytes
        }
        return 0;
    }
    out->retval = (int)0x80000414u;                                          // AEE_EUNSUPPORTED, DSP-shaped
    return 0;
}

static int fakeAlloc(PfTransport *, uint32_t bytes, uint32_t flags, int32_t *handle) {
    ++gFake.allocCalls;
    if (flags) return EINVAL;
    if (!bytes || bytes > 8u * 1024u * 1024u) return EINVAL;
    for (unsigned i = 0; i < 16; ++i)
        if (!gFake.buf[i].used) {
            gFake.buf[i].mem = calloc(1, bytes);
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
    free(gFake.buf[handle - 1].mem);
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
    *capability = 0x12345678;
    return 0;
}

static void fakeClose(PfTransport *) {++gFake.closeCalls;}

static PfTransport makeFake() {
    memset(&gFake, 0, sizeof gFake);
    static PfTransport t;
    t = {0, fakeInvoke, fakeAlloc, fakeFree, fakeMap, fakeUnmap, fakeGetInfo, fakeClose};
    return t;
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
    // the open's wire, byte-exact: primIn {namelen incl NUL, 64}, the name's bytes, the outputs marked
    CHECK_EQ(gFake.lastIn.handle, 0);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 0, 2, 2, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 4);
    CHECK_S(gFake.lastIn.args[0].length, 8);
    CHECK_S(gFake.lastIn.args[1].length, strlen(CALC_URI) + 1);
    CHECK(!memcmp((const void *)(uintptr_t)gFake.lastIn.args[1].ptr, CALC_URI, strlen(CALC_URI) + 1));
    CHECK_EQ(gFake.lastIn.args[2].length, 8);
    CHECK_EQ(gFake.lastIn.args[3].length, 64);
    // the load error travels as the DSP's code, the handle stays untouched
    h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("libmissing.so", &h), AEE_EUNABLETOLOAD);
    CHECK_EQ(h, INVALID_HANDLE);
    // the client-side guards
    CHECK_S(remote_handle_open(nullptr, &h), AEE_EBADPARM);
    CHECK_S(remote_handle_open("calculator", nullptr), AEE_EBADPARM);
    CHECK_S(remote_handle_open("'geteventfd", &h), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle_open("'createstaticpd:audiopd", &h), AEE_EUNSUPPORTED);
    CHECK_S(remote_handle64_open("calculator", nullptr), AEE_EBADPARM);
    // the close's wire
    CHECK_S(remote_handle_close(21), 0);
    CHECK_EQ(gFake.lastIn.handle, 0);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKEX(0, 1, 1, 2, 0, 0));
    CHECK_EQ(gFake.lastIn.n, 3);
    CHECK_EQ(gFake.lastIn.args[0].length, 8);
    CHECK_S(remote_handle_close(INVALID_HANDLE), AEE_EINVHANDLE);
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
    // the open's name: the module's qaic-stub URI, no _modver (the plain skel_invoke, mod+0x4)
    CHECK_S(pf_hello_uri("calculator", uri, sizeof uri), 0);
    CHECK(!strcmp(uri, CALC_URI));
    CHECK(!strstr(uri, "_modver"));
    fakeModTable(uri, file, sizeof file);
    CHECK(!strcmp(file, "libcalculator_skel.so"));
    CHECK_S(pf_hello_uri("file:///libx_skel.so?x_skel_invoke", uri, sizeof uri), 0);   // a URI passes
    CHECK(!strcmp(uri, "file:///libx_skel.so?x_skel_invoke"));
    CHECK_S(pf_hello_uri("x", uri, 35), 0);                        // 34 bytes + NUL: fits exactly
    CHECK(!strcmp(uri, "file:///libx_skel.so?x_skel_invoke"));
    CHECK_S(pf_hello_uri("x", uri, 34), -1);
    CHECK_S(pf_hello_uri("", uri, sizeof uri), -1);
    CHECK_S(pf_hello_uri(nullptr, uri, sizeof uri), -1);
    CHECK_S(pf_hello_uri("x", nullptr, 64), -1);
}

// pad1 m187/m193: the hello opened the bare name "calculator", added 2 + 3 = 5, and the close answered
// 0x8000040d with the PD gone (every later loop: driver absent). The fake shell models mod_table_close's
// NULL-libname assertion; the hello's URI open closes cleanly, 100 times, with the PD alive.
static void close_keeps_pd_alive(void)
{
    // the bug, modelled: the bare name's close kills the PD
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("calculator", &h), 0);
    CHECK_S(remote_handle_close(h), PD_EXITED);
    CHECK_EQ(gFake.pdExits, 1);
    CHECK_S(remote_handle_open(CALC_URI, &h), PD_EXITED);   // and nothing opens after it
    gFake.pdExited = false;                                  // the next boot's PD
    gFake.openedWithoutFileSlot = false;
    // the fix: the hello's own path, open/add/close 100 times
    for (unsigned loop = 0; loop < 100; ++loop) {
        char m[32], uri[96];
        CHECK_S(pf_hello_module(nullptr, m, sizeof m), 0);
        CHECK_S(pf_hello_uri(m, uri, sizeof uri), 0);
        h = INVALID_HANDLE;
        CHECK_S(remote_handle_open(uri, &h), 0);
        int a = 2, b = 3, c = 0;
        remote_arg pra[3];
        pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
        pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
        pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
        CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra), 0);
        CHECK_EQ(c, 5);
        CHECK_S(remote_handle_close(h), 0);
    }
    CHECK_EQ(gFake.pdExits, 1);
    CHECK(!gFake.pdExited);
}

// Repeated missing-module opens: each answers the DSP's load error and leaves the handle alone, and the
// next good open still loads and adds (the port keeps no state from a failed open).
static void missing_module_loops(void)
{
    const unsigned before = gFake.missingOpens;
    for (unsigned loop = 0; loop < 100; ++loop) {
        remote_handle h = INVALID_HANDLE;
        CHECK_S(remote_handle_open("libcalculator.so", &h), AEE_EUNABLETOLOAD);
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
        CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra), 0);
        CHECK_EQ(c, 5);
        CHECK_S(remote_handle_close(h), 0);
    }
}

static void invoke_round_trip(int closeError = 0)
{
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open(CALC_URI, &h), 0);
    // the sample's own case: calculator_add(2, 3) -> 5, all inline
    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
    pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
    pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra), 0);
    CHECK_EQ(c, 5);
    CHECK_EQ(gFake.lastIn.handle, 21);
    CHECK_EQ(gFake.lastIn.sc, REMOTE_SCALARS_MAKE(0, 2, 1));
    CHECK_EQ(gFake.lastIn.n, 3);
    CHECK_EQ(gFake.lastIn.args[2].attr, 1);
    CHECK_EQ(gFake.lastIn.args[0].attr, 0);
    // the DSP's own failure names itself: the fake answers the DSP-shaped refusal for unknown methods
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(4, 2, 1), pra), (int)0x80000414u);
    // the client-side guards
    CHECK_S(remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), nullptr), AEE_EBADPARM);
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
    rpcmem_free(m);
    CHECK_EQ(rpcmem_to_fd(m), -1);
    CHECK_EQ(gFake.unmapCalls, 1);
    CHECK_EQ(gFake.freeCalls, 1);
    rpcmem_free(m);                            // invalid buffers are ignored
    CHECK_EQ(gFake.freeCalls, 1);
    rpcmem_free(m2);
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
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 0));
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, -4));
    CHECK(!rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 9 * 1024 * 1024));   // over the kernel's 8 MiB
    void *big = rpcmem_alloc(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, 8 * 1024 * 1024);
    CHECK(big);                                 // exactly the ceiling still fits
    rpcmem_free(big);
    CHECK_EQ(rpcmem_to_fd(nullptr), -1);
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
}

int main()
{
    absent_driver();          // first: pins the no-driver path before anything caches a transport
    PfTransport fake = makeFake();
    pf_transport_override = &fake;
    open_close();
    hello_module();
    close_keeps_pd_alive();
    missing_module_loops();
    invoke_round_trip();
    mapped_args();
    rpcmem_errors();
    controls_and_info();
    reconnect_after_invoke_errors(fake);
    pf_transport_override = nullptr;
    // the seam cleared: the cached no-driver transport answers again
    remote_handle h = INVALID_HANDLE;
    CHECK_S(remote_handle_open("calculator", &h), AEE_ECONNREFUSED);
    printf("fastrpc port host tests: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
