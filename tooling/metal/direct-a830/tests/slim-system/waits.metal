// SPDX-License-Identifier: MIT
// A wait on an atomic object. waits.rs has what it must do.
#include <metal_stdlib>
using namespace metal;

kernel void waits(device uint *o [[buffer(0)]], device atomic_uint *x [[buffer(1)]], uint i [[thread_index_in_threadgroup]]) {
    atomic_notify_one_simdgroup(&x[i]);
    atomic_notify_all_simdgroup(&x[i]);
    atomic_wait_explicit_simdgroup(&x[i], 7u, memory_order_relaxed, mem_flags::mem_device);
    o[i] = atomic_wait_value_explicit_simdgroup(&x[i], 7u, memory_order_relaxed, mem_flags::mem_device);
}
