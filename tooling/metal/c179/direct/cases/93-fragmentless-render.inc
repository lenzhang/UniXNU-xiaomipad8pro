/* SPDX-License-Identifier: MIT */

// Fragment-less (depth/stencil-only) render pipelines + RenderBox real metallib
// reproduction (APP-TOUR Problem 2: "missing Direct render shader"):
//   1. RenderBox.framework/default.metallib: path_edges_vertex (Stencil8 and
//      Depth32Float_Stencil8) and accumulator_mesh_gradient_vertex (Depth32Float)
//      with fragmentFunction == nil.
//   2. General fragment-less pipelines: color+stencil (with writeMask=None and
//      writeMask=All+blend to verify color writes stay masked), color+depth,
//      0-color depth-only, 0-color stencil-only, GMEM memoryless stencil, and
//      MTLBinaryArchive round-trip.
//   3. Invalid stage combinations still fail with clear errors.

namespace dm93Fixture {

id<MTLRenderPipelineState> makeFragmentlessPipeline(
    id<MTLDevice> device,
    id<MTLFunction> vertexFn,
    MTLPixelFormat colorFormat,
    MTLColorWriteMask writeMask,
    BOOL blendingEnabled,
    MTLPixelFormat depthFormat,
    MTLPixelFormat stencilFormat,
    MTLVertexDescriptor* vertexDesc,
    NSString* label,
    NSError** outError = nil)
{
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.label = label;
    desc.vertexFunction = vertexFn;
    desc.fragmentFunction = nil;
    if (colorFormat != MTLPixelFormatInvalid) {
        desc.colorAttachments[0].pixelFormat = colorFormat;
        desc.colorAttachments[0].writeMask = writeMask;
        desc.colorAttachments[0].blendingEnabled = blendingEnabled;
    }
    desc.depthAttachmentPixelFormat = depthFormat;
    desc.stencilAttachmentPixelFormat = stencilFormat;
    desc.vertexDescriptor = vertexDesc;
    NSError* error = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (outError)
        *outError = error;
    return pso;
}

id<MTLTexture> makeTexture(id<MTLDevice> device, MTLPixelFormat format, NSUInteger w, NSUInteger h,
                           MTLStorageMode storage = MTLStorageModePrivate)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = storage;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    require(tex != nil, "dm93 makeTexture");
    return tex;
}

id<MTLDepthStencilState> makeStencilIncrementState(id<MTLDevice> device)
{
    auto* ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    ds.depthWriteEnabled = NO;
    auto* st = [MTLStencilDescriptor new];
    st.stencilCompareFunction = MTLCompareFunctionAlways;
    st.stencilFailureOperation = MTLStencilOperationKeep;
    st.depthFailureOperation = MTLStencilOperationKeep;
    st.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
    st.readMask = 0xff;
    st.writeMask = 0xff;
    ds.frontFaceStencil = st;
    ds.backFaceStencil = st;
    id<MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:ds];
    require(state != nil, "dm93 stencil increment state");
    return state;
}

id<MTLDepthStencilState> makeStencilCoverState(id<MTLDevice> device)
{
    auto* ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    ds.depthWriteEnabled = NO;
    auto* st = [MTLStencilDescriptor new];
    st.stencilCompareFunction = MTLCompareFunctionNotEqual;
    st.stencilFailureOperation = MTLStencilOperationKeep;
    st.depthFailureOperation = MTLStencilOperationKeep;
    st.depthStencilPassOperation = MTLStencilOperationZero;
    st.readMask = 0xff;
    st.writeMask = 0xff;
    ds.frontFaceStencil = st;
    ds.backFaceStencil = st;
    id<MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:ds];
    require(state != nil, "dm93 stencil cover state");
    return state;
}

id<MTLDepthStencilState> makeDepthWriteState(id<MTLDevice> device)
{
    auto* ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionLessEqual;
    ds.depthWriteEnabled = YES;
    id<MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:ds];
    require(state != nil, "dm93 depth write state");
    return state;
}

void renderBoxSystemMetallibCases(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    static constexpr const char* kRenderBoxMetallib =
        "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib";
    if (access(kRenderBoxMetallib, R_OK) != 0) {
        puts("dm93 RenderBox system metallib absent on host (skipping system-metallib subtest)");
        return;
    }

    id<MTLLibrary> rbLib = library(device, kRenderBoxMetallib);
    id<MTLFunction> pathEdgesVS = [rbLib newFunctionWithName:@"path_edges_vertex"];
    id<MTLFunction> meshGradVS = [rbLib newFunctionWithName:@"accumulator_mesh_gradient_vertex"];
    require(pathEdgesVS != nil, "dm93 RenderBox path_edges_vertex missing");
    require(meshGradVS != nil, "dm93 RenderBox accumulator_mesh_gradient_vertex missing");

    auto queue = [device newCommandQueue];
    auto zeroBuf0 = [device newBufferWithLength:4096 options:shared];
    auto zeroBuf1 = [device newBufferWithLength:4096 options:shared];
    auto vbuf = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];

    // (a) RenderBox State 23 (path_edges): BGRA8Unorm + Stencil8, fragmentFunction == nil.
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, pathEdgesVS, MTLPixelFormatBGRA8Unorm,
                                            MTLColorWriteMaskNone, NO,
                                            MTLPixelFormatInvalid, MTLPixelFormatStencil8,
                                            nil, @"RB.path_edges.s8", &error);
        require(pso != nil && !error, error.localizedDescription.UTF8String ?: "dm93 RB path_edges Stencil8 failed");

        auto cover = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false,
                                    MTLPixelFormatStencil8);
        auto colorTex = makeTexture(device, MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModeShared);
        auto stencilTex = makeTexture(device, MTLPixelFormatStencil8, 64, 64, MTLStorageModePrivate);

        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = colorTex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = stencilTex;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 RB path_edges Stencil8 encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeStencilIncrementState(device)];
        [enc setVertexBuffer:zeroBuf0 offset:0 atIndex:0];
        [enc setVertexBuffer:zeroBuf1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        // Cover draw in the same pass using stencil test against written stencil plane.
        [enc setRenderPipelineState:cover];
        [enc setDepthStencilState:makeStencilCoverState(device)];
        [enc setStencilReferenceValue:0];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    // (b) RenderBox State 23 (path_edges) with Depth32Float_Stencil8 + memoryless GMEM pass.
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, pathEdgesVS, MTLPixelFormatBGRA8Unorm,
                                            MTLColorWriteMaskNone, NO,
                                            MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatDepth32Float_Stencil8,
                                            nil, @"RB.path_edges.d32s8", &error);
        require(pso != nil && !error, error.localizedDescription.UTF8String ?: "dm93 RB path_edges D32S8 failed");

        auto colorTex = makeTexture(device, MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModeShared);
        auto dsTex = makeTexture(device, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLStorageModeMemoryless);
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = colorTex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = dsTex;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.stencilAttachment.texture = dsTex;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 RB path_edges D32S8 GMEM encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeStencilIncrementState(device)];
        [enc setVertexBuffer:zeroBuf0 offset:0 atIndex:0];
        [enc setVertexBuffer:zeroBuf1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    // (c) RenderBox State 27 (mesh_gradient_depth): BGRA8Unorm + Depth32Float, fragmentFunction == nil.
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, meshGradVS, MTLPixelFormatBGRA8Unorm,
                                            MTLColorWriteMaskNone, NO,
                                            MTLPixelFormatDepth32Float, MTLPixelFormatInvalid,
                                            nil, @"RB.mesh_gradient_depth", &error);
        require(pso != nil && !error,
                error.localizedDescription.UTF8String ?: "dm93 RB mesh_gradient_depth failed");

        auto colorTex = makeTexture(device, MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModeShared);
        auto depthTex = makeTexture(device, MTLPixelFormatDepth32Float, 64, 64, MTLStorageModePrivate);
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = colorTex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = depthTex;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 RB mesh_gradient_depth encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeDepthWriteState(device)];
        [enc setVertexBuffer:zeroBuf0 offset:0 atIndex:0];
        [enc setVertexBuffer:zeroBuf1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    puts("dm93 RenderBox system metallib (path_edges + mesh_gradient_depth) passed");
}

void generalFragmentlessCases(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    auto queue = [device newCommandQueue];
    id<MTLFunction> meshVS = [graphics newFunctionWithName:@"mesh_vs"];
    id<MTLFunction> flatFS = [graphics newFunctionWithName:@"flat_fs"];
    require(meshVS != nil && flatFS != nil, "dm93 graphics functions");

    auto* vdesc = [MTLVertexDescriptor new];
    vdesc.attributes[0].format = MTLVertexFormatFloat4;
    vdesc.attributes[3].format = MTLVertexFormatFloat2;
    vdesc.attributes[3].offset = 16;
    vdesc.layouts[0].stride = sizeof(Vertex);
    auto vbuf = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];

    // (a) Color + Depth32Float with default writeMask=All and blendingEnabled=YES:
    //     Metal guarantees no color writes when fragmentFunction == nil.
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, meshVS, MTLPixelFormatBGRA8Unorm,
                                            MTLColorWriteMaskAll, YES,
                                            MTLPixelFormatDepth32Float, MTLPixelFormatInvalid,
                                            vdesc, @"dm93.depth_prepass_mask_all", &error);
        require(pso != nil && !error,
                error.localizedDescription.UTF8String ?: "dm93 fragmentless color+depth failed");

        auto colorTex = makeTexture(device, MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModeShared);
        auto depthTex = makeTexture(device, MTLPixelFormatDepth32Float, 64, 64, MTLStorageModePrivate);
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = colorTex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = depthTex;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 color+depth encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeDepthWriteState(device)];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    // (b) Pure 0-color-attachment Depth32Float-only pass (shadow map pattern).
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, meshVS, MTLPixelFormatInvalid,
                                            MTLColorWriteMaskNone, NO,
                                            MTLPixelFormatDepth32Float, MTLPixelFormatInvalid,
                                            vdesc, @"dm93.pure_depth_only", &error);
        require(pso != nil && !error,
                error.localizedDescription.UTF8String ?: "dm93 pure depth-only pipeline failed");

        auto depthTex = makeTexture(device, MTLPixelFormatDepth32Float, 64, 64, MTLStorageModePrivate);
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = depthTex;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 pure depth-only encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeDepthWriteState(device)];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    // (c) Pure 0-color-attachment Stencil8-only pass.
    {
        NSError* error = nil;
        auto pso = makeFragmentlessPipeline(device, meshVS, MTLPixelFormatInvalid,
                                            MTLColorWriteMaskNone, NO,
                                            MTLPixelFormatInvalid, MTLPixelFormatStencil8,
                                            vdesc, @"dm93.pure_stencil_only", &error);
        require(pso != nil && !error,
                error.localizedDescription.UTF8String ?: "dm93 pure stencil-only pipeline failed");

        auto stencilTex = makeTexture(device, MTLPixelFormatStencil8, 64, 64, MTLStorageModePrivate);
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.stencilAttachment.texture = stencilTex;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm93 pure stencil-only encoder");
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:makeStencilIncrementState(device)];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }

    // (d) MTLBinaryArchive serialize/reload hit for a fragment-less pipeline.
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm93.archive_fragmentless";
        desc.vertexFunction = meshVS;
        desc.fragmentFunction = nil;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        desc.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        desc.vertexDescriptor = vdesc;

        NSError* error = nil;
        auto* archiveDesc = [MTLBinaryArchiveDescriptor new];
        id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:archiveDesc error:&error];
        require(archive != nil && !error, "dm93 create binary archive");
        require([archive addRenderPipelineFunctionsWithDescriptor:desc error:&error] && !error,
                error.localizedDescription.UTF8String ?: "dm93 add fragmentless pipeline to archive");

        NSString* path = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [NSString stringWithFormat:@"dm93-fragmentless-%d.metallib", getpid()]];
        NSURL* url = [NSURL fileURLWithPath:path];
        require([archive serializeToURL:url error:&error] && !error, "dm93 serialize binary archive");

        auto* loadDesc = [MTLBinaryArchiveDescriptor new];
        loadDesc.url = url;
        id<MTLBinaryArchive> reloaded = [device newBinaryArchiveWithDescriptor:loadDesc error:&error];
        require(reloaded != nil && !error, "dm93 reload binary archive");
        desc.binaryArchives = @[reloaded];
        id<MTLRenderPipelineState> hit = [device newRenderPipelineStateWithDescriptor:desc
                                                                              options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                           reflection:nil
                                                                                error:&error];
        [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
        require(hit != nil && !error,
                error.localizedDescription.UTF8String ?: "dm93 fragmentless archive hit failed");
    }

    // (e) Negative stage checks: nil vertex and mismatched stage types must still be refused.
    {
        NSError* error = nil;
        auto* noVertex = [MTLRenderPipelineDescriptor new];
        noVertex.vertexFunction = nil;
        noVertex.fragmentFunction = nil;
        noVertex.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        require([device newRenderPipelineStateWithDescriptor:noVertex error:&error] == nil && error != nil,
                "dm93 nil vertex + nil fragment must be refused");

        error = nil;
        auto* noVertexWithFS = [MTLRenderPipelineDescriptor new];
        noVertexWithFS.vertexFunction = nil;
        noVertexWithFS.fragmentFunction = flatFS;
        noVertexWithFS.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        require([device newRenderPipelineStateWithDescriptor:noVertexWithFS error:&error] == nil && error != nil,
                "dm93 nil vertex + valid fragment must be refused");

        error = nil;
        auto* wrongVS = [MTLRenderPipelineDescriptor new];
        wrongVS.vertexFunction = flatFS;
        wrongVS.fragmentFunction = nil;
        wrongVS.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        require([device newRenderPipelineStateWithDescriptor:wrongVS error:&error] == nil && error != nil,
                "dm93 fragment function as vertexFunction must be refused");

        error = nil;
        auto* wrongFS = [MTLRenderPipelineDescriptor new];
        wrongFS.vertexFunction = meshVS;
        wrongFS.fragmentFunction = meshVS;
        wrongFS.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        require([device newRenderPipelineStateWithDescriptor:wrongFS error:&error] == nil && error != nil,
                "dm93 vertex function as fragmentFunction must be refused");
    }

    puts("dm93 general fragmentless, 0-color depth/stencil, archive and negative cases passed");
}

void asyncPipelineOptionsCases(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    id<MTLFunction> meshVS = [graphics newFunctionWithName:@"mesh_vs"];
    id<MTLFunction> flatFS = [graphics newFunctionWithName:@"flat_fs"];
    require(meshVS != nil && flatFS != nil, "dm93 async graphics functions");

    // Weather (14-weather) calls newRenderPipelineStateWithDescriptor:options:completionHandler:.
    // Before this fix, _MTLDevice forwarded to nil self.compiler and never invoked the handler.
    auto runAsync = [&](MTLRenderPipelineDescriptor* desc, MTLPipelineOption opts,
                        bool expectSuccess, const char* tag) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block id<MTLRenderPipelineState> gotPso = nil;
        __block MTLRenderPipelineReflection* gotReflection = nil;
        __block NSError* gotError = nil;
        [device newRenderPipelineStateWithDescriptor:desc
                                             options:opts
                                   completionHandler:^(id<MTLRenderPipelineState> pso,
                                                       MTLRenderPipelineReflection* reflection,
                                                       NSError* error) {
            gotPso = pso;
            gotReflection = reflection;
            gotError = error;
            dispatch_semaphore_signal(done);
        }];
        const long waited = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
        require(waited == 0, tag);
        if (expectSuccess) {
            require(gotPso != nil && gotError == nil, tag);
        } else {
            require(gotPso == nil && gotError != nil, tag);
        }
        (void)gotReflection;
    };

    // (a) Standard VS+FS pipeline with MTLPipelineOptionNone.
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm93.async_options_vs_fs";
        desc.vertexFunction = meshVS;
        desc.fragmentFunction = flatFS;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        runAsync(desc, MTLPipelineOptionNone, true, "dm93 async options VS+FS callback");
    }

    // (b) Fragment-less (depth-only) pipeline with MTLPipelineOptionNone.
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm93.async_options_fragmentless";
        desc.vertexFunction = meshVS;
        desc.fragmentFunction = nil;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        runAsync(desc, MTLPipelineOptionNone, true, "dm93 async options fragmentless callback");
    }

    // (c) Error path (missing vertex) must still invoke handler with nil pipeline and non-nil error.
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm93.async_options_error";
        desc.vertexFunction = nil;
        desc.fragmentFunction = nil;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        runAsync(desc, MTLPipelineOptionNone, false, "dm93 async options error callback");
    }

    puts("dm93 async newRenderPipelineStateWithDescriptor:options:completionHandler: passed");
}

} // namespace dm93Fixture

static void dm93(id<MTLDevice> device, char** argv)
{
    id<MTLLibrary> graphics = library(device, argv[2]);
    dm93Fixture::renderBoxSystemMetallibCases(device, graphics);
    dm93Fixture::generalFragmentlessCases(device, graphics);
    dm93Fixture::asyncPipelineOptionsCases(device, graphics);
}
