// SPDX-License-Identifier: MIT
// Content of small texture uploads in a row. Core Graphics writes the gradients of a canvas frame as 2x1 uploads down the rows of
// 2048x32 RGBA8 textures; the driver puts a run of them in one stream, and four of them land in one 16x4 compression block. Every
// texel of the textures is read back, by a blit and by getBytes, and compared with a copy kept by the CPU: the texels between the
// uploads show a block that was written back stale.
//   page     300 uploads as the page makes them: x = 0, rows 0 to 31, then the next texture
//   one      300 uploads into one texture: rows 0 to 31, then two texels to the right
//   mixed    300 uploads of 1 to 24 texels anywhere in one texture, also over each other
// usage: uploadjoin [ROUNDS]     exit 0 when every texel is right
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

static constexpr uint32_t width = 2048, height = 32, uploads = 300;

struct Image {
    id<MTLTexture> texture;
    std::vector<uint32_t> expected, before;   // before: the texels as this round found them
};

int main(int argc, char** argv)
{
    @autoreleasepool {
        const int rounds = argc > 1 ? atoi(argv[1]) : 100;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue || rounds < 1) {
            std::puts("uploadjoin FAIL: no Metal device or no rounds");
            return 2;
        }
        std::printf("uploadjoin device=%s rounds=%d\n", device.name.UTF8String, rounds);
        std::mt19937 random(1);
        bool failed = false;
        for (const char* mode : {"page", "one", "mixed"}) {
            const bool page = !std::strcmp(mode, "page"), mixed = !std::strcmp(mode, "mixed");
            std::vector<Image> images(page ? (uploads + height - 1) / height : 1);
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                                 width:width height:height mipmapped:NO];
            for (auto& image : images) {
                image.texture = [device newTextureWithDescriptor:descriptor];
                image.expected.resize(width * height);
                for (auto& texel : image.expected)
                    texel = random();
                [image.texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0
                                   withBytes:image.expected.data() bytesPerRow:width * 4];
            }
            const size_t bytes = width * height * 4;
            id<MTLBuffer> copied = [device newBufferWithLength:bytes * images.size() options:MTLResourceStorageModeShared];
            uint64_t wrong = 0, stale = 0;
            for (int round = 0; round < rounds; ++round) @autoreleasepool {
                for (auto& image : images)
                    image.before = image.expected;
                for (uint32_t i = 0; i < uploads; ++i) {
                    auto& image = images[page ? i / height : 0];
                    const uint32_t count = mixed ? 1 + random() % 24 : 2;
                    const uint32_t x = mixed ? random() % (width - count) : page ? 0 : i / height * 2;
                    const uint32_t y = mixed ? random() % height : i % height;
                    uint32_t texels[24];
                    for (uint32_t k = 0; k < count; ++k)
                        texels[k] = image.expected[y * width + x + k] = random();
                    [image.texture replaceRegion:MTLRegionMake2D(x, y, count, 1) mipmapLevel:0 withBytes:texels bytesPerRow:count * 4];
                }
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                for (size_t i = 0; i < images.size(); ++i)
                    [blit copyFromTexture:images[i].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(width, height, 1) toBuffer:copied destinationOffset:i * bytes
                   destinationBytesPerRow:width * 4 destinationBytesPerImage:bytes];
                [blit endEncoding];
                [commands commit];
                [commands waitUntilCompleted];
                if (commands.status != MTLCommandBufferStatusCompleted) {
                    std::printf("uploadjoin %s FAIL: the copy ended with %s\n", mode, commands.error.localizedDescription.UTF8String ?: "no error");
                    return 1;
                }
                std::vector<uint32_t> read(width * height);
                for (size_t i = 0; i < images.size(); ++i) {
                    [images[i].texture getBytes:read.data() bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
                    const auto* blitted = static_cast<const uint32_t*>(copied.contents) + i * width * height;
                    for (uint32_t t = 0; t < width * height; ++t)
                        for (const uint32_t got : {blitted[t], read[t]})
                            if (got != images[i].expected[t]) {
                                if (!wrong)
                                    std::printf("uploadjoin %s: round %d texture %zu texel %u,%u is %08x, expected %08x, before the round %08x\n",
                                                mode, round, i, t % width, t / width, got, images[i].expected[t], images[i].before[t]);
                                ++wrong, stale += got == images[i].before[t];
                            }
                }
            }
            std::printf("uploadjoin %s %s uploads=%llu texels_compared=%llu wrong=%llu stale=%llu\n", mode, wrong ? "FAIL" : "PASS",
                        (unsigned long long)uploads * rounds, 2ull * width * height * images.size() * rounds, (unsigned long long)wrong,
                        (unsigned long long)stale);
            failed |= wrong != 0;
        }
        std::puts(failed ? "uploadjoin FAIL" : "uploadjoin PASS");
        return failed;
    }
}
