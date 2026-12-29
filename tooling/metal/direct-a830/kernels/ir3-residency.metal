/* SPDX-License-Identifier: MIT */
#include <metal_stdlib>
using namespace metal;

// Whether the texels of a lookup have memory (sparse_color::resident()), asked of each kind of lookup.
kernel void residency(texture2d<float> sampled [[texture(0)]], texture2d<float, access::read_write> stored [[texture(1)]],
                      texture2d_array<float> layers [[texture(2)]], depth2d<float> depth [[texture(3)]],
                      device float* values [[buffer(0)]], device uint* resident [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    constexpr sampler nearest(filter::nearest), linear(filter::linear);
    const uint2 texel = uint2(i, 9);
    const float2 at = (float2(texel) + 0.5f) / 512.0f;
    const sparse_color<float4> all[] = {sampled.sparse_read(texel), stored.sparse_read(texel), sampled.sparse_sample(nearest, at),
                                        sampled.sparse_sample(linear, at, level(1)), sampled.sparse_gather(linear, at),
                                        layers.sparse_sample(linear, at, i & 3, level(0))};
    for (uint k = 0; k < 6; ++k) {
        values[i * 7 + k] = all[k].value().x;
        resident[i * 7 + k] = all[k].resident();
    }
    const sparse_color<float> one = depth.sparse_sample(linear, at);
    values[i * 7 + 6] = one.value();
    resident[i * 7 + 6] = one.resident();
}

// The same slot written and asked: its writes stay.
kernel void residency_written(texture2d<float, access::read_write> stored [[texture(0)]], device uint* resident [[buffer(0)]],
                              uint i [[thread_position_in_grid]])
{
    const auto texel = stored.sparse_read(uint2(i, 0));
    resident[i] = texel.resident();
    stored.write(texel.value() + 1, uint2(i, 1));
}

// Each lookup of AIR returns the answer. One that nobody reads costs nothing.
kernel void residency_unasked(texture2d<float> sampled [[texture(0)]], device float* values [[buffer(0)]], uint i [[thread_position_in_grid]])
{
    constexpr sampler linear(filter::linear);
    values[i] = sampled.sparse_sample(linear, float2(i, 9) / 512.0f).value().x + sampled.read(uint2(i, 9)).x;
}
