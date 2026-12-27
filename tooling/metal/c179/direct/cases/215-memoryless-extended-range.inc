/* SPDX-License-Identifier: MIT */
// dm-215: memoryless render targets of the extended-range formats (MTL 550-555) and the one-plane video formats (501, 504,
// 562). Apple's device makes each of them, on this Mac's GPU too. RenderBox draws widgets and the lock screen's clock through
// a memoryless 550. Such a target is kept as its companion's 16 bits per channel and the pass must really have it: the mock
// reports each draw's colour target. The pixels are the rows fetch.55x and msaa.55x of
// tooling/conformance/metalmatrix/mlcases.m, on a tablet.

static void dm215(id<MTLDevice> device, char** argv)
{
    using namespace dm188Fixture;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    constexpr NSUInteger side = 64;
    const auto spec = [&](NSUInteger format, NSUInteger samples, NSUInteger layers, MTLStorageMode storage) {
        auto* desc = describe(format, side, side, samples);
        if (layers > 1)
            desc.textureType = samples > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray;
        desc.arrayLength = layers;
        desc.storageMode = storage;
        desc.usage = MTLTextureUsageRenderTarget;
        return desc;
    };
    const auto memoryless = [&](NSUInteger format, NSUInteger samples = 1, NSUInteger layers = 1, id<MTLHeap> heap = nil) {
        const auto before = readStats().boAllocatedBytes;
        auto* desc = spec(format, samples, layers, MTLStorageModeMemoryless);
        auto texture = heap ? [heap newTextureWithDescriptor:desc] : [device newTextureWithDescriptor:desc];
        if (!texture)
            fprintf(stderr, "dm215 format %lu, %lu samples, %lu layers%s\n", (unsigned long)format, (unsigned long)samples,
                    (unsigned long)layers, heap ? ", heap" : "");
        require(texture, "dm215 a memoryless target is made");
        require(texture.pixelFormat == format && texture.storageMode == MTLStorageModeMemoryless && !texture.allocatedSize &&
                !heap.usedSize && readStats().boAllocatedBytes == before, "dm215 a memoryless target has no storage");
        return texture;
    };
    const auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const auto pipeline = [&](NSString* vs, NSString* fs, MTLRenderPassDescriptor* pass) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:vs];
        d.fragmentFunction = [shaders newFunctionWithName:fs];
        for (NSUInteger i = 0; i < 2; ++i)
            if (auto texture = pass.colorAttachments[i].texture) {
                d.colorAttachments[i].pixelFormat = texture.pixelFormat;
                d.rasterSampleCount = texture.sampleCount;
            }
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        auto* v = [MTLVertexDescriptor new];
        v.attributes[0].format = MTLVertexFormatFloat4;
        v.attributes[3].format = MTLVertexFormatFloat2;
        v.attributes[3].offset = 16;
        v.layouts[0].stride = sizeof(Vertex);
        d.vertexDescriptor = v;
        NSError* error = nil;
        auto state = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm215 pipeline");
        return state;
    };
    const auto attach = [](MTLRenderPassDescriptor* pass, NSUInteger i, id<MTLTexture> texture, MTLStoreAction store) {
        pass.colorAttachments[i].texture = texture;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = store;
    };
    const auto encode = [&](id<MTLCommandBuffer> commands, MTLRenderPassDescriptor* pass, NSArray<NSString*>* fragments, NSString* vs) {
        const std::array<float, 4> zero{};
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if (!encoder)
            return;
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder setVertexBytes:zero.data() length:sizeof(zero) atIndex:1];
        for (NSString* fs in fragments) {
            [encoder setRenderPipelineState:pipeline(vs, fs, pass)];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding];
    };
    const auto draws = [&](MTLRenderPassDescriptor* pass, NSArray<NSString*>* fragments, NSString* vs = @"mesh_vs") {
        return run(queue, ^(id<MTLCommandBuffer> commands) { encode(commands, pass, fragments, vs); });
    };
    const auto fails = [&](MTLRenderPassDescriptor* pass, const char* what) {
        auto commands = [queue commandBuffer];
        encode(commands, pass, @[@"flat_fs"], @"mesh_vs");
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, what);
    };
    auto* heapSpec = [MTLHeapDescriptor new];
    heapSpec.size = 1 << 20;
    heapSpec.storageMode = MTLStorageModePrivate;
    auto heap = [device newHeapWithDescriptor:heapSpec];

    for (NSUInteger format : {550, 551, 552, 553, 554, 555, 501, 504, 562}) {
        // Alone in its pass: a target of 16 bits per channel, and nothing encoded behind it.
        for (id<MTLTexture> target : {memoryless(format), memoryless(format, 1, 1, heap)}) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            attach(pass, 0, target, MTLStoreActionDontCare);
            const auto one = draws(pass, @[@"flat_fs"]);
            expect(one.size() == 1 && one[0].target && one[0].targetPitch >= side * 8, "dm215 the pass has its memoryless colour", one);
        }
        // Written by one draw and fetched by the next, beside a target with memory, layered too.
        for (const NSUInteger layers : {1, 3}) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            attach(pass, 0, [device newTextureWithDescriptor:spec(MTLPixelFormatBGRA8Unorm, 1, layers, MTLStorageModePrivate)], MTLStoreActionStore);
            attach(pass, 1, memoryless(format, 1, layers), MTLStoreActionDontCare);
            pass.renderTargetArrayLength = layers > 1 ? layers : 0;
            const auto fetched = draws(pass, @[@"flat_fs", @"backdrop_copy_fs", @"backdrop_use_fs"], layers > 1 ? @"layered_vs" : @"mesh_vs");
            expect(!fetched.empty(), "dm215 a fetched memoryless colour", fetched);
        }
        // What has no memory is neither loaded nor stored.
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        attach(pass, 0, memoryless(format), MTLStoreActionStore);
        fails(pass, "dm215 Store of a memoryless colour");
        attach(pass, 0, memoryless(format), MTLStoreActionDontCare);
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        fails(pass, "dm215 Load of a memoryless colour");
    }
    puts("dm-215: memoryless extended-range and one-plane video targets, of a heap too, are drawn, fetched and never stored");

    // Four memoryless samples resolve into a texture with memory, whose planes are encoded after the pass.
    for (NSUInteger format : {550, 551, 552, 553, 554, 555}) {
        const size_t planes = format < 552 ? 2 : 1;
        auto resolved = [device newTextureWithDescriptor:spec(format, 1, 1, MTLStorageModePrivate)];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        attach(pass, 0, memoryless(format, 4), MTLStoreActionMultisampleResolve);
        pass.colorAttachments[0].resolveTexture = resolved;
        const auto all = draws(pass, @[@"flat_fs"]);
        expect(all.size() == 1 + planes && all[0].samples == 4, "dm215 a memoryless multisample colour resolves", all);
        for (size_t i = 1; i <= planes; ++i)
            expect(all[i].samples == 1 && all[i].sampledCount && all[i].target != all[0].target, "dm215 the resolve is encoded", all);
        pass.colorAttachments[0].resolveTexture = memoryless(format);
        fails(pass, "dm215 resolve into a memoryless texture");
    }
    puts("dm-215: memoryless multisample extended-range colours resolve and are encoded");

    // Two-plane YCbCr and RGB live over an IOSurface only, as on Apple's device.
    for (NSUInteger format : {500, 505, 508, 540, 543})
        require(![device newTextureWithDescriptor:spec(format, 1, 1, MTLStorageModeMemoryless)], "dm215 two-plane format without a surface");
    puts("dm-215: a memoryless two-plane video format is refused");
}
