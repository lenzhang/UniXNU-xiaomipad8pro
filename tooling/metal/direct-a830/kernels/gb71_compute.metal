// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void gb_background_blur(device const float* input [[buffer(0)]],
                               device float* output [[buffer(1)]],
                               constant uint& width [[buffer(4)]],
                               uint x [[thread_position_in_grid]])
{
    output[x] = (input[x ? x - 1 : 0] + 2.0f * input[x] +
                 input[min(x + 1, width - 1)]) * 0.25f;
}

kernel void gb_fluid(device const float4* field [[buffer(0)]],
                     device float4* next [[buffer(1)]],
                     uint x [[thread_position_in_grid]])
{
    next[x] = (field[x] + field[x ^ 1]) * 0.5f;
}

kernel void gb_photo_filter(device const float4* pixels [[buffer(0)]],
                            constant float4* lut [[buffer(2)]],
                            device float4* output [[buffer(1)]],
                            uint x [[thread_position_in_grid]])
{
    const float weight = pixels[x].x * 0.125f;
    output[x] = mix(lut[0], lut[1], weight);
}

kernel void gb_face_tracking(device uint* scores [[buffer(0)]],
                             device atomic_uint* accepted [[buffer(1)]],
                             uint lane [[thread_index_in_threadgroup]])
{
    scores[lane] = lane + 1;
    threadgroup_barrier(mem_flags::mem_device);
    if (scores[lane ^ 64u] > 88)
        atomic_fetch_add_explicit(accepted, 1u, memory_order_relaxed);
}

kernel void gb_horizon_half(texture2d<half, access::read> source [[texture(0)]],
                            texture2d<half, access::write> output [[texture(1)]],
                            uint2 xy [[thread_position_in_grid]])
{
    const half4 pixel = source.read(xy);
    output.write(half4(pixel.x + 1.0h, pixel.y * 2.0h, 0.0h, 1.0h), xy);
}

kernel void gb_horizon_ushort(texture2d<ushort, access::read> source [[texture(0)]],
                              texture2d<ushort, access::write> output [[texture(1)]],
                              uint2 xy [[thread_position_in_grid]])
{
    output.write(source.read(xy) + ushort4(3, 5, 7, 9), xy);
}

kernel void gb_horizon_uint(texture2d<uint, access::read> source [[texture(0)]],
                            texture2d<uint, access::write> output [[texture(1)]],
                            uint2 xy [[thread_position_in_grid]])
{
    output.write(source.read(xy) + uint4(2, 5, 300, 0), xy);
}

kernel void gb_horizon_scores(device const uint* edges [[buffer(0)]],
                              device atomic_uint* votes [[buffer(1)]],
                              threadgroup int* bins [[threadgroup(0)]],
                              threadgroup float* weights [[threadgroup(1)]],
                              uint lane [[thread_index_in_threadgroup]])
{
    bins[lane] = int(edges[lane] & 3);
    weights[lane] = float(edges[lane] >> 2);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    atomic_fetch_add_explicit(votes + bins[lane ^ 32u], uint(weights[lane]), memory_order_relaxed);
}

kernel void gb_super_resolution(device const float* scores [[buffer(0)]],
                                device float* probabilities [[buffer(1)]],
                                threadgroup float* sums [[threadgroup(0)]],
                                uint lane [[thread_index_in_threadgroup]],
                                uint width [[threads_per_threadgroup]])
{
    sums[lane] = scores[lane];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint stride = width >> 1; stride; stride >>= 1) {
        if (lane < stride)
            sums[lane] += sums[lane + stride];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    probabilities[lane] = scores[lane] / sums[0];
}

kernel void gb_video_filter(device const uchar4* input [[buffer(0)]],
                            device uchar4* output [[buffer(1)]],
                            threadgroup uchar4* left [[threadgroup(0)]],
                            threadgroup uchar4* right [[threadgroup(1)]],
                            uint lane [[thread_index_in_threadgroup]])
{
    left[lane] = input[lane];
    right[lane] = input[lane ^ 32u];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    output[lane] = uchar4((ushort4(left[lane ^ 32u]) + ushort4(right[lane ^ 32u])) >> 1);
}

kernel void gb_raw(device const uint* input [[buffer(0)]],
                   device atomic_int* histogram [[buffer(1)]],
                   threadgroup atomic_int* signed_bins [[threadgroup(0)]],
                   threadgroup atomic_uint* counts [[threadgroup(1)]],
                   uint index [[thread_position_in_grid]],
                   uint lane [[thread_index_in_threadgroup]])
{
    if (lane < 4) {
        atomic_store_explicit(signed_bins + lane, 0, memory_order_relaxed);
        atomic_store_explicit(counts + lane, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint bin = input[index] & 3;
    atomic_fetch_add_explicit(signed_bins + bin, -int(bin + 2), memory_order_relaxed);
    atomic_fetch_add_explicit(counts + bin, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lane < 4) {
        const int total = atomic_load_explicit(signed_bins + lane, memory_order_relaxed);
        const uint count = atomic_load_explicit(counts + lane, memory_order_relaxed);
        atomic_fetch_add_explicit(histogram + lane, total + int(count), memory_order_relaxed);
    }
}

kernel void gb_feature_matching(device uint* keys [[buffer(0)]],
                                 uint lane [[thread_index_in_threadgroup]],
                                 uint width [[threads_per_threadgroup]])
{
    for (uint run = 2; run <= width; run <<= 1) {
        for (uint gap = run >> 1; gap; gap >>= 1) {
            const uint peer = lane ^ gap;
            if (peer > lane) {
                const uint a = keys[lane];
                const uint b = keys[peer];
                const bool ascending = (lane & run) == 0;
                keys[lane] = ascending ? min(a, b) : max(a, b);
                keys[peer] = ascending ? max(a, b) : min(a, b);
            }
            threadgroup_barrier(mem_flags::mem_device);
        }
    }
}

constant ushort3 preferred_shape [[function_constant(0)]];
constant bool reverse_force [[function_constant(1)]];
constant int impulse [[function_constant(2)]];
constant uint multiplier [[function_constant(3)]];
constant float scale_value [[function_constant(4)]];

kernel void gb_particle_physics(device const float2* force [[buffer(0)]],
                                 device float2* velocity [[buffer(1)]],
                                 threadgroup float2* tile [[threadgroup(0)]],
                                 uint lane [[thread_index_in_threadgroup]],
                                 uint width [[threads_per_threadgroup]])
{
    const ushort3 shape = is_function_constant_defined(preferred_shape) ?
                          preferred_shape : ushort3(1, 2, 3);
    const bool reverse = is_function_constant_defined(reverse_force) ? reverse_force : false;
    const int bias = is_function_constant_defined(impulse) ? impulse : 0;
    const uint factor = is_function_constant_defined(multiplier) ? multiplier : 1;
    const float scale = is_function_constant_defined(scale_value) ? scale_value : 1.0f;
    tile[lane] = force[lane];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const float2 other = tile[(lane + shape.x) % width];
    velocity[lane] = (reverse ? -other : other) * (float(factor) * scale) +
                      float2(int(shape.y) + bias, int(shape.z));
}

kernel void gb_path_tracer(texture2d<float, access::sample> sky [[texture(0)]],
                           texture2d<uint, access::sample> sky_ids [[texture(1)]],
                           device float2* output [[buffer(0)]])
{
    constexpr sampler sky_sampler(coord::normalized, address::repeat, filter::linear);
    const float intensity = sky.sample(sky_sampler, float2(1.0f, -0.75f)).x;
    const uint sky_id = sky_ids.sample(sky_sampler, float2(1.25f, -0.75f)).x;
    output[0] = float2(intensity, float(sky_id));
}
