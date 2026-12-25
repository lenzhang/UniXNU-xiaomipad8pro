// SPDX-License-Identifier: MIT
// The source read of a convolution kernel, written from scratch in the same shape (W-223): a
// nearest sampler in pixel coordinates, zero outside the texture, at whole-number coordinates.
#include <metal_stdlib>
using namespace metal;

constexpr sampler texels(coord::pixel, address::clamp_to_zero, filter::nearest);

kernel void pixel_reads(texture2d<float, access::sample> in [[texture(64)]],
                        texture2d<float, access::write> out [[texture(0)]],
                        constant short2 &origin [[buffer(30)]],
                        ushort2 at [[thread_position_in_grid]])
{
    out.write(in.sample(texels, float2(short2(at) + origin)), at);
}

// The same with a texel offset beside the coordinate.
kernel void pixel_reads_offset(texture2d<float, access::sample> in [[texture(64)]],
                               texture2d<float, access::write> out [[texture(0)]],
                               constant short2 &origin [[buffer(30)]],
                               ushort2 at [[thread_position_in_grid]])
{
    out.write(in.sample(texels, float2(short2(at) + origin - 1), int2(1, 1)), at);
}

// The same through a sampler the application binds, as the pooling kernels have it.
kernel void pixel_reads_bound(texture2d<float, access::sample> in [[texture(64)]],
                              texture2d<float, access::write> out [[texture(0)]],
                              constant short2 &origin [[buffer(30)]],
                              sampler bound [[sampler(0)]],
                              ushort2 at [[thread_position_in_grid]])
{
    out.write(in.sample(bound, float2(short2(at) + origin)), at);
}

// An integer texture is never filtered, whatever the bound sampler's filters are.
kernel void pixel_reads_integer(texture2d<int, access::sample> in [[texture(64)]],
                                texture2d<float, access::write> out [[texture(0)]],
                                constant short2 &origin [[buffer(30)]],
                                sampler bound [[sampler(0)]],
                                ushort2 at [[thread_position_in_grid]])
{
    out.write(float4(in.sample(bound, float2(short2(at) + origin))), at);
}
