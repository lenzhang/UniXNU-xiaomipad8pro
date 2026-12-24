/* SPDX-License-Identifier: MIT */
// dm-196: shaders write A8Unorm and the sRGB formats (feature set tables, Apple2: "Write"). The front end bound them
// read-only, so a kernel that writes one failed its command buffer. Values: probe rows cap.family.fmt.*.

static void dm196(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        kernel void fill(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(float4(0.25, 0.5, 0.75, 1), p); }
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        fragment void store(float4 p [[position]], texture2d<float, access::write> t [[texture(0)]]) { t.write(float4(p.xyxy), uint2(p.xy)); })"
                                              options:nil error:&error];
    require(lib != nil, error ? error.localizedDescription.UTF8String : "dm196 library");
    auto compute = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&error];
    auto* pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [lib newFunctionWithName:@"full"];
    pipeline.fragmentFunction = [lib newFunctionWithName:@"store"];
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto render = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    require(compute && render, error ? error.localizedDescription.UTF8String : "dm196 pipelines");
    auto queue = [device newCommandQueue];
    const auto texture = [&](MTLPixelFormat format, MTLTextureUsage usage, bool tight) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:17 height:5 mipmapped:NO];
        desc.storageMode = tight ? MTLStorageModeShared : MTLStorageModePrivate;
        desc.usage = usage;
        if (!tight)
            return [device newTextureWithDescriptor:desc];
        // The plane ends at its last texel: 4 rows of 64 bytes and 17 bytes.
        auto buffer = [device newBufferWithLength:64 * 4 + 17 options:MTLResourceStorageModeShared];
        return [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:64];
    };
    auto target = texture(MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget, false);
    const auto write = [&](id<MTLTexture> destination, bool draw) {
        auto commands = [queue commandBuffer];
        if (draw) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:render];
            [encoder setFragmentTexture:destination atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        } else {
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:compute];
            [encoder setTexture:destination atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(17, 5, 1) threadsPerThreadgroup:MTLSizeMake(17, 5, 1)];
            [encoder endEncoding];
        }
        [commands commit];
        [commands waitUntilCompleted];
        return commands;
    };
    for (const auto format : {MTLPixelFormatA8Unorm, MTLPixelFormatR8Unorm_sRGB, MTLPixelFormatRG8Unorm_sRGB,
                              MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm_sRGB})
        for (const bool draw : {false, true}) {
            auto commands = write(texture(format, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, false), draw);
            require(commands.status == MTLCommandBufferStatusCompleted,
                    commands.error ? commands.error.localizedDescription.UTF8String : "dm196 shader write");
        }
    auto tight = texture(MTLPixelFormatA8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, true);
    require(tight && write(tight, false).status == MTLCommandBufferStatusCompleted && write(tight, true).status == MTLCommandBufferStatusCompleted,
            "dm196 a tight A8 plane is written in place");
    auto readable = texture(MTLPixelFormatRGBA8Unorm_sRGB, MTLTextureUsageShaderRead, false);
    require(write(readable, false).status == MTLCommandBufferStatusError, "dm196 a texture without ShaderWrite stays read-only");
    std::puts("dm-196: shaders write A8Unorm and the sRGB formats");
}
