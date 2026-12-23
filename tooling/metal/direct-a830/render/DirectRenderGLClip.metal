// SPDX-License-Identifier: MIT
// W-093 round 6: quad_vs again, assembled by gl-language-air.sh into a module whose
// !air.language_version is Apple's OpenGL front end's ("OpenGL GLSL"): the shape of every
// vertex function Apple's GL renderer hands the device, whose z is GL's clip space.
#include <metal_stdlib>
using namespace metal;

struct Vertex {
    float4 position [[attribute(0)]];
    float2 uv [[attribute(3)]];
};

struct Varying {
    float4 position [[position]];
    float2 uv [[user(uv), center_perspective]];
};

vertex Varying gl_quad_vs(Vertex in [[stage_in]], constant float4 &offset [[buffer(1)]]) {
    return {in.position + offset, in.uv};
}
