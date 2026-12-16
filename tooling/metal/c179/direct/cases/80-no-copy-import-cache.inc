/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +loss

namespace noCopyFixture {

struct Pages {
    mach_vm_address_t address = 0;
    size_t length;

    explicit Pages(size_t bytes, bool purgeable = false) : length(bytes)
    {
        const auto task = mach_task_self();
        if (purgeable) {
            require(mach_vm_allocate(task, &address, length, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE) == KERN_SUCCESS,
                    "allocate a purgeable VM object");
        } else {
            // Anonymous adjacent allocations can merge into one VM object at different offsets.
            // Model independent image backings by giving each fixture its own named object.
            mach_port_t entry = MACH_PORT_NULL;
            memory_object_size_t extent = length;
            require(mach_make_memory_entry_64(task, &extent, 0, MAP_MEM_NAMED_CREATE | VM_PROT_DEFAULT,
                                             &entry, MACH_PORT_NULL) == KERN_SUCCESS, "create a named image backing");
            const auto mapped = mach_vm_map(task, &address, extent, 0, VM_FLAGS_ANYWHERE, entry, 0, false,
                                            VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE);
            mach_port_deallocate(task, entry);
            require(mapped == KERN_SUCCESS && extent == length, "map the named image backing");
        }
        *static_cast<volatile char*>(data()) = 1;
    }
    ~Pages() { if (address) mach_vm_deallocate(mach_task_self(), address, length); }
    void* data() const { return reinterpret_cast<void*>(address); }
};

id<MTLBuffer> import(id<MTLDevice> device, const Pages& pages)
{
    auto buffer = [device newBufferWithBytesNoCopy:pages.data() length:pages.length options:shared deallocator:nil];
    require(buffer && buffer.contents == pages.data(), "import must alias the caller's range");
    return buffer;
}

void touch(id<MTLDevice> device, const Pages& pages)
{
    @autoreleasepool { import(device, pages); }
}

void awaitUnpin(uint64_t baseline)
{
    for (unsigned i = 0; i < 200 && readStats().liveImports != baseline; ++i)
        usleep(5000);
    require(readStats().liveImports == baseline, "idle no-copy import failed to unpin");
}

void reuseAndRemap(id<MTLDevice> device)
{
    Pages pages(vm_page_size);
    const auto before = readStats();
    uint64_t iova;
    @autoreleasepool {
        iova = import(device, pages).gpuAddress;
    }
    @autoreleasepool {
        require(import(device, pages).gpuAddress == iova && readStats().boImports == before.boImports + 1,
                "re-import after the original Metal wrapper was released");
    }

    // Replace the object while its old kernel import is idle in the cache.
    const auto address = pages.address;
    require(mach_vm_allocate(mach_task_self(), &pages.address, pages.length, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) == KERN_SUCCESS &&
            pages.address == address, "replace the backing at the same virtual address");
    *static_cast<char*>(pages.data()) = 73;
    @autoreleasepool {
        auto buffer = import(device, pages);
        const auto after = readStats();
        require(after.boImports == before.boImports + 2 && after.liveImports == before.liveImports + 1 &&
                *static_cast<char*>(buffer.contents) == 73, "replacement VM object must miss and evict the old import");
    }
    require(mach_vm_deallocate(mach_task_self(), pages.address, pages.length) == KERN_SUCCESS, "free the replacement range");
    pages.address = 0;
    awaitUnpin(before.liveImports);
    puts("PASS sequential reuse, address reuse miss and idle unpin");
}

void concurrentOwners(id<MTLDevice> device)
{
    Pages pages(vm_page_size);
    const auto before = readStats();
    std::barrier start(3);
    std::array<std::atomic<unsigned>, 2> callbacks{};
    __strong id<MTLBuffer> buffers[2] = {nil, nil};
    auto* calls = &callbacks;
    std::thread threads[2];
    for (unsigned i = 0; i < 2; ++i) {
        threads[i] = std::thread([&, i] {
            @autoreleasepool {
                start.arrive_and_wait();
                buffers[i] = [device newBufferWithBytesNoCopy:pages.data() length:pages.length options:shared
                    deallocator:^(void*, NSUInteger) { ++(*calls)[i]; }];
            }
        });
    }
    start.arrive_and_wait();
    for (auto& thread : threads)
        thread.join();
    require(buffers[0] && buffers[1] && buffers[0] != buffers[1] &&
            buffers[0].gpuAddress == buffers[1].gpuAddress && readStats().boImports == before.boImports + 1,
            "two concurrent Metal owners must share one BoImport");

    buffers[0] = nil;
    require(callbacks[0] == 1 && callbacks[1] == 0 && readStats().liveImports == before.liveImports + 1,
            "first deallocator must run independently while the second owner stays pinned");
    buffers[1] = nil;
    require(callbacks[1] == 1 && readStats().liveImports == before.liveImports, "last owner releases the kernel pin");
    @autoreleasepool {
        import(device, pages);
        require(readStats().boImports == before.boImports + 2, "a deallocator invalidates the cache entry");
    }
    awaitUnpin(before.liveImports);
    puts("PASS concurrent import, independent deallocators and last-owner unpin");
}

void boundsAndPurge(id<MTLDevice> device)
{
    const auto before = readStats();
    {
        std::vector<std::unique_ptr<Pages>> pages;
        for (unsigned i = 0; i < 17; ++i)
            pages.push_back(std::make_unique<Pages>(vm_page_size));
        for (unsigned i = 0; i < 16; ++i)
            touch(device, *pages[i]);
        touch(device, *pages[0]); // Promote the first entry over the second.
        touch(device, *pages[16]);
        const auto full = readStats();
        printf("LRU after 17 ranges: %llu live, %u new kernel imports\n",
               (unsigned long long)(full.liveImports - before.liveImports), full.boImports - before.boImports);
        require(full.liveImports == before.liveImports + 16 &&
                full.boImports == before.boImports + 17, "entry bound must unpin the LRU import");
        touch(device, *pages[0]);
        require(readStats().boImports == before.boImports + 17, "the recently used import was evicted");
        touch(device, *pages[1]);
        require(readStats().boImports == before.boImports + 18, "the least recently used import was retained");
        awaitUnpin(before.liveImports);
    }
    {
        constexpr size_t bytes = 12 * 1024 * 1024;
        const Pages first(bytes), second(bytes), third(bytes);
        touch(device, first);
        touch(device, second);
        touch(device, third);
        require(readStats().liveImports == before.liveImports + 2 &&
                readStats().liveImportBytes == before.liveImportBytes + 2 * bytes, "byte bound must unpin before admission");
        awaitUnpin(before.liveImports);
    }
    {
        Pages purgeable(vm_page_size, true);
        const auto imports = readStats().boImports;
        @autoreleasepool { import(device, purgeable); }
        require(readStats().liveImports == before.liveImports, "purgeable import stayed wired while idle");
        int state = VM_PURGABLE_EMPTY;
        require(mach_vm_purgable_control(mach_task_self(), purgeable.address, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS,
                "purge the VM object");
        state = VM_PURGABLE_NONVOLATILE;
        require(mach_vm_purgable_control(mach_task_self(), purgeable.address, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS &&
                (state & VM_PURGABLE_STATE_MASK) == VM_PURGABLE_EMPTY, "reuse the same purged VM object");
        @autoreleasepool { import(device, purgeable); }
        require(readStats().boImports == imports + 2 && readStats().liveImports == before.liveImports,
                "purged range should take a fresh import");
    }
    puts("PASS entry and byte limits, LRU unpin and purge");
}

void deviceLoss(id<MTLDevice> device)
{
    Pages pages(vm_page_size);
    const auto before = readStats();
    @autoreleasepool { import(device, pages); }
    require(readStats().liveImports == before.liveImports + 1, "cache should own one idle pin before loss");

    auto command = [[device newCommandQueue] commandBuffer];
    auto blit = [command blitCommandEncoder];
    [blit fillBuffer:[device newBufferWithLength:64 options:shared] range:NSMakeRange(0, 64) value:1];
    [blit endEncoding];
    require(dmLoseConnection(), "inject a lost Direct connection");
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusError && readStats().liveImports == before.liveImports,
            "device loss must release the idle import");
    puts("PASS device loss clears cache");
}
} // namespace noCopyFixture

void dm80(id<MTLDevice> device, char** argv)
{
    if (std::string_view(argv[5]).ends_with("+loss")) {
        noCopyFixture::deviceLoss(device);
    } else {
        noCopyFixture::reuseAndRemap(device);
        noCopyFixture::concurrentOwners(device);
        noCopyFixture::boundsAndPurge(device);
    }
}
