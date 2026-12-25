// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void phase2_sobel(
    texture2d<float, access::read> source [[texture(2)]],
    texture2d<float, access::write> target [[texture(7)]],
    uint2 xy [[thread_position_in_grid]])
{
    const uint2 size(target.get_width(), target.get_height());
    if (any(xy >= size))
        return;
    const int2 end = int2(source.get_width(), source.get_height()) - 1;
    float gx = 0.0f, gy = 0.0f;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const uint2 p = uint2(clamp(int2(xy) + int2(x, y), int2(0), end));
            const float v = source.read(p).r;
            gx += v * float(x * (y == 0 ? 2 : 1));
            gy += v * float(y * (x == 0 ? 2 : 1));
        }
    }
    target.write(float4(abs(gx) + abs(gy), 0.0f, 0.0f, 1.0f), xy);
}

kernel void phase2_gaussian_sample(
    texture2d<float, access::sample> source [[texture(2)]],
    texture2d<float, access::write> target [[texture(7)]],
    sampler filter [[sampler(3)]],
    uint2 xy [[thread_position_in_grid]])
{
    const uint2 size(target.get_width(), target.get_height());
    if (any(xy >= size))
        return;
    const float2 step = 1.0f / float2(source.get_width(), source.get_height());
    const float2 uv = (float2(xy) + 0.75f) / float2(size);
    float4 value = 4.0f * source.sample(filter, uv, level(0.0f));
    value += source.sample(filter, uv + float2(step.x, 0.0f), level(0.0f));
    value += source.sample(filter, uv - float2(step.x, 0.0f), level(0.0f));
    value += source.sample(filter, uv + float2(0.0f, step.y), level(0.0f));
    value += source.sample(filter, uv - float2(0.0f, step.y), level(0.0f));
    target.write(value * 0.125f, xy);
}

kernel void phase2_feature_match(
    texture2d<float, access::sample> first [[texture(2)]],
    texture2d<float, access::sample> second [[texture(5)]],
    texture2d<float, access::write> target [[texture(7)]],
    uint2 xy [[thread_position_in_grid]])
{
    constexpr sampler filter(coord::pixel, address::clamp_to_edge, filter::nearest);
    const uint2 size(target.get_width(), target.get_height());
    if (any(xy >= size))
        return;
    const float2 p = float2(xy) + 0.5f;
    const float4 difference = first.sample(filter, p, level(0.0f)) -
                              second.sample(filter, p + float2(1.0f, 0.0f), level(0.0f));
    target.write(float4(dot(difference, difference)), xy);
}

kernel void phase2_texture_uint(
    texture2d<uint, access::read_write> data [[texture(11)]],
    uint2 xy [[thread_position_in_grid]])
{
    if (xy.x < data.get_width() && xy.y < data.get_height())
        data.write(data.read(xy) + uint4(17), xy);
}

kernel void phase2_texture_int(
    texture2d<int, access::read_write> data [[texture(11)]],
    uint2 xy [[thread_position_in_grid]])
{
    if (xy.x < data.get_width() && xy.y < data.get_height())
        data.write(data.read(xy) - int4(9), xy);
}

kernel void phase2_volume(texture3d<float> volume [[texture(0)]],
                          texturecube<float> sky [[texture(1)]],
                          texture2d_array<float, access::write> layers [[texture(2)]],
                          sampler s [[sampler(0)]])
{
    float4 v = volume.sample(s, float3(0.5f), level(1.0f));
    layers.write(v + sky.sample(s, float3(1, 0, 0)), uint2(0), 1);
}

// Two argument-buffer images sampled through one runtime sampler: a texture-less sampler binding,
// whose cubic filter is decided per sampled pair (host_tests cubic_pairs).
struct CubicImages {
    texture2d<float> color [[id(0)]];
    texture2d<float> values [[id(1)]];
};
kernel void phase2_argument_cubic(constant CubicImages& images [[buffer(0)]],
                                  sampler s [[sampler(0)]],
                                  device float4* out [[buffer(1)]])
{
    out[0] = images.color.sample(s, float2(0.5f), level(0.0f));
    out[1] = images.values.sample(s, float2(0.5f), level(0.0f));
}

kernel void phase2_mip_count(texture2d<float, access::write> target [[texture(2)]])
{
    target.write(float4(target.get_num_mip_levels()), uint2(0));
}

kernel void phase2_lod_clamp(texture2d<float> source [[texture(0)]],
                             texture2d<float, access::write> target [[texture(2)]])
{
    constexpr sampler s(filter::linear, mip_filter::linear, lod_clamp(2.0f, 2.5f));
    target.write(source.sample(s, float2(0.5f), level(0.0f)), uint2(0));
}

kernel void phase2_write_level(texture2d<float, access::write> target [[texture(2)]])
{
    target.write(float4(0.1f), uint2(0), 1);
}

kernel void phase2_write_dynamic(texture2d<float, access::write> target [[texture(2)]],
                                 uint x [[thread_position_in_grid]])
{
    target.write(float4(0.2f), uint2(0), x);
}

// Conformance D05: argument-buffer images of the classes Dawn's compute passes bind (DepthCopyTests' 2D array,
// MultisampledSamplingTest's texture2d_ms, ReadWriteStorageTextureTests' 3D, StorageTextureTests' 1D).
struct HeapClasses {
    texture2d_array<float> layers [[id(0)]];
    texture2d_ms<float> samples [[id(1)]];
    texture3d<uint, access::read_write> volume [[id(2)]];
    texture1d<uint, access::write> line [[id(3)]];
};
kernel void phase2_heap_classes(constant HeapClasses& args [[buffer(0)]], device float4* out [[buffer(1)]],
                                uint tid [[thread_position_in_grid]])
{
    out[tid] = args.layers.read(uint2(tid, 0), 1) + args.samples.read(uint2(tid, 0), 2);
    args.volume.write(args.volume.read(uint3(tid, 0, 1)) + 1u, uint3(tid, 0, 1));
    args.line.write(uint4(tid), tid);
}

// Two samplers of one argument buffer (host_tests argument_samplers).
struct SamplerPair {
    texture2d<float> color [[id(0)]];
    sampler first [[id(1)]];
    sampler second [[id(2)]];
};
kernel void phase2_argument_samplers(constant SamplerPair& args [[buffer(0)]], device float4* out [[buffer(1)]],
                                     uint2 tid [[thread_position_in_grid]])
{
    const float2 at = (float2(tid) + 0.25f) / 8.0f;
    out[8 * tid.y + tid.x] = args.color.sample(args.first, at) - args.color.sample(args.second, at);
}
