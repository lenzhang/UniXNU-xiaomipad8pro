/* SPDX-License-Identifier: MIT */
// dm-42: Safari black-tiles/black-bands regression — waitUntilScheduled and
// MTLCommandBufferStatusScheduled on a non-gated command buffer that writes an
// IOSurface or presents a drawable must wait until its GPU work has actually
// been submitted to PianoA830 (CA::CG::AccelQueue::flush_all_renderers
// FlushMode=3 / CA::OGL::MetalContext::flush(true) and SkyLight MetalContext::Flush
// fallback), without blocking on Objective-C completion handlers or deadlocking
// externally-gated / runtime-parked command buffers.

namespace dm42Fixture {

id<MTLTexture> wrapSurface(id<MTLDevice> device, IOSurfaceRef surf, unsigned w, unsigned h)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
    require(tex != nil, "dm42 wrap IOSurface texture");
    return tex;
}

void encodeDrawPass(id<MTLCommandBuffer> cb, id<MTLTexture> target,
                    id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx, unsigned step)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, double(step % 8u) / 8.0, 1.0);
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, "dm42 render encoder");
    [enc setRenderPipelineState:pipeline];
    [enc setVertexBuffer:vtx offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

void encodeFailingPass(id<MTLCommandBuffer> cb, id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto enc = [cb renderCommandEncoderWithDescriptor:pass];
    require(enc != nil, "dm42 failing render encoder");
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
}

id<MTLDrawable> makeTestDrawable(const std::shared_ptr<std::atomic<unsigned>>& presented)
{
    static std::mutex hookMutex;
    static std::weak_ptr<std::atomic<unsigned>> activeCounter;
    {
        std::lock_guard lock(hookMutex);
        activeCounter = presented;
    }
    static Class cls = []() -> Class {
        Class c = objc_allocateClassPair(NSObject.class, "DM42Drawable", 0);
        require(c != Nil, "dm42 allocate drawable class");
        IMP presentImp = imp_implementationWithBlock(^(id) {
            std::shared_ptr<std::atomic<unsigned>> counter;
            {
                std::lock_guard lock(hookMutex);
                counter = activeCounter.lock();
            }
            if (counter)
                counter->fetch_add(1, std::memory_order_release);
        });
        require(class_addMethod(c, @selector(present), presentImp, "v@:"), "dm42 add present method");
        objc_registerClassPair(c);
        return c;
    }();
    return (id<MTLDrawable>)[cls new];
}

// 1. WebKit.GPU CA::CG::AccelQueue::flush_all_renderers(FlushMode=3) pattern:
//    Pass 1 calls [cb commit], Pass 2 calls [cb waitUntilScheduled] (never
//    commitAndWaitUntilSubmitted / waitUntilCompleted). All render passes
//    writing the tile IOSurface must already be submitted before
//    waitUntilScheduled returns, and status must not claim Scheduled early.
void testRenderSurfaceWaitUntilScheduled(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                         id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    // Warm up pipeline and pools.
    @autoreleasepool {
        auto warm = [queue commandBuffer];
        encodeDrawPass(warm, tex, pipeline, vtx, 0);
        finish(warm);
    }

    constexpr unsigned kIters = 8;
    constexpr unsigned kPasses = 8;
    for (unsigned iter = 0; iter < kIters; ++iter) {
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned p = 0; p < kPasses; ++p)
            encodeDrawPass(cb, tex, pipeline, vtx, iter * kPasses + p);
        [cb commit];
        [cb waitUntilScheduled];
        const auto after = readStats();
        const unsigned submitted = after.renders - before.renders;
        if (submitted != kPasses) {
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "dm42 render-surface waitUntilScheduled returned early on iter=%u "
                          "(renders=%u/%u status=%lu)",
                          iter, submitted, kPasses, (unsigned long)cb.status);
            [cb waitUntilCompleted];
            require(false, msg);
        }
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                "dm42 render-surface command buffer did not complete");
    }

    // SkyLight MetalContext::Flush(true) fallback checks status == Committed
    // before calling waitUntilScheduled. Verify status never claims Scheduled
    // while IOSurface render passes are still unsubmitted.
    {
        constexpr unsigned kStatusPasses = 12;
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        for (unsigned p = 0; p < kStatusPasses; ++p)
            encodeDrawPass(cb, tex, pipeline, vtx, p);
        [cb commit];
        bool sawPrematureScheduled = false;
        while (true) {
            const auto st = cb.status;
            const auto snap = readStats();
            if (st == MTLCommandBufferStatusScheduled &&
                snap.renders - before.renders < kStatusPasses) {
                sawPrematureScheduled = true;
                break;
            }
            if (st >= MTLCommandBufferStatusCompleted)
                break;
            std::this_thread::yield();
        }
        [cb waitUntilCompleted];
        require(!sawPrematureScheduled,
                "dm42 IOSurface-writing buffer reported MTLCommandBufferStatusScheduled before PianoA830 submission");
    }
}

// 2. CPU access to an IOSurface waits for a submitted blit to publish its pixels.
void testBlitSurfaceWaitUntilScheduled(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
    const PixelSurface surf(64, 64, false);
    id<MTLBuffer> surfBuf = ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
        device, @selector(newBufferWithIOSurface:), surf.surface);
    require(surfBuf != nil, "dm42 newBufferWithIOSurface");
    std::memset(IOSurfaceGetBaseAddress(surf.surface), 0, 256);

    const auto before = readStats();
    auto cb = [queue commandBuffer];
    auto blit = [cb blitCommandEncoder];
    [blit fillBuffer:surfBuf range:NSMakeRange(0, 256) value:0xAB];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilScheduled];
    const auto after = readStats();
    require(IOSurfaceLock(surf.surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm42 lock blit buffer");
    const uint8_t byte0 = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surf.surface))[0];
    IOSurfaceUnlock(surf.surface, kIOSurfaceLockReadOnly, nullptr);
    [cb waitUntilCompleted];
    require(after.blits > before.blits && byte0 == 0xAB, "dm42 IOSurface buffer read saw stale blit content");

    // Texture blit copy into an IOSurface-backed texture.
    const PixelSurface texSurf(32, 32, false);
    id<MTLTexture> dstTex = wrapSurface(device, texSurf.surface, 32, 32);
    id<MTLBuffer> src = [device newBufferWithLength:32 * 32 * 4 options:shared];
    std::memset(src.contents, 0xCD, src.length);
    std::memset(IOSurfaceGetBaseAddress(texSurf.surface), 0, IOSurfaceGetAllocSize(texSurf.surface));

    const auto beforeTex = readStats();
    auto cbTex = [queue commandBuffer];
    auto enc = [cbTex blitCommandEncoder];
    [enc copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:32 * 4 sourceBytesPerImage:32 * 32 * 4
             sourceSize:MTLSizeMake(32, 32, 1) toTexture:dstTex destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0)];
    [enc endEncoding];
    [cbTex commit];
    [cbTex waitUntilScheduled];
    const auto afterTex = readStats();
    require(IOSurfaceLock(texSurf.surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm42 lock blit texture");
    const uint8_t texByte0 = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(texSurf.surface))[0];
    IOSurfaceUnlock(texSurf.surface, kIOSurfaceLockReadOnly, nullptr);
    [cbTex waitUntilCompleted];
    require(afterTex.blits > beforeTex.blits && texByte0 == 0xCD, "dm42 IOSurface texture read saw stale blit content");
}

// 3. Pure-compute write to an IOSurface-backed buffer must also defer scheduled
//    until PianoA830 submission/retirement (never take runComputeWindow early mark).
void testComputeSurfaceWaitUntilScheduled(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> genericLib)
{
    id<MTLFunction> fn = [genericLib newFunctionWithName:@"generic_private"];
    require(fn != nil, "dm42 generic_private function");
    id<MTLComputePipelineState> cps = [device newComputePipelineStateWithFunction:fn error:nil];
    require(cps != nil, "dm42 compute pipeline");

    const PixelSurface surf(64, 64, false);
    id<MTLBuffer> surfBuf = ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
        device, @selector(newBufferWithIOSurface:), surf.surface);
    require(surfBuf != nil, "dm42 compute newBufferWithIOSurface");

    const auto before = readStats();
    auto cb = [queue commandBuffer];
    for (unsigned i = 0; i < 4; ++i) {
        auto enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:surfBuf offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
    }
    [cb commit];
    [cb waitUntilScheduled];
    const auto after = readStats();
    [cb waitUntilCompleted];
    require(after.compute > before.compute && after.retired > before.retired,
            "dm42 compute-to-IOSurface waitUntilScheduled returned before compute retired");
}

// 4. presentDrawable: on a non-IOSurface render pass must also defer scheduled
//    until a covering fence has been submitted.
void testPresentDrawableWaitUntilScheduled(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                           id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    require(target != nil, "dm42 private target for presentDrawable");

    auto presented = std::make_shared<std::atomic<unsigned>>(0);
    id<MTLDrawable> drawable = makeTestDrawable(presented);

    const auto before = readStats();
    auto cb = [queue commandBuffer];
    for (unsigned p = 0; p < 4; ++p)
        encodeDrawPass(cb, target, pipeline, vtx, p);
    [cb presentDrawable:drawable];
    [cb commit];
    [cb waitUntilScheduled];
    const auto after = readStats();
    [cb waitUntilCompleted];
    require(after.renders == before.renders + 4 && readStats().retired == before.retired + 4,
            "dm42 drawable submission and retirement milestones");
}

// 5. Blocked addCompletedHandler: must NOT block waitUntilScheduled, and
//    scheduled handlers must still fire strictly before completed handlers.
void testHandlersAndCompletionNonBlocking(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                          id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    // (a) Blocked completion handler must not stall waitUntilScheduled.
    dispatch_semaphore_t releaseCompleted = dispatch_semaphore_create(0);
    const auto before = readStats();
    auto cb = [queue commandBuffer];
    encodeDrawPass(cb, tex, pipeline, vtx, 0);
    encodeDrawPass(cb, tex, pipeline, vtx, 1);
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_wait(releaseCompleted, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }];
    __block unsigned rendersAtReturn = 0;
    withinTwoSeconds(^{
        [cb commit];
        [cb waitUntilScheduled];
        const auto snap = readStats();
        rendersAtReturn = snap.renders - before.renders;
        dispatch_semaphore_signal(releaseCompleted);
        [cb waitUntilCompleted];
    });
    require(rendersAtReturn == 2 && readStats().retired == before.retired + 2 && cb.status == MTLCommandBufferStatusCompleted,
            "dm42 waitUntilScheduled blocked on completed handler or missed IOSurface renders");

    // (b) Scheduled handlers still run before completed handlers on the serial callbacks queue.
    auto order = std::make_shared<std::atomic<unsigned>>(0);
    auto ordered = [queue commandBuffer];
    encodeDrawPass(ordered, tex, pipeline, vtx, 2);
    [ordered addScheduledHandler:^(id<MTLCommandBuffer>) {
        order->store(order->load() * 10 + 1);
    }];
    [ordered addScheduledHandler:^(id<MTLCommandBuffer>) {
        order->store(order->load() * 10 + 2);
    }];
    [ordered addCompletedHandler:^(id<MTLCommandBuffer>) {
        order->store(order->load() * 10 + 3);
    }];
    [ordered addCompletedHandler:^(id<MTLCommandBuffer>) {
        order->store(order->load() * 10 + 4);
    }];
    withinTwoSeconds(^{
        [ordered commit];
        [ordered waitUntilScheduled];
        [ordered waitUntilCompleted];
    });
    require(order->load() == 1234 && ordered.status == MTLCommandBufferStatusCompleted,
            "dm42 IOSurface buffer scheduled/completed handler order broken");
}

// 6. Externally-gated IOSurface-writing buffer must still wake waitUntilScheduled
//    immediately so the caller can open the gate without deadlocking.
void testExternallyGatedSurfaceDoesNotDeadlock(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                               id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    auto gate = [device newSharedEvent];
    auto gated = [queue commandBuffer];
    [gated encodeWaitForEvent:gate value:1];
    encodeDrawPass(gated, tex, pipeline, vtx, 0);

    const auto before = readStats();
    __block MTLCommandBufferStatus midStatus = MTLCommandBufferStatusNotEnqueued;
    __block unsigned midRenders = 0;
    withinTwoSeconds(^{
        [gated commit];
        [gated waitUntilScheduled];
        midStatus = gated.status;
        midRenders = readStats().renders - before.renders;
        gate.signaledValue = 1;
        [gated waitUntilCompleted];
    });
    const auto after = readStats();
    require(midStatus == MTLCommandBufferStatusScheduled && midRenders == 0 &&
            gated.status == MTLCommandBufferStatusCompleted && after.renders == before.renders + 1,
            "dm42 externally-gated IOSurface buffer deadlocked or skipped gate");
}

// 7. Failed-promise runtime park: b2 depends on an event promised by b1 (so b2
//    is NOT externallyGated at commit time), then b1 fails before signaling.
//    b2 parks at runtime in runTasksFrom: and must still wake waitUntilScheduled
//    before parking so the caller can release the event.
void testFailedPromiseRuntimeParkDoesNotDeadlock(id<MTLDevice> device,
                                                 id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vtx)
{
    id<MTLCommandQueue> q1 = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);

    auto ev = [device newSharedEvent];
    auto pause = std::make_shared<HostEncodeGate>();
    id<MTLCommandBuffer> holder = pauseHostEncodeWorker(device, *pause);

    auto b1 = [q1 commandBuffer];
    encodeFailingPass(b1, tex);
    [b1 encodeSignalEvent:ev value:1];
    [b1 commit];

    // While holder pauses worker, b1's promise for ev=1 is still live, so b2
    // commits with externallyGated == NO and deferScheduled == YES.
    auto b2 = [q2 commandBuffer];
    [b2 encodeWaitForEvent:ev value:1];
    encodeDrawPass(b2, tex, pipeline, vtx, 0);
    [b2 commit];

    const auto before = readStats();
    dispatch_semaphore_signal(pause->release);

    __block MTLCommandBufferStatus parkedStatus = MTLCommandBufferStatusNotEnqueued;
    withinTwoSeconds(^{
        [b1 waitUntilCompleted];
        [b2 waitUntilScheduled];
        parkedStatus = b2.status;
        ev.signaledValue = 1;
        [b2 waitUntilCompleted];
        [holder waitUntilCompleted];
    });
    require(b1.status == MTLCommandBufferStatusError &&
            parkedStatus == MTLCommandBufferStatusScheduled &&
            b2.status == MTLCommandBufferStatusCompleted && !b2.error &&
            readStats().renders == before.renders + 1,
            "dm42 failed-promise runtime park on IOSurface buffer stalled waitUntilScheduled");
}

// 8. Execution error in an IOSurface-writing buffer must still leave _scheduled
//    and wake waitUntilScheduled with Error status.
void testFailingSurfaceBufferWakesScheduled(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
    const PixelSurface tile(64, 64, false);
    id<MTLTexture> tex = wrapSurface(device, tile.surface, 64, 64);
    auto bad = [queue commandBuffer];
    encodeFailingPass(bad, tex);
    withinTwoSeconds(^{
        [bad commit];
        [bad waitUntilScheduled];
        [bad waitUntilCompleted];
    });
    require(bad.status == MTLCommandBufferStatusError && bad.error != nil,
            "dm42 failing IOSurface buffer did not wake waitUntilScheduled with Error");
}

// The display driver admitted a swap with the surface: it is on the screen now.
void swapped(IOSurfaceRef surface, unsigned lane = 0)
{
    symbol<decltype(&piano_phase3_host_admit_surface)>("piano_phase3_host_admit_surface")(IOSurfaceGetID(surface), lane);
}
// The surface was on the screen and another one is now: a frame drawn into it is handed over by a display hold.
void turnedOver(IOSurfaceRef surface, unsigned lane = 0)
{
    swapped(surface, lane);
    symbol<decltype(&piano_phase3_host_admit_surface)>("piano_phase3_host_admit_surface")(0, lane);
}

} // namespace dm42Fixture

static void testDisplayHoldSubmission(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                      id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex)
{
    auto enableHolds = symbol<decltype(&piano_phase3_host_enable_display_holds)>("piano_phase3_host_enable_display_holds");
    auto swapFence = symbol<decltype(&piano_phase3_host_swap_fence)>("piano_phase3_host_swap_fence");
    enableHolds();
    const PixelSurface surface(64, 64, false);
    auto target = dm42Fixture::wrapSurface(device, surface.surface, 64, 64);
    dm42Fixture::turnedOver(surface.surface);
    const auto pause = std::make_shared<HostEncodeGate>();
    auto holder = pauseHostEncodeWorker(device, *pause);
    const auto before = readStats();
    auto frame = [queue commandBuffer];
    dm42Fixture::encodeDrawPass(frame, target, pipeline, vertex, 0);
    auto returned = dispatch_semaphore_create(0);
    __block BOOL accepted = NO;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        accepted = submitToFIFO(frame);
        dispatch_semaphore_signal(returned);
    });
    const bool returnedEarly = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
    uint64_t fence = 0;
    const bool deferred = !swapFence(&fence, 0);
    const bool unissued = readStats().renders == before.renders;
    dispatch_semaphore_signal(pause->release);
    require(returnedEarly && accepted && deferred && unissued, "display holds before the worker can issue the frame");
    require(swapFence(&fence, 1000) && fence != 0 && readStats().renders == before.renders + 1,
            "the swap samples an issued fence covering the frame");
    [holder waitUntilCompleted];
    [frame waitUntilCompleted];
}


static void dm120(id<MTLDevice> device, char** argv)
{
    auto enableHolds = symbol<decltype(&piano_phase3_host_enable_display_holds)>("piano_phase3_host_enable_display_holds");
    auto swapFence = symbol<decltype(&piano_phase3_host_swap_fence_at)>("piano_phase3_host_swap_fence_at");
    auto failAlloc = symbol<decltype(&piano_phase3_host_fail_allocations)>("piano_phase3_host_fail_allocations");
    auto failSubmit = symbol<decltype(&piano_phase3_host_fail_submits)>("piano_phase3_host_fail_submits");
    enableHolds();
    auto graphics = library(device, argv[2]);
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    const PixelSurface surface(64, 64, false);
    auto target = dm42Fixture::wrapSurface(device, surface.surface, 64, 64);
    dm42Fixture::turnedOver(surface.surface);
    auto scratch = [device newBufferWithLength:64 options:shared];
    auto event = [device newSharedEvent];
    unsigned wronglyAuthorized = 0;
    for (bool prefix : {false, true}) {
        const auto pause = std::make_shared<HostEncodeGate>();
        auto holder = pauseHostEncodeWorker(device, *pause);
        const auto before = readStats();
        auto frame = [queue commandBuffer];
        if (prefix) {
            auto blit = [frame blitCommandEncoder];
            [blit fillBuffer:scratch range:NSMakeRange(0, 64) value:0x55];
            [blit endEncoding];
            [frame encodeSignalEvent:event value:1];
        }
        dm42Fixture::encodeDrawPass(frame, target, pipeline, vertex, 0);
        auto returned = dispatch_semaphore_create(0);
        __block BOOL accepted = NO;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            accepted = submitToFIFO(frame);
            dispatch_semaphore_signal(returned);
        });
        const bool early = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
        const auto submittedAt = mach_absolute_time();
        uint64_t fence = 0;
        const bool deferred = !swapFence(&fence, 0, submittedAt);
        const bool errorFreeAtReturn = !frame.error;
        failAlloc(before.blits + unsigned(prefix));
        dispatch_semaphore_signal(pause->release);
        require(early && accepted && deferred && errorFreeAtReturn, "valid frame returned and queued its held swap");
        withinTwoSeconds(^{
            [frame waitUntilCompleted];
            [holder waitUntilCompleted];
        });
        failAlloc(UINT32_MAX);
        const auto after = readStats();
        require(frame.status == MTLCommandBufferStatusError && after.renders == before.renders &&
                after.blits == before.blits + unsigned(prefix), "lowering failed after the expected submitted prefix");
        const bool authorized = swapFence(&fence, 0, submittedAt);
        std::fprintf(stderr, "failed frame, prefix=%d, authorized=%d, sampled fence=%llu\n",
                     prefix, authorized, fence);
        wronglyAuthorized += authorized;
    }
    require(wronglyAuthorized == 0, "failed held frames must drop the already queued swaps");

    // A render-only follower joined to a leader whose shared submission fails shares the loss: neither swap may program.
    {
        const auto pause = std::make_shared<HostEncodeGate>();
        auto holder = pauseHostEncodeWorker(device, *pause);
        const auto before = readStats();
        auto leader = [queue commandBuffer];
        auto follower = [queue commandBuffer];
        dm42Fixture::encodeDrawPass(leader, target, pipeline, vertex, 1);
        dm42Fixture::encodeDrawPass(follower, target, pipeline, vertex, 2);
        auto returned = dispatch_semaphore_create(0);
        __block BOOL accepted = NO;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            accepted = submitToFIFO(leader) && submitToFIFO(follower);
            dispatch_semaphore_signal(returned);
        });
        const bool early = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
        const auto submittedAt = mach_absolute_time();
        uint64_t fence = 0;
        const bool deferred = !swapFence(&fence, 0, submittedAt);
        failSubmit(kIOReturnNoResources);
        dispatch_semaphore_signal(pause->release);
        require(early && accepted && deferred, "joined frames returned and queued their held swap");
        withinTwoSeconds(^{
            [follower waitUntilCompleted];
            [holder waitUntilCompleted];
        });
        failSubmit(kIOReturnSuccess);
        const auto after = readStats();
        const bool authorized = swapFence(&fence, 0, submittedAt);
        std::fprintf(stderr, "joined frames: leader status=%ld follower status=%ld renders+%llu authorized=%d fence=%llu\n",
                     long(leader.status), long(follower.status), (unsigned long long)(after.renders - before.renders),
                     authorized, (unsigned long long)fence);
        require(after.renders > before.renders || !authorized,
                "a held frame whose writes never reached the ring must not authorize its swap");
    }
}

// Three submits while the kernel refuses display holds with `status`: each one waits until its frame is in the
// ring. Returns how many hold requests they sent, for NotPrivileged with the shown-surface requests.
static unsigned submitWithRefusedHolds(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> target,
                                       id<MTLRenderPipelineState> pipeline, id<MTLBuffer> vertex, IOReturn status)
{
    auto refuseHolds = symbol<decltype(&piano_phase3_host_refuse_display_holds)>("piano_phase3_host_refuse_display_holds");
    auto holdRequests = symbol<decltype(&piano_phase3_host_display_hold_requests)>("piano_phase3_host_display_hold_requests");
    auto shownRequests = symbol<decltype(&piano_phase3_host_shown_surface_requests)>("piano_phase3_host_shown_surface_requests");
    const bool process = status == kIOReturnNotPrivileged;   // either request asks whether this process may
    refuseHolds(status);
    const unsigned requests = holdRequests() + (process ? shownRequests() : 0);
    for (unsigned i = 0; i < 3; ++i) {
        const auto pause = std::make_shared<HostEncodeGate>();
        auto holder = pauseHostEncodeWorker(device, *pause);
        const unsigned renders = readStats().renders;
        auto frame = [queue commandBuffer];
        dm42Fixture::encodeDrawPass(frame, target, pipeline, vertex, i);
        auto returned = dispatch_semaphore_create(0);
        __block BOOL accepted = NO;
        __block unsigned atReturn = 0;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            accepted = submitToFIFO(frame);
            atReturn = readStats().renders;
            dispatch_semaphore_signal(returned);
        });
        const bool early = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC)) == 0;
        dispatch_semaphore_signal(pause->release);
        require(!early, "dm196 a submit without a hold returned before its frame was in the ring");
        require(dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 && accepted &&
                    atReturn == renders + 1, "dm196 the submit returns once its frame is in the ring");
        withinTwoSeconds(^{
            [holder waitUntilCompleted];
            [frame waitUntilCompleted];
        });
        require(frame.status == MTLCommandBufferStatusCompleted && !frame.error, "dm196 frame completes");
    }
    refuseHolds(kIOReturnSuccess);
    return holdRequests() + (process ? shownRequests() : 0) - requests;
}

static void dm196(id<MTLDevice> device, char** argv)
{
    auto graphics = library(device, argv[2]);
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    const PixelSurface surface(64, 64, false);
    auto target = dm42Fixture::wrapSurface(device, surface.surface, 64, 64);
    require(pipeline && vertex && queue && target, "dm196 setup");
    dm42Fixture::turnedOver(surface.surface);
    const auto submit = [&](IOReturn status) {
        return submitWithRefusedHolds(device, queue, target, pipeline, vertex, status);
    };
    const unsigned full = submit(kIOReturnNoResources), notReady = submit(kIOReturnNotReady);
    const unsigned refused = submit(kIOReturnNotPrivileged), later = submit(kIOReturnNotPrivileged);
    printf("dm-196: hold requests of 3 submits: no resources=%u not ready=%u not privileged=%u then=%u\n",
           full, notReady, refused, later);
    require(full == 3 && notReady == 3, "dm196 a refusal that can change is asked again at every submit");
    require(refused == 1 && later == 0, "dm196 the process stops asking after NotPrivileged");
}

// dm-197 (W-220). One submit with the encode worker stopped, and a reader that locks `read` the moment the submit returned, as the
// process a screenshot is handed to does. `submitted` is committed before all of `committed` and is in the ring by then.
struct SubmitResult {
    bool early;            // returned before the worker could issue anything
    unsigned missing;      // pixels of `read` without the opaque alpha every draw leaves
    uint64_t holds;        // display holds taken
    unsigned holdRequests, shownRequests;
};
static SubmitResult submitWithStoppedWorker(id<MTLDevice> device, NSArray<id<MTLCommandBuffer>>* committed,
                                            id<MTLCommandBuffer> last, IOSurfaceRef read,
                                            id<MTLCommandBuffer> submitted = nil)
{
    auto holdStats = symbol<decltype(&piano_phase3_host_display_hold_stats)>("piano_phase3_host_display_hold_stats");
    auto holdRequests = symbol<decltype(&piano_phase3_host_display_hold_requests)>("piano_phase3_host_display_hold_requests");
    auto shownRequests = symbol<decltype(&piano_phase3_host_shown_surface_requests)>("piano_phase3_host_shown_surface_requests");
    DirectHostDisplayHolds before{}, after{};
    holdStats(&before);
    const unsigned holdsBefore = holdRequests(), shownBefore = shownRequests();
    auto pause = std::make_shared<HostEncodeGate>();
    auto holder = pauseHostEncodeWorker(device, *pause);
    [submitted commit];
    if (submitted) {
        // The worker stops again behind it, with the others already committed.
        const auto first = std::exchange(pause, std::make_shared<HostEncodeGate>());
        holder = [[device newCommandQueue] commandBuffer];
        encodeHostWorkerGate(holder, *pause);
        [holder commit];
        for (id<MTLCommandBuffer> buffer in committed)
            [buffer commit];
        dispatch_semaphore_signal(first->release);
        require(dispatch_semaphore_wait(pause->entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
                "dm197 the worker stops behind the submitted buffer");
        withinTwoSeconds(^{ [submitted waitUntilCompleted]; });
    } else {
        for (id<MTLCommandBuffer> buffer in committed)
            [buffer commit];
    }
    auto returned = dispatch_semaphore_create(0), checked = dispatch_semaphore_create(0);
    __block BOOL accepted = NO;
    __block unsigned missing = 0, holdsAsked = 0, shownAsked = 0;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        accepted = submitToFIFO(last);
        holdsAsked = holdRequests() - holdsBefore;   // the end of a hold is a request too, later
        shownAsked = shownRequests() - shownBefore;
        if (read) {
            IOSurfaceLock(read, kIOSurfaceLockReadOnly, nullptr);
            const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(read));
            for (size_t y = 0; y < IOSurfaceGetHeight(read); ++y)
                for (size_t x = 0; x < IOSurfaceGetWidth(read); ++x)
                    missing += base[y * IOSurfaceGetBytesPerRow(read) + x * 4 + 3] != 0xff;
            IOSurfaceUnlock(read, kIOSurfaceLockReadOnly, nullptr);
        }
        dispatch_semaphore_signal(returned);
        dispatch_semaphore_signal(checked);
    });
    const bool early = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) == 0;
    dispatch_semaphore_signal(pause->release);
    require(dispatch_semaphore_wait(checked, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0 && accepted,
            "dm197 the submit and its reader finish");
    withinTwoSeconds(^{
        [holder waitUntilCompleted];
        for (id<MTLCommandBuffer> buffer in committed)
            [buffer waitUntilCompleted];
        [last waitUntilCompleted];
    });
    require(last.status == MTLCommandBufferStatusCompleted && !last.error, "dm197 the buffer completes");
    holdStats(&after);
    return {early, missing, after.taken - before.taken, holdsAsked, shownAsked};
}

static void dm197(id<MTLDevice> device, char** argv)
{
    using dm42Fixture::encodeDrawPass;
    symbol<decltype(&piano_phase3_host_enable_display_holds)>("piano_phase3_host_enable_display_holds")();
    auto refuseHolds = symbol<decltype(&piano_phase3_host_refuse_display_holds)>("piano_phase3_host_refuse_display_holds");
    auto graphics = library(device, argv[2]);
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    constexpr unsigned kSize = 64;
    const PixelSurface screen(kSize, kSize, false), second(kSize, kSize, false);
    auto screenTarget = dm42Fixture::wrapSurface(device, screen.surface, kSize, kSize);
    auto secondTarget = dm42Fixture::wrapSurface(device, second.surface, kSize, kSize);
    auto opaque = [device newBufferWithLength:kSize * kSize * 4 options:shared];
    std::memset(opaque.contents, 0xff, opaque.length);
    require(pipeline && vertex && queue && opaque, "dm197 setup");
    unsigned step = 0;
    const auto draw = [&](id<MTLCommandBuffer> buffer, id<MTLTexture> target) {
        encodeDrawPass(buffer, target, pipeline, vertex, step++);
    };
    // Every pixel by a blit: the software GPU executes copies, so the reader sees whether they were made.
    const auto fill = [&](id<MTLCommandBuffer> buffer, id<MTLTexture> target) {
        auto blit = [buffer blitCommandEncoder];
        [blit copyFromBuffer:opaque sourceOffset:0 sourceBytesPerRow:kSize * 4 sourceBytesPerImage:kSize * kSize * 4
                  sourceSize:MTLSizeMake(kSize, kSize, 1) toTexture:target destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    };
    unsigned failures = 0;
    const auto expect = [&](const char* what, const SubmitResult& got, bool hold, unsigned shownRequests) {
        const bool ok = got.early == hold && got.holds == hold && (hold || got.missing == 0) &&
                        got.shownRequests == shownRequests;
        std::printf("dm197 %s: returned_early=%d holds=%llu missing_pixels=%u hold_requests=%u shown_requests=%u%s\n", what,
                    got.early, (unsigned long long)got.holds, got.missing, got.holdRequests, got.shownRequests, ok ? "" : " WRONG");
        failures += !ok;
    };

    if (argv[5] && std::string_view(argv[5]).ends_with("+real")) {
        // A kernel from before W-220 cannot tell a display surface: every frame waits, and it is asked once.
        symbol<decltype(&piano_phase3_host_knows_shown_surfaces)>("piano_phase3_host_knows_shown_surfaces")(false);
        dm42Fixture::turnedOver(screen.surface);
        for (unsigned i = 0; i < 3; ++i) {
            auto frame = [queue commandBuffer];
            draw(frame, screenTarget);
            expect("older kernel", submitWithStoppedWorker(device, @[], frame, nullptr), false, i == 0);
        }
        require(failures == 0, "dm197 an older kernel makes every frame wait");
        puts("dm-197: without shown surfaces in the kernel every submit waits for its submission");
        return;
    }

    using dm42Fixture::swapped;
    const auto endScanout = symbol<decltype(&piano_phase3_host_end_scanout)>("piano_phase3_host_end_scanout");
    const auto foreignWrite = symbol<decltype(&piano_phase3_host_foreign_write)>("piano_phase3_host_foreign_write");
    const auto clear = [&](const PixelSurface& surface) {
        IOSurfaceLock(surface.surface, 0, nullptr);
        std::memset(IOSurfaceGetBaseAddress(surface.surface), 0, IOSurfaceGetAllocSize(surface.surface));
        IOSurfaceUnlock(surface.surface, 0, nullptr);
    };
    // A frame of the desktop: drawn into a surface, handed over, swapped.
    const auto desktop = [&](const char* what, const PixelSurface& surface, id<MTLTexture> target, bool hold) {
        auto frame = [queue commandBuffer];
        draw(frame, target);
        expect(what, submitWithStoppedWorker(device, @[], frame, nullptr), hold, 1);
        swapped(surface.surface);
    };
    // A picture for another reader, who reads it the moment the submit returned.
    const auto picture = [&](const char* what, const PixelSurface& surface, id<MTLTexture> target, unsigned shownRequests = 1) {
        clear(surface);
        auto frame = [queue commandBuffer];
        fill(frame, target);
        expect(what, submitWithStoppedWorker(device, @[], frame, surface.surface), false, shownRequests);
    };

    for (unsigned i = 0; i < 2; ++i) {
        const PixelSurface fresh(kSize, kSize, false);
        auto target = dm42Fixture::wrapSurface(device, fresh.surface, kSize, kSize);
        picture("picture in a new surface", fresh, target);
    }
    // The desktop turns over two surfaces: the first frame into each waits, no swap has shown it; every later one has its hold.
    desktop("first frame into A", screen, screenTarget, false);
    desktop("first frame into B", second, secondTarget, false);
    for (unsigned i = 0; i < 4; ++i)
        desktop(i % 2 ? "frame into B" : "frame into A", i % 2 ? second : screen, i % 2 ? secondTarget : screenTarget, true);
    // Weather's desktop (measured): three flushes a frame and one swap.
    for (unsigned i = 0; i < 3; ++i) {
        auto flush = [queue commandBuffer];
        draw(flush, screenTarget);
        expect("one of three flushes", submitWithStoppedWorker(device, @[], flush, nullptr), true, 1);
    }
    swapped(screen.surface);
    // No IOSurface written at all: nobody else can read it, so the hold stays.
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:kSize height:kSize mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    auto offscreen = [device newTextureWithDescriptor:desc];
    {
        auto frame = [queue commandBuffer];
        draw(frame, offscreen);
        expect("private texture", submitWithStoppedWorker(device, @[], frame, nullptr), true, 0);
    }
    const PixelSurface capture(kSize, kSize, false);
    auto captureTarget = dm42Fixture::wrapSurface(device, capture.surface, kSize, kSize);
    // One buffer writes the display's surface and the picture, in either order. (A is on the screen.)
    for (bool captureFirst : {false, true}) {
        clear(capture);
        auto frame = [queue commandBuffer];
        if (captureFirst)
            fill(frame, captureTarget);
        draw(frame, secondTarget);
        if (!captureFirst)
            fill(frame, captureTarget);
        expect(captureFirst ? "mixed, picture first" : "mixed, picture last",
               submitWithStoppedWorker(device, @[], frame, capture.surface), false, 2);
    }
    // An earlier buffer draws the picture, the last one touches the display's surface alone: on the same queue, and on another one.
    auto otherQueue = [device newCommandQueue];
    for (id<MTLCommandQueue> writer in @[queue, otherQueue]) {
        clear(capture);
        auto drawn = [writer commandBuffer], last = [queue commandBuffer];
        fill(drawn, captureTarget);
        draw(last, secondTarget);
        expect(writer == queue ? "picture in an earlier buffer" : "picture in a buffer of another queue",
               submitWithStoppedWorker(device, @[drawn], last, capture.surface), false, 2);
    }
    // Another queue has two of them, and starts the second one only once the first is complete.
    {
        clear(capture);
        auto begin = [otherQueue commandBuffer], finish = [otherQueue commandBuffer], last = [queue commandBuffer];
        draw(begin, captureTarget);
        fill(finish, captureTarget);
        draw(last, secondTarget);
        expect("picture in two buffers of another queue", submitWithStoppedWorker(device, @[begin, finish], last, capture.surface),
               false, 2);
    }
    // Two earlier buffers write the picture and only the first is in the ring.
    {
        clear(capture);
        auto begin = [queue commandBuffer], finish = [queue commandBuffer], last = [queue commandBuffer];
        draw(begin, captureTarget);
        fill(finish, captureTarget);
        draw(last, secondTarget);
        expect("picture in two buffers", submitWithStoppedWorker(device, @[finish], last, capture.surface, begin), false, 2);
    }
    // Those buffers are in the ring now: the next frame has its hold again.
    desktop("frame after the pictures", second, secondTarget, true);
    // A buffer of another queue that waits for an event nobody has signalled is not waited for.
    {
        auto event = [device newSharedEvent];
        auto parked = [otherQueue commandBuffer], last = [queue commandBuffer];
        [parked encodeWaitForEvent:event value:1];
        fill(parked, captureTarget);
        [parked commit];
        draw(last, screenTarget);
        __block BOOL accepted = NO;
        withinTwoSeconds(^{ accepted = submitToFIFO(last); });
        require(accepted && parked.status < MTLCommandBufferStatusCompleted, "dm197 a parked writer does not stop the submit");
        event.signaledValue = 1;
        withinTwoSeconds(^{
            [parked waitUntilCompleted];
            [last waitUntilCompleted];
        });
        swapped(screen.surface);
    }
    // Two frames before the worker issues either. The second asks for its own surface alone: the first one's hold covers the first.
    const PixelSurface third(kSize, kSize, false);
    auto thirdTarget = dm42Fixture::wrapSurface(device, third.surface, kSize, kSize);
    desktop("first frame into C", third, thirdTarget, false);
    swapped(second.surface);
    swapped(screen.surface);
    swapped(third.surface);
    {
        auto one = [queue commandBuffer], two = [queue commandBuffer];
        draw(one, secondTarget);
        draw(two, screenTarget);
        auto holdStats = symbol<decltype(&piano_phase3_host_display_hold_stats)>("piano_phase3_host_display_hold_stats");
        auto shownRequests = symbol<decltype(&piano_phase3_host_shown_surface_requests)>("piano_phase3_host_shown_surface_requests");
        DirectHostDisplayHolds before{}, after{};
        holdStats(&before);
        const unsigned asked = shownRequests();
        const auto pause = std::make_shared<HostEncodeGate>();
        auto holder = pauseHostEncodeWorker(device, *pause);
        auto returned = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            submitToFIFO(one);
            submitToFIFO(two);
            dispatch_semaphore_signal(returned);
        });
        const bool early = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) == 0;
        holdStats(&after);
        const unsigned requests = shownRequests() - asked;
        dispatch_semaphore_signal(pause->release);
        withinTwoSeconds(^{
            [holder waitUntilCompleted];
            [one waitUntilCompleted];
            [two waitUntilCompleted];
        });
        const bool ok = early && after.taken - before.taken == 2 && requests == 2;
        std::printf("dm197 two frames in flight: returned_early=%d holds=%llu shown_requests=%u%s\n", early,
                    (unsigned long long)(after.taken - before.taken), requests, ok ? "" : " WRONG");
        failures += !ok;
        swapped(second.surface);
        swapped(screen.surface);
    }

    // A surface that was on the display becomes the target of a picture. It is still imported, and it is not the display's now.
    picture("picture in the surface on the screen", screen, screenTarget);
    // C is off the screen and written, B has had its turn since: what is drawn into C now is not the next frame.
    {
        auto drawn = [queue commandBuffer];
        fill(drawn, thirdTarget);
        [drawn commit];
        withinTwoSeconds(^{ [drawn waitUntilCompleted]; });
        desktop("frame into B, C written before", second, secondTarget, true);
        picture("picture in a surface written before", third, thirdTarget);
    }
    // Another process wrote A while it was off the screen.
    foreignWrite(IOSurfaceGetID(screen.surface));
    picture("picture in a surface another process wrote", screen, screenTarget);
    // The desktop goes on without C.
    for (unsigned i = 0; i < 5; ++i) {
        swapped(screen.surface);
        swapped(second.surface);
    }
    picture("picture in a surface that left the rotation", third, thirdTarget);
    desktop("frame into A", screen, screenTarget, true);
    // A mode change, or the display went off and on: each surface waits for its first swap again.
    endScanout(0);
    picture("picture after a mode change or a wake", second, secondTarget);
    desktop("first frame into A after it", screen, screenTarget, false);
    desktop("first frame into B after it", second, secondTarget, false);
    desktop("frame into A after it", screen, screenTarget, true);
    // The desktop moves to a new pair of surfaces: the old ones are not the display's from its first swap on.
    {
        const PixelSurface newer(kSize, kSize, false);
        auto newerTarget = dm42Fixture::wrapSurface(device, newer.surface, kSize, kSize);
        desktop("first frame into a new pool", newer, newerTarget, false);
        picture("picture in a surface of the old pool", second, secondTarget);
        swapped(third.surface);
        desktop("frame into the new pool", newer, newerTarget, true);
    }
    // The desktop and the cursor's layer in one frame.
    dm42Fixture::turnedOver(screen.surface);
    dm42Fixture::turnedOver(second.surface, 1);
    {
        auto frame = [queue commandBuffer];
        draw(frame, screenTarget);
        draw(frame, secondTarget);
        expect("desktop and cursor", submitWithStoppedWorker(device, @[], frame, nullptr), true, 2);
    }
    // The state ends with the import: the same IOSurface, let go and imported again, starts from nothing.
    {
        const auto hostStats = symbol<void (*)(DirectHostStats*)>("piano_phase3_host_stats");
        DirectHostStats before{};
        hostStats(&before);
        const PixelSurface again(kSize, kSize, false);
        for (unsigned i = 0; i < 2; ++i) {
            @autoreleasepool {
                auto target = dm42Fixture::wrapSurface(device, again.surface, kSize, kSize);
                if (i == 0)
                    dm42Fixture::turnedOver(again.surface);
                @autoreleasepool {
                    auto frame = [queue commandBuffer];
                    draw(frame, target);
                    expect(i ? "imported again" : "imported and shown", submitWithStoppedWorker(device, @[], frame, nullptr),
                           i == 0, 1);
                }
            }
            DirectHostStats stats{};
            for (unsigned tries = 0; tries < 200; ++tries) {
                hostStats(&stats);
                if (stats.liveImports <= before.liveImports)
                    break;
                usleep(5000);
            }
            require(stats.liveImports <= before.liveImports, "dm197 the import ends with its texture");
        }
    }
    // A process that is not WindowServer: one privileged request in its life, whichever it is, and every submit waits.
    refuseHolds(kIOReturnNotPrivileged);
    for (unsigned i = 0; i < 3; ++i) {
        clear(capture);
        auto frame = [queue commandBuffer];
        fill(frame, captureTarget);
        const auto got = submitWithStoppedWorker(device, @[], frame, capture.surface);
        expect("client", got, false, i == 0);
        failures += got.holdRequests != 0;
    }
    {
        auto frame = [queue commandBuffer];
        draw(frame, offscreen);
        const auto got = submitWithStoppedWorker(device, @[], frame, nullptr);
        expect("client, private texture", got, false, 0);
        failures += got.holdRequests != 0;
    }
    refuseHolds(kIOReturnSuccess);
    require(failures == 0, "dm197 a hold only for what the display reads next, a wait for every other surface");
    puts("dm-197: a picture for another reader waits for its submission, display frames keep their hold");
}

// dm-204: the ways the Apple1 / Apple2 rows add to write a surface, each as the only writer of a command buffer whose
// submit a reader waits behind. The hold is refused, and the surface asked for, only if the recording knows the write.
static void dm204(id<MTLDevice> device, char** argv)
{
    symbol<decltype(&piano_phase3_host_enable_display_holds)>("piano_phase3_host_enable_display_holds")();
    constexpr unsigned kSize = 64;
    NSError* error = nil;
    auto kernels = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        kernel void direct(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(1, p); }
        struct Table { texture2d<float, access::write> t [[id(0)]]; };
        kernel void table(device const Table& a [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { a.t.write(1, p); }
        kernel void buffer(device uint* v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] = ~0u; }
    )" options:nil error:&error];
    require(kernels, error.localizedDescription.UTF8String ?: "dm204 kernels");
    const auto kernel = [&](NSString* name) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [kernels newFunctionWithName:name];
        desc.supportIndirectCommandBuffers = YES;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm204 kernel");
        return state;
    };
    auto direct = kernel(@"direct"), table = kernel(@"table"), words = kernel(@"buffer");
    auto graphics = library(device, argv[2]);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];

    const auto wrap = [&](const PixelSurface& surface, MTLPixelFormat format) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:kSize height:kSize mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        auto texture = [device newTextureWithDescriptor:desc iosurface:surface.surface plane:0];
        require(texture, "dm204 surface texture");
        return texture;
    };
    const auto dispatches = [&](bool inheritBuffers, id<MTLComputePipelineState> state, id<MTLBuffer> argument) {
        auto* desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        desc.inheritPipelineState = NO;
        desc.inheritBuffers = inheritBuffers;
        desc.maxKernelBufferBindCount = inheritBuffers ? 0 : 1;
        auto icb = [device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:1 options:shared];
        auto command = [icb indirectComputeCommandAtIndex:0];
        [command setComputePipelineState:state];
        if (argument)
            [command setKernelBuffer:argument offset:0 atIndex:0];
        [command concurrentDispatchThreadgroups:MTLSizeMake(kSize, kSize, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        return icb;
    };

    unsigned failures = 0;
    const auto waits = [&](const char* what, void (^encode)(id<MTLCommandBuffer>)) {
        auto frame = [queue commandBuffer];
        encode(frame);
        const auto got = submitWithStoppedWorker(device, @[], frame, nullptr);
        const bool ok = !got.early && !got.holds && got.shownRequests == 1;
        std::printf("dm204 %s: returned_early=%d holds=%llu shown_requests=%u%s\n", what, got.early,
                    (unsigned long long)got.holds, got.shownRequests, ok ? "" : " WRONG");
        failures += !ok;
    };

    // BGRA8, and an extended-range format, whose surface only the encode of its companion image writes.
    for (const auto format : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGR10_XR}) {
        const bool extended = format != MTLPixelFormatBGRA8Unorm;
        const PixelSurface surface(kSize, kSize, extended ? 'w30r' : present::kFourccBgra8, 4);
        auto target = wrap(surface, format);
        waits(extended ? "kernel, extended range" : "kernel", ^(id<MTLCommandBuffer> frame) {
            auto encoder = [frame computeCommandEncoder];
            [encoder setComputePipelineState:direct];
            [encoder setTexture:target atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(kSize, kSize, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
        });
        waits(extended ? "indirect dispatch, bound texture, extended range" : "indirect dispatch, bound texture", ^(id<MTLCommandBuffer> frame) {
            auto encoder = [frame computeCommandEncoder];
            [encoder setTexture:target atIndex:0];
            [encoder executeCommandsInBuffer:dispatches(false, direct, nil) withRange:NSMakeRange(0, 1)];
            [encoder endEncoding];
        });
        waits(extended ? "indirect dispatch, declared texture, extended range" : "indirect dispatch, declared texture", ^(id<MTLCommandBuffer> frame) {
            auto arguments = [[kernels newFunctionWithName:@"table"] newArgumentEncoderWithBufferIndex:0];
            auto data = [device newBufferWithLength:arguments.encodedLength options:shared];
            [arguments setArgumentBuffer:data offset:0];
            [arguments setTexture:target atIndex:0];
            auto encoder = [frame computeCommandEncoder];
            [encoder useResource:target usage:MTLResourceUsageWrite];
            [encoder useResource:data usage:MTLResourceUsageRead];
            [encoder executeCommandsInBuffer:dispatches(false, table, data) withRange:NSMakeRange(0, 1)];
            [encoder endEncoding];
        });
        auto pipeline = [&] {
            auto* desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [graphics newFunctionWithName:@"dual_source_vs"];
            desc.fragmentFunction = [graphics newFunctionWithName:@"dual_source_first_fs"];
            desc.colorAttachments[0].pixelFormat = format;
            desc.supportIndirectCommandBuffers = YES;
            auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
            require(state, error.localizedDescription.UTF8String ?: "dm204 render pipeline");
            return state;
        }();
        waits(extended ? "indirect draw, extended range" : "indirect draw", ^(id<MTLCommandBuffer> frame) {
            auto* desc = [MTLIndirectCommandBufferDescriptor new];
            desc.commandTypes = MTLIndirectCommandTypeDraw;
            desc.inheritPipelineState = YES;
            desc.inheritBuffers = YES;
            auto icb = [device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:1 options:shared];
            [[icb indirectRenderCommandAtIndex:0] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3
                                                   instanceCount:1 baseInstance:0];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [frame renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:pipeline];
            [encoder setVertexBuffer:vertex offset:0 atIndex:0];
            [encoder setFragmentBuffer:vertex offset:0 atIndex:0];
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
            [encoder endEncoding];
        });
    }
    // A buffer over a surface that the commands inherit from the encoder.
    {
        const PixelSurface surface(kSize, kSize, false);
        id<MTLBuffer> target = ((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(device, sel_registerName("newBufferWithIOSurface:"),
                                                                            surface.surface);
        require(target, "dm204 surface buffer");
        waits("indirect dispatch, inherited buffer", ^(id<MTLCommandBuffer> frame) {
            auto encoder = [frame computeCommandEncoder];
            [encoder setBuffer:target offset:0 atIndex:0];
            [encoder executeCommandsInBuffer:dispatches(true, words, nil) withRange:NSMakeRange(0, 1)];
            [encoder endEncoding];
        });
    }
    require(failures == 0, "dm204 every write is known when the buffer commits");
    puts("dm-204: a submit waits for surfaces that indirect commands and companion images write");
}

static void dm42(id<MTLDevice> device, char** argv)
{
    auto graphics = library(device, argv[2]);
    auto generic = library(device, argv[4]);
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vtx = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];
    require(pipeline && vtx && queue, "dm42 setup");

    dm42Fixture::testRenderSurfaceWaitUntilScheduled(device, queue, pipeline, vtx);
    dm42Fixture::testBlitSurfaceWaitUntilScheduled(device, queue);
    dm42Fixture::testComputeSurfaceWaitUntilScheduled(device, queue, generic);
    dm42Fixture::testPresentDrawableWaitUntilScheduled(device, queue, pipeline, vtx);
    dm42Fixture::testHandlersAndCompletionNonBlocking(device, queue, pipeline, vtx);
    dm42Fixture::testExternallyGatedSurfaceDoesNotDeadlock(device, queue, pipeline, vtx);
    dm42Fixture::testFailedPromiseRuntimeParkDoesNotDeadlock(device, pipeline, vtx);
    dm42Fixture::testFailingSurfaceBufferWakesScheduled(device, queue);
    testDisplayHoldSubmission(device, queue, pipeline, vtx);
    puts("dm-42: IOSurface waitUntilScheduled waits for PianoA830 submission without stalling gated/parked/handler paths");
}
