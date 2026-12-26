/* SPDX-License-Identifier: MIT */
// dm-224: the Metal 4 compiler. Pipelines from Metal 4 descriptors draw as Metal 3's do, in passes with and without
// depth, which their descriptors do not say; colour state left open is filled in by a specialization and only there; an
// open pixel format cannot draw; tasks call their handler once, also when they fail; everything this device does not
// have is an error with its name, never a nil without one.
// Before: the device had no Metal 4 compiler.

namespace dm224Fixture {
const char* const source = R"(#include <metal_stdlib>
using namespace metal;
constant float shade [[function_constant(0)]];
struct Vertex { float4 position [[attribute(0)]]; float2 uv [[attribute(3)]]; };
struct Varying { float4 position [[position]]; float2 uv; };
vertex Varying place(Vertex in [[stage_in]]) { return {in.position, in.uv}; }
fragment float4 paint(Varying in [[stage_in]]) { return float4(in.uv, 0, 1); }
fragment float4 leveled(Varying in [[stage_in]]) { return float4(in.uv, shade, 1); }
kernel void fill(device uint* v [[buffer(3)]], uint i [[thread_position_in_grid]]) { v[i] = i; }
)";
}

static void dm224(id<MTLDevice> device, char**)
{
    using namespace dm221Fixture;
    if (@available(macOS 26.0, *)) {
    NSError* error = nil;
    id<MTL4Compiler> compiler = [device respondsToSelector:@selector(newCompilerWithDescriptor:error:)] ?
        [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error] : nil;
    require(compiler != nil && !error && compiler.device == device, "dm224 the device makes a Metal 4 compiler");
    auto queue = [device newMTL4CommandQueue];
    // The device says what it has, and what it has not. Not the family: that would promise all of it.
    const auto answers = [&](const char* name) { return ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName(name)); };
    for (const char* has : {"supportsMTL4CommandQueue", "supportsMTL4CommandAllocator", "supportsMTL4Compiler", "supportsMTL4Counters",
                            "supportsMTL4ComputeCommandEncoder", "supportsMTL4RenderCommandEncoder", "supportsMTL4PSOSpecialization"})
        require(answers(has), has);
    for (const char* lacks : {"supportsTensors", "supportsMultiPlaneTensors", "supportsMachineLearningCommandEncoders",
                              "supportsMTL4PlacementSparse", "supportsMTL4LateBoundRenderTargets", "supportsMTLTextureViewPools"})
        require(!answers(lacks), lacks);
    require(![device supportsFamily:MTLGPUFamilyMetal4], "dm224 the device is not of the Metal 4 family");

    auto* libraryDescriptor = [MTL4LibraryDescriptor new];
    libraryDescriptor.source = @(dm224Fixture::source);
    libraryDescriptor.name = @"dm224";
    auto shaders = [compiler newLibraryWithDescriptor:libraryDescriptor error:&error];
    require(shaders != nil && !error, error.localizedDescription.UTF8String ?: "dm224 library");
    const auto named = [&](NSString* name) {
        auto* d = [MTL4LibraryFunctionDescriptor new];
        d.library = shaders;
        d.name = name;
        return d;
    };
    auto* layout = [MTLVertexDescriptor new];
    layout.attributes[0].format = MTLVertexFormatFloat4;
    layout.attributes[3].format = MTLVertexFormatFloat2;
    layout.attributes[3].offset = 16;
    layout.layouts[0].stride = sizeof(Vertex);
    const auto descriptor = [&](NSString* fragment = @"paint") {
        auto* d = [MTL4RenderPipelineDescriptor new];
        d.vertexFunctionDescriptor = named(@"place");
        d.fragmentFunctionDescriptor = named(fragment);
        d.vertexDescriptor = layout;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        return d;
    };
    const auto build = [&](MTL4PipelineDescriptor* d) {
        NSError* why = nil;
        auto pipeline = [compiler newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil error:&why];
        require(pipeline != nil && !why, why.localizedDescription.UTF8String ?: "dm224 render pipeline");
        return pipeline;
    };
    // The Metal 3 pipeline with the same meaning.
    struct Blend { bool on = false; MTLBlendFactor source = MTLBlendFactorOne, destination = MTLBlendFactorZero;
                   MTLColorWriteMask mask = MTLColorWriteMaskAll; };
    const auto build3 = [&](bool depth, Blend blend, NSString* fragment = @"paint") {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:@"place"];
        d.fragmentFunction = [shaders newFunctionWithName:fragment];
        d.vertexDescriptor = layout;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        d.colorAttachments[0].blendingEnabled = blend.on;
        d.colorAttachments[0].sourceRGBBlendFactor = blend.source;
        d.colorAttachments[0].destinationRGBBlendFactor = blend.destination;
        d.colorAttachments[0].writeMask = blend.mask;
        d.depthAttachmentPixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid;
        NSError* why = nil;
        auto pipeline = [device newRenderPipelineStateWithDescriptor:d error:&why];
        require(pipeline != nil, why.localizedDescription.UTF8String ?: "dm224 Metal 3 pipeline");
        return pipeline;
    };
    const auto texture = [&](MTLPixelFormat format) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:64 height:64 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        return [device newTextureWithDescriptor:d];
    };
    auto color = texture(MTLPixelFormatBGRA8Unorm), depth = texture(MTLPixelFormatDepth32Float);
    const auto fill = [&](auto* pass, bool deep) {
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (deep) {
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
        }
        return pass;
    };
    auto* tests = [MTLDepthStencilDescriptor new];
    tests.depthCompareFunction = MTLCompareFunctionLess;
    tests.depthWriteEnabled = YES;
    auto depthState = [device newDepthStencilStateWithDescriptor:tests];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto bindings = table(device, 4, 0, 0);
    [bindings setAddress:vertex.gpuAddress atIndex:0];
    auto allocator = [device newCommandAllocator];
    auto buffer = [device newCommandBuffer];
    const auto drawWith = [&](id<MTLRenderPipelineState> pipeline, bool deep) {
        [buffer beginCommandBufferWithAllocator:allocator];
        auto encoder = [buffer renderCommandEncoderWithDescriptor:fill([MTL4RenderPassDescriptor new], deep)];
        [encoder setRenderPipelineState:pipeline];
        if (deep)
            [encoder setDepthStencilState:depthState];
        [encoder setArgumentTable:bindings atStages:MTLRenderStageVertex];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [buffer endCommandBuffer];
        return commit(queue, {buffer});
    };
    const auto asMetal3 = [&](const char* what, id<MTLRenderPipelineState> pipeline, id<MTLRenderPipelineState> reference, bool deep) {
        const auto draw3 = [&] {
            auto commands = [[device newCommandQueue] commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:fill([MTLRenderPassDescriptor renderPassDescriptor], deep)];
            [encoder setRenderPipelineState:reference];
            if (deep)
                [encoder setDepthStencilState:depthState];
            [encoder setVertexBuffer:vertex offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            finish(commands);
        };
        const auto one = watch(false, draw3), two = watch(false, draw3);
        same(one, two, watch(false, [&] { ok(drawWith(pipeline, deep), what); }), what);
    };

    // --- One descriptor, passes with and without depth, and its reflection.
    auto* plain = descriptor();
    plain.options = [MTL4PipelineOptions new];
    plain.options.shaderReflection = MTL4ShaderReflectionBindingInfo;
    plain.label = @"plain";
    auto pipeline = build(plain);
    asMetal3("a pipeline without depth", pipeline, build3(false, {}), false);
    asMetal3("the same in a depth pass", pipeline, build3(true, {}), true);
    asMetal3("and without again", pipeline, build3(false, {}), false);
    require([pipeline.label isEqualToString:@"plain"] && pipeline.device == device, "dm224 label and device");
    require(((id (*)(id, SEL))objc_msgSend)(pipeline, sel_registerName("reflection")) != nil, "dm224 reflection that was asked for");
    require(((id (*)(id, SEL))objc_msgSend)(build(descriptor()), sel_registerName("reflection")) == nil, "dm224 and only then");

    // --- Fixed blend state.
    auto* blended = descriptor();
    blended.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    blended.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    blended.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    blended.colorAttachments[0].writeMask = MTLColorWriteMaskRed;
    const Blend over{true, MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLColorWriteMaskRed};
    asMetal3("blending", build(blended), build3(false, over), false);

    // --- Open colour state.
    auto* open = descriptor();
    open.colorAttachments[0].pixelFormat = MTLPixelFormatUnspecialized;
    open.colorAttachments[0].blendingState = MTL4BlendStateUnspecialized;
    open.colorAttachments[0].writeMask = MTLColorWriteMaskUnspecialized;
    auto general = build(open);
    const auto unresolved = drawWith(general, false);
    require(unresolved.feedbacks == 1 && [unresolved.error.localizedDescription containsString:@"unspecialized pixel format"],
            "dm224 an open pixel format cannot draw");
    MTL4RenderPipelineDescriptor* values = (MTL4RenderPipelineDescriptor*)[general newRenderPipelineDescriptorForSpecialization];
    require([values isKindOfClass:MTL4RenderPipelineDescriptor.class] &&
            values.colorAttachments[0].pixelFormat == MTLPixelFormatUnspecialized, "dm224 the descriptor for a specialization");
    values.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    values.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    values.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    values.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    values.colorAttachments[0].writeMask = MTLColorWriteMaskRed;
    auto special = [compiler newRenderPipelineStateBySpecializationWithDescriptor:values pipeline:general error:&error];
    require(special != nil && !error, error.localizedDescription.UTF8String ?: "dm224 specialization");
    asMetal3("a specialized pipeline", special, build3(false, over), false);
    asMetal3("a specialized pipeline with depth", special, build3(true, over), true);
    // Only what was open: the first descriptor's mask stays.
    auto* formatOnly = descriptor();
    formatOnly.colorAttachments[0].pixelFormat = MTLPixelFormatUnspecialized;
    formatOnly.colorAttachments[0].writeMask = MTLColorWriteMaskGreen;
    auto half = build(formatOnly);
    values = (MTL4RenderPipelineDescriptor*)[half newRenderPipelineDescriptorForSpecialization];
    values.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    values.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    values.colorAttachments[0].blendingState = MTL4BlendStateEnabled;
    special = [compiler newRenderPipelineStateBySpecializationWithDescriptor:values pipeline:half error:&error];
    require(special != nil, "dm224 specialize the format alone");
    asMetal3("closed state stays", special, build3(false, {.mask = MTLColorWriteMaskGreen}), false);

    // --- Specializations that cannot be.
    const auto refused = [&](const char* what, NSString* reason, id result, NSError* why) {
        if (result || ![why.localizedDescription containsString:reason])
            throw std::runtime_error(std::string("dm224 refuse ") + what + ": " + (why.localizedDescription.UTF8String ?: "no error"));
    };
    id none = [compiler newRenderPipelineStateBySpecializationWithDescriptor:values pipeline:pipeline error:&error];
    refused("nothing open", @"without unspecialized state", none, error);
    none = [compiler newRenderPipelineStateBySpecializationWithDescriptor:values pipeline:special error:&error];
    refused("specialized already", @"without unspecialized state", none, error);
    none = [compiler newRenderPipelineStateBySpecializationWithDescriptor:values pipeline:build3(false, {}) error:&error];
    refused("a Metal 3 pipeline", @"did not make", none, error);

    // --- Functions with constants, wrong names, bad source.
    auto* constants = [MTLFunctionConstantValues new];
    const float level = .5f;
    [constants setConstantValue:&level type:MTLDataTypeFloat atIndex:0];
    auto* leveled = [MTL4SpecializedFunctionDescriptor new];
    leveled.functionDescriptor = named(@"leveled");
    leveled.constantValues = constants;
    auto* withConstant = descriptor();
    withConstant.fragmentFunctionDescriptor = leveled;
    ok(drawWith(build(withConstant), false), "a specialized function");
    none = [compiler newRenderPipelineStateWithDescriptor:descriptor(@"nobody") compilerTaskOptions:nil error:&error];
    refused("a function the library has not", @"no function nobody", none, error);
    none = [compiler newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor*)nil compilerTaskOptions:nil error:&error];
    refused("no descriptor", @"missing", none, error);
    none = [compiler newRenderPipelineStateWithDescriptor:[MTL4MeshRenderPipelineDescriptor new] compilerTaskOptions:nil error:&error];
    refused("a mesh pipeline", @"not supported", none, error);
    none = [compiler newBinaryFunctionWithDescriptor:[MTL4BinaryFunctionDescriptor new] compilerTaskOptions:nil error:&error];
    refused("a binary function", @"not supported", none, error);
    auto* bad = [MTL4LibraryDescriptor new];
    bad.source = @"kernel void broken(";
    none = [compiler newLibraryWithDescriptor:bad error:&error];
    require(!none && error, "dm224 a source that does not compile has an error");
    none = [device newArchiveWithURL:[NSURL fileURLWithPath:@"/nonexistent"] error:&error];
    refused("an archive", @"not supported", none, error);

    // --- Compute, with reflection and as a task.
    auto* kernel = [MTL4ComputePipelineDescriptor new];
    kernel.computeFunctionDescriptor = named(@"fill");
    kernel.options = plain.options;
    auto fillPipeline = [compiler newComputePipelineStateWithDescriptor:kernel compilerTaskOptions:nil error:&error];
    require(fillPipeline != nil, error.localizedDescription.UTF8String ?: "dm224 compute pipeline");
    MTLComputePipelineReflection* reflection = ((id (*)(id, SEL))objc_msgSend)(fillPipeline, sel_registerName("reflection"));
    require(reflection.bindings.count == 1 && reflection.bindings[0].index == 3, "dm224 the kernel's reflection");
    auto out = [device newBufferWithLength:64 options:shared];
    [bindings setAddress:out.gpuAddress atIndex:3];
    const auto before = readStats();
    [buffer beginCommandBufferWithAllocator:allocator];
    auto encoder = [buffer computeCommandEncoder];
    [encoder setComputePipelineState:fillPipeline];
    [encoder setArgumentTable:bindings];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [encoder endEncoding];
    [buffer endCommandBuffer];
    ok(commit(queue, {buffer}), "the compiler's kernel");
    require(readStats().dispatches == before.dispatches + 1, "dm224 the kernel ran");

    struct Calls { std::atomic<unsigned> good{0}, bad{0}, wrong{0}; };
    auto calls = std::make_shared<Calls>();
    std::vector<id<MTL4CompilerTask>> tasks;
    for (unsigned i = 0; i < 24; ++i) {
        const bool fails = i % 3 == 2;
        const auto count = [calls, fails](id made, NSError* why) {
            if (bool(made) == fails || bool(why) != fails)
                ++calls->wrong;
            ++(made ? calls->good : calls->bad);
        };
        auto* d = descriptor(fails ? @"nobody" : @"paint");
        if (i & 1) {
            tasks.push_back([compiler newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil
                completionHandler:^(id<MTLRenderPipelineState> made, NSError* why) { count(made, why); }]);
        } else {
            auto* k = [MTL4ComputePipelineDescriptor new];
            k.computeFunctionDescriptor = named(fails ? @"nobody" : @"fill");
            tasks.push_back([compiler newComputePipelineStateWithDescriptor:k compilerTaskOptions:nil
                completionHandler:^(id<MTLComputePipelineState> made, NSError* why) { count(made, why); }]);
        }
        d.fragmentFunctionDescriptor = nil;   // the task has its own copy
    }
    for (id<MTL4CompilerTask> task : tasks) {
        [task waitUntilCompleted];
        require(task.status == MTL4CompilerTaskStatusFinished && task.compiler == compiler, "dm224 a finished task");
    }
    require(calls->good == 16 && calls->bad == 8 && !calls->wrong, "dm224 each task calls its handler once, with a result or an error");

    // --- A pipeline and what the compiler made for its passes go together.
    __weak id<MTLRenderPipelineState> gone;
    @autoreleasepool {
        auto shortLived = build(descriptor());
        ok(drawWith(shortLived, true), "a pipeline to let go of");
        gone = shortLived;
    }
    for (int i = 0; i < 1000 && gone; ++i)
        usleep(1000);
    require(!gone, "dm224 nothing keeps a pipeline after its commit");
    } else {
        throw std::runtime_error("dm224 needs macOS 26");
    }
}
