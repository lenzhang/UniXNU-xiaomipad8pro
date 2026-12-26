/* SPDX-License-Identifier: MIT */
// dm-213: what argument buffers reach is settled when the command buffer is committed. The application may take a
// handle, fill or attach a residency set, or give the queue one, until then; what it does later changes nothing for
// this command buffer, which keeps what it found until it is done. A set holds memory: all of a heap, wherever a
// texture lies in it, and the pages of a buffer without a copy, whichever buffer the texture was made on. Coded
// textures found that late are still decoded before their encoder and encoded after it, merged with others or not.
// The kernels run here: this case looks a handle up in the memory a dispatch bound, and reads or writes the texel.

namespace settledFixture {

constexpr size_t slots = 8;
constexpr uint32_t stored = 0x5707ed;
std::atomic<unsigned> ran;       // kernels that this case ran
dispatch_block_t during;         // called by the next kernel that writes, before it does

// The image a handle finds in the table of a dispatch, null: the neutral one.
const detail::MockDispatch::Image* find(const detail::MockDispatch& d, uint64_t id)
{
    const auto rows = d.lookups[0];
    const size_t count = rows.size() / 4;
    size_t elements = 1;
    for (size_t i = 0; i < count; ++i)
        elements += rows[4 * i + 2] != 0;
    const auto row = rows.subspan(4 * (uint32_t(id) & (count - 1)), 4);
    if ((row[0] | uint64_t(row[1]) << 32) != id || !row[2])
        return nullptr;
    // An element has one descriptor per image class the shader names. The mock lists those that are not neutral.
    const size_t stride = std::max<size_t>(1, d.images.size() / elements);
    const auto image = std::ranges::find_if(d.images, [&](const auto& one) { return one.slot / stride == row[2] && one.width > 1; });
    return image == d.images.end() ? nullptr : &*image;
}
void kernel(const detail::MockDispatch& d)
{
    if (d.lookups[0].empty() || d.arguments[0].bytes.empty())
        return;   // not one of ours
    uint64_t id[slots]{};
    std::memcpy(id, d.arguments[0].bytes.data(), std::min(sizeof(id), d.arguments[0].bytes.size()));
    ++ran;
    if (d.arguments[1].bytes.empty()) {
        if (auto block = std::exchange(during, nil))
            block();
        if (const auto* image = find(d, id[0]))
            std::memcpy(const_cast<std::byte*>(image->bytes.data()), &stored, sizeof(stored));
        return;
    }
    for (size_t i = 0; i < slots; ++i) {
        const auto* image = find(d, id[i]);
        uint32_t texel = 0;
        if (image)
            std::memcpy(&texel, image->bytes.data(), sizeof(texel));
        std::memcpy(d.arguments[1].bytes.data() + 4 * i, &texel, sizeof(texel));
    }
}

} // namespace settledFixture

static void dm213(id<MTLDevice> device, char** argv)
{
    using namespace settledFixture;
    reachFixture::open(argv);
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        struct Images { array<texture2d<uint>, 8> t [[id(0)]]; };
        struct Target { texture2d<uint, access::write> t [[id(0)]]; };
        struct Bag { texture2d<float> t [[id(0)]]; };
        kernel void load(constant Images& a [[buffer(0)]], device uint* out [[buffer(1)]], uint i [[thread_position_in_grid]])
        { out[i] = a.t[i].read(uint2(0)).x; }
        kernel void store(constant Target& a [[buffer(0)]]) { a.t.write(uint4(0x5707ed), uint2(0)); }
        kernel void sample(constant Bag& a [[buffer(0)]], device float4* out [[buffer(1)]]) { out[0] = a.t.read(uint2(1)); }
        kernel void plain(device uint* out [[buffer(0)]]) { out[0] += 1; }
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        vertex float4 moved(uint i [[vertex_id]], constant Bag& b [[buffer(0)]]) { return b.t.read(uint2(i, 0)); }
        fragment float4 white() { return 1; }
        fragment float4 bagged(constant Bag& b [[buffer(0)]]) { return b.t.read(uint2(1, 1)); })" options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm213 library");
    const auto pipeline = [&](NSString* name) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [library newFunctionWithName:name];
        desc.supportIndirectCommandBuffers = YES;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm213 pipeline");
        return state;
    };
    auto load = pipeline(@"load"), store = pipeline(@"store"), sample = pipeline(@"sample"), plain = pipeline(@"plain");
    const auto drawing = [&](NSString* vertex, NSString* fragment) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:vertex];
        desc.fragmentFunction = [library newFunctionWithName:fragment];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm213 render pipeline");
        return state;
    };
    auto inFragment = drawing(@"full", @"bagged"), inVertex = drawing(@"moved", @"white");
    auto target = [device newTextureWithDescriptor:dm188Fixture::describe(MTLPixelFormatBGRA8Unorm, 32, 32)];
    auto queue = [device newCommandQueue];

    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    const auto fill = [](id<MTLTexture> texture, uint32_t value) {
        require(texture, "dm213 texture");
        std::vector<uint32_t> texels(texture.width * texture.height, value);
        [texture replaceRegion:MTLRegionMake2D(0, 0, texture.width, texture.height) mipmapLevel:0
                     withBytes:texels.data() bytesPerRow:4 * texture.width];
        return texture;
    };
    const auto newSet = [&](id<MTLAllocation> held = nil) {
        auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
        require(set, "dm213 residency set");
        if (held)
            [set addAllocation:held];
        [set commit];
        return set;
    };
    unsigned failures = 0;
    const auto expect = [&](bool passed, const std::string& what) {
        if (!passed)
            std::printf("dm213 FAILED: %s\n", what.c_str()), ++failures;
    };
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(kernel);
    std::shared_ptr<void> restore(nullptr, [=](void*) { callback(nullptr); });

    // One kernel that reads up to `slots` handles, by a dispatch or an indirect command.
    struct Read {
        id<MTLBuffer> handles, result;
        void name(size_t slot, id<MTLTexture> texture) const
        {
            const auto id = texture.gpuResourceID;
            std::memcpy(static_cast<std::byte*>(handles.contents) + 8 * slot, &id, 8);
        }
        uint32_t operator[](size_t slot) const { return static_cast<const uint32_t*>(result.contents)[slot]; }
    };
    const auto newRead = [&] {
        Read read{[device newBufferWithLength:8 * slots options:shared], [device newBufferWithLength:4 * slots options:shared]};
        std::memset(read.result.contents, 0xee, read.result.length);
        return read;
    };
    const auto record = [&](id<MTLCommandBuffer> commands, const Read& read, bool indirect, id<MTLResource> declared = nil) {
        auto encoder = [commands computeCommandEncoder];
        if (declared)
            [encoder useResource:declared usage:MTLResourceUsageRead];
        if (indirect) {
            auto* spec = [MTLIndirectCommandBufferDescriptor new];
            spec.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
            spec.inheritBuffers = NO;
            spec.inheritPipelineState = NO;
            spec.maxKernelBufferBindCount = 2;
            auto icb = [device newIndirectCommandBufferWithDescriptor:spec maxCommandCount:1 options:shared];
            auto command = [icb indirectComputeCommandAtIndex:0];
            [command setComputePipelineState:load];
            [command setKernelBuffer:read.handles offset:0 atIndex:0];
            [command setKernelBuffer:read.result offset:0 atIndex:1];
            [command concurrentDispatchThreads:MTLSizeMake(slots, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        } else {
            [encoder setComputePipelineState:load];
            [encoder setBuffer:read.handles offset:0 atIndex:0];
            [encoder setBuffer:read.result offset:0 atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(slots, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [encoder endEncoding];
    };
    const std::string how[] = {" (a dispatch)", " (an indirect command)"};

    // A handle asked for after the encoder has ended.
    for (const bool indirect : {false, true}) {
        auto texture = fill([device newTextureWithDescriptor:desc], 0x101);
        auto read = newRead();
        auto commands = [queue commandBuffer];
        record(commands, read, indirect, texture);
        read.name(0, texture);
        finish(commands);
        expect(read[0] == 0x101, "a declared texture whose handle is taken after endEncoding" + how[indirect]);
    }
    // The same for a texture that the encoder reaches through the surface of the declared one.
    {
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64,
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256});
        auto declared = fill([device newTextureWithDescriptor:desc iosurface:surface plane:0], 0x102);
        auto twin = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        auto read = newRead();
        auto commands = [queue commandBuffer];
        record(commands, read, false, declared);
        read.name(0, twin);
        finish(commands);
        expect(read[0] == 0x102, "a twin whose handle is taken after endEncoding");
        CFRelease(surface);
    }
    // And one taken by another thread while the dispatch is recorded.
    {
        unsigned missed = 0;
        for (unsigned i = 0; i < 100; ++i) @autoreleasepool {
            auto texture = fill([device newTextureWithDescriptor:desc], 0x200 + i);
            auto read = newRead();
            auto commands = [queue commandBuffer];
            std::barrier start(2);
            std::thread other([&] {
                start.arrive_and_wait();
                read.name(0, texture);
            });
            start.arrive_and_wait();
            record(commands, read, false, texture);
            other.join();
            finish(commands);
            missed += read[0] != 0x200 + i;
        }
        expect(!missed, "a handle taken while the dispatch is recorded: " + std::to_string(missed) + " of 100 read zero");
    }

    // A set holds a heap: every texture in it, wherever it was placed. One in another heap stays out.
    auto* heapSpec = [MTLHeapDescriptor new];
    heapSpec.type = MTLHeapTypePlacement;
    heapSpec.size = 1 << 20;
    heapSpec.storageMode = MTLStorageModeShared;
    auto heap = [device newHeapWithDescriptor:heapSpec], apart = [device newHeapWithDescriptor:heapSpec];
    const auto need = [device heapTextureSizeAndAlignWithDescriptor:desc];
    const NSUInteger step = (need.size + need.align - 1) / need.align * need.align;
    auto root = fill([heap newTextureWithDescriptor:desc offset:0], 0x301);
    auto middle = fill([heap newTextureWithDescriptor:desc offset:3 * step], 0x302);
    auto last = fill([heap newTextureWithDescriptor:desc offset:5 * step], 0x303);
    auto stranger = fill([apart newTextureWithDescriptor:desc offset:3 * step], 0x304);
    for (const bool indirect : {false, true}) {
        auto read = newRead();
        read.name(0, root), read.name(1, middle), read.name(2, last), read.name(3, stranger);
        auto commands = [queue commandBuffer];
        [commands useResidencySet:newSet(heap)];
        record(commands, read, indirect);
        finish(commands);
        expect(read[0] == 0x301, "the texture at the start of a heap in a set" + how[indirect]);
        expect(read[1] == 0x302 && read[2] == 0x303, "textures at other placements of a heap in a set" + how[indirect]);
        expect(!read[3], "a texture of another heap reads zero" + how[indirect]);
    }

    // Two buffers without a copy over the same pages have two GPU addresses.
    {
        constexpr size_t page = 16384;
        void* memory = nullptr;
        require(!posix_memalign(&memory, page, 8 * page), "dm213 pages");
        std::memset(memory, 0, 8 * page);
        const auto over = [&](size_t first, size_t count) {
            auto buffer = [device newBufferWithBytesNoCopy:static_cast<char*>(memory) + first * page length:count * page
                                                   options:shared deallocator:nil];
            require(buffer, "dm213 buffer without a copy");
            return buffer;
        };
        @autoreleasepool {
            auto whole = over(0, 8), part = over(2, 2), rest = over(6, 2);
            require(whole.gpuAddress + 2 * page != part.gpuAddress, "dm213 the buffers have addresses of their own");
            const auto in = [&](size_t at, uint32_t value) {
                return fill([whole newTextureWithDescriptor:desc offset:at bytesPerRow:256], value);
            };
            auto inside = in(2 * page, 0x401), across = in(4 * page - 256 * 4, 0x402), beside = in(5 * page, 0x403);
            for (const bool set : {false, true}) {
                auto read = newRead();
                read.name(0, inside), read.name(1, across), read.name(2, beside);
                auto commands = [queue commandBuffer];
                if (set)
                    [commands useResidencySet:newSet(part)];
                record(commands, read, false, set ? nil : part);
                finish(commands);
                const std::string way = set ? " (in a set)" : " (declared)";
                expect(read[0] == 0x401, "a texture on the pages of another buffer" + way);
                expect(read[1] == 0x402, "a texture that begins on the last row of those pages" + way);
                expect(!read[2], "a texture of the same mapping on other pages reads zero" + way);
                // The other way round: the texture's own buffer is the small one.
                auto small = fill([rest newTextureWithDescriptor:desc offset:page bytesPerRow:256], 0x404);
                auto reverse = newRead();
                reverse.name(0, small), reverse.name(1, stranger);
                commands = [queue commandBuffer];
                if (set)
                    [commands useResidencySet:newSet(whole)];
                record(commands, reverse, false, set ? nil : whole);
                finish(commands);
                expect(reverse[0] == 0x404, "a texture inside the pages of a larger buffer" + way);
                expect(!reverse[1], "a texture on unrelated memory reads zero" + way);
            }
        }
        free(memory);
    }

    // Sets change on either side of the commit. The gate keeps the worker away until the second change is made.
    enum { attach, enqueue, add, held, removed, pending, dequeued, late, lateQueue, dropped, ways };
    const char* const changes[ways] = {"a set attached after the encoder ended", "a set given to the queue after it",
        "a texture added to an attached set after it", "a texture removed after the commit", "a texture removed and committed before the commit",
        "a removal that the set has not committed", "a set taken from the queue before the commit", "a texture added after the commit",
        "a set given to the queue after the commit", "a texture nobody but the set held"};
    for (const bool indirect : {false, true})
        for (int way = 0; way < ways; ++way) @autoreleasepool {
            const bool reached = way != removed && way != dequeued && way != late && way != lateQueue;
            auto own = [device newCommandQueue];
            auto gate = [device newSharedEvent];
            auto read = newRead();
            id<MTLTexture> texture = fill([device newTextureWithDescriptor:desc], 0x500 + way);
            read.name(0, texture);
            const bool starts = way == held || way == removed || way == pending || way == dequeued || way == dropped;
            auto set = newSet(starts || way == attach || way == enqueue || way == lateQueue ? texture : nil);
            auto commands = [own commandBuffer];
            if (way == dequeued)
                [own addResidencySet:set];
            else if (starts || way == add || way == late)
                [commands useResidencySet:set];
            [commands encodeWaitForEvent:gate value:1];
            record(commands, read, indirect);
            switch (way) {
            case attach: [commands useResidencySet:set]; break;
            case enqueue: [own addResidencySet:set]; break;
            case add: [set addAllocation:texture]; [set commit]; break;
            case removed: [set removeAllocation:texture]; [set commit]; break;
            case pending: [set removeAllocation:texture]; break;
            case dequeued: [own removeResidencySet:set]; break;
            }
            __weak id<MTLTexture> alive = texture;
            if (way == dropped)
                texture = nil;
            [commands commit];
            switch (way) {
            case held: case dropped: [set removeAllAllocations]; [set commit]; break;
            case late: [set addAllocation:texture]; [set commit]; break;
            case lateQueue: [own addResidencySet:set]; break;
            }
            if (way == dropped)
                expect(alive != nil, "the command buffer keeps what it found" + how[indirect]);
            gate.signaledValue = 1;
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusCompleted, "dm213 a set that changes");
            expect(read[0] == (reached ? 0x500u + way : 0u), changes[way] + how[indirect]);
        }
    // A command buffer that is never committed lets go of everything.
    {
        __weak id<MTLTexture> alive = nil;
        @autoreleasepool {
            auto texture = fill([device newTextureWithDescriptor:desc], 0x600);
            alive = texture;
            auto read = newRead();
            read.name(0, texture);
            auto commands = [queue commandBuffer];
            [commands useResidencySet:newSet(texture)];
            record(commands, read, false);
        }
        expect(!alive, "an abandoned command buffer keeps nothing");
    }
    // Empty sets cost nothing and reach nothing.
    {
        auto texture = fill([device newTextureWithDescriptor:desc], 0x601);
        auto read = newRead();
        read.name(0, texture);
        const auto before = reachFixture::counts();
        auto commands = [queue commandBuffer];
        [commands useResidencySet:newSet()];
        record(commands, read, false);
        finish(commands);
        const auto after = reachFixture::counts(before);
        expect(!read[0] && !after.contains("implied_set"), "an empty set");
    }

    // Draws: the address a stage samples.
    const auto address = [](id<MTLTexture> texture) {
        return uint64_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel_registerName("virtualAddress")));
    };
    const auto draw = [&](id<MTLCommandBuffer> commands, id<MTLBuffer> handles, bool vertex, MTLLoadAction action = MTLLoadActionClear) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = action;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:vertex ? inVertex : inFragment];
        if (vertex)
            [encoder setVertexBuffer:handles offset:0 atIndex:0];
        else
            [encoder setFragmentBuffer:handles offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    };
    auto* colour = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    colour.usage = MTLTextureUsageShaderRead;
    colour.storageMode = MTLStorageModeShared;
    auto* keep = [NSMutableArray array];   // no address comes back (dm-211)
    for (const bool vertex : {false, true})
        for (const int way : {attach, enqueue, removed, dequeued}) @autoreleasepool {
            auto own = [device newCommandQueue];
            auto texture = [device newTextureWithDescriptor:colour];
            [keep addObject:texture];
            auto read = newRead();
            [keep addObject:read.handles];
            read.name(0, texture);
            auto set = newSet(texture);
            const auto draws = dm188Fixture::run(own, ^(id<MTLCommandBuffer> commands) {
                if (way == removed)
                    [commands useResidencySet:set];
                if (way == dequeued)
                    [own addResidencySet:set];
                draw(commands, read.handles, vertex);
                if (way == attach)
                    [commands useResidencySet:set];
                if (way == enqueue)
                    [own addResidencySet:set];
                if (way == removed)
                    [set removeAllocation:texture], [set commit];
                if (way == dequeued)
                    [own removeResidencySet:set];
            });
            require(!draws.empty(), "dm213 a draw");
            const auto* end = draws.back().sampled + draws.back().sampledCount;
            const bool found = std::find(draws.back().sampled, end, address(texture)) != end;
            expect(found == (way == attach || way == enqueue), std::string(changes[way]) + (vertex ? " (a vertex stage)" : " (a fragment stage)"));
        }

    // Coded textures from a set that comes after everything is recorded: 4:2:0 with ten bits, read through a companion.
    // In order: a kernel that has nothing to do with it, the decode, and the kernel that reads the companion.
    {
        using namespace dm188Fixture;
        const auto recordKernel = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
        const auto kernelDraws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
        const auto kernelDispatches = symbol<decltype(&piano_phase3_host_kernel_dispatches)>("piano_phase3_host_kernel_dispatches");
        Surface wide('x420', 32, 32, {{32, 32, 2}, {16, 16, 4}});
        auto video = [device newTextureWithDescriptor:describe(505, 32, 32) iosurface:wide.ref plane:0];
        require(video, "dm213 video texture");
        auto read = newRead();
        read.name(0, video);
        auto counter = [device newBufferWithLength:16 options:shared];
        const auto count = [&](id<MTLCommandBuffer> commands) {
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:plain];
            [encoder setBuffer:counter offset:0 atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
        };
        for (const bool copy : {false, true}) {
            auto from = [device newBufferWithLength:64 options:shared], to = [device newBufferWithLength:64 options:shared];
            std::memset(from.contents, 0x5a, 64);
            Draws draws(16);
            std::vector<DirectHostKernelDispatch> dispatches(16);
            recordKernel(true);
            {
                auto commands = [[device newCommandQueue] commandBuffer];
                count(commands);
                if (copy) {
                    auto blit = [commands blitCommandEncoder];
                    [blit copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:64];
                    [blit endEncoding];
                }
                auto encoder = [commands computeCommandEncoder];
                [encoder setComputePipelineState:sample];
                [encoder setBuffer:read.handles offset:0 atIndex:0];
                [encoder setBuffer:read.result offset:0 atIndex:1];
                [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [encoder endEncoding];
                count(commands);
                [commands useResidencySet:newSet(video)];
                finish(commands);
            }
            draws.resize(std::min(draws.size(), kernelDraws(draws.data(), draws.size())));
            dispatches.resize(std::min(dispatches.size(), kernelDispatches(dispatches.data(), dispatches.size())));
            recordKernel(false);
            const std::string what = copy ? " with a copy between the encoders" : " between merged encoders";
            std::erase_if(dispatches, [](const auto& one) { return one.groups[0] != 1; });   // the copy's own
            const auto reader = std::ranges::find_if(dispatches, [&](const auto& one) {
                return !draws.empty() && std::any_of(one.images, one.images + std::min<unsigned>(one.imageCount, 16),
                                                     [&](const auto& image) { return image.address == draws[0].target; });
            });
            expect(draws.size() == 1 && draws[0].sampledCount >= 2, "a video texture of a late set is decoded once" + what);
            expect(reader != dispatches.end(), "the kernel reads the companion" + what);
            if (!draws.empty() && reader != dispatches.end())
                expect(dispatches.front().ordinal < draws[0].ordinal && draws[0].ordinal < reader->ordinal &&
                       reader->ordinal <= dispatches.back().ordinal, "the decode stands before its kernel only" + what);
            expect(!copy || static_cast<const uint8_t*>(to.contents)[63] == 0x5a, "the copy beside a cut was made");
        }
        // Two passes over one target would continue each other; the second one's decode comes between them.
        const auto draws = run([device newCommandQueue], ^(id<MTLCommandBuffer> commands) {
            draw(commands, read.handles, false);
            draw(commands, read.handles, false, MTLLoadActionLoad);
            [commands useResidencySet:newSet(video)];
        });
        const uint64_t screen = address(target);
        expect(draws.size() == 4 && draws[0].target != screen && draws[1].target == screen && draws[2].target == draws[0].target &&
               draws[3].target == screen && std::find(draws[3].sampled, draws[3].sampled + draws[3].sampledCount, draws[2].target) !=
               draws[3].sampled + draws[3].sampledCount, "a video texture of a late set is decoded before each pass");
    }

    callback(nullptr);
    require(!failures, "dm213 a command buffer's reach is what was resident at its commit");
    printf("dm-213: %u kernels found what was resident at the commit\n", ran.load());
}
