/* SPDX-License-Identifier: MIT */

// W-136 Q6: Metal 26's MTLRenderPassDescriptor.visibilityResultType. Reset replaces the slots a pass uses;
// Accumulate adds the pass's Counting results to the slots' values and ORs its Boolean results into them, and a
// slot the pass does not use keeps its value (measured on the Mac's GPU: the mtlfrag rows vis-accum and
// vis-accum-pre: 1000 -> 1256, 4 -> 5, 5 -> 5). Two passes draw the same rectangle (the mock counts the same samples for each): the first
// Reset, the second Accumulate.

namespace dm137Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 dm137_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    return float4(pos[vid], 0.0f, 1.0f);
}

fragment float4 dm137_fs()
{
    return float4(1.0f, 0.0f, 0.0f, 1.0f);
}
)metal";

} // namespace dm137Fixture

static void dm137(id<MTLDevice> device, char** argv)
{
    (void)argv;
    if (@available(macOS 26.0, *)) {
        NSError* error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@(dm137Fixture::kMsl) options:nil error:&error];
        require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm137 library");
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"dm137_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"dm137_fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state != nil, error ? error.localizedDescription.UTF8String : "dm137 pipeline");
        auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16
                                                                             height:16 mipmapped:NO];
        targetDesc.storageMode = MTLStorageModePrivate;
        targetDesc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:targetDesc];
        id<MTLBuffer> results = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        require(target != nil && results != nil, "dm137 resources");
        auto* slots = static_cast<uint64_t*>(results.contents);
        std::fill_n(slots, 8, 0xeeeeeeeeeeeeeeeeull);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        auto pass = [&](MTLVisibilityResultType type, auto&& encode) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            auto* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
            descriptor.colorAttachments[0].texture = target;
            descriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
            descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;
            descriptor.visibilityResultBuffer = results;
            descriptor.visibilityResultType = type;
            id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:descriptor];
            [encoder setRenderPipelineState:state];
            encode(encoder);
            [encoder endEncoding];
            finish(cb);
        };
        auto draw = [](id<MTLRenderCommandEncoder> encoder, MTLVisibilityResultMode mode, NSUInteger offset) {
            [encoder setVisibilityResultMode:mode offset:offset];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        pass(MTLVisibilityResultTypeReset, [&](id<MTLRenderCommandEncoder> e) {
            draw(e, MTLVisibilityResultModeCounting, 8);
        });
        const uint64_t samples = slots[1];
        require(samples != 0 && samples != 0xeeeeeeeeeeeeeeeeull, "dm137 the Reset pass counted samples");
        slots[2] = 1000;
        slots[3] = 4;
        slots[4] = 0;
        slots[5] = 1000;
        slots[6] = 5;
        pass(MTLVisibilityResultTypeAccumulate, [&](id<MTLRenderCommandEncoder> e) {
            draw(e, MTLVisibilityResultModeCounting, 8);
            draw(e, MTLVisibilityResultModeCounting, 16);
            draw(e, MTLVisibilityResultModeBoolean, 24);
            draw(e, MTLVisibilityResultModeBoolean, 32);
            draw(e, MTLVisibilityResultModeBoolean, 48);
        });
        printf("dm137 samples=%llu slots=%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)samples,
               (unsigned long long)slots[1], (unsigned long long)slots[2], (unsigned long long)slots[3],
               (unsigned long long)slots[4], (unsigned long long)slots[5], (unsigned long long)slots[6]);
        require(slots[0] == 0xeeeeeeeeeeeeeeeeull, "dm137 untouched slot 0 kept");
        require(slots[1] == 2 * samples, "dm137 Accumulate adds a Counting pass to the Reset pass's count");
        require(slots[2] == 1000 + samples, "dm137 Accumulate adds to a value the app wrote");
        require(slots[3] == 5, "dm137 Accumulate ORs a Boolean result into 4");
        require(slots[4] == 1, "dm137 Accumulate ORs a Boolean result into 0");
        require(slots[5] == 1000, "dm137 a slot the pass does not use keeps its value");
        require(slots[6] == 5, "dm137 Accumulate ORs a Boolean result into 5 (no sum)");
        puts("dm137 visibility accumulate passed");
    } else {
        puts("dm137 needs macOS 26 (visibilityResultType)");
    }
}
