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
// pf_hello_uri then names the module the way a qaic stub does for a handle module:
// "file:///lib" X "_skel.so?" X "_skel_handle_invoke&_modver=1.0". Both halves are required.
// - The "file://" form: mod_table_open's parse_uri (0x6f500) fills the URI's file slot (mod+0x44, the
//   pointer; mod+0x48, the length) only for a "file://" name and leaves it NULL for a bare one.
//   mod_table_close then, around the dlclose of the last reference (0x6d6b0, 0x6d6cc), calls
//   fastrpc_user_heap_get_block_info(..., libname = mod+0x44), which asserts libname != NULL in
//   hprt_get_leaked_blocks (0x4ec68) and ends in qurt_exception_raise_nonfatal(1) (0x4a068): the PD exits
//   and remote_handle_close answers 0x8000040d (pad1 m187 and m193, 0 reverse calls during the close).
// - "_modver=1.0": for a "file://" URI parse_uri requires it. With no _modver (length <= 0, 0x6f9c4) or a
//   version other than "1.0" (std_strncmp at 0x6f9d4) it answers 0x80008011 - 0x7c0d = 0x80000404
//   (AEE_EVERSIONNOTSUPPORT, 0x6f9e0) before anything loads: pad1 m194 ran
//   "file:///libcalculator_skel.so?calculator_skel_invoke" and every open answered 0x80000404 with 0 reverse
//   calls. With "_modver=1.0" the shell dlsyms the symbol into mod+0x8 (0x6c254) and treats it as
//   handle_invoke(uint64_t h, uint32_t sc, remote_arg *pra):
//     open   (0x6fbe4..0x6fc38) h = 0, sc 0x00020001, pra[0] = {&name length, 4}, pra[1] = the name,
//            pra[2].h64 = the skel's handle, stored at mod+0x38 when the call answers 0;
//     invoke (mod_table_invoke 0x6d0e8) h = mod+0x38, the client's sc and pra unchanged (only a non-NULL
//            plain invoke at mod+0x4 is called instead, 0x6d0d4; nothing looks at the method number);
//     close  (mod_table_close 0x6d670 -> 0x6e654..0x6e6c8) h = 0, sc 0x01000010, pra[0].h64 = mod+0x38,
//            only when mod+0x38 is non-zero; the answer is ignored.
// The skel (tooling/native/fastrpc/tests/calculator_skel.c) exports calculator_skel_handle_invoke with
// that contract; methods 0 and 1 are open and close, so the add is method 2 (qaic's numbering).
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

#define PF_HELLO_URI_SYMBOL "_skel_handle_invoke&_modver=1.0"
// The add's method: 0 and 1 are the handle module's open and close.
#define PF_HELLO_ADD_METHOD 2

// 0 with the remote_handle_open name for module in out; -1 when it is empty or does not fit. A "file://"
// URI passes through as given; any other module X becomes "file:///libX_skel.so?X_skel_handle_invoke&_modver=1.0".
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
    const size_t tail = strlen(PF_HELLO_URI_SYMBOL);
    const size_t need = strlen("file:///lib_skel.so?") + tail + 2 * n;
    if (need >= bytes) return -1;
    memcpy(out, "file:///lib", 11);
    memcpy(out + 11, module, n);
    memcpy(out + 11 + n, "_skel.so?", 9);
    memcpy(out + 20 + n, module, n);
    memcpy(out + 20 + 2 * n, PF_HELLO_URI_SYMBOL, tail + 1);
    return 0;
}

#endif
