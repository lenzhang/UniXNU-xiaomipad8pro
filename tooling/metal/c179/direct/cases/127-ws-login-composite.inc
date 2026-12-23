/* SPDX-License-Identifier: MIT */
// dm-127: a WindowServer login-window frame. Display holds on, the credit at its starting value, a 3200x2136
// IOSurface scanout target, several command buffers per frame: a held frame (commitAndWaitUntilSubmitted) that
// renders 60 layer passes (each into its own layer texture, sampling four distinct textures, as a glass panel's
// blur and shadow passes do) and composites them onto the full-screen target, and an unheld cursor buffer.
// The 60 passes reach the kernel as batched jobs. On pad1 (KC 678a9098, set 93v6c) 25,734 of 28,208 such held
// frames failed before markSubmitted and their swaps were dropped: a SubmitJob record over 4088 B travels out
// of line and that kernel refuses it silently (the interposer models it). Every held frame must end its hold
// unfailed and every command buffer must complete.

static void dm127(id<MTLDevice> device, char** argv)
{
    auto enableHolds = symbol<decltype(&piano_phase3_host_enable_display_holds)>("piano_phase3_host_enable_display_holds");
    auto holdStats = symbol<decltype(&piano_phase3_host_display_hold_stats)>("piano_phase3_host_display_hold_stats");
    enableHolds();
    auto shaders = library(device, argv[2]);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto* samplerDesc = [MTLSamplerDescriptor new];
    samplerDesc.minFilter = MTLSamplerMinMagFilterLinear;
    auto sampler = [device newSamplerStateWithDescriptor:samplerDesc];
    require(textured && queue && vertex && sampler, "dm127 pipeline, queue and resources");
    const PixelSurface screen(3200, 2136, false);
    auto target = dm42Fixture::wrapSurface(device, screen.surface, 3200, 2136);
    const PixelSurface cursorSurface(64, 64, false);
    auto cursor = dm42Fixture::wrapSurface(device, cursorSurface.surface, 64, 64);

    constexpr unsigned kLayers = 60, kSourcesPerLayer = 4, kFrames = 8;
    const auto texture = [&](unsigned size) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:size
                                                                       height:size mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm127 texture");
        return result;
    };
    NSMutableArray<id<MTLTexture>>* sources = [NSMutableArray array];
    NSMutableArray<id<MTLTexture>>* layers = [NSMutableArray array];
    for (unsigned i = 0; i < kLayers * kSourcesPerLayer; ++i)
        [sources addObject:texture(16)];
    for (unsigned i = 0; i < kLayers; ++i)
        [layers addObject:texture(128)];

    const auto pass = [&](id<MTLCommandBuffer> cb, id<MTLTexture> into, MTLLoadAction load, NSArray<id<MTLTexture>>* reads,
                          NSRange range) {
        auto* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        descriptor.colorAttachments[0].texture = into;
        descriptor.colorAttachments[0].loadAction = load;
        descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;
        descriptor.colorAttachments[0].clearColor = MTLClearColorMake(.1, .2, .3, 1);
        auto enc = [cb renderCommandEncoderWithDescriptor:descriptor];
        require(enc != nil, "dm127 render encoder");
        [enc setRenderPipelineState:textured];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        const std::array<float, 4> offset{}, tint{.2f, .5f, .8f, .5f};
        [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [enc setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
        [enc setFragmentSamplerState:sampler atIndex:0];
        for (NSUInteger i = range.location; i < NSMaxRange(range); ++i) {
            [enc setFragmentTexture:reads[i] atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
    };

    // The login window's content: every source drawn once (small command buffers, as the apps' layers arrive).
    for (unsigned i = 0; i < sources.count; i += 8) {
        auto cb = [queue commandBuffer];
        for (unsigned j = i; j < i + 8 && j < sources.count; ++j)
            pass(cb, sources[j], MTLLoadActionClear, @[], NSMakeRange(0, 0));
        finish(cb);
    }

    DirectHostDisplayHolds before{};
    holdStats(&before);
    const auto statsBefore = readStats();
    unsigned errors = 0, unaccepted = 0;
    std::string firstError;
    NSMutableArray<id<MTLCommandBuffer>>* inFlight = [NSMutableArray array];
    for (unsigned frame = 0; frame < kFrames; ++frame) {
        @autoreleasepool {
            auto held = [queue commandBuffer];
            for (unsigned layer = 0; layer < kLayers; ++layer)
                pass(held, layers[layer], MTLLoadActionClear, sources,
                     NSMakeRange(layer * kSourcesPerLayer, kSourcesPerLayer));
            pass(held, target, MTLLoadActionClear, layers, NSMakeRange(0, kLayers));
            auto pointer = [queue commandBuffer];
            pass(pointer, cursor, MTLLoadActionClear, sources, NSMakeRange(frame, 1));
            unaccepted += !submitToFIFO(held);
            [pointer commit];
            [inFlight addObject:held];
            [inFlight addObject:pointer];
        }
    }
    withinTwoSeconds(^{
        for (id<MTLCommandBuffer> cb in inFlight)
            [cb waitUntilCompleted];
    });
    for (id<MTLCommandBuffer> cb in inFlight) {
        if (cb.status == MTLCommandBufferStatusCompleted)
            continue;
        if (!errors++)
            firstError = cb.error.localizedDescription.UTF8String ?: "no error text";
    }
    DirectHostDisplayHolds after{};
    holdStats(&after);
    const auto statsAfter = readStats();
    const auto taken = after.taken - before.taken, ended = after.ended - before.ended,
               failed = after.failed - before.failed, outOfLine = after.outOfLineCalls - before.outOfLineCalls;
    std::fprintf(stderr, "dm127 frames=%u holds taken=%llu ended=%llu failed=%llu cb_errors=%u unaccepted=%u "
                 "out_of_line_calls=%llu passes=%u batched_jobs=%u first_error=%s\n", kFrames,
                 (unsigned long long)taken, (unsigned long long)ended, (unsigned long long)failed, errors, unaccepted,
                 (unsigned long long)outOfLine, statsAfter.passes - statsBefore.passes,
                 statsAfter.batchedJobs - statsBefore.batchedJobs, firstError.empty() ? "-" : firstError.c_str());
    require(taken == kFrames && failed == 0 && ended == kFrames, "dm127 every held login frame ends its hold unfailed");
    require(errors == 0 && unaccepted == 0, "dm127 every login-window command buffer completes");
    require(statsAfter.batchedJobs > statsBefore.batchedJobs, "dm127 the layer passes reach the kernel batched");
    puts("dm-127: WindowServer login frames (60 batched layer passes, 3200x2136 held composite) all reach the GPU");
}
