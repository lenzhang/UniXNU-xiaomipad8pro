/* SPDX-License-Identifier: MIT */
// dm-128: the driver's CPU cost on a draw-heavy replay, the measure that the always-on statistics
// (W-103, W-107) must not move. A frame is four render passes of 128 draws, each draw after a
// vertex offset and a small fragment constant, as the compositor's frames are; frames are encoded,
// committed and waited for one after another on one queue. It prints, per frame, the encoding
// thread's CPU from the first encoder to the commit's return, the whole process CPU from that point
// to the completed handler (the driver's worker and completion threads included) and the wall
// time. The process runs no other work. DM128_FRAMES sets the measured frames (default 24, after 4
// warm-up frames). The case also runs on a bundle without the statistics, so it uses only Metal.
#include <sys/resource.h>

static void dm128(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:256 height:192 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    // Two copies of the triangle: the draws alternate between them by offset.
    auto vertex = [device newBufferWithLength:2 * sizeof(vertices) options:shared];
    std::memcpy(vertex.contents, vertices.data(), sizeof(vertices));
    std::memcpy(static_cast<char*>(vertex.contents) + sizeof(vertices), vertices.data(), sizeof(vertices));
    require(pipeline && queue && target && vertex, "dm128 setup");
    constexpr unsigned kPasses = 4, kDraws = 128, kWarmup = 4;
    const char* framesText = getenv("DM128_FRAMES");
    const unsigned frames = framesText && atoi(framesText) > 0 ? unsigned(atoi(framesText)) : 24;
    const auto processCpuNs = [] {
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        return (uint64_t(usage.ru_utime.tv_sec) + uint64_t(usage.ru_stime.tv_sec)) * 1000000000ull +
               (uint64_t(usage.ru_utime.tv_usec) + uint64_t(usage.ru_stime.tv_usec)) * 1000ull;
    };
    std::vector<uint64_t> encodeNs, processNs, wallNs;
    for (unsigned frame = 0; frame < kWarmup + frames; ++frame) {
        @autoreleasepool {
            const uint64_t wall0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const uint64_t process0 = processCpuNs();
            const uint64_t thread0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            auto cb = [queue commandBuffer];
            for (unsigned pass = 0; pass < kPasses; ++pass) {
                auto* desc = [MTLRenderPassDescriptor renderPassDescriptor];
                desc.colorAttachments[0].texture = target;
                desc.colorAttachments[0].loadAction = pass ? MTLLoadActionLoad : MTLLoadActionClear;
                desc.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [cb renderCommandEncoderWithDescriptor:desc];
                require(enc != nil, "dm128 render encoder");
                [enc setRenderPipelineState:pipeline];
                [enc setVertexBuffer:vertex offset:0 atIndex:0];
                for (unsigned draw = 0; draw < kDraws; ++draw) {
                    const float tint[4] = {float(draw) / kDraws, 0, 0, 1};
                    [enc setVertexBufferOffset:draw % 2 ? 0 : sizeof(vertices) atIndex:0];
                    [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
                [enc endEncoding];
            }
            [cb commit];
            const uint64_t thread1 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            [cb waitUntilCompleted];
            const uint64_t process1 = processCpuNs();
            const uint64_t wall1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm128 frame completed");
            if (frame < kWarmup)
                continue;
            encodeNs.push_back(thread1 - thread0);
            processNs.push_back(process1 - process0);
            wallNs.push_back(wall1 - wall0);
        }
    }
    const auto median = [](std::vector<uint64_t> values) {
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    const auto total = [](const std::vector<uint64_t>& values) {
        uint64_t sum = 0;
        for (const auto value : values)
            sum += value;
        return sum;
    };
    const double draws = double(kPasses) * kDraws;
    printf("dm-128: frames=%u draws_per_frame=%u encode_ns_per_draw_p50=%.1f encode_us_per_frame_p50=%.1f "
           "process_cpu_us_per_frame_p50=%.1f process_cpu_us_per_frame_mean=%.1f wall_us_per_frame_p50=%.1f\n",
           frames, unsigned(draws), double(median(encodeNs)) / draws, double(median(encodeNs)) / 1e3,
           double(median(processNs)) / 1e3, double(total(processNs)) / 1e3 / frames, double(median(wallNs)) / 1e3);
}
