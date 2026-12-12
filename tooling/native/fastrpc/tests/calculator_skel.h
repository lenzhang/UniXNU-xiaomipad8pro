/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The calculator skel's entry points: built for Hexagon v75 by build-calculator-skel.sh (the DSP-side
 * libcalculator_skel.so) and for the host by build-fastrpc.sh, where fastrpc_port_host's fake shell calls
 * the same code the CDSP shell calls. */
#ifndef PIANO_CALCULATOR_SKEL_H
#define PIANO_CALCULATOR_SKEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* FastRPC's remote_arg union has an eight-byte handle even on Hexagon (buf is 4 + 4 bytes there). */
typedef union {
    struct {
        void *pv;
        size_t len;
    } buf;
    uint64_t handle;
} CalculatorArg;

/* The scalars the shell (fastrpc_shell_unsigned_3) sends to a _modver=1.0 module's handle_invoke. */
#define CALCULATOR_SC_OPEN 0x00020001u  /* method 0: 2 in (name length, name), 1 out handle (0x6fc18) */
#define CALCULATOR_SC_CLOSE 0x01000010u /* method 1: 1 in handle, the skel handle in pra[0] (0x6e6bc) */
/* The 64-bit skel handle the open hands back: non-zero, so mod_table_close calls the close (0x6d674). */
#define CALCULATOR_SKEL_HANDLE 0x43414c43ull

/* The DSP-side AEE codes (AEEStdErr.h's DSP_AEE_EOFFSET 0x80000400 + the error), whatever the build. */
#define CALCULATOR_EBADPARM ((int)0x8000040eu)
#define CALCULATOR_EUNSUPPORTED ((int)0x80000414u)

/* "?calculator_skel_invoke" without _modver (a bare name "calculator"): add as method 0, 2 in, 1 out. */
int calculator_skel_invoke(uint32_t scalars, CalculatorArg *args);
/* "?calculator_skel_handle_invoke&_modver=1.0": open (method 0, CALCULATOR_SC_OPEN), close (method 1,
 * CALCULATOR_SC_CLOSE), add as method 2 (the qaic numbering after open/close) or method 0, 2 in, 1 out. */
int calculator_skel_handle_invoke(uint64_t handle, uint32_t scalars, CalculatorArg *args);

#ifdef __cplusplus
}
#endif

#endif
