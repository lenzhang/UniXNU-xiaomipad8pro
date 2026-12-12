// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// hello_module.h: the module name piano-fastrpc-hello hands to remote_handle_open.
//
// The CDSP shell's mod_table_open (fastrpc_shell_unsigned_3 0x6bad8..0x6baf8) dlopens the path of a
// "file:///<path>?<symbol>&_modver=<v>" URI as given, and turns any other name X into "lib" X "_skel.so"
// (format string 0xeda06) with the entry point X "_skel_invoke" (0xeda3f). Its rtld then asks the apps
// side for "./" + that file through apps_std fopen_with_env_fd (method 36, ADSP_LIBRARY_PATH). A library
// file name is therefore the wrong argument: "libcalculator.so" made the shell look for
// "./liblibcalculator.so_skel.so" (the 30-byte name behind "method 36 ... in 110 result 1" on pad1 m180),
// which no directory has, and every loop failed with AEE_EUNABLETOLOAD (0x80000406).
// This helper maps the library spellings back to the module: "libX_skel.so" and "libX.so" become "X";
// URIs and bare names pass through; no argument means "calculator".
//
// pf_hello_uri then names the module the way a qaic stub does: "file:///lib" X "_skel.so?" X "_skel_invoke".
// A bare name must not reach the shell for a dynamic module. mod_table_open's parse_uri (0x6f500) fills the
// URI's file slot (mod+0x44, the pointer; mod+0x48, the length) only for a "file://" name, and leaves it
// NULL for a bare one. mod_table_close then, around the dlclose of the last reference (0x6d6b0, 0x6d6cc),
// calls fastrpc_user_heap_get_block_info(..., libname = mod+0x44). That jumps into hprt_get_leaked_blocks,
// which asserts libname != NULL before any heap-tracking gate (0x4ec68). The assertion ends in
// qurt_exception_raise_nonfatal(1) (0x4a068), the PD exits, and remote_handle_close answers 0x8000040d
// (pad1 m187 and m193, both with 0 reverse calls during the close).
// No "_modver": with "_modver=1.0" the shell takes the symbol as a handle_invoke (mod+0x8) and opens a
// 64-bit skel handle (0x6c254, 0x6c304). The calculator skel exports only the plain invoke, which this URI
// keeps on mod+0x4 (0x6c220).
#ifndef PIANO_FASTRPC_HELLO_MODULE_H
#define PIANO_FASTRPC_HELLO_MODULE_H

#include <stddef.h>
#include <string.h>

#define PF_HELLO_DEFAULT_MODULE "calculator"

static inline int pf_hello_ends_with(const char *s, size_t n, const char *tail) {
    const size_t t = strlen(tail);
    return n >= t && !memcmp(s + n - t, tail, t);
}

// 0 with the module name in out (NUL-terminated); -1 when it is empty or does not fit.
static inline int pf_hello_module(const char *arg, char *out, size_t bytes) {
    if (!out || !bytes) return -1;
    out[0] = 0;
    if (!arg || !*arg) arg = PF_HELLO_DEFAULT_MODULE;
    const char *name = arg;
    size_t n = strlen(arg);
    if (strncmp(arg, "file://", 7) != 0 && !strchr(arg, '/') && !strncmp(arg, "lib", 3)) {
        if (pf_hello_ends_with(arg, n, "_skel.so")) {
            name = arg + 3;
            n -= 3 + strlen("_skel.so");
        } else if (pf_hello_ends_with(arg, n, ".so")) {
            name = arg + 3;
            n -= 3 + strlen(".so");
        }
    }
    if (!n || n >= bytes) return -1;
    memcpy(out, name, n);
    out[n] = 0;
    return 0;
}

// 0 with the remote_handle_open name for module in out; -1 when it is empty or does not fit. A "file://"
// URI passes through as given; any other module X becomes "file:///libX_skel.so?X_skel_invoke".
static inline int pf_hello_uri(const char *module, char *out, size_t bytes) {
    if (!out || !bytes) return -1;
    out[0] = 0;
    if (!module || !*module) return -1;
    const size_t n = strlen(module);
    if (!strncmp(module, "file://", 7)) {
        if (n >= bytes) return -1;
        memcpy(out, module, n + 1);
        return 0;
    }
    const size_t need = strlen("file:///lib_skel.so?_skel_invoke") + 2 * n;
    if (need >= bytes) return -1;
    memcpy(out, "file:///lib", 11);
    memcpy(out + 11, module, n);
    memcpy(out + 11 + n, "_skel.so?", 9);
    memcpy(out + 20 + n, module, n);
    memcpy(out + 20 + 2 * n, "_skel_invoke", 13);
    return 0;
}

#endif
