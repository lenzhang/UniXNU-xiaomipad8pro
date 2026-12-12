/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "rt/texture_fixture.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

id<MTLComputePipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> library, NSString* entry)
{
    NSError* error = nil;
    const auto function = [library newFunctionWithName:entry];
    require(function != nil, "Metal reference function unavailable");
    auto state = [device newComputePipelineStateWithFunction:function error:&error];
    if (!state)
        throw std::runtime_error(error.localizedDescription.UTF8String);
    return state;
}

void complete(id<MTLCommandBuffer> command, id<MTLCommandEncoder> encoder)
{
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(command.error.localizedDescription.UTF8String ?: "Metal reference dispatch failed");
}

id<MTLAccelerationStructure> build_reference_structure(id<MTLDevice> device,
    id<MTLCommandQueue> queue, MTLAccelerationStructureDescriptor* descriptor)
{
    const auto sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    const auto structure = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    const auto scratch = [device newBufferWithLength:std::max<NSUInteger>(sizes.buildScratchBufferSize, 256)
                                             options:MTLResourceStorageModePrivate];
    const auto command = [queue commandBuffer];
    const auto encoder = [command accelerationStructureCommandEncoder];
    require(structure && scratch && encoder, "Metal acceleration-structure build resources unavailable");
    [encoder buildAccelerationStructure:structure descriptor:descriptor scratchBuffer:scratch scratchBufferOffset:0];
    complete(command, encoder);
    return structure;
}

// One pixel per binary16 encoding, including subnormals, infinities and
// signed zero. NaN payloads need not survive a texture round trip.
void half_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    constexpr unsigned side = 256;
    using Pixel = std::array<_Float16, 4>;
    std::vector<Pixel> pixels(side * side);
    for (unsigned i = 0; i < pixels.size(); ++i) {
        const auto x = std::bit_cast<_Float16>(static_cast<uint16_t>(i));
        pixels[i] = {x, x, 0, 0};
    }
    const auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                          width:side height:side mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const auto src = [device newTextureWithDescriptor:desc];
    const auto dst = [device newTextureWithDescriptor:desc];
    require(src && dst, "Metal reference RGBA16Float textures unavailable");
    const auto region = MTLRegionMake2D(0, 0, side, side);
    [src replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:side * sizeof(Pixel)];
    const auto command = [queue commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline(device, library, @"gb_horizon_half")];
    [encoder setTexture:src atIndex:0];
    [encoder setTexture:dst atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(side, side, 1) threadsPerThreadgroup:MTLSizeMake(16, 2, 1)];
    complete(command, encoder);

    [dst getBytes:pixels.data() bytesPerRow:side * sizeof(Pixel) fromRegion:region mipmapLevel:0];
    for (unsigned i = 0; i < pixels.size(); ++i) {
        const float x = std::bit_cast<_Float16>(static_cast<uint16_t>(i));
        const Pixel expected{_Float16(x + 1.0f), _Float16(x * 2.0f), 0, 1};
        for (unsigned j = 0; j < expected.size(); ++j) {
            const auto actual = pixels[i][j];
            require(std::isnan(float(expected[j])) ? std::isnan(float(actual)) :
                    std::bit_cast<uint16_t>(actual) == std::bit_cast<uint16_t>(expected[j]),
                    "Metal half texture arithmetic differs from the CPU reference");
        }
    }
    std::cout << device.name.UTF8String << " matched all 65536 half inputs (NaNs by class)\n";
}

void rt_texture_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    using namespace piano::a830::rt::texture_fixture;
    require(device.supportsRaytracing, "Apple device does not support compute ray tracing");
    constexpr std::array<float, 9> triangle{0, 0, 0, 1, 0, 0, 0, 1, 0};
    const auto geometry = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    geometry.vertexBuffer = [device newBufferWithBytes:triangle.data() length:sizeof(triangle)
                                               options:MTLResourceStorageModeShared];
    require(geometry.vertexBuffer != nil, "Metal reference vertex buffer unavailable");
    geometry.vertexStride = 3 * sizeof(float);
    geometry.triangleCount = 1;
    geometry.opaque = YES;
    const auto bottom = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    bottom.geometryDescriptors = @[geometry];
    const auto blas = build_reference_structure(device, queue, bottom);

    MTLAccelerationStructureInstanceDescriptor instance{};
    instance.transformationMatrix = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {instance_x, 0, 0}};
    instance.mask = 0xff;
    const auto top = [MTLInstanceAccelerationStructureDescriptor descriptor];
    top.instancedAccelerationStructures = @[blas];
    top.instanceDescriptorBuffer = [device newBufferWithBytes:&instance length:sizeof(instance)
                                                       options:MTLResourceStorageModeShared];
    require(top.instanceDescriptorBuffer != nil, "Metal reference instance buffer unavailable");
    top.instanceCount = 1;
    const auto tlas = build_reference_structure(device, queue, top);

    const auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                               width:grid[0] height:grid[1] mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderWrite;
    const auto texture = [device newTextureWithDescriptor:descriptor];
    require(texture != nil, "Metal reference RGBA32Float texture unavailable");
    const auto command = [queue commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline(device, library, @"trace_to_texture")];
    [encoder useResource:blas usage:MTLResourceUsageRead];
    [encoder setAccelerationStructure:tlas atBufferIndex:7];
    [encoder setBytes:camera.data() length:sizeof(camera) atIndex:4];
    [encoder setTexture:texture atIndex:7];
    [encoder dispatchThreads:MTLSizeMake(grid[0], grid[1], grid[2])
            threadsPerThreadgroup:MTLSizeMake(local[0], local[1], local[2])];
    complete(command, encoder);

    using Pixel = std::array<float, 4>;
    std::array<Pixel, grid[0] * grid[1]> pixels;
    [texture getBytes:pixels.data() bytesPerRow:grid[0] * sizeof(Pixel)
           fromRegion:MTLRegionMake2D(0, 0, grid[0], grid[1]) mipmapLevel:0];
    unsigned hits = 0;
    for (unsigned y = 0; y < grid[1]; ++y) {
        for (unsigned x = 0; x < grid[0]; ++x) {
            const float u = camera[0] + (x + 0.5f) * camera[3] - instance_x;
            const float v = camera[1] + (y + 0.5f) * camera[3];
            const bool hit = u >= 0 && v >= 0 && u + v <= 1;
            hits += hit;
            const Pixel expected = hit ? Pixel{u, v, 0.25f * camera[2], 1.0f}
                                       : Pixel{0.125f, 0.25f, 0.5f, 1.0f};
            for (unsigned channel = 0; channel < expected.size(); ++channel)
                require(std::abs(pixels[y * grid[0] + x][channel] - expected[channel]) <= 0.00001f,
                        "Metal ray-traced pixel differs from the CPU reference");
        }
    }
    require(hits && hits < pixels.size(), "Metal ray-tracing fixture needs both hits and misses");
    std::cout << pixels.size() << " RGBA pixels matched (" << hits << " triangle hits)\n";
}

void tile_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    // Integer products and sums are exactly representable in FP32.
    constexpr unsigned count = 2 * 8 * 8;
    std::array<float, count> a{}, b{}, expected{};
    for (int i = 0; i < int(count); ++i) {
        a[i] = float(i % 13 - 6);
        b[i] = float((i * 7 + 1) % 17 - 8);
    }
    for (unsigned base : {0u, 64u})
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 0; x < 8; ++x)
                for (unsigned k = 0; k < 8; ++k)
                    expected[base + y * 8 + x] += a[base + y * 8 + k] * b[base + k * 8 + x];

    auto output = [device newBufferWithLength:sizeof(expected) options:MTLResourceStorageModeShared];
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline(device, library, @"tile_product")];
    [encoder setBytes:a.data() length:sizeof(a) atIndex:0];
    [encoder setBytes:b.data() length:sizeof(b) atIndex:1];
    [encoder setBuffer:output offset:0 atIndex:2];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    complete(command, encoder);
    require(!std::memcmp(expected.data(), output.contents, sizeof(expected)), "Metal SIMD tile product differs");
}

void compute_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    constexpr uint32_t count = 96;
    std::array<uint32_t, count> values{};
    for (uint32_t i = 0; i < count; ++i)
        values[i] = i * 13 + i / 7;
    const auto source = [device newBufferWithBytes:values.data() length:sizeof(values)
                                           options:MTLResourceStorageModeShared];
    const auto totals = [device newBufferWithLength:16 * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
    require(source && totals, "Metal reference histogram buffers unavailable");
    std::memset(totals.contents, 0, totals.length);

    const auto command = [queue commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline(device, library, @"phase2_histogram")];
    [encoder setBuffer:source offset:0 atIndex:0];
    [encoder setBuffer:totals offset:0 atIndex:1];
    const std::array<uint32_t, 2> params{count, 7};
    [encoder setBytes:params.data() length:sizeof(params) atIndex:4];
    [encoder setThreadgroupMemoryLength:64 atIndex:3];
    [encoder dispatchThreadgroups:MTLSizeMake(3, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    complete(command, encoder);

    constexpr std::array<uint32_t, 8> words{11, 7u << 16 | 1, 23, 6u << 16 | 2,
                                           43, 5u << 16 | 3, 83, 4u << 16 | 4};
    std::array<uint32_t, 16> reference{};
    for (const auto value : values) {
        const auto bin = (value + params[1]) & 15;
        reference[bin] += words[bin & 7] & 7;
    }
    require(std::memcmp(reference.data(), totals.contents, sizeof(reference)) == 0,
            "Metal histogram differs from the CPU reference");

    std::array<uint32_t, 7> counters{UINT32_MAX, 0, 0, UINT32_MAX, 0, 0, 7};
    const auto output = [device newBufferWithBytes:counters.data() length:sizeof(counters)
                                           options:MTLResourceStorageModeShared];
    const std::array<uint32_t, 4> counts{0, 3, 1, 1};
    const auto indirect = [device newBufferWithBytes:counts.data() length:sizeof(counts)
                                             options:MTLResourceStorageModeShared];
    require(output && indirect, "Metal reference indirect buffers unavailable");
    const auto indirect_command = [queue commandBuffer];
    const auto indirect_encoder = [indirect_command computeCommandEncoder];
    [indirect_encoder setComputePipelineState:pipeline(device, library, @"phase2_particle_atomics")];
    [indirect_encoder setBuffer:output offset:0 atIndex:0];
    [indirect_encoder dispatchThreadgroupsWithIndirectBuffer:indirect
                                       indirectBufferOffset:sizeof(uint32_t)
                                      threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    complete(indirect_command, indirect_encoder);
    const std::array<uint32_t, 7> atomic_reference{0, 95, 255, ~255u, 0, 19, 29};
    require(std::memcmp(atomic_reference.data(), output.contents, sizeof(atomic_reference)) == 0,
            "Metal indirect atomics differ from the CPU reference");
}

void grid_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    constexpr unsigned width = 11, height = 5, depth = 3;
    using Pixel = std::array<uint32_t, 4>;
    const auto output = [device newBufferWithLength:width * height * depth * sizeof(Pixel)
                                            options:MTLResourceStorageModeShared];
    require(output != nil, "Metal reference grid buffer unavailable");
    std::memset(output.contents, 0, output.length);
    const auto command = [queue commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline(device, library, @"phase2_grid")];
    [encoder setBuffer:output offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(width, height, depth)
        threadsPerThreadgroup:MTLSizeMake(8, 4, 2)];
    complete(command, encoder);
    const auto* values = static_cast<const Pixel*>(output.contents);
    for (unsigned z = 0; z < depth; ++z)
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x) {
                const unsigned group_size = (x < 8 ? 8 : 3) * (y < 4 ? 4 : 1) * (z < 2 ? 2 : 1);
                const Pixel expected{width, height, group_size, x / 8 + 7 * (y / 4) + 31 * (z / 2)};
                require(values[(z * height + y) * width + x] == expected,
                        "Metal remainder grid differs from the CPU reference");
            }
}

void texture_reference(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue)
{
    constexpr int width = 19, height = 15;
    const MTLRegion region = MTLRegionMake2D(0, 0, width, height);
    const auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                               width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const auto source = [device newTextureWithDescriptor:descriptor];
    const auto target = [device newTextureWithDescriptor:descriptor];
    require(source && target, "Metal reference textures unavailable");

    std::array<float, width * height> input{}, result{};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            input[y * width + x] = float((x * 67 + y * 29 + x * y * 14) & 255) / 256.0f;
    [source replaceRegion:region mipmapLevel:0 withBytes:input.data() bytesPerRow:width * sizeof(float)];
    auto at = [&](int x, int y) {
        return input[std::clamp(y, 0, height - 1) * width + std::clamp(x, 0, width - 1)];
    };
    auto run = [&](NSString* name, id<MTLSamplerState> sampler, bool second) {
        const auto command = [queue commandBuffer];
        const auto encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline(device, library, name)];
        [encoder setTexture:source atIndex:2];
        if (second)
            [encoder setTexture:source atIndex:5];
        [encoder setTexture:target atIndex:7];
        if (sampler)
            [encoder setSamplerState:sampler atIndex:3];
        [encoder dispatchThreads:MTLSizeMake(width, height, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 4, 1)];
        complete(command, encoder);
        [target getBytes:result.data() bytesPerRow:width * sizeof(float) fromRegion:region mipmapLevel:0];
    };
    auto compare = [&](auto expectation, float tolerance, const char* message) {
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                require(std::abs(result[y * width + x] - expectation(x, y)) <= tolerance, message);
    };

    run(@"phase2_sobel", nil, false);
    compare([&](int x, int y) {
        float gx = 0, gy = 0;
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                const float sample = at(x + dx, y + dy);
                gx += sample * dx * (dy == 0 ? 2 : 1);
                gy += sample * dy * (dx == 0 ? 2 : 1);
            }
        return std::abs(gx) + std::abs(gy);
    }, 0.0f, "Metal Sobel differs from the CPU reference");

    for (const MTLSamplerMinMagFilter mode : {MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterLinear}) {
        const auto sampler_desc = [MTLSamplerDescriptor new];
        sampler_desc.minFilter = sampler_desc.magFilter = mode;
        const auto sampler = [device newSamplerStateWithDescriptor:sampler_desc];
        require(sampler != nil, "Metal reference sampler unavailable");
        run(@"phase2_gaussian_sample", sampler, false);
        auto sample = [&](int x, int y) {
            if (mode == MTLSamplerMinMagFilterNearest)
                return at(x, y);
            return 0.5625f * at(x, y) + 0.1875f * (at(x + 1, y) + at(x, y + 1)) +
                   0.0625f * at(x + 1, y + 1);
        };
        compare([&](int x, int y) {
            return 0.125f * (4 * sample(x, y) + sample(x - 1, y) + sample(x + 1, y) +
                             sample(x, y - 1) + sample(x, y + 1));
        }, 0.003f, "Metal Gaussian sampling differs from the CPU reference");
    }

    run(@"phase2_feature_match", nil, true);
    compare([&](int x, int y) {
        const float difference = at(x, y) - at(x + 1, y);
        return difference * difference;
    }, 0.00001f, "Metal feature matching differs from the CPU reference");
}
// Each group tests a different live lane, followed by nobody and everybody.
// Reuse the words across iterations so the join after the read matters too.
void vote_reference(id<MTLDevice> device)
{
    NSString* source = [NSString stringWithUTF8String:R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void votes(device uint2 *out [[buffer(0)]],
                  uint x [[thread_index_in_threadgroup]], uint n [[threads_per_threadgroup]],
                  uint group [[threadgroup_position_in_grid]], uint wave [[simdgroup_index_in_threadgroup]],
                  uint count [[simdgroups_per_threadgroup]])
{
    threadgroup atomic_uint word, slots[4];
    uint2 history = 0;
    for (uint k = 0; k < 4; ++k) {
        bool live = (group == x || group == n + 1) && (k & 1) == 0;
        atomic_store_explicit(&word, 0u, memory_order_relaxed);
        atomic_store_explicit(&slots[wave], uint(simd_any(live)), memory_order_relaxed);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        atomic_fetch_or_explicit(&word, uint(live), memory_order_relaxed);
        uint folded = 0;
        for (uint i = 0; i < count; ++i)
            folded |= atomic_load_explicit(&slots[i], memory_order_relaxed);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        history = history * 2u + uint2(atomic_load_explicit(&word, memory_order_relaxed), folded);
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[group * n + x] = history;
}
)MSL"];
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library)
        throw std::runtime_error(error.localizedDescription.UTF8String);
    auto state = pipeline(device, library, @"votes");
    auto queue = [device newCommandQueue];
    for (NSUInteger waves = 1; waves <= 4; ++waves) {
        const NSUInteger n = waves * state.threadExecutionWidth;
        const NSUInteger words = (n + 2) * n * 2;
        auto output = [device newBufferWithLength:words * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        auto command = [queue commandBuffer];
        auto encoder = [command computeCommandEncoder];
        require(output && encoder, "Metal vote resources unavailable");
        std::memset(output.contents, 0xff, output.length);
        [encoder setComputePipelineState:state];
        [encoder setBuffer:output offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(n + 2, 1, 1) threadsPerThreadgroup:MTLSizeMake(n, 1, 1)];
        complete(command, encoder);
        auto result = static_cast<const uint32_t*>(output.contents);
        for (NSUInteger i = 0; i < words; ++i)
            require(result[i] == (i / (2 * n) == n ? 0u : 10u), "Metal vote differs from host reduction");
    }
    std::cout << "Vote reference on " << device.name.UTF8String << ", SIMD width "
              << state.threadExecutionWidth << '\n';
}

// Compare the shared exchange recurrence and the ballot identities with
// an independent host count. Give adjacent SIMD groups different masks.
void count_reference(id<MTLDevice> device)
{
    NSString* source = [NSString stringWithUTF8String:R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void counts(device uint4 *out [[buffer(0)]], device const uint *masks [[buffer(1)]],
                   uint x [[thread_index_in_threadgroup]], uint group [[threadgroup_position_in_grid]],
                   uint lane [[thread_index_in_simdgroup]], uint wave [[simdgroup_index_in_threadgroup]])
{
    threadgroup uint values[64];
    uint bit = (masks[group * 2 + wave] >> lane) & 1u;
    uint mask = simd_or(bit << lane);
    uint prefix = bit, total = bit, subtotal = 0;
    for (uint k = 1; k <= 16; k *= 2) {
        values[x] = prefix;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (lane >= k)
            prefix += values[x - k];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    for (uint k = 1; k <= 16; k *= 2) {
        values[x] = total;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (k == 16)
            subtotal = total;
        total += values[(x ^ k) & ~(k - 1u)];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    uint i = 2 * (group * 64 + x);
    out[i] = uint4(prefix, subtotal, total, bit);
    out[i + 1] = uint4(popcount(mask & (~0u >> (31 - lane))),
                       popcount(mask & (65535u << (lane & 16u))), popcount(mask), bit);
}
)MSL"];
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library)
        throw std::runtime_error(error.localizedDescription.UTF8String);
    auto state = pipeline(device, library, @"counts");
    require(state.threadExecutionWidth == 32, "Count reference needs 32-lane Metal SIMD groups");
    std::array<uint32_t, 2048> masks{0, ~0u, 0x55555555, 0xaaaaaaaa};
    uint32_t seed = 17;
    for (unsigned i = 4; i < masks.size(); i += 2) {
        masks[i] = i < 68 ? 1u << ((i - 4) / 2) : (seed = 1664525u * seed + 1013904223u);
        masks[i + 1] = ~masks[i];
    }
    constexpr auto shared = MTLResourceStorageModeShared;
    auto input = [device newBufferWithBytes:masks.data() length:sizeof(masks) options:shared];
    auto output = [device newBufferWithLength:masks.size() * 32 * 8 * sizeof(uint32_t) options:shared];
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    require(input && output && encoder, "Metal count resources unavailable");
    std::memset(output.contents, 0xff, output.length);
    [encoder setComputePipelineState:state];
    [encoder setBuffer:output offset:0 atIndex:0];
    [encoder setBuffer:input offset:0 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(masks.size() / 2, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    complete(command, encoder);
    auto result = static_cast<const uint32_t*>(output.contents);
    for (auto mask : masks) {
        unsigned prefix = 0;
        for (unsigned x = 0; x < 32; ++x) {
            unsigned bit = (mask >> x) & 1u;
            prefix += bit;
            unsigned subtotal = std::popcount(uint16_t(mask >> (x < 16 ? 0 : 16)));
            unsigned total = std::popcount(mask);
            for (unsigned variant = 0; variant < 2; ++variant) {
                require(result[0] == prefix && result[1] == subtotal && result[2] == total &&
                        result[3] == bit, "Metal counts differ from host reduction");
                result += 4;
            }
        }
    }
    std::cout << "Count reference on " << device.name.UTF8String << ", " << masks.size() << " masks\n";
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 3 && argc != 2)
        return 2;
    @autoreleasepool {
        try {
            const auto device = MTLCreateSystemDefaultDevice();
            if (!device)
                return 77;
            if (argc == 2) {
                if (std::string_view(argv[1]) == "votes")
                    vote_reference(device);
                else if (std::string_view(argv[1]) == "counts")
                    count_reference(device);
                else
                    return 2;
                return 0;
            }
            NSError* error = nil;
            const auto path = [NSString stringWithUTF8String:argv[2]];
            const std::string_view test(argv[1]);
            id<MTLLibrary> library;
            if (test == "tile") {
                NSString* source = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&error];
                if (source)
                    library = [device newLibraryWithSource:source options:nil error:&error];
            } else {
                library = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
            }
            if (!library)
                throw std::runtime_error(error.localizedDescription.UTF8String);
            const auto queue = [device newCommandQueue];
            require(queue != nil, "Metal reference command queue unavailable");
            if (test == "tile")
                tile_reference(device, library, queue);
            else if (test == "compute")
                compute_reference(device, library, queue);
            else if (test == "grid")
                grid_reference(device, library, queue);
            else if (test == "half")
                half_reference(device, library, queue);
            else if (test == "textures")
                texture_reference(device, library, queue);
            else if (test == "rt-to-texture")
                rt_texture_reference(device, library, queue);
            else
                return 2;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    return 0;
}
