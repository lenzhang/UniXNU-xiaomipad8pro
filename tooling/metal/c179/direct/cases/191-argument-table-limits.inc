/* SPDX-License-Identifier: MIT */
// dm-191: the limits of Apple1 to Apple3 through the Metal API (feature set tables, "GPU implementation limits by
// family"): 31 vertex attributes, 31 textures and 16 samplers per stage, 31 buffers, 60 scalar fragment inputs, 31
// threadgroup-memory arguments, 512 threads per threadgroup, constant buffer offsets that are a multiple of 4 bytes.
// The values the shaders read are the probe rows cap.limits.*, on Apple's GPU and on the tablet.

namespace dm191Fixture {

std::string list(unsigned count, const char* pattern, const char* separator)
{
    std::string text;
    for (unsigned i = 0; i < count; ++i) {
        std::string item = pattern;
        for (size_t at; (at = item.find('#')) != std::string::npos;)
            item.replace(at, 1, std::to_string(i));
        text += (i ? separator : "") + item;
    }
    return text;
}

} // namespace dm191Fixture

static void dm191(id<MTLDevice> device, char** argv)
{
    using namespace dm191Fixture;
    (void)argv;
    const auto count = [&](const char* name) {
        return ((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName(name));
    };
    for (const char* name : {"maxFragmentTextures", "maxVertexTextures", "maxVertexAttributes", "maxVertexBuffers",
                             "maxFragmentBuffers", "maxComputeBuffers"})
        require(count(name) == 31, name);
    require(count("maxFragmentSamplers") == 16 && count("maxVertexSamplers") == 16, "dm191 samplers");
    require(count("maxInterpolatedComponents") >= 60, "dm191 fragment inputs");

    const std::string source = "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct In {\n" + list(31, "float4 a# [[attribute(#)]];", "\n") + "\n};\n"
        "struct Out {\nfloat4 position [[position]];\n" + list(60, "float v#;", "\n") + "\n};\n"
        "vertex Out limits_vs(In in [[stage_in]], uint id [[vertex_id]], " +
        list(31, "texture2d<float> t# [[texture(#)]]", ", ") + ") {\n"
        "  const float4 a = " + list(31, "in.a#", " + ") + " + " + list(31, "t#.read(uint2(0))", " + ") + ";\n"
        "  Out out;\n  out.position = float4(float2(id & 1, id >> 1) * 4 - 1, 0, 1);\n" +
        list(60, "out.v# = a[# & 3] + #;", "\n") + "\n  return out;\n}\n"
        "fragment float4 limits_fs(Out in [[stage_in]], " + list(31, "texture2d<float> t# [[texture(#)]]", ", ") + ", " +
        list(16, "sampler s# [[sampler(#)]]", ", ") + ") {\n"
        "  return (" + list(60, "in.v#", " + ") + ") * (" +
        list(16, "t#.sample(s#, in.position.xy)", " + ") + ") + " + list(31, "t#.read(uint2(0))", " + ") + ";\n}\n"
        "kernel void limits_cs(device float *out [[buffer(0)]], constant float &value [[buffer(1)]], uint i [[thread_index_in_threadgroup]], " +
        list(31, "threadgroup float *g# [[threadgroup(#)]]", ", ") + ") {\n" +
        list(31, "g#[i & 3] = value + #;", "\n") + "\n  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "  out[i] = " + list(31, "g#[i & 3]", " + ") + ";\n}\n";
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(source.c_str()) options:nil error:&error];
    require(lib != nil, error ? error.localizedDescription.UTF8String : "dm191 library");

    auto* attributes = [MTLVertexDescriptor vertexDescriptor];
    for (NSUInteger i = 0; i < 31; ++i) {
        attributes.attributes[i].format = MTLVertexFormatFloat4;
        attributes.attributes[i].offset = 4 * i;
        attributes.attributes[i].bufferIndex = i;
        attributes.layouts[i].stride = 16 + 4 * i;
    }
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"limits_vs"];
    desc.fragmentFunction = [lib newFunctionWithName:@"limits_fs"];
    desc.vertexDescriptor = attributes;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    auto render = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(render != nil, error ? error.localizedDescription.UTF8String : "dm191 render pipeline");
    auto compute = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"limits_cs"] error:&error];
    require(compute != nil, error ? error.localizedDescription.UTF8String : "dm191 compute pipeline");
    require(compute.maxTotalThreadsPerThreadgroup >= 512, "dm191 512 threads per threadgroup");

    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    spec.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> textures[31], target = [device newTextureWithDescriptor:spec];
    id<MTLBuffer> buffers[31];
    id<MTLSamplerState> samplers[16];
    NSUInteger offsets[31];
    for (unsigned i = 0; i < 31; ++i) {
        textures[i] = [device newTextureWithDescriptor:spec];
        buffers[i] = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        offsets[i] = 4 * i;
        require(textures[i] && buffers[i], "dm191 resources");
    }
    for (auto& sampler : samplers)
        sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto queue = [device newCommandQueue];
    const auto draw = [&](NSUInteger extra) {
        auto commands = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:render];
        [encoder setVertexBuffers:buffers offsets:offsets withRange:NSMakeRange(0, 31)];
        [encoder setVertexTextures:textures withRange:NSMakeRange(0, 31)];
        [encoder setFragmentTextures:textures withRange:NSMakeRange(0, 31)];
        [encoder setFragmentSamplerStates:samplers withRange:NSMakeRange(0, 16)];
        if (extra)
            [encoder setFragmentTexture:target atIndex:extra];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        return commands;
    };
    auto commands = draw(0);
    require(commands.status == MTLCommandBufferStatusCompleted,
            commands.error ? commands.error.localizedDescription.UTF8String : "dm191 full argument tables draw");
    require(draw(31).status == MTLCommandBufferStatusError, "dm191 texture index 31 is outside the table");

    commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:compute];
    [encoder setBuffer:buffers[0] offset:0 atIndex:0];
    [encoder setBuffer:buffers[1] offset:12 atIndex:1];
    for (NSUInteger i = 0; i < 31; ++i)
        [encoder setThreadgroupMemoryLength:16 atIndex:i];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(512, 1, 1)];
    [encoder endEncoding];
    finish(commands);
    std::puts("dm-191: 31 attributes, 31 textures and 16 samplers per stage, 60 fragment inputs, 31 threadgroup arguments");
}
