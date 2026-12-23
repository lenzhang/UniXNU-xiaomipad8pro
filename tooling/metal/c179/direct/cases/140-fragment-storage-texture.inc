/* SPDX-License-Identifier: MIT */

// Conformance D14 (Dawn ReadWriteStorageTextureTests.ReadWriteStorageTextureInFragmentShader G065,
// BGRA8UnormStorageTextureTests / Tier1StorageValidationTests .WriteonlyStorageTextureInFragmentShader G071 G113,
// MaxLimitTests.WriteToMaxFragmentCombinedOutputResources G088, StorageTextureZeroInitTests G105; the Mac oracle
// passes each): a fragment function reads and writes an R32Uint texture, another writes a BGRA8Unorm one. Before:
// "needs pipeline input: StorageTextureFormat { slot: Fragment Texture 0 }" at pipeline creation.

namespace dm140Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 dm140_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    return float4(pos[vid], 0.0f, 1.0f);
}

fragment float4 dm140_double_fs(float4 position [[position]], texture2d<uint, access::read_write> image [[texture(0)]])
{
    const uint2 at = uint2(position.xy);
    image.write(uint4(image.read(at).x * 2, 0, 0, 0), at);
    return float4(0, 1, 0, 1);
}

fragment float4 dm140_write_fs(float4 position [[position]], texture2d<float, access::write> image [[texture(0)]])
{
    image.write(float4(0, 0, 1, 1), uint2(position.xy));
    return float4(0, 1, 0, 1);
}
)metal";

} // namespace dm140Fixture

static void dm140(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(dm140Fixture::kMsl) options:nil error:&error];
    require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm140 library");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    auto texture = [&](MTLPixelFormat format, MTLTextureUsage usage) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:16 height:16 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = usage;
        id<MTLTexture> result = [device newTextureWithDescriptor:d];
        require(result != nil, "dm140 texture");
        return result;
    };
    id<MTLTexture> target = texture(MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget);
    const struct {
        const char* fs;
        MTLPixelFormat format;
    } rows[] = {{"dm140_double_fs", MTLPixelFormatR32Uint}, {"dm140_write_fs", MTLPixelFormatBGRA8Unorm}};
    for (const auto& row : rows) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"dm140_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@(row.fs)];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!state) {
            fprintf(stderr, "dm140 %s: %s\n", row.fs, error.localizedDescription.UTF8String ?: "no pipeline");
            require(false, "dm140 pipeline");
        }
        id<MTLTexture> image = texture(row.format, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder setFragmentTexture:image atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(cb);
        printf("dm140 %s: completed\n", row.fs);
    }
    puts("dm140 fragment storage texture passed");
}
