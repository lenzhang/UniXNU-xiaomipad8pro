// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void vector_add(device const float* a [[buffer(0)]],
                       device const float* b [[buffer(1)]],
                       device float* out [[buffer(2)]],
                       uint index [[thread_position_in_grid]])
{
    out[index] = a[index] + b[index];
}

kernel void vector_triad(device const float* a [[buffer(0)]],
                         device const float* b [[buffer(1)]],
                         device float* out [[buffer(2)]],
                         uint index [[thread_position_in_grid]])
{
    out[index] = fma(3.0f, b[index], a[index]);
}

kernel void sparse_buffer_slots(device const float* input [[buffer(7)]],
                                device float* output [[buffer(30)]],
                                uint index [[thread_position_in_grid]])
{
    output[index] = input[index];
}
