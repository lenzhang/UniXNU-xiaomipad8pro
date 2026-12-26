/* SPDX-License-Identifier: MIT */
// dm-212: the textures an encoder's declarations reach come from an index by memory (W-247), not from a walk over every
// texture that has a handle. The index follows textures that come and go, on other memory at the same address or handle
// slot too; it keeps apart what lies side by side in one buffer or heap; and it holds while other threads create and
// destroy textures of the same surface. What each kernel reached, the statistics say. The group's counters for slots
// that have nothing at all are here as well.

static void dm212(id<MTLDevice> device, char** argv)
{
    reachFixture::open(argv);
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        struct Bag { texture2d<float> t [[id(0)]]; };
        kernel void read(constant Bag& b [[buffer(0)]], device float4* o [[buffer(1)]]) { o[0] = b.t.read(uint2(1, 1)); }
        kernel void plain(texture2d<float> t [[texture(0)]], device float4* o [[buffer(1)]]) { o[0] = t.read(uint2(1, 1)); }
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        fragment float4 slots(texture2d<float> t [[texture(0)]], constant float4& c [[buffer(3)]]) { return t.read(uint2(1, 1)) + c; })"
                                        options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm212 library");
    const auto kernel = [&](NSString* name) {
        auto state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm212 kernel");
        return state;
    };
    auto lookup = kernel(@"read"), slot = kernel(@"plain");
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    const auto newSurface = [] {
        return (IOSurfaceRef)IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32,
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @128, (id)kIOSurfacePixelFormat: @(uint32_t('BGRA'))});
    };
    const auto on = [&](IOSurfaceRef surface) { return [device newTextureWithDescriptor:desc iosurface:surface plane:0]; };
    auto queue = [device newCommandQueue];
    auto result = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    // One kernel that reads the handle of `named`.
    const auto dispatch = [&](id<MTLTexture> named, id<MTLResource> declared, id<MTLHeap> heap = nil, bool late = false) {
        auto arguments = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
        const auto handle = named.gpuResourceID;
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!late && named)
            std::memcpy(arguments.contents, &handle, sizeof(handle));
        [encoder setComputePipelineState:lookup];
        [encoder setBuffer:arguments offset:0 atIndex:0];
        [encoder setBuffer:result offset:0 atIndex:1];
        if (declared)
            [encoder useResource:declared usage:MTLResourceUsageRead];
        if (heap)
            [encoder useHeap:heap];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        if (late)
            std::memcpy(arguments.contents, &handle, sizeof(handle));
        finish(commands);
    };
    const auto check = [&](const char* what, const reachFixture::Counts& wanted, auto... use) {
        const auto before = reachFixture::counts();
        dispatch(use...);
        reachFixture::expect(reachFixture::counts(before), wanted, std::string("dm212 ") + what);
    };
    const reachFixture::Counts twin{{"implied_twin", 1}, {"implied_surface", 1}};

    IOSurfaceRef surfaces[2] = {newSurface(), newSurface()};
    require(surfaces[0] && surfaces[1], "dm212 surfaces");
    id<MTLTexture> first = on(surfaces[0]), second = on(surfaces[1]);
    for (unsigned i = 0; i < 40; ++i) @autoreleasepool {
        @autoreleasepool {
            auto gone = on(surfaces[i & 1]);
            (void)gone.gpuResourceID;   // into the index, and out of it again
        }
        auto texture = on(surfaces[~i & 1]);
        check("a texture in the place of a destroyed one, its surface declared", twin, texture, i & 1 ? first : second);
        check("a texture in the place of a destroyed one, the other's surface declared",
              {{"unreachable_kernel", 1}, {"unreachable_surface", 1}}, texture, i & 1 ? second : first);
    }

    auto buffer = [device newBufferWithLength:16384 options:MTLResourceStorageModeShared];
    const auto in = [&](NSUInteger offset) {
        auto texture = [buffer newTextureWithDescriptor:desc offset:offset bytesPerRow:128];
        require(texture, "dm212 buffer texture");
        (void)texture.gpuResourceID;
        return texture;
    };
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> low = in(0), high = in(8192), across = in(2048);
    check("a texture across the declared one's bytes", {{"implied_memory", 1}}, across, low);
    check("a texture beside the declared one", {{"implied_memory", 1}, {"unreachable_kernel", 1}, {"unreachable_sibling", 1}}, high, low);
    check("the buffer under three textures", {{"implied_memory", 3}}, high, buffer);

    auto* heapDesc = [MTLHeapDescriptor new];
    heapDesc.size = 1 << 20;
    heapDesc.storageMode = MTLStorageModeShared;
    id<MTLHeap> heap = [device newHeapWithDescriptor:heapDesc];
    id<MTLTexture> one = [heap newTextureWithDescriptor:desc], other = [heap newTextureWithDescriptor:desc];
    require(one && other, "dm212 heap textures");
    (void)one.gpuResourceID;
    (void)other.gpuResourceID;
    check("a texture of a declared heap", {}, one, nil, heap);
    check("a texture beside the declared one in its heap", {{"unreachable_kernel", 1}, {"unreachable_sibling", 1}}, one, other);

    check("a handle written after the dispatch was encoded", {}, first, first, nil, true);
    check("an empty handle", {{"empty", 1}}, nil, first);

    // Slots without a resource.
    auto before = reachFixture::counts();
    auto commands = [queue commandBuffer];
    auto compute = [commands computeCommandEncoder];
    [compute setComputePipelineState:slot];
    [compute setBuffer:result offset:0 atIndex:1];
    [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [compute endEncoding];
    finish(commands);
    reachFixture::expect(reachFixture::counts(before), {{"unbound_kernel_texture", 1}}, "dm212 a kernel without its texture");
    auto* pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"full"];
    pipeline.fragmentFunction = [library newFunctionWithName:@"slots"];
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    require(state, error.localizedDescription.UTF8String ?: "dm212 pipeline");
    before = reachFixture::counts();
    commands = [queue commandBuffer];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = second;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto render = [commands renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:state];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    finish(commands);
    reachFixture::expect(reachFixture::counts(before), {{"unbound_draw_texture", 1}, {"unbound_draw_buffer", 1}},
                         "dm212 a draw without its texture and buffer");

    before = reachFixture::counts();
    [[[library newFunctionWithName:@"read"] newArgumentEncoderWithBufferIndex:0] setTexture:first atIndex:0];
    reachFixture::expect(reachFixture::counts(before), {{"arguments_dropped", 1}}, "dm212 an argument encoder without its buffer");

    auto depth = [device newTextureWithDescriptor:[MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:YES]];
    before = reachFixture::counts();
    commands = [queue commandBuffer];
    auto blit = [commands blitCommandEncoder];
    [blit generateMipmapsForTexture:depth];
    [blit endEncoding];
    finish(commands);
    reachFixture::expect(reachFixture::counts(before), {{"mipmaps_skipped", 1}}, "dm212 mipmaps of a depth texture");

    // Textures of the surface in use come and go on other threads.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> churned{0};
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 3; ++t)
        threads.emplace_back([&, t] {
            while (!stop.load(std::memory_order_relaxed)) @autoreleasepool {
                id<MTLTexture> brief = t == 2 ? [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:128] : on(surfaces[t]);
                (void)brief.gpuResourceID;
                churned.fetch_add(1, std::memory_order_relaxed);
            }
        });
    before = reachFixture::counts();
    auto view = on(surfaces[0]);
    for (unsigned i = 0; i < 200 || churned.load(std::memory_order_relaxed) < 200; ++i) @autoreleasepool {
        dispatch(view, first);
    }
    stop = true;
    for (auto& thread : threads)
        thread.join();
    const auto after = reachFixture::counts(before);
    require(!after.contains("unreachable_kernel"), "dm212 a texture stays reachable while others come and go");
    CFRelease(surfaces[0]);
    CFRelease(surfaces[1]);
    printf("dm-212: %u textures came and went while the index was read\n", churned.load());
}
