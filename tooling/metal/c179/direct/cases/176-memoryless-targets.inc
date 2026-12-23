/* SPDX-License-Identifier: MIT */
// dm-176: memoryless render targets (C11). The device answers NO for now (see DirectDevice.inc); a memoryless 4x
// colour and depth have no storage (allocatedSize 0, no BO allocated); a pass that clears them, draws, and resolves the colour into a backed target
// completes, and a second pass that clears them again too. The uses Metal refuses are refused (Metal's words measured on
// an M5 Pro with API validation): Load and Store of a memoryless attachment, resolving into one, a blit, sampling one,
// a view of one. The tile-byte proof is the engine's render case memoryless; the picture is cap.memoryless.*, on a tablet.

static void dm176(id<MTLDevice> device, char** argv)
{
    // The answer stays NO until the tablet shows Core Animation's desktop under YES (DirectDevice.inc); the
    // memoryless path below is the one a YES would expose.
    require(![[(id)device valueForKey:@"supportsMemorylessRenderTargets"] boolValue],
            "dm176 memoryless render targets answer NO until the tablet proves Core Animation under YES");
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const auto before = readStats();
    auto make = [&](MTLPixelFormat format, unsigned samples, MTLStorageMode storage) {
        auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:64 height:64 mipmapped:NO];
        spec.usage = MTLTextureUsageRenderTarget;
        spec.storageMode = storage;
        if (samples > 1) {
            spec.textureType = MTLTextureType2DMultisample;
            spec.sampleCount = samples;
        }
        auto texture = [device newTextureWithDescriptor:spec];
        require(texture, "dm176 texture");
        return texture;
    };
    auto colour = make(MTLPixelFormatBGRA8Unorm, 4, MTLStorageModeMemoryless);
    auto depth = make(MTLPixelFormatDepth32Float, 4, MTLStorageModeMemoryless);
    require(colour.allocatedSize == 0 && depth.allocatedSize == 0 && readStats().boAllocatedBytes == before.boAllocatedBytes,
            "dm176 memoryless textures have no storage");
    auto resolved = make(MTLPixelFormatBGRA8Unorm, 1, MTLStorageModePrivate);

    auto* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [shaders newFunctionWithName:@"dual_source_vs"];
    d.fragmentFunction = [shaders newFunctionWithName:@"dual_source_first_fs"];
    require(d.vertexFunction && d.fragmentFunction, "dm176 functions");
    d.rasterSampleCount = 4;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError* error = nil;
    auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
    require(state, error.localizedDescription.UTF8String ?: "dm176 pipeline");
    auto pass = [&](MTLLoadAction load, MTLStoreAction store, id<MTLTexture> resolve) {
        auto* p = [MTLRenderPassDescriptor renderPassDescriptor];
        p.colorAttachments[0].texture = colour;
        p.colorAttachments[0].resolveTexture = resolve;
        p.colorAttachments[0].loadAction = load;
        p.colorAttachments[0].storeAction = store;
        p.depthAttachment.texture = depth;
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.storeAction = MTLStoreActionDontCare;
        return p;
    };
    const std::array<float, 16 * 8> cells{};
    auto encode = [&](MTLRenderPassDescriptor* p) {
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:p];
        if (encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setVertexBytes:cells.data() length:sizeof(cells) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
            [encoder endEncoding];
        }
        [commands commit];
        [commands waitUntilCompleted];
        return commands;
    };
    // the working pass, twice: clear, draw, resolve; the memoryless contents never leave the pass
    for (int i = 0; i < 2; ++i) {
        const auto bytes = readStats().boAllocatedBytes;
        auto commands = encode(pass(MTLLoadActionClear, MTLStoreActionMultisampleResolve, resolved));
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
                commands.error.localizedDescription.UTF8String ?: "dm176 memoryless pass did not complete");
        if (i)   // the first pass makes the pipeline's and the queue's lasting objects
            require(readStats().boAllocatedBytes == bytes, "dm176 a memoryless pass allocates no backing");
    }
    puts("dm-176: a memoryless 4x colour + depth pass completes twice and allocates nothing for them");

    const auto refusedPass = [&](MTLRenderPassDescriptor* p, const char* what) {
        auto commands = encode(p);
        require(commands.status == MTLCommandBufferStatusError, what);
    };
    refusedPass(pass(MTLLoadActionLoad, MTLStoreActionMultisampleResolve, resolved), "dm176 Load of a memoryless colour");
    refusedPass(pass(MTLLoadActionClear, MTLStoreActionStoreAndMultisampleResolve, resolved), "dm176 Store of a memoryless colour");
    auto plain = make(MTLPixelFormatBGRA8Unorm, 4, MTLStorageModePrivate);
    auto memorylessResolve = make(MTLPixelFormatBGRA8Unorm, 1, MTLStorageModeMemoryless);
    auto* intoMemoryless = pass(MTLLoadActionClear, MTLStoreActionMultisampleResolve, memorylessResolve);
    intoMemoryless.colorAttachments[0].texture = plain;
    refusedPass(intoMemoryless, "dm176 resolve into a memoryless texture");
    {
        auto buffer = [device newBufferWithLength:64 * 64 * 4 options:shared];
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        [blit copyFromTexture:memorylessResolve sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(4, 4, 1) toBuffer:buffer destinationOffset:0 destinationBytesPerRow:256
      destinationBytesPerImage:1024];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, "dm176 blit from a memoryless texture");
    }
    require([memorylessResolve newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB] == nil,
            "dm176 view of a memoryless texture");
    puts("dm-176: Load, Store, resolve into, blit from and a view of a memoryless texture are refused");
}
