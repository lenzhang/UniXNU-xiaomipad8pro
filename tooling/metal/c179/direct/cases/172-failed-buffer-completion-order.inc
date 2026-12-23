/* SPDX-License-Identifier: MIT */
// dm-172: a command buffer that failed before it ran completes after the render work committed ahead of it.
//
// Completion follows commit order on a queue. Dawn advances its completed serial in each completed handler and, once
// the last submitted serial has completed, tears the device down; a handler arriving after that aborts the process
// (DAWN_CHECK in Queue::SubmitPendingCommandBuffer's completed handler). A render-only buffer can retire late from
// the render retirement FIFO while its fence is outstanding; a later buffer whose encoder failed (here: a blocked
// copy with a partial interior block, refused as on Metal) used to finish at once and run its handlers first.
// With the render fence held (+hold) the failed buffer's handler must not run, and after the release the handlers
// run render first.
// DM_DEFAULT_MODES: +hold

static void dm172(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm172 pipeline/queue creation");
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:64 height:64 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto* blockDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                         width:16 height:16 mipmapped:NO];
    blockDesc.storageMode = MTLStorageModeShared;
    auto blocks = [device newTextureWithDescriptor:blockDesc];
    auto sink = [device newBufferWithLength:4096 options:shared];
    require(target && vertex && blocks && sink, "dm172 resources");

    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");

    struct Order {
        std::mutex lock;
        std::vector<int> order;
        std::atomic<bool> failedDone{false};
    };
    // Blocks copy their captures: share one record with both handlers.
    auto state = std::make_shared<Order>();
    auto draw = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [draw renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [draw addCompletedHandler:^(id<MTLCommandBuffer>) {
        std::lock_guard guard(state->lock);
        state->order.push_back(1);
    }];
    [draw commit];

    auto failed = [queue commandBuffer];
    auto blit = [failed blitCommandEncoder];
    // A 1x4 region inside a 16-texel-wide BC1 mip is a partial interior block: refused at encode.
    [blit copyFromTexture:blocks sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(1, 4, 1) toBuffer:sink destinationOffset:0 destinationBytesPerRow:8
 destinationBytesPerImage:8];
    [blit endEncoding];
    [failed addCompletedHandler:^(id<MTLCommandBuffer>) {
        {
            std::lock_guard guard(state->lock);
            state->order.push_back(2);
        }
        state->failedDone = true;
    }];
    [failed commit];

    const bool inFlight = held();
    bool early = false;
    if (inFlight) {
        // While the draw's fence is held, the failed buffer behind it must not report completion.
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!early && std::chrono::steady_clock::now() < until) {
            early = state->failedDone.load();
            if (!early)
                usleep(5000);
        }
        release();
    }
    [draw waitUntilCompleted];
    [failed waitUntilCompleted];
    require(!early, "dm172 the failed command buffer completed while the render buffer ahead of it was in flight");
    require(draw.status == MTLCommandBufferStatusCompleted, "dm172 the render buffer completed");
    require(failed.status == MTLCommandBufferStatusError, "dm172 the partial interior block failed its buffer");
    // Handlers run on the callback queue after waitUntilCompleted can return: wait for both.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until) {
        {
            std::lock_guard guard(state->lock);
            if (state->order.size() == 2) break;
        }
        usleep(2000);
    }
    std::lock_guard guard(state->lock);
    const auto& order = state->order;
    require(order.size() == 2 && order[0] == 1 && order[1] == 2,
            "dm172 completed handlers ran out of commit order (failed buffer before the render ahead of it)");
    printf("dm-172: failed buffer completes after the render ahead of it %s\n",
           inFlight ? "OK" : "not exercised: no held fence (this case's own mode is +hold)");
}
