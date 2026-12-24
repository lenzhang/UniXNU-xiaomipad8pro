/* SPDX-License-Identifier: MIT */
// dm-192: MSAA depth resolve (Apple3) with MTLMultisampleDepthResolveFilterMin and Max. The hardware's resolve takes
// sample 0, so a filtered resolve stores the samples and reduces them in a draw after the pass (depth_resolve_fs, whose
// picture the probe rows cap.family.resolve.* compare with Apple's GPU). Sample 0 stays the pass's own resolve.

static void dm192(id<MTLDevice> device, char** argv)
{
    using namespace dm188Fixture;
    require([[(id)device valueForKey:@"supportsMSAADepthResolveFilter"] boolValue], "dm192 device answer");
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const auto make = [&](MTLPixelFormat format, NSUInteger samples, NSUInteger layers, MTLStorageMode mode) {
        auto* desc = describe(format, 32, 32, samples);
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = mode;
        if (layers > 1) {
            desc.textureType = samples > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray;
            desc.arrayLength = layers;
        }
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        require(texture, "dm192 texture");
        return texture;
    };
    const auto pipeline = [&](MTLPixelFormat format) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [shaders newFunctionWithName:@"xr_vs"];
        desc.rasterSampleCount = 4;
        desc.depthAttachmentPixelFormat = format;
        if (format == MTLPixelFormatDepth32Float_Stencil8)
            desc.stencilAttachmentPixelFormat = format;
        NSError* error = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm192 pipeline");
        return state;
    };
    struct Row {
        const char* name;
        MTLPixelFormat format;
        MTLMultisampleDepthResolveFilter filter;
        MTLStoreAction action, final;     // `final` set on the encoder when `action` is Unknown
        NSUInteger layers;
        MTLStorageMode storage;
        size_t resolves;                  // draws after the pass
    };
    const auto Min = MTLMultisampleDepthResolveFilterMin, Max = MTLMultisampleDepthResolveFilterMax,
               First = MTLMultisampleDepthResolveFilterSample0;
    const auto Resolve = MTLStoreActionMultisampleResolve, Both = MTLStoreActionStoreAndMultisampleResolve,
               Unknown = MTLStoreActionUnknown, Store = MTLStoreActionStore;
    const auto Private = MTLStorageModePrivate, None = MTLStorageModeMemoryless;
    const Row rows[] = {
        {"sample 0", MTLPixelFormatDepth32Float, First, Resolve, Resolve, 1, Private, 0},
        {"min", MTLPixelFormatDepth32Float, Min, Resolve, Resolve, 1, Private, 1},
        {"max, samples kept", MTLPixelFormatDepth16Unorm, Max, Both, Both, 1, Private, 1},
        {"filter without a resolve", MTLPixelFormatDepth32Float, Max, Store, Store, 1, Private, 0},
        {"min of a packed depth beside a stencil resolve", MTLPixelFormatDepth32Float_Stencil8, Min, Resolve, Resolve, 1, Private, 1},
        {"max of a memoryless depth", MTLPixelFormatDepth32Float, Max, Resolve, Resolve, 1, None, 1},
        {"max of a memoryless packed depth", MTLPixelFormatDepth32Float_Stencil8, Max, Resolve, Resolve, 1, None, 1},
        {"min chosen at the end", MTLPixelFormatDepth32Float, Min, Unknown, Both, 1, Private, 1},
        {"no resolve chosen at the end", MTLPixelFormatDepth32Float, Min, Unknown, Store, 1, Private, 0},
        {"min of three slices", MTLPixelFormatDepth32Float, Min, Resolve, Resolve, 3, Private, 3},
    };
    for (const auto& row : rows) {
        auto samples = make(row.format, 4, row.layers, row.storage);
        auto target = make(row.format, 1, row.layers, Private);
        auto state = pipeline(row.format);
        const auto draws = run(queue, ^(id<MTLCommandBuffer> commands) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            auto* depth = pass.depthAttachment;
            depth.texture = samples;
            depth.resolveTexture = target;
            depth.loadAction = MTLLoadActionClear;
            depth.storeAction = row.action;
            depth.depthResolveFilter = row.filter;
            pass.renderTargetArrayLength = row.layers > 1 ? row.layers : 0;
            if (row.format == MTLPixelFormatDepth32Float_Stencil8) {
                pass.stencilAttachment.texture = samples;
                pass.stencilAttachment.resolveTexture = target;
                pass.stencilAttachment.loadAction = MTLLoadActionClear;
                pass.stencilAttachment.storeAction = row.action;
            }
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            require(encoder, row.name);
            [encoder setRenderPipelineState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (row.action == Unknown)
                [encoder setDepthStoreAction:row.final];
            [encoder endEncoding];
        });
        expect(draws.size() == 1 + row.resolves, row.name, draws);
        for (size_t i = 1; i < draws.size(); ++i)
            expect(draws[i].sampledCount && draws[i].sampled[0] && draws[i].scissor[2] == 32 &&
                   (i == 1 || draws[i].sampled[0] != draws[i - 1].sampled[0]), row.name, draws);
    }
    std::puts("dm-192: depth resolve filters: sample 0, min and max, memoryless, packed, sliced and deferred");
}
