/* SPDX-License-Identifier: MIT */
// Declared memory intent for the compute descriptor sink (dm-08). The snapshot is
// host-only: it retains the CX1 reachable roots, the committed command-buffer
// membership and the heap declarations together with a conservative read/write
// intent. Unproven indirect reachability stays a potential write and is never
// inferred by scanning the current argument-buffer bytes. Separate per-plane
// access spans and surface writers are preserved independently of lifetime
// coalescing; jobs 09/20/29/35 consume this export.

// One declared access. `owner` keeps the resource alive for the command; the
// interval and intent describe where and how the shader may touch it.
struct DeclaredUse {
    id owner;
    uint64_t root;   // Stable backing allocation token.
    uint64_t begin;  // Half-open byte interval inside the allocation.
    uint64_t end;
    uint64_t usage;  // Declared MTLResourceUsage bits (read/write).
    uint64_t stages; // Declared stage mask.
};

// POD mirror boxed into the NSArray export and copied into the engine bridge.
// It carries the same fields minus the retained owner.
struct DeclaredUseExport {
    uint64_t root, begin, end, usage, stages;
};

// The compute bit of the stage mask. A compute dispatch declares its accesses
// on this stage; graphics encoders use their own stage bits.
inline constexpr uint64_t directDeclaredComputeStage = uint64_t{1} << 0;

// Resources a compute encoder declared for this command. Exposed so the
// snapshot can retain and describe them without reading argument bytes.
@protocol NAMDirectDeclaredUses <NSObject>
- (NSArray<id>*)directDeclaredResources;
@end

static NSArray* directDeclaredSnapshot(NAMDirectCommandBuffer* command, id encoder)
{
    if (![encoder conformsToProtocol:@protocol(NAMDirectDeclaredUses)])
        return @[];
    const NSArray<id>* resources = [(id<NAMDirectDeclaredUses>)encoder directDeclaredResources] ?: @[];
    auto* snapshot = [NSMutableArray arrayWithCapacity:resources.count];
    for (id resource in resources) {
        if (!resource)
            continue;
        DeclaredUseExport use{};
        // The retained object is a stable identity for the command's lifetime.
        // A buffer's byte extent is known; a heap or an opaque resource keeps a
        // conservative empty interval rather than guessing a span.
        use.root = uint64_t(uintptr_t(resource));
        use.begin = 0;
        if ([resource conformsToProtocol:@protocol(MTLBuffer)])
            use.end = [(id<MTLBuffer>)resource length];
        else
            use.end = 0;
        // An unproven reachability may write: never narrow it to a read.
        use.usage = MTLResourceUsageRead | MTLResourceUsageWrite;
        use.stages = directDeclaredComputeStage;
        // Keep the owner alive through retirement even if the caller drops it.
        [command retainResource:resource usage:use.usage];
        [snapshot addObject:[NSValue valueWithBytes:&use objCType:@encode(DeclaredUseExport)]];
    }
    return snapshot;
}