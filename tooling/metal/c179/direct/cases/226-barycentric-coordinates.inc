/* SPDX-License-Identifier: MIT */
// dm-226: [[barycentric_coord]] from the app's side: the answer, and pipelines whose fragment function reads the weights
// alone, not perspective, beside [[primitive_id]], in a multisampled pass, behind a tessellated patch and amplified. The
// mock runs no shader: which weight belongs to which vertex is direct-a830/gfx/DirectBarycentricTests.c's, and the
// pixels are the tablet's.

static void dm226(id<MTLDevice> device, char**)
{
    require(device.supportsShaderBarycentricCoordinates &&
            ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("areBarycentricCoordsSupported")), "dm226 the device's answer");
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"(
#include <metal_stdlib>
using namespace metal;
struct Out { float4 position [[position]]; float2 uv; };
vertex Out plain(uint id [[vertex_id]], constant float2* points [[buffer(0)]]) { return {float4(points[id], 0, 1), points[id]}; }
struct Point { float3 position [[attribute(0)]]; };
struct Patch { patch_control_point<Point> points; };
[[patch(triangle, 3)]] vertex Out patched(Patch in [[stage_in]], float3 at [[position_in_patch]]) {
    return {float4(in.points[0].position * at.x + in.points[1].position * at.y + in.points[2].position * at.z, 1), at.xy};
}
fragment float4 alone(float3 weights [[barycentric_coord]]) { return float4(weights, 1); }
struct Linear { float2 uv; float3 weights [[barycentric_coord, center_no_perspective]]; };
fragment float4 linear(Linear in [[stage_in]]) { return float4(in.weights, in.uv.x); }
fragment float4 beside(Out in [[stage_in]], float3 weights [[barycentric_coord]], uint primitive [[primitive_id]]) {
    return float4(weights * in.uv.x, primitive);
}
fragment float4 without(Out in [[stage_in]]) { return float4(in.uv, 0, 1); }
)" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm226 library");
    auto* targets = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:64 mipmapped:NO];
    targets.usage = MTLTextureUsageRenderTarget;
    targets.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = [device newTextureWithDescriptor:targets];
    targets.pixelFormat = MTLPixelFormatRGBA16Float;
    targets.textureType = MTLTextureType2DMultisample;
    targets.sampleCount = 4;
    id<MTLTexture> multisampled = [device newTextureWithDescriptor:targets];
    // Two triangles, one of each winding.
    const float points[] = {-1, -1, 1, -1, -1, 1, 1, 1, 1, -1, -1, 1};
    auto vertices = [device newBufferWithBytes:points length:sizeof(points) options:MTLResourceStorageModeShared];
    const float corners[] = {-1, -1, 0, 1, -1, 0, -1, 1, 0};
    auto control = [device newBufferWithBytes:corners length:sizeof(corners) options:MTLResourceStorageModeShared];
    const uint16_t factors[] = {0x4000, 0x4000, 0x4000, 0x4000};   // 2, in halves
    auto factor = [device newBufferWithBytes:factors length:sizeof(factors) options:MTLResourceStorageModeShared];
    auto queue = [device newCommandQueue];

    struct Row { NSString *vertex, *fragment; bool multisampled; NSUInteger amplified; };
    const Row rows[] = {
        {@"plain", @"alone", false, 1}, {@"plain", @"linear", false, 1}, {@"plain", @"beside", false, 1},
        {@"plain", @"alone", true, 1}, {@"patched", @"beside", false, 1}, {@"plain", @"alone", false, 2},
        {@"plain", @"without", false, 1},
    };
    for (const auto& row : rows) {
        auto* descriptor = [MTLRenderPipelineDescriptor new];
        const bool patch = [row.vertex isEqualToString:@"patched"];
        descriptor.vertexFunction = [library newFunctionWithName:row.vertex];
        descriptor.fragmentFunction = [library newFunctionWithName:row.fragment];
        id<MTLTexture> target = row.multisampled ? multisampled : image;
        descriptor.colorAttachments[0].pixelFormat = target.pixelFormat;
        descriptor.rasterSampleCount = target.sampleCount;
        descriptor.maxVertexAmplificationCount = row.amplified;
        if (patch) {
            auto* layout = [MTLVertexDescriptor vertexDescriptor];
            layout.attributes[0].format = MTLVertexFormatFloat3;
            layout.attributes[0].bufferIndex = 1;
            layout.layouts[1].stride = 12;
            layout.layouts[1].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
            descriptor.vertexDescriptor = layout;
            descriptor.maxTessellationFactor = 16;
        }
        auto pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm226 pipeline");
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        const auto draws = readStats().draws;
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:pipeline];
        const MTLVertexAmplificationViewMapping views[2] = {};
        if (row.amplified > 1)
            [encoder setVertexAmplificationCount:row.amplified viewMappings:views];
        if (patch) {
            [encoder setVertexBuffer:control offset:0 atIndex:1];
            [encoder setTessellationFactorBuffer:factor offset:0 instanceStride:0];
            [encoder drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        } else {
            [encoder setVertexBuffer:vertices offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [encoder endEncoding];
        finish(commands);
        require(commands.status == MTLCommandBufferStatusCompleted && !commands.error, "dm226 a draw with the weights");
        require(readStats().draws > draws, "dm226 the draw reached the engine");
    }
    puts("barycentric coordinates: alone, linear, with primitive_id, multisampled, tessellated, amplified");
}
