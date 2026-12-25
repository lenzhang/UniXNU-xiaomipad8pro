/* SPDX-License-Identifier: MIT */
// dm-127: a WindowServer login-window frame. Display holds on, the credit at its starting value, a 3200x2136
// IOSurface scanout target, several command buffers per frame: a held frame (commitAndWaitUntilSubmitted) that
// renders 60 layer passes (each into its own layer texture, sampling four distinct textures, as a glass panel's
// blur and shadow passes do) and composites them onto the full-screen target, and an unheld cursor buffer.
// The 60 passes reach the kernel as batched jobs; the held frame's icon pass (600 distinct textures in one pass, a
// Dock / launcher grid) is one job whose record does not fit in band and travels out of line. On pad1 (KC 678a9098,
// set 93v6c) 25,734 of 28,208 such held frames failed before markSubmitted and their swaps were dropped: that
// kernel refused every out-of-line SubmitJob silently with kIOReturnUnsupported. With the fixed entry (the
// interposer's default, NativeAdrenoEntry.h) every held frame must end its hold unfailed, every command buffer must
// complete and some records must have gone out of line; then the same frames against KC 678a9098's entry must fail
// the old way (W-133, fix-v6-kernel-ool-submit-1224).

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
    auto target = makeTarget(device, screen);
    const PixelSurface cursorSurface(64, 64, false);
    auto cursor = makeTarget(device, cursorSurface);
    // The desktop's and the cursor's surface were on the screen and others are now.
    auto admitSurface = symbol<decltype(&piano_phase3_host_admit_surface)>("piano_phase3_host_admit_surface");
    for (const uint32_t shown : {IOSurfaceGetID(screen.surface), 0u})
        admitSurface(shown, 0);
    for (const uint32_t shown : {IOSurfaceGetID(cursorSurface.surface), 0u})
        admitSurface(shown, 1);

    auto kernelEntry = symbol<decltype(&piano_phase3_host_kernel_entry)>("piano_phase3_host_kernel_entry");
    constexpr unsigned kLayers = 60, kSourcesPerLayer = 4, kFrames = 8, kIcons = 600, kOldFrames = 2;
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
    NSMutableArray<id<MTLTexture>>* icons = [NSMutableArray array];
    for (unsigned i = 0; i < kIcons; ++i)
        [icons addObject:texture(16)];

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
    for (NSArray<id<MTLTexture>>* set in @[sources, icons])
        for (unsigned i = 0; i < set.count; i += 8) {
            auto cb = [queue commandBuffer];
            for (unsigned j = i; j < i + 8 && j < set.count; ++j)
                pass(cb, set[j], MTLLoadActionClear, @[], NSMakeRange(0, 0));
            finish(cb);
        }
    const auto frame = [&](unsigned index, NSMutableArray<id<MTLCommandBuffer>>* inFlight) {
        auto held = [queue commandBuffer];
        for (unsigned layer = 0; layer < kLayers; ++layer)
            pass(held, layers[layer], MTLLoadActionClear, sources, NSMakeRange(layer * kSourcesPerLayer, kSourcesPerLayer));
        pass(held, target, MTLLoadActionClear, layers, NSMakeRange(0, kLayers));
        pass(held, target, MTLLoadActionLoad, icons, NSMakeRange(0, kIcons));
        auto pointer = [queue commandBuffer];
        pass(pointer, cursor, MTLLoadActionClear, sources, NSMakeRange(index, 1));
        const bool accepted = submitToFIFO(held);
        [pointer commit];
        [inFlight addObject:held];
        [inFlight addObject:pointer];
        return accepted;
    };

    DirectHostDisplayHolds before{};
    holdStats(&before);
    const auto statsBefore = readStats();
    unsigned errors = 0, unaccepted = 0;
    std::string firstError;
    NSMutableArray<id<MTLCommandBuffer>>* inFlight = [NSMutableArray array];
    for (unsigned index = 0; index < kFrames; ++index) {
        @autoreleasepool {
            unaccepted += !frame(index, inFlight);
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
               failed = after.failed - before.failed, outOfLine = after.outOfLineCalls - before.outOfLineCalls,
               refused = after.outOfLineRefused - before.outOfLineRefused;
    std::fprintf(stderr, "dm127 kernel=fixed frames=%u holds taken=%llu ended=%llu failed=%llu cb_errors=%u unaccepted=%u "
                 "out_of_line_calls=%llu out_of_line_refused=%llu passes=%u batched_jobs=%u first_error=%s\n", kFrames,
                 (unsigned long long)taken, (unsigned long long)ended, (unsigned long long)failed, errors, unaccepted,
                 (unsigned long long)outOfLine, (unsigned long long)refused, statsAfter.passes - statsBefore.passes,
                 statsAfter.batchedJobs - statsBefore.batchedJobs, firstError.empty() ? "-" : firstError.c_str());
    require(taken == kFrames && failed == 0 && ended == kFrames, "dm127 every held login frame ends its hold unfailed");
    require(errors == 0 && unaccepted == 0, "dm127 every login-window command buffer completes");
    require(statsAfter.batchedJobs > statsBefore.batchedJobs, "dm127 the layer passes reach the kernel batched");
    require(outOfLine >= kFrames && refused == 0, "dm127 the icon pass travels out of line, one job per frame, none refused");

    // The same frames against KC 678a9098's entry: the out-of-line icon job is refused with kIOReturnUnsupported (the tablet's
    // 12-23 error), one failed command buffer per frame; the device stays usable. Which buffer carries the error is not asserted:
    // the icon job is flushed while the cursor buffer runs as the held buffer's render follower, so the follower fails and the
    // held buffer completes with its hold ended (runRenderFollowers; reported in W-133, not changed here).
    kernelEntry(DirectHostKernelEntry::kc678a9098);
    holdStats(&before);
    NSMutableArray<id<MTLCommandBuffer>>* oldFlight = [NSMutableArray array];
    for (unsigned index = 0; index < kOldFrames; ++index) {
        @autoreleasepool {
            frame(index, oldFlight);
        }
    }
    withinTwoSeconds(^{
        for (id<MTLCommandBuffer> cb in oldFlight)
            [cb waitUntilCompleted];
    });
    kernelEntry(DirectHostKernelEntry::descriptor);
    unsigned oldErrors = 0, oldHeldErrors = 0;
    std::string oldError;
    for (NSUInteger at = 0; at < oldFlight.count; ++at) {
        id<MTLCommandBuffer> cb = oldFlight[at];
        if (cb.status == MTLCommandBufferStatusCompleted)
            continue;
        oldHeldErrors += at % 2 == 0;
        if (!oldErrors++)
            oldError = cb.error.localizedDescription.UTF8String ?: "no error text";
    }
    holdStats(&after);
    const auto oldFailed = after.failed - before.failed, oldOutOfLine = after.outOfLineCalls - before.outOfLineCalls;
    std::fprintf(stderr, "dm127 kernel=678a9098 frames=%u holds failed=%llu cb_errors=%u held_cb_errors=%u out_of_line_calls=%llu "
                 "first_error=%s\n", kOldFrames, (unsigned long long)oldFailed, oldErrors, oldHeldErrors,
                 (unsigned long long)oldOutOfLine,
                 oldError.empty() ? "-" : oldError.c_str());
    require(oldErrors == kOldFrames && oldOutOfLine >= kOldFrames &&
                oldError.find("-536870201") != std::string::npos,
            "dm127 KC 678a9098's entry fails the login frames the old way (out-of-line Submit: Unknown error -536870201)");
    puts("dm-127: WindowServer login frames (60 batched layer passes, an out-of-line 600-texture icon job, 3200x2136 held "
         "composite) all reach the GPU; KC 678a9098's entry fails them the old way");
}
