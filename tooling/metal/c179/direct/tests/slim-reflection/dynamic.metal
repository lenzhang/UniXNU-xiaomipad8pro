// SPDX-License-Identifier: MIT
// A kernel that takes a function from a dynamic library, and that library (with LIBRARY).
#include <metal_stdlib>
using namespace metal;

#ifdef LIBRARY
float4 tone(float4 color, texture2d<float, access::write> out) { out.write(color, uint2(0)); return color * 2; }
#else
extern float4 tone(float4 color, texture2d<float, access::write> out);
struct Images { texture2d<float> first [[id(0)]]; texture2d<float> second [[id(2)]]; };
kernel void preloaded(texture2d<float> in [[texture(0)]], texture2d<float, access::write> out [[texture(1)]],
                      constant Images& images [[buffer(1)]], device float4* result [[buffer(0)]],
                      uint2 id [[thread_position_in_grid]])
{
    result[id.x] = tone(in.read(id) + images.second.read(id), out);
}
#endif
