/* SPDX-License-Identifier: MIT */

// W-136 B22: Metal 26's Unspecialized colour write mask (0x10). Until a pipeline is specialized it behaves as
// All (MTLRenderPipeline.h), and the Mac's GPU writes every channel for 0x10 and for 0x10 | Red (measured: the
// mtlfrag rows mask-unspec, mask-unspec-blend and mask-unspec-red). A pipeline of the device's own methods
// is not one the Metal 4 compiler can specialize (dm-224), so it keeps the unspecialized behaviour. Each row draws once and reads colour attachment 0's
// COMPONENT_ENABLE as the mock decodes it (Gen8 order: R, G, B, A in ascending bits).

namespace dm136Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 dm136_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    return float4(pos[vid], 0.0f, 1.0f);
}

fragment float4 dm136_fs()
{
    return float4(0.25f, 0.75f, 1.0f, 0.0f);
}
)metal";

struct Row {
    const char* name;
    NSUInteger mask;
    bool blend;
    uint8_t want;
};

} // namespace dm136Fixture

static void dm136(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using dm136Fixture::Row;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(dm136Fixture::kMsl) options:nil error:&error];
    require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm136 library");
    const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    const auto draws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    static constexpr Row kRows[] = {
        {"All", MTLColorWriteMaskAll, false, 0xf},
        {"Red|Green", MTLColorWriteMaskRed | MTLColorWriteMaskGreen, false, 0x3},
        {"Alpha", MTLColorWriteMaskAlpha, false, 0x8},
        {"Unspecialized", 0x10, false, 0xf},
        {"Unspecialized, Unspecialized blend", 0x10, true, 0xf},
        {"Unspecialized|Red", 0x10 | MTLColorWriteMaskRed, false, 0xf},
    };
    id<MTLCommandQueue> queue = [device newCommandQueue];
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16
                                                                         height:16 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:targetDesc];
    require(target != nil, "dm136 target");
    for (const Row& row : kRows) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"dm136_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"dm136_fs"];
        auto* color = desc.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatRGBA8Unorm;
        color.writeMask = MTLColorWriteMask(row.mask);
        color.blendingEnabled = row.blend;
        if (row.blend) {
            color.rgbBlendOperation = MTLBlendOperation(5);
            color.alphaBlendOperation = MTLBlendOperation(5);
            color.sourceRGBBlendFactor = MTLBlendFactor(19);
            color.destinationRGBBlendFactor = MTLBlendFactor(19);
            color.sourceAlphaBlendFactor = MTLBlendFactor(19);
            color.destinationAlphaBlendFactor = MTLBlendFactor(19);
        }
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) {
            fprintf(stderr, "dm136 %s: %s\n", row.name, error.localizedDescription.UTF8String ?: "no pipeline");
            require(false, "dm136 pipeline");
        }
        record(true);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 0.5);
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(cb);
        DirectHostKernelDraw recorded[4]{};
        const size_t count = draws(recorded, std::size(recorded));
        record(false);
        if (count != 1 || recorded[0].writeMask != row.want) {
            fprintf(stderr, "dm136 %s: draws=%zu COMPONENT_ENABLE=0x%x want 0x%x\n", row.name, count,
                    count ? recorded[0].writeMask : 0, row.want);
            require(false, "dm136 write mask");
        }
        printf("dm136 %s: COMPONENT_ENABLE=0x%x\n", row.name, recorded[0].writeMask);
    }
    puts("dm136 unspecialized write mask passed");
}
