/* SPDX-License-Identifier: MIT */
// dm-121: render pass merging. VectorKit (Maps) encodes a frame as four render encoders on one
// 4x MSAA target: clear->store, two load->store passes and a drawless load->resolve pass. With
// nothing recorded between them they reach the GPU as one render pass. A blit, an event, a fence,
// a later clear or a replayed read of the attachment keeps the boundary, and an index buffer the
// client rewrites after encoding and before commit still draws what it holds at commit. A resource
// reached through an argument buffer (useResource / useHeap) that shares storage with the attachment
// keeps the boundary too, by IOSurface, by host pages or by heap, and so does a bound buffer on the
// attachment's host pages: a repacked copy must be made after the earlier pass, and the merged pass
// would read the storage before its tiles are stored.

static void dm121(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto msaa = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, true, true, false);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(msaa && textured && queue, "dm121 pipelines and queue");
    const auto texture = [&](MTLPixelFormat format, NSUInteger samples, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:256 height:192
                                                                    mipmapped:NO];
        desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        desc.sampleCount = samples;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm121 texture");
        return result;
    };
    auto color = texture(MTLPixelFormatBGRA8Unorm, 4, MTLTextureUsageRenderTarget);
    auto depth = texture(MTLPixelFormatDepth32Float, 4, MTLTextureUsageRenderTarget);
    auto resolved = texture(MTLPixelFormatBGRA8Unorm, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const std::array<uint16_t, 3> invalid{9999, 9999, 9999};
    auto index = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
    auto scratch = [device newBufferWithLength:64 options:shared];
    auto event = [device newSharedEvent];
    auto fence = [device newFence];
    require(vertex && index && scratch && event && fence, "dm121 resources");

    struct Frame {
        unsigned clearAt = 0;      // the pass that clears (0: only the first)
        bool indexed = false;      // indexed draws from `index`
        void (^between)(id<MTLCommandBuffer>, unsigned) = nil;
        void (^inside)(id<MTLRenderCommandEncoder>, unsigned) = nil;
        void (^beforeCommit)(void) = nil;
    };
    unsigned tilePackets = 0;
    const auto run = [&](const Frame& f) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        const unsigned draws[] = {3, 2, 1, 0};
        for (unsigned i = 0; i < 4; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            const auto load = i == 0 || i == f.clearAt ? MTLLoadActionClear : MTLLoadActionLoad;
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = load;
            pass.colorAttachments[0].storeAction = i == 3 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
            if (i == 3)
                pass.colorAttachments[0].resolveTexture = resolved;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = load;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm121 render encoder");
            [enc setRenderPipelineState:msaa];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            if (f.inside)
                f.inside(enc, i);
            for (unsigned d = 0; d < draws[i]; ++d) {
                if (f.indexed)
                    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                                   indexBuffer:index indexBufferOffset:0];
                else
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            if (f.between && i < 3)
                f.between(cb, i);
        }
        if (f.beforeCommit)
            f.beforeCommit();
        finish(cb);
        const auto after = readStats();
        // The mock counts a draw packet per GMEM tile it replays; the target and the six draws
        // are the same in every frame, so merged or not the count is the same multiple of six.
        const unsigned packets = after.draws - before.draws;
        if (!tilePackets)
            tilePackets = packets;
        require(packets && packets % 6 == 0 && packets == tilePackets, "dm121 every draw reaches the GPU");
        return after.renders - before.renders;
    };

    require(run({}) == 1, "dm121 a Maps frame of four render encoders is one GPU pass");
    require(run({.clearAt = 2}) == 2, "dm121 a later clear starts a new GPU pass");
    require(run({.between = ^(id<MTLCommandBuffer> cb, unsigned i) {
                if (i != 1)
                    return;
                auto blit = [cb blitCommandEncoder];
                [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:1];
                [blit endEncoding];
            }}) == 2, "dm121 a blit between passes keeps the boundary");
    require(run({.between = ^(id<MTLCommandBuffer> cb, unsigned i) {
                if (i == 1)
                    [cb encodeSignalEvent:event value:1];
            }}) == 2, "dm121 an event between passes keeps the boundary");
    // The pass that updates the fence and the pass after it keep their own boundaries.
    require(run({.inside = ^(id<MTLRenderCommandEncoder> enc, unsigned i) {
                if (i == 1)
                    [enc updateFence:fence afterStages:MTLRenderStageFragment];
            }}) == 3, "dm121 a fence keeps the boundaries around its pass");
    // Rewritten after encoding, before commit: the draws read what the buffer holds at commit.
    std::memcpy(index.contents, invalid.data(), sizeof(invalid));
    require(run({.indexed = true, .beforeCommit = ^{
                std::memcpy(index.contents, indices.data(), sizeof(indices));
            }}) == 1, "dm121 indices rewritten before commit merge and draw");

    // A single-sample target sampled by the later pass: the replay reads attachment memory, so the
    // earlier pass ends first; without the read the two passes merge.
    auto single = texture(MTLPixelFormatBGRA8Unorm, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    const std::array<float, 4> offset{0, 0, 0, 0};
    const auto pair = [&](bool sample) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 2; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = single;
            pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:textured];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [enc setFragmentTexture:sample && i ? single : resolved atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        finish(cb);
        return readStats().renders - before.renders;
    };
    require(pair(false) == 1, "dm121 two single-sample passes merge");
    require(pair(true) == 2, "dm121 a pass that samples its attachment keeps the boundary");

    // Two single-sample passes on `target`; the second binds an argument buffer and declares `resource`
    // (a texture whose ID the argument buffer holds, or a heap), or binds `resource` (a buffer).
    auto plain = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto arguments = [device newBufferWithLength:64 options:shared];
    require(plain && arguments, "dm121 argument pipeline");
    const auto declared = [&](id<MTLTexture> target, id resource) {
        const bool heap = [resource conformsToProtocol:@protocol(MTLHeap)];
        const bool bound = [resource conformsToProtocol:@protocol(MTLBuffer)];
        if (!heap && !bound) {
            const MTLResourceID handle = ((id<MTLTexture>)resource).gpuResourceID;
            std::memcpy(arguments.contents, &handle, sizeof(handle));
        }
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 2; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm121 argument pass");
            [enc setRenderPipelineState:plain];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            if (i) {
                [enc setFragmentBuffer:arguments offset:0 atIndex:0];
                if (bound)
                    [enc setFragmentBuffer:resource offset:0 atIndex:1];
                else if (heap)
                    [enc useHeap:resource stages:MTLRenderStageFragment];
                else
                    [enc useResource:resource usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            }
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        finish(cb);
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm121 argument passes complete");
        return readStats().renders - before.renders;
    };

    // 64x32 'BGRA' rows of 320 bytes: a BGRA8 render target (64-byte rows) whose RGBA32Uint view
    // (256-byte rows) is sampled through a repacked copy, made when the later pass replays.
    const auto surface = [] {
        IOSurfaceRef result = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (__bridge NSString*)kIOSurfaceWidth: @64,
            (__bridge NSString*)kIOSurfaceHeight: @32,
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow: @320,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        });
        require(result != nullptr, "dm121 IOSurfaceCreate");
        return result;
    };
    const auto surfaceTexture = [&](IOSurfaceRef from, MTLPixelFormat format, NSUInteger width, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:32
                                                                    mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc iosurface:from plane:0];
        require(result != nil, "dm121 IOSurface texture");
        return result;
    };
    IOSurfaceRef drawn = surface(), elsewhere = surface();
    @autoreleasepool {
        auto surfaceTarget = surfaceTexture(drawn, MTLPixelFormatBGRA8Unorm, 64,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        require(declared(surfaceTarget, surfaceTexture(drawn, MTLPixelFormatRGBA32Uint, 16, MTLTextureUsageShaderRead)) == 2,
                "dm121 a repacked argument view of the attachment's IOSurface keeps the boundary");
        require(declared(surfaceTarget, surfaceTexture(elsewhere, MTLPixelFormatRGBA32Uint, 16, MTLTextureUsageShaderRead)) == 1,
                "dm121 a repacked argument texture of another IOSurface merges");
    }
    CFRelease(drawn);
    CFRelease(elsewhere);

    // Two no-copy imports of the same host pages at different GPU addresses (as dm-119 2B): the
    // attachment is a linear texture on one, the argument texture a linear texture on the other.
    const size_t page = vm_page_size;
    void* pages = mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "dm121 mmap");
    @autoreleasepool {
        auto whole = [device newBufferWithBytesNoCopy:pages length:2 * page options:shared deallocator:nil];
        auto first = [device newBufferWithBytesNoCopy:pages length:page options:shared deallocator:nil];
        require(whole && first && whole.gpuAddress != first.gpuAddress, "dm121 distinct imports of the same pages");
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                       height:32 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        auto hostTarget = [whole newTextureWithDescriptor:desc offset:0 bytesPerRow:256];
        desc.usage = MTLTextureUsageShaderRead;
        auto hostAlias = [first newTextureWithDescriptor:desc offset:0 bytesPerRow:256];
        require(hostTarget && hostAlias, "dm121 host page textures");
        require(declared(hostTarget, hostAlias) == 2,
                "dm121 an argument texture on the attachment's host pages keeps the boundary");
        require(declared(hostTarget, first) == 2, "dm121 a bound buffer on the attachment's host pages keeps the boundary");
    }
    munmap(pages, 2 * page);

    // A heap covers every texture placed in it: declaring the attachment's heap keeps the boundary,
    // another heap does not.
    auto* heapDesc = [MTLHeapDescriptor new];
    heapDesc.size = 1 << 20;
    heapDesc.storageMode = MTLStorageModePrivate;
    auto heap = [device newHeapWithDescriptor:heapDesc];
    auto otherHeap = [device newHeapWithDescriptor:heapDesc];
    auto* heapTexture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                          height:32 mipmapped:NO];
    heapTexture.storageMode = MTLStorageModePrivate;
    heapTexture.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto heapTarget = [heap newTextureWithDescriptor:heapTexture];
    require(heap && otherHeap && heapTarget, "dm121 heaps");
    require(declared(heapTarget, heap) == 2, "dm121 the heap holding the attachment keeps the boundary");
    require(declared(heapTarget, otherHeap) == 1, "dm121 another heap merges");
}
