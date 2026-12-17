/* SPDX-License-Identifier: MIT */
// dm-13: a heap sized by heapTextureSizeAndAlignWithDescriptor: must accept
// that texture through the real automatic and placement heap APIs.
// DM_DEFAULT_MODES: +hold

#include <mach/mach_time.h>

namespace dm13Fixture {

const tex::TextureLayout* layoutOf(id<MTLTexture> texture)
{
    auto* ivar = class_getInstanceVariable(object_getClass(texture), "layout");
    require(ivar != nullptr, "find the Direct heap texture layout ivar");
    auto* object = (__bridge void*)texture;
    const auto* slot = reinterpret_cast<const std::optional<tex::TextureLayout>*>(
        static_cast<char*>(object) + ivar_getOffset(ivar));
    require(slot->has_value(), "Direct heap texture carries a layout");
    return &slot->value();
}

MTLTextureDescriptor* descriptor(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                                 MTLStorageMode storage, bool renderTarget)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = storage;
    desc.usage = MTLTextureUsageShaderRead | (renderTarget ? MTLTextureUsageRenderTarget : 0);
    return desc;
}

id<MTLHeap> heap(id<MTLDevice> device, NSUInteger size, MTLStorageMode storage, MTLHeapType type)
{
    auto* desc = [MTLHeapDescriptor new];
    desc.size = size;
    desc.storageMode = storage;
    desc.type = type;
    return [device newHeapWithDescriptor:desc];
}

NSUInteger allocationSize(const tex::TextureLayout& layout)
{
    return (layout.size_bytes() + 4095) & ~NSUInteger(4095);
}

id<MTLCommandBuffer> clearCommand(id<MTLCommandQueue> queue, id<MTLTexture> texture, bool commit = true,
                                  bool retained = true)
{
    auto command = retained ? [queue commandBuffer] : [queue commandBufferWithUnretainedReferences];
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
        auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        [encoder endEncoding];
        if (commit)
            [command commit];
        // Do not let the Objective-C pass descriptor keep the resource alive
        // after the caller releases it. The recorded command owns its backing.
        pass.colorAttachments[0].texture = nil;
        encoder = nil;
    }
    return command;
}

bool reuseAfterCommand(id<MTLDevice> device, MTLTextureDescriptor* desc, NSUInteger bytes,
                       bool alias, bool afterWait)
{
    @autoreleasepool {
        id<MTLHeap> heap;
        id<MTLTexture> first;
        @autoreleasepool {
            heap = dm13Fixture::heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            first = [heap newTextureWithDescriptor:desc];
        }
        require(heap != nil && first != nil, "allocate the first full-screen reuse texture");
        auto queue = [device newCommandQueue];
        auto command = clearCommand(queue, first);
        if (afterWait)
            [command waitUntilCompleted];
        if (alias)
            [first makeAliasable];
        else
            first = nil;
        id<MTLTexture> second = [heap newTextureWithDescriptor:desc];
        printf("heap-reuse heap=%lu release=%s timing=%s placed=%s used=%lu command=%d\n",
               (unsigned long)bytes, alias ? "alias" : "release", afterWait ? "after_wait" : "after_commit",
               second ? "yes" : "no", (unsigned long)heap.usedSize, int(command.status));
        const bool reusable = alias || afterWait;
        require((second != nil) == reusable, "retained heap range reuse did not match completion/alias state");
        if (!afterWait)
            [command waitUntilCompleted];
        if (!second)
            second = [heap newTextureWithDescriptor:desc];
        require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                "full-screen reuse clear command failed");
        return second != nil && heap.usedSize == [device heapTextureSizeAndAlignWithDescriptor:desc].size;
    }
}

void recordBoundPass(id<MTLCommandBuffer> command, id<MTLTexture> color,
                     id<MTLTexture> sampled, id<MTLBuffer> vertices)
{
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        [encoder setFragmentTexture:sampled atIndex:0];
        [encoder setVertexBuffer:vertices offset:0 atIndex:0];
        [encoder endEncoding];
        // The command buffer, not a descriptor or encoder temporary, must own
        // retained references after the application drops its objects.
        pass.colorAttachments[0].texture = nil;
        encoder = nil;
    }
}

bool reuseWhileHeld(id<MTLDevice> device, MTLTextureDescriptor* desc, NSUInteger bytes)
{
    @autoreleasepool {
        id<MTLHeap> attachmentHeap, sampledHeap, vertexHeap, aliasHeap;
        id<MTLTexture> attachment, sampled, alias;
        id<MTLBuffer> vertices;
        @autoreleasepool {
            attachmentHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            sampledHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            vertexHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            aliasHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            attachment = [attachmentHeap newTextureWithDescriptor:desc];
            sampled = [sampledHeap newTextureWithDescriptor:desc];
            alias = [aliasHeap newTextureWithDescriptor:desc];
            vertices = [vertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        }
        require(attachmentHeap && sampledHeap && vertexHeap && aliasHeap && attachment && sampled && alias && vertices,
                "allocate retained-reference heap fixtures");
        auto queue = [device newCommandQueue];
        auto first = clearCommand(queue, attachment, false);
        recordBoundPass(first, alias, sampled, vertices);
        [first commit];
        auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
        auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
        require(waiting() && first.status != MTLCommandBufferStatusCompleted,
                "retained-reference command did not reach the held fence");
        attachment = nil;
        sampled = nil;
        vertices = nil;
        [alias makeAliasable];
        id<MTLTexture> nextAttachment = [attachmentHeap newTextureWithDescriptor:desc];
        id<MTLTexture> nextSampled = [sampledHeap newTextureWithDescriptor:desc];
        id<MTLBuffer> nextVertices = [vertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        id<MTLTexture> nextAlias = [aliasHeap newTextureWithDescriptor:desc];
        printf("retained-refs in_flight attachment=%d sampled=%d vertex=%d alias=%d used=%lu/%lu/%lu/%lu\n",
               nextAttachment != nil, nextSampled != nil, nextVertices != nil, nextAlias != nil,
               (unsigned long)attachmentHeap.usedSize, (unsigned long)sampledHeap.usedSize,
               (unsigned long)vertexHeap.usedSize, (unsigned long)aliasHeap.usedSize);
        // This require is the mutation: nextAttachment is non-nil on next.
        require(!nextAttachment && !nextSampled && !nextVertices && nextAlias,
                "retained command allowed heap range aliasing while its fence was held");

        // An unretained command queued behind the held command cannot execute.
        // Its attachment range is immediately reusable; the two binding rows
        // record the pre-existing encoder-operation ownership as well.
        id<MTLHeap> freeHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
        id<MTLHeap> freeSampledHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
        id<MTLHeap> freeVertexHeap = heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
        id<MTLTexture> freeAttachment = [freeHeap newTextureWithDescriptor:desc];
        id<MTLTexture> freeSampled = [freeSampledHeap newTextureWithDescriptor:desc];
        id<MTLBuffer> freeVertices = [freeVertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        auto second = clearCommand(queue, freeAttachment, false, false);
        recordBoundPass(second, freeAttachment, freeSampled, freeVertices);
        [second commit];
        freeAttachment = nil;
        freeSampled = nil;
        freeVertices = nil;
        id<MTLTexture> freeNext = [freeHeap newTextureWithDescriptor:desc];
        id<MTLTexture> freeNextSampled = [freeSampledHeap newTextureWithDescriptor:desc];
        id<MTLBuffer> freeNextVertices = [freeVertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        printf("unretained-refs pending attachment=%d sampled=%d vertex=%d\n",
               freeNext != nil, freeNextSampled != nil, freeNextVertices != nil);
        require(freeNext != nil && freeNextSampled == nil && freeNextVertices == nil,
                "unretained attachment or pre-existing render-operation ownership changed");

        releaseFence();
        [first waitUntilCompleted];
        [second waitUntilCompleted];
        require(first.status == MTLCommandBufferStatusCompleted && !first.error &&
                second.status == MTLCommandBufferStatusCompleted && !second.error,
                "retained-reference commands failed after the fence release");

        id<MTLTexture> afterAttachment = [attachmentHeap newTextureWithDescriptor:desc];
        id<MTLTexture> afterSampled = [sampledHeap newTextureWithDescriptor:desc];
        id<MTLBuffer> afterVertices = [vertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        // The unretained render operations release their own captures at the
        // same terminal point; all three ranges must then be reusable.
        if (!freeNextSampled)
            freeNextSampled = [freeSampledHeap newTextureWithDescriptor:desc];
        if (!freeNextVertices)
            freeNextVertices = [freeVertexHeap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        const auto need = [device heapTextureSizeAndAlignWithDescriptor:desc].size;
        printf("retained-refs completed attachment=%d sampled=%d vertex=%d used=%lu/%lu/%lu/%lu\n",
               afterAttachment != nil, afterSampled != nil, afterVertices != nil,
               (unsigned long)attachmentHeap.usedSize, (unsigned long)sampledHeap.usedSize,
               (unsigned long)vertexHeap.usedSize, (unsigned long)aliasHeap.usedSize);
        return afterAttachment && afterSampled && afterVertices && freeNextSampled && freeNextVertices &&
               attachmentHeap.usedSize == need && sampledHeap.usedSize == need &&
               vertexHeap.usedSize == bytes && aliasHeap.usedSize == need &&
               freeHeap.usedSize == need && freeSampledHeap.usedSize == need && freeVertexHeap.usedSize == bytes;
    }
}

void bindCost(id<MTLDevice> device, MTLTextureDescriptor* colorDesc, const char* shaderPath)
{
    @autoreleasepool {
        NSError* error = nil;
        auto shaders = [device newLibraryWithFile:[NSString stringWithUTF8String:shaderPath] error:&error];
        require(shaders != nil, "load the draw-heavy timing shaders");
        auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto* sampledDesc = descriptor(MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModePrivate, false);
        id<MTLTexture> color = [device newTextureWithDescriptor:colorDesc];
        id<MTLTexture> sampled = [device newTextureWithDescriptor:sampledDesc];
        id<MTLBuffer> vertices = [device newBufferWithLength:256 options:MTLResourceStorageModePrivate];
        auto queue = [device newCommandQueue];
        auto command = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:pipeline];
        constexpr unsigned draws = 4096;
        const auto begin = mach_absolute_time();
        for (unsigned i = 0; i < draws; ++i) {
            [encoder setVertexBuffer:vertices offset:0 atIndex:0];
            [encoder setFragmentTexture:sampled atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        const auto end = mach_absolute_time();
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                "draw-heavy retained-reference timing command failed");
        mach_timebase_info_data_t timebase{};
        mach_timebase_info(&timebase);
        const double ns = double(end - begin) * timebase.numer / timebase.denom;
        printf("bind-cost draws=%u binds=%u ns_per_bind=%.2f\n", draws, draws * 2, ns / (draws * 2));
        pass.colorAttachments[0].texture = nil;
        encoder = nil;
    }
}

} // namespace dm13Fixture

static void dm13(id<MTLDevice> device, char** argv)
{
    using namespace dm13Fixture;
    auto* login = descriptor(MTLPixelFormatBGRA8Unorm, 3200, 2136, MTLStorageModePrivate, true);
    const auto query = [device heapTextureSizeAndAlignWithDescriptor:login];
    require(query.size && query.align == 4096, "query the login wallpaper heap allocation");
    auto owned = [device newTextureWithDescriptor:login];
    require(owned != nil, "allocate the owned login wallpaper comparison");
    printf("heap-fullscreen owned-layout=%u query=%lu owned-need=%lu pitch=%u flags=%llu\n",
           unsigned(layoutOf(owned)->mips().front().mode), (unsigned long)query.size,
           (unsigned long)allocationSize(*layoutOf(owned)), layoutOf(owned)->mips().front().row_pitch,
           (unsigned long long)layoutOf(owned)->mips().front().flag_slice_bytes);
    owned = nil;

    // This is the exact heap size in the pad1 S44 creation_texture_refused line.
    for (NSUInteger bytes : {query.size, NSUInteger(28311552)}) {
        for (MTLHeapType type : {MTLHeapTypeAutomatic, MTLHeapTypePlacement}) {
            @autoreleasepool {
                auto heap = dm13Fixture::heap(device, bytes, MTLStorageModePrivate, type);
                require(heap != nil, "allocate the login wallpaper heap");
                id<MTLTexture> texture = type == MTLHeapTypePlacement ?
                    [heap newTextureWithDescriptor:login offset:0] : [heap newTextureWithDescriptor:login];
                printf("heap-fullscreen heap=%lu type=%s query=%lu placed=%s\n",
                       (unsigned long)bytes, type == MTLHeapTypePlacement ? "placement" : "automatic",
                       (unsigned long)query.size, texture ? "yes" : "no");
                require(texture != nil, "place the login wallpaper texture at heap offset zero");
                const auto need = allocationSize(*layoutOf(texture));
                printf("heap-fullscreen layout=%u query=%lu need=%lu pitch=%u flags=%llu\n",
                       unsigned(layoutOf(texture)->mips().front().mode), (unsigned long)query.size,
                       (unsigned long)need, layoutOf(texture)->mips().front().row_pitch,
                       (unsigned long long)layoutOf(texture)->mips().front().flag_slice_bytes);
                require(query.size >= need && query.align >= layoutOf(texture)->base_alignment(),
                        "heap query covers the actual texture layout");
            }
        }
    }
    unsigned reuseFailures = 0;
    const bool held = std::string_view(argv[5]).ends_with("+hold");
    if (!held)
        bindCost(device, login, argv[2]);
    if (held) {
        // The host's held-fence gate is once per process. One command covers
        // ordinary release and makeAliasable on the pad's exact heap size.
        reuseFailures += !reuseWhileHeld(device, login, 28311552);
    } else {
        for (NSUInteger bytes : {query.size, NSUInteger(28311552)})
            for (bool alias : {false, true})
                for (bool afterWait : {false, true})
                    reuseFailures += !reuseAfterCommand(device, login, bytes, alias, afterWait);
    }
    require(reuseFailures == 0, "retained heap range lifetime or post-completion reuse failed");
    puts("Heap retained/unretained references and release/alias reuse passed");

    const std::array<MTLPixelFormat, 3> formats{
        MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR8Unorm,
    };
    const std::array<std::pair<NSUInteger, NSUInteger>, 7> dimensions{{
        {3200, 2136}, {2136, 3200}, {1, 1}, {17, 13}, {3199, 2135}, {63, 65}, {127, 129},
    }};
    unsigned placements = 0;
    for (MTLPixelFormat format : formats)
        for (auto [width, height] : dimensions)
            for (MTLStorageMode storage : {MTLStorageModePrivate, MTLStorageModeShared})
                for (bool renderTarget : {false, true})
                    for (MTLHeapType type : {MTLHeapTypeAutomatic, MTLHeapTypePlacement}) @autoreleasepool {
                        auto* desc = descriptor(format, width, height, storage, renderTarget);
                        const auto size = [device heapTextureSizeAndAlignWithDescriptor:desc];
                        require(size.size && size.align == 4096, "query a heap texture table allocation");
                        auto heap = dm13Fixture::heap(device, size.size, storage, type);
                        require(heap != nil, "allocate a query-sized table heap");
                        id<MTLTexture> texture = type == MTLHeapTypePlacement ?
                            [heap newTextureWithDescriptor:desc offset:0] : [heap newTextureWithDescriptor:desc];
                        require(texture != nil, "place a query-sized table texture at offset zero");
                        const auto* layout = layoutOf(texture);
                        require(size.size >= allocationSize(*layout) && size.align >= layout->base_alignment() &&
                                (type == MTLHeapTypeAutomatic || texture.heapOffset == 0),
                                "query does not cover the actual table placement");
                        ++placements;
                    }
    require(placements == 168, "heap texture table case count");
    printf("Heap texture query/placement table passed: %u automatic+placement cases\n", placements);
    puts("Heap fullscreen query-sized allocations passed");
}
