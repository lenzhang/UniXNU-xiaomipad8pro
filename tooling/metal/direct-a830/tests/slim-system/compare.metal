// SPDX-License-Identifier: MIT
// Depth comparison where Metal allows it: a kernel's own textures and samplers, a sampler written in the
// shader, and an argument buffer's, in a kernel and in a fragment function.
#include <metal_stdlib>
using namespace metal;

constexpr sampler nearer(coord::normalized, filter::linear, address::clamp_to_edge, compare_func::less_equal);
constexpr sampler outside(coord::normalized, address::clamp_to_border, border_color::opaque_white, compare_func::greater);
constexpr sampler framed(coord::normalized, address::clamp_to_border, border_color::opaque_black);
constexpr sampler farthest(coord::normalized, filter::linear, reduction::maximum);

struct Shadow {
    depth2d<float> map [[id(0)]];
    sampler how [[id(1)]];
};

kernel void bound(depth2d<float> map [[texture(0)]], sampler how [[sampler(0)]], constant float4 *points [[buffer(0)]],
                  device float *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = map.sample_compare(how, points[at].xy, points[at].z, level(0));
}
kernel void written(depth2d<float> map [[texture(0)]], constant float4 *points [[buffer(0)]],
                    device float *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = map.sample_compare(nearer, points[at].xy, points[at].z, level(0));
}
kernel void bordered(depth2d_array<float> map [[texture(0)]], constant float4 *points [[buffer(0)]],
                     device float *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = map.sample_compare(outside, points[at].xy, uint(points[at].w), points[at].z, level(0));
}
kernel void gathered(depthcube<float> map [[texture(0)]], constant float4 *points [[buffer(0)]],
                     device float4 *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = map.gather_compare(nearer, points[at].xyz, points[at].w);
}
kernel void argument(constant Shadow &shadow [[buffer(2)]], constant float4 *points [[buffer(0)]],
                     device float *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = shadow.map.sample_compare(shadow.how, points[at].xy, points[at].z, level(0));
}
fragment float4 argument_fragment(constant Shadow &shadow [[buffer(2)]], float4 position [[position]]) {
    return shadow.map.sample_compare(shadow.how, position.xy / 64, position.z);
}
kernel void edge(texture2d<float> image [[texture(0)]], constant float4 *points [[buffer(0)]],
                 device float4 *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = image.sample(framed, points[at].xy, level(0));
}
kernel void reduced(texture2d<float> image [[texture(0)]], constant float4 *points [[buffer(0)]],
                    device float4 *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    out[at] = image.sample(farthest, points[at].xy, level(0));
}
