#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; float2 t; };
vertex V cost_vs(uint i [[vertex_id]], constant float4* b [[buffer(0)]]) { float2 q = float2(i & 1, i >> 1 & 1); return {float4(q * 2 - 1 + b[i & 3].xy, 0, 1), q}; }
fragment float4 cost_fs(V v [[stage_in]], constant float4* b [[buffer(0)]], texture2d<float> x [[texture(0)]], texture2d<float> y [[texture(1)]], sampler s [[sampler(0)]]) { return x.sample(s, v.t) * b[0] + y.sample(s, v.t); }
