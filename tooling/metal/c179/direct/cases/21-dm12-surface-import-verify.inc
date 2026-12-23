/* SPDX-License-Identifier: MIT */
// Independent VERIFY fixture for dm-12-surface-import, written from brief 12 and DESIGN section 12
// before reading the implementation case. It covers the whole-allocation deduplicated import, the
// commit-to-retire use count, plane ownership bounded by the plane extent, the nearest following
// plane and the allocation, the CX2 projection format check, buffer tail controls and the no-copy
// staging contract on a padded offset with neighbour bytes left alone.

namespace dm21Fixture {

// The backing Metal buffer behind a Direct texture, and the bytes it owns.
uint64_t backingLength(id<MTLTexture> texture)
{
    id backing = ((id (*)(id, SEL))objc_msgSend)((id)texture, @selector(buffer));
    require(backing != nil, "Direct texture lost its backing buffer");
    return ((size_t (*)(id, SEL))objc_msgSend)(backing, @selector(length));
}

IOSurfaceRef backingIOSurface(id<MTLBuffer> buffer)
{
    return ((IOSurfaceRef (*)(id, SEL))objc_msgSend)((id)buffer, @selector(iosurface));
}

auto settled = [](IOSurfaceRef s) {
    for (int i = 0; i < 200 && CFGetRetainCount(s) != 1; ++i)
        usleep(5000);
    return CFGetRetainCount(s) == 1 && IOSurfaceGetUseCount(s) == 0 && !IOSurfaceIsInUse(s);
};

// BGRA 128x64 pitch 576 imported as 96x64: two textures and one buffer share
// one BoImport, the import alone never marks the surface and a committed
// command buffer marks it until retirement. The original reference is dropped
// while the command buffer is still in flight; the import must keep it alive.
void sharedImport(id<MTLDevice> device)
{
    auto props = @{(__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
                   (__bridge NSString*)kIOSurfaceBytesPerElement: @4, (__bridge NSString*)kIOSurfaceBytesPerRow: @576,
                   (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'), (__bridge NSString*)kIOSurfaceAllocSize: @36864};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(surface, "verify shared import IOSurfaceCreate");
    const auto before = readStats();
    @autoreleasepool {
        auto desc = [](NSUInteger w, NSUInteger h) {
            auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:w height:h mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            d.storageMode = MTLStorageModeShared;
            return d;
        };
        auto textureA = [device newTextureWithDescriptor:desc(96, 64) iosurface:surface plane:0];
        auto textureB = [device newTextureWithDescriptor:desc(96, 64) iosurface:surface plane:0];
        // The extension factory follows the "new" convention and returns +1;
        // objc_msgSend hides that from ARC, so balance it explicitly.
        __unsafe_unretained id<MTLBuffer> spiOwned = ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
            device, @selector(newBufferWithIOSurface:), surface);
        id<MTLBuffer> buffer = spiOwned;
        if (spiOwned)
            CFRelease((CFTypeRef)spiOwned);
        require(textureA && textureB && buffer, "verify shared import must accept the padded crop");
        const auto live = readStats();
        require(live.boImports == before.boImports + 1 && live.liveImports == before.liveImports + 1 &&
                live.liveImportBytes == before.liveImportBytes + 36864,
                "three imports of one allocation must issue exactly one BoImport");
        require(textureA.bufferOffset == 0 && textureA.bufferBytesPerRow == 576 &&
                textureA.width == 96 && textureA.height == 64, "padded crop keeps the surface pitch");
        auto attachment = [(id)textureA renderSurface:0 slice:0];
        // The crop keeps the surface's own pitch, so no stride is invented: the
        // attachment may grant the whole plane the import owns.
        require(attachment.memory.offset == 0 && attachment.memory.length == 36864 &&
                attachment.layer_bytes == 36864 && attachment.row_pitch == 576 &&
                !attachment.tiled && !attachment.flags.buffer,
                "the padded crop bounds the attachment at its plane");
        require(backingLength(textureA) == 36864 && buffer.length == 36864,
                "the shared import owns the whole allocation");
        require(textureA.iosurface == surface && textureB.iosurface == surface &&
                backingIOSurface(buffer) == surface, "imported owners lost the retained surface");
        require(!IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0,
                "the import alone marked the surface in use");

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> out = [device newBufferWithLength:96 * 64 * 4 options:shared];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:textureA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(96, 64, 1) toBuffer:out destinationOffset:0
          destinationBytesPerRow:96 * 4 destinationBytesPerImage:96 * 64 * 4];
        [blit endEncoding];
        require(!IOSurfaceIsInUse(surface), "encoding marked the IOSurface before commit");
        [commands commit];
        require(IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 1,
                "a committed command buffer did not mark its IOSurface in use");
        CFRetain(surface); // a watch reference keeps the probe safe past the release below
        CFRelease(surface); // drop the original reference while the command buffer is in flight
        require(IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 1,
                "the import released the surface while its command buffer was in flight");
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, "verify shared import command buffer failed");
        require(!IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0,
                "a retired command buffer did not restore the IOSurface use count");
    }
    require(settled(surface), "the shared import leaked a retain or a use count");
    CFRelease(surface);
    puts("Padded crop, one BoImport for three imports and the use-count balance passed");
}

// CX2 plane projections: '420v' luma and chroma, 'P010' rows of 256 bytes and the
// sRGB rejection on a 'BGRA' plane that the baseline accepted.
void projections(id<MTLDevice> device)
{
    const auto plane = [](unsigned w, unsigned h, unsigned elem, unsigned pitch, unsigned offset, unsigned size) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w), (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(elem), (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(pitch),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset), (__bridge NSString*)kIOSurfacePlaneSize: @(size)};
    };
    auto desc = [](MTLPixelFormat format, NSUInteger w, NSUInteger h) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        return d;
    };
    auto nv12 = @{(__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
                  (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'), (__bridge NSString*)kIOSurfaceAllocSize: @12288,
                  (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(128, 64, 1, 128, 0, 8192), plane(64, 32, 2, 128, 8192, 4096)]};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)nv12);
    require(surface, "verify NV12 IOSurfaceCreate");
    @autoreleasepool {
        auto luma = [device newTextureWithDescriptor:desc(MTLPixelFormatR8Unorm, 128, 64) iosurface:surface plane:0];
        auto chroma = [device newTextureWithDescriptor:desc(MTLPixelFormatRG8Unorm, 64, 32) iosurface:surface plane:1];
        require(luma && chroma, "NV12 luma and chroma imports");
        require(luma.bufferOffset == 0 && luma.bufferBytesPerRow == 128 &&
                chroma.bufferOffset == 8192 && chroma.bufferBytesPerRow == 128, "plane origins and row pitches");
        auto y = [(id)luma renderSurface:0 slice:0];
        auto uv = [(id)chroma renderSurface:0 slice:0];
        require(y.memory.buffer == uv.memory.buffer && y.memory.offset == 0 && y.memory.length == 8192 &&
                uv.memory.offset == 8192 && uv.memory.length == 4096 && !uv.flags.buffer,
                "the NV12 pair shares the allocation and keeps its own bounds");
        require(backingLength(luma) == 8192, "luma ownership stops at its own extent");
        require(backingLength(chroma) == 12288, "chroma ownership is bounded by its extent and the allocation");
        require([device newTextureWithDescriptor:desc(MTLPixelFormatR8Unorm, 64, 32) iosurface:surface plane:1] == nil,
                "a single-channel view of a two-channel chroma plane must not pass the projection");
        require([device newTextureWithDescriptor:desc(MTLPixelFormatRG8Unorm, 64, 32) iosurface:surface plane:2] == nil,
                "a plane the surface does not carry is refused");
        CFRelease(surface);
    }

    // RG16 chroma texels are 16-bit Cb/Cr pairs, four bytes each; the plane
    // must carry pitch 256 for a 64-texel row.
    auto p010 = @{(__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
                  (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'P010'), (__bridge NSString*)kIOSurfaceAllocSize: @24576,
                  (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(128, 64, 2, 256, 0, 16384), plane(64, 32, 4, 256, 16384, 8192)]};
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)p010);
    require(surface, "verify P010 IOSurfaceCreate");
    @autoreleasepool {
        auto wide = [device newTextureWithDescriptor:desc(MTLPixelFormatR16Unorm, 128, 64) iosurface:surface plane:0];
        auto chroma = [device newTextureWithDescriptor:desc(MTLPixelFormatRG16Unorm, 64, 32) iosurface:surface plane:1];
        require(wide && chroma, "P010 plane imports");
        require(wide.bufferBytesPerRow == 256, "the P010 plane row is 256 bytes");
        auto y = [(id)wide renderSurface:0 slice:0];
        require(y.memory.offset == 0 && y.memory.length == 16384 && backingLength(wide) == 16384,
                "P010 luma owns pitch 256 rows to its exact last row");
        require(chroma.bufferOffset == 16384 && chroma.bufferBytesPerRow == 256 && backingLength(chroma) == 24576,
                "P010 chroma ownership reaches the allocation end");
        auto scaled = [device newTextureWithDescriptor:desc(MTLPixelFormatRG16Unorm, 64, 32) iosurface:surface plane:0];
        require(scaled != nil && scaled.bufferOffset == 0 && scaled.bufferBytesPerRow == 256 &&
                    backingLength(scaled) == 16384,
                "two P010 luma elements form one bounded RG16 element on the same 256-byte rows");
        require([device newTextureWithDescriptor:desc(MTLPixelFormatRG16Unorm, 65, 32) iosurface:surface plane:0] == nil,
                "one RG16 element past the scaled P010 luma width is refused");
        CFRelease(surface);
    }

    // A 16x5 pitch-64 BGRA surface with a second plane; sRGB shares the 4-BPE
    // physical layout of 'BGRA' and is accepted (matching Apple MTLIOAccelTexture
    // and CAMetalLayer/VectorKit), whereas an 8-BPE format or wider extent is refused.
    auto bgra = @{(__bridge NSString*)kIOSurfaceWidth: @16, (__bridge NSString*)kIOSurfaceHeight: @5,
                  (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'), (__bridge NSString*)kIOSurfaceAllocSize: @640,
                  (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(16, 5, 4, 64, 0, 320), plane(16, 5, 4, 64, 320, 320)]};
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)bgra);
    require(surface, "verify BGRA two-plane IOSurfaceCreate");
    @autoreleasepool {
        auto srgb = [device newTextureWithDescriptor:desc(MTLPixelFormatBGRA8Unorm_sRGB, 16, 5) iosurface:surface plane:0];
        require(srgb != nil && srgb.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB &&
                srgb.bufferBytesPerRow == 64 && backingLength(srgb) == 320,
                "an sRGB view on a 4-BPE BGRA plane must succeed within the plane bounds");
        require([device newTextureWithDescriptor:desc(MTLPixelFormatRGBA16Float, 16, 5) iosurface:surface plane:0] == nil,
                "an 8-BPE format on a 4-BPE BGRA plane must fail the copy-class check");
        require([device newTextureWithDescriptor:desc(MTLPixelFormatBGRA8Unorm, 17, 5) iosurface:surface plane:0] == nil,
                "a descriptor wider than the plane is refused");
        CFRelease(surface);
    }
    puts("CX2 plane projections, P010 row bytes, BGRA sRGB view and copy-class rejection passed");
}

// A 16x5 pitch-64 plane owns exactly 320 bytes; a 0x6d sentinel at 320 belongs
// to the following plane and the render store must leave it alone.
void planeSentinel(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    const auto plane = [](unsigned w, unsigned h, unsigned elem, unsigned pitch, unsigned offset, unsigned size) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w), (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(elem), (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(pitch),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset), (__bridge NSString*)kIOSurfacePlaneSize: @(size)};
    };
    auto props = @{(__bridge NSString*)kIOSurfaceWidth: @16, (__bridge NSString*)kIOSurfaceHeight: @5,
                   (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'), (__bridge NSString*)kIOSurfaceAllocSize: @640,
                   (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(16, 5, 4, 64, 0, 320), plane(16, 5, 4, 64, 320, 320)]};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(surface, "verify sentinel IOSurfaceCreate");
    auto* base = (uint8_t*)IOSurfaceGetBaseAddress(surface);
    std::memset(base, 0x6d, 640);
    @autoreleasepool {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:16 height:5 mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModeShared;
        auto texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        require(texture, "verify sentinel plane import");
        auto attachment = [(id)texture renderSurface:0 slice:0];
        require(attachment.memory.offset == 0 && attachment.memory.length == 320 &&
                attachment.layer_bytes == 320 && attachment.row_pitch == 64 && !attachment.flags.buffer,
                "the plane attachment owns exactly pitch 64 for 5 rows");
        require(backingLength(texture) == 320, "plane ownership ends at its own extent, not the neighbour");
        auto follower = [device newTextureWithDescriptor:desc iosurface:surface plane:1];
        require(follower && follower.bufferOffset == 320 && backingLength(follower) == 640,
                "the following plane keeps its own origin and ownership");

        auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto queue = [device newCommandQueue];
        const auto before = readStats();
        auto commands = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder, "render the sentinel plane");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                          offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
        const auto after = readStats();
        // Five rows: the 16x4 store window would reach the following plane, so the pass renders into
        // staging and a GPU copy job stores its 320 bytes back (dm-129).
        require(after.renders == before.renders + 1 && after.draws == before.draws + 1 &&
                after.retired == before.retired + 2 && after.linearCopies > before.linearCopies,
                "the sentinel render and its store copy reached the engine and retired");
        require(base[320] == 0x6d, "the render store claimed the following plane's sentinel byte");
        require(IOSurfaceGetUseCount(surface) == 0 && !IOSurfaceIsInUse(surface),
                "the render pass left its IOSurface use count behind");
        CFRelease(surface);
    }
    puts("Plane ownership at 320 and the 0x6d sentinel survived the render store");
}

// 17x1 BGRA at pitch 128 on buffer tails of 68 and 67: 68 succeeds with the
// exact last row, 67 fails because the touched row overruns the buffer by one.
void bufferTails(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:17 height:1 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    auto tight = [device newBufferWithLength:68 options:shared];
    auto short_ = [device newBufferWithLength:67 options:shared];
    require(tight && short_, "allocate the buffer tail fixtures");
    auto texture = [tight newTextureWithDescriptor:desc offset:0 bytesPerRow:128];
    require(texture && texture.bufferOffset == 0 && texture.bufferBytesPerRow == 128,
            "68 must succeed on a pitch-128 row of 17 pixels");
    auto attachment = [(id)texture renderSurface:0 slice:0];
    require(attachment.memory.offset == 0 && attachment.memory.length == 68 &&
            attachment.layer_bytes == 68 && attachment.row_pitch == 128,
            "GPU padding does not extend the owned buffer row");
    require(backingLength(texture) == 68, "the tight view keeps the caller's buffer length");
    require([short_ newTextureWithDescriptor:desc offset:0 bytesPerRow:128] == nil,
            "a 67-byte tail is overrun by one and must be refused");
    auto* wide = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                     width:18 height:1 mipmapped:NO];
    wide.storageMode = MTLStorageModeShared;
    require([tight newTextureWithDescriptor:wide offset:0 bytesPerRow:128] == nil,
            "an 18-pixel row overruns the 68-byte buffer");
    puts("17x1 pitch 128 succeeded at length 68 and failed at length 67");
}

// plane-count zero uses the base geometry; a separate flag plane bounds the
// chroma ownership; both planes share one allocation.
void planeShapes(id<MTLDevice> device)
{
    const auto plane = [](unsigned w, unsigned h, unsigned elem, unsigned pitch, unsigned offset, unsigned size) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w), (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(elem), (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(pitch),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset), (__bridge NSString*)kIOSurfacePlaneSize: @(size)};
    };
    // 1) plane count zero: geometry comes from the base getters and plane 1 does not exist.
    auto plain = @{(__bridge NSString*)kIOSurfaceWidth: @16, (__bridge NSString*)kIOSurfaceHeight: @5,
                   (__bridge NSString*)kIOSurfaceBytesPerElement: @4, (__bridge NSString*)kIOSurfaceBytesPerRow: @64,
                   (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'), (__bridge NSString*)kIOSurfaceAllocSize: @640};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)plain);
    require(surface && IOSurfaceGetPlaneCount(surface) == 0, "verify zero-plane IOSurfaceCreate");
    const auto before = readStats();
    @autoreleasepool {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:16 height:5 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        auto texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        require(texture && texture.bufferOffset == 0 && texture.bufferBytesPerRow == 64, "plane-count zero import");
        require(readStats().boImports == before.boImports + 1, "zero-plane import issued one BoImport");
        auto attachment = [(id)texture renderSurface:0 slice:0];
        require(attachment.memory.length == 320 && backingLength(texture) == 640,
                "a non-planar surface is bounded by the allocation when no plane follows");
        require([device newTextureWithDescriptor:desc iosurface:surface plane:1] == nil,
                "a zero-plane surface cannot name plane 1");
        CFRelease(surface);
    }

    // 2) separate flag plane: chroma owns exactly up to the flag plane's offset.
    auto nv12 = @{(__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
                  (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'), (__bridge NSString*)kIOSurfaceAllocSize: @13312,
                  (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(128, 64, 1, 128, 0, 8192),
                                                             plane(64, 32, 2, 128, 8192, 4096),
                                                             plane(8, 128, 1, 8, 12288, 1024)]};
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)nv12);
    require(surface && IOSurfaceGetPlaneCount(surface) == 3, "verify flag-plane IOSurfaceCreate");
    @autoreleasepool {
        auto luma = [device newTextureWithDescriptor:
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:128 height:64 mipmapped:NO]
            iosurface:surface plane:0];
        auto chroma = [device newTextureWithDescriptor:
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:64 height:32 mipmapped:NO]
            iosurface:surface plane:1];
        auto flag = [device newTextureWithDescriptor:
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:8 height:128 mipmapped:NO]
            iosurface:surface plane:2];
        require(luma && chroma && flag, "the three-plane import");
        require(backingLength(luma) == 8192 && backingLength(chroma) == 12288 && backingLength(flag) == 13312,
                "ownership ends at each plane extent and the separate flag plane");
        require(flag.bufferOffset == 12288 && flag.bufferBytesPerRow == 8, "the flag plane keeps its own geometry");
        auto uv = [(id)chroma renderSurface:0 slice:0];
        auto fl = [(id)flag renderSurface:0 slice:0];
        require(uv.memory.buffer == fl.memory.buffer && uv.memory.length == 4096 &&
                fl.memory.offset == 12288 && fl.memory.length == 1024,
                "chroma and the flag plane share one allocation with independent bounds");
        CFRelease(surface);
    }
    puts("Plane-count zero geometry, the separate flag plane and the shared allocation passed");
}

// No-copy texture and buffer SPI on a padded (64-byte misaligned) offset: the
// exact last row is owned, a one-byte overrun is refused, a staged write is
// visible through a second view and a host edit between dirty rows survives
// the submission copy-back.
void noCopy(id<MTLDevice> device)
{
    auto* region = (uint8_t*)std::malloc(4096);
    require(region, "allocate the no-copy fixture region");
    std::memset(region, 0xa5, 4096);
    auto* pointer = region + 130; // a caller page offset the linear image cannot encode
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                     width:16 height:4 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    const auto before = readStats();
    auto noCopy = (id (*)(id, SEL, void*, size_t, id, id))objc_msgSend;
    // BGRA rows take Direct's native pitch: the hardware aligns them to 64
    // texels, so a 16-texel row is 256 bytes and the exact last row is 3*256+64.
    constexpr size_t nativeLength = 3 * 256 + 64;
    __unsafe_unretained id<MTLTexture> texOwned = noCopy(device,
        @selector(newTextureWithBytesNoCopy:length:descriptor:deallocator:), pointer, nativeLength, desc, nil);
    id<MTLTexture> texture = texOwned;
    if (texOwned)
        CFRelease((CFTypeRef)texOwned);
    require(texture != nil, "no-copy import of a padded offset");
    const auto live = readStats();
    require(live.boImports == before.boImports + 1 && live.liveImports == before.liveImports + 1,
            "the no-copy texture issued exactly one BoImport");
    require(texture.bufferOffset == 0 && texture.bufferBytesPerRow == 256, "the no-copy texture uses the native pitch");
    auto attachment = [(id)texture renderSurface:0 slice:0];
    require(attachment.memory.length == nativeLength && attachment.layer_bytes == nativeLength &&
            backingLength(texture) == nativeLength,
            "the no-copy texture owns through its exact last row");

    // getBytes moves one texel row per destination row; the pitch gap in the
    // destination is the caller's, so only the four 64-byte rows must be clean.
    uint8_t sample[1024]{};
    [texture getBytes:sample bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 16, 4) mipmapLevel:0];
    require(std::all_of(sample, sample + 64, [](uint8_t b) { return b == 0xa5; }) &&
            std::all_of(sample + 256, sample + 320, [](uint8_t b) { return b == 0xa5; }) &&
            std::all_of(sample + 512, sample + 576, [](uint8_t b) { return b == 0xa5; }) &&
            std::all_of(sample + 768, sample + nativeLength, [](uint8_t b) { return b == 0xa5; }),
            "sampling the padded offset lost the caller bytes");

    uint8_t row[64];
    std::memset(row, 0x77, sizeof(row));
    [texture replaceRegion:MTLRegionMake2D(0, 2, 16, 1) mipmapLevel:0 withBytes:row bytesPerRow:256];
    auto view = [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    require(view, "bind a second view after the staged write");
    uint8_t visible[1024]{};
    [view getBytes:visible bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 16, 4) mipmapLevel:0];
    require(std::all_of(visible, visible + 64, [](uint8_t b) { return b == 0xa5; }) &&
            std::all_of(visible + 256, visible + 320, [](uint8_t b) { return b == 0xa5; }) &&
            std::all_of(visible + 512, visible + 576, [](uint8_t b) { return b == 0x77; }) &&
            std::all_of(visible + 768, visible + nativeLength, [](uint8_t b) { return b == 0xa5; }),
            "the second view does not show the staged write");

    std::memset(row, 0x33, sizeof(row));
    [texture replaceRegion:MTLRegionMake2D(0, 1, 16, 1) mipmapLevel:0 withBytes:row bytesPerRow:256];
    pointer[60] = 0x5a; // a host edit between the dirty rows, before the submission
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> out = [device newBufferWithLength:nativeLength options:shared];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(16, 4, 1) toBuffer:out destinationOffset:0
      destinationBytesPerRow:256 destinationBytesPerImage:nativeLength];
    [blit endEncoding];
    finish(commands);
    require(pointer[60] == 0x5a, "the submission copy-back clobbered the host edit between dirty rows");
    require(std::all_of(pointer, pointer + 60, [](uint8_t b) { return b == 0xa5; }) &&
            pointer[61] == 0xa5 &&
            std::all_of(pointer + 256, pointer + 320, [](uint8_t b) { return b == 0x33; }) &&
            std::all_of(pointer + 512, pointer + 576, [](uint8_t b) { return b == 0x77; }),
            "the logical bytes lost the staged rows");

    require(noCopy(device, @selector(newTextureWithBytesNoCopy:length:descriptor:deallocator:),
        pointer, nativeLength - 1, desc, nil) == nil,
        "the exact last row overrun by one must be refused");

    // A line-misaligned, word-aligned no-copy buffer subrange: the fill
    // address must stay 4-byte aligned for PM4 while staging isolates the
    // cache-line neighborhood, and the byte just past the logical end belongs
    // to the caller's padding and the copy-back must leave it alone.
    auto* tail = region + 132; // 4 mod 64, so staging isolates the import
    auto buffer = [device newBufferWithBytesNoCopy:tail length:130 options:shared deallocator:nil];
    require(buffer && buffer.length == 130, "no-copy buffer subrange");
    tail[130] = 0x6d; // sentinel padding immediately after the logical range
    std::memset(tail, 0x2f, 130);
    commands = [queue commandBuffer];
    blit = [commands blitCommandEncoder];
    // Metal fills only 4-byte aligned ranges; the two trailing logical bytes
    // are outside the fill and must return from the staging round trip intact.
    [blit fillBuffer:buffer range:NSMakeRange(0, 128) value:0x11];
    [blit endEncoding];
    finish(commands);
    require(tail[130] == 0x6d, "the staging copy-back claimed the byte past the subrange");
    require(std::all_of(tail, tail + 128, [](uint8_t b) { return b == 0x11; }) &&
            std::all_of(tail + 128, tail + 130, [](uint8_t b) { return b == 0x2f; }),
            "the staged fill did not come back inside its range and the untouched tail");
    std::free(region);
    puts("No-copy padded offset, exact last row, staged write and the sentinel survived");
}

} // namespace dm21Fixture

static void dm21(id<MTLDevice> device, char** argv)
{
    auto graphics = library(device, argv[2]);
    require([library(device, argv[3]) newFunctionWithName:@"gb_fluid"] &&
            [library(device, argv[4]) newFunctionWithName:@"generic_private"], "load the pinned compute fixtures");
    dm21Fixture::sharedImport(device);
    dm21Fixture::projections(device);
    dm21Fixture::planeSentinel(device, graphics);
    dm21Fixture::bufferTails(device);
    dm21Fixture::planeShapes(device);
    dm21Fixture::noCopy(device);
}
