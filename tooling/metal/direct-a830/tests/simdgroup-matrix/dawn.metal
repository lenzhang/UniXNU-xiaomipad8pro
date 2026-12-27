// SPDX-License-Identifier: MIT
// Replay the two storage bindings of the Dawn 8x8 f16 -> f32 arithmetic cases.
// This is independent MSL, with a second entry point for argument buffers.
#include <metal_stdlib>
using namespace metal;

struct Bindings {
    const device half *inputs [[id(0)]];
    device float *output [[id(1)]];
};

template <bool add, bool column>
static inline void product(const device half *inputs, device float *output) {
    simdgroup_half8x8 a, b;
    simdgroup_float8x8 c, result;
    simdgroup_load(a, inputs, 8, ulong2(0), column);
    simdgroup_load(b, inputs + 64, 8, ulong2(0), column);
    if (add) {
        simdgroup_load(c, output, 8, ulong2(0), column);
        simdgroup_multiply_accumulate(result, a, b, c);
    } else {
        simdgroup_multiply(result, a, b);
    }
    simdgroup_store(result, output, 8, ulong2(0), column);
}

#define CASE(name, add, column)                                                   \
kernel void name(const device half *in [[buffer(0)]], device float *out [[buffer(1)]]) { \
    product<add, column>(in, out);                                                \
}                                                                                 \
kernel void ab_##name(constant Bindings &ab [[buffer(24)]]) {                     \
    product<add, column>(ab.inputs, ab.output);                                    \
}

CASE(mma_00, false, false)
CASE(mma_01, false, true)
CASE(mma_10, true, false)
CASE(mma_11, true, true)
