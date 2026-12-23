// SPDX-License-Identifier: MIT
// Simdgroup-matrix forms that WebGPU's subgroup-matrix feature reaches through Tint's MSL and that
// the Direct translator did not lower before W-159: bfloat products (Tint spells a scalar product as
// a product with a diagonal matrix), and blocks through device pointers loaded from an argument
// buffer (Tint's argument-buffer mode, the struct at [[buffer(24)]] and the dynamic byte offset in
// the immediate data at [[buffer(30)]]). One simdgroup of 32 threads runs each kernel. The host
// test runs every kernel on the Mac GPU and on the translator's interpreter with the same inputs
// and compares the output bytes exactly.
#include <metal_stdlib>
using namespace metal;

// bfloat matrices stored in a float-typed array, as Tint stores two bf16 cells per u32 word.
#define BF(p, o) reinterpret_cast<device bfloat*>(reinterpret_cast<device char*>(p) + (o))
#define CBF(p, o) reinterpret_cast<const device bfloat*>(reinterpret_cast<const device char*>(p) + (o))

// G030 MatrixMultiplyAccumulate bf16 -> bf16, column major (transposed blocks): out = a * b + out.
kernel void bf16_mma_acc(const device float* in [[buffer(0)]], device float* out [[buffer(1)]]) {
  simdgroup_bfloat8x8 a, b, c, r;
  simdgroup_load(a, CBF(in, 0), 8, ulong2(0), true);
  simdgroup_load(b, CBF(in, 128), 8, ulong2(0), true);
  simdgroup_load(c, CBF(out, 0), 8, ulong2(0), true);
  simdgroup_multiply_accumulate(r, a, b, c);
  simdgroup_store(r, BF(out, 0), 8, ulong2(0), true);
}

// G030 MatrixMultiply bf16 -> bf16, row major, zero accumulator (simdgroup_multiply).
kernel void bf16_mma_zero(const device float* in [[buffer(0)]], device float* out [[buffer(1)]]) {
  simdgroup_bfloat8x8 a, b, r;
  simdgroup_load(a, CBF(in, 0), 8);
  simdgroup_load(b, CBF(in, 128), 8);
  simdgroup_multiply(r, a, b);
  simdgroup_store(r, BF(out, 0), 8);
}

// G031 MatrixScalar bf16: Tint lowers m * s and m + s to a product with diag(s) plus a filled
// accumulator.
kernel void bf16_scalar(const device float* in [[buffer(0)]], device float* out [[buffer(1)]]) {
  simdgroup_bfloat8x8 a, r;
  simdgroup_load(a, CBF(in, 0), 8, ulong2(0), true);
  simdgroup_multiply_accumulate(r, a, simdgroup_bfloat8x8(bfloat(3.0f)),
                                make_filled_simdgroup_matrix<bfloat, 8, 8>(bfloat(-2.0f)));
  simdgroup_store(r, BF(out, 0), 8, ulong2(0), true);
}

// bfloat product of non-integer cells: the result is rounded from the f32 sum once.
kernel void bf16_round(const device float* in [[buffer(0)]], device float* out [[buffer(1)]]) {
  simdgroup_bfloat8x8 a, b, c, r;
  simdgroup_load(a, CBF(in, 0), 8);
  simdgroup_load(b, CBF(in, 128), 8);
  simdgroup_load(c, CBF(in, 256), 8);
  simdgroup_multiply_accumulate(r, a, b, c);
  simdgroup_store(r, BF(out, 0), 8);
}

struct Out1 { device float* out [[id(0)]]; };
struct InOut { const device float* in [[id(0)]]; device float* out [[id(1)]]; };
struct InOutH { const device half* in [[id(0)]]; device half* out [[id(1)]]; };
struct InOutHF { const device half* in [[id(0)]]; device float* out [[id(1)]]; };
struct Immediate { uint pad; uint offset; uint stride; };

// G107 MatrixConstruct / G017 MatrixStore with offset through an argument-buffer pointer.
kernel void ab_f32_store(const constant Out1* ab [[buffer(24)]]) {
  simdgroup_float8x8 m = make_filled_simdgroup_matrix<float, 8, 8>(5.0f);
  simdgroup_store(m, &(*ab).out[16], 8);
  simdgroup_store(simdgroup_float8x8(-1.5f), &(*ab).out[80], 8, ulong2(0), true);
}

// G039 OutOfBounds: a block load through a loaded pointer displaced by a dynamic byte offset,
// its origin and stride clamped by Tint's bounds select, stored through the second member.
kernel void ab_f32_load_dyn(const constant InOut* ab [[buffer(24)]],
                            const constant Immediate* im [[buffer(30)]]) {
  InOut p = *ab;
  bool fits = 120u <= (*im).stride;
  simdgroup_float8x8 m;
  simdgroup_load(m, reinterpret_cast<const device float*>(reinterpret_cast<const device char*>(p.in) + (*im).offset)
                        + select(0u, 4u, fits),
                 ulong(select(8u, 16u, fits)), ulong2(0), true);
  simdgroup_store(m, &p.out[64], 8, ulong2(0), true);
}

// G030 argument-buffer f16 product (accumulator loaded from the output) and a runtime stride.
kernel void ab_f16_mma(const constant InOutH* ab [[buffer(24)]], const constant Immediate* im [[buffer(30)]]) {
  InOutH p = *ab;
  simdgroup_half8x8 a, b, c, r;
  simdgroup_load(a, p.in, (*im).stride, ulong2(0), false);
  simdgroup_load(b, p.in + 64, 8);
  simdgroup_load(c, p.out, 8);
  simdgroup_multiply_accumulate(r, a, b, c);
  simdgroup_store(r, p.out, 8);
}

// MixedPrecisionPreservesF32Precision through argument-buffer pointers: half factors, float sum.
kernel void ab_f16_f32_mma(const constant InOutHF* ab [[buffer(24)]]) {
  InOutHF p = *ab;
  simdgroup_half8x8 a, b;
  simdgroup_float8x8 c, r;
  simdgroup_load(a, p.in, 8, ulong2(0), true);
  simdgroup_load(b, p.in + 64, 8, ulong2(0), true);
  simdgroup_load(c, p.out, 8, ulong2(0), true);
  simdgroup_multiply_accumulate(r, a, b, c);
  simdgroup_store(r, p.out, 8, ulong2(0), true);
}

// G030 argument-buffer bf16 product.
kernel void ab_bf16_mma(const constant InOut* ab [[buffer(24)]]) {
  InOut p = *ab;
  simdgroup_bfloat8x8 a, b, c, r;
  simdgroup_load(a, CBF(p.in, 0), 8);
  simdgroup_load(b, CBF(p.in, 128), 8);
  simdgroup_load(c, CBF(p.out, 0), 8);
  simdgroup_multiply_accumulate(r, a, b, c);
  simdgroup_store(r, BF(p.out, 0), 8);
}

// G108 WorkgroupLoadStore: device -> threadgroup by plain stores, a threadgroup block load, and a
// block store through the argument buffer's output pointer.
kernel void ab_tg_roundtrip(const constant InOut* ab [[buffer(24)]], uint t [[thread_index_in_threadgroup]]) {
  threadgroup float tg[64];
  InOut p = *ab;
  for (uint i = t; i < 64; i += 32) tg[i] = p.in[i];
  threadgroup_barrier(mem_flags::mem_threadgroup);
  simdgroup_float8x8 m;
  simdgroup_load(m, tg, 8, ulong2(0), true);
  simdgroup_store(m, p.out, 8, ulong2(1, 0), false);
}
