/* SPDX-License-Identifier: MIT */
// dm-171: blocked-format copies at mips whose texel size is not a block multiple (conformance D01 / M12).
//
// Dawn's CompressedTextureFormatTest copies a 2x2-texel BC mip (one 4x4 block) as its block-rounded 4x4 size,
// texture to texture and texture to buffer; Metal accepts that and refuses only partial blocks inside a mip and
// unaligned origins (measured with API validation on a Mac, 12-23). Before the fix the Direct transfer refused every
// region past the texel edge ("texture transfer outside mip or partial interior block") and the command buffer failed.
// For BC1, BC7, ETC2, EAC and ASTC 4x4 / 5x4 / 12x12, at every mip down to 1x1, the case moves one blocks' worth of
// data buffer -> mip (texel edge), mip -> buffer (block edge), mip -> mip in both Dawn shapes, and checks the bytes;
// an interior partial block still fails its command buffer cleanly.

namespace dm171Fixture {

struct Format { MTLPixelFormat format; const char* name; uint32_t bw, bh, bytes; };

static id<MTLTexture> texture(id<MTLDevice> device, const Format& f, uint32_t w, uint32_t h, bool mipmapped)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.format width:w height:h mipmapped:mipmapped];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:d];
}

static bool run(id<MTLCommandQueue> queue, void (^encode)(id<MTLBlitCommandEncoder>), std::string& error)
{
    auto cb = [queue commandBuffer];
    auto blit = [cb blitCommandEncoder];
    encode(blit);
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted)
        return true;
    error = cb.error.localizedDescription.UTF8String ?: "command buffer error";
    return false;
}

} // namespace dm171Fixture

static void dm171(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using namespace dm171Fixture;
    auto queue = [device newCommandQueue];
    require(queue != nil, "dm171 queue");
    const Format formats[] = {
        {MTLPixelFormatBC1_RGBA, "bc1", 4, 4, 8},          {MTLPixelFormatBC7_RGBAUnorm, "bc7", 4, 4, 16},
        {MTLPixelFormatETC2_RGB8, "etc2", 4, 4, 8},        {MTLPixelFormatEAC_R11Unorm, "eac-r11", 4, 4, 8},
        {MTLPixelFormatASTC_4x4_LDR, "astc4x4", 4, 4, 16}, {MTLPixelFormatASTC_5x4_LDR, "astc5x4", 5, 4, 16},
        {MTLPixelFormatASTC_12x12_LDR, "astc12x12", 12, 12, 16},
    };
    unsigned copies = 0;
    for (const auto& f : formats) {
        // Two blocks and two texels: the mips are 2 blocks + 2, block + 1, half a block, ..., 1x1.
        const uint32_t W = 2 * f.bw + 2, H = 2 * f.bh + 2;
        auto src = texture(device, f, W, H, true);
        auto into = texture(device, f, W, H, true);
        require(src && into, "dm171 mipmapped blocked textures");
        for (uint32_t level = 0; level < src.mipmapLevelCount; ++level) {
            const uint32_t vw = std::max(1u, W >> level), vh = std::max(1u, H >> level);
            const uint32_t cols = (vw + f.bw - 1) / f.bw, rows = (vh + f.bh - 1) / f.bh;
            const uint32_t pw = cols * f.bw, ph = rows * f.bh, pitch = cols * f.bytes, size = pitch * rows;
            std::vector<uint8_t> data(size);
            for (uint32_t i = 0; i < size; ++i)
                data[i] = uint8_t(i * 29 + level * 3 + f.bytes);
            auto upload = [device newBufferWithBytes:data.data() length:size options:MTLResourceStorageModeShared];
            auto download = [device newBufferWithLength:size + 64 options:MTLResourceStorageModeShared];
            auto blocks = texture(device, f, pw, ph, false);
            require(upload && download && blocks, "dm171 buffers and the block-sized texture");
            std::memset(download.contents, 0xee, size + 64);
            std::string error;
            char what[256];
            // Buffer -> mip with the texel size, mip -> buffer and mip -> block texture with the block size.
            const bool ok = run(queue, ^(id<MTLBlitCommandEncoder> blit) {
                [blit copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:size
                          sourceSize:MTLSizeMake(vw, vh, 1) toTexture:src destinationSlice:0 destinationLevel:level
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit copyFromTexture:src sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(pw, ph, 1) toBuffer:download destinationOffset:0
               destinationBytesPerRow:pitch destinationBytesPerImage:size];
                [blit copyFromTexture:src sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(pw, ph, 1) toTexture:blocks destinationSlice:0 destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                // Dawn's CopyInto shape: a whole-block texture into the mip with the block size.
                [blit copyFromTexture:blocks sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(pw, ph, 1) toTexture:into destinationSlice:0 destinationLevel:level
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
            }, error);
            std::snprintf(what, sizeof(what), "dm171 %s mip %u (%ux%u texels, %ux%u blocks) copies: %s", f.name, level,
                          vw, vh, cols, rows, ok ? "ok" : error.c_str());
            require(ok, what);
            const auto* down = static_cast<const uint8_t*>(download.contents);
            std::snprintf(what, sizeof(what), "dm171 %s mip %u texture->buffer bytes", f.name, level);
            require(std::memcmp(down, data.data(), size) == 0, what);
            std::snprintf(what, sizeof(what), "dm171 %s mip %u wrote past its rows", f.name, level);
            require(down[size] == 0xee && down[size + 63] == 0xee, what);
            std::vector<uint8_t> back(size, 0);
            [blocks getBytes:back.data() bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, pw, ph) mipmapLevel:0];
            std::snprintf(what, sizeof(what), "dm171 %s mip %u texture->texture (block size) bytes", f.name, level);
            require(back == data, what);
            std::fill(back.begin(), back.end(), 0);
            [into getBytes:back.data() bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, vw, vh) mipmapLevel:level];
            std::snprintf(what, sizeof(what), "dm171 %s mip %u texture->mip (block size) bytes", f.name, level);
            require(back == data, what);
            copies += 4;
            if (vw > f.bw) {
                // An interior partial block stays refused, as on Metal: the command buffer fails, the process lives.
                const bool refused = !run(queue, ^(id<MTLBlitCommandEncoder> blit) {
                    [blit copyFromTexture:src sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(1, f.bh, 1) toBuffer:download destinationOffset:0
                   destinationBytesPerRow:f.bytes destinationBytesPerImage:f.bytes];
                }, error);
                std::snprintf(what, sizeof(what), "dm171 %s mip %u interior partial block accepted", f.name, level);
                require(refused, what);
            }
        }
    }
    // ASTC 4x4 at 3x5 texels: one partial column, two block rows ending at the texel edge.
    {
        const Format f{MTLPixelFormatASTC_4x4_LDR, "astc4x4", 4, 4, 16};
        auto odd = texture(device, f, 3, 5, false);
        std::vector<uint8_t> data(32);
        for (uint32_t i = 0; i < data.size(); ++i) data[i] = uint8_t(0x40 + i);
        [odd replaceRegion:MTLRegionMake2D(0, 0, 3, 5) mipmapLevel:0 withBytes:data.data() bytesPerRow:16];
        std::vector<uint8_t> back(32, 0);
        [odd getBytes:back.data() bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 8) mipmapLevel:0];
        require(back == data, "dm171 3x5 ASTC 4x4 replaceRegion / getBytes at the block edge");
        copies += 2;
    }
    printf("dm-171: blocked edge copies OK (%u copies, 7 formats, interior partial blocks refused)\n", copies);
}
