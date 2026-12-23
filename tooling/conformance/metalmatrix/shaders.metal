// SPDX-License-Identifier: GPL-2.0-or-later
// mtlmatrix shaders: compiled at run time from source by the device under test (the app path), so the same text exercises the
// Mac's compiler and ours. Geometry is in pixels of the target; every edge avoids pixel centres (see mtlmatrix.m).
#include <metal_stdlib>
using namespace metal;

struct VIn { float2 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };
struct U { float2 size; float psize; float z; float4 tint; float2 instStep; float2 pad; };
struct VOut { float4 pos [[position]]; float4 col; float psize [[point_size]]; };
struct VOutFlat { float4 pos [[position]]; float4 col [[flat]]; float psize [[point_size]]; };

static float4 toNdc(float2 p, constant U& u) { return float4(p.x / u.size.x * 2.0 - 1.0, 1.0 - p.y / u.size.y * 2.0, u.z, 1.0); }

vertex VOut vs_basic(VIn in [[stage_in]], constant U& u [[buffer(1)]], uint iid [[instance_id]], uint bi [[base_instance]]) {
  VOut o;
  float fi = float(iid);
  o.pos = toNdc(in.pos + u.instStep * fi, u);
  o.col = float4(in.col.r, fract(in.col.g + 0.125 * fi), in.col.b, in.col.a) * u.tint;
  o.psize = u.psize;
  return o;
}

// vertex-format probe: one flat triangle per vertex record, colour = the attribute as the shader sees it
struct VInF { float2 pos [[attribute(0)]]; float4 a [[attribute(2)]]; };
struct VInU { float2 pos [[attribute(0)]]; uint4 a [[attribute(2)]]; };
struct VInI { float2 pos [[attribute(0)]]; int4 a [[attribute(2)]]; };
vertex VOutFlat vs_attr_f(VInF in [[stage_in]], constant U& u [[buffer(1)]]) {
  VOutFlat o; o.pos = toNdc(in.pos, u); o.col = in.a; o.psize = 1.0; return o;
}
vertex VOutFlat vs_attr_u(VInU in [[stage_in]], constant U& u [[buffer(1)]]) {
  VOutFlat o; o.pos = toNdc(in.pos, u); o.col = float4(in.a) / 1024.0; o.psize = 1.0; return o;
}
vertex VOutFlat vs_attr_i(VInI in [[stage_in]], constant U& u [[buffer(1)]]) {
  VOutFlat o; o.pos = toNdc(in.pos, u); o.col = float4(in.a) / 1024.0; o.psize = 1.0; return o;
}
// buffer-fetch vertex shader (no vertex descriptor): vertex_id addressing, the path argument-buffer apps use
vertex VOut vs_fetch(uint vid [[vertex_id]], const device float4* v [[buffer(0)]], constant U& u [[buffer(1)]]) {
  VOut o; float4 r = v[vid * 2]; o.pos = toNdc(r.xy, u); o.col = v[vid * 2 + 1]; o.psize = u.psize; return o;
}

fragment float4 fs_color(VOut in [[stage_in]]) { return in.col; }
fragment float4 fs_flat(VOutFlat in [[stage_in]]) { return in.col; }
fragment uint4 fs_uint(VOut in [[stage_in]]) { return uint4(in.col * 3.0 + 0.5); }   // 0..3: fits every integer format (2-bit alpha too)
fragment int4 fs_int(VOut in [[stage_in]]) { return int4(in.col * 3.0 + 0.5) - int4(1); }
fragment float4 fs_pointcoord(VOut in [[stage_in]], float2 pc [[point_coord]]) { return float4(pc, 0.0, 1.0); }
struct MRT4 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment MRT4 fs_mrt4(VOut in [[stage_in]]) {
  MRT4 o; o.c0 = in.col; o.c1 = in.col.gbra; o.c2 = float4(1.0) - in.col; o.c3 = float4(in.col.r * 0.5, 0.25, 0.75, 1.0); return o;
}
struct MaskOut { float4 c [[color(0)]]; uint m [[sample_mask]]; };
fragment MaskOut fs_samplemask(VOut in [[stage_in]]) { MaskOut o; o.c = in.col; o.m = 0x5; return o; }
struct DepthOut { float4 c [[color(0)]]; float d [[depth(any)]]; };
fragment DepthOut fs_depthout(VOut in [[stage_in]]) { DepthOut o; o.c = in.col; o.d = in.col.r; return o; }
fragment float4 fs_discard(VOut in [[stage_in]]) { if (fmod(floor(in.pos.x), 2.0) == 0.0) discard_fragment(); return in.col; }
fragment float4 fs_frontface(VOut in [[stage_in]], bool ff [[front_facing]]) { return ff ? float4(0, 1, 0, 1) : float4(1, 0, 1, 1); }

// texture sampling in the fragment stage; uv from the pixel position
struct TU { float2 size; float2 scale; float2 offset; float lod; float layer; float bias; float cmpRef; float2 pad; };
fragment float4 fs_tex(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.sample(s, uv, level(u.lod));
}
fragment float4 fs_tex_bias(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.sample(s, uv, bias(u.bias));
}
fragment float4 fs_tex_grad(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.sample(s, uv);
}
fragment float4 fs_tex_read(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], constant TU& u [[buffer(0)]]) {
  uint2 c = uint2(in.pos.xy) % uint2(t.get_width(), t.get_height()); return t.read(c, uint(u.lod));
}
fragment float4 fs_tex_readu(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
  uint2 c = uint2(in.pos.xy) % uint2(t.get_width(), t.get_height()); return float4(t.read(c)) / 255.0;
}
fragment float4 fs_tex_readi(VOut in [[stage_in]], texture2d<int> t [[texture(0)]]) {
  uint2 c = uint2(in.pos.xy) % uint2(t.get_width(), t.get_height()); return float4(t.read(c)) / 127.0;
}
fragment float4 fs_tex_array(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.sample(s, uv, uint(u.layer), level(u.lod));
}
fragment float4 fs_tex_cube(VOut in [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * 2.0 - 1.0;
  float3 dirs[6] = { float3(1, -uv.y, -uv.x), float3(-1, -uv.y, uv.x), float3(uv.x, 1, uv.y), float3(uv.x, -1, -uv.y),
                     float3(uv.x, -uv.y, 1), float3(-uv.x, -uv.y, -1) };
  return t.sample(s, dirs[uint(u.layer) % 6], level(u.lod));
}
fragment float4 fs_tex_3d(VOut in [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.sample(s, float3(uv, u.layer), level(u.lod));
}
fragment float4 fs_tex_cmp(VOut in [[stage_in]], depth2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; float r = t.sample_compare(s, uv, u.cmpRef, level(0)); return float4(r, r, r, 1);
}
fragment float4 fs_tex_depthread(VOut in [[stage_in]], depth2d<float> t [[texture(0)]]) {
  uint2 c = uint2(in.pos.xy) % uint2(t.get_width(), t.get_height()); float d = t.read(c); return float4(d, d, d, 1);
}
fragment float4 fs_tex_gather(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant TU& u [[buffer(0)]]) {
  float2 uv = in.pos.xy / u.size * u.scale + u.offset; return t.gather(s, uv, int2(0), component::y);
}

// compute
kernel void k_index(device uint* out [[buffer(0)]], uint gid [[thread_position_in_grid]], uint lid [[thread_index_in_threadgroup]],
                    uint tg [[threadgroup_position_in_grid]], constant uint& n [[buffer(1)]]) {
  if (gid < n) out[gid] = gid * 3u + lid * 7u + tg * 11u;
}
kernel void k_index2d(device uint* out [[buffer(0)]], uint2 gid [[thread_position_in_grid]], uint2 gs [[threads_per_grid]]) {
  out[gid.y * gs.x + gid.x] = gid.x * 1000u + gid.y;
}
kernel void k_atomic(device atomic_uint* c [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
  atomic_fetch_add_explicit(&c[gid % 16u], 1u, memory_order_relaxed);
  atomic_fetch_max_explicit(&c[16], gid, memory_order_relaxed);
  atomic_fetch_min_explicit(&c[17], gid + 5u, memory_order_relaxed);
  atomic_fetch_or_explicit(&c[18], 1u << (gid % 32u), memory_order_relaxed);
}
kernel void k_tgreduce(device uint* out [[buffer(0)]], threadgroup uint* sh [[threadgroup(0)]], uint lid [[thread_index_in_threadgroup]],
                       uint tsz [[threads_per_threadgroup]], uint tg [[threadgroup_position_in_grid]]) {
  sh[lid] = lid + tg * 1000u;
  threadgroup_barrier(mem_flags::mem_threadgroup);
  for (uint s = tsz / 2; s > 0; s >>= 1) {
    if (lid < s) sh[lid] += sh[lid + s];
    threadgroup_barrier(mem_flags::mem_threadgroup);
  }
  if (lid == 0) out[tg] = sh[0];
}
// SIMD-group functions checked against what the same lane computes from its own simd width: 1 = right, independent of width
kernel void k_simd(device uint* out [[buffer(0)]], uint gid [[thread_position_in_grid]], uint lane [[thread_index_in_simdgroup]],
                   uint w [[threads_per_simdgroup]]) {
  uint s = simd_sum(lane);
  uint p = simd_prefix_exclusive_sum(1u);
  uint x = simd_shuffle_xor(lane, 1u);
  uint b = simd_broadcast(lane * 3u, 2u);
  uint mx = simd_max(lane);
  bool a = simd_all(true) && simd_any(lane == 0u);
  out[gid] = ((s == w * (w - 1) / 2) && p == lane && x == (lane ^ 1u) && b == 6u && mx == w - 1 && a) ? 1u : 0u;
}
kernel void k_texwrite(texture2d<float, access::write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x < t.get_width() && gid.y < t.get_height())
    t.write(float4(float(gid.x) / 32.0, float(gid.y) / 32.0, float((gid.x + gid.y) % 7u) / 7.0, 1.0), gid);
}
kernel void k_texwriteu(texture2d<uint, access::write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x < t.get_width() && gid.y < t.get_height()) t.write(uint4(gid.x, gid.y, gid.x ^ gid.y, 7u), gid);
}
kernel void k_texread(texture2d<float, access::read> t [[texture(0)]], device float4* out [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
  if (gid.x < t.get_width() && gid.y < t.get_height()) out[gid.y * t.get_width() + gid.x] = t.read(gid);
}
kernel void k_texsample(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float4* out [[buffer(0)]],
                        uint2 gid [[thread_position_in_grid]], uint2 gs [[threads_per_grid]]) {
  float2 uv = (float2(gid) + 0.5) / float2(gs); out[gid.y * gs.x + gid.x] = t.sample(s, uv, level(0.0));
}
kernel void k_bytes(device uint* out [[buffer(0)]], constant uint* in [[buffer(1)]], constant uint& n [[buffer(2)]], uint gid [[thread_position_in_grid]]) {
  if (gid < n) out[gid] = in[gid] * 2u + 1u;
}
kernel void k_offset(device uint* out [[buffer(0)]], const device uint* in [[buffer(1)]], uint gid [[thread_position_in_grid]]) {
  out[gid] = in[gid] + 100u;
}
kernel void k_math(device float* out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
  float x = float(gid) * 0.37 - 5.0;
  out[gid * 8 + 0] = sin(x); out[gid * 8 + 1] = exp2(x * 0.5); out[gid * 8 + 2] = sqrt(abs(x));
  out[gid * 8 + 3] = fma(x, 1.5, 0.25); out[gid * 8 + 4] = float(int(x * 3.0) / 7); out[gid * 8 + 5] = float(uint(abs(x) * 100.0) % 13u);
  out[gid * 8 + 6] = half(x) * half(0.5); out[gid * 8 + 7] = clamp(x, -1.0, 2.0);
}
struct ArgBuf { device uint* out; constant uint* in; texture2d<float> tex; uint n; };
kernel void k_argbuf(device ArgBuf& ab [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
  if (gid < ab.n) ab.out[gid] = ab.in[gid] + uint(ab.tex.read(uint2(gid % 4u, 0)).r * 255.0 + 0.5);
}
