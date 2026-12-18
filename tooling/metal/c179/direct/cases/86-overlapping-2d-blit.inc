/* SPDX-License-Identifier: MIT */
// dm-86: Overlapping 2D blit copies inside a single buffer or linear texture
// (Photos 1x command_buffer_failed: overlapping 2D copy in one buffer has no safe row order).

namespace dm86Fixture {

static uint32_t pixelFor(uint32_t x, uint32_t y, uint32_t seed)
{
    return 0xff000000u | ((seed & 0xffu) << 16) | ((y & 0xffu) << 8) | (x & 0xffu);
}

static void fillPattern(std::vector<uint32_t>& buf, uint32_t stridePx, uint32_t w, uint32_t h, uint32_t seed)
{
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            buf[y * stridePx + x] = pixelFor(x, y, seed);
}

static void applyRefCopy2D(std::vector<uint8_t>& bytes, size_t srcOff, size_t srcPitch,
                           size_t dstOff, size_t dstPitch, size_t rowBytes, size_t rows)
{
    std::vector<uint8_t> snap(rowBytes * rows);
    for (size_t r = 0; r < rows; ++r)
        std::memcpy(snap.data() + r * rowBytes, bytes.data() + srcOff + r * srcPitch, rowBytes);
    for (size_t r = 0; r < rows; ++r)
        std::memcpy(bytes.data() + dstOff + r * dstPitch, snap.data() + r * rowBytes, rowBytes);
}

void run(id<MTLDevice> device)
{
    auto queue = [device newCommandQueue];
    require(queue != nil, "dm86 queue");

    // Part 1: Same linear texture sub-rect copies (disjoint tiles + overlapping shifts in every direction).
    {
        const uint32_t texW = 64, texH = 32, pitchBytes = 256;
        const size_t totalBytes = size_t(pitchBytes) * texH;
        id<MTLBuffer> backing = [device newBufferWithLength:totalBytes options:MTLResourceStorageModeShared];
        require(backing != nil, "dm86 backing buffer");
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:texW height:texH mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [backing newTextureWithDescriptor:desc offset:0 bytesPerRow:pitchBytes];
        require(tex != nil, "dm86 linear buffer-backed texture");

        struct Case {
            const char* name;
            uint32_t sx, sy, dx, dy, w, h;
        };
        const Case cases[] = {
            {"disjoint side-by-side", 0, 0, 32, 0, 24, 16},
            {"overlap +x",            8, 4, 16, 4, 24, 12},
            {"overlap -x",           16, 4,  8, 4, 24, 12},
            {"overlap +y",            8, 4,  8, 8, 24, 12},
            {"overlap -y",            8, 8,  8, 4, 24, 12},
            {"overlap +x+y",          8, 4, 14, 8, 24, 12},
            {"overlap -x-y",         14, 8,  8, 4, 24, 12},
            {"overlap +x-y",          8, 8, 14, 4, 24, 12},
            {"overlap -x+y",         14, 4,  8, 8, 24, 12},
            {"identity",              8, 4,  8, 4, 24, 12},
        };
        uint32_t seed = 1;
        for (const auto& c : cases) {
            std::vector<uint32_t> init(totalBytes / 4);
            fillPattern(init, pitchBytes / 4, texW, texH, seed++);
            std::memcpy(backing.contents, init.data(), totalBytes);

            std::vector<uint8_t> expect(totalBytes);
            std::memcpy(expect.data(), init.data(), totalBytes);
            applyRefCopy2D(expect,
                           size_t(c.sy) * pitchBytes + size_t(c.sx) * 4, pitchBytes,
                           size_t(c.dy) * pitchBytes + size_t(c.dx) * 4, pitchBytes,
                           size_t(c.w) * 4, c.h);

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            require(blit != nil, "dm86 blit encoder");
            [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(c.sx, c.sy, 0)
                       sourceSize:MTLSizeMake(c.w, c.h, 1)
                        toTexture:tex destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(c.dx, c.dy, 0)];
            [blit endEncoding];
            finish(cb);
            require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, c.name);
            require(std::memcmp(backing.contents, expect.data(), totalBytes) == 0, c.name);
        }
    }

    // Part 2: Mismatched-pitch overlapping 2D copy inside ONE shared MTLBuffer
    // (copyFromBuffer:toTexture: and copyFromTexture:toBuffer: -> exercises scratch staging).
    {
        const uint32_t texW = 32, texH = 8, texPitch = 256;
        const size_t totalBytes = 4096;
        id<MTLBuffer> backing = [device newBufferWithLength:totalBytes options:MTLResourceStorageModeShared];
        require(backing != nil, "dm86 mismatched backing buffer");
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:texW height:texH mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [backing newTextureWithDescriptor:desc offset:0 bytesPerRow:texPitch];
        require(tex != nil, "dm86 mismatched texture");

        // 2a: buffer (offset=64, pitch=128) -> overlapping texture (offset=0, pitch=256), 32x8 RGBA8
        {
            std::vector<uint8_t> init(totalBytes);
            for (size_t i = 0; i < totalBytes; ++i)
                init[i] = uint8_t((i * 37u + 13u) & 0xffu);
            std::memcpy(backing.contents, init.data(), totalBytes);
            std::vector<uint8_t> expect = init;
            applyRefCopy2D(expect, 64, 128, 0, texPitch, texW * 4, texH);

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:backing sourceOffset:64 sourceBytesPerRow:128 sourceBytesPerImage:128 * texH
                      sourceSize:MTLSizeMake(texW, texH, 1)
                       toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            finish(cb);
            require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
                    "dm86 mismatched-pitch buffer->texture overlap failed");
            require(std::memcmp(backing.contents, expect.data(), totalBytes) == 0,
                    "dm86 mismatched-pitch buffer->texture byte mismatch");
        }

        // 2b: texture (offset=0, pitch=256) -> overlapping buffer (offset=64, pitch=128), 32x8 RGBA8
        {
            std::vector<uint8_t> init(totalBytes);
            for (size_t i = 0; i < totalBytes; ++i)
                init[i] = uint8_t((i * 73u + 5u) & 0xffu);
            std::memcpy(backing.contents, init.data(), totalBytes);
            std::vector<uint8_t> expect = init;
            applyRefCopy2D(expect, 0, texPitch, 64, 128, texW * 4, texH);

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(texW, texH, 1)
                         toBuffer:backing destinationOffset:64 destinationBytesPerRow:128 destinationBytesPerImage:128 * texH];
            [blit endEncoding];
            finish(cb);
            require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
                    "dm86 mismatched-pitch texture->buffer overlap failed");
            require(std::memcmp(backing.contents, expect.data(), totalBytes) == 0,
                    "dm86 mismatched-pitch texture->buffer byte mismatch");
        }

        // 2c: Single-row overlapping copy (rows == 1, mismatched pitches)
        {
            std::vector<uint8_t> init(totalBytes);
            for (size_t i = 0; i < totalBytes; ++i)
                init[i] = uint8_t((i * 19u + 7u) & 0xffu);
            std::memcpy(backing.contents, init.data(), totalBytes);
            std::vector<uint8_t> expect = init;
            applyRefCopy2D(expect, 16, 128, 0, texPitch, texW * 4, 1);

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:backing sourceOffset:16 sourceBytesPerRow:128 sourceBytesPerImage:128
                      sourceSize:MTLSizeMake(texW, 1, 1)
                       toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            finish(cb);
            require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
                    "dm86 single-row overlapping copy failed");
            require(std::memcmp(backing.contents, expect.data(), totalBytes) == 0,
                    "dm86 single-row overlapping copy byte mismatch");
        }
    }

    puts("dm86 overlapping 2D blit (same-pitch + mismatched-pitch scratch) passed");
}

} // namespace dm86Fixture

static void dm86(id<MTLDevice> device, char**)
{
    dm86Fixture::run(device);
}
