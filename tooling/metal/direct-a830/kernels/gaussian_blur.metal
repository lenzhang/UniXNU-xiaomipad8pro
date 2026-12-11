// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void gaussian_blur(device const float* image [[buffer(0)]],
                          device float* out [[buffer(1)]],
                          constant uint& side [[buffer(2)]],
                          uint2 position [[thread_position_in_grid]])
{
    int2 p = int2(position);
    float sum = 0.0f;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 q = clamp(p + int2(x, y), int2(0), int2(side - 1));
            sum = fma(float((y == 0 ? 2 : 1) * (x == 0 ? 2 : 1)), image[q.y * side + q.x], sum);
        }
    }
    out[position.y * side + position.x] = sum * (1.0f / 16.0f);
}
