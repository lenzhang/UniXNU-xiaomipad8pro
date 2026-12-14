// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// One 8x8 product per Metal SIMD group, two independent products per wave.
kernel void tile_product(device const float* a [[buffer(0)]],
                         device const float* b [[buffer(1)]],
                         device float* c [[buffer(2)]],
                         uint group [[simdgroup_index_in_threadgroup]])
{
    simdgroup_float8x8 left, right, product;
    simdgroup_load(left, a + group * 64, 8);
    simdgroup_load(right, b + group * 64, 8);
    simdgroup_multiply(product, left, right);
    simdgroup_store(product, c + group * 64, 8);
}

// The EdgeCase GEMM shape: the product sits in a block the translator cannot
// prove every lane of the subgroup executes (a limit read from a device
// buffer), so each of its tile shuffles carries a live-lane guard.
kernel void tile_product_guarded(device const float* a [[buffer(0)]],
                                 device const float* b [[buffer(1)]],
                                 device float* c [[buffer(2)]],
                                 device const uint* limits [[buffer(3)]],
                                 uint group [[simdgroup_index_in_threadgroup]])
{
    if (group < limits[0]) {
        simdgroup_float8x8 left, right, product;
        simdgroup_load(left, a + group * 64, 8);
        simdgroup_load(right, b + group * 64, 8);
        simdgroup_multiply(product, left, right);
        simdgroup_store(product, c + group * 64, 8);
    }
}
