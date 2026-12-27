// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/cases/Faults.mm
// Only the two ordinary error-handling cases. See host/offline.py for recovery.
#import "../Gpu.h"

namespace {

// Whether the device does a small piece of work now, on a new queue.
bool works() {
    @autoreleasepool {
        id<MTLBuffer> word = buffer(4);
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder fillBuffer:word range:NSMakeRange(0, 4) value:0x42];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        return commands.status == MTLCommandBufferStatusCompleted && *contents<uint32_t>(word) == 0x42424242;
    }
}

}  // namespace

CASE("failure.pipelines-that-cannot-be") {
    // Mistakes in a descriptor come back as errors with a text, not as pipelines and not as crashes.
    id<MTLLibrary> functions = library(@R"metal(
struct Out { float4 position [[position]]; float2 given; };
struct In { float4 position [[position]]; float3 missing [[user(missing)]]; };
vertex Out v(uint id [[vertex_id]]) { return {cover(id), float2(0)}; }
fragment float4 f(In in [[stage_in]]) { return in.missing.xyzz; }
fragment float4 fine() { return 1; }
)metal");
    NSError *error;
    expect(![device newRenderPipelineStateWithDescriptor:renderDescriptor(functions) error:&error] && error.localizedDescription.length,
           @"a fragment input no vertex output matches is accepted");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.fragmentFunction = function(functions, @"fine");
    expect(pipeline(descriptor), @"the pipeline without the mistake fails too");
}

CASE("failure.too-large") {
    expect(![device newBufferWithLength:device.maxBufferLength + 1 options:MTLResourceStorageModePrivate], @"a buffer over maxBufferLength is made");
    expect(works(), @"the device does not work after a refusal");
}
