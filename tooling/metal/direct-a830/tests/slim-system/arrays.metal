// SPDX-License-Identifier: MIT
// Pointers to resources, and to arrays of them, that a function keeps, picks or makes itself.
// image_pointers is written after the case "arguments.pointers-to-an-array-of-textures" of
// yzddmr6/onepluspad-2pro-macos 133f2910 (BSD-2-Clause-Patent, see air/slim-system/UPSTREAM.md).
#include <metal_stdlib>
using namespace metal;

// As a WebGL shader with an array of samplers is translated.
struct Image { thread texture2d<float> *image; thread sampler *reader; };
struct Images { metal::array<Image, 3> all; };
float4 total(thread Images &images, int count) {
    float4 sum = 0;
    for (int i = 1; i <= count; ++i) {
        if (sum.x > 255) break;
        sum += images.all[i - 1].image->sample(*images.all[i - 1].reader, float2(1.5), level(0)) * i;
    }
    return sum;
}
kernel void image_pointers(metal::array<texture2d<float>, 3> images [[texture(4)]],
                           metal::array<sampler, 3> readers [[sampler(2)]], device float4 *out [[buffer(0)]],
                           uint at [[thread_position_in_grid]]) {
    Images pointers;
    pointers.all[0].image = &images[0]; pointers.all[0].reader = &readers[0];
    pointers.all[1].image = &images[1]; pointers.all[1].reader = &readers[1];
    pointers.all[2].image = &images[2]; pointers.all[2].reader = &readers[2];
    out[at] = total(pointers, at);
}

// Lists of the function's own and of its arguments, one of which the thread picks.
kernel void own_or_argument(metal::array<texture2d<float>, 3> images [[texture(4)]],
                            device float4 *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    metal::array<texture2d<float>, 2> own = {images[2], images[0]};
    array_ref<texture2d<float>> lists[2] = {own, images};
    array_ref<texture2d<float>> list = lists[at & 1];
    out[at] = list[(at >> 1) % list.size()].read(uint2(0));
}

// One of two arguments' lists.
kernel void two_arguments(metal::array<texture2d<float>, 3> images [[texture(4)]],
                          metal::array<texture2d<float>, 2> others [[texture(8)]],
                          device float4 *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    array_ref<texture2d<float>> lists[2] = {images, others};
    array_ref<texture2d<float>> list = lists[at & 1];
    out[at] = list[(at >> 1) % list.size()].read(uint2(0));
}
