// SPDX-License-Identifier: MIT
// A 16 by 32 by 16 product through a cooperative tensor. add.sh builds it for macOS 26.2, 27.0 and 27.3, whose
// headers call the same product differently. products.rs has what it must give.
#include <metal_stdlib>
#include <metal_tensor>
#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>
using namespace metal;
using namespace mpp::tensor_ops;

using grid = dextents<int, 2>;
using matrix_view = tensor<device float, grid, tensor_inline>;

template <typename Tensor>
void keep(thread Tensor &product, device float *c) {
    for (ushort i = 0; i < product.get_capacity(); ++i) {
        auto at = product.get_multidimensional_index(i);
        if (product.is_valid_element(i)) c[at[1] * 16 + at[0]] = product[i];
    }
}

kernel void product(device float *c [[buffer(0)]], device float *a [[buffer(1)]], device float *b [[buffer(2)]]) {
    constexpr auto shape = matmul2d_descriptor(16, 16, 32, false, false, false, matmul2d_descriptor::mode::multiply);
    matrix_view A(a, grid(32, 16)), B(b, grid(16, 32));
    matmul2d<shape, execution_simdgroups<1>> op;
    auto C = op.get_destination_cooperative_tensor<matrix_view, matrix_view, float>();
    op.run(A, B, C);
    keep(C, c);
}

#ifdef LINEAR
kernel void linear(device float *c [[buffer(0)]], device float *a [[buffer(1)]], device float *b [[buffer(2)]]) {
    constexpr auto shape = matmul2d_descriptor(32, 16, 32, false, false, false, matmul2d_descriptor::mode::multiply);
    constexpr auto rows = matmul2d_cooperative_tensor_layout::linear;
    matrix_view A(a, grid(32, 32)), B(b, grid(16, 32));
    matmul2d<shape, execution_simdgroup> op;
    auto C = op.get_destination_cooperative_tensor<matrix_view, matrix_view, float, int, rows>();
    op.run(A, B, C);
    keep(C, c);
}
#endif
