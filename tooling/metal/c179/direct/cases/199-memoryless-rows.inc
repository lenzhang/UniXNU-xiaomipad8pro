/* SPDX-License-Identifier: MIT */
// dm-199: the forms of a memoryless render target that dm-179 does not reach. Apple's answers are measured on this
// Mac's GPU (macOS 27, 12-25): each texture below is made with allocatedSize 0, on an automatic Private or Shared heap too
// (usedSize stays 0); a pass that writes one and fetches it back completes, layered or not; sampling one, writing one
// from a shader and a blit into one make the command buffer fail with "Invalid Resource"; getBytes returns.
// The pixels are the rows of tooling/conformance/metalmatrix/mlcases.m, on a tablet.

static void dm199(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    constexpr NSUInteger side = 64;
    constexpr auto target = MTLTextureUsageRenderTarget, read = MTLTextureUsageShaderRead, write = MTLTextureUsageShaderWrite;
    const auto describe = [&](MTLPixelFormat format, NSUInteger samples, NSUInteger layers, MTLStorageMode storage,
                              MTLTextureUsage usage) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:side height:side mipmapped:NO];
        d.textureType = samples > 1 ? layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample :
            layers > 1 ? MTLTextureType2DArray : MTLTextureType2D;
        d.sampleCount = samples;
        d.arrayLength = layers;
        d.storageMode = storage;
        d.usage = usage;
        return d;
    };
    const auto memoryless = [&](MTLPixelFormat format, NSUInteger samples = 1, NSUInteger layers = 1,
                                MTLTextureUsage usage = MTLTextureUsageRenderTarget) {
        const auto before = readStats().boAllocatedBytes;
        auto texture = [device newTextureWithDescriptor:describe(format, samples, layers, MTLStorageModeMemoryless, usage)];
        require(texture && texture.storageMode == MTLStorageModeMemoryless && texture.allocatedSize == 0 &&
                texture.sampleCount == samples && texture.arrayLength == layers && readStats().boAllocatedBytes == before,
                "dm199 a memoryless texture has no storage");
        return texture;
    };
    const auto backed = [&](MTLPixelFormat format, NSUInteger samples = 1, NSUInteger layers = 1) {
        auto texture = [device newTextureWithDescriptor:describe(format, samples, layers, MTLStorageModePrivate, target | read)];
        require(texture, "dm199 backed texture");
        return texture;
    };
    const auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const auto pipeline = [&](NSString* vs, NSString* fs, MTLRenderPassDescriptor* pass) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:vs];
        d.fragmentFunction = [shaders newFunctionWithName:fs];
        require(d.vertexFunction && d.fragmentFunction, "dm199 functions");
        for (NSUInteger i = 0; i < 8; ++i)
            if (auto texture = pass.colorAttachments[i].texture) {
                d.colorAttachments[i].pixelFormat = texture.pixelFormat;
                d.rasterSampleCount = texture.sampleCount;
            }
        if (auto texture = pass.depthAttachment.texture)
            d.depthAttachmentPixelFormat = texture.pixelFormat, d.rasterSampleCount = texture.sampleCount;
        if (auto texture = pass.stencilAttachment.texture)
            d.stencilAttachmentPixelFormat = texture.pixelFormat;
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        auto* v = [MTLVertexDescriptor new];
        v.attributes[0].format = MTLVertexFormatFloat4;
        v.attributes[3].format = MTLVertexFormatFloat2;
        v.attributes[3].offset = 16;
        v.layouts[0].stride = sizeof(Vertex);
        d.vertexDescriptor = v;
        NSError* error = nil;
        auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm199 pipeline");
        return state;
    };
    const auto attach = [](MTLRenderPassAttachmentDescriptor* at, id<MTLTexture> texture, MTLStoreAction store) {
        at.texture = texture;
        at.loadAction = MTLLoadActionClear;
        at.storeAction = store;
    };
    auto* depthStencil = [MTLDepthStencilDescriptor new];
    depthStencil.depthCompareFunction = MTLCompareFunctionLessEqual;
    depthStencil.depthWriteEnabled = YES;
    auto* stencil = [MTLStencilDescriptor new];
    stencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
    depthStencil.frontFaceStencil = depthStencil.backFaceStencil = stencil;
    const auto state = [device newDepthStencilStateWithDescriptor:depthStencil];
    const std::array<float, 4> zero{};
    const auto run = [&](MTLRenderPassDescriptor* pass, NSArray<NSString*>* fragments, NSString* vs, id<MTLTexture> bound,
                         void (^close)(id<MTLRenderCommandEncoder>)) {
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder, commands.error.localizedDescription.UTF8String ?: "dm199 render encoder");
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder setVertexBytes:zero.data() length:sizeof(zero) atIndex:1];
        [encoder setFragmentBytes:zero.data() length:sizeof(zero) atIndex:4];
        if (bound) {
            [encoder setFragmentTexture:bound atIndex:0];
            [encoder setFragmentSamplerState:[device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:0];
        }
        for (NSString* fs in fragments) {
            [encoder setRenderPipelineState:pipeline(vs, fs, pass)];
            if (pass.depthAttachment.texture || pass.stencilAttachment.texture)
                [encoder setDepthStencilState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        if (close)
            close(encoder);
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        return commands;
    };
    const auto completes = [&](id<MTLCommandBuffer> commands, const char* what) {
        if (commands.status != MTLCommandBufferStatusCompleted || commands.error)
            fprintf(stderr, "dm199 %s: %s\n", what, commands.error.localizedDescription.UTF8String ?: "no error");
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error, what);
    };
    NSArray* const fetch = @[@"flat_fs", @"backdrop_copy_fs", @"backdrop_use_fs"];
    const auto fetchPass = [&](id<MTLTexture> colour) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        attach(pass.colorAttachments[0], backed(MTLPixelFormatBGRA8Unorm, 1, colour.arrayLength), MTLStoreActionStore);
        attach(pass.colorAttachments[1], colour, MTLStoreActionDontCare);
        return pass;
    };

    // A colour that a draw writes and a later draw of the pass fetches (Core Animation's backdrop pair).
    for (const auto format : {MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float})
        completes(run(fetchPass(memoryless(format, 1, 1, target | read)), fetch, @"mesh_vs", nil, nil), "a fetched memoryless colour");
    puts("dm-199: a memoryless colour is written and fetched in its pass");

    // Its store action may be named at the end of the pass, as long as it is not Store.
    {
        auto* pass = fetchPass(memoryless(MTLPixelFormatRGBA16Float));
        pass.colorAttachments[1].storeAction = MTLStoreActionUnknown;
        completes(run(pass, fetch, @"mesh_vs", nil, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setColorStoreAction:MTLStoreActionDontCare atIndex:1];
        }), "a deferred DontCare of a memoryless colour");
        require(run(pass, fetch, @"mesh_vs", nil, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setColorStoreAction:MTLStoreActionStore atIndex:1];
        }).status == MTLCommandBufferStatusError, "dm199 a deferred Store of a memoryless colour is refused");
    }

    // Stencil: alone, packed with a depth, and packed at four samples with a memoryless colour that is resolved.
    for (const auto format : {MTLPixelFormatStencil8, MTLPixelFormatDepth32Float_Stencil8}) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        attach(pass.colorAttachments[0], backed(MTLPixelFormatBGRA8Unorm), MTLStoreActionStore);
        auto plane = memoryless(format);
        attach(pass.stencilAttachment, plane, MTLStoreActionDontCare);
        if (format != MTLPixelFormatStencil8)
            attach(pass.depthAttachment, plane, MTLStoreActionDontCare);
        completes(run(pass, @[@"flat_fs", @"flat_fs"], @"mesh_vs", nil, nil), "a memoryless stencil");
    }
    for (const NSUInteger layers : {1, 3}) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        attach(pass.colorAttachments[0], memoryless(MTLPixelFormatBGRA8Unorm, 4, layers), MTLStoreActionMultisampleResolve);
        pass.colorAttachments[0].resolveTexture = backed(MTLPixelFormatBGRA8Unorm, 1, layers);
        auto plane = memoryless(MTLPixelFormatDepth32Float_Stencil8, 4, layers);
        attach(pass.depthAttachment, plane, MTLStoreActionDontCare);
        attach(pass.stencilAttachment, plane, MTLStoreActionDontCare);
        pass.renderTargetArrayLength = layers > 1 ? layers : 0;
        completes(run(pass, @[@"flat_fs", @"flat_fs"], layers > 1 ? @"layered_vs" : @"mesh_vs", nil, nil),
                  "memoryless 4x colour, depth and stencil with a resolve");
    }
    puts("dm-199: memoryless stencil, packed depth and stencil, and 4x arrays that resolve complete");

    // Arrays: every layer of the colour, the depth and the stencil.
    {
        auto* pass = fetchPass(memoryless(MTLPixelFormatRGBA16Float, 1, 3));
        auto plane = memoryless(MTLPixelFormatDepth32Float_Stencil8, 1, 3);
        attach(pass.depthAttachment, plane, MTLStoreActionDontCare);
        attach(pass.stencilAttachment, plane, MTLStoreActionDontCare);
        pass.renderTargetArrayLength = 3;
        completes(run(pass, fetch, @"layered_vs", nil, nil), "a layered pass with memoryless arrays");
        puts("dm-199: a layered pass with memoryless array targets completes");
    }

    // On a heap: no heap bytes, and the pass of the first row. A heap itself is never memoryless.
    for (const auto storage : {MTLStorageModePrivate, MTLStorageModeShared}) {
        auto* h = [MTLHeapDescriptor new];
        h.size = 1 << 20;
        h.storageMode = storage;
        auto heap = [device newHeapWithDescriptor:h];
        auto colour = [heap newTextureWithDescriptor:describe(MTLPixelFormatRGBA16Float, 1, 1, MTLStorageModeMemoryless, target)];
        require(heap && colour && colour.storageMode == MTLStorageModeMemoryless && heap.usedSize == 0 && colour.allocatedSize == 0,
                "dm199 a memoryless texture takes no heap bytes");
        completes(run(fetchPass(colour), fetch, @"mesh_vs", nil, nil), "a memoryless colour of a heap");
    }
    {
        auto* h = [MTLHeapDescriptor new];
        h.size = 1 << 20;
        h.storageMode = MTLStorageModeMemoryless;
        require([device newHeapWithDescriptor:h] == nil, "dm199 a memoryless heap");
    }
    puts("dm-199: a memoryless texture of a heap takes no bytes and renders");

    // Contents outside the pass do not exist: a shader read, a shader write and a blit into one fail the command
    // buffer; a CPU read returns.
    {
        auto colour = memoryless(MTLPixelFormatBGRA8Unorm, 1, 1, target | read | write);
        for (NSString* fs in @[@"textured_fs", @"storage_write_fs"]) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            attach(pass.colorAttachments[0], backed(MTLPixelFormatBGRA8Unorm), MTLStoreActionStore);
            require(run(pass, @[fs], @"mesh_vs", colour, nil).status == MTLCommandBufferStatusError,
                    "dm199 a shader access to a memoryless texture fails its command buffer");
        }
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        [blit copyFromTexture:backed(MTLPixelFormatBGRA8Unorm) toTexture:colour];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, "dm199 a blit into a memoryless texture");
        std::vector<uint8_t> bytes(side * side * 4);
        [colour getBytes:bytes.data() bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
        puts("dm-199: a shader read, a shader write and a blit into a memoryless texture are refused");
    }
}
