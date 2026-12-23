// SPDX-License-Identifier: MIT
// Clear-value conversion probe: clears 1x1 render targets of every normalized,
// packed, small-float and depth format Direct packs in software with chosen
// double values (MTLClearColor / clearDepth are double), reads the stored bits
// back and prints one line per value: "format value-bits stored-bits". The
// values sit on and around every rounding tie, on both sides of the float
// narrowing, so the conversion rules can be told apart; the rules found and a
// selection of the rows are pinned by direct-a830/rop/DirectClearMac.inc.
//   xcrun clang++ -std=c++17 -fobjc-arc -framework Metal -framework Foundation \
//       clearconv.mm -o clearconv
//   ./clearconv > mac.txt
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <vector>

struct Format {
    const char* name;
    MTLPixelFormat format;
    unsigned bytes;
    bool depth;
    std::vector<int> widths;   // channel widths whose ties to sample; negative: snorm
};

static void push_ties(std::vector<double>& out, double max, int lo, int hi, int step)
{
    for (int k = lo; k <= hi; k += step) {
        const double exact = k / max, tie = (k + 0.5) / max;
        for (double t : {exact, tie}) {
            out.push_back(t);
            out.push_back(nextafter(t, INFINITY));
            out.push_back(nextafter(t, -INFINITY));
            const float f = (float)t;
            out.push_back((double)f);
            out.push_back((double)nextafterf(f, INFINITY));
            out.push_back((double)nextafterf(f, -INFINITY));
        }
    }
}

static std::vector<double> values_for(const Format& f)
{
    std::vector<double> out = {0, 1, -0, 0.5, 0.25, 0.75, 0.3, 0.6, 0.2, 0.7, 0.1, 0.125,
                               32768.0 / 65535.0, 16384.0 / 65535.0, 49152.0 / 65535.0,
                               -0.5, -1, 1.5, -2, 2, NAN, 1e-9, 1 - 1e-9};
    for (int w : f.widths) {
        const bool snorm = w < 0;
        const int bits = snorm ? -w : w;
        const double max = snorm ? double((1 << (bits - 1)) - 1) : double((1u << bits) - 1);
        const int step = bits >= 16 ? 257 : bits >= 12 ? 13 : 1;
        push_ties(out, max, snorm ? -int(max) : 0, int(max), step);
        if (bits >= 16) {
            push_ties(out, max, 0, 64, 1);
            push_ties(out, max, int(max) - 64, int(max), 1);
        }
    }
    if (!strcmp(f.name, "r16float") || !strcmp(f.name, "rg11b10float") || !strcmp(f.name, "rgb9e5float")) {
        // Ties of the destination mantissa with a sticky bit only the double keeps.
        for (double base : {1.0, 0.5, 0.0625, 3.0, 100.0, 1000.0, 0.001}) {
            for (int frac : {5, 6, 9, 10}) {
                const double ulp = ldexp(base, -frac);
                for (double k : {0.5, 1.5, 2.5, 3.5}) {
                    const double t = base + k * ulp;
                    out.push_back(t);
                    out.push_back(t + ldexp(t, -40));
                    out.push_back(t - ldexp(t, -40));
                }
            }
        }
    }
    unsigned seed = 12345;
    for (int i = 0; i < 2000; ++i) {
        seed = seed * 1664525u + 1013904223u;
        out.push_back(-0.1 + 1.2 * (seed / 4294967296.0));
    }
    return out;
}

int main()
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { fprintf(stderr, "no Metal device\n"); return 1; }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        fprintf(stderr, "device %s depth24Stencil8 %d\n", device.name.UTF8String,
                (int)device.depth24Stencil8PixelFormatSupported);
        const std::vector<Format> formats = {
            {"r8unorm", MTLPixelFormatR8Unorm, 1, false, {8}},
            {"r16unorm", MTLPixelFormatR16Unorm, 2, false, {16}},
            {"r8snorm", MTLPixelFormatR8Snorm, 1, false, {-8}},
            {"r16snorm", MTLPixelFormatR16Snorm, 2, false, {-16}},
            {"rgba8unorm", MTLPixelFormatRGBA8Unorm, 4, false, {8}},
            {"rgba8srgb", MTLPixelFormatRGBA8Unorm_sRGB, 4, false, {8}},
            {"rgb10a2unorm", MTLPixelFormatRGB10A2Unorm, 4, false, {10, 2}},
            {"b5g6r5unorm", MTLPixelFormatB5G6R5Unorm, 2, false, {5, 6}},
            {"a1bgr5unorm", MTLPixelFormatA1BGR5Unorm, 2, false, {5, 1}},
            {"abgr4unorm", MTLPixelFormatABGR4Unorm, 2, false, {4}},
            {"bgr10xr", MTLPixelFormatBGR10_XR, 4, false, {}},
            {"bgr10xrsrgb", MTLPixelFormatBGR10_XR_sRGB, 4, false, {}},
            {"r16float", MTLPixelFormatR16Float, 2, false, {}},
            {"rg11b10float", MTLPixelFormatRG11B10Float, 4, false, {}},
            {"rgb9e5float", MTLPixelFormatRGB9E5Float, 4, false, {}},
            {"depth16", MTLPixelFormatDepth16Unorm, 2, true, {16}},
            {"depth32float", MTLPixelFormatDepth32Float, 4, true, {}},
        };
        for (const Format& f : formats) {
            const std::vector<double> values = values_for(f);
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.format
                                                                                         width:1 height:1 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModePrivate;
            const size_t per = f.depth ? 1 : 8;
            const size_t stride = 256;
            id<MTLBuffer> out = [device newBufferWithLength:values.size() * stride options:MTLResourceStorageModeShared];
            std::vector<id<MTLTexture>> textures;
            for (size_t i = 0; i < per; ++i) {
                id<MTLTexture> t = [device newTextureWithDescriptor:td];
                if (!t) { fprintf(stderr, "skip %s: no texture\n", f.name); goto next; }
                textures.push_back(t);
            }
            for (size_t base = 0; base < values.size(); base += per * 32) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (size_t group = base; group < values.size() && group < base + per * 32; group += per) {
                    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.renderTargetWidth = 1;
                    rp.renderTargetHeight = 1;
                    size_t n = 0;
                    for (; n < per && group + n < values.size(); ++n) {
                        const double v = values[group + n];
                        if (f.depth) {
                            rp.depthAttachment.texture = textures[n];
                            rp.depthAttachment.loadAction = MTLLoadActionClear;
                            rp.depthAttachment.storeAction = MTLStoreActionStore;
                            rp.depthAttachment.clearDepth = v;
                        } else {
                            rp.colorAttachments[n].texture = textures[n];
                            rp.colorAttachments[n].loadAction = MTLLoadActionClear;
                            rp.colorAttachments[n].storeAction = MTLStoreActionStore;
                            rp.colorAttachments[n].clearColor = MTLClearColorMake(v, v, v, v);
                        }
                    }
                    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                    for (size_t i = 0; i < n; ++i)
                        [blit copyFromTexture:textures[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out destinationOffset:(group + i) * stride
                       destinationBytesPerRow:f.bytes destinationBytesPerImage:f.bytes];
                    [blit endEncoding];
                }
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.error) { fprintf(stderr, "%s: %s\n", f.name, cb.error.description.UTF8String); return 1; }
            }
            for (size_t i = 0; i < values.size(); ++i) {
                uint64_t bits;
                memcpy(&bits, &values[i], 8);
                const uint8_t* p = (const uint8_t*)out.contents + i * stride;
                uint32_t stored = 0;
                memcpy(&stored, p, f.bytes);
                printf("%s %016llx %0*x\n", f.name, (unsigned long long)bits, int(f.bytes * 2), stored);
            }
        next:;
        }
    }
    return 0;
}
