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

// The shape of MPS's cooperative tiled matrix product on a 128-thread group:
// one Metal SIMD group copies the K slab of both operands into threadgroup
// memory, each lane striding the 16 columns from its rank while the other
// three SIMD groups wait at the threadgroup barrier; every lane then
// multiplies 8x8 tiles. The rank and stride come from the SIMD group's
// collectives of the constant 1, so they stay opaque to the translator.
struct coop_gemm {
    uint m, n, k, lda, ldb, ldc;
};

template <uint RM, uint RN>
static inline void coop_multiply(device const float* a, device const float* b, device float* c,
                                 constant coop_gemm& g, threadgroup float* tile_a,
                                 threadgroup float* tile_b, uint2 group, uint sg)
{
    const uint row0 = group.y * RM;
    const uint col0 = group.x * RN;
    const uint row = (sg >> 1) * (RM / 2u);
    const uint col = (sg & 1u) * (RN / 2u);
    simdgroup_float8x8 acc[RM / 8u][RN / 8u];
    #pragma clang loop unroll(disable)
    for (ushort i = 0; i < RM / 8u; ++i)
        #pragma clang loop unroll(disable)
        for (ushort j = 0; j < RN / 8u; ++j)
            acc[i][j] = make_filled_simdgroup_matrix<float, 8, 8>(0.0f);

    for (uint k = 0; k < g.k; k += 16u) {
        if (sg == 0u) {
            const ulong rank_a = (ulong)simd_prefix_exclusive_sum(1u);
            const ulong step_a = (ulong)simd_sum(1u);
            for (ulong r = 0; r < RM; ++r) {
                const uint m = row0 + (uint)r;
                for (ulong c = rank_a; c < 16u; c += step_a) {
                    const uint kk = k + (uint)c;
                    tile_a[r * 16u + c] = m < g.m && kk < g.k ? a[m * g.lda + kk] : 0.0f;
                }
            }
            const ulong rank_b = (ulong)simd_prefix_exclusive_sum(1u);
            const ulong step_b = (ulong)simd_sum(1u);
            for (ulong r = 0; r < RN; ++r) {
                const uint n = col0 + (uint)r;
                for (ulong c = rank_b; c < 16u; c += step_b) {
                    const uint kk = k + (uint)c;
                    tile_b[r * 16u + c] = n < g.n && kk < g.k ? b[kk * g.ldb + n] : 0.0f;
                }
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);

        for (uint k0 = 0; k0 < 16u; k0 += 8u) {
            #pragma clang loop unroll(disable)
            for (ushort i = 0; i < RM / 8u; ++i) {
                simdgroup_float8x8 left;
                simdgroup_load(left, tile_a + (row + i * 8u) * 16u + k0, 16u);
                #pragma clang loop unroll(disable)
                for (ushort j = 0; j < RN / 8u; ++j) {
                    simdgroup_float8x8 right;
                    simdgroup_load(right, tile_b + (col + j * 8u) * 16u + k0, 16u, 0u, true);
                    simdgroup_multiply_accumulate(acc[i][j], left, right, acc[i][j]);
                }
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    #pragma clang loop unroll(disable)
    for (ushort i = 0; i < RM / 8u; ++i)
        #pragma clang loop unroll(disable)
        for (ushort j = 0; j < RN / 8u; ++j) {
            const uint m = row0 + row + i * 8u, n = col0 + col + j * 8u;
            if (m + 8u <= g.m && n + 8u <= g.n)
                simdgroup_store(acc[i][j], c + m * g.ldc + n, g.ldc);
        }
}

// 16x16 tiles: 2,048 B of threadgroup memory and one 8x8 product per SIMD group.
kernel void tier_coop_fill_16x16(device const float* a [[buffer(0)]],
                                 device const float* b [[buffer(1)]],
                                 device float* c [[buffer(2)]],
                                 constant coop_gemm& g [[buffer(3)]],
                                 uint2 group [[threadgroup_position_in_grid]],
                                 uint sg [[simdgroup_index_in_threadgroup]])
{
    threadgroup float tile[512];
    coop_multiply<16u, 16u>(a, b, c, g, tile, tile + 256u, group, sg);
}

// 32x32 tiles: 4,096 B and a 2x2 block of 8x8 products per SIMD group.
kernel void tier_coop_fill_32x32(device const float* a [[buffer(0)]],
                                 device const float* b [[buffer(1)]],
                                 device float* c [[buffer(2)]],
                                 constant coop_gemm& g [[buffer(3)]],
                                 uint2 group [[threadgroup_position_in_grid]],
                                 uint sg [[simdgroup_index_in_threadgroup]])
{
    threadgroup float tile[1024];
    coop_multiply<32u, 32u>(a, b, c, g, tile, tile + 512u, group, sg);
}

// 64x32 tiles: 6,144 B and a 4x2 block of 8x8 products per SIMD group.
kernel void tier_coop_fill_64x32(device const float* a [[buffer(0)]],
                                 device const float* b [[buffer(1)]],
                                 device float* c [[buffer(2)]],
                                 constant coop_gemm& g [[buffer(3)]],
                                 uint2 group [[threadgroup_position_in_grid]],
                                 uint sg [[simdgroup_index_in_threadgroup]])
{
    threadgroup float tile[1536];
    coop_multiply<64u, 32u>(a, b, c, g, tile, tile + 1024u, group, sg);
}
