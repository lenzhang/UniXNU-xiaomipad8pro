// SPDX-License-Identifier: MIT
// One kernel per function: `f_` on float, `v_` on float4 lanes of the same operand rows. Compiled twice: as MLX
// compiles its kernels (-fno-fast-math) and with fast math. The runner (host.cpp) and the GPU readback
// (readback.mm) bind x at 0, y at 1 and the result at 2.
#include <metal_stdlib>
using namespace metal;

#define ONE(name, expr) \
    kernel void f_##name(device const float *a [[buffer(0)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) \
        { float x = a[i]; r[i] = expr; } \
    kernel void v_##name(device const float4 *a [[buffer(0)]], device float4 *r [[buffer(2)]], uint i [[thread_position_in_grid]]) \
        { float4 x = a[i]; r[i] = expr; }
#define TWO(name, expr) \
    kernel void f_##name(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) \
        { float x = a[i], y = b[i]; r[i] = expr; } \
    kernel void v_##name(device const float4 *a [[buffer(0)]], device const float4 *b [[buffer(1)]], device float4 *r [[buffer(2)]], uint i [[thread_position_in_grid]]) \
        { float4 x = a[i], y = b[i]; r[i] = expr; }

TWO(div, x / y)
TWO(fmod, fmod(x, y))
TWO(pow, pow(x, y))
TWO(powr, powr(x, y))
TWO(atan2, atan2(x, y))
ONE(sqrt, sqrt(x))
ONE(exp, exp(x))
ONE(exp10, exp10(x))
ONE(sinh, sinh(x))
ONE(cosh, cosh(x))
ONE(tanh, tanh(x))
ONE(asinh, asinh(x))
ONE(acosh, acosh(x))
ONE(atanh, atanh(x))
ONE(asin, asin(x))
ONE(acos, acos(x))
ONE(atan, atan(x))
ONE(sin, sin(x))
ONE(cos, cos(x))
ONE(tan, tan(x))
ONE(sinpi, sinpi(x))
ONE(cospi, cospi(x))
ONE(tanpi, tanpi(x))
// Precise functions that stay the device's instruction: no host run can say how exact it is.
ONE(exp2, exp2(x))
ONE(log, log(x))
ONE(log2, log2(x))
ONE(log10, log10(x))
ONE(rsqrt, rsqrt(x))
// The gradient of x^y: 12 at (2, 3).
TWO(grad, y * pow(x, y - 1))

// Both results of sincos, the sine in x.
kernel void sincos_pair(device const float *a [[buffer(0)]], device float2 *r [[buffer(2)]], uint i [[thread_position_in_grid]])
{
    float c, s = sincos(a[i], c);
    r[i] = float2(s, c);
}

// Two half quotients of one row: the halves of a word.
kernel void half_div(device const uint *a [[buffer(0)]], device const uint *b [[buffer(1)]], device uint *r [[buffer(2)]], uint i [[thread_position_in_grid]])
{
    r[i] = as_type<uint>(as_type<half2>(a[i]) / as_type<half2>(b[i]));
}

// The fast functions named in a precise module, and the precise ones in a fast module.
#define NAMED(name) \
    kernel void fast_##name(device const float *a [[buffer(0)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) { r[i] = fast::name(a[i]); } \
    kernel void precise_##name(device const float *a [[buffer(0)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) { r[i] = precise::name(a[i]); }
NAMED(sin)
NAMED(cos)
NAMED(exp)
NAMED(sqrt)
kernel void precise_div(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) { r[i] = precise::divide(a[i], b[i]); }
kernel void fast_div(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]], device float *r [[buffer(2)]], uint i [[thread_position_in_grid]]) { r[i] = fast::divide(a[i], b[i]); }
