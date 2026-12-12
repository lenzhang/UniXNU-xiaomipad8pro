/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../gfx/DirectGraphicsXR.h"
#include "../tex/DirectTextureDescriptors.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

extern "C" bool piano_test_xr_fold(gfx_xr_class, float*, unsigned);

namespace {
using namespace piano::a830::tex;
constexpr unsigned side = 32, extent = 4 * (side - 1) + 1;
using Pixel = std::array<float, 4>;

std::vector<std::byte> pattern(bool packed)
{
    std::vector<std::byte> data(side * side * (packed ? 4 : 8));
    for (unsigned i = 0; i < side * side; ++i) {
        // Each color visits all 1024 codes. Alpha covers every code in [0,1].
        const unsigned b = i, g = (i * 509 + 384) % 1024, r = (i * 83 + 894) % 1024;
        if (packed) {
            const uint32_t word = b | g << 10 | r << 20 | (i % 4) << 30;
            std::memcpy(data.data() + 4 * i, &word, 4);
        } else {
            const uint16_t words[]{uint16_t(b << 6), uint16_t(g << 6), uint16_t(r << 6),
                                   uint16_t((384 + i % 511) << 6)};
            std::memcpy(data.data() + 8 * i, words, 8);
        }
    }
    return data;
}

std::vector<float> apple(id<MTLDevice> device, id<MTLRenderPipelineState> pipeline,
                         MTLPixelFormat format, const std::vector<std::byte>& data)
{
    auto texture = [&](MTLPixelFormat type, unsigned size, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:type
                                       width:size height:size mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        return [device newTextureWithDescriptor:desc];
    };
    auto input = texture(format, side, MTLTextureUsageShaderRead);
    auto target = texture(MTLPixelFormatRGBA32Float, extent, MTLTextureUsageRenderTarget);
    auto* sampler = [MTLSamplerDescriptor new];
    sampler.minFilter = sampler.magFilter = MTLSamplerMinMagFilterLinear;
    auto filtering = [device newSamplerStateWithDescriptor:sampler];
    if (!input || !target || !filtering)
        throw std::runtime_error("Apple XR10 reference texture or sampler unavailable");
    [input replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0
               withBytes:data.data() bytesPerRow:data.size() / side];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto command = [[device newCommandQueue] commandBuffer];
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:input atIndex:3];
    [encoder setFragmentSamplerState:filtering atIndex:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(command.error.localizedDescription.UTF8String ?: "Apple XR10 draw failed");
    std::vector<float> output(extent * extent * 4);
    [target getBytes:output.data() bytesPerRow:extent * sizeof(Pixel)
          fromRegion:MTLRegionMake2D(0, 0, extent, extent) mipmapLevel:0];
    return output;
}

std::vector<float> direct(Format format, const std::vector<std::byte>& data)
{
    const auto layout = TextureLayout::create({.format = format, .width = side, .height = side,
        .linear_import = LinearImport{uint32_t(data.size() / side)}});
    const auto d = pack_texture(layout, {}, {0x10000, data.size()}).sampled;
    const auto hw = d[3] & 0xff;
    const unsigned pitch = (d[6] & 0xffffff) / 8;
    const auto selectors = (d[3] >> 10) & 0xfff;
    const auto rgba = 3u | 4u << 3 | 5u << 6 | 6u << 9;
    const auto bgra = 5u | 4u << 3 | 3u << 6 | 6u << 9;
    if (hw != (format == Format::bgr10_xr ? 0x36u : 0x60u) || pitch != data.size() / side ||
        (selectors != rgba && selectors != bgra) || (d[4] & 32))
        throw std::runtime_error("unexpected XR10 texture descriptor");
    auto fetch = [&](unsigned x, unsigned y) {
        const auto* row = data.data() + pitch * std::min(y, side - 1);
        x = std::min(x, side - 1);
        Pixel pixel;
        if (hw == 0x36) {
            uint32_t word;
            std::memcpy(&word, row + x * 4, 4);
            for (unsigned c = 0; c < 3; ++c)
                pixel[c] = ((word >> (10 * c)) & 1023) / 1023.f;
            pixel[3] = (word >> 30) / 3.f;
        } else {
            uint16_t words[4];
            std::memcpy(words, row + x * 8, 8);
            for (unsigned c = 0; c < 4; ++c)
                pixel[c] = words[c] / 65535.f;
        }
        if ((d[3] >> 8 & 3) == 1)
            std::swap(pixel[0], pixel[2]);
        if (selectors == bgra)
            std::swap(pixel[0], pixel[2]);
        return pixel;
    };
    std::vector<float> output;
    for (unsigned y = 0; y < extent; ++y) {
        for (unsigned x = 0; x < extent; ++x) {
            const auto a = fetch(x / 4, y / 4), b = fetch(x / 4 + 1, y / 4);
            const auto c = fetch(x / 4, y / 4 + 1), e = fetch(x / 4 + 1, y / 4 + 1);
            const float s = (x % 4) * .25f, t = (y % 4) * .25f;
            for (unsigned k = 0; k < 4; ++k)
                output.push_back(std::lerp(std::lerp(a[k], b[k], s), std::lerp(c[k], e[k], s), t));
        }
        if (!piano_test_xr_fold(format == Format::bgr10_xr ? GFX_XR_BGR : GFX_XR_BGRA,
                                output.data() + y * extent * 4, extent))
            throw std::runtime_error("XR10 NIR did not fold");
    }
    return output;
}
} // namespace

void xr_reference(const char* path)
{
    auto device = MTLCreateSystemDefaultDevice();
    NSError* error = nil;
    auto library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (!library)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "Apple Metal unavailable");
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"xr_vs"];
    desc.fragmentFunction = [library newFunctionWithName:@"xr_fs"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "Apple XR10 pipeline failed");
    for (bool packed : {true, false}) {
        const auto input = pattern(packed);
        const auto format = packed ? MTLPixelFormatBGR10_XR : MTLPixelFormatBGRA10_XR;
        const auto expected = apple(device, pipeline, format, input);
        const auto actual = direct(packed ? Format::bgr10_xr : Format::bgra10_xr, input);
        float center = 0, filtered = 0, alpha = 0;
        for (size_t i = 0; i < actual.size(); ++i) {
            const float diff = std::abs(actual[i] - expected[i]);
            if (!std::isfinite(diff))
                throw std::runtime_error("non-finite XR10 sample");
            const auto x = i / 4 % extent, y = i / 4 / extent;
            auto& worst = i % 4 == 3 ? alpha : (x % 4 || y % 4 ? filtered : center);
            worst = std::max(worst, diff);
        }
        std::cout << device.name.UTF8String << " format " << format << " samples " << actual.size() / 4
                  << " max absolute error RGB center " << center << " filtered " << filtered
                  << " alpha " << alpha << " max codes " << 510 * std::max({center, filtered, alpha}) << "\n";
        if (std::max({center, filtered, alpha}) > .001f)
            throw std::runtime_error("XR10 Apple differential exceeded 0.001");
    }
}
