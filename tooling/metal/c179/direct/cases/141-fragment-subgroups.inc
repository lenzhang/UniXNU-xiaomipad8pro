/* SPDX-License-Identifier: MIT */

// Conformance D14 (Dawn SubgroupsShaderTestsFragment.FragmentSubgroupWithoutPerFragmentInputs G109; the Mac oracle
// passes it): a fragment function votes as Tint writes subgroupAny(subgroupElect()), and draws. Before: "unsupported:
// SubgroupOperations; needs AnyOf([[Property(SubgroupStage(Fragment))]])" at pipeline creation. G087's
// subgroup_invocation_id ([[thread_index_in_simdgroup]]) stays refused "SimdWidth": the translator reads a fragment
// lane only from 32-lane subgroups, and A830 waves are 64 or 128 lanes wide.

namespace dm141Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 dm141_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    return float4(pos[vid], 0.0f, 1.0f);
}

fragment float4 dm141_elect_fs()
{
    return simd_any(simd_is_first()) ? float4(0, 1, 0, 1) : float4(1, 0, 0, 1);
}

fragment float4 dm141_lane_fs(uint lane [[thread_index_in_simdgroup]])
{
    return float4(0, 1, float(lane) / 32.0f, 1);
}
)metal";

} // namespace dm141Fixture

static void dm141(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(dm141Fixture::kMsl) options:nil error:&error];
    require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm141 library");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16
                                                                         height:16 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:targetDesc];
    require(target != nil, "dm141 target");
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"dm141_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"dm141_lane_fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError* laneError = nil;
        id<MTLRenderPipelineState> lane = [device newRenderPipelineStateWithDescriptor:desc error:&laneError];
        const char* why = laneError.localizedDescription.UTF8String ?: "";
        printf("dm141 dm141_lane_fs: %s\n", lane ? "created" : why);
        require(!lane && strstr(why, "SimdWidth"), "dm141 a fragment simdgroup lane needs 32-lane subgroups");
    }
    for (const char* fs : {"dm141_elect_fs"}) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"dm141_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@(fs)];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) {
            fprintf(stderr, "dm141 %s: %s\n", fs, error.localizedDescription.UTF8String ?: "no pipeline");
            require(false, "dm141 pipeline");
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(cb);
        printf("dm141 %s: completed\n", fs);
    }
    puts("dm141 fragment subgroups passed");
}
