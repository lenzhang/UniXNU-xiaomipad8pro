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
    /* Method 0 takes two u32 inputs and one u32 output. */
    if ((scalars & 0x1fffffffu) != 0x00020100u || !args)
        return 2;
    for (size_t i = 0; i < 3; ++i) {
        if (!args[i].buf.pv || args[i].buf.len < sizeof(uint32_t))
            return 2;
    }

    uint32_t lhs, rhs;
    __builtin_memcpy(&lhs, args[0].buf.pv, sizeof lhs);
    __builtin_memcpy(&rhs, args[1].buf.pv, sizeof rhs);
    const uint32_t sum = lhs + rhs;
    __builtin_memcpy(args[2].buf.pv, &sum, sizeof sum);
    return 0;
}
