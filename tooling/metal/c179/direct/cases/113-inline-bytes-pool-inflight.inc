/* SPDX-License-Identifier: MIT */
// dm-113: two command buffers whose inline copies (setBytes:...) are alive at once get different ranges, and each
// retires with its bytes as they were at submit.
//
// A range returns to its slab with the last view of the copy on it, which the engine holds until the submission that
// reads it retires. With the first command buffer's fence held by the fake kernel (+hold), the second encodes and commits
// while the first is in flight: the mock snapshots what each submission's draws read and compares it at retirement, so a
// range handed out a second time too early is a verdict here. The hold lets the first fence through once released.
// In the plain mode nothing is held and the case says the overlap was not exercised.
// Default mode: +hold.
// DM_DEFAULT_MODES: +hold

static void dm113(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    // quad_vs takes its vertices from buffer 0 and reads buffer 1; textured_fs reads buffer 4: declared slots, so the
    // engine records a view of every copy.
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm113 pipeline/queue creation");
    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:4 height:4 mipmapped:NO];
    texDesc.storageMode = MTLStorageModeShared;
    auto texture = [device newTextureWithDescriptor:texDesc];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:64 height:64 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    require(texture && sampler && target, "dm113 texture, sampler and target");

    const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
    const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
    const auto held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    capture(true);
    violations(nullptr, 0, true);

    constexpr unsigned draws = 24;
    const auto encode = [&](id<MTLCommandBuffer> commands, unsigned seed) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto* encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
        for (unsigned d = 0; d < draws; ++d) {
            std::array<float, 4> offset{}, tint{};
            for (unsigned i = 0; i < 4; ++i) {
                offset[i] = float(seed * 97u + d * 13u + i) / 512.f;
                tint[i] = float(seed * 31u + d * 7u + i) / 256.f;
            }
            [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding];
    };

    // 1. The first command buffer goes in flight. With its fence held (+hold, this case's own mode) it stays there; in
    //    the plain mode the fake kernel completes it at once, and there is nothing to overlap.
    id<MTLCommandBuffer> first = [queue commandBuffer];
    encode(first, 1);
    [first commit];
    const bool inFlight = held();
    require(!inFlight || first.status == MTLCommandBufferStatusScheduled ||
                first.status == MTLCommandBufferStatusCommitted,
            "dm113 the first command buffer completed while its fence was held");

    // 2. The second encodes other bytes while the first is in flight, and commits behind it. No copy is a buffer object.
    const auto before = readStats().liveBOs;
    id<MTLCommandBuffer> second = [queue commandBuffer];
    encode(second, 2);
    const auto after = readStats().liveBOs;
    [second commit];
    require(after == before, "dm113 an inline copy made a kernel buffer object");

    // 3. In order: the first retires with the second's bytes already written elsewhere, then the second runs and retires.
    //    (A release lets every later fence through: the first is the one that was held.)
    if (inFlight)
        release();
    [first waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted,
            first.error.localizedDescription.UTF8String ?: "dm113 the first command buffer did not complete");
    [second waitUntilCompleted];
    require(second.status == MTLCommandBufferStatusCompleted,
            second.error.localizedDescription.UTF8String ?: "dm113 the second command buffer did not complete");

    // 4. Both retired with every byte their draws read as it was at submit.
    char reason[320];
    DirectHostViolation violation;
    const auto count = violations(&violation, 1, false);
    std::snprintf(reason, sizeof(reason), "dm113 %zu retire verdict(s); first: fence %u %s %s %s", size_t(count),
                  violation.fence, violation.kind, violation.reason, violation.detail);
    capture(false);
    require(count == 0, reason);
    printf("dm-113: inline bytes pool in flight %s (%u draws in two command buffers, %zu retire verdicts)\n",
           inFlight ? "OK" : "not exercised: no held fence (this case's own mode is +hold)", 2 * draws, size_t(count));
}
