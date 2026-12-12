// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-fastrpc-hello: the "hello" invoke of the NPU lane's S4 — the round trip the whole userland gates
// on (S4-USERLAND.md section 2): open a DSP module by name (the shell's dynamic loader pulls it through
// the kernel's file service), invoke its add method with two inline ints and one inline output, close.
// calculator_add(2, 3) = 5 is the call the kernel trace and the counters are read against.
// Usage: piano-fastrpc-hello [module]     (default calculator: the shell loads libcalculator_skel.so; a
// "libX.so" or "libX_skel.so" argument is taken as module X, see hello_module.h). The open sends the
// module's qaic-stub URI file:///libX_skel.so?X_skel_invoke: a bare name crashes the PD at the close
// (hello_module.h, 0x8000040d on pad1 m187 and m193).
#include "hello_module.h"
#include <remote.h>
#include <AEEStdErr.h>
#include <IOKit/IOKitLib.h>
#include <cdsprpc_darwin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int aeeCode(int rc, char *out, size_t bytes) {
    return snprintf(out, bytes, "%d (0x%x)", rc, (unsigned)rc) > 0;
}

static int calculator(const char *lib, const char *uri) {
    remote_handle h = INVALID_HANDLE;
    int rc = remote_handle_open(uri, &h);
    if (rc == AEE_ECONNREFUSED) {
        fprintf(stderr, "piano-fastrpc-hello: the PianoFastrpc driver is absent (no CDSP user client)\n");
        return 2;
    }
    if (rc) {
        char code[32];
        aeeCode(rc, code, sizeof code);
        fprintf(stderr, "piano-fastrpc-hello: remote_handle_open(%s) failed: %s\n", uri, code);
        if (rc == AEE_EUNABLETOLOAD && strncmp(lib, "file://", 7))
            fprintf(stderr, "piano-fastrpc-hello: the shell found no lib%s_skel.so on ADSP_LIBRARY_PATH (the kernel's "
                    "libdir, then /private/var/piano/npu-dsp)\n", lib);
        return 1;
    }
    printf("opened %s as handle %u\n", lib, h);

    int a = 2, b = 3, c = 0;
    remote_arg pra[3];
    pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
    pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
    pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
    rc = remote_handle_invoke(h, REMOTE_SCALARS_MAKE(0, 2, 1), pra);   /* add(a, b, &c) */
    if (rc) {
        char code[32];
        aeeCode(rc, code, sizeof code);
        fprintf(stderr, "piano-fastrpc-hello: add failed: %s\n", code);
        remote_handle_close(h);
        return 1;
    }
    printf("calculator_add(2, 3) = %d\n", c);

    const int closed = remote_handle_close(h);
    if (closed) {
        char code[32];
        aeeCode(closed, code, sizeof code);
        fprintf(stderr, "piano-fastrpc-hello: remote_handle_close failed: %s\n", code);
        return 1;
    }
    if (c != 5) {
        fprintf(stderr, "piano-fastrpc-hello: the round trip answered %d, expected 5\n", c);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    char lib[128], uri[320];
    if (pf_hello_module(argc > 1 ? argv[1] : NULL, lib, sizeof lib) || pf_hello_uri(lib, uri, sizeof uri)) {
        fprintf(stderr, "piano-fastrpc-hello: not a module name: %s\n", argv[1]);
        return 64;
    }
    PfTransport *transport = pf_darwin_open();
    if (!transport) {
        fprintf(stderr, "piano-fastrpc-hello: the PianoFastrpc driver is absent (no CDSP user client)\n");
        return 2;
    }
    pf_transport_override = transport;
    const int rc = calculator(lib, uri);
    pf_transport_override = NULL;
    const kern_return_t closed = IOServiceClose((io_connect_t)transport->ctx);
    free(transport);
    if (closed != KERN_SUCCESS) {
        fprintf(stderr, "piano-fastrpc-hello: IOServiceClose failed: 0x%x\n", (unsigned)closed);
        return rc ? rc : 1;
    }
    printf("IOServiceClose succeeded\n");
    if (rc == 0) printf("piano-fastrpc-hello: the round trip is green\n");
    return rc;
}
