// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// The ring offsets produce independent byte addresses around a dynamic center.
kernel void fast_corners_like(device const uchar* pixels [[buffer(0)]],
                              device uint* scores [[buffer(1)]],
                              uint2 pos [[thread_position_in_grid]])
{
    constexpr int2 taps[] = {
        {0, -3}, {1, -3}, {2, -2}, {3, -1}, {3, 0}, {3, 1}, {2, 2}, {1, 3},
        {0, 3}, {-1, 3}, {-2, 2}, {-3, 1}, {-3, 0}, {-3, -1}, {-2, -2}, {-1, -3},
        {-2, -1}, {1, -2}, {2, 1}, {-1, 2},
    };
    const uint center = pos.y * 4096 + pos.x;
    const int reference = pixels[center];
    uint score = 0;
#pragma unroll
    for (uint i = 0; i < 20; ++i) {
        const int diff = int(pixels[center + uint(taps[i].y * 4096 + taps[i].x)]) - reference;
        score |= uint(abs(diff) > 20) << i;
    }
    scores[center] = score;
}

// Keep all sixteen neighbor states live without short-circuiting the loads.
kernel void hysteresis_like(device const uchar* states [[buffer(0)]],
                             device uchar* edges [[buffer(1)]],
                             uint2 pos [[thread_position_in_grid]])
{
    constexpr int2 taps[] = {
        {-2, -2}, {-1, -2}, {1, -2}, {2, -2}, {-2, -1}, {2, -1}, {-2, 0}, {2, 0},
        {-2, 1}, {2, 1}, {-2, 2}, {-1, 2}, {1, 2}, {2, 2}, {0, -1}, {0, 1},
    };
    const uint center = pos.y * 4096 + pos.x;
    const uchar state = states[center];
    uint strong = 0;
#pragma unroll
    for (uint i = 0; i < 16; ++i)
        strong |= uint(states[center + uint(taps[i].y * 4096 + taps[i].x)] == 2);
    edges[center] = uchar(state == 2 || (state == 1 && strong));
}
