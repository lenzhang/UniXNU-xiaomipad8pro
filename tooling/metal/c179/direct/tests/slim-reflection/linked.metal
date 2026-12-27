// SPDX-License-Identifier: MIT
// The function arguments.metal calls and does not hold.
#include <metal_stdlib>
using namespace metal;

[[visible]] float4 shade(float4 color, float2 at) { return color * at.xyxy; }
