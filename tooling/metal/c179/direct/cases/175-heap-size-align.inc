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

class StderrCapture {
    std::unique_ptr<FILE, decltype(&fclose)> file{tmpfile(), fclose};
    int saved = -1;
public:
    StderrCapture()
    {
        require(file && fflush(stderr) == 0, "open heap-full log capture");
        saved = dup(STDERR_FILENO);
        require(saved >= 0 && dup2(fileno(file.get()), STDERR_FILENO) >= 0, "capture heap-full stderr");
    }
    ~StderrCapture()
    {
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
    }
    std::string str()
    {
        require(fflush(stderr) == 0 && fseek(file.get(), 0, SEEK_SET) == 0, "read heap-full log");
        std::string out;
        char line[1024];
        while (fgets(line, sizeof(line), file.get()))
            out += line;
        return out;
    }
};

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

    // Follow-up 1 (W-175): a heap refusal that is only "does not fit" is a
    // normal nil answer (the client allocates elsewhere), not a failure. It
    // emits no direct-failure line, bumps the heap-full counter, and an
    // invalid descriptor still emits its failure line.
    @autoreleasepool {
        NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
        std::unique_ptr<void, decltype(&dlclose)> plugin(
            dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
        require(plugin != nullptr, "dm175 find the loaded pure Direct bundle");
        using VoidFn = void (*)();
        using CountFn = uint64_t (*)();
        auto reset = reinterpret_cast<VoidFn>(
            dlsym(plugin.get(), "_ZN5piano6direct34reset_failure_accounting_for_testsEv"));
        auto failures = reinterpret_cast<CountFn>(
            dlsym(plugin.get(), "_ZN5piano6direct19total_failure_countEv"));
        require(reset && failures, "dm175 find the Direct failure accounting hooks");
        reset();
        require(failures() == 0, "dm175 fresh failure counter");

        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:3424 height:2126 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        const auto answer = [device heapTextureSizeAndAlignWithDescriptor:desc];
        require(answer.size == 29417472, "dm175 measured answer before heap-full checks");

        // Too big for the heap: the measured 27 MiB heap cannot hold 29,417,472 B.
        std::string tooBigLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 28311552, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the 27 MiB heap");
            id<MTLTexture> tooBig = [h newTextureWithDescriptor:desc];
            require(tooBig == nil, "dm175 too-big heap texture returns nil");
            tooBigLog = capture.str();
        }
        require(tooBigLog.find("direct-failure") == std::string::npos,
                "dm175 too-big refusal emitted a direct-failure line");
        require(failures() == 0, "dm175 too-big refusal counted as a failure");
        auto heapFull = reinterpret_cast<CountFn>(
            dlsym(plugin.get(), "_ZN5piano6direct15heap_full_countEv"));
        require(heapFull != nullptr, "dm175 find the heap-full counter");
        require(heapFull() == 1, "dm175 too-big refusal bumps the heap-full counter");

        // No free range large enough: a 32 MiB heap holds one 3424x2126 texture
        // (29,417,472 B), but not a second one while the first is live.
        std::string noRangeLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 32 * 1024 * 1024, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the 32 MiB heap");
            id<MTLTexture> first = [h newTextureWithDescriptor:desc];
            id<MTLTexture> second = [h newTextureWithDescriptor:desc];
            require(first != nil && second == nil, "dm175 no-free-range heap texture returns nil");
            noRangeLog = capture.str();
        }
        require(noRangeLog.find("direct-failure") == std::string::npos,
                "dm175 no-free-range refusal emitted a direct-failure line");
        require(failures() == 0, "dm175 no-free-range refusal counted as a failure");
        require(heapFull() == 2, "dm175 no-free-range refusal bumps the heap-full counter");

        // The same two normal answers on the heap buffer site.
        constexpr NSUInteger kBufferBytes = 20 * 1024 * 1024;
        std::string tooBigBufferLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 28311552, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the buffer too-big heap");
            id<MTLBuffer> tooBig = [h newBufferWithLength:30 * 1024 * 1024
                                                  options:MTLResourceStorageModePrivate];
            require(tooBig == nil, "dm175 too-big heap buffer returns nil");
            tooBigBufferLog = capture.str();
        }
        require(tooBigBufferLog.find("direct-failure") == std::string::npos,
                "dm175 too-big buffer refusal emitted a direct-failure line");
        require(failures() == 0, "dm175 too-big buffer refusal counted as a failure");
        require(heapFull() == 3, "dm175 too-big buffer refusal bumps the heap-full counter");

        std::string noRangeBufferLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 32 * 1024 * 1024, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the buffer no-range heap");
            id<MTLBuffer> first = [h newBufferWithLength:kBufferBytes options:MTLResourceStorageModePrivate];
            id<MTLBuffer> second = [h newBufferWithLength:kBufferBytes options:MTLResourceStorageModePrivate];
            require(first != nil && second == nil, "dm175 no-free-range heap buffer returns nil");
            noRangeBufferLog = capture.str();
        }
        require(noRangeBufferLog.find("direct-failure") == std::string::npos,
                "dm175 no-free-range buffer refusal emitted a direct-failure line");
        require(failures() == 0, "dm175 no-free-range buffer refusal counted as a failure");
        require(heapFull() == 4, "dm175 no-free-range buffer refusal bumps the heap-full counter");

        // Invalid descriptors (storage mode disagrees with the heap): the failure
        // line and the failure counter stay unchanged and the heap-full counter
        // does not move.
        std::string invalidLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 1024 * 1024, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the invalid-descriptor heap");
            auto* bad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:16 height:16 mipmapped:NO];
            bad.storageMode = MTLStorageModeShared;
            id<MTLTexture> none = [h newTextureWithDescriptor:bad];
            require(none == nil, "dm175 mismatched heap texture descriptor returns nil");
            invalidLog = capture.str();
        }
        require(invalidLog.find("direct-failure first reason=creation_texture_refused") != std::string::npos,
                "dm175 invalid heap texture descriptor emitted no failure line");
        require(invalidLog.find("op=heap_newTexture") != std::string::npos,
                "dm175 invalid heap texture failure line lacks the heap site");
        require(failures() == 1, "dm175 invalid texture descriptor counted as one failure");

        std::string invalidBufferLog;
        {
            StderrCapture capture;
            id<MTLHeap> h = heap(device, 1024 * 1024, MTLStorageModePrivate, MTLHeapTypeAutomatic);
            require(h != nil, "dm175 allocate the invalid-buffer heap");
            id<MTLBuffer> none = [h newBufferWithLength:256 options:MTLResourceStorageModeShared];
            require(none == nil, "dm175 mismatched heap buffer descriptor returns nil");
            invalidBufferLog = capture.str();
        }
        require(invalidBufferLog.find("direct-failure first reason=creation_buffer_refused") != std::string::npos,
                "dm175 invalid heap buffer descriptor emitted no failure line");
        require(invalidBufferLog.find("op=heap_newBuffer") != std::string::npos,
                "dm175 invalid heap buffer failure line lacks the heap site");
        require(failures() == 2, "dm175 invalid buffer descriptor counted as one failure");
        require(heapFull() == 4, "dm175 invalid descriptors do not bump the heap-full counter");
        printf("heap-size-align heap-full count=%llu failures=%llu\n",
               (unsigned long long)heapFull(), (unsigned long long)failures());
    }
}
