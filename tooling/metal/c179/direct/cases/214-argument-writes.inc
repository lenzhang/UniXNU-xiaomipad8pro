/* SPDX-License-Identifier: MIT */
// dm-214: a kernel can store to a texture it reaches through an argument buffer although no call named it: through a
// twin on the same surface, its heap, the buffer under it or a residency set. The command buffer writes it then: the
// CPU's reads wait for it, isWriteComplete says so, and a surface is not reported scheduled, which is when the display
// may take it, before the job is in the ring. A kernel or a draw that can only read makes nobody wait.
// The kernels run as in dm-213.

static void dm214(id<MTLDevice> device, char**)
{
    using namespace settledFixture;
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        struct Images { array<texture2d<uint>, 8> t [[id(0)]]; };
        struct Target { texture2d<uint, access::write> t [[id(0)]]; };
        kernel void load(constant Images& a [[buffer(0)]], device uint* out [[buffer(1)]], uint i [[thread_position_in_grid]])
        { out[i] = a.t[i].read(uint2(0)).x; }
        kernel void store(constant Target& a [[buffer(0)]]) { a.t.write(uint4(0x5707ed), uint2(0)); }
        kernel void direct(texture2d<uint> t [[texture(0)]], device uint* out [[buffer(0)]]) { out[0] = t.read(uint2(1, 0)).x; }
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        fragment float4 shown(constant Images& a [[buffer(0)]]) { return float4(a.t[0].read(uint2(0))); })" options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm214 library");
    const auto pipeline = [&](NSString* name) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [library newFunctionWithName:name];
        desc.supportIndirectCommandBuffers = YES;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm214 pipeline");
        return state;
    };
    auto load = pipeline(@"load"), store = pipeline(@"store"), direct = pipeline(@"direct");
    auto* drawing = [MTLRenderPipelineDescriptor new];
    drawing.vertexFunction = [library newFunctionWithName:@"full"];
    drawing.fragmentFunction = [library newFunctionWithName:@"shown"];
    drawing.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto shown = [device newRenderPipelineStateWithDescriptor:drawing error:&error];
    require(shown, error.localizedDescription.UTF8String ?: "dm214 render pipeline");
    auto target = [device newTextureWithDescriptor:dm188Fixture::describe(MTLPixelFormatBGRA8Unorm, 32, 32)];
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(kernel);
    std::shared_ptr<void> restore(nullptr, [=](void*) { callback(nullptr); });

    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const auto fill = [](id<MTLTexture> texture, uint32_t value) {
        require(texture, "dm214 texture");
        const std::vector<uint32_t> texels(64 * 64, value);
        [texture replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:texels.data() bytesPerRow:256];
        return texture;
    };
    const auto texel = [](id<MTLTexture> texture, NSUInteger x) {
        uint32_t value = 0;
        [texture getBytes:&value bytesPerRow:4 fromRegion:MTLRegionMake2D(x, 0, 1, 1) mipmapLevel:0];
        return value;
    };
    const auto written = [](id<MTLResource> resource) {
        return ((BOOL (*)(id, SEL))objc_msgSend)(resource, sel_registerName("isWriteComplete"));
    };
    const auto newSurface = [] {
        return (IOSurfaceRef)CFAutorelease(IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @64,
            (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256}));
    };
    unsigned failures = 0;
    const auto expect = [&](bool passed, const std::string& what) {
        if (!passed)
            std::printf("dm214 FAILED: %s\n", what.c_str()), ++failures;
    };

    enum { twin, under, heaped, commandSet, queueSet, ways };
    const char* const names[ways] = {"a twin of the declared texture", "a texture of the declared buffer", "a texture of a declared heap",
        "a texture of a set of the command buffer", "a texture of a set of the queue"};
    enum { stores, storesIndirect, loads, draws, kinds };
    const char* const does[kinds] = {" that a kernel stores to", " that an indirect kernel stores to", " that a kernel reads", " that a draw reads"};
    for (int way = 0; way < ways; ++way)
        for (int kind = 0; kind < kinds; ++kind) @autoreleasepool {
            const std::string what = std::string(names[way]) + does[kind];
            const bool writes = kind == stores || kind == storesIndirect;
            IOSurfaceRef surface = way == twin ? newSurface() : nullptr;
            auto buffer = way == under ? [device newBufferWithLength:64 * 256 options:shared] : nil;
            id<MTLHeap> heap = nil;
            if (way == heaped) {
                auto* spec = [MTLHeapDescriptor new];
                spec.size = 1 << 20;
                spec.storageMode = MTLStorageModeShared;
                heap = [device newHeapWithDescriptor:spec];
                (void)[heap newTextureWithDescriptor:desc];   // the start of the heap
            }
            auto texture = fill(surface ? [device newTextureWithDescriptor:desc iosurface:surface plane:0]
                              : buffer ? [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:256]
                              : heap ? [heap newTextureWithDescriptor:desc] : [device newTextureWithDescriptor:desc], 0x71);
            auto unrelated = fill([device newTextureWithDescriptor:desc], 0x72);
            id<MTLResource> declared = surface ? (id<MTLResource>)[device newTextureWithDescriptor:desc iosurface:surface plane:0] : buffer;
            auto handles = [device newBufferWithLength:8 * slots options:shared], out = [device newBufferWithLength:4 * slots options:shared];
            const auto id = texture.gpuResourceID;
            (void)unrelated.gpuResourceID;
            std::memcpy(handles.contents, &id, sizeof(id));

            auto queue = [device newCommandQueue];
            auto gate = [device newSharedEvent];
            auto commands = [queue commandBuffer];
            if (way == commandSet || way == queueSet) {
                auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
                [set addAllocation:texture];
                [set commit];
                if (way == queueSet)
                    [queue addResidencySet:set];
                else
                    [commands useResidencySet:set];
            }
            [commands encodeWaitForEvent:gate value:1];
            if (kind == draws) {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                [encoder setRenderPipelineState:shown];
                [encoder setFragmentBuffer:handles offset:0 atIndex:0];
                if (declared)
                    [encoder useResource:declared usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
                if (heap)
                    [encoder useHeap:heap stages:MTLRenderStageFragment];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
            } else {
                auto encoder = [commands computeCommandEncoder];
                if (declared)
                    [encoder useResource:declared usage:MTLResourceUsageRead];
                if (heap)
                    [encoder useHeap:heap];
                if (kind == storesIndirect) {
                    auto* spec = [MTLIndirectCommandBufferDescriptor new];
                    spec.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
                    spec.inheritBuffers = NO;
                    spec.inheritPipelineState = NO;
                    spec.maxKernelBufferBindCount = 1;
                    auto icb = [device newIndirectCommandBufferWithDescriptor:spec maxCommandCount:1 options:shared];
                    auto command = [icb indirectComputeCommandAtIndex:0];
                    [command setComputePipelineState:store];
                    [command setKernelBuffer:handles offset:0 atIndex:0];
                    [command concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                    [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
                } else {
                    [encoder setComputePipelineState:kind == stores ? store : load];
                    [encoder setBuffer:handles offset:0 atIndex:0];
                    if (kind == loads)
                        [encoder setBuffer:out offset:0 atIndex:1];
                    [encoder dispatchThreads:MTLSizeMake(kind == loads ? slots : 1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                }
                [encoder endEncoding];
            }
            [commands commit];

            // The gate is shut. A heap in use and whatever a compute encoder declares count as written, whatever
            // the shader does (directDeclaredSnapshot).
            const bool exact = way != heaped && (kind != loads || !declared);
            if (writes || exact)
                expect(written(texture) == !writes, what + ": isWriteComplete");
            expect(!resourceComplete(texture), what + ": isComplete");
            expect(written(unrelated) && resourceComplete(unrelated), what + ": another texture is idle");
            std::atomic<bool> done{false};
            uint32_t read = 0;
            std::thread reader([&] {
                @autoreleasepool {
                    read = texel(texture, 0);
                    done = true;
                }
            });
            if (writes)
                usleep(20000);
            else if (exact)
                for (unsigned i = 0; i < 500 && !done; ++i)
                    usleep(10000);
            if (writes || exact)
                expect(done == !writes, what + (writes ? ": getBytes waits for the store" : ": getBytes does not wait"));
            gate.signaledValue = 1;
            reader.join();
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusCompleted, "dm214 command buffer");
            expect(read == (writes ? stored : 0x71), what + ": what getBytes read");
            expect(texel(texture, 0) == (writes ? stored : 0x71) && texel(texture, 1) == 0x71 && texel(unrelated, 0) == 0x72,
                   what + ": the stored texel, the one beside it and another texture");
            if (surface) {
                expect(*static_cast<const uint32_t*>(IOSurfaceGetBaseAddress(surface)) == (writes ? stored : 0x71), what + ": the surface");
                expect(written(declared), what + ": the declared twin is idle again");
            }
        }

    // A surface whose rows the texture unit cannot address: the kernels of an encoder share one copy of it, filled before
    // the first of them, whichever way that one reaches it, and written back when one of them can store to it.
    for (const bool writes : {false, true})
        for (const bool bound : {false, true}) @autoreleasepool {
            const std::string what = std::string(" (") + (writes ? "a store" : "a read") + " through a set" +
                                     (bound ? ", then a kernel that binds it)" : ")");
            auto narrow = (IOSurfaceRef)CFAutorelease(IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @64,
                (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @272}));
            require(IOSurfaceGetBytesPerRow(narrow) == 272, "dm214 surface pitch");
            auto* texels = static_cast<uint32_t*>(IOSurfaceGetBaseAddress(narrow));
            for (unsigned i = 0; i < 64 * 68; ++i)
                texels[i] = 0x74;
            auto texture = [device newTextureWithDescriptor:desc iosurface:narrow plane:0];
            auto handles = [device newBufferWithLength:8 * slots options:shared], out = [device newBufferWithLength:4 * slots options:shared];
            const auto id = texture.gpuResourceID;
            std::memcpy(handles.contents, &id, sizeof(id));
            auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
            [set addAllocation:texture];
            [set commit];
            auto commands = [[device newCommandQueue] commandBuffer];
            [commands useResidencySet:set];
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:writes ? store : load];
            [encoder setBuffer:handles offset:0 atIndex:0];
            if (!writes)
                [encoder setBuffer:out offset:0 atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(writes ? 1 : slots, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            if (bound) {
                [encoder setComputePipelineState:direct];
                [encoder setTexture:texture atIndex:0];
                [encoder setBuffer:[device newBufferWithLength:16 options:shared] offset:0 atIndex:0];
                [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            }
            [encoder endEncoding];
            finish(commands);
            if (!writes)
                expect(*static_cast<const uint32_t*>(out.contents) == 0x74, "what the kernel read of a narrow surface" + what);
            expect(texels[0] == (writes ? stored : 0x74) && texels[1] == 0x74 && texels[64] == 0x74 && texels[68] == 0x74,
                   "the texels and the padding of a narrow surface" + what);
        }

    // The display's side: while the storing job is being submitted, its command buffer is not yet scheduled.
    for (const bool set : {false, true}) @autoreleasepool {
        IOSurfaceRef surface = newSurface();
        auto declared = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        auto texture = fill([device newTextureWithDescriptor:desc iosurface:surface plane:0], 0x73);
        auto handles = [device newBufferWithLength:8 * slots options:shared];
        const auto id = texture.gpuResourceID;
        std::memcpy(handles.contents, &id, sizeof(id));
        auto commands = [[device newCommandQueue] commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:store];
        [encoder setBuffer:handles offset:0 atIndex:0];
        if (!set)
            [encoder useResource:declared usage:MTLResourceUsageRead];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        if (set) {
            auto held = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
            [held addAllocation:texture];
            [held commit];
            [commands useResidencySet:held];
        }
        __block MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
        during = ^{ status = commands.status; };
        finish(commands);
        expect(status == MTLCommandBufferStatusCommitted, std::string("a surface stored to is not reported scheduled early, ") +
               (set ? "through a set" : "through its twin") + ": status " + std::to_string(status));
    }

    callback(nullptr);
    require(!failures, "dm214 what an argument buffer's kernel can store to counts as written");
    printf("dm-214: stores through argument buffers hold the CPU and the display back\n");
}
