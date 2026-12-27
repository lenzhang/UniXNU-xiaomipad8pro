/* SPDX-License-Identifier: MIT */
// Declared memory intent for the compute descriptor sink (dm-08). The snapshot is
// host-only: it retains the CX1 reachable roots, the committed command-buffer
// membership and the heap declarations together with a conservative read/write
// intent. Unproven indirect reachability stays a potential write and is never
// inferred by scanning the current argument-buffer bytes. Separate per-plane
// access spans and surface writers are preserved independently of lifetime
// coalescing.

// POD boxed into the NSArray export and copied into the engine bridge. The
// command keeps the resource alive; the interval and intent describe where and
// how the shader may touch it.
struct DeclaredUseExport {
    uint64_t root;   // Stable backing allocation token.
    uint64_t begin;  // Half-open byte interval inside the allocation.
    uint64_t end;
    uint64_t usage;  // Declared MTLResourceUsage bits (read/write).
    uint64_t stages; // Declared stage mask.
};

// The compute bit of the stage mask. A compute dispatch declares its accesses
// on this stage; graphics encoders use their own stage bits.
inline constexpr uint64_t directDeclaredComputeStage = uint64_t{1} << 0;

// Resources a compute encoder declared for this command. Exposed so the
// snapshot can retain and describe them without reading argument bytes.
@protocol NAMDirectDeclaredUses <NSObject>
- (NSArray<id>*)directDeclaredResources;
- (NSSet*)declared;   // the same, as one object until a further declaration makes another; nil for none
@end

struct DirectSamplerTable;
// A dispatch's own table is freed with it: the dispatches own what they share.
struct DirectSharedArguments {
    std::weak_ptr<native::ArgumentResources> found;
    std::shared_ptr<const DirectSamplerTable> samplers;   // the live ones when it was made
};
// What the declarations of a compute encoder come to. They only grow, and each dispatch has those before it: the
// dispatches up to the next declaration share all of this. A program can declare a thousand resources and dispatch a
// thousand times.
@interface NAMDirectDeclaredOnce : NSObject {
@public
    NSSet* used;                 // the declarations that the command buffer has retained, and their export
    NSArray<NSValue*>* uses;
    NSMutableArray* heaps;
    NSSet* looked;               // the declarations that `shared` is of
    std::array<DirectSharedArguments, 8> shared;   // by the tables a pipeline looks up (directArgumentResources)
}
@end
@implementation NAMDirectDeclaredOnce
@end

static NAMDirectDeclaredOnce* directDeclaredOnce(id<NAMDirectDeclaredUses> encoder)
{
    static char key;
    NAMDirectDeclaredOnce* once = objc_getAssociatedObject(encoder, &key);
    if (!once) {
        once = [NAMDirectDeclaredOnce new];
        objc_setAssociatedObject(encoder, &key, once, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return once;
}

@implementation NAMDirectCommandBuffer (DeclaredUses)
// The application can place a resource in a declared heap between two dispatches, and release it before the commit.
- (void)keepPlacementsOf:(NSArray*)heaps
{
    @synchronized(self) {
        if (_status < MTLCommandBufferStatusCommitted)
            for (id heap in heaps)
                directRetainHeapLeases(heap, _commandResidency->heapLeases, _commandResidency->heapLeaseKeys);
    }
}
@end

static NSArray<NSValue*>* directDeclaredSnapshot(NAMDirectCommandBuffer* command, id<NAMDirectDeclaredUses> encoder)
{
    NSSet* declared = [encoder declared];
    if (!declared)
        return @[];
    auto* once = directDeclaredOnce(encoder);
    if (once->used == declared) {
        if (once->heaps)
            [command keepPlacementsOf:once->heaps];
        return once->uses;
    }
    auto* uses = [NSMutableArray arrayWithCapacity:declared.count];
    if (once->uses)
        [uses addObjectsFromArray:once->uses];
    for (id resource in declared) {
        if ([once->used containsObject:resource])
            continue;
        DeclaredUseExport use{};
        // The retained object is a stable identity for the command's lifetime.
        // A buffer's byte extent is known; a heap or an opaque resource keeps a
        // conservative empty interval rather than guessing a span.
        use.root = uint64_t(uintptr_t(resource));
        if ([resource conformsToProtocol:@protocol(MTLBuffer)])
            use.end = [(id<MTLBuffer>)resource length];
        // An unproven reachability may write: never narrow it to a read.
        use.usage = MTLResourceUsageRead | MTLResourceUsageWrite;
        use.stages = directDeclaredComputeStage;
        // Keep the owner alive through retirement even if the caller drops it.
        [command retainResource:resource usage:use.usage];
        [uses addObject:[NSValue valueWithBytes:&use objCType:@encode(DeclaredUseExport)]];
        if (directIsHeap(resource)) {
            if (!once->heaps)
                once->heaps = [NSMutableArray array];
            [once->heaps addObject:resource];
        }
    }
    once->used = declared;
    once->uses = uses;
    return uses;
}
