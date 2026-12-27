// SPDX-License-Identifier: MIT
#include <simd/simd.h>
#include <bit>
#include <cmath>
namespace cpu {
using namespace simd;
using std::min;
using std::max;
using uint = unsigned;
using ulong = uint64_t;
using bool3 = simd_int3;
using GpuBvhParameters = piano::a830::rt::GpuBvhParameters;
template<class To, class From> To as_type(From value) { return std::bit_cast<To>(value); }
simd_int4 isfinite(float4 v) { return (abs(v) < INFINITY); }
float3 select(float3 a, float3 b, bool3 mask) { return mask ? b : a; }
#define uint2(...) simd_make_uint2(__VA_ARGS__)
#define uint3(...) simd_make_uint3(__VA_ARGS__)
#define uint4(...) simd_make_uint4(__VA_ARGS__)
#define float2(...) simd_make_float2(__VA_ARGS__)
#define float3(...) simd_make_float3(__VA_ARGS__)
#define float4(...) simd_make_float4(__VA_ARGS__)
#include "kernels.inc"
#undef float4
#undef float3
#undef float2
#undef uint4
#undef uint3
#undef uint2
}
