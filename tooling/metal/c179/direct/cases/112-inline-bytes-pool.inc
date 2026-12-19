/* SPDX-License-Identifier: MIT */
// dm-112: the render encoder's inline copies (setVertexBytes:, setFragmentBytes:) come from the device's standing
// slabs, not from a kernel buffer object of their own.
//
// pad1, 2026-12-19 12:41, Weather with a static window (sample in live-1219-appsgrid-weather): each copy was one
// buffer object, made on the render thread with BoAlloc, BoMap, BoCpuMap and the CPU map (44 % of the thread) and
// released on the Direct worker with the CPU unmap, BoCpuUnmap and BoFree (43 % of the worker). The fake kernel counts
// its BO maps, so the churn is measured here. Without the slabs (PIANO_DIRECT_INLINE_POOL=0) a burst of 792 copies maps
// 792 BOs and the passes' own; from the slabs it maps the passes' own only.

namespace inlineBytes {

constexpr unsigned kBuffers = 12, kPassesPerBuffer = 2, kDrawsPerPass = 16;
constexpr unsigned kPasses = kBuffers * kPassesPerBuffer;
constexpr unsigned kDraws = kPasses * kDrawsPerPass;
constexpr unsigned kCopies = 2 * kDraws + kPasses;   // two a draw, and the three vertices of each pass
// The engine's own BOs for a pass (its command streams, uploads and visibility storage) are a handful; dm-38 counts
// the same for indexed draws.
constexpr unsigned kPassBudget = 6;

std::array<float, 4> fill(unsigned base)
{
    return {float(base % 251) / 256.f, float((base + 1) % 241) / 128.f,
            float((base + 2) % 239) / 64.f, float((base + 3) % 233) / 32.f};
}

MTLRenderPassDescriptor* makePass(id<MTLTexture> target)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
    return pass;
}

} // namespace inlineBytes

static void dm112(id<MTLDevice> device, char** argv)
{
    using namespace inlineBytes;
    auto shaders = library(device, argv[2]);
    // quad_vs takes its three vertices from buffer 0 and reads buffer 1; textured_fs reads buffer 4. All three are
    // declared slots, so the engine records a view of every copy until its submissions retire.
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm112 pipeline/queue creation");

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
    require(texture && sampler && target, "dm112 texture, sampler and target");

    // The mock compares what each submission's draws read with the same bytes at retirement.
    const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
    const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
    capture(true);
    violations(nullptr, 0, true);

    const auto begin = [&](id<MTLCommandBuffer> commands) {
        auto* encoder = [commands renderCommandEncoderWithDescriptor:makePass(target)];
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
        return encoder;
    };
    const auto encode = [&](id<MTLCommandBuffer> commands, unsigned seed, unsigned draws) {
        auto* encoder = begin(commands);
        for (unsigned d = 0; d < draws; ++d) {
            const std::array<float, 4> offset = fill(seed * 131u + d * 17u), tint = fill(seed * 7u + d * 5u);
            [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding];
    };
    const auto burst = [&](unsigned buffers, unsigned passes) {
        for (unsigned b = 0; b < buffers; ++b) {
            @autoreleasepool {
                auto commands = [queue commandBuffer];
                for (unsigned p = 0; p < passes; ++p)
                    encode(commands, 100 * b + p + 1, kDrawsPerPass);
                finish(commands);
            }
        }
    };
    char reason[320];

    // 1. Warm up: the pipeline, the engine's own pools, and the first slab.
    burst(1, 1);

    // 2. A burst shaped as Weather's frames: 12 command buffers, 2 passes each, 16 draws a pass, two copies a draw and one a
    //    pass. A copy in a buffer object of its own is one kernel BO map each.
    const auto before = readStats();
    burst(kBuffers, kPassesPerBuffer);
    const auto after = readStats();
    const unsigned deltaMaps = after.boMaps - before.boMaps;
    require(after.draws - before.draws == kDraws, "dm112 the burst's draws did not all reach the engine");
    std::snprintf(reason, sizeof(reason),
                  "dm112 %u inline copies in %u passes mapped %u kernel BOs: one buffer object per copy (the passes' own are at most %u)",
                  kCopies, kPasses, deltaMaps, kPasses * kPassBudget);
    require(deltaMaps <= kPasses * kPassBudget, reason);

    // 3. Once a slab stands, a copy makes no buffer object.
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        auto* encoder = begin(commands);
        const auto before = readStats().liveBOs;
        const std::array<float, 4> offset = fill(9001), tint = fill(9002);
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
        const auto after = readStats().liveBOs;
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
        std::snprintf(reason, sizeof(reason), "dm112 two inline copies made %u kernel buffer objects",
                      unsigned(after - before));
        require(after == before, reason);
    }

    // 4. Eight command buffers are encoded and committed while the worker is still running the ones before, half of them
    //    retaining nothing. Ranges come back on the worker as earlier buffers retire while the thread takes new ones: each
    //    buffer's copies must be as it wrote them when its own submissions retire (step 6 reads the verdicts).
    std::array<id<MTLCommandBuffer>, 8> inFlight;
    const auto beforeMany = readStats();
    for (unsigned b = 0; b < inFlight.size(); ++b) {
        inFlight[b] = b % 2 ? [queue commandBufferWithUnretainedReferences] : [queue commandBuffer];
        encode(inFlight[b], 7000 + b, kDrawsPerPass);
        encode(inFlight[b], 7100 + b, kDrawsPerPass);
        [inFlight[b] commit];
    }
    for (auto commands : inFlight) {
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted,
                commands.error.localizedDescription.UTF8String ?: "dm112 a committed command buffer did not complete");
    }
    const auto afterMany = readStats();
    std::snprintf(reason, sizeof(reason),
                  "dm112 eight command buffers in flight: %u of %u draws reached the engine, %u kernel BO maps for %u passes",
                  unsigned(afterMany.draws - beforeMany.draws), 8u * 2u * kDrawsPerPass,
                  unsigned(afterMany.boMaps - beforeMany.boMaps), 8u * 2u);
    require(afterMany.draws - beforeMany.draws == 8u * 2u * kDrawsPerPass &&
                afterMany.boMaps - beforeMany.boMaps <= 8u * 2u * kPassBudget, reason);

    // 5. The largest slab range (64 KiB) is the pool's. A copy twice that size is a buffer of its own, as every copy was,
    //    and the slabs serve on.
    const std::array<float, 4> tint = fill(9003);
    std::vector<std::byte> largest(64u << 10), oversized(128u << 10);
    for (auto* copy : {&largest, &oversized}) {
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto* encoder = begin(commands);
            const auto before = readStats().liveBOs;
            [encoder setVertexBytes:copy->data() length:copy->size() atIndex:1];
            const auto after = readStats().liveBOs;
            [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            finish(commands);
            std::snprintf(reason, sizeof(reason), "dm112 an inline copy of %zu bytes made %u kernel buffer objects",
                          copy->size(), unsigned(after - before));
            require(after == before + unsigned(copy == &oversized), reason);
        }
    }
    const auto beforeMore = readStats();
    burst(2, kPassesPerBuffer);
    const auto afterMore = readStats();
    std::snprintf(reason, sizeof(reason),
                  "dm112 after an oversized copy: %u of %u draws reached the engine, %u kernel BO maps for %u passes",
                  unsigned(afterMore.draws - beforeMore.draws), 2 * kPassesPerBuffer * kDrawsPerPass, unsigned(afterMore.boMaps - beforeMore.boMaps),
                  2 * kPassesPerBuffer);
    require(afterMore.draws - beforeMore.draws == 2 * kPassesPerBuffer * kDrawsPerPass &&
                afterMore.boMaps - beforeMore.boMaps <= 2 * kPassesPerBuffer * kPassBudget, reason);

    // 5. An encoder that fails after a copy took a range fails as before, and the slabs serve the next.
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        auto* encoder = begin(commands);
        const std::array<float, 4> offset = fill(8201);
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentBytes:nullptr length:sizeof(offset) atIndex:4];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, "dm112 a copy without bytes did not fail its encoder");
    }
    const auto beforeRecover = readStats();
    burst(2, kPassesPerBuffer);
    const auto afterRecover = readStats();
    std::snprintf(reason, sizeof(reason),
                  "dm112 after a failed encoder: %u of %u draws reached the engine, %u kernel BO maps for %u passes",
                  unsigned(afterRecover.draws - beforeRecover.draws), 2 * kPassesPerBuffer * kDrawsPerPass,
                  unsigned(afterRecover.boMaps - beforeRecover.boMaps), 2 * kPassesPerBuffer);
    require(afterRecover.draws - beforeRecover.draws == 2 * kPassesPerBuffer * kDrawsPerPass &&
                afterRecover.boMaps - beforeRecover.boMaps <= 2 * kPassesPerBuffer * kPassBudget, reason);

    // 6. Every submission retired with each byte its draws read as it was at submit.
    DirectHostViolation violation;
    const auto count = violations(&violation, 1, false);
    std::snprintf(reason, sizeof(reason), "dm112 %zu retire verdict(s); first: fence %u %s %s %s", size_t(count),
                  violation.fence, violation.kind, violation.reason, violation.detail);
    capture(false);
    require(count == 0, reason);
    printf("dm-112: inline bytes pool OK (%u copies in %u passes -> %u kernel BO maps; eight buffers in flight, oversize and failed encoder as before)\n",
           kCopies, kPasses, deltaMaps);
}
