// SPDX-License-Identifier: MIT
// General 8x8 products that no specialized GEMM recognizer names. The 32 threads of a simdgroup
// hold a matrix together, two cells each. host.sh compiles this four times: strict and with fast
// math, each for the AIR 2.7 and the AIR 2.8 form of the block operations.
#include <metal_stdlib>
using namespace metal;

#define MATRIX(T) simdgroup_matrix<T, 8, 8>
#define OPERANDS(R, A, B, C)                                                                       \
    const device A *a [[buffer(0)]], const device B *b [[buffer(1)]],                              \
    const device C *c [[buffer(2)]], device R *out [[buffer(3)]]

#define MAC(name, R, A, B, C)                                                                      \
kernel void name(OPERANDS(R, A, B, C)) {                                                           \
    MATRIX(A) x;                                                                                   \
    MATRIX(B) y;                                                                                   \
    MATRIX(C) z;                                                                                   \
    MATRIX(R) r;                                                                                   \
    simdgroup_load(x, a, 8);                                                                       \
    simdgroup_load(y, b, 8);                                                                       \
    simdgroup_load(z, c, 8);                                                                       \
    simdgroup_multiply_accumulate(r, x, y, z);                                                     \
    simdgroup_store(r, out, 8);                                                                    \
}

MAC(mac_f32, float, float, float, float)
MAC(mac_f16, half, half, half, half)
MAC(mac_bf16, bfloat, bfloat, bfloat, bfloat)
MAC(mac_f16_f32, float, half, half, float)
MAC(mac_bf16_f32, float, bfloat, bfloat, float)
MAC(mac_f32_f16, float, float, half, float)

// Each simdgroup has its own planes, 176 elements apart, inside padding: A in rows of 11 from
// column 2 of row 1, B transposed in rows of 13 from column 3, the result in rows of 12.
kernel void mac_padded(OPERANDS(float, float, float, float), uint g [[simdgroup_index_in_threadgroup]]) {
    simdgroup_float8x8 x, y, z, r;
    simdgroup_load(x, a + 176 * g, 11, ulong2(2, 1));
    simdgroup_load(y, b + 176 * g, 13, ulong2(3, 1), true);
    simdgroup_load(z, c + 64 * g, 8);
    simdgroup_multiply_accumulate(r, x, y, z);
    simdgroup_store(r, out + 176 * g, 12, ulong2(1, 2));
}

// Orientation known only at run time: a negative cell in the padding before a plane turns it.
kernel void mac_turned(OPERANDS(float, float, float, float)) {
    simdgroup_float8x8 x, y, z, r;
    simdgroup_load(x, a, 11, ulong2(2, 1), a[0] < 0);
    simdgroup_load(y, b, 13, ulong2(3, 1), b[0] < 0);
    simdgroup_load(z, c, 8);
    simdgroup_multiply_accumulate(r, x, y, z);
    simdgroup_store(r, out, 12, ulong2(1, 2), a[1] < 0);
}

// Both factors made by the lanes themselves from their numbers, and the result read back by lane.
// A load and a store that agree on a wrong place for the cells would not show here.
kernel void mac_authored(OPERANDS(float, float, float, float), uint t [[thread_index_in_simdgroup]]) {
    const uint row = (t >> 1 & 3) | (t >> 4) << 2, col = (t >> 3 & 1) << 2 | (t & 1) << 1;
    simdgroup_float8x8 x, y, z, r;
    for (ushort i = 0; i < 2; ++i) {
        x.thread_elements()[i] = a[8 * row + col + i];
        y.thread_elements()[i] = b[8 * row + col + i];
        z.thread_elements()[i] = c[8 * row + col + i];
    }
    simdgroup_multiply_accumulate(r, x, y, z);
    out[8 * row + col] = r.thread_elements()[0];
    out[8 * row + col + 1] = r.thread_elements()[1];
}

// A diagonal and a filled matrix: out = a * diag(b[0]) + fill(c[0]).
kernel void mac_scaled(OPERANDS(float, float, float, float)) {
    simdgroup_float8x8 x, r;
    simdgroup_load(x, a, 8);
    simdgroup_multiply_accumulate(r, x, simdgroup_float8x8(b[0]),
                                  make_filled_simdgroup_matrix<float, 8, 8>(c[0]));
    simdgroup_store(r, out, 8);
}

// Threadgroup memory on both sides of the product.
kernel void mac_local(OPERANDS(float, float, float, float), uint t [[thread_index_in_threadgroup]]) {
    threadgroup float x[64], y[64], z[64];
    for (uint i = t; i < 64; i += 32) {
        x[i] = a[i];
        y[i] = b[i];
        z[i] = c[i];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    simdgroup_float8x8 l, r, s;
    simdgroup_load(l, x, 8);
    simdgroup_load(r, y, 8);
    simdgroup_load(s, z, 8);
    simdgroup_multiply_accumulate(s, l, r, s);
    simdgroup_store(s, z, 8);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i = t; i < 64; i += 32)
        out[i] = z[i];
}

// Only the threads whose bit of c[64] is set run the product. Metal reads the others as zero.
kernel void mac_live(OPERANDS(float, float, float, float), uint t [[thread_index_in_simdgroup]]) {
    simdgroup_float8x8 x, y, z, r;
    simdgroup_load(x, a, 8);
    simdgroup_load(y, b, 8);
    simdgroup_load(z, c, 8);
    if (as_type<uint>(c[64]) >> t & 1) {
        simdgroup_multiply_accumulate(r, x, y, z);
        out[2 * t] = r.thread_elements()[0];
        out[2 * t + 1] = r.thread_elements()[1];
    }
}

// Four products that share a row of A and a sum, as an unrolled GEMM has them: 8x32 by 32x8.
kernel void mac_chain(OPERANDS(float, float, float, float)) {
    simdgroup_float8x8 x, y, s;
    simdgroup_load(s, c, 8);
    for (ushort k = 0; k < 4; ++k) {
        simdgroup_load(x, a + 8 * k, 32);
        simdgroup_load(y, b + 64 * k, 8);
        simdgroup_multiply_accumulate(s, x, y, s);
    }
    simdgroup_store(s, out, 8);
}

// The lane the exchanges count on is the hardware's: every thread names itself, then its partner
// at each distance the products use. A threadgroup at the edge of a grid has fewer threads.
kernel void lanes(device uint *out [[buffer(0)]], uint i [[thread_index_in_threadgroup]],
                  uint t [[thread_index_in_simdgroup]], uint g [[simdgroup_index_in_threadgroup]]) {
    const uint me = 0x100 | g << 5 | t;
    device uint *mine = out + 12 * i;
    mine[0] = me;
    mine[1] = simd_shuffle_xor(me, ushort(1));
    mine[2] = simd_shuffle_xor(me, ushort(8));
    mine[3] = simd_shuffle_xor(me, ushort(9));
    for (ushort n = 1; n < 8; ++n)
        mine[3 + n] = simd_shuffle_xor(me, ushort((n & 3) << 1 | (n & 4) << 2));
    mine[11] = 0;
}
