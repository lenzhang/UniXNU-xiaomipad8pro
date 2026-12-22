/* SPDX-License-Identifier: MIT */

// Job 12: the Core Animation plane import path and the buffer texture SPI.
// Every plane geometry comes from the explicit IOSurface plane facts; the
// ownership end stops at the plane extent, the nearest following plane and the
// allocation, so a GMEM edge store is staged into owned padding instead of
// claiming a neighbour. The host mock does not execute GPU stores, so the
// render-store scenario checks the CPU stage copy and the preserved sentinel
// rather than pixel values.

static void dm12(id<MTLDevice> device, char** argv)
{
    const auto planeInfo = [](unsigned w, unsigned h, unsigned bpr, unsigned bpe, unsigned offset, unsigned size) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w),
                 (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(bpr),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(bpe),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset),
                 (__bridge NSString*)kIOSurfacePlaneSize: @(size)};
    };
    const auto texture2D = [](MTLPixelFormat format, unsigned w, unsigned h, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        return desc;
    };
    constexpr auto readWrite = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;

    // (a) One 128x64 BGRA surface with a padded 576-byte pitch, cropped to 96x64
    // by two textures and one buffer SPI import. All three share one
    // deduplicated import; the original owner is released while the gated
    // command buffer is in flight and the use count is restored at retirement.
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @128,
                            (__bridge NSString*)kIOSurfaceHeight: @64,
                            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @40960,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(128, 64, 576, 4, 0, 576u * 64u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 1 &&
                IOSurfaceGetBytesPerRowOfPlane(surface, 0) == 576, "dm12(a) padded-pitch IOSurfaceCreate");
        const auto cache = [(id)device directIOSurfaceImportCacheCount];
        @autoreleasepool {
            id<MTLTexture> first = [device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 96, 64, readWrite)
                                                           iosurface:surface plane:0];
            id<MTLTexture> second = [device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 96, 64, readWrite)
                                                            iosurface:surface plane:0];
            // The buffer SPI is a Direct extension, not public Metal SDK. A cast
            // msgSend hides the "new" ownership convention from ARC, so the +1
            // result is balanced explicitly once the strong local holds a retain.
            __unsafe_unretained id<MTLBuffer> spiOwned = ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
                device, sel_registerName("newBufferWithIOSurface:"), surface);
            id<MTLBuffer> spiBuffer = spiOwned;
            if (spiOwned)
                CFRelease((CFTypeRef)spiOwned);
            require(first && second && spiBuffer, "dm12(a) cropped plane and buffer imports");
            require(first.width == 96 && first.height == 64 && first.bufferOffset == 0 &&
                    first.bufferBytesPerRow == 576, "dm12(a) the crop keeps the surface pitch");
            require(first.buffer.gpuAddress == second.buffer.gpuAddress &&
                    first.buffer.gpuAddress == spiBuffer.gpuAddress,
                    "dm12(a) the two crops and the buffer SPI share one import");
            require([(id)device directIOSurfaceImportCacheCount] == cache + 1,
                    "dm12(a) three imports of one surface made one cache entry");
            id<MTLCommandQueue> queue = [device newCommandQueue];
            id<MTLSharedEvent> gate = [device newSharedEvent];
            id<MTLBuffer> out = [device newBufferWithLength:96 * 64 * 4 options:shared];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            [commands encodeWaitForEvent:gate value:1];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromTexture:first sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(96, 64, 1) toBuffer:out destinationOffset:0
          destinationBytesPerRow:96 * 4 destinationBytesPerImage:96 * 64 * 4];
            [blit endEncoding];
            require(!IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0,
                    "dm12(a) encoding marked the shared surface in use before commit");
            [commands commit];
            require(IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 1,
                    "dm12(a) a committed buffer did not mark its shared surface in use exactly once");
            // The original owner is released before the work completes; the retained
            // import owner keeps the surface alive until the buffer retires.
            CFRelease(surface);
            require(IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 1,
                    "dm12(a) releasing the original owner dropped the in-flight use count");
            gate.signaledValue = 1;
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusCompleted, "dm12(a) gated command buffer failed");
            require(!IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0,
                    "dm12(a) retirement did not restore the shared surface use count");
        }
        // The original owner was released above; the import owner released its
        // retain when the pool drained, so the surface is gone and the cache is
        // back to baseline.
        const auto after = [(id)device directIOSurfaceImportCacheCount];
        require(after == cache, "dm12(a) the imports did not return the deduplication cache");
    }

    // (b) NV12 and P010 chroma planes carry 256-byte rows; a plane below the
    // 64-byte import alignment is refused; the ownership end stops at the
    // nearest following plane, so one byte past that end is refused.
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @128,
                            (__bridge NSString*)kIOSurfaceHeight: @64,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'NV12'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @65536,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(128, 64, 256, 1, 0, 256u * 64u),
                                  planeInfo(64, 32, 256, 2, 32768, 256u * 32u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(b) NV12 IOSurfaceCreate");
        auto chroma = [device newTextureWithDescriptor:texture2D(MTLPixelFormatRG8Unorm, 64, 32, MTLTextureUsageShaderRead)
                                             iosurface:surface plane:1];
        require(chroma && chroma.bufferOffset == 32768 && chroma.bufferBytesPerRow == 256 &&
                chroma.width == 64 && chroma.height == 32, "dm12(b) NV12 chroma plane geometry");
        require(![device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 64, 32, MTLTextureUsageShaderRead)
                                        iosurface:surface plane:1],
                "dm12(b) the NV12 chroma plane refused a format that is not its projection");
        CFRelease(surface);
    }
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @64,
                            (__bridge NSString*)kIOSurfaceHeight: @64,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'P010'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @32768,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(64, 64, 128, 2, 0, 128u * 64u),
                                  planeInfo(32, 32, 256, 2, 8192, 256u * 32u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(b) P010 IOSurfaceCreate");
        auto chroma = [device newTextureWithDescriptor:texture2D(MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageShaderRead)
                                             iosurface:surface plane:1];
        require(chroma && chroma.bufferOffset == 8192 && chroma.bufferBytesPerRow == 256,
                "dm12(b) P010 chroma plane geometry");
        CFRelease(surface);
    }
    {
        // A plane at a 16-modulo-64 offset cannot be expressed as a linear
        // import offset; the padding around it is never claimed.
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @32,
                            (__bridge NSString*)kIOSurfaceHeight: @16,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @12288,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(32, 16, 128, 1, 0, 128u * 16u),
                                  planeInfo(16, 8, 64, 2, 4112, 64u * 8u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(b) misaligned-plane IOSurfaceCreate");
        require(![device newTextureWithDescriptor:texture2D(MTLPixelFormatR8Unorm, 16, 8, MTLTextureUsageShaderRead)
                                        iosurface:surface plane:1],
                "dm12(b) a plane below the import alignment is refused");
        CFRelease(surface);
    }
    {
        // The ownership end of plane 0 stops at the nearest following plane
        // (offset 192), not at its own 256 pitched rows. A descriptor whose
        // last logical byte lands on that end is accepted; one byte past is not.
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @64,
                            (__bridge NSString*)kIOSurfaceHeight: @2,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @4096,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(64, 2, 128, 1, 0, 192), planeInfo(32, 1, 64, 2, 192, 64)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(b) padded-pitch IOSurfaceCreate");
        auto exact = [device newTextureWithDescriptor:texture2D(MTLPixelFormatR8Unorm, 64, 2, MTLTextureUsageShaderRead)
                                            iosurface:surface plane:0];
        require(exact && exact.buffer.length == 192, "dm12(b) plane ownership ends at the neighbour");
        require(![device newTextureWithDescriptor:texture2D(MTLPixelFormatR8Unorm, 65, 2, MTLTextureUsageShaderRead)
                                        iosurface:surface plane:0],
                "dm12(b) one byte past the ownership end is refused");
        CFRelease(surface);
    }

    // (c) The existing drawable and heap suites still run over the refactored
    // shared import path.
    drawableCase(device);
    heapCase(device, library(device, argv[4]));

    // (d) A 17x1 BGRA row of 68 bytes at a 128-byte pitch fits an exact
    // 68-byte buffer through the bounded view; one byte short is refused.
    {
        auto desc = texture2D(MTLPixelFormatBGRA8Unorm, 17, 1, readWrite);
        auto exact = [device newBufferWithLength:68 options:shared];
        auto target = [exact newTextureWithDescriptor:desc offset:0 bytesPerRow:128];
        require(target && target.bufferOffset == 0 && target.bufferBytesPerRow == 128 &&
                target.width == 17 && target.height == 1, "dm12(d) exact 68-byte bounded row");
        auto shortBuffer = [device newBufferWithLength:67 options:shared];
        require(shortBuffer && ![shortBuffer newTextureWithDescriptor:desc offset:0 bytesPerRow:128],
                "dm12(d) a 67-byte buffer cannot hold the 68-byte final row");
    }

    // (e) A 16x5 BGRA plane of 64-byte rows ends at byte 320, where the next
    // plane starts. A clearing render pass stages its 16x4 GMEM edge store into
    // owned padding, so the 0x6d sentinel behind the plane survives the store
    // and the staged rows are copied back at execution.
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @16,
                            (__bridge NSString*)kIOSurfaceHeight: @5,
                            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @4096,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(16, 5, 64, 4, 0, 320), planeInfo(16, 1, 64, 4, 320, 64)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(e) two-plane IOSurfaceCreate");
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
        require(base, "dm12(e) mapped IOSurface");
        std::fill(base, base + 4096, 0x6d);
        auto target = [device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 16, 5, readWrite)
                                             iosurface:surface plane:0];
        require(target && target.bufferOffset == 0 && target.bufferBytesPerRow == 64 &&
                target.width == 16 && target.height == 5 && target.buffer.length == 320,
                "dm12(e) plane ownership ends before the neighbour");
        // Write a distinguishable pattern into the plane rows, then run a
        // clearing pass that stores. The engine copies the staged rows back at
        // execution, so the pattern is replaced and the sentinel is not.
        std::array<uint32_t, 16 * 5> pattern;
        pattern.fill(0xa5a5a5a5);
        [target replaceRegion:MTLRegionMake2D(0, 0, 16, 5) mipmapLevel:0 withBytes:pattern.data() bytesPerRow:64];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        auto commands = [[device newCommandQueue] commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm12(e) render encoder on the imported plane");
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                "dm12(e) the staged render pass did not complete");
        for (size_t i = 320; i < 576; ++i)
            require(base[i] == 0x6d, "dm12(e) the render store claimed the neighbour plane's sentinel");
        bool replaced = false;
        for (size_t i = 0; i < 320; ++i)
            replaced |= base[i] != 0xa5;
        require(replaced, "dm12(e) the staged store never copied rows back");
        CFRelease(surface);
    }

    // (f) The no-copy SPI samples a padded 64-byte offset whose backing ends
    // exactly at the last logical row: the caller owns no row padding beyond
    // the final texel, and the exact last row still aliases caller storage.
    {
        constexpr unsigned width = 16, height = 4, pitch = 256, offset = 64;
        constexpr size_t rowBytes = width * 4;
        constexpr size_t length = offset + (height - 1) * pitch + rowBytes;
        alignas(64) std::array<std::byte, 1024> storage{};
        storage[length] = std::byte{0x73};
        auto backing = [device newBufferWithBytesNoCopy:storage.data() length:length options:shared deallocator:nil];
        auto desc = texture2D(MTLPixelFormatRGBA8Unorm, width, height, MTLTextureUsageShaderRead);
        auto texture = [backing newTextureWithDescriptor:desc offset:offset bytesPerRow:pitch];
        require(texture && texture.buffer == backing && texture.bufferOffset == offset &&
                texture.bufferBytesPerRow == pitch && texture.width == width && texture.height == height,
                "dm12(f) no-copy sampled texture at a padded offset");
        uint32_t pixel = 0x77331122;
        [texture replaceRegion:MTLRegionMake2D(width - 1, height - 1, 1, 1) mipmapLevel:0
                     withBytes:&pixel bytesPerRow:rowBytes];
        auto* last = storage.data() + offset + (height - 1) * pitch + rowBytes - sizeof(pixel);
        require(!std::memcmp(last, &pixel, sizeof(pixel)) && storage[length] == std::byte{0x73},
                "dm12(f) the exact last row aliases caller storage without crossing into padding");
    }

    // (g) A plane takes staged row writes through one view; a second view of
    // the same plane sees the written logical bytes, and a host edit landing
    // between the dirty rows survives the writes.
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @32,
                            (__bridge NSString*)kIOSurfaceHeight: @8,
                            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @4096,
                            (__bridge NSString*)kIOSurfacePlaneInfo: @[planeInfo(32, 8, 128, 4, 0, 128u * 8u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 1, "dm12(g) IOSurfaceCreate");
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
        require(base, "dm12(g) mapped IOSurface");
        auto desc = texture2D(MTLPixelFormatBGRA8Unorm, 32, 8, MTLTextureUsageShaderRead);
        auto first = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        require(first, "dm12(g) plane import");
        // A host edit lands in row 2, between the rows the writes will dirty.
        const uint32_t hostEdit = 0x55667788;
        std::memcpy(base + 2 * 128, &hostEdit, sizeof(hostEdit));
        const uint32_t dirty = 0x11223344;
        std::array<uint32_t, 32> dirtyRow;
        dirtyRow.fill(dirty);
        [first replaceRegion:MTLRegionMake2D(0, 1, 32, 1) mipmapLevel:0 withBytes:dirtyRow.data() bytesPerRow:128];
        [first replaceRegion:MTLRegionMake2D(0, 3, 32, 1) mipmapLevel:0 withBytes:dirtyRow.data() bytesPerRow:128];
        auto second = [first newTextureViewWithPixelFormat:desc.pixelFormat];
        require(second, "dm12(g) second view of the imported plane");
        uint32_t row[4]{};
        [second getBytes:row bytesPerRow:128 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 1, 1, 1)
                                 mipmapLevel:0 slice:0];
        require(row[0] == dirty, "dm12(g) the staged write is not visible to the second view");
        [second getBytes:row bytesPerRow:128 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 2, 1, 1)
                                 mipmapLevel:0 slice:0];
        require(row[0] == hostEdit, "dm12(g) the host edit between the dirty rows did not survive");
        [second getBytes:row bytesPerRow:128 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 3, 1, 1)
                                 mipmapLevel:0 slice:0];
        require(row[0] == dirty, "dm12(g) the second dirty row is not visible");
        CFRelease(surface);
    }

    // (h) A non-planar surface carries its geometry in the base getters; a
    // plane beyond the driver's plane count keeps its explicit geometry instead
    // of a guessed projection; adjacent chroma planes share the one mapping.
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @64,
                            (__bridge NSString*)kIOSurfaceHeight: @64,
                            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA')};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 0, "dm12(h) non-planar IOSurfaceCreate");
        auto texture = [device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 64, 64, MTLTextureUsageShaderRead)
                                             iosurface:surface plane:0];
        require(texture && texture.width == 64 && texture.height == 64 && texture.bufferOffset == 0 &&
                texture.bufferBytesPerRow == IOSurfaceGetBytesPerRow(surface),
                "dm12(h) plane zero uses the base geometry");
        require(![device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 64, 64, MTLTextureUsageShaderRead)
                                       iosurface:surface plane:1],
                "dm12(h) a non-planar surface has no plane one");
        CFRelease(surface);
    }
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @32,
                            (__bridge NSString*)kIOSurfaceHeight: @16,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @12288,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(32, 16, 128, 1, 0, 128u * 16u),
                                  planeInfo(16, 8, 64, 2, 4096, 64u * 8u),
                                  planeInfo(16, 8, 64, 1, 8192, 64u * 8u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 3, "dm12(h) three-plane IOSurfaceCreate");
        auto separate = [device newTextureWithDescriptor:texture2D(MTLPixelFormatR8Unorm, 16, 8, MTLTextureUsageShaderRead)
                                              iosurface:surface plane:2];
        require(separate && separate.bufferOffset == 8192 && separate.bufferBytesPerRow == 64 &&
                separate.width == 16 && separate.height == 8,
                "dm12(h) the separate plane keeps its explicit geometry");
        require(![device newTextureWithDescriptor:texture2D(MTLPixelFormatBGRA8Unorm, 16, 8, MTLTextureUsageShaderRead)
                                       iosurface:surface plane:1],
                "dm12(h) the chroma plane refused a format that is not its projection");
        CFRelease(surface);
    }
    {
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @128,
                            (__bridge NSString*)kIOSurfaceHeight: @64,
                            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'NV12'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @65536,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[planeInfo(128, 64, 256, 1, 0, 256u * 64u),
                                  planeInfo(64, 32, 256, 2, 32768, 256u * 32u)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "dm12(h) NV12 IOSurfaceCreate");
        auto luma = [device newTextureWithDescriptor:texture2D(MTLPixelFormatR8Unorm, 128, 64, MTLTextureUsageShaderRead)
                                          iosurface:surface plane:0];
        auto chroma = [device newTextureWithDescriptor:texture2D(MTLPixelFormatRG8Unorm, 64, 32, MTLTextureUsageShaderRead)
                                             iosurface:surface plane:1];
        require(luma && chroma && luma.buffer.gpuAddress == chroma.buffer.gpuAddress,
                "dm12(h) adjacent planes share one mapping");
        require(luma.bufferOffset == 0 && chroma.bufferOffset == 32768,
                "dm12(h) adjacent plane offsets in one allocation");
        CFRelease(surface);
    }

    puts("dm-12-surface-import: shared plane imports, ownership ends, staged stores and the buffer SPI passed");
}
