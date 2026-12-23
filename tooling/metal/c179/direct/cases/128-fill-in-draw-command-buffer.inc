/* SPDX-License-Identifier: MIT */
// dm-128: a CPU fill of an index buffer in the same command buffer as an indexed draw that reads it waits for that draw.
//
// dm-125 with the fill from a blit encoder after the draw's render encoder in ONE command buffer: no command buffer
// boundary orders the two, only the worker's drain of the pending render work before every CPU task (runTasksFrom,
// DirectDrainWhy::task). The fake kernel holds the draw's fence (+hold; once per process, so this is its own case)
// and for as long as it is held the index buffer must keep the draw's indices.
// Default mode: +hold.
// DM_DEFAULT_MODES: +hold

static void dm128(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm128 pipeline/queue creation");
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:64 height:64 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    std::array<uint16_t, 64> triangles{};
    for (size_t i = 0; i < triangles.size(); ++i)
        triangles[i] = uint16_t(i % 3);
    auto index = [device newBufferWithBytes:triangles.data() length:sizeof(triangles) options:shared];
    require(target && vertex && index, "dm128 target, vertex and index buffers");

    const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
    const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    capture(true);
    violations(nullptr, 0, true);

    // 1. The command buffer's indexed draw reads the index buffer; its next encoder fills that buffer on the CPU.
    constexpr uint32_t pattern = 0x00020001u; // indices 1, 2: in range, and not the bytes the draw read
    auto draw = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [draw renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:triangles.size() / 3 * 3
                         indexType:MTLIndexTypeUInt16 indexBuffer:index indexBufferOffset:0];
    [encoder endEncoding];
    auto fill = draw;
    auto blit = [fill blitCommandEncoder];
    ((void (*)(id, SEL, id, NSRange, uint32_t))objc_msgSend)(blit, sel_registerName("fillBuffer:range:pattern4:"),
                                                             index, NSMakeRange(0, sizeof(triangles)), pattern);
    [blit endEncoding];
    [fill commit];

    // 2. With the draw's fence held, the fill waits for it: during the hold the index buffer keeps the bytes the
    //    draw reads (checked for one second). A fill that does not wait lands in that time, whether the draw was
    //    submitted before it (the mock's retire verdict below names that too) or after it (the draw would read the
    //    fill). A release lets the draw, then the fill, through.
    const bool inFlight = held();
    bool unchanged = true;
    if (inFlight) {
        // One second of wall time, well inside the fake kernel's five-second hold limit even on a loaded host.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (unchanged && std::chrono::steady_clock::now() < until) {
            unchanged = std::memcmp(index.contents, triangles.data(), sizeof(triangles)) == 0;
            if (unchanged)
                usleep(5000);
        }
        release();
    }
    require(unchanged, "dm128 the fill wrote the index buffer while the draw that reads it was held in flight");
    for (id<MTLCommandBuffer> commands in @[ draw ]) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted,
                commands.error.localizedDescription.UTF8String ?: "dm128 a command buffer did not complete");
    }

    // 3. The draw retired with the indices it read as they were at submit, and the fill landed afterwards.
    char reason[320];
    DirectHostViolation violation;
    const auto count = violations(&violation, 1, false);
    std::snprintf(reason, sizeof(reason), "dm128 %zu retire verdict(s); first: fence %u %s %s %s", size_t(count),
                  violation.fence, violation.kind, violation.reason, violation.detail);
    capture(false);
    require(count == 0, reason);
    const auto* filled = static_cast<const uint32_t*>(index.contents);
    for (size_t i = 0; i < sizeof(triangles) / 4; ++i)
        require(filled[i] == pattern, "dm128 the fill wrote its pattern after the draw");
    printf("dm-128: fill after indexed draw in its command buffer %s (%zu retire verdicts)\n",
           inFlight ? "OK" : "not exercised: no held fence (this case's own mode is +hold)", size_t(count));
}
