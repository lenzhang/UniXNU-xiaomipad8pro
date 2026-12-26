/* SPDX-License-Identifier: MIT */
// dm-211: residency is an allocation's, not one object's. A shader that takes a texture from an argument buffer finds it
// when the texture was declared, and also when another texture of the same surface, the parent of a view or the buffer
// under it was, or when a residency set of the command buffer or of the queue holds it (all measured on an M5, draws and
// kernels). It read the neutral zero image in those cases, without an error: a black picture. A texture nobody made
// resident still reads zero, and declaring one surface does not make another reachable.

static void dm211(id<MTLDevice> device, char**)
{
    using namespace dm188Fixture;
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        struct Bag { texture2d<float> t [[id(0)]]; };
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        vertex float4 moved(uint i [[vertex_id]], constant Bag& b [[buffer(0)]]) { return b.t.read(uint2(i, 0)); }
        fragment float4 white() { return 1; }
        fragment float4 bagged(constant Bag& b [[buffer(0)]]) { return b.t.read(uint2(1, 1)); }
        kernel void read(constant Bag& b [[buffer(0)]], device float4* o [[buffer(1)]]) { o[0] = b.t.read(uint2(1, 1)); })"
                                        options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm211 library");
    const auto pipeline = [&](NSString* vertex, NSString* fragment) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:vertex];
        desc.fragmentFunction = [library newFunctionWithName:fragment];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm211 pipeline");
        return state;
    };
    auto inFragment = pipeline(@"full", @"bagged"), inVertex = pipeline(@"moved", @"white");
    auto kernel = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"read"] error:&error];
    require(kernel, error.localizedDescription.UTF8String ?: "dm211 kernel");
    auto target = [device newTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 32, 32)];
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    desc.storageMode = MTLStorageModeShared;
    const auto surfaceTexture = [&](IOSurfaceRef surface) {
        id<MTLTexture> result = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        require(result, "dm211 surface texture");
        return result;
    };
    const auto newSurface = [] {
        return IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32,
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @128, (id)kIOSurfacePixelFormat: @(uint32_t('BGRA'))});
    };
    const auto address = [](id<MTLTexture> texture) {
        return uint64_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel_registerName("virtualAddress")));
    };
    // How many image descriptors a kernel's argument table holds: the neutral image's, and those of what it can reach.
    static size_t kernelImages;
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");

    enum { itself, twin, parent, under, commandSet, queueSet, other, nothing, uses };
    const char* const names[uses] = {"itself", "a twin of the surface", "the view's parent", "the buffer under it",
        "a set of the command buffer", "a set of the queue", "another surface", "nothing"};
    enum { fragments, vertices, kernels };
    size_t neutral = 0;
    // No address comes back during the test: the mock's list of sampled images can run past the end of a draw's heap into
    // the descriptors of an earlier one.
    auto* kept = [NSMutableArray array];
    for (const int stage : {fragments, vertices, kernels})
        for (int use = uses - 1; use >= 0; --use) @autoreleasepool {
            IOSurfaceRef surface = newSurface(), second = newSurface();
            require(surface && second, "dm211 surfaces");
            [kept addObjectsFromArray:@[CFBridgingRelease(surface), CFBridgingRelease(second)]];
            auto queue = [device newCommandQueue];
            auto buffer = [device newBufferWithLength:4096 options:shared];
            id<MTLTexture> texture = use == under ? [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:128] : surfaceTexture(surface);
            id<MTLTexture> named = use == parent ? [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm] : texture;
            require(texture && named, "dm211 texture");
            [kept addObjectsFromArray:@[texture, named]];
            id<MTLResource> declared = use == itself || use == parent ? (id<MTLResource>)texture : use == twin ? surfaceTexture(surface)
                : use == under ? (id<MTLResource>)buffer : use == other ? surfaceTexture(second) : nil;
            auto arguments = [device newBufferWithLength:8 options:shared], result = [device newBufferWithLength:16 options:shared];
            const auto handle = named.gpuResourceID;
            std::memcpy(arguments.contents, &handle, sizeof(handle));
            auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
            require(set, "dm211 residency set");
            [set addAllocation:texture];
            [set commit];
            if (use == queueSet)
                [queue addResidencySet:set];
            kernelImages = 0;
            if (stage == kernels)
                callback(+[](const piano::a830::detail::MockDispatch& d) { kernelImages = d.images.size(); });
            const auto found = run(queue, ^(id<MTLCommandBuffer> commands) {
                if (use == commandSet)
                    [commands useResidencySet:set];
                if (stage == kernels) {
                    auto encoder = [commands computeCommandEncoder];
                    [encoder setComputePipelineState:kernel];
                    [encoder setBuffer:arguments offset:0 atIndex:0];
                    [encoder setBuffer:result offset:0 atIndex:1];
                    if (declared)
                        [encoder useResource:declared usage:MTLResourceUsageRead];
                    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                    [encoder endEncoding];
                    return;
                }
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                [encoder setRenderPipelineState:stage == vertices ? inVertex : inFragment];
                if (stage == vertices)
                    [encoder setVertexBuffer:arguments offset:0 atIndex:0];
                else
                    [encoder setFragmentBuffer:arguments offset:0 atIndex:0];
                if (declared)
                    [encoder useResource:declared usage:MTLResourceUsageRead
                                  stages:stage == vertices ? MTLRenderStageVertex : MTLRenderStageFragment];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
            });
            const std::string name = std::string("dm211 ") + (stage == kernels ? "kernel" : stage == vertices ? "vertex" : "fragment") +
                " texture, declared: " + names[use];
            bool reached;
            if (stage == kernels) {
                callback(nullptr);
                if (use == nothing)
                    neutral = kernelImages;
                // `other` puts one more image into the table; whose it is, dm-201 shows by its texels.
                reached = kernelImages > neutral && use != other;
            } else {
                require(!found.empty(), (name + ": a draw").c_str());
                const auto& draw = found.back();
                const auto* end = draw.sampled + draw.sampledCount;
                reached = std::find(draw.sampled, end, address(named)) != end;
            }
            require(reached == (use < other), name.c_str());
        }
    printf("dm-211: a texture is reachable through whatever holds its memory, in draws and kernels\n");
}
