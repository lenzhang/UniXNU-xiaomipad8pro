// SPDX-License-Identifier: MIT
// The library test-corpus.py wraps and breaks: one function of each stage, one with a function constant.
#include <metal_stdlib>
using namespace metal;

constant bool use_tint [[function_constant(7)]];

struct Point { float4 position [[position]]; float4 color; };

vertex Point corpus_vertex(uint id [[vertex_id]], constant float4 *positions [[buffer(0)]]) {
    return {positions[id], positions[id].wzyx};
}

fragment float4 constant_fragment(Point in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return use_tint ? in.color * tint + tint.wzyx : in.color;
}

kernel void corpus_kernel(device float4 *data [[buffer(0)]], uint id [[thread_position_in_grid]]) {
    data[id] = data[id] * data[id].wzyx + float(id);
}
