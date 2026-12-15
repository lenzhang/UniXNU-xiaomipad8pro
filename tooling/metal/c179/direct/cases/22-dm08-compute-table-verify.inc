/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub +hold +reject +timeout +busy +loss
// Independent VERIFY fixture for dm-08-compute-table, written from brief 08 and
// DESIGN section 12 before reading the implementation case. It pins the host
// snapshot captured at dispatch-record time: declared reachable roots retained,
// an unproven indirect reachability left a potential write over the resource's
// full byte span, heap membership retained with no fabricated span, a resource
// named only by the mutable argument bytes never tracked (no early read), the
// snapshot replayed for every dispatch of the command, and the retained roots
// alive through a held fence, a rejection and a connection loss. The
// pre-acceptance fault is aimed at the second submission so the empty-
// declaration control command still retires.
#define DM_REJECT_ON 2

namespace dm22Fixture {

// Layout mirror of the bundle's DirectRange/DirectAccess (DirectMetal.inc), read
// out of the command buffer through the ivar offset; the bundle owns the storage.
struct Range {
    uint64_t gpu = 0, host = 0, offset = 0, length = 0, surface = 0, stride = 0, layers = 1;
};
struct Access {
    Range range;
    bool write = false;
};
static_assert(sizeof(Access) == 64, "mirror must match the bundle's recorded access layout");

const std::vector<Access>* accesses(id command)
{
    Ivar ivar = class_getInstanceVariable([command class], "_accesses");
    require(ivar, "Direct command buffer records byte accesses");
    auto* object = (__bridge void*)command;
    return reinterpret_cast<const std::vector<Access>*>(
        static_cast<char*>(object) + ivar_getOffset(ivar));
}

NSMutableSet* residency(id command)
{
    Ivar ivar = class_getInstanceVariable([command class], "_residency");
    require(ivar, "Direct command buffer tracks resource residency");
    return (NSMutableSet*)object_getIvar(command, ivar);
}

NSArray<id>* declaredResources(id encoder)
{
    auto send = (id (*)(id, SEL))objc_msgSend;
    id result = send(encoder, @selector(directDeclaredResources));
    require(result != nil, "an empty declaration must never dereference nil");
    return (NSArray<id>*)result;
}

bool covers(const Access& access, id<MTLBuffer> buffer)
{
    return access.range.gpu == buffer.gpuAddress &&
           access.range.host == uint64_t(uintptr_t(buffer.contents)) &&
           access.range.length == buffer.length;
}

unsigned writerCount(id command, id<MTLBuffer> buffer)
{
    unsigned count = 0;
    for (const auto& access : *accesses(command))
        if (access.write && covers(access, buffer))
            ++count;
    return count;
}

bool tracks(id command, id<MTLBuffer> buffer)
{
    for (const auto& access : *accesses(command))
        if (covers(access, buffer))
            return true;
    return false;
}

void requireRetained(id command, id resource, const char* what)
{
    NSMutableSet* set = residency(command);
    require(set != nil && [set containsObject:resource], what);
}

bool completed(id<MTLCommandBuffer> command)
{
    [command commit];
    [command waitUntilCompleted];
    return command.status == MTLCommandBufferStatusCompleted;
}

bool sameCaptures(const std::vector<Access>& a, const std::vector<Access>& b)
{
    return a.size() == b.size() &&
           std::memcmp(a.data(), b.data(), a.size() * sizeof(Access)) == 0;
}

} // namespace dm22Fixture

static void dm22(id<MTLDevice> device, char** argv)
{
    using namespace dm22Fixture;
    const std::string_view scenario = argv[5];
    const bool reject = scenario.ends_with("+reject");
    const bool timeout = scenario.ends_with("+timeout");
    const bool loss = scenario.ends_with("+loss");
    const bool hold = scenario.ends_with("+hold");

    auto queue = [device newCommandQueue];
    auto waitFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    auto lose = symbol<decltype(&dmNotifyLoss)>("dmNotifyLoss");

    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void declared_probe(device const float* in, device float* out,
                                   uint i [[thread_position_in_grid]]) {
            out[i] = in[i];
        }
    )msl" options:nil error:&error];
    require(shaders, error.localizedDescription.UTF8String ?: "compile declared-probe MSL");
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"declared_probe"]
        error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "prepare declared-probe pipeline");
    // The generic fixture from argv[4] drives the unbound-declaration dispatch.
    auto generic = library(device, argv[4]);
    auto writer = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"]
        error:&error];
    require(writer, error.localizedDescription.UTF8String ?: "prepare generic fixture pipeline");

    // Control: an encoder with no declaration records an empty snapshot.
    const auto start = readStats();
    auto control = [queue commandBuffer];
    auto controlEncoder = [control computeCommandEncoder];
    require(controlEncoder, "create the control compute encoder");
    auto protocol = NSProtocolFromString(@"NAMDirectDeclaredUses");
    require(protocol, "the bundle registers the declared-use protocol");
    require([controlEncoder conformsToProtocol:protocol], "the compute encoder conforms to the declared-use protocol");
    require(declaredResources(controlEncoder).count == 0, "an empty declaration yields an empty snapshot");
    auto outA = [device newBufferWithLength:16 options:shared];
    [controlEncoder setComputePipelineState:writer];
    [controlEncoder setBuffer:outA offset:0 atIndex:0];
    [controlEncoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [controlEncoder endEncoding];
    require(residency(control) == nil, "an empty declaration retains nothing");
    require(writerCount(control, outA) == 1, "the write binding is recorded from the binding path alone");
    require(!control.error, "the control command reported an error");
    if (timeout)
        require(!completed(control) && control.error, "timeout mode failed the control wait");
    else if (hold || loss)
        // The held fence must park the declared command, not the control. Its
        // retirement is deferred until after that fence (loss never retires it).
        require(!control.error, "the empty declaration recorded without a fault");
    else
        require(completed(control) && !control.error, "the control command did not retire");

    // Declared roots: a read-only bound argument buffer, a heap and a resource
    // declared outside the binding table. The mutable argument bytes point at a
    // fourth resource that is never declared.
    auto* heapDesc = [MTLHeapDescriptor new];
    heapDesc.storageMode = MTLStorageModeShared;
    heapDesc.size = 8192;
    auto heap = [device newHeapWithDescriptor:heapDesc];
    require(heap, "allocate the declared heap");
    auto arg = [device newBufferWithLength:64 options:shared];
    auto out = [device newBufferWithLength:16 options:shared];
    auto extra = [device newBufferWithLength:32 options:shared];
    auto untracked = [device newBufferWithLength:16 options:shared];
    *reinterpret_cast<uint64_t*>(arg.contents) = untracked.gpuAddress;

    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    require(encoder, "create the declared-use compute encoder");
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:arg offset:0 atIndex:0];
    [encoder setBuffer:out offset:0 atIndex:1];
    [encoder useResource:arg usage:MTLResourceUsageRead];
    [encoder useHeap:heap];
    [encoder dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
    [encoder dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
    [encoder endEncoding];

    // Declared outside the binding table: the snapshot must still track it.
    auto second = [command computeCommandEncoder];
    require(second, "create the unbound-declaration encoder");
    [second setComputePipelineState:writer];
    [second setBuffer:out offset:0 atIndex:0];
    [second useResource:extra usage:MTLResourceUsageRead];
    [second dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [second endEncoding];

    // A third encoder declares the argument buffer but records no dispatch:
    // capture is pinned to dispatch-record time, so no new writer entry.
    auto third = [command computeCommandEncoder];
    require(third, "create the no-dispatch encoder");
    [third setComputePipelineState:pipeline];
    [third setBuffer:arg offset:0 atIndex:0];
    [third setBuffer:out offset:0 atIndex:1];
    [third useResource:arg usage:MTLResourceUsageRead];
    [third endEncoding];

    // Record-time contract, before any commit:
    requireRetained(command, arg, "the declared reachable root is retained");
    requireRetained(command, heap, "the heap declaration is retained");
    requireRetained(command, extra, "a declaration outside the binding table is retained");
    require(residency(command).count == 3, "only the declared roots are retained");
    require(writerCount(command, arg) == 2, "each recorded dispatch replays the potential write once");
    require(writerCount(command, extra) == 1, "the unbound declaration becomes a potential writer once");
    require(!tracks(command, untracked), "the snapshot never reads the mutable argument bytes");

    // Mutating the argument bytes after the capture must not change it.
    const std::vector<Access> before = *accesses(command);
    std::memset(arg.contents, 0x5a, arg.length);
    *reinterpret_cast<uint64_t*>(arg.contents) = extra.gpuAddress;
    require(sameCaptures(before, *accesses(command)), "the captured snapshot is independent of the argument bytes");

    // Caller removal before commit: the snapshot keeps every declared root alive.
    __weak id weakArg = arg, weakHeap = heap, weakExtra = extra;
    @autoreleasepool {
        arg = nil;
        heap = nil;
        extra = nil;
    }
    [command commit];
    require(weakArg != nil && weakHeap != nil && weakExtra != nil,
            "the command retains every declared root through the caller's release");

    if (hold || loss) {
        require(waitFence(), "the mock held the committed fence");
        NSMutableSet* set = residency(command);
        require(weakArg != nil && set != nil && set.count == 3,
                "a held fence keeps the retained roots and their captured write spans");
        if (loss) {
            require(lose(), "notify the connection loss");
            [command waitUntilCompleted];
            require(command.error != nil, "the lost connection failed the command");
            require(weakArg != nil, "the snapshot retains the root through an aborted retirement");
        } else {
            releaseFence();
            [command waitUntilCompleted];
            require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                    "the held fence retired the declared command");
            require(completed(control) && !control.error,
                    "the deferred control command retired after the fence release");
            const auto stats = readStats();
            require(stats.dispatches == start.dispatches + 4 && stats.retired >= start.retired + 2,
                    "the control and the three declared dispatches retired after the held fence");
        }
    } else if (reject || timeout) {
        [command waitUntilCompleted];
        require(command.error != nil, "the fault mode failed the declared command");
        require(weakArg != nil, "the failed command keeps the declared roots until it is released");
    } else {
        [command waitUntilCompleted];
        require(command.status == MTLCommandBufferStatusCompleted && !command.error,
                "the declared command did not retire");
        const auto stats = readStats();
        require(stats.dispatches == start.dispatches + 4 && stats.retired >= start.retired + 2,
                "the control and the three declared dispatches retired without a Vulkan fallback");
    }

    puts("dm-08 declared-use snapshot: empty control, retained roots, replayed potential writes, "
         "late-release retention");
}
