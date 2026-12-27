// SPDX-License-Identifier: MIT
// Compile only. Run in the AIR suite's SPIR-V interpreter, one or two logical 32-lane groups.
#include <metal_stdlib>
using namespace metal;

kernel void pairs(const device float *x [[buffer(0)]], device float *out [[buffer(1)]],
                  uint t [[thread_index_in_simdgroup]]) {
    simdgroup_float8x8 m;
    simdgroup_load(m, x, 11, ulong2(2, 1));
    out[2*t] = m.thread_elements()[0];
    out[2*t+1] = m.thread_elements()[1];
}

kernel void maxima(const device int *x [[buffer(0)]], device uint *out [[buffer(1)]],
                   uint t [[thread_index_in_simdgroup]]) {
    int best = x[t];
    uint at = t;
    out[2*t] = simd_shuffle_up(t, 1);
    out[2*t+1] = simd_shuffle_down(t, 1);
    for (ushort step = 16; step; step >>= 1) {
        int value = simd_shuffle_down(best, step);
        uint pos = simd_shuffle_down(at, step);
        if (value > best || (value == best && pos < at)) {
            best = value;
            at = pos;
        }
    }
    if (t == 0) out[64] = at;
}

// Scalar indexing across a private array of vector products. The offset
// depends on the input to keep both the real and imaginary reads dynamic.
kernel void products(const device float2 *x [[buffer(0)]], device float2 *out [[buffer(1)]],
                     uint t [[thread_index_in_threadgroup]]) {
    uint2 words[4];
    for (uint i = 0; i < 4; ++i) {
        float2 a = x[t+i], b = x[35+i];
        words[i] = as_type<uint2>(float2(a.x*b.x-a.y*b.y, a.x*b.y+a.y*b.x));
    }
    thread uint *flat = reinterpret_cast<thread uint *>(words);
    uint p = (t + uint(abs(x[t].x))) & 3;
    out[t] = float2(as_type<float>(flat[2*p]), as_type<float>(flat[2*p+1]));
}

kernel void rounding(const device float *x [[buffer(0)]], device float *out [[buffer(1)]],
                     uint t [[thread_index_in_threadgroup]]) {
    float a = x[t], b = x[32], c = x[33];
    out[2*t] = fma(a, b, c);
    out[2*t+1] = a*b+c;
}

kernel void functions(const device float2 *x [[buffer(0)]], device float4 *out [[buffer(1)]],
                      uint t [[thread_index_in_threadgroup]]) {
    float2 a = x[t];
    out[t] = float4(sin(a.x), exp(a.x), pow(a.x, a.y), 4*pow(a.x, a.y));
}

// 8x4 input, 2x3 cross-correlation, top=1 and left=2. Pad with zero.
// Form the signed start before testing each tap. Only access valid cells.
kernel void padded(const device float *x [[buffer(0)]], device float *out [[buffer(1)]],
                   uint t [[thread_index_in_threadgroup]]) {
    int col = int(t % 8)-2, row = int(t / 8)-1;
    int start = row*8+col;
    float sum = 0;
    for (int y = 0; y < 2; ++y)
        for (int z = 0; z < 3; ++z)
            if (row+y >= 0 && col+z >= 0)
                sum += x[start+8*y+z] * x[32+3*y+z];
    out[t] = sum;
}

// Matting layer 0 reduction. A single row of a pixel-coordinate texture.
kernel void matting(texture2d<float> src [[texture(0)]], device float *out [[buffer(1)]],
                    uint t [[thread_index_in_threadgroup]]) {
    constexpr sampler s(coord::pixel, address::clamp_to_zero, filter::nearest);
    out[t] = src.sample(s, float2(t+66, 0)).x;
}

// Two independent 5x13 by 13x7 products, each padded to 8x16 by 16x8.
kernel void rect_mma(const device float *x [[buffer(0)]], device float *out [[buffer(1)]],
                     uint group [[simdgroup_index_in_threadgroup]]) {
    const device float *a = x + group * 256;
    const device float *b = a + 128;
    simdgroup_float8x8 left, right, first, result;
    simdgroup_load(left, a, 16);
    simdgroup_load(right, b, 8);
    simdgroup_multiply(first, left, right);
    simdgroup_load(left, a + 8, 16);
    simdgroup_load(right, b + 64, 8);
    simdgroup_multiply_accumulate(result, left, right, first);
    simdgroup_store(result, out + group * 64, 8);
}

kernel void reductions(const device int *x [[buffer(0)]], device int4 *out [[buffer(1)]],
                       uint t [[thread_index_in_threadgroup]]) {
    int v = x[t];
    out[t] = int4(simd_min(v), simd_max(v), simd_sum(v), simd_prefix_exclusive_sum(v));
}
