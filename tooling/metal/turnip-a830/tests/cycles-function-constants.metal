// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// Cycles supplies the dummy constant at index 0, which has no MSL declaration.
constant float4 background_sun [[function_constant(1)]];
constant int use_sun_guiding [[function_constant(2)]];

kernel void cycles_constant_probe(device uint *output [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]])
{
    output[tid] = uint(background_sun.x) + uint(use_sun_guiding);
}
