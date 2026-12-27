/* SPDX-License-Identifier: MIT */
// Shadow lookups outside a draw's own slots: in kernels, and in either stage through an argument buffer. Metal has
// one sampler object for all of them, whose descriptor states the comparison (TEX_SAMP_1 bits 28:26, a8xx_descriptors.xml),
// so a pipeline has to compile and its work has to hand the hardware the function the program or the sampler names.
namespace comparedSamplers {

const char* const kSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Shadow { depth2d<float> image; sampler how; };\n"
    "kernel void slot(depth2d<float> image [[texture(0)]], sampler how [[sampler(0)]], device float* out [[buffer(0)]]) {\n"
    "    *out = image.sample_compare(how, float2(0.5), 0.5, level(0)); }\n"
    "kernel void gathered(depth2d<float> image [[texture(0)]], sampler how [[sampler(0)]], device float4* out [[buffer(0)]]) {\n"
    "    *out = image.gather_compare(how, float2(0.5), 0.5); }\n"
    "kernel void stated(depth2d<float> image [[texture(0)]], device float* out [[buffer(0)]]) {\n"
    "    constexpr sampler how(filter::linear, compare_func::greater_equal, address::clamp_to_border,\n"
    "                          border_color::opaque_white);\n"
    "    *out = image.sample_compare(how, float2(0.5), 0.5, level(0)); }\n"
    "kernel void argument(constant Shadow& shadow [[buffer(1)]], device float* out [[buffer(0)]]) {\n"
    "    *out = shadow.image.sample_compare(shadow.how, float2(0.5), 0.5, level(0)); }\n"
    "vertex float4 corner(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
    "fragment float4 drawn(constant Shadow& shadow [[buffer(1)]]) {\n"
    "    return shadow.image.sample_compare(shadow.how, float2(0.5), 0.5); }\n";

std::vector<uint32_t> words; // TEX_SAMP_1 of every sampler descriptor of the work just done
std::vector<uint32_t> firsts; // and TEX_SAMP_0

// The number of failures.
unsigned run(id<MTLDevice> device)
{
    using glMixed::check;
    unsigned failures = 0;
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "compared-samplers: library");
    auto* imageDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:4
                                                                              height:4 mipmapped:NO];
    imageDescriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    imageDescriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = [device newTextureWithDescriptor:imageDescriptor];
    auto* samplerDescriptor = [MTLSamplerDescriptor new];
    samplerDescriptor.compareFunction = MTLCompareFunctionLess;
    samplerDescriptor.supportArgumentBuffers = YES;
    id<MTLSamplerState> how = [device newSamplerStateWithDescriptor:samplerDescriptor];
    id<MTLBuffer> out = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> table = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    require(image && how && out && table, "compared-samplers: resources");
    auto* handles = static_cast<uint64_t*>(table.contents);
    handles[0] = image.gpuResourceID._impl;
    handles[1] = how.gpuResourceID._impl;
    id<MTLCommandQueue> queue = [device newCommandQueue];

    const auto finished = [&](id<MTLCommandBuffer> commands) {
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error)
            printf("     %s\n", commands.error.localizedDescription.UTF8String);
        return commands.status == MTLCommandBufferStatusCompleted && !commands.error;
    };
    // Every lookup of the work compares with `function`; the other descriptors are an argument heap's empty element.
    const auto compares = [&](uint32_t function) {
        const auto of = [](uint32_t word) { return word >> 26 & 7; };
        return std::any_of(words.begin(), words.end(), [&](uint32_t word) { return of(word) == function; }) &&
               std::all_of(words.begin(), words.end(), [&](uint32_t word) { return of(word) == function || !of(word); });
    };

    const auto observe = symbol<decltype(&::piano_phase3_host_completion)>("piano_phase3_host_completion");
    struct Kernel {
        const char* name;
        uint32_t function;
        const char* what;
    };
    for (const Kernel& kernel : {Kernel{"slot", 1, "a kernel compares through a sampler slot"},
                                 Kernel{"gathered", 1, "a kernel gathers four comparisons"},
                                 Kernel{"stated", 6, "a kernel compares as its constexpr sampler states"},
                                 Kernel{"argument", 1, "a kernel compares through an argument buffer"}}) {
        id<MTLComputePipelineState> pipeline =
            [device newComputePipelineStateWithFunction:[library newFunctionWithName:@(kernel.name)] error:&error];
        bool good = pipeline != nil;
        if (!good) {
            printf("     %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
        } else {
            words.clear();
            firsts.clear();
            observe(+[](const ::piano::a830::detail::MockDispatch& dispatch) {
                words.insert(words.end(), dispatch.sampler_lods.begin(), dispatch.sampler_lods.end());
                firsts.insert(firsts.end(), dispatch.samplers.begin(), dispatch.samplers.end());
            });
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setTexture:image atIndex:0];
            [encoder setSamplerState:how atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
            [encoder setBuffer:table offset:0 atIndex:1];
            [encoder useResource:image usage:MTLResourceUsageRead];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
            good = finished(commands) && compares(kernel.function);
            observe(nullptr);
        }
        check(good, kernel.what, failures);
        if (good && !strcmp(kernel.name, "stated"))
            check(firsts.size() == 1 && (firsts[0] >> 6 & 7) == 3, "and clamps to its border", failures); // WRAP_S
    }

    auto* pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"corner"];
    pipelineDescriptor.fragmentFunction = [library newFunctionWithName:@"drawn"];
    pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
    bool good = pipeline != nil;
    if (!good) {
        printf("     %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
    } else {
        const auto record = symbol<decltype(&::piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
        const auto draws = symbol<decltype(&::piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
        auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:16 height:16 mipmapped:NO];
        targetDescriptor.usage = MTLTextureUsageRenderTarget;
        targetDescriptor.storageMode = MTLStorageModePrivate;
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:targetDescriptor];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        record(true);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentBuffer:table offset:0 atIndex:1];
        [encoder useResource:image usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        good = finished(commands);
        std::array<DirectHostKernelDraw, 4> seen{};
        const size_t count = draws(seen.data(), seen.size());
        record(false);
        words.clear();
        for (size_t i = 0; count == 1 && i < seen[0].samplerCount; ++i)
            words.push_back(seen[0].samplers[i][1]);
        good = good && compares(1);
    }
    check(good, "a fragment function compares through an argument buffer", failures);
    printf("compared-samplers: %u failure(s)\n", failures);
    return failures;
}

} // namespace comparedSamplers
