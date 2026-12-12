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
