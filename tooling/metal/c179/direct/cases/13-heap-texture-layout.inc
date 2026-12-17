/* SPDX-License-Identifier: MIT */
// dm-13: a heap sized by heapTextureSizeAndAlignWithDescriptor: must accept
// that texture through the real automatic and placement heap APIs.
// DM_DEFAULT_MODES: +hold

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

id<MTLCommandBuffer> clearCommand(id<MTLCommandQueue> queue, id<MTLTexture> texture, bool commit = true)
{
    auto command = [queue commandBuffer];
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
        if (!afterWait)
            [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                "full-screen reuse clear command failed");
        return second != nil && heap.usedSize == [device heapTextureSizeAndAlignWithDescriptor:desc].size;
    }
}

bool reuseWhileHeld(id<MTLDevice> device, MTLTextureDescriptor* desc, NSUInteger bytes)
{
    @autoreleasepool {
        id<MTLHeap> releasedHeap, aliasHeap;
        id<MTLTexture> released, alias;
        @autoreleasepool {
            releasedHeap = dm13Fixture::heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            aliasHeap = dm13Fixture::heap(device, bytes, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            released = [releasedHeap newTextureWithDescriptor:desc];
            alias = [aliasHeap newTextureWithDescriptor:desc];
        }
        require(releasedHeap && aliasHeap && released && alias, "allocate held-fence reuse textures");
        auto queue = [device newCommandQueue];
        auto first = clearCommand(queue, released, false);
        // One command buffer holds both heaps behind the same host fence.
        @autoreleasepool {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = alias;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [first renderCommandEncoderWithDescriptor:pass];
            [encoder endEncoding];
            pass.colorAttachments[0].texture = nil;
            encoder = nil;
        }
        [first commit];
        auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
        auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
        require(waiting() && first.status != MTLCommandBufferStatusCompleted,
                "heap reuse command did not reach the held fence");
        released = nil;
        [alias makeAliasable];
        id<MTLTexture> nextReleased = [releasedHeap newTextureWithDescriptor:desc];
        id<MTLTexture> nextAlias = [aliasHeap newTextureWithDescriptor:desc];
        printf("heap-reuse heap=%lu release=release+alias timing=in_flight placed=%s/%s used=%lu/%lu command=%d\n",
               (unsigned long)bytes, nextReleased ? "yes" : "no", nextAlias ? "yes" : "no",
               (unsigned long)releasedHeap.usedSize, (unsigned long)aliasHeap.usedSize, int(first.status));
        releaseFence();
        [first waitUntilCompleted];
        require(first.status == MTLCommandBufferStatusCompleted && !first.error,
                "held heap backing did not survive resource release and reuse");
        const auto need = [device heapTextureSizeAndAlignWithDescriptor:desc].size;
        return nextReleased != nil && nextAlias != nil &&
               releasedHeap.usedSize == need && aliasHeap.usedSize == need;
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
    if (std::string_view(argv[5]).ends_with("+hold")) {
        // The host's held-fence gate is once per process. One command covers
        // ordinary release and makeAliasable on the pad's exact heap size.
        reuseFailures += !reuseWhileHeld(device, login, 28311552);
    } else {
        for (NSUInteger bytes : {query.size, NSUInteger(28311552)})
            for (bool alias : {false, true})
                for (bool afterWait : {false, true})
                    reuseFailures += !reuseAfterCommand(device, login, bytes, alias, afterWait);
    }
    require(reuseFailures == 0, "released heap texture range was not immediately reusable");
    puts("Heap fullscreen release/alias reuse passed after commit, completion and in flight");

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
