/* SPDX-License-Identifier: MIT */
// dm-125: a CPU fill of an index buffer recorded after an indexed draw that reads it waits for that draw.
//
// Indexed draws read the application's index buffer directly (the Maps pass merge line); a pattern fill
// (fillBuffer:range:pattern4: with bytes that differ) writes on the CPU from the command buffer's worker. In one
// command buffer the draw comes first, so the fill must wait until the GPU has read the indices: DirectBlit's fill
// drains the engine before it writes. With the fence held by the fake kernel (+hold) the draw stays in flight while
// the fill task runs; the mock snapshots the index range the submission reads and compares it at retirement, so a
// fill that does not wait is a verdict here. In the plain mode nothing is held and the case says so.
// Default mode: +hold.
// DM_DEFAULT_MODES: +hold

static void dm125(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm125 pipeline/queue creation");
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
    require(target && vertex && index, "dm125 target, vertex and index buffers");

    const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
    const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    capture(true);
    violations(nullptr, 0, true);

    // 1. One command buffer: an indexed draw reads the index buffer, then a blit fills that buffer on the CPU.
    constexpr uint32_t pattern = 0x00020001u; // indices 1, 2: in range, and not the bytes the draw read
    auto commands = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:vertex offset:0 atIndex:0];
    [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:triangles.size() / 3 * 3
                         indexType:MTLIndexTypeUInt16 indexBuffer:index indexBufferOffset:0];
    [encoder endEncoding];
    auto blit = [commands blitCommandEncoder];
    ((void (*)(id, SEL, id, NSRange, uint32_t))objc_msgSend)(blit, sel_registerName("fillBuffer:range:pattern4:"),
                                                             index, NSMakeRange(0, sizeof(triangles)), pattern);
    [blit endEncoding];
    [commands commit];

    // 2. With the draw's fence held, the fill waits for it; a release lets it through.
    const bool inFlight = held();
    if (inFlight)
        release();
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted,
            commands.error.localizedDescription.UTF8String ?: "dm125 the command buffer did not complete");

    // 3. The draw retired with the indices it read as they were at submit, and the fill landed afterwards.
    char reason[320];
    DirectHostViolation violation;
    const auto count = violations(&violation, 1, false);
    std::snprintf(reason, sizeof(reason), "dm125 %zu retire verdict(s); first: fence %u %s %s %s", size_t(count),
                  violation.fence, violation.kind, violation.reason, violation.detail);
    capture(false);
    require(count == 0, reason);
    const auto* filled = static_cast<const uint32_t*>(index.contents);
    for (size_t i = 0; i < sizeof(triangles) / 4; ++i)
        require(filled[i] == pattern, "dm125 the fill wrote its pattern after the draw");
    printf("dm-125: fill after indexed draw %s (%zu retire verdicts)\n",
           inFlight ? "OK" : "not exercised: no held fence (this case's own mode is +hold)", size_t(count));
}
