/* SPDX-License-Identifier: MIT */
#pragma once

// Execute the Metal fixture on the CPU as an additional mock transport
// completion. The Apple reference cases still exercise the compiled library.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace mipmap_host {

using uint = uint32_t;
using float2 = float __attribute__((ext_vector_type(2)));
using float4 = float __attribute__((ext_vector_type(4)));
using half2 = _Float16 __attribute__((ext_vector_type(2)));
using uint2 = uint __attribute__((ext_vector_type(2)));
using std::clamp;
using std::floor;
using std::max;
using std::min;
using std::pow;

template<class T> static T mix(T a, T b, float t) { return a * (1 - t) + b * t; }
static float2 makePair(float x, float y) { return {x, y}; }
static float2 makePair(half2 xy) { return __builtin_convertvector(xy, float2); }
static float4 makeQuad(float2 xy, float2 zw) { return {xy.x, xy.y, zw.x, zw.y}; }
static float4 makeQuad(float x, float y, float z, float w) { return {x, y, z, w}; }
static uint clz(uint x) { return uint(__builtin_clz(x)); }

#define device
#define thread
#define constant const
#define as_type std::bit_cast
#define float2(...) makePair(__VA_ARGS__)
#define float4(...) makeQuad(__VA_ARGS__)
#define half2(x) __builtin_convertvector((x), half2)
#include "generate_mipmaps.metal"
#undef half2
#undef float4
#undef float2
#undef as_type
#undef constant
#undef thread
#undef device

} // namespace mipmap_host
