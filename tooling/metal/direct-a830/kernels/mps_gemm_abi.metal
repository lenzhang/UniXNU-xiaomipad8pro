// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// Clean-room fixture for the MetalPerformanceShaders matrix-multiply
// interface the A830 GEMM replaces, written from the public Metal buffer,
// threadgroup and simdgroup API only (no vendor code or binaries):
//   buffer(26) constant uint params[18]: N, M, K, -, ldB, ldA, ldC, -,
//                                        batchB0, batchA0, batchC0 (bytes)
//   buffer(28) constant float* A: [batch, M, K], row stride ldA bytes
//   buffer(29) constant float* B: [batch, N, K] (B transposed, k contiguous)
//   buffer(27) device float* C:   [batch, M, N], row stride ldC bytes
//   threadgroup(0)/(1): the two 16-deep staging tiles, sized per dispatch
// One workgroup computes C[wig.y * TM .. +TM, wig.x * TN .. +TN] of batch
// wig.z. The entry names are the two the Direct compiler recognises; the
// remaining functions are negative controls with the same buffer interface.

struct gemm_params {
    uint n, m, k, pad0;
    uint ldb, lda, ldc, pad1;
    uint batch_b0, batch_a0, batch_c0;
};

constant constexpr uint kTile = 16;

template <uint TN, uint TM>
static inline void stage_tiles(constant uint* p, constant float* a, constant float* b,
                               threadgroup float* ta, threadgroup float* tb,
                               uint3 wig, uint tid, uint k0, uint n, uint m, uint k,
                               uint lda, uint ldb, uint batch) {
    const uint row0 = wig.y * TM, col0 = wig.x * TN;
    for (uint i = tid; i < TM * kTile; i += 128) {
        const uint r = i >> 4, c = i & 15, row = row0 + r, kk = k0 + c;
        ta[c * (TM + 1) + r] = (row < m && kk < k) ? a[batch * (p[9] >> 2) + row * lda + kk] : 0.0f;
    }
    for (uint i = tid; i < TN * kTile; i += 128) {
        const uint r = i >> 4, c = i & 15, col = col0 + r, kk = k0 + c;
        tb[c * (TN + 1) + r] = (col < n && kk < k) ? b[batch * (p[8] >> 2) + col * ldb + kk] : 0.0f;
    }
}

template <uint TN, uint TM, bool EDGE>
static inline void multiply_tiles(constant uint* p, constant float* a, constant float* b,
                                  device float* c, threadgroup float* ta, threadgroup float* tb,
                                  uint3 wig, uint tid) {
    const uint n = p[0], m = p[1], k = p[2];
    const uint lda = p[5] >> 2, ldb = p[4] >> 2, ldc = p[6] >> 2;
    const uint batch = wig.z;
    const uint row0 = wig.y * TM, col0 = wig.x * TN;
    const uint group = tid >> 5, sub = tid & 31;
    const uint gr = (group >> 1) * 4, gc = (group & 1) * 4;   // 8x8 blocks per 32-lane group
    const uint sr = sub >> 2, sc = sub & 3;                   // 8x8 block, 4x4 register tiles
    float acc[2][2] = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    for (uint k0 = 0; k0 < k; k0 += kTile) {
        stage_tiles<TN, TM>(p, a, b, ta, tb, wig, tid, k0, n, m, k, lda, ldb, batch);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint c = 0; c < kTile; ++c) {
            const float av[2] = {ta[c * (TM + 1) + gr * 8 + sr * 2], ta[c * (TM + 1) + gr * 8 + sr * 2 + 1]};
            const float bv[2] = {tb[c * (TN + 1) + gc * 8 + sc * 2], tb[c * (TN + 1) + gc * 8 + sc * 2 + 1]};
            acc[0][0] = fma(av[0], bv[0], acc[0][0]);
            acc[0][1] = fma(av[0], bv[1], acc[0][1]);
            acc[1][0] = fma(av[1], bv[0], acc[1][0]);
            acc[1][1] = fma(av[1], bv[1], acc[1][1]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    // The workgroup's tile origin advances the result pointer once; the
    // per-thread offsets are local to the tile.
    device float* tile = c + (batch * (p[10] >> 2) + row0 * ldc + col0);
    const uint lr = gr * 8 + sr * 2, lc = gc * 8 + sc * 2;
    const uint row = row0 + lr, col = col0 + lc;
    if (!EDGE || row < m) {
        if (!EDGE || col < n) tile[lr * ldc + lc] = acc[0][0];
        if (!EDGE || col + 1 < n) tile[lr * ldc + lc + 1] = acc[0][1];
    }
    if (!EDGE || row + 1 < m) {
        if (!EDGE || col < n) tile[(lr + 1) * ldc + lc] = acc[1][0];
        if (!EDGE || col + 1 < n) tile[(lr + 1) * ldc + lc + 1] = acc[1][1];
    }
}

#define GEMM_PARAMETERS                                                                          \
    constant uint* params [[buffer(26)]], device float* out [[buffer(27)]],                       \
    constant float* a [[buffer(28)]], constant float* b [[buffer(29)]],                           \
    threadgroup float* tile_a [[threadgroup(0)]], threadgroup float* tile_b [[threadgroup(1)]],    \
    uint3 wig [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]]

kernel void NDArrayMatrixMultiplyNNA14(GEMM_PARAMETERS) {
    if (params[2] == 0)
        return;
    multiply_tiles<64, 64, false>(params, a, b, out, tile_a, tile_b, wig, tid);
}

kernel void NDArrayMatrixMultiplyNNA14_EdgeCase(GEMM_PARAMETERS) {
    if (params[2] == 0)
        return;
    multiply_tiles<64, 32, true>(params, a, b, out, tile_a, tile_b, wig, tid);
}

// Negative controls: same interface, not the recognised product.
// B stored [K, N] (k on the leading dimension): the NN layout, not yet proven.
kernel void gemm_nn_layout(constant uint* params [[buffer(26)]], device float* out [[buffer(27)]],
                           constant float* a [[buffer(28)]], constant float* b [[buffer(29)]],
                           threadgroup float* tile_a [[threadgroup(0)]],
                           threadgroup float* tile_b [[threadgroup(1)]],
                           uint3 wig [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]]) {
    const uint n = params[0], m = params[1], k = params[2];
    const uint lda = params[5] >> 2, ldb = params[4] >> 2, ldc = params[6] >> 2;
    for (uint k0 = 0; k0 < k; k0 += kTile) {
        for (uint i = tid; i < 32 * kTile; i += 128) {
            const uint r = i >> 4, c = i & 15, row = wig.y * 32 + r, kk = k0 + c;
            tile_a[c * 33 + r] = (row < m && kk < k) ? a[wig.z * (params[9] >> 2) + row * lda + kk] : 0.0f;
        }
        for (uint i = tid; i < 64 * kTile; i += 128) {
            const uint r = i >> 4, c = i & 15, col = wig.x * 64 + r, kk = k0 + c;
            tile_b[c * 68 + r] = (col < n && kk < k) ? b[wig.z * (params[8] >> 2) + kk * ldb + col] : 0.0f;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (tid < 32) {
            float acc = 0.0f;
            for (uint c = 0; c < kTile; ++c)
                acc = fma(tile_a[c * 33 + tid], tile_b[c * 68 + (tid & 7)], acc);
            if (wig.y * 32 + tid < m)
                out[wig.z * (params[10] >> 2) + (wig.y * 32 + tid) * ldc + wig.x * 64 + (tid & 7)] = acc;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}

// Reads the result first: beta != 0.
kernel void gemm_beta_read(constant uint* params [[buffer(26)]], device float* out [[buffer(27)]],
                           constant float* a [[buffer(28)]], constant float* b [[buffer(29)]],
                           uint3 wig [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]]) {
    const uint n = params[0], m = params[1], k = params[2];
    const uint lda = params[5] >> 2, ldb = params[4] >> 2, ldc = params[6] >> 2;
    const uint row = wig.y * 32 + tid, col = wig.x * 32;
    if (row < m && col < n) {
        float acc = out[wig.z * (params[10] >> 2) + row * ldc + col];
        for (uint kk = 0; kk < k; ++kk)
            acc = fma(a[wig.z * (params[9] >> 2) + row * lda + kk], b[wig.z * (params[8] >> 2) + col * ldb + kk], acc);
        out[wig.z * (params[10] >> 2) + row * ldc + col] = acc;
    }
}

// Scales the product by params[3]: an alpha the replacement cannot prove is 1.
kernel void gemm_alpha_scale(constant uint* params [[buffer(26)]], device float* out [[buffer(27)]],
                             constant float* a [[buffer(28)]], constant float* b [[buffer(29)]],
                             uint3 wig [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]]) {
    const uint n = params[0], m = params[1], k = params[2];
    const uint lda = params[5] >> 2, ldb = params[4] >> 2, ldc = params[6] >> 2;
    const uint row = wig.y * 32 + tid, col = wig.x * 32;
    if (row < m && col < n) {
        float acc = 0.0f;
        for (uint kk = 0; kk < k; ++kk)
            acc = fma(a[wig.z * (params[9] >> 2) + row * lda + kk], b[wig.z * (params[8] >> 2) + col * ldb + kk], acc);
        out[wig.z * (params[10] >> 2) + row * ldc + col] = acc * as_type<float>(params[3]);
    }
}

// Half-precision operands: not the FP32 product.
kernel void gemm_half_operands(constant uint* params [[buffer(26)]], device float* out [[buffer(27)]],
                               constant half* a [[buffer(28)]], constant half* b [[buffer(29)]],
                               uint3 wig [[threadgroup_position_in_grid]], uint tid [[thread_index_in_threadgroup]]) {
    const uint n = params[0], m = params[1], k = params[2];
    const uint lda = params[5] >> 1, ldb = params[4] >> 1, ldc = params[6] >> 2;
    const uint row = wig.y * 32 + tid, col = wig.x * 32;
    if (row < m && col < n) {
        float acc = 0.0f;
        for (uint kk = 0; kk < k; ++kk)
            acc = fma(float(a[wig.z * (params[9] >> 1) + row * lda + kk]),
                      float(b[wig.z * (params[8] >> 1) + col * ldb + kk]), acc);
        out[wig.z * (params[10] >> 2) + row * ldc + col] = acc;
    }
}
