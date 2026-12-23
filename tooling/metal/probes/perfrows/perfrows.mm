// SPDX-License-Identifier: MIT
// perfrows: the known-positive rows of the per-pass GPU profile. Each row renders its own pass N times, one command
// buffer per frame; with the profile trigger armed (piano-gpu-profile.perfrows), every pass has a line whose fragment
// function names the row, and analyze-gpu-profile.py --rows checks the unit that must dominate:
//   fill  perfrows_fill_fs  2048x2048 RGBA8, 16 blended full-screen layers   -> RB (blend/ROP), RAS
//   tex   perfrows_tex_fs   1024x1024, 24 bilinear taps of a 2048x2048 image -> TP
//   alu   perfrows_alu_fs   1024x1024, 3 x 2048 dependent FMAs per pixel     -> SP
// Usage: perfrows [--frames N] [--row fill|tex|alu]...   Prints one "row NAME frames=N wall_ms=..." line per row.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach/mach_time.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

double now_ms()
{
    static mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t{}; mach_timebase_info(&t); return t; }();
    return double(mach_absolute_time()) * tb.numer / tb.denom / 1e6;
}

id<MTLRenderPipelineState> pipeline(id<MTLDevice> device, id<MTLLibrary> library, const char* fs, bool blend)
{
    auto* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"perfrows_vs"];
    d.fragmentFunction = [library newFunctionWithName:[NSString stringWithUTF8String:fs]];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (blend) {
        auto* a = d.colorAttachments[0];
        a.blendingEnabled = YES;
        a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    NSError* error = nil;
    auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!state)
        std::fprintf(stderr, "perfrows: pipeline %s: %s\n", fs, error.localizedDescription.UTF8String);
    return state;
}

id<MTLTexture> target(id<MTLDevice> device, NSUInteger size)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:size height:size
                                                             mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:d];
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        unsigned frames = 30;
        std::vector<std::string> rows;
        for (int i = 1; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--frames") && i + 1 < argc)
                frames = unsigned(std::max(1, std::atoi(argv[++i])));
            else if (!std::strcmp(argv[i], "--row") && i + 1 < argc)
                rows.emplace_back(argv[++i]);
            else {
                std::fprintf(stderr, "usage: %s [--frames N] [--row fill|tex|alu]...\n", argv[0]);
                return 2;
            }
        }
        if (rows.empty())
            rows = {"fill", "tex", "alu"};
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "perfrows: no Metal device\n");
            return 1;
        }
        unsigned long size = 0;
        const auto* bytes = getsectiondata(&_mh_execute_header, "__DATA", "__metallib", &size);
        NSError* error = nil;
        id<MTLLibrary> library = bytes ? [device newLibraryWithData:dispatch_data_create(bytes, size, nil,
                                                                                          DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                                              error:&error] : nil;
        if (!library) {
            std::fprintf(stderr, "perfrows: no library: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        // The sampled image: 2048x2048 RGBA8 with a pattern (private storage, filled by a blit).
        auto* imageDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2048
                                                                            height:2048 mipmapped:NO];
        imageDesc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> image = [device newTextureWithDescriptor:imageDesc];
        std::vector<uint32_t> pixels(2048 * 2048);
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = uint32_t(i * 2654435761u) | 0xff000000u;
        [image replaceRegion:MTLRegionMake2D(0, 0, 2048, 2048) mipmapLevel:0 withBytes:pixels.data()
                 bytesPerRow:2048 * 4];
        auto* samplerDesc = [MTLSamplerDescriptor new];
        samplerDesc.minFilter = samplerDesc.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:samplerDesc];
        const uint32_t iterations = 2048;
        int failed = 0;
        for (const auto& row : rows) {
            const bool fill = row == "fill", tex = row == "tex", alu = row == "alu";
            if (!fill && !tex && !alu) {
                std::fprintf(stderr, "perfrows: unknown row %s\n", row.c_str());
                return 2;
            }
            const char* fs = fill ? "perfrows_fill_fs" : tex ? "perfrows_tex_fs" : "perfrows_alu_fs";
            auto state = pipeline(device, library, fs, fill);
            auto color = target(device, fill ? 2048 : 1024);
            if (!state || !color) {
                ++failed;
                continue;
            }
            double total = 0, worst = 0;
            unsigned errors = 0;
            for (unsigned f = 0; f < frames; ++f) {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = color;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
                [enc setRenderPipelineState:state];
                if (tex) {
                    [enc setFragmentTexture:image atIndex:0];
                    [enc setFragmentSamplerState:sampler atIndex:0];
                }
                if (alu)
                    [enc setFragmentBytes:&iterations length:sizeof(iterations) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:fill ? 16 : 1];
                [enc endEncoding];
                const double start = now_ms();
                [cb commit];
                [cb waitUntilCompleted];
                const double ms = now_ms() - start;
                total += ms;
                worst = std::max(worst, ms);
                errors += cb.status != MTLCommandBufferStatusCompleted;
            }
            std::printf("row %s frames=%u wall_ms=%.3f worst_ms=%.3f errors=%u fs=%s\n", row.c_str(), frames,
                        total / frames, worst, errors, fs);
            failed += errors != 0;
        }
        return failed ? 1 : 0;
    }
}
