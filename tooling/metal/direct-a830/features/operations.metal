// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// One 64-thread group. Distinct values on either side of lanes 3, 31 and 63.
kernel void quadRead(device const uint* input [[buffer(0)]], device uint4* output [[buffer(1)]],
                     uint i [[thread_position_in_grid]], ushort q [[thread_index_in_quadgroup]])
{
    const uint v = input[i];
    output[i] = uint4(quad_broadcast(v, 2), quad_shuffle(v, (q + 1) & 3),
                      quad_shuffle_xor(v, 1), quad_shuffle_xor(v, 3));
}

// The application fallback for a failed quad pipeline, same input and output.
kernel void quadReadScalar(device const uint* input [[buffer(0)]], device uint4* output [[buffer(1)]],
                           uint i [[thread_position_in_grid]])
{
    const uint start = i & ~3u;
    output[i] = uint4(input[start + 2], input[start + ((i + 1) & 3)], input[i ^ 1], input[i ^ 3]);
}

// Start total at 0. Successful adds must return every half-step [0, 32) once.
kernel void accumulate(device atomic_float* total [[buffer(0)]], device float* prior [[buffer(1)]],
                       uint i [[thread_position_in_grid]])
{
    prior[i] = atomic_fetch_add_explicit(total, 0.5f, memory_order_relaxed);
}

// Device CAS fallback. Compare the representation so that NaNs and signed
// zero cannot make a successful update look like a failed one.
kernel void accumulateCAS(device atomic_uint* total [[buffer(0)]], device float* prior [[buffer(1)]],
                          uint i [[thread_position_in_grid]])
{
    uint expected = atomic_load_explicit(total, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(total, &expected, as_type<uint>(as_type<float>(expected) + 0.5f),
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    prior[i] = as_type<float>(expected);
}
