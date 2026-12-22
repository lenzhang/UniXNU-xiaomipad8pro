/* SPDX-License-Identifier: MIT */
// dm-121: Photos died in the store copy of its drawable when its window was resized. CoreAnimation asks for real-time
// drawables, which are Device memory on the tablet, and there the unaligned accesses of memcpy fault. A cache-inhibited
// IOSurface is Device memory on the host as well. 2394 pixels make a row of 9576 bytes, 8 more than a multiple of 16.
// With the fence held (+hold) the app lets go of the surface while the copy is still to come, as a resize does.
// DM_DEFAULT_MODES: +hold

namespace dm121Fixture {

constexpr unsigned width = 2394, row = width * 4, pitch = 9600;

struct Surface {
    explicit Surface(unsigned h) : height(h)
    {
        ref = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString*)kIOSurfaceWidth: @(width), (__bridge NSString*)kIOSurfaceHeight: @(h),
            (__bridge NSString*)kIOSurfacePixelFormat: @(present::kFourccBgra8),
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4, (__bridge NSString*)kIOSurfaceBytesPerRow: @(pitch),
            (__bridge NSString*)kIOSurfaceCacheMode: @(kIOSurfaceMapInhibitCache),
        });
        require(ref && IOSurfaceGetBytesPerRow(ref) == pitch, "dm121 cache-inhibited IOSurface");
        bytes = static_cast<volatile uint8_t*>(IOSurfaceGetBaseAddress(ref));
    }
    ~Surface() { if (ref) CFRelease(ref); }
    Surface(const Surface&) = delete;
    // Single bytes are aligned everywhere, so the test itself is safe on this memory.
    void fill(uint8_t value) { for (size_t i = 0; i < size_t(pitch) * height; ++i) bytes[i] = value; }

    IOSurfaceRef ref = nullptr;
    unsigned height;
    volatile uint8_t* bytes = nullptr;
};

id<MTLTexture> texture(id<MTLDevice> device, const Surface& surface)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:surface.height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto result = [device newTextureWithDescriptor:desc iosurface:surface.ref plane:0];
    require(result != nil, "dm121 texture on the surface");
    return result;
}

void encode(id<MTLCommandBuffer> commands, id<MTLTexture> target, id<MTLRenderPipelineState> pipeline,
            id<MTLBuffer> vertex, id<MTLBuffer> indices = nil)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    if (indices) // An index view at 2 modulo 16.
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:33 indexType:MTLIndexTypeUInt16
                           indexBuffer:indices indexBufferOffset:4098];
    else
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

// The window's resize steps: every height modulo the tile engine's four rows.
void resize(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex)
{
    for (unsigned height = 41; height <= 44; ++height) @autoreleasepool {
        Surface surface(height);
        surface.fill(0xee);
        auto commands = [queue commandBuffer];
        encode(commands, texture(device, surface), pipeline, vertex);
        finish(commands);
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = row; x < pitch; ++x)
                require(surface.bytes[y * pitch + x] == 0xee, "dm121 the store copy stays in its rows");
    }
}

void cpuAccess(id<MTLDevice> device)
{
    Surface surface(43), client(43);
    auto image = texture(device, surface);
    std::vector<uint8_t> source(row * 43), result(row * 43);
    for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i * 131 + (i >> 8));
    const auto region = MTLRegionMake2D(0, 0, width, 43);
    surface.fill(0xee);
    [image replaceRegion:region mipmapLevel:0 withBytes:source.data() bytesPerRow:row];
    for (unsigned y = 0; y < 43; ++y)
        for (unsigned x = 0; x < pitch; ++x)
            require(surface.bytes[y * pitch + x] == (x < row ? source[y * row + x] : 0xee), "dm121 replaceRegion");
    [image getBytes:result.data() bytesPerRow:row fromRegion:region mipmapLevel:0];
    require(result == source, "dm121 getBytes");

    // The app's own pointer can be such a mapping as well, here with a tiled texture on the other side.
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:43 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    auto tiled = [device newTextureWithDescriptor:desc];
    client.fill(0xee);
    [tiled replaceRegion:region mipmapLevel:0 withBytes:const_cast<uint8_t*>(surface.bytes) bytesPerRow:pitch];
    [tiled getBytes:const_cast<uint8_t*>(client.bytes) + 4 bytesPerRow:pitch - 4 fromRegion:region mipmapLevel:0];
    for (unsigned y = 0; y < 43; ++y)
        for (unsigned x = 0; x < row; ++x)
            require(client.bytes[4 + y * (pitch - 4) + x] == source[y * row + x], "dm121 app pointers");
}

void buffers(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex)
{
    Surface surface(43), target(44);
    surface.fill(0xee);
    const auto length = IOSurfaceGetAllocSize(surface.ref) & ~size_t(getpagesize() - 1);
    @autoreleasepool {
        auto buffer = [device newBufferWithBytesNoCopy:const_cast<uint8_t*>(surface.bytes) length:length
                                               options:shared deallocator:nil];
        require(buffer != nil, "dm121 no-copy buffer on the surface");
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        ((void (*)(id, SEL, id, NSRange, uint32_t))objc_msgSend)(blit, sel_registerName("fillBuffer:range:pattern4:"),
                                                                 buffer, NSMakeRange(4, 1000), 0x44332211);
        [blit endEncoding];
        finish(commands);
        for (unsigned i = 0; i < 1008; ++i)
            require(surface.bytes[i] == (i >= 4 && i < 1004 ? 0x11 * (i % 4 + 1) : 0xee), "dm121 fillBuffer pattern4");

        std::array<uint16_t, 33> triangles{};
        for (size_t i = 0; i < triangles.size(); ++i) triangles[i] = uint16_t(i % 3);
        const MTLIndirectCommandBufferExecutionRange none{0, 0};
        for (size_t i = 0; i < sizeof(triangles); ++i) surface.bytes[4098 + i] = reinterpret_cast<const uint8_t*>(&triangles)[i];
        for (size_t i = 0; i < sizeof(none); ++i) surface.bytes[8196 + i] = reinterpret_cast<const uint8_t*>(&none)[i];
        const auto before = readStats();
        commands = [queue commandBuffer];
        encode(commands, texture(device, target), pipeline, vertex, buffer);
        auto compute = [commands computeCommandEncoder];
        [compute executeCommandsInBuffer:computeICB(device, 1) indirectBuffer:buffer indirectBufferOffset:8196];
        [compute endEncoding];
        finish(commands);
        require(readStats().draws == before.draws + 1, "dm121 draw with its indices on the surface");

        auto copy = [device newBufferWithBytes:const_cast<uint8_t*>(surface.bytes) + 4 length:9576 options:shared];
        for (unsigned i = 0; i < 9576; ++i)
            require(static_cast<const uint8_t*>(copy.contents)[i] == surface.bytes[4 + i], "dm121 newBufferWithBytes");
    }
}

// The surface's last user reference goes while its pass is pending. The copy that follows needs the mapping.
void released(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex)
{
    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { release(); });
    IOSurfaceID surfaceID = 0;
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        @autoreleasepool {
            Surface surface(43);
            surfaceID = IOSurfaceGetID(surface.ref);
            encode(commands, texture(device, surface), pipeline, vertex);
            [commands commit];
        }
        if (held()) {
            auto alive = IOSurfaceLookup(surfaceID);
            require(alive && commands.status < MTLCommandBufferStatusCompleted, "dm121 the pending pass holds its surface");
            CFRelease(alive);
        }
        release();
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, "dm121 pass whose surface was released");
    }
    auto left = IOSurfaceLookup(surfaceID);
    for (unsigned i = 0; left && i < 200; ++i) {
        CFRelease(left);
        usleep(10000);
        left = IOSurfaceLookup(surfaceID);
    }
    require(!left, "dm121 the surface goes after its last pass");
}

} // namespace dm121Fixture

static void dm121(id<MTLDevice> device, char** argv)
{
    auto pipeline = renderPipeline(device, library(device, argv[2]), MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    // Only the first fence is held, so this comes first.
    dm121Fixture::released(device, queue, pipeline, vertex);
    dm121Fixture::resize(device, queue, pipeline, vertex);
    dm121Fixture::cpuAccess(device);
    dm121Fixture::buffers(device, queue, pipeline, vertex);
    puts("dm121: 2394-pixel surfaces in Device memory: render, CPU access, buffers and release while pending");
}
