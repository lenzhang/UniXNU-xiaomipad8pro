/* SPDX-License-Identifier: MIT */
// dm-175 (W-175): heapTextureSizeAndAlignWithDescriptor must cover the layout
// that heap placement actually uses for the same descriptor, over formats,
// sizes, mip chains, MSAA, depth, UBWC-eligible/non-eligible classes, storage
// modes (including memoryless), and both heap types. Includes the measured
// 3424x2126 BGRA8 (format 80) descriptor.

namespace dm175Fixture {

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

NSUInteger allocationSize(const tex::TextureLayout& layout)
{
    return (layout.size_bytes() + 4095) & ~NSUInteger(4095);
}

MTLTextureDescriptor* descriptor(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                                 NSUInteger mips, NSUInteger samples, MTLStorageMode storage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                    width:width height:height
                                                                 mipmapped:mips > 1];
    desc.mipmapLevelCount = mips;
    desc.sampleCount = samples;
    if (samples > 1)
        desc.textureType = MTLTextureType2DMultisample;
    desc.storageMode = storage;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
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

} // namespace dm175Fixture

static void dm175(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using namespace dm175Fixture;
    struct Shape {
        NSUInteger width, height, mips, samples;
    };
    const std::array<MTLPixelFormat, 5> formats{
        MTLPixelFormatBGRA8Unorm,     // format 80, UBWC-eligible
        MTLPixelFormatRGBA8Unorm,     // UBWC-eligible
        MTLPixelFormatRGBA16Float,    // non-eligible (8-byte float)
        MTLPixelFormatR8Unorm,        // non-eligible (1-byte)
        MTLPixelFormatDepth32Float,   // depth, tiled
    };
    const std::array<Shape, 10> shapes{{
        {3424, 2126, 1, 1}, {3200, 2136, 1, 1}, {17, 13, 1, 1}, {63, 65, 1, 1},
        {127, 129, 1, 1}, {1, 1, 1, 1}, {64, 64, 4, 1}, {63, 65, 4, 1},
        {32, 32, 1, 2}, {32, 32, 1, 4},
    }};
    unsigned rows = 0, ubwcEligible = 0, nonEligible = 0, memorylessRows = 0;
    for (auto format : formats) {
        for (const auto& shape : shapes) {
            for (auto storage : {MTLStorageModePrivate, MTLStorageModeShared}) {
                auto* desc = descriptor(format, shape.width, shape.height, shape.mips, shape.samples, storage);
                const auto answer = [device heapTextureSizeAndAlignWithDescriptor:desc];
                require(answer.size > 0 && answer.align == 4096, "query a heap texture size and alignment");
                for (auto type : {MTLHeapTypeAutomatic, MTLHeapTypePlacement}) @autoreleasepool {
                    id<MTLHeap> h = heap(device, answer.size, storage, type);
                    require(h != nil && h.size == answer.size, "allocate a query-sized heap");
                    id<MTLTexture> texture = type == MTLHeapTypePlacement ?
                        [h newTextureWithDescriptor:desc offset:0] : [h newTextureWithDescriptor:desc];
                    require(texture != nil, "place the query-sized heap texture");
                    const auto* layout = layoutOf(texture);
                    const NSUInteger need = allocationSize(*layout);
                    require(answer.size >= need && answer.align >= layout->base_alignment() &&
                            (type == MTLHeapTypeAutomatic ? h.usedSize == need : texture.heapOffset == 0),
                            "heap query does not cover placement for the same descriptor");
                    ++rows;
                }
                if (format == MTLPixelFormatBGRA8Unorm || format == MTLPixelFormatRGBA8Unorm)
                    ++ubwcEligible;
                else
                    ++nonEligible;
            }
        }
        // Memoryless heap textures use no heap bytes, but the query must still
        // answer the same layout size placement reports (Apple returns non-zero).
        for (auto shape : {Shape{3424, 2126, 1, 1}, Shape{3200, 2136, 1, 1}, Shape{63, 65, 1, 1}}) @autoreleasepool {
            auto* desc = descriptor(format, shape.width, shape.height, shape.mips, shape.samples,
                                    MTLStorageModeMemoryless);
            const auto answer = [device heapTextureSizeAndAlignWithDescriptor:desc];
            require(answer.size > 0 && answer.align == 4096, "query a memoryless heap texture size");
            id<MTLHeap> h = heap(device, answer.size, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "allocate a memoryless texture heap");
            id<MTLTexture> texture = [h newTextureWithDescriptor:desc];
            require(texture != nil && h.usedSize == 0, "place the memoryless heap texture");
            const NSUInteger need = allocationSize(*layoutOf(texture));
            require(answer.size >= need && answer.align == 4096,
                    "memoryless heap query does not cover the layout placement reports");
            ++memorylessRows;
        }
    }
    printf("heap-size-align table rows=%u ubwc_eligible=%u non_eligible=%u memoryless=%u\n",
           rows, ubwcEligible, nonEligible, memorylessRows);
    require(rows == 200 && ubwcEligible == 40 && nonEligible == 60 && memorylessRows == 15,
            "heap-size-align table row counts");

    // Measured W-175 descriptor: pad1 2026-12-24 04:20:20, format 80 BGRA8
    // 3424x2126. Size the heap from the device answer and place the texture.
    @autoreleasepool {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:3424 height:2126 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        const auto answer = [device heapTextureSizeAndAlignWithDescriptor:desc];
        require(answer.size == 29417472 && answer.align == 4096,
                "measured 3424x2126 BGRA8 heap allocation answer");
        id<MTLHeap> h = heap(device, answer.size, MTLStorageModePrivate, MTLHeapTypeAutomatic);
        require(h != nil && h.size == answer.size, "allocate the measured heap from the answer");
        id<MTLTexture> texture = [h newTextureWithDescriptor:desc];
        require(texture != nil && h.usedSize == answer.size && texture.allocatedSize <= answer.size,
                "place the measured 3424x2126 texture in its answer-sized heap");
        printf("heap-size-align measured answer=%lu used=%lu allocated=%lu\n",
               (unsigned long)answer.size, (unsigned long)h.usedSize, (unsigned long)texture.allocatedSize);
    }
}
