/* SPDX-License-Identifier: MIT */
// dm-174: the device answers supportsAtomicUlongVoidMinMax YES, so a kernel with 64-bit atomic min / max on ulong (the
// MSL Dawn emits for AtomicVec2uMinMax) must translate, dispatch and retire. The A830 has 64-bit SSBO atomics
// (Mesa a7xx_gen3 has_64b_ssbo_atomics, inherited by the A830 entry). The host mock does not execute the ISA: the
// values are the tablet's to show.

namespace dm174Fixture {
constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void dm174_minmax(device atomic_ulong* out [[buffer(0)]], const device ulong* in [[buffer(1)]],
                         uint gid [[thread_position_in_grid]])
{
    atomic_max_explicit(&out[0], in[gid], memory_order_relaxed);
    atomic_min_explicit(&out[1], in[gid], memory_order_relaxed);
}
)metal";
}

static void dm174(id<MTLDevice> device, char**)
{
    const SEL answer = sel_registerName("supportsAtomicUlongVoidMinMax");
    require([(id)device respondsToSelector:answer] && ((BOOL (*)(id, SEL))objc_msgSend)((id)device, answer),
            "dm174 the device answers supportsAtomicUlongVoidMinMax");
    MTLCompileOptions* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_1;
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:@(dm174Fixture::source) options:options error:&error];
    require(lib != nil, error.localizedDescription.UTF8String ?: "dm174 compile");
    auto pipeline = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dm174_minmax"] error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm174 pipeline");
    const uint64_t init[2] = {0, ~0ull};
    auto out = [device newBufferWithBytes:init length:sizeof(init) options:shared];
    std::array<uint64_t, 64> values{};
    for (size_t i = 0; i < values.size(); ++i)
        values[i] = (uint64_t(i) * 0x9e3779b97f4a7c15ull) | (1ull << 40);
    auto in = [device newBufferWithBytes:values.data() length:sizeof(values) options:shared];
    const auto before = readStats();
    auto command = [[device newCommandQueue] commandBuffer];
    auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:out offset:0 atIndex:0];
    [encoder setBuffer:in offset:0 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(values.size(), 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm174 ulong atomic min/max did not complete");
    require(readStats().dispatches == before.dispatches + 1, "dm174 dispatch did not reach the engine");
    puts("dm-174: ulong atomic min/max translates, dispatches and retires");
}
