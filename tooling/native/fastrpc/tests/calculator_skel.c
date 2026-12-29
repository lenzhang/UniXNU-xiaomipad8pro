/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DSP fixture for the FastRPC hello's add: calculator_add(a, b, &c), three inline arguments.
 *
 * fastrpc_shell_unsigned_3 (SM8750 CDSP) refuses a "file://" URI without "_modver=1.0": parse_uri
 * (0x6f9c4..0x6f9e0) answers AEE_EVERSIONNOTSUPPORT (0x80000404) before anything loads (pad1 m194). With
 * "_modver=1.0" mod_table_open dlsyms the URI's symbol as a handle_invoke (mod+0x8, 0x6c254) and calls it:
 *   open   handle_invoke(0, 0x00020001, pra)  pra[0] = {&name length, 4}, pra[1] = {name, length},
 *          pra[2].handle = the out handle, stored at mod+0x38 on success (0x6fbe4..0x6fc38);
 *   invoke handle_invoke(mod+0x38, sc, pra)   the client's scalars unchanged (mod_table_invoke 0x6d0e8);
 *   close  handle_invoke(0, 0x01000010, pra)  pra[0].handle = mod+0x38, only when it is non-zero
 *          (mod_table_close 0x6d670..0x6d680 -> 0x6e654..0x6e6c8); the shell ignores the result.
 * The bare name "calculator" still reaches calculator_skel_invoke (mod+0x4, 0x6c220), kept for it. */
#include "calculator_skel.h"

/* add(a, b, &c): the output follows the input buffers in FastRPC's argument array. */
static int calculator_add(uint32_t scalars, CalculatorArg *args)
{
    const unsigned inputs = (scalars >> 16) & 0xff;
    const unsigned outputs = (scalars >> 8) & 0xff;
    if (inputs < 2 || outputs == 0 || (scalars & 0xff) || !args)
        return CALCULATOR_EBADPARM;
    const unsigned used[] = { 0, 1, inputs };
    for (size_t i = 0; i < sizeof used / sizeof used[0]; ++i) {
        if (!args[used[i]].buf.pv || args[used[i]].buf.len < sizeof(uint32_t))
            return CALCULATOR_EBADPARM;
    }

    uint32_t lhs, rhs;
    __builtin_memcpy(&lhs, args[0].buf.pv, sizeof lhs);
    __builtin_memcpy(&rhs, args[1].buf.pv, sizeof rhs);
    const uint32_t sum = lhs + rhs;
    __builtin_memcpy(args[inputs].buf.pv, &sum, sizeof sum);
    return 0;
}

int calculator_skel_invoke(uint32_t scalars, CalculatorArg *args)
{
    if (((scalars >> 24) & 0x1f) != 0)
        return CALCULATOR_EUNSUPPORTED;
    return calculator_add(scalars, args);
}

int calculator_skel_handle_invoke(uint64_t handle, uint32_t scalars, CalculatorArg *args)
{
    (void)handle;
    if (scalars == CALCULATOR_SC_OPEN) {
        if (!args)
            return CALCULATOR_EBADPARM;
        args[2].handle = CALCULATOR_SKEL_HANDLE;
        return 0;
    }
    if (scalars == CALCULATOR_SC_CLOSE)
        return 0;
    switch ((scalars >> 24) & 0x1f) {
    case 0:
    case 2:
        return calculator_add(scalars, args);
    default:
        return CALCULATOR_EUNSUPPORTED;
    }
}
