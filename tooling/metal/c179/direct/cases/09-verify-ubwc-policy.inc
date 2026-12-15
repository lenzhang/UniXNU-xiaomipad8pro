/* SPDX-License-Identifier: MIT */
// dm-09: owner verification of the Direct UBWC policy from the fx-direct-ubwc
// spec. Eligible private/Shared color textures are created UBWC (tile mode 3
// with a flag plane); every ineligible class stays tiled or linear; CPU
// getBytes/replaceRegion round-trips a UBWC texture byte-exactly through the
// GPU staging copy; a format-reinterpreting view keeps the flag plane valid
// or the parent was not made UBWC.

// DirectBundleHost includes the numbered cases inside its anonymous namespace.
} // namespace
#include "a6xx_enums.xml.h"
#include "a8xx_descriptors.xml.h"
#include "tex/DirectTextureDescriptors.hpp"
namespace {

namespace dm09Fixture {

const tex::TextureLayout* layoutOf(id<MTLTexture> texture)
{
    auto* ivar = class_getInstanceVariable(object_getClass(texture), "layout");
    require(ivar != nullptr, "find the Direct texture layout ivar");
    auto* object = (__bridge void*)texture;
    const auto* slot = reinterpret_cast<const std::optional<tex::TextureLayout>*>(
        static_cast<char*>(object) + ivar_getOffset(ivar));
    require(slot->has_value(), "Direct texture carries a layout");
    return &slot->value();
}

bool isUbwc(id<MTLTexture> texture)
{
    const auto& mip = layoutOf(texture)->mips().front();
    return mip.mode == tex::LayoutMode::ubwc && mip.flag_slice_bytes && mip.flag_pitch;
}

bool hasFlags(id<MTLTexture> texture)
{
    return layoutOf(texture)->mips().front().flag_slice_bytes != 0;
}

id<MTLTexture> makeRgba8(id<MTLDevice> device, NSUInteger width, NSUInteger height, NSUInteger samples,
                         NSUInteger mips, MTLTextureUsage usage, MTLStorageMode storage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                    width:width height:height mipmapped:mips > 1];
    desc.mipmapLevelCount = mips;
    desc.sampleCount = samples;
    desc.usage = usage;
    desc.storageMode = storage;
    auto* texture = [device newTextureWithDescriptor:desc];
    require(texture != nil, "allocate Direct RGBA8 texture");
    return texture;
}

} // namespace dm09Fixture

static void dm09(id<MTLDevice> device, char** argv)
{
    using namespace dm09Fixture;
    const auto shaders = library(device, argv[2]);
    constexpr auto storage = MTLStorageModeShared;
    constexpr uint64_t fakeIova = UINT64_C(0x170000000);

    // 1. A private RGBA8 2D render/sampled texture is UBWC: tile mode 3 plus
    // a flag plane that sits before the color plane.
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                    width:128 height:128 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    auto privateTexture = [device newTextureWithDescriptor:desc];
    require(privateTexture != nil, "allocate private render texture");
    require(isUbwc(privateTexture), "private RGBA8 2D texture is created UBWC");
    const auto& image = *layoutOf(privateTexture);
    const auto& mip = image.mips().front();
    const auto sub = image.subresource(0, 0);
    require(sub.flag_bytes == mip.flag_slice_bytes && sub.flag_offset + sub.flag_bytes <= mip.offset,
            "UBWC flag plane precedes the color plane");
    const auto packed = tex::pack_texture(image, {}, {fakeIova, image.size_bytes()});
    require((packed.sampled[4] & A8XX_TEX_MEMOBJ_4_TILE_MODE__MASK) == TILE6_3, "UBWC texture packs tile mode 3");
    require(packed.sampled[4] & A8XX_TEX_MEMOBJ_4_FLAG, "UBWC texture descriptor sets the flag bit");
    const auto flagAddress = uint64_t(packed.sampled[4] & A8XX_TEX_MEMOBJ_4_FLAG_LO__MASK) |
        (uint64_t(packed.sampled[5] & A8XX_TEX_MEMOBJ_5_FLAG_HI__MASK) << 32);
    require(flagAddress == fakeIova + sub.flag_offset, "flag buffer address names the flag plane");
    require((packed.sampled[5] & A8XX_TEX_MEMOBJ_5_FLAG_BUFFER_PITCH__MASK) >>
                A8XX_TEX_MEMOBJ_5_FLAG_BUFFER_PITCH__SHIFT == mip.flag_pitch / 64,
            "flag buffer pitch matches the layout");

    // 2. Shared (GB default) storage is UBWC too and CPU transfers go through
    // the GPU staging copy: upload and download are byte-exact in the mock,
    // including a compressed mip level.
    auto sharedTexture = makeRgba8(device, 128, 128, 1, 4,
                                   MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, storage);
    require(isUbwc(sharedTexture), "Shared RGBA8 texture is UBWC");
    std::vector<uint8_t> level0(128 * 128 * 4);
    for (size_t i = 0; i < level0.size(); ++i)
        level0[i] = uint8_t(i * 7 + 3);
    [sharedTexture replaceRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0
                       withBytes:level0.data() bytesPerRow:128 * 4];
    std::vector<uint8_t> readback(level0.size(), 0);
    [sharedTexture getBytes:readback.data() bytesPerRow:128 * 4
                  fromRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0];
    require(readback == level0, "UBWC getBytes/replaceRegion round trip is byte-exact through staging");
    std::vector<uint8_t> level2(32 * 32 * 4);
    for (size_t i = 0; i < level2.size(); ++i)
        level2[i] = uint8_t(i * 31 + 11);
    [sharedTexture replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:2
                       withBytes:level2.data() bytesPerRow:32 * 4];
    std::vector<uint8_t> level2Back(level2.size(), 0);
    [sharedTexture getBytes:level2Back.data() bytesPerRow:32 * 4
                  fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:2];
    require(level2Back == level2, "UBWC mip-level staging round trip is byte-exact");

    // Draw onto the UBWC render target (flag-region tracking on store), then
    // sample a UBWC texture, plus a 4x resolve onto a UBWC single-sample
    // target (resolve flag base and pitch), all through the mock.
    const auto before = readStats();
    auto queue = [device newCommandQueue];
    auto drawCommands = [queue commandBuffer];
    encodeRender(device, drawCommands, shaders, privateTexture, false, false, false);
    finish(drawCommands);
    require(drawCommands.status == MTLCommandBufferStatusCompleted, "draw onto a UBWC render target completes");

    auto resolveTarget = [device newTextureWithDescriptor:^{
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                     width:64 height:64 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        return d;
    }()];
    require(isUbwc(resolveTarget), "resolve target is UBWC");
    auto resolveCommands = [queue commandBuffer];
    encodeRender(device, resolveCommands, shaders, resolveTarget, false, true, false);
    finish(resolveCommands);
    require(resolveCommands.status == MTLCommandBufferStatusCompleted, "MSAA resolve onto a UBWC target completes");
    require(readStats().resolves > before.resolves, "UBWC resolve emitted a hardware resolve through the mock");

    // Sample the UBWC resolve target through a textured pass.
    auto sampleCommands = [queue commandBuffer];
    encodeRender(device, sampleCommands, shaders, resolveTarget, false, false, true, resolveTarget);
    finish(sampleCommands);
    require(sampleCommands.status == MTLCommandBufferStatusCompleted, "sampling a UBWC texture completes");
    require(readStats().draws > before.draws && readStats().renders > before.renders,
            "UBWC draw and sample submissions retired through the mock");

    // Blit the UBWC texture into a buffer: the staging copy decompresses it.
    auto stagingBuffer = [device newBufferWithLength:128 * 128 * 4 options:shared];
    auto blitCommand = [queue commandBuffer];
    auto blit = [blitCommand blitCommandEncoder];
    [blit copyFromTexture:sharedTexture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(128, 128, 1) toBuffer:stagingBuffer destinationOffset:0
         destinationBytesPerRow:128 * 4 destinationBytesPerImage:0];
    [blit endEncoding];
    finish(blitCommand);
    const auto* blitted = static_cast<const uint8_t*>(stagingBuffer.contents);
    require(std::equal(level0.begin(), level0.end(), blitted),
            "UBWC texture-to-buffer blit decompresses to the staged pixels");

    // 3. Ineligible classes stay non-UBWC.
    require(!isUbwc(makeRgba8(device, 128, 128, 4, 1,
                              MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, storage)) &&
            !hasFlags(makeRgba8(device, 128, 128, 4, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, storage)),
            "multisample color stays non-UBWC");
    auto* dsDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                      width:128 height:128 mipmapped:NO];
    dsDesc.usage = MTLTextureUsageRenderTarget;
    auto depthStencil = [device newTextureWithDescriptor:dsDesc];
    require(depthStencil != nil && !hasFlags(depthStencil), "depth/stencil stays uncompressed");
    for (MTLPixelFormat pf : {MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA16Float, MTLPixelFormatRGB9E5Float}) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:128 height:128 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        auto texture = [device newTextureWithDescriptor:d];
        require(texture != nil && !hasFlags(texture), "float and packed-float formats stay linear");
    }
    auto tiny = makeRgba8(device, 8, 8, 1, 1, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, storage);
    require(!isUbwc(tiny) && !hasFlags(tiny), "sub-threshold width silently downgrades to linear");

    // Heap-placed and buffer-backed textures stay non-UBWC.
    auto* placedDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                          width:128 height:128 mipmapped:NO];
    placedDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    placedDesc.storageMode = storage;
    const auto placement = [device heapTextureSizeAndAlignWithDescriptor:placedDesc];
    auto* heapDesc = [MTLHeapDescriptor new];
    heapDesc.storageMode = storage;
    heapDesc.type = MTLHeapTypePlacement;
    heapDesc.size = placement.size + placement.align;
    auto heap = [device newHeapWithDescriptor:heapDesc];
    auto placed = [heap newTextureWithDescriptor:placedDesc offset:placement.align];
    require(placed != nil && !isUbwc(placed) && !hasFlags(placed), "heap-placed texture is not UBWC");
    auto backing = [device newBufferWithLength:128 * 128 * 4 options:shared];
    auto bufferTexture = [backing newTextureWithDescriptor:placedDesc offset:0 bytesPerRow:128 * 4];
    require(bufferTexture != nil && !hasFlags(bufferTexture), "buffer-backed texture is not UBWC");

    // IOSurface imports stay linear (WindowServer/CA read them directly).
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @128, (id)kIOSurfaceHeight: @128, (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((OSType)'BGRA')});
    require(surface != nullptr, "create host IOSurface");
    auto* ioDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:128 height:128 mipmapped:NO];
    ioDesc.usage = MTLTextureUsageShaderRead;
    auto imported = [device newTextureWithDescriptor:ioDesc iosurface:surface plane:0];
    require(imported != nil && !hasFlags(imported), "IOSurface import stays uncompressed");
    CFRelease(surface);

    // 4. Views: a parent that may be reinterpreted is not made UBWC; a UBWC
    // parent keeps a valid flag plane for a same-hardware-format view and
    // refuses a view whose hardware format differs even when byte sizes match.
    auto* viewParentDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                             width:128 height:128 mipmapped:NO];
    viewParentDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    auto viewParent = [device newTextureWithDescriptor:viewParentDesc];
    require(viewParent != nil && !isUbwc(viewParent), "PixelFormatView parent is not made UBWC");
    auto bgraView = [viewParent newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    auto uintView = [viewParent newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
    require(bgraView != nil && uintView != nil, "linear parent serves same-byte view classes");

    auto ubwcParent = makeRgba8(device, 128, 128, 1, 1, MTLTextureUsageShaderRead,
                                MTLStorageModePrivate);
    require(isUbwc(ubwcParent), "sampled-only parent is UBWC");
    auto sameClassView = [ubwcParent newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    require(sameClassView != nil && isUbwc(sameClassView) &&
            layoutOf(sameClassView)->subresource(0, 0).flag_bytes != 0,
            "a same-class view of a UBWC texture keeps the flag plane valid");
    auto foreignView = [ubwcParent newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
    require(foreignView == nil, "a different hardware format is refused on UBWC memory");

    printf("dm-09: UBWC policy verified for private/Shared color textures and every ineligible class.\n");
}
