// SPDX-License-Identifier: GPL-2.0-or-later
#include <metal_stdlib>
using namespace metal;

[[stitchable]] float sum2(float a, float b) { return a + b; }
[[stitchable]] float product2(float a, float b) { return a * b; }

[[visible]] float fused(float a, float b, float c);
[[visible]] float fused4(float a, float b, float c, float d);

kernel void stitch_caller(device float *out [[buffer(0)]], constant float *in [[buffer(1)]]) {
    out[0] = fused(in[0], in[1], in[2]);
}

kernel void stitch_caller4(device float *out [[buffer(0)]], constant float *in [[buffer(1)]]) {
    out[0] = fused4(in[0], in[1], in[2], in[3]);
}

[[visible]] float source_fused(float a, float b);
[[visible]] float source_chained(float a, float b);

kernel void source_caller(device float *out [[buffer(0)]], constant float *in [[buffer(1)]]) {
    out[0] = source_fused(in[0], in[1]);
}

kernel void source_chained_caller(device float *out [[buffer(0)]], constant float *in [[buffer(1)]]) {
    out[0] = source_chained(in[0], in[1]);
}

kernel void icb_value(device uint *out [[buffer(0)]]) {
    out[0] = 17;
}
