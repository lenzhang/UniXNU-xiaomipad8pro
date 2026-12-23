/* SPDX-License-Identifier: MIT */
// dm-173: a threadgroup may be as deep as it is wide. The device answers maxThreadsPerThreadgroup with the total on every
// axis (Apple GPUs answer 1024 x 1024 x 1024); the engine bounds only the total, so z-deep threadgroups compile their own
// variant, encode and retire like any other dispatch (the host mock does not execute the ISA).

namespace dm173Fixture {
constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void dm173_depth(device uint* out [[buffer(0)]], uint3 tid [[thread_position_in_threadgroup]],
                        uint3 size [[threads_per_threadgroup]])
{
    out[(tid.z * size.y + tid.y) * size.x + tid.x] = tid.z;
}
)metal";
}

static void dm173(id<MTLDevice> device, char**)
{
    const MTLSize limit = device.maxThreadsPerThreadgroup;
    const NSUInteger total = 1024;
    require(limit.width == total && limit.height == total && limit.depth == total,
            "dm173 maxThreadsPerThreadgroup must allow the whole threadgroup on every axis");
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:@(dm173Fixture::source) options:nil error:&error];
    require(lib != nil, error.localizedDescription.UTF8String ?: "dm173 compile");
    auto pipeline = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dm173_depth"] error:&error];
    require(pipeline != nil && pipeline.maxTotalThreadsPerThreadgroup == total,
            error.localizedDescription.UTF8String ?: "dm173 pipeline");
    auto out = [device newBufferWithLength:total * sizeof(uint32_t) options:shared];
    auto queue = [device newCommandQueue];
    const MTLSize shapes[] = {MTLSizeMake(1, 1, 128), MTLSizeMake(2, 2, 256), MTLSizeMake(1, 1, 1024)};
    for (const auto shape : shapes) {
        const auto before = readStats();
        auto command = [queue commandBuffer];
        auto encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:out offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:shape];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                command.error.localizedDescription.UTF8String ?: "dm173 z-deep threadgroup did not complete");
        require(readStats().dispatches == before.dispatches + 1, "dm173 z-deep threadgroup did not reach the engine");
    }
    puts("dm-173: threadgroups 1x1x128, 2x2x256 and 1x1x1024 compile, dispatch and retire");
}
