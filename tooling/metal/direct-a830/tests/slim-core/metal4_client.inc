/* SPDX-License-Identifier: MIT */
// A Vulkan driver over Metal 4, as Mesa's KosmicKrisp calls it (src/kosmickrisp/bridge of the pinned Mesa: placement
// heaps, MSL 3.2 through MTL4Compiler, buffers by address in one argument table, textures by gpuResourceID in memory).
// Direct has no dependency on it: these are the Metal calls alone. Three things of it no other case has:
//   - VkPipelineRasterizationStateCreateInfo.rasterizerDiscardEnable is rasterizationEnabled = NO,
//   - a swapchain's image is made as a render target only, and then sampled through its handle,
//   - a fragment function that reads its attachment does so in the order of the primitives, and the device says that.
namespace metal4Client {

const char* const kSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Root { device uint* seen; ulong image; };\n"
    "struct Images { texture2d<float> image; };\n"
    "vertex float4 corner(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
    "vertex float4 stored(uint i [[vertex_id]], constant Root& root [[buffer(0)]]) {\n"
    "    root.seen[i] = i + 1; return float4(0, 0, 0, 1); }\n"
    "fragment float4 red() { return float4(1, 0, 0, 1); }\n"
    "fragment float4 copied(float4 at [[position]], constant Images& images [[buffer(0)]]) {\n"
    "    constexpr sampler closest(filter::nearest); return images.image.sample(closest, at.xy / 16); }\n"
    "fragment float4 mixed(float4 under [[color(0), raster_order_group(0)]]) { return under * 0.5 + 0.25; }\n";

// The number of failures.
API_AVAILABLE(macos(26.0)) unsigned run(id<MTLDevice> device)
{
    using glMixed::check;
    unsigned failures = 0;
    require([device supportsFamily:MTLGPUFamilyMetal4], "metal4-client: the device is not Metal 4");
    NSError* error = nil;
    const auto must = [&](id made, const char* what) {
        if (!made)
            throw std::runtime_error(std::string("metal4-client: ") + what + ": " +
                                     (error.localizedDescription.UTF8String ?: "nil"));
        return made;
    };
    id<MTL4Compiler> compiler = must([device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error], "compiler");
    auto* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_2;
    auto* source = [MTL4LibraryDescriptor new];
    source.source = @(kSource);
    source.options = options;
    id<MTLLibrary> library = must([compiler newLibraryWithDescriptor:source error:&error], "library");
    const auto pipeline = [&](const char* vertex, const char* fragment, bool rasterize) -> id<MTLRenderPipelineState> {
        const auto function = [&](const char* name) {
            auto* desc = [MTL4LibraryFunctionDescriptor new];
            desc.name = @(name);
            desc.library = library;
            return desc;
        };
        auto* desc = [MTL4RenderPipelineDescriptor new];
        desc.vertexFunctionDescriptor = function(vertex);
        desc.fragmentFunctionDescriptor = function(fragment);
        desc.rasterizationEnabled = rasterize;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        return [compiler newRenderPipelineStateWithDescriptor:desc compilerTaskOptions:nil error:&error];
    };

    auto* image = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16
                                                                 mipmapped:NO];
    image.usage = MTLTextureUsageRenderTarget;
    image.resourceOptions = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    const MTLSizeAndAlign place = [device heapTextureSizeAndAlignWithDescriptor:image];
    const auto up = [](NSUInteger size, NSUInteger align) { return (size + align - 1) / align * align; };
    const NSUInteger second = up(place.size, place.align), memory = up(second + place.size, 65536);
    auto* heapDescriptor = [MTLHeapDescriptor new];
    heapDescriptor.type = MTLHeapTypePlacement;
    heapDescriptor.resourceOptions = image.resourceOptions;
    heapDescriptor.size = memory + 65536;
    id<MTLHeap> heap = must([device newHeapWithDescriptor:heapDescriptor], "placement heap");
    id<MTLTexture> chain = must([heap newTextureWithDescriptor:image offset:0], "swapchain image");
    id<MTLTexture> screen = must([heap newTextureWithDescriptor:image offset:second], "drawable");
    id<MTLBuffer> buffer = must([heap newBufferWithLength:4096 options:image.resourceOptions offset:memory], "buffer");
    id<MTLTexture> view = must([chain newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                        textureType:MTLTextureType2DArray levels:NSMakeRange(0, 1)
                                                             slices:NSMakeRange(0, 1)], "view");
    const uint64_t handle = chain.gpuResourceID._impl;
    check(handle && view.gpuResourceID._impl && handle != view.gpuResourceID._impl,
          "a render target without the read usage has a handle, and its view another", failures);
    auto* words = static_cast<uint64_t*>(buffer.contents);
    words[0] = buffer.gpuAddress + 1024;
    words[1] = handle;

    auto* setDescriptor = [MTLResidencySetDescriptor new];
    id<MTLResidencySet> set = must([device newResidencySetWithDescriptor:setDescriptor error:&error], "residency set");
    [set addAllocation:heap];
    [set commit];
    id<MTL4CommandQueue> queue = must([device newMTL4CommandQueue], "queue");
    [queue addResidencySet:set];
    auto* tableDescriptor = [MTL4ArgumentTableDescriptor new];
    tableDescriptor.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = must([device newArgumentTableWithDescriptor:tableDescriptor error:&error], "argument table");

    id<MTLRenderPipelineState> clear = must(pipeline("corner", "red", true), "pipeline");
    id<MTLRenderPipelineState> present = must(pipeline("corner", "copied", true), "sampling pipeline");
    id<MTLRenderPipelineState> discard = pipeline("stored", "red", false);
    check(pipeline("corner", "mixed", true) != nil &&
              reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(
                  device, sel_registerName("supportsRasterOrderGroupsColorAttachment")),
          "reading the attachment is ordered, and the device says so", failures);
    check(discard != nil, "rasterizerDiscardEnable makes a Metal 4 pipeline", failures);
    if (!discard)
        printf("     %s\n", error.localizedDescription.UTF8String ?: "");

    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    const size_t start = glMixed::recorded();
    [commands beginCommandBufferWithAllocator:allocator];
    const auto pass = [&](id<MTLTexture> target, auto draw) {
        auto* desc = [MTL4RenderPassDescriptor new];
        desc.colorAttachments[0].texture = target;
        desc.colorAttachments[0].loadAction = MTLLoadActionClear;
        desc.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:desc];
        [encoder barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll
                       visibilityOptions:MTL4VisibilityOptionResourceAlias];
        draw(encoder);
        [encoder endEncoding];
    };
    pass(chain, [&](id<MTL4RenderCommandEncoder> encoder) {
        if (discard) {
            [table setAddress:buffer.gpuAddress atIndex:0];
            [encoder setArgumentTable:table atStages:MTLRenderStageVertex | MTLRenderStageFragment];
            [encoder setRenderPipelineState:discard];
            [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];
        }
        [encoder setRenderPipelineState:clear];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    });
    pass(screen, [&](id<MTL4RenderCommandEncoder> encoder) {
        [table setAddress:buffer.gpuAddress + 8 atIndex:0];
        [encoder setArgumentTable:table atStages:MTLRenderStageVertex | MTLRenderStageFragment];
        [encoder setRenderPipelineState:present];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    });
    [commands endCommandBuffer];
    __block bool answered = false, refused = false;
    auto* commit = [MTL4CommitOptions new];
    [commit addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
      answered = true;
      refused = feedback.error != nil;
      if (refused)
          printf("     %s\n", feedback.error.localizedDescription.UTF8String ?: "");
    }];
    id<MTLSharedEvent> event = [device newSharedEvent];
    [queue commit:&commands count:1 options:commit];
    [queue signalEvent:event value:1];
    check([event waitUntilSignaledValue:1 timeoutMS:20000], "the queue signals after the work", failures);
    for (unsigned wait = 0; wait < 200 && !answered; ++wait)
        usleep(10000); // the handler runs on a queue of its own
    check(answered && !refused, "the work is committed without an error", failures);

    const glMixed::Walk walk(start);
    const size_t draws = discard ? 3 : 2;
    check(walk.draws.size() == draws, "every draw of the client is one draw of the stream", failures);
    if (walk.draws.size() == draws) {
        if (discard)
            check(walk.draws[0].reg(0x930d) & 4, "the discarding draw rasterizes nothing", failures);
        check(!(walk.draws[draws - 2].reg(0x930d) & 4) && !(walk.draws[draws - 1].reg(0x930d) & 4),
              "the draws after it do", failures);
    }
    printf("metal4-client: %u failure(s)\n", failures);
    return failures;
}

} // namespace metal4Client
