/* SPDX-License-Identifier: MIT */
// dm-209: depth beside a stencil, every depth format x 1, 2, 4 and 8 samples x load x store x resolve action. An A830 never
// finishes a pass with a 16-bit depth buffer and a separate stencil plane (tablet rows cap.family.zs.d16.s8.4x and .1x,
// 2026-12-27): no draw may ask for that pair. Such a pass draws into 32-bit depth, and the draws around it move the samples
// the pass loads and stores, and resolve them. Every other combination keeps its one draw and its own format.

static void dm209(id<MTLDevice> device, char** argv)
{
    using namespace dm188Fixture;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const auto D16 = MTLPixelFormatDepth16Unorm, D32 = MTLPixelFormatDepth32Float, Packed = MTLPixelFormatDepth32Float_Stencil8;
    const auto S8 = MTLPixelFormatStencil8, None = MTLPixelFormatInvalid;
    struct Pair { MTLPixelFormat depth, stencil; };
    unsigned combinations = 0, replaced = 0;
    for (const Pair pair : {Pair{D16, S8}, Pair{D32, S8}, Pair{Packed, Packed}, Pair{D16, None}, Pair{D32, None}, Pair{None, S8}})
        for (NSUInteger samples : {1, 2, 4, 8}) {
            NSError* error = nil;
            auto* state = [MTLRenderPipelineDescriptor new];
            state.vertexFunction = [shaders newFunctionWithName:@"xr_vs"];
            state.rasterSampleCount = samples;
            state.depthAttachmentPixelFormat = pair.depth;
            state.stencilAttachmentPixelFormat = pair.stencil;
            id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:state error:&error];
            require(pipeline, error.localizedDescription.UTF8String ?: "dm209 pipeline");
            for (NSUInteger layers : {1, 3})
            for (const bool memoryless : {false, true})
            for (const auto load : {MTLLoadActionDontCare, MTLLoadActionLoad, MTLLoadActionClear})
            for (const auto store : {MTLStoreActionDontCare, MTLStoreActionStore, MTLStoreActionMultisampleResolve,
                                     MTLStoreActionStoreAndMultisampleResolve})
            for (const bool deferred : {false, true}) {
                const bool resolves = store & MTLStoreActionMultisampleResolve, stores = store & MTLStoreActionStore;
                if ((resolves && samples == 1) || (memoryless && (stores || load == MTLLoadActionLoad)))
                    continue; // Metal has no such pass
                const auto make = [&](MTLPixelFormat format, NSUInteger count, bool memory) -> id<MTLTexture> {
                    if (format == None)
                        return nil;
                    auto* desc = describe(format, 32, 32, count);
                    desc.usage = MTLTextureUsageRenderTarget;
                    desc.storageMode = memory ? MTLStorageModePrivate : MTLStorageModeMemoryless;
                    if (layers > 1) {
                        desc.textureType = count > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray;
                        desc.arrayLength = layers;
                    }
                    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
                    require(texture, "dm209 texture");
                    return texture;
                };
                id<MTLTexture> depth = make(pair.depth, samples, !memoryless);
                id<MTLTexture> stencil = pair.stencil == Packed ? depth : make(pair.stencil, samples, !memoryless);
                id<MTLTexture> depthResolve = resolves ? make(pair.depth, 1, true) : nil;
                id<MTLTexture> stencilResolve = pair.stencil == Packed ? depthResolve : resolves ? make(pair.stencil, 1, true) : nil;
                const auto draws = run(queue, ^(id<MTLCommandBuffer> commands) {
                    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.renderTargetArrayLength = layers > 1 ? layers : 0;
                    const auto attach = [&](MTLRenderPassAttachmentDescriptor* output, id<MTLTexture> texture, id<MTLTexture> resolve) {
                        output.texture = texture;
                        output.resolveTexture = resolve;
                        output.loadAction = load;
                        output.storeAction = deferred ? MTLStoreActionUnknown : store;
                    };
                    if (depth)
                        attach(pass.depthAttachment, depth, depthResolve);
                    if (stencil)
                        attach(pass.stencilAttachment, stencil, stencilResolve);
                    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                    require(encoder, commands.error.localizedDescription.UTF8String ?: "dm209 encoder");
                    [encoder setRenderPipelineState:pipeline];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    if (deferred && depth)
                        [encoder setDepthStoreAction:store];
                    if (deferred && stencil)
                        [encoder setStencilStoreAction:store];
                    [encoder endEncoding];
                });
                const bool split = pair.depth == D16 && pair.stencil == S8;
                const size_t before = split && load == MTLLoadActionLoad ? layers : 0;
                const size_t kept = split && stores ? layers : 0, resolved = split && resolves ? layers : 0;
                char name[160];
                std::snprintf(name, sizeof(name), "dm209 depth %lu stencil %lu samples %lu layers %lu memoryless %d load %lu store %lu deferred %d",
                              (unsigned long)pair.depth, (unsigned long)pair.stencil, (unsigned long)samples, (unsigned long)layers,
                              memoryless, (unsigned long)load, (unsigned long)store, deferred);
                for (const auto& draw : draws)
                    if (draw.depthFormat == 1 && draw.separateStencil)
                        expect(false, (std::string(name) + ": 16-bit depth beside a stencil plane").c_str(), draws);
                expect(draws.size() == before + 1 + kept + resolved, name, draws);
                // DEPTH6_16 is 1, DEPTH6_32 is 4 (also a stencil's alone).
                const auto& pass = draws[before];
                expect(pass.samples == samples && pass.separateStencil == (pair.stencil != None) &&
                       pass.depthFormat == (pair.depth == D16 && !split ? 1 : 4), name, draws);
                for (size_t i = 0; i < draws.size(); ++i) {
                    if (i == before)
                        continue;
                    const bool in = i < before, copy = in || i < before + 1 + kept;
                    expect(!draws[i].separateStencil && draws[i].depthFormat == (in ? 4 : 1) && draws[i].samples == (copy ? samples : 1) &&
                           draws[i].sampledCount && draws[i].sampled[0] && draws[i].scissor[2] == 32 && draws[i].scissor[3] == 32,
                           name, draws);
                }
                ++combinations;
                replaced += split;
            }
        }
    // One level and face of a cube: the copies read and write that one.
    auto* state = [MTLRenderPipelineDescriptor new];
    state.vertexFunction = [shaders newFunctionWithName:@"xr_vs"];
    state.depthAttachmentPixelFormat = D16;
    state.stencilAttachmentPixelFormat = S8;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:state error:nil];
    auto* desc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:D16 size:64 mipmapped:YES];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> cube = [device newTextureWithDescriptor:desc];
    std::set<uint64_t> sources;
    for (NSUInteger level : {0, 1})
        for (NSUInteger face : {0, 3}) {
            auto* plane = describe(S8, 64 >> level, 64 >> level, 1);
            plane.usage = MTLTextureUsageRenderTarget;
            plane.storageMode = MTLStorageModePrivate;
            id<MTLTexture> stencil = [device newTextureWithDescriptor:plane];
            const auto draws = run(queue, ^(id<MTLCommandBuffer> commands) {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.depthAttachment.texture = cube;
                pass.depthAttachment.level = level;
                pass.depthAttachment.slice = face;
                pass.depthAttachment.loadAction = MTLLoadActionLoad;
                pass.depthAttachment.storeAction = MTLStoreActionStore;
                pass.stencilAttachment.texture = stencil;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                require(encoder, commands.error.localizedDescription.UTF8String ?: "dm209 cube encoder");
                [encoder setRenderPipelineState:pipeline];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
            });
            expect(draws.size() == 3 && draws[1].depthFormat == 4 && draws[1].separateStencil && draws[2].depthFormat == 1,
                   "dm209 cube", draws);
            for (size_t i : {0, 2}) {
                expect(draws[i].scissor[2] == 64 >> level && draws[i].scissor[3] == 64 >> level && draws[i].sampledCount, "dm209 cube copy", draws);
                sources.insert(draws[i].sampled[0]);
            }
        }
    require(sources.size() == 8, "dm209: every level and face is read from its own memory");
    printf("dm-209: %u depth and stencil passes, %u of them with 16-bit depth beside a stencil\n", combinations, replaced);
}
