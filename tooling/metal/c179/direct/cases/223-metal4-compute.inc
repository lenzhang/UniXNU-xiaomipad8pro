/* SPDX-License-Identifier: MIT */
// dm-223: Metal 4 compute encoders, which copy as well. The mock's callback does on the CPU what the kernel of this
// case does, so the results are numbers; the same work through Metal 3 gives the expected numbers, dispatches, copies
// and barriers. Then what only Metal 4 has: a table changed after a dispatch, addresses and IDs of dead objects, memory a
// shader reaches through a residency set, queue barriers, counter heaps, indirect command buffers copied and reset on
// the way, and indirect records outside their buffer.
// Before: the device had no Metal 4 queue.

namespace dm223Fixture {

const char* const source = R"(#include <metal_stdlib>
using namespace metal;
kernel void addTo(device uint* v [[buffer(0)]], constant uint& n [[buffer(1)]], uint i [[thread_position_in_grid]]) { v[i] += n; }
struct Reach { device uint* there; };
kernel void through(device uint* v [[buffer(0)]], constant Reach& r [[buffer(1)]], uint i [[thread_position_in_grid]]) { v[i] = r.there[i]; }
struct Images { texture2d<float> t [[id(0)]]; };
kernel void lookThrough(device uint* v [[buffer(0)]], constant Images& a [[buffer(1)]], uint i [[thread_position_in_grid]]) { v[i] = uint(a.t.read(uint2(i, 0)).x); }
kernel void look(device uint* v [[buffer(0)]], texture2d<float> t [[texture(0)]], uint i [[thread_position_in_grid]]) { v[i] = t.get_width(); }
)";

struct Seen {
    std::array<uint32_t, 3> groups;
    bool barrier;
    size_t bytes, images;
    bool operator==(const Seen&) const = default;
};
struct Model {
    bool adds = false;                 // run addTo
    std::vector<Seen> dispatches;
    std::vector<std::vector<uint64_t>> residents;
} model;

void complete(const detail::MockDispatch& dispatch)
{
    if (dispatch.blit)
        return;
    const auto& target = dispatch.arguments[0];
    model.dispatches.push_back({{dispatch.groups[0], dispatch.groups[1], dispatch.groups[2]}, dispatch.dependency_barrier,
                                target.bytes.size(), dispatch.images.size()});
    auto& residents = model.residents.emplace_back();
    for (const auto& resident : dispatch.residents)
        residents.push_back(resident.guest);
    if (!model.adds || target.bytes.empty() || dispatch.arguments[1].bytes.size() < 4)
        return;
    const uint32_t n = *reinterpret_cast<const uint32_t*>(dispatch.arguments[1].bytes.data());
    auto* values = reinterpret_cast<uint32_t*>(target.bytes.data());
    const size_t threads = size_t(dispatch.groups[0]) * dispatch.local[0];
    require(threads * 4 <= target.bytes.size(), "dm223 the model's threads are in the buffer");
    for (size_t i = 0; i < threads; ++i)
        values[i] += n;
}

struct Result {
    std::vector<uint32_t> out, copy;
    std::vector<Seen> dispatches;
    unsigned submittedDispatches = 0, barriers = 0;
};

} // namespace dm223Fixture

static void dm223(id<MTLDevice> device, char** argv)
{
    using namespace dm223Fixture;
    using dm221Fixture::commit;
    using dm221Fixture::failures;
    using dm221Fixture::ok;
    using dm221Fixture::table;
    if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = [device respondsToSelector:@selector(newMTL4CommandQueue)] ? [device newMTL4CommandQueue] : nil;
    require(queue != nil, "dm223 the device makes a Metal 4 queue");
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@(source) options:nil error:&error];
    require(shaders != nil, error.localizedDescription.UTF8String ?: "dm223 shaders");
    const auto kernel = [&](NSString* name, bool indirect = false) {
        auto* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = [shaders newFunctionWithName:name];
        d.supportIndirectCommandBuffers = indirect;
        auto state = [device newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&error];
        require(state != nil, error.localizedDescription.UTF8String ?: "dm223 kernel");
        return state;
    };
    auto addTo = kernel(@"addTo"), through = kernel(@"through"), look = kernel(@"look"), lookThrough = kernel(@"lookThrough"), addIndirect = kernel(@"addTo", true);
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(complete);
    model.adds = true;

    auto allocator = [device newCommandAllocator];
    auto buffer = [device newCommandBuffer];
    auto bindings = table(device, 4, 2, 1);
    const auto compute = [&](const char* what, auto&& encode) {
        [buffer beginCommandBufferWithAllocator:allocator];
        auto encoder = [buffer computeCommandEncoder];
        [encoder setArgumentTable:bindings];
        encode(encoder);
        [encoder endEncoding];
        [buffer endCommandBuffer];
        ok(commit(queue, {buffer}), what);
    };
    const auto number = [&](std::initializer_list<uint32_t> values) {
        return [device newBufferWithBytes:values.begin() length:values.size() * 4 options:shared];
    };
    const MTLSize one = MTLSizeMake(1, 1, 1);

    // --- The same work twice: bindings changed between dispatches, a barrier, copies between them, indirect groups.
    const auto run = [&](bool metal4) {
        auto out = [device newBufferWithLength:512 options:shared], copy = [device newBufferWithLength:512 options:shared];
        auto numbers = number({1, 0, 0, 0, 10, 0, 0, 0, 100, 0, 0, 0});
        const MTLDispatchThreadgroupsIndirectArguments groups[] = {{{9, 9, 9}}, {{5, 1, 1}}};
        auto indirect = [device newBufferWithBytes:groups length:sizeof(groups) options:shared];
        model.dispatches.clear();
        const auto before = readStats();
        if (metal4) {
            const auto bind = [&](id<MTLBuffer> target, NSUInteger offset, NSUInteger which) {
                [bindings setAddress:target.gpuAddress + offset atIndex:0];
                [bindings setAddress:numbers.gpuAddress + 16 * which atIndex:1];
            };
            compute("the common work", [&](id<MTL4ComputeCommandEncoder> encoder) {
                [encoder setComputePipelineState:addTo];
                bind(out, 0, 0);
                [encoder dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                bind(out, 256, 1);
                [encoder dispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:one];
                [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
                bind(out, 0, 2);
                [encoder dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:one];
                [encoder copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:512];
                [encoder fillBuffer:out range:NSMakeRange(384, 64) value:7];
                bind(copy, 0, 1);
                [encoder dispatchThreadgroupsWithIndirectBuffer:indirect.gpuAddress + 12 threadsPerThreadgroup:one];
                require(encoder.stages == (MTLStageDispatch | MTLStageBlit), "dm223 the encoder's stages");
            });
        } else {
            auto commands = [[device newCommandQueue] commandBuffer];
            auto encoder = [commands computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
            const auto bind = [&](id<MTLBuffer> target, NSUInteger offset, NSUInteger which) {
                [encoder setBuffer:target offset:offset atIndex:0];
                [encoder setBuffer:numbers offset:16 * which atIndex:1];
            };
            [encoder setComputePipelineState:addTo];
            bind(out, 0, 0);
            [encoder dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            bind(out, 256, 1);
            [encoder dispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:one];
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
            bind(out, 0, 2);
            [encoder dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:one];
            [encoder endEncoding];
            auto blit = [commands blitCommandEncoder];
            [blit copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:512];
            [blit fillBuffer:out range:NSMakeRange(384, 64) value:7];
            [blit endEncoding];
            encoder = [commands computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
            [encoder setComputePipelineState:addTo];
            bind(copy, 0, 1);
            [encoder dispatchThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:12 threadsPerThreadgroup:one];
            [encoder endEncoding];
            finish(commands);
        }
        const auto after = readStats();
        const auto read = [](id<MTLBuffer> from) {
            const auto* words = static_cast<const uint32_t*>(from.contents);
            return std::vector<uint32_t>(words, words + from.length / 4);
        };
        return Result{read(out), read(copy), model.dispatches, after.dispatches - before.dispatches,
                      after.dependencyBarriers - before.dependencyBarriers};
    };
    const auto expected = run(false), got = run(true);
    require(expected.out[0] == 101 && expected.out[4] == 1 && expected.out[64] == 10 && expected.dispatches.size() == 4,
            "dm223 the reference computes");
    require(got.out == expected.out && got.copy == expected.copy, "dm223 the numbers are Metal 3's");
    require(got.dispatches == expected.dispatches && got.submittedDispatches == expected.submittedDispatches &&
            got.barriers == expected.barriers, "dm223 the dispatches and barriers are Metal 3's");

    // --- Without a barrier two dispatches of one buffer pair run together; a queue barrier holds the next encoder back.
    auto left = [device newBufferWithLength:256 options:shared], right = [device newBufferWithLength:256 options:shared];
    auto two = number({2, 0, 0, 0});
    const auto barriers = [&](int from, bool acrossCommits) {
        const auto before = readStats();
        id<MTL4CommandBuffer> buffers[] = {[device newCommandBuffer], [device newCommandBuffer]};
        for (unsigned i = 0; i < 2; ++i) {
            [buffers[i] beginCommandBufferWithAllocator:[device newCommandAllocator]];
            auto encoder = [buffers[i] computeCommandEncoder];
            [encoder setArgumentTable:bindings];
            [encoder setComputePipelineState:addTo];
            if (from == 1 && i == 1)
                [encoder barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            [bindings setAddress:(i ? right : left).gpuAddress atIndex:0];
            [bindings setAddress:two.gpuAddress atIndex:1];
            [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:one];
            if (from == 0 && i == 0)
                [encoder barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
            [encoder endEncoding];
            [buffers[i] endCommandBuffer];
        }
        model.dispatches.clear();
        if (acrossCommits) {
            ok(commit(queue, {buffers[0]}), "the producer");
            ok(commit(queue, {buffers[1]}), "the consumer");
        } else {
            ok(commit(queue, {buffers[0], buffers[1]}), "producer and consumer");
        }
        require(model.dispatches.size() == 2, "dm223 both dispatches run");
        return readStats().dependencyBarriers - before.dependencyBarriers;
    };
    const unsigned free = barriers(-1, false);
    require(barriers(1, false) == free + 1 && barriers(0, false) == free + 1, "dm223 a queue barrier holds the next encoder back");

    // --- Objects die: a recorded dispatch keeps what it named, a table keeps nothing, dead names bind nothing.
    @autoreleasepool {
        uint64_t address = 0;
        MTLResourceID image{};
        __weak id<MTLBuffer> weak;
        const uint64_t failed = failures();
        [buffer beginCommandBufferWithAllocator:allocator];
        auto encoder = [buffer computeCommandEncoder];
        [encoder setArgumentTable:bindings];
        [encoder setComputePipelineState:addTo];
        auto result = [device newBufferWithLength:64 options:shared];
        @autoreleasepool {
            auto dying = number({40, 2});
            address = dying.gpuAddress;
            weak = dying;
            [bindings setAddress:result.gpuAddress atIndex:0];
            [bindings setAddress:address + 4 atIndex:1];
            [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
            auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:8 height:8 mipmapped:NO];
            image = [device newTextureWithDescriptor:d].gpuResourceID;
        }
        [encoder endEncoding];
        [buffer endCommandBuffer];
        ok(commit(queue, {buffer}), "a dispatch of a buffer the app let go of");
        require(((uint32_t*)result.contents)[0] == 2, "dm223 it read the buffer");
        require(failures() == failed, "dm223 and nothing is reported");
        for (int i = 0; i < 1000 && weak; ++i)
            usleep(1000);
        require(!weak, "dm223 the commit gives the buffer back");
        // The table still has the dead address, and gets the dead texture: one report each, and the kernel, which needs
        // the buffer, does not run on stale memory: Metal 3 with nothing bound there.
        [bindings setTexture:image atIndex:0];
        model.dispatches.clear();
        [buffer beginCommandBufferWithAllocator:allocator];
        encoder = [buffer computeCommandEncoder];
        [encoder setArgumentTable:bindings];
        [encoder setComputePipelineState:addTo];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder endEncoding];
        [buffer endCommandBuffer];
        const auto dead = commit(queue, {buffer});
        require([dead.error.localizedDescription containsString:@"binding is missing"] && model.dispatches.empty() &&
                failures() >= failed + 2 && ((uint32_t*)result.contents)[0] == 2, "dm223 dead names bind nothing and are reported");
        [bindings setTexture:MTLResourceID{} atIndex:0];
        [bindings setAddress:0 atIndex:1];
        // Past the table's end: reported, and the table is as it was.
        const uint64_t again = failures();
        [bindings setAddress:address atIndex:4];
        [bindings setTexture:image atIndex:2];
        [bindings setSamplerState:image atIndex:9];
        [bindings setAddress:result.gpuAddress attributeStride:16 atIndex:0];
        require(failures() == again + 4, "dm223 an index past the table's end is reported");
    }

    // --- Memory only a pointer names: resident through a set of the queue or of the command buffer.
    {
        auto there = number({11, 12, 13, 14});
        auto reach = [device newBufferWithLength:8 options:shared];
        *(uint64_t*)reach.contents = there.gpuAddress;
        auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
        [set addAllocation:there];
        [set commit];
        const auto reaches = [&](bool ofBuffer) {
            model.residents.clear();
            [buffer beginCommandBufferWithAllocator:allocator];
            if (ofBuffer)
                [buffer useResidencySet:set];
            auto encoder = [buffer computeCommandEncoder];
            [encoder setArgumentTable:bindings];
            [encoder setComputePipelineState:through];
            [bindings setAddress:left.gpuAddress atIndex:0];
            [bindings setAddress:reach.gpuAddress atIndex:1];
            [encoder dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:one];
            [encoder endEncoding];
            [buffer endCommandBuffer];
            const auto result = commit(queue, {buffer});
            return !result.error && model.residents.size() == 1 &&
                   std::ranges::find(model.residents[0], there.gpuAddress) != model.residents[0].end();
        };
        model.adds = false;
        require(!reaches(false), "dm223 without a residency set the memory is not resident");
        require(reaches(true), "dm223 a command buffer's residency set");
        [queue addResidencySet:set];
        require(reaches(false), "dm223 a queue's residency set");
        [queue removeResidencySet:set];
        require(!reaches(false), "dm223 a removed residency set");
        // A texture made as a render target only, which some apps sample all the same: through an argument buffer the kernel
        // finds what it finds where Metal 3 declares the texture. A buffer of the set whose address nobody has is left alone.
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        auto image = [device newTextureWithDescriptor:d];
        auto unnamed = [device newBufferWithLength:4096 options:shared];
        auto arguments = [device newBufferWithLength:8 options:shared];
        *(uint64_t*)arguments.contents = image.gpuResourceID._impl;
        [set removeAllAllocations];
        [set addAllocation:image];
        [set addAllocation:unnamed];
        [set commit];
        const auto images = [&](auto&& run) {
            model.dispatches.clear();
            model.residents.clear();
            run();
            require(model.dispatches.size() == 1, "dm223 one dispatch with an argument buffer");
            return model.dispatches[0].images;
        };
        const size_t declared = images([&] {
            auto commands = [[device newCommandQueue] commandBuffer];
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:lookThrough];
            [encoder setBuffer:left offset:0 atIndex:0];
            [encoder setBuffer:arguments offset:0 atIndex:1];
            [encoder useResource:image usage:MTLResourceUsageRead];
            [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
            [encoder endEncoding];
            finish(commands);
        });
        const auto throughSet = [&] {
            return images([&] {
                [bindings setAddress:left.gpuAddress atIndex:0];
                [bindings setAddress:arguments.gpuAddress atIndex:1];
                [buffer beginCommandBufferWithAllocator:allocator];
                [buffer useResidencySet:set];
                auto encoder = [buffer computeCommandEncoder];
                [encoder setArgumentTable:bindings];
                [encoder setComputePipelineState:lookThrough];
                [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
                [encoder endEncoding];
                [buffer endCommandBuffer];
                ok(commit(queue, {buffer}), "a texture in an argument buffer");
            });
        };
        const size_t found = throughSet();
        const auto residents = model.residents[0];
        require(declared && found == declared, "dm223 a render target in a residency set is found by its ID");
        const uint64_t address = unnamed.gpuAddress;
        require(std::ranges::find(residents, address) == residents.end() && throughSet() == declared &&
                std::ranges::find(model.residents[0], address) != model.residents[0].end(),
                "dm223 a buffer is resident for shaders once its address is known, and not before");
        model.adds = true;
    }

    // --- Textures and samplers by ID.
    {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:16 mipmapped:NO];
        auto image = [device newTextureWithDescriptor:d];
        model.adds = false;
        model.dispatches.clear();
        [bindings setTexture:image.gpuResourceID atIndex:0];
        [bindings setAddress:left.gpuAddress atIndex:0];
        compute("a texture", [&](id<MTL4ComputeCommandEncoder> encoder) {
            [encoder setComputePipelineState:look];
            [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        });
        require(model.dispatches.size() == 1 && model.dispatches[0].images == 1, "dm223 a texture bound by its ID");
        model.adds = true;
    }

    // --- Commands: copied, one reset, run with the encoder's bindings, all of one encoder.
    {
        auto* d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        d.inheritPipelineState = NO;
        d.inheritBuffers = NO;
        d.maxKernelBufferBindCount = 2;
        const auto commandsOf = [&] { return [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:shared]; };
        auto from = commandsOf(), to = commandsOf();
        auto result = [device newBufferWithLength:64 options:shared];
        for (NSUInteger i = 0; i < 4; ++i) {
            auto command = [from indirectComputeCommandAtIndex:i];
            [command setComputePipelineState:addIndirect];
            [command setKernelBuffer:result offset:0 atIndex:0];
            [command setKernelBuffer:two offset:0 atIndex:1];
            [command concurrentDispatchThreadgroups:MTLSizeMake(i + 1, 1, 1) threadsPerThreadgroup:one];
        }
        auto set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
        [set addAllocation:result];
        [set addAllocation:two];
        [set commit];
        [queue addResidencySet:set];
        const MTLIndirectCommandBufferExecutionRange ranges[] = {{0, 0}, {1, 3}};
        auto range = [device newBufferWithBytes:ranges length:sizeof(ranges) options:shared];
        model.dispatches.clear();
        compute("indirect commands", [&](id<MTL4ComputeCommandEncoder> encoder) {
            [encoder copyIndirectCommandBuffer:from sourceRange:NSMakeRange(0, 4) destination:to destinationIndex:0];
            [encoder resetCommandsInBuffer:to withRange:NSMakeRange(2, 1)];
            [encoder optimizeIndirectCommandBuffer:to withRange:NSMakeRange(0, 4)];
            [encoder executeCommandsInBuffer:to indirectBuffer:range.gpuAddress + sizeof(ranges[0])];
            [encoder executeCommandsInBuffer:from withRange:NSMakeRange(0, 1)];
        });
        std::vector<uint32_t> groups;
        for (const auto& seen : model.dispatches)
            groups.push_back(seen.groups[0]);
        require(groups == std::vector<uint32_t>{2, 4, 1}, "dm223 the copied commands without the reset one, then the first");
        require(((uint32_t*)result.contents)[0] == 6 && ((uint32_t*)result.contents)[3] == 2, "dm223 with their bindings");
        [queue removeResidencySet:set];
    }

    // --- Counter heaps: a command buffer's, an encoder's and a pass's timestamps, resolved by the GPU's order.
    {
        auto* d = [MTL4CounterHeapDescriptor new];
        d.type = MTL4CounterHeapTypeTimestamp;
        d.count = 6;
        auto heap = [device newCounterHeapWithDescriptor:d error:&error];
        require(heap != nil, "dm223 counter heap");
        auto resolved = [device newBufferWithLength:64 options:shared];
        std::memset(resolved.contents, 0xee, 64);
        auto* t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        t.storageMode = MTLStorageModePrivate;
        auto* pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:t];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto flat = renderPipeline(device, library(device, argv[2]), MTLPixelFormatBGRA8Unorm, false, false, false);
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        [buffer beginCommandBufferWithAllocator:allocator];
        [buffer writeTimestampIntoHeap:heap atIndex:0];
        auto encoder = [buffer computeCommandEncoder];
        [encoder setArgumentTable:bindings];
        [encoder setComputePipelineState:addTo];
        [bindings setAddress:left.gpuAddress atIndex:0];
        [bindings setAddress:two.gpuAddress atIndex:1];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:heap atIndex:1];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed intoHeap:heap atIndex:2];
        [encoder endEncoding];
        [bindings setAddress:vertex.gpuAddress atIndex:0];
        auto render = [buffer renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:flat];
        [render setArgumentTable:bindings atStages:MTLRenderStageVertex];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageVertex intoHeap:heap atIndex:3];
        [render writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageFragment intoHeap:heap atIndex:4];
        [render endEncoding];
        [buffer resolveCounterHeap:heap withRange:NSMakeRange(0, 5) intoBuffer:MTL4BufferRangeMake(resolved.gpuAddress + 8, 40)
                         waitFence:nil updateFence:nil];
        [buffer endCommandBuffer];
        ok(commit(queue, {buffer}), "timestamps");
        const auto* stamps = static_cast<const uint64_t*>(resolved.contents);
        for (unsigned i = 1; i <= 5; ++i)
            if (!stamps[i] || stamps[i] == UINT64_MAX || (i > 1 && stamps[i] < stamps[i - 1]))
                throw std::runtime_error("dm223 timestamp " + std::to_string(i - 1) + " is " + std::to_string(stamps[i]));
        require(stamps[0] == stamps[7] && stamps[6] == stamps[7] && stamps[7] == UINT64_C(0xeeeeeeeeeeeeeeee),
                "dm223 a resolve writes its range only");
        NSData* read = [heap resolveCounterRange:NSMakeRange(0, 5)];
        require(read.length == 40 && !std::memcmp(read.bytes, stamps + 1, 40), "dm223 the CPU reads the same timestamps");
        // A range the destination has no room for, or the heap does not have: nothing is written.
        const uint64_t failed = failures();
        [buffer beginCommandBufferWithAllocator:allocator];
        [buffer resolveCounterHeap:heap withRange:NSMakeRange(0, 5) intoBuffer:MTL4BufferRangeMake(resolved.gpuAddress + 32, 0x1000)
                         waitFence:nil updateFence:nil];
        [buffer resolveCounterHeap:heap withRange:NSMakeRange(4, NSUIntegerMax - 1) intoBuffer:MTL4BufferRangeMake(resolved.gpuAddress, 64)
                         waitFence:nil updateFence:nil];
        [buffer writeTimestampIntoHeap:heap atIndex:6];
        [buffer endCommandBuffer];
        ok(commit(queue, {buffer}), "refused resolves");
        require(stamps[7] == UINT64_C(0xeeeeeeeeeeeeeeee) && failures() >= failed + 2, "dm223 a refused resolve writes nothing");
    }

    // --- What fails its commit, by name.
    const auto refused = [&](const char* what, NSString* reason, auto&& encode) {
        model.dispatches.clear();
        [buffer beginCommandBufferWithAllocator:allocator];
        auto encoder = [buffer computeCommandEncoder];
        [encoder setArgumentTable:bindings];
        encode(encoder);
        [encoder endEncoding];
        [buffer endCommandBuffer];
        const auto result = commit(queue, {buffer});
        if (result.feedbacks != 1 || ![result.error.localizedDescription containsString:reason] || !model.dispatches.empty())
            throw std::runtime_error(std::string("dm223 refuse ") + what + ": " +
                                     (result.error.localizedDescription.UTF8String ?: "no error"));
    };
    refused("a dispatch without a pipeline", @"without a compute pipeline", [&](id<MTL4ComputeCommandEncoder> encoder) {
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
    });
    refused("groups past the buffer's end", @"exceeds its buffer", [&](id<MTL4ComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:addTo];
        [encoder dispatchThreadgroupsWithIndirectBuffer:two.gpuAddress + two.length - 8 threadsPerThreadgroup:one];
    });
    refused("a range at no buffer", @"no buffer has this address", [&](id<MTL4ComputeCommandEncoder> encoder) {
        auto* d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        auto commands = [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:1 options:shared];
        [encoder setComputePipelineState:addIndirect];
        [encoder executeCommandsInBuffer:commands indirectBuffer:4096];
    });
    refused("threads by indirect record", @"not supported", [&](id<MTL4ComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:addTo];
        [encoder dispatchThreadsWithIndirectBuffer:two.gpuAddress];
    });
    refused("an acceleration structure build", @"not supported", [&](id<MTL4ComputeCommandEncoder> encoder) {
        [encoder buildAccelerationStructure:(id<MTLAccelerationStructure>)left descriptor:[MTL4PrimitiveAccelerationStructureDescriptor new]
                              scratchBuffer:MTL4BufferRangeMake(left.gpuAddress, 16)];
    });
    require(run(true).out == expected.out, "dm223 the queue goes on after the refusals");
    } else {
        throw std::runtime_error("dm223 needs macOS 26");
    }
}
