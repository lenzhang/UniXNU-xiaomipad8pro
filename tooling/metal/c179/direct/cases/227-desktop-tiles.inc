/* SPDX-License-Identifier: GPL-2.0-or-later */
// dm-227: WindowServer's desktop is a '&BGA' surface at the panel's size, and the DPU scans the storage the GPU drew. Every pass
// writes UBWC into the surface itself: the flags at its start and the tiles behind them, at the offsets SurfacePixels.h gives the
// display. No other surface, no copy and no conversion stands between the draw and the panel. In the +real mode the kernel's device
// information does not say tiles (native-gop-display-flip-compressed=0): the same surface gets rows.
// DM_DEFAULT_MODES: +real

namespace dm227Fixture {

constexpr unsigned width = 3200, height = 2136, pitch = width * 4, flags = 139264;
constexpr size_t allocation = 27983872; // The desktop's own on the tablet.

IOSurfaceRef desktop()
{
    auto* plane = @{(__bridge NSString*)kIOSurfacePlaneWidth: @(width), (__bridge NSString*)kIOSurfacePlaneHeight: @(height),
        (__bridge NSString*)kIOSurfacePlaneOffset: @0, (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(pitch),
        (__bridge NSString*)kIOSurfacePlaneSize: @(pitch * height), (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @4};
    auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString*)kIOSurfaceWidth: @(width), (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'&BGA'), (__bridge NSString*)kIOSurfaceAllocSize: @(allocation),
        (__bridge NSString*)kIOSurfacePlaneInfo: @[plane]});
    require(surface && IOSurfaceGetAllocSize(surface) == allocation, "dm227 desktop surface");
    return surface;
}

// The colour targets the command stream names: the image and, for UBWC, its flags.
struct Target { uint64_t image = 0, flag = 0; };
std::vector<Target> targets()
{
    std::vector<Target> found;
    for (const auto& record : dm05Fixture::readTrace()) {
        if (record.meta.kind != uint32_t(DMTraceKind::ib) || record.data.size() % 4)
            continue;
        std::vector<uint32_t> words(record.data.size() / 4);
        std::memcpy(words.data(), record.data.data(), record.data.size());
        Target target;
        for (size_t i = 0; i < words.size();) {
            const auto header = words[i++];
            const bool reg = pkt_is_type4(header);
            require(reg || pkt_is_type7(header), "invalid packet header in render IB");
            const auto count = reg ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - i, "truncated packet in render IB");
            for (uint32_t j = 0; reg && j + 1 < count; ++j) {
                const auto at = type4_pkt_offset(header) + j;
                const auto value = words[i + j] | uint64_t(words[i + j + 1]) << 32;
                if (at == REG_A6XX_RB_MRT_PITCH(0) + 2)
                    target.image = value;
                else if (at == REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0))
                    target.flag = value;
            }
            i += count;
        }
        if (target.image)
            found.push_back(target);
    }
    return found;
}

} // namespace dm227Fixture

static void dm227(id<MTLDevice> device, char** argv)
{
    using namespace dm227Fixture;
    auto pipeline = renderPipeline(device, library(device, argv[2]), MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    require(pipeline && vertex && queue, "dm227 render objects");
    IOSurfaceRef surfaces[]{desktop(), desktop()};
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    const auto before = readStats();
    for (unsigned frame = 0; frame < 4; ++frame) @autoreleasepool {
        auto image = [device newTextureWithDescriptor:desc iosurface:surfaces[frame % 2] plane:0];
        require(image && image.iosurface == surfaces[frame % 2], "dm227 the desktop is a render target");
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
    }
    const auto after = readStats();
    require(after.surfacesCreated == before.surfacesCreated, "dm227 a frame made another IOSurface");
    const auto drawn = targets();
    require(!drawn.empty(), "dm227 the trace has no colour target");
    if (std::getenv("PIANO_PHASE3_HOST_DESKTOP_ROWS")) {
        for (const auto& target : drawn)
            require(!target.flag, "dm227 the pass writes tiles the display reads as rows");
        for (auto surface : surfaces)
            CFRelease(surface);
        printf("dm227: %zu passes into the rows of 2 desktop surfaces\n", drawn.size());
        return;
    }
    require(after.blits == before.blits && after.linearCopies == before.linearCopies && after.dispatches == before.dispatches,
            "dm227 a frame was copied or converted");
    require(after.importedWrites >= before.importedWrites + 4, "dm227 the draws did not write the surface itself");
    for (const auto& target : drawn)
        require(target.flag && target.image == target.flag + flags, "dm227 the pass does not write the panel's tiles");
    for (auto surface : surfaces)
        CFRelease(surface);
    printf("dm227: 4 frames on 2 desktop surfaces, %zu passes into their UBWC tiles, no surface, copy or conversion made\n", drawn.size());
}
