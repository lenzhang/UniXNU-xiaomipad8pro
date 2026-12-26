/* SPDX-License-Identifier: MIT */
// dm-208: when waitUntilCompleted returns, and when a completed handler runs, the heap range of a resource whose last
// reference was the command buffer is free again, whichever thread retired the buffer's jobs. Every thread that looks for
// finished jobs (a submission, a texture upload) retires those it finds and drops them when it leaves the engine; the
// retirement thread completes the buffer meanwhile. Here replaceRegion:, on the half of a texture that the buffer does
// not write, is stopped in its copy, after it has retired the jobs, by a source page it may not read yet.

namespace dm208Fixture {

// The retirement thread's fence wait has its answer; the upload has retired the jobs and copies; the upload may go on.
std::atomic<bool> fenceSeen, copying, copyOn, armed;
std::byte* page;
size_t pageBytes;

bool until(const std::atomic<bool>& flag)
{
    for (unsigned i = 0; i < 50000 && !flag; ++i)
        usleep(100);
    return flag;
}

void afterFenceWait()
{
    if (!armed.exchange(false))
        return;
    fenceSeen = true;
    until(copying);
}

void onFault(int signal, siginfo_t* info, void*)
{
    const auto* address = static_cast<const std::byte*>(info->si_addr);
    if (address < page || address >= page + pageBytes) {
        ::signal(signal, SIG_DFL);
        return;
    }
    copying = true;
    until(copyOn);
    mprotect(page, pageBytes, PROT_READ | PROT_WRITE);
}

} // namespace dm208Fixture

static void dm208(id<MTLDevice> device, char**)
{
    using namespace dm208Fixture;
    constexpr NSUInteger size = 65536, side = 64;
    pageBytes = size_t(getpagesize());
    page = static_cast<std::byte*>(mmap(nullptr, pageBytes, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0));
    require(page != MAP_FAILED && side * side * 4 <= pageBytes, "dm208 source page");
    struct sigaction action{}, oldBus{}, oldSegv{};
    action.sa_sigaction = onFault;
    action.sa_flags = SA_SIGINFO;
    require(!sigaction(SIGBUS, &action, &oldBus) && !sigaction(SIGSEGV, &action, &oldSegv), "dm208 fault handler");
    const auto setHook = symbol<decltype(&piano_phase3_host_after_fence_wait)>("piano_phase3_host_after_fence_wait");
    std::shared_ptr<void> restore(nullptr, [=](void*) {
        setHook(nullptr);
        copying = copyOn = true;
        sigaction(SIGBUS, &oldBus, nullptr);
        sigaction(SIGSEGV, &oldSegv, nullptr);
    });
    setHook(afterFenceWait);

    auto queue = [device newCommandQueue];
    auto* textureDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                           width:side height:2 * side mipmapped:NO];
    textureDesc.storageMode = MTLStorageModeShared;
    textureDesc.usage = MTLTextureUsageShaderRead;
    textureDesc.allowGPUOptimizedContents = NO;
    auto texture = [device newTextureWithDescriptor:textureDesc];
    for (const bool handler : {false, true}) {
        const char* where = handler ? "when the completed handler runs" : "when waitUntilCompleted returns";
        auto* desc = [MTLHeapDescriptor new];
        desc.type = MTLHeapTypeAutomatic;
        desc.storageMode = MTLStorageModeShared;
        desc.size = size;
        auto heap = [device newHeapWithDescriptor:desc];
        __block NSUInteger used = NSUIntegerMax;
        __block bool alive = true, again = false;
        __weak id<MTLBuffer> weak = nil;
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        @autoreleasepool {
            auto range = [heap newBufferWithLength:size options:shared];
            require(range != nil && heap.usedSize, "dm208 the buffer fills the heap");
            weak = range;
            std::memset(range.contents, 0x5a + handler, size);
            auto blit = [commands blitCommandEncoder];
            [blit copyFromBuffer:range sourceOffset:0 sourceBytesPerRow:side * 4 sourceBytesPerImage:side * side * 4
                      sourceSize:MTLSizeMake(side, side, 1) toTexture:texture destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        }
        dispatch_block_t look = ^{
            used = heap.usedSize;
            alive = weak != nil;
            @autoreleasepool {
                again = [heap newBufferWithLength:size options:shared] != nil;
            }
        };
        if (handler)
            [commands addCompletedHandler:^(id<MTLCommandBuffer>) { look(); }];
        require(!mprotect(page, pageBytes, PROT_NONE), "dm208 close the source");
        fenceSeen = copying = copyOn = false;
        armed = true;
        [commands commit];
        const bool seen = until(fenceSeen);
        std::thread upload([&] {
            [texture replaceRegion:MTLRegionMake2D(0, side, side, side) mipmapLevel:0 withBytes:page bytesPerRow:side * 4];
        });
        const bool copied = until(copying);
        [commands waitUntilCompleted];
        if (!handler)
            look();
        copyOn = true;
        upload.join();
        std::printf("dm-208 %s: used %lu, alive %d, new allocation %d\n", where, (unsigned long)used, alive, again);
        require(seen && copied, "dm208 the upload is inside its copy when the buffer completes");
        std::array<uint32_t, 2> pixels{};
        for (NSUInteger half : {0, 1})
            [texture getBytes:&pixels[half] bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, half * side, 1, 1) mipmapLevel:0];
        require(pixels[0] == 0x01010101u * (0x5a + handler) && !pixels[1], "dm208 both halves hold their own pixels");
        require(!used && !alive, "dm208 the heap range is free at completion");
        require(again, "dm208 the heap serves a new allocation of its whole size at completion");
    }
    std::printf("dm-208: heap memory is back at completion OK\n");
}
