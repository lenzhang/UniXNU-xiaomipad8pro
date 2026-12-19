/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub

// dm-98: vertex amplification (Weather on Step 74, `14-weather`: three `dispatch_variant_failed
// ... unsupported: VertexAmplification; needs AnyOf([[Feature(Multiview)]]) at metadata of entry
// custom_mesh_vert, argument 9`, and particle_quad_vert, argument 19; and the device answered
// maxVertexAmplificationCount 1, supportsVertexAmplification NO). Weather's functions take the
// amplification id and count as vertex arguments.
//   1. the device answers the A830's count: one to six, not zero or seven
//   2. Metal's descriptor rules, in Metal's own words (system device, API validation): zero and
//      a count the device does not support are refused
//   3. Weather's form compiles and draws: one draw per amplification, into its own slice
//   4. a count above the pipeline's maximum is refused in Metal's own words, as is zero

namespace dm98Fixture {

id<MTLLibrary> shaders(id<MTLDevice> device, NSError** error)
{
    NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 position [[position]]; float2 amp [[user(amp)]]; };\n"
        "vertex V dm98_vs(uint vid [[vertex_id]], uint amplificationID [[amplification_id]],\n"
        "                 uint amplificationCount [[amplification_count]]) {\n"
        "    float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};\n"
        "    float s = 1.0 / float(amplificationCount);\n"
        "    V o;\n"
        "    o.position = float4(p[vid].x * s + (amplificationID == 0 ? -(1.0 - s) : (1.0 - s)), p[vid].y, 0, 1);\n"
        "    o.amp = float2(amplificationID, amplificationCount);\n"
        "    return o;\n"
        "}\n"
        "fragment float4 dm98_fs(V in [[stage_in]]) { return float4(in.amp, 0, 1); }\n";
    return [device newLibraryWithSource:source options:nil error:error];
}

id<MTLTexture> array(id<MTLDevice> device)
{
    auto* desc = [MTLTextureDescriptor new];
    desc.textureType = MTLTextureType2DArray;
    desc.pixelFormat = MTLPixelFormatBGRA8Unorm;
    desc.width = 8;
    desc.height = 8;
    desc.depth = 1;
    desc.mipmapLevelCount = 1;
    desc.arrayLength = 2;
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:desc];
}

MTLRenderPassDescriptor* pass(id<MTLTexture> target)
{
    auto* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
    descriptor.colorAttachments[0].texture = target;
    descriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
    descriptor.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;
    descriptor.renderTargetArrayLength = 2;
    return descriptor;
}

} // namespace dm98Fixture

static void dm98(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using namespace dm98Fixture;
    require(((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("maxVertexAmplificationCount")) == 6 &&
            ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsVertexAmplification")) &&
            [device supportsVertexAmplificationCount:1] && [device supportsVertexAmplificationCount:2] &&
            [device supportsVertexAmplificationCount:6] && ![device supportsVertexAmplificationCount:0] &&
            ![device supportsVertexAmplificationCount:7],
            "dm98 the device answers one to six amplifications");

    __block NSError* error = nil;
    id<MTLLibrary> library = shaders(device, &error);
    require(library != nil, error.localizedDescription.UTF8String ?: "dm98 compile Weather's form of shader");
    auto pipeline = ^(NSUInteger maximum) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"dm98_vs"];
        desc.fragmentFunction = [library newFunctionWithName:@"dm98_fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.maxVertexAmplificationCount = maximum;
        error = nil;
        return [device newRenderPipelineStateWithDescriptor:desc error:&error];
    };
    require(pipeline(0) == nil && [error.localizedDescription containsString:@"maxVertexAmplificationCount (0) cannot be set to zero"],
            "dm98 a maximum of zero is refused in Metal's words");
    require(pipeline(7) == nil && [error.localizedDescription containsString:@"maxVertexAmplificationCount (7) is not supported on this device"],
            "dm98 a maximum above the device's count is refused in Metal's words");
    id<MTLRenderPipelineState> single = pipeline(1);
    id<MTLRenderPipelineState> pair = pipeline(2);
    require(single && pair, error.localizedDescription.UTF8String ?: "dm98 Weather's shaders make pipelines");
    auto queue = [device newCommandQueue];

    // 3. Two amplifications: one draw each, the second into slice 1.
    {
        auto target = array(device);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:pass(target)];
        require(encoder != nil, command.error.localizedDescription.UTF8String ?: "dm98 begin a pass of two slices");
        [encoder setRenderPipelineState:pair];
        const MTLVertexAmplificationViewMapping mappings[2] = {{0, 0}, {0, 1}};
        [encoder setVertexAmplificationCount:2 viewMappings:mappings];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(command);
        require(command.status == MTLCommandBufferStatusCompleted && command.error == nil,
                command.error.localizedDescription.UTF8String ?: "dm98 a draw of two amplifications completes");
        require(readStats().draws == 2, "dm98 two amplifications are two draws");
    }
    // The same pipeline at a count of one, and one without amplification.
    {
        auto target = array(device);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:pass(target)];
        [encoder setRenderPipelineState:pair];
        [encoder setVertexAmplificationCount:1 viewMappings:nullptr];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder setRenderPipelineState:single];
        [encoder setVertexAmplificationCount:1 viewMappings:nullptr];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(command);
        require(command.status == MTLCommandBufferStatusCompleted && command.error == nil,
                command.error.localizedDescription.UTF8String ?: "dm98 a count of one is an ordinary draw");
        require(readStats().draws == 4, "dm98 two counts of one are two more draws");
    }
    // 4. Metal's rule for the count against the pipeline's maximum (system device, API
    //    validation: "Vertex Amplification Count (2) must be between (inclusive) 1 and the maximum
    //    vertex amplification count specified in the pipeline state (1)").
    {
        auto target = array(device);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:pass(target)];
        [encoder setRenderPipelineState:single];
        const MTLVertexAmplificationViewMapping mappings[2] = {{0, 0}, {0, 1}};
        [encoder setVertexAmplificationCount:2 viewMappings:mappings];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.error != nil &&
                [command.error.localizedDescription containsString:
                    @"Vertex Amplification Count (2) must be between (inclusive) 1 and the maximum vertex amplification count specified in the pipeline state (1)"],
                ("dm98 a count above the pipeline's maximum is refused in Metal's words: got " +
                 std::string(command.error.localizedDescription.UTF8String ?: "no error")).c_str());
    }
    {
        auto target = array(device);
        auto command = [queue commandBuffer];
        auto encoder = [command renderCommandEncoderWithDescriptor:pass(target)];
        [encoder setVertexAmplificationCount:0 viewMappings:nullptr];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.error != nil, "dm98 a count of zero is refused");
    }
    puts("dm98 vertex amplification passed");
}
