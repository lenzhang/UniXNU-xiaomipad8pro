/* SPDX-License-Identifier: MIT */

static direct::NBDirectComputeEngine& requireDirectEngine()
{
    if (auto *engine = directEngine())
        return *engine;
    throw std::runtime_error("direct GPU session unavailable");
}

using DirectBuildBuffer = NBBuffer;
static direct::Heap allocateBvhHeap(size_t bytes) { return requireDirectEngine().new_heap(bytes); }

static NBBuffer *nativeBuffer(id<MTLBuffer> object)
{
    if (!object || [(id)object isKindOfClass:[NBBuffer class]])
        return (NBBuffer *)object;
    throw std::invalid_argument("foreign acceleration structure buffer");
}

#include "DirectBvh.inc"
#include "DirectRayBatch.inc"

struct DirectASView {
    std::shared_ptr<const DirectBridgeScene> structure;
};

static DirectASView directASView(std::shared_ptr<DirectASPlacement> placement, bool top,
                                 std::vector<DirectSceneRef> children, direct::Buffer heap)
{
    auto scene = std::make_shared<DirectBridgeScene>();
    scene->placement = placement;
    scene->top = top;
    scene->children = std::move(children);
    scene->structure = bvh::AccelerationStructure::from_gpu_build(placement->buffer, top, placement, std::move(heap));
    return {std::move(scene)};
}

@interface NBAccelerationStructure : NBObject
@property(nonatomic) std::shared_ptr<DirectASPlacement> placement;
@property(nonatomic) DirectASView nativeView;
@property(nonatomic) NSUInteger size;
@end

@implementation NBAccelerationStructure {
    DirectASView _nativeView;
}
- (DirectASView)nativeView {
    @synchronized(self) { return _nativeView; }
}
- (void)setNativeView:(DirectASView)view {
    @synchronized(self) { _nativeView = std::move(view); }
}
- (MTLResourceID)gpuResourceID { MTLResourceID result{}; result._impl = _placement->buffer.gpu_address(); return result; }
- (NSUInteger)allocatedSize { return _size; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
@end

static bvh::GpuBvhBuilder& directBvhBuilder()
{
    // Shared by all queues. Compilation and upload are serialized by the
    // static initializer. Each build retains its own input and scratch views.
    static auto *builder = [] {
        const auto directory = gLoaderPath.substr(0, gLoaderPath.rfind('/'));
        const auto path = directory + "/../Resources/gpu_bvh.metallib";
        NSData *air = [NSData dataWithContentsOfFile:@(path.c_str())];
        if (!air)
            throw std::runtime_error("gpu_bvh.metallib is missing from the bundle resources");
        return requireDirectEngine().new_gpu_bvh_builder({(const std::byte *)air.bytes, air.length}).release();
    }();
    return *builder;
}

@interface NBAccelerationEncoder : NBEncoder
@end

@implementation NBAccelerationEncoder
- (void)build:(NBAccelerationStructure *)destination descriptor:(MTLAccelerationStructureDescriptor *)descriptor
      scratch:(id<MTLBuffer>)scratch offset:(NSUInteger)offset refit:(NBAccelerationStructure *)source {
    if (![destination isKindOfClass:[NBAccelerationStructure class]]) {
        [self.commandBuffer refuse:@"foreign native acceleration structure"];
        return;
    }
    DirectBuild build;
    try {
        build = describeDirectBuild(descriptor);
    } catch (const std::exception& error) {
        [self.commandBuffer refuse:@(error.what())];
        return;
    }
    ENCODE(try {
        const auto sizes = directASSizes(build);
        auto placement = destination.placement;
        if (destination.size < sizes.acceleration_structure_bytes)
            throw std::invalid_argument("native acceleration structure allocation is too small");
        const auto previous = source ? source.nativeView.structure : nullptr;
        if (source && (!previous || previous->top != build.top))
            throw std::invalid_argument("native refit requires a source build of the same level");

        const size_t scratchSize = previous ? sizes.refit_scratch_bytes : sizes.build_scratch_bytes;
        auto temporary = scratch ? directScratch(bvhView(directBuffer(nativeBuffer(scratch)), offset), scratchSize)
                                 : bvhView(requireDirectEngine().new_buffer(scratchSize));
        auto input = bvhView(directBuffer(build.input));
        auto out = bvhView(placement->buffer);
        std::vector<DirectSceneRef> children;
        bvh::GpuBvhBuffer heap, indices;
        if (build.top && build.instances.count) {
            std::shared_ptr<DirectASHeap> pool;
            if (!build.instances.index_count)
                throw std::invalid_argument("native instances require bottom-level acceleration structures");
            auto table = requireDirectEngine().new_buffer(size_t(build.instances.index_count) * sizeof(uint64_t));
            for (id<MTLAccelerationStructure> child in build.children) {
                if (![(id)child isKindOfClass:[NBAccelerationStructure class]])
                    throw std::invalid_argument("native instances require native bottom-level acceleration structures");
                auto *as = (NBAccelerationStructure *)child;
                const auto view = as.nativeView;
                if (!view.structure || view.structure->top || (pool && as.placement->pool != pool))
                    throw std::invalid_argument("native instances require bottom-level structures in one native heap");
                pool = as.placement->pool;
                const uint64_t address = view.structure->structure->gpu_resource_id();
                memcpy(table.contents().data()+children.size()*sizeof(address), &address, sizeof(address));
                children.push_back(view.structure);
            }
            heap = bvhView(pool->storage.new_buffer(0, pool->storage.size()));
            indices = bvhView(std::move(table));
        } else if (!build.top) {
            indices = bvhView(directBuffer(build.indices));
        }

        auto view = directASView(placement, build.top, std::move(children), heap.buffer);
        const auto structure = view.structure;
        const int queued = enqueueDirect(self.handle, [build, structure, out, temporary, input, heap, indices, previous] {
            auto& builder = directBvhBuilder();
            std::unique_lock guard(gBridgeASLock);
            if (previous)
                previous->checkCurrent();
            const auto wait = [](const auto& fence) {
                if (!gDirectState.buildFence.wait(requireDirectEngine(), fence))
                    throw std::runtime_error("native BVH fence timed out");
            };
            structure->write([&] {
                if (build.top) {
                    wait(builder.gpu_build_tlas(build.instances, input, heap, indices, temporary, out));
                } else if (previous) {
                    directRefitCopy(builder, previous, out, wait);
                    wait(builder.gpu_refit_blas(build.geometry, input, indices, temporary, out));
                } else {
                    wait(builder.gpu_build_blas(build.geometry, input, indices, temporary, out));
                }
            });
            return true;
        });
        if (queued == 1)
            destination.nativeView = std::move(view);
        else
            [self.commandBuffer refuse:@"native BVH build could not be ordered"];
    } catch (const std::exception& error) {
        [self.commandBuffer refuse:@(error.what())];
    });
}
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)destination
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset {
    [self build:(NBAccelerationStructure *)destination descriptor:descriptor scratch:scratch offset:offset refit:nil];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset {
    if (![(id)source isKindOfClass:[NBAccelerationStructure class]]) {
        [self.commandBuffer refuse:@"foreign native refit source"];
        return;
    }
    [self build:(NBAccelerationStructure *)(destination ?: source) descriptor:descriptor
        scratch:scratch offset:offset refit:(NBAccelerationStructure *)source];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset
                           options:(MTLAccelerationStructureRefitOptions)options {
    (void)options;
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination
                        scratchBuffer:scratch scratchBufferOffset:offset];
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source
          toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    if (![(id)source isKindOfClass:[NBAccelerationStructure class]] ||
        ![(id)destination isKindOfClass:[NBAccelerationStructure class]] || source == destination) {
        [self.commandBuffer refuse:@"invalid native acceleration structure copy"];
        return;
    }
    ENCODE(try {
        auto *src = (NBAccelerationStructure *)source;
        auto *dst = (NBAccelerationStructure *)destination;
        auto view = src.nativeView;
        if (!view.structure)
            throw std::invalid_argument("native acceleration structure copy has no source build");
        const auto& children = view.structure->children;
        direct::Buffer heap;
        if (!children.empty()) {
            auto& storage = children.front()->placement->pool->storage;
            heap = storage.new_buffer(0, storage.size());
        }
        auto out = directASView(dst.placement, view.structure->top, children, std::move(heap));
        const auto from = bvhView(src.placement->buffer), to = bvhView(dst.placement->buffer);
        const auto finished = out.structure;
        const auto capacity = dst.size;
        const int queued = enqueueDirect(self.handle, [view, from, to, finished, capacity] {
            std::unique_lock guard(gBridgeASLock);
            view.structure->checkReady();
            if (view.structure->structure->compacted_size() > capacity)
                return false;
            finished->write([&] {
                auto fence = directBvhBuilder().gpu_copy_as(from, to);
                if (!gDirectState.copyFence.wait(requireDirectEngine(), fence))
                    throw std::runtime_error("native BVH copy fence timed out");
            });
            return true;
        });
        if (queued == 1)
            dst.nativeView = std::move(out);
        else
            [self.commandBuffer refuse:@"native acceleration structure copy could not be ordered"];
    } catch (const std::exception& error) {
        [self.commandBuffer refuse:@(error.what())];
    });
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source
                    toAccelerationStructure:(id<MTLAccelerationStructure>)destination {
    [self copyAccelerationStructure:source toAccelerationStructure:destination];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure
                                       toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)type {
    const size_t bytes = type == MTLDataTypeUInt ? 4 : type == MTLDataTypeULong ? 8 : 0;
    if (![(id)structure isKindOfClass:[NBAccelerationStructure class]] ||
        ![(id)buffer isKindOfClass:[NBBuffer class]] || !bytes ||
        offset > buffer.length || bytes > buffer.length - offset) {
        [self.commandBuffer refuse:@"invalid compacted acceleration structure size destination"];
        return;
    }
    ENCODE(const auto view=((NBAccelerationStructure *)structure).nativeView;
           const int queued=enqueueDirect(self.handle, [view, buffer, offset, bytes] {
               uint64_t size = view.structure ? view.structure->compacted_size() : 0;
               auto *data = (std::byte *)buffer.contents;
               if (!data || !size)
                   return false;
               // The app's buffer contents can be Device memory; the size is on our stack.
               piano::a830::copy_to_mapped(data + offset, &size, bytes);
               sys_dcache_flush(data + offset, bytes);
               return true;
           });
           if(queued!=1)[self.commandBuffer refuse:@"native compacted size write could not be ordered"]);
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure
                                       toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    [self writeCompactedAccelerationStructureSize:structure toBuffer:buffer offset:offset sizeDataType:MTLDataTypeUInt];
}
@end
