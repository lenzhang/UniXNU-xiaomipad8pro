// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

struct HistogramParams {
    uint count;
    uint salt;
};

struct LookupEntry {
    uint hash;
    ushort2 weights;
};

constant LookupEntry histogram_lookup[] = {
    { 11, ushort2(1, 7) }, { 23, ushort2(2, 6) },
    { 43, ushort2(3, 5) }, { 83, ushort2(4, 4) },
};

kernel void phase2_histogram(
    device const uint* values [[buffer(0)]],
    device atomic_uint* totals [[buffer(1)]],
    constant HistogramParams& params [[buffer(4)]],
    threadgroup atomic_uint* local [[threadgroup(3)]],
    uint index [[thread_position_in_grid]],
    uint lane [[thread_index_in_threadgroup]])
{
    threadgroup uint weights[16];
    if (lane < 16) {
        atomic_store_explicit(local + lane, 0, memory_order_relaxed);
        // The constant array is also read through a word view.
        weights[lane] = reinterpret_cast<constant uint*>(histogram_lookup)[lane & 7];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (index < params.count) {
        uint bin = (values[index] + params.salt) & 15;
        atomic_fetch_add_explicit(local + bin, weights[bin] & 7, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lane < 16) {
        uint subtotal = atomic_load_explicit(local + lane, memory_order_relaxed);
        atomic_fetch_add_explicit(totals + lane, subtotal, memory_order_relaxed);
    }
}

kernel void phase2_grid(
    device uint4* result [[buffer(0)]],
    uint3 position [[thread_position_in_grid]],
    uint3 grid [[threads_per_grid]],
    uint3 local [[threads_per_threadgroup]],
    uint3 group [[threadgroup_position_in_grid]])
{
    uint index = (position.z * grid.y + position.y) * grid.x + position.x;
    result[index] = uint4(grid.xy, local.x * local.y * local.z,
                          group.x + 7 * group.y + 31 * group.z);
}

kernel void phase2_edge_shuffle(
    device uint* result [[buffer(0)]],
    uint3 position [[thread_position_in_grid]],
    uint3 grid [[threads_per_grid]],
    uint lane [[thread_index_in_threadgroup]])
{
    threadgroup uint first[1];
    if (lane == 0)
        first[0] = position.x;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint index = (position.z * grid.y + position.y) * grid.x + position.x;
    result[index] = first[0] + simd_shuffle(position.x, 0);
}

kernel void phase2_particle_atomics(
    device atomic_uint* values [[buffer(0)]],
    uint position [[thread_position_in_grid]])
{
    atomic_fetch_min_explicit(values + 0, position, memory_order_relaxed);
    atomic_fetch_max_explicit(values + 1, position, memory_order_relaxed);
    atomic_fetch_or_explicit(values + 2, 1u << (position & 7), memory_order_relaxed);
    atomic_fetch_and_explicit(values + 3, ~(1u << (position & 7)), memory_order_relaxed);
    atomic_fetch_xor_explicit(values + 4, 1u << (position & 7), memory_order_relaxed);
    if (position == 0) {
        atomic_exchange_explicit(values + 5, 19, memory_order_relaxed);
        uint expected = 7;
        atomic_compare_exchange_weak_explicit(values + 6, &expected, 29,
                                              memory_order_relaxed, memory_order_relaxed);
    }
}

kernel void phase2_bounded_copy(
    device const uint* input [[buffer(3)]],
    device uint* output [[buffer(7)]])
{
    output[2] = input[2] + 1;
}
