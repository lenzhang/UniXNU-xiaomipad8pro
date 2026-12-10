/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* DSP fixture for the signed FastRPC probe's three inline arguments. */
#include <stddef.h>
#include <stdint.h>

/* FastRPC's remote_arg union has an eight-byte handle even on Hexagon. */
typedef union {
    struct {
        void *pv;
        size_t len;
    } buf;
    uint64_t handle;
} CalculatorArg;

int calculator_skel_invoke(uint32_t scalars, CalculatorArg *args)
{
    const unsigned method = (scalars >> 24) & 0x1f;
    const unsigned inputs = (scalars >> 16) & 0xff;
    const unsigned outputs = (scalars >> 8) & 0xff;
    if (method != 0 || inputs < 2 || outputs == 0 || !args)
        return 2;

    /* The output follows the input buffers in FastRPC's argument array. */
    const unsigned used[] = { 0, 1, inputs };
    for (size_t i = 0; i < sizeof used / sizeof used[0]; ++i) {
        if (!args[used[i]].buf.pv || args[used[i]].buf.len < sizeof(uint32_t))
            return 2;
    }

    uint32_t lhs, rhs;
    __builtin_memcpy(&lhs, args[0].buf.pv, sizeof lhs);
    __builtin_memcpy(&rhs, args[1].buf.pv, sizeof rhs);
    const uint32_t sum = lhs + rhs;
    __builtin_memcpy(args[inputs].buf.pv, &sum, sizeof sum);
    return 0;
}
