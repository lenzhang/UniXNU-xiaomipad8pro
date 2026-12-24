/* SPDX-License-Identifier: MIT */
// dm-184: a CPU upload into a texture that the second encoder of a merged render pass samples, made while that
// pass is in flight (W-023 with the dm-126 pass merge).
//
// Two render encoders on one target with nothing between them reach the GPU as one pass; only the second samples
// `sampled`. The fake kernel holds the merged pass's fence (+hold), and during the hold the client replaces the
// texture's contents. The upload must see the texture busy through the continued encoder's read: it returns
// without waiting for the held fence, queues its staged 2D copy after the pass (one copy job), and the pass retires
// with the texels it read at submit (no retire verdict from the mock's range capture). A tracking gap shows as a
// CPU write under the in-flight pass (no copy job, a verdict), or as a wait for the held fence. The texture is
// linear: a UBWC upload stages whether or not the texture is busy.
// Default mode: +hold.
// DM_DEFAULT_MODES: +hold

static void dm184(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto plain = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(plain && textured && queue, "dm184 pipelines and queue");
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:64 height:64 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    auto* sampledDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:32 height:8 mipmapped:NO];
    sampledDesc.storageMode = MTLStorageModeShared;
    sampledDesc.usage = MTLTextureUsageShaderRead;
    // Linear, not UBWC: a UBWC upload always stages, so only an uncompressed one tests the busy check.
    sampledDesc.allowGPUOptimizedContents = NO;
    auto sampled = [device newTextureWithDescriptor:sampledDesc];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    require(target && sampled && vertex && sampler, "dm184 resources");
    const auto region = MTLRegionMake2D(0, 0, 32, 8);
    std::vector<uint32_t> before(32 * 8), after(32 * 8);
    for (size_t i = 0; i < before.size(); ++i) {
        before[i] = 0xff000000u | uint32_t(i * 0x010203u);
        after[i] = 0xff000000u | uint32_t(~i * 0x030201u);
    }
    [sampled replaceRegion:region mipmapLevel:0 withBytes:before.data() bytesPerRow:32 * 4];

    const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
    const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    capture(true);
    violations(nullptr, 0, true);

    // 1. One command buffer, two encoders on `target`; the second continues the first and samples `sampled`.
    const auto stats = readStats();
    auto commands = [queue commandBuffer];
    const std::array<float, 4> offset{0, 0, 0, 0};
    for (unsigned i = 0; i < 2; ++i) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = i ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm184 render encoder");
        [encoder setRenderPipelineState:i ? textured : plain];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        if (i) {
            [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [encoder setFragmentTexture:sampled atIndex:0];
            [encoder setFragmentSamplerState:sampler atIndex:0];
        }
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    }
    [commands commit];

    // 2. With the merged pass's fence held, replace the sampled texels. The upload must not wait for the hold.
    const bool inFlight = held();
    auto uploaded = dispatch_semaphore_create(0);
    const auto blitsBefore = readStats().blits;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [sampled replaceRegion:region mipmapLevel:0 withBytes:after.data() bytesPerRow:32 * 4];
        dispatch_semaphore_signal(uploaded);
    });
    const bool returned = dispatch_semaphore_wait(uploaded, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0;
    if (inFlight)
        release();
    if (!returned)
        dispatch_semaphore_wait(uploaded, DISPATCH_TIME_FOREVER);
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted,
            commands.error.localizedDescription.UTF8String ?: "dm184 the command buffer did not complete");

    // 3. One GPU pass; the upload landed after it through a queued copy; the pass read the texels as at submit.
    std::vector<uint32_t> read(32 * 8);
    [sampled getBytes:read.data() bytesPerRow:32 * 4 fromRegion:region mipmapLevel:0];
    const auto now = readStats();
    char reason[320];
    DirectHostViolation violation;
    const auto count = violations(&violation, 1, false);
    std::snprintf(reason, sizeof(reason), "dm184 %zu retire verdict(s); first: fence %u %s %s %s", size_t(count),
                  violation.fence, violation.kind, violation.reason, violation.detail);
    capture(false);
    require(now.renders - stats.renders == 1, "dm184 the two encoders reach the GPU as one pass");
    require(read == after, "dm184 the upload made during the merged pass lands");
    if (inFlight) {
        require(returned, "dm184 the upload waited for the held merged pass");
        require(now.blits - blitsBefore == 1, "dm184 the upload into the busy texture is one queued copy job");
        require(count == 0, reason);
    }
    printf("dm-184: upload during a merged pass that samples the texture %s (%zu retire verdicts)\n",
           inFlight ? "queued after the pass" : "not exercised: no held fence (this case's own mode is +hold)",
           size_t(count));
}
