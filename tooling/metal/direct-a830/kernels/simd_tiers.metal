// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// The shape of a simdgroup-matrix GEMM: four Metal SIMD groups per 128-thread group,
// an 8x8 product accumulated over K tiles, and a simdgroup reduction (ARITHMETIC).
// On Gen8 it must stay on 32-lane clusters of the native subgroup, not the
// workgroup-memory Emulated tier.
kernel void tier_accumulate(device const float* a [[buffer(0)]],
                            device const float* b [[buffer(1)]],
                            device float* c [[buffer(2)]],
                            constant uint& tiles [[buffer(3)]],
                            uint group [[simdgroup_index_in_threadgroup]],
                            uint lane [[thread_index_in_simdgroup]])
{
    simdgroup_float8x8 left, right, sum = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);
    for (uint k = 0; k < tiles; ++k) {
        simdgroup_load(left, a + (group * tiles + k) * 64, 8);
        simdgroup_load(right, b + k * 64, 8);
        simdgroup_multiply_accumulate(sum, left, right, sum);
    }
    const float norm = simd_sum(sum.thread_elements()[0] * sum.thread_elements()[1]);
    simdgroup_store(sum, c + group * 64, 8);
    if (lane == 0)
        c[256 + group] = norm;
}

// A lane reads a threadgroup slot its neighbour in the SIMD group wrote one
// instruction earlier, in divergent flow: exact on Apple only through simdgroup
// lockstep. With maximal reconvergence the translator orders the pair with a
// subgroup barrier and keeps the kernel off the Emulated tier.
kernel void tier_lockstep(device const float* in [[buffer(0)]],
                          device float* out [[buffer(1)]],
                          uint tid [[thread_index_in_threadgroup]],
                          uint lane [[thread_index_in_simdgroup]])
{
    threadgroup float stage[128];
    float value = in[tid];
    if (in[128 + lane] > 0.0f) {
        stage[tid] = value;
        value += stage[tid ^ 1];
    }
    out[tid] = simd_shuffle_xor(value, 2);
}
