/* SPDX-License-Identifier: MIT */

namespace bvh = direct::rt;

struct DirectASHeap;
struct DirectASPlacement {
    std::shared_ptr<DirectASHeap> pool;
    direct::Buffer buffer;
    size_t offset;
    ~DirectASPlacement();
};

struct DirectASHeap {
    explicit DirectASHeap(size_t bytes) : storage(gDirect->new_heap(bytes)) {}
    direct::Heap storage;
    std::map<size_t, size_t> used;
};

static std::mutex gASLock;
static std::vector<std::weak_ptr<DirectASHeap>> gASPools;

DirectASPlacement::~DirectASPlacement()
{
    if (pool) {
        std::lock_guard guard(gASLock);
        pool->used.erase(offset);
    }
}

static std::shared_ptr<DirectASPlacement> allocateDirectAS(size_t size)
{
    constexpr size_t alignment = 256;
    constexpr size_t pool_size = 16 * 1024 * 1024;
    if (!size || size > SIZE_MAX - (alignment - 1))
        return {};
    const size_t bytes = (size + alignment - 1) & ~(alignment - 1);
    std::lock_guard guard(gASLock);
    auto place = [bytes](std::shared_ptr<DirectASHeap> pool) -> std::shared_ptr<DirectASPlacement> {
        size_t offset = 0;
        for (const auto [start, length] : pool->used) {
            if (bytes <= start - offset)
                break;
            offset = start + length;
        }
        if (bytes > pool->storage.size() - offset)
            return {};
        auto view = pool->storage.new_buffer(offset, bytes);
        auto placement = std::make_shared<DirectASPlacement>();
        pool->used.emplace(offset, bytes);
        placement->pool = std::move(pool);
        placement->buffer = std::move(view);
        placement->offset = offset;
        return placement;
    };
    std::erase_if(gASPools, [](const auto& pool) { return pool.expired(); });
    for (const auto& existing : gASPools)
        if (auto pool = existing.lock())
            if (auto result = place(std::move(pool)))
                return result;
    auto pool = std::make_shared<DirectASHeap>(std::max(bytes, pool_size));
    // The weak reference transforms no allocation failure into a leaked heap.
    gASPools.push_back(pool);
    return place(std::move(pool));
}

struct DirectASChildren {
    std::shared_ptr<DirectASPlacement> placement;
    std::vector<std::shared_ptr<const bvh::AccelerationStructure>> references;
};
struct DirectASView {
    bool top = false;
    std::shared_ptr<const bvh::AccelerationStructure> structure;
    std::vector<std::shared_ptr<const bvh::AccelerationStructure>> children;
};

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

static DirectASView directASView(std::shared_ptr<DirectASPlacement> placement, bool top,
                                 std::vector<std::shared_ptr<const bvh::AccelerationStructure>> children = {})
{
    auto owner = std::make_shared<DirectASChildren>(DirectASChildren{placement, children});
    return {top, bvh::AccelerationStructure::from_gpu_build(placement->buffer, top, std::move(owner)),
            std::move(children)};
}

struct DirectBuild {
    bvh::GpuGeometry geometry{};
    bvh::GpuInstances instances{};
    bool top = false;
    NBBuffer *input = nil;
    NBBuffer *indices = nil;
    NSArray<id<MTLAccelerationStructure>> *children = nil;
};

static NBBuffer *nativeBuffer(id<MTLBuffer> object)
{
    if (!object || [(id)object isKindOfClass:[NBBuffer class]])
        return (NBBuffer *)object;
    throw std::invalid_argument("foreign acceleration structure buffer");
}

static uint32_t nativeCount(NSUInteger count)
{
    if (count > UINT32_MAX)
        throw std::invalid_argument("acceleration structure count exceeds the Gen8 format");
    return uint32_t(count);
}

static DirectBuild describeDirectBuild(MTLAccelerationStructureDescriptor *descriptor)
{
    DirectBuild build;
    if ([descriptor isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        auto *primitive = (MTLPrimitiveAccelerationStructureDescriptor *)descriptor;
        if (primitive.motionKeyframeCount > 1 || primitive.geometryDescriptors.count > 1)
            throw std::invalid_argument("native BVH build uses one static geometry descriptor");
        auto *shape = primitive.geometryDescriptors.firstObject;
        if (!shape)
            return build;
        if (shape.intersectionFunctionTableOffset || shape.primitiveDataBuffer)
            throw std::invalid_argument("native BVH build cannot attach intersection functions or primitive data");
        auto& geometry = build.geometry;
        geometry.opaque = shape.opaque;
        if ([shape isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
            auto *tri = (MTLAccelerationStructureTriangleGeometryDescriptor *)shape;
            if ((tri.vertexFormat && tri.vertexFormat != MTLAttributeFormatFloat3) || tri.transformationMatrixBuffer)
                throw std::invalid_argument("native BVH triangles require float3 vertices without a build transform");
            geometry.count = nativeCount(tri.triangleCount);
            geometry.data_offset = tri.vertexBufferOffset;
            geometry.stride = tri.vertexStride ?: 12;
            geometry.index_offset = tri.indexBufferOffset;
            build.input = nativeBuffer(tri.vertexBuffer);
            build.indices = nativeBuffer(tri.indexBuffer);
            if (build.indices)
                geometry.index_kind = tri.indexType == MTLIndexTypeUInt16 ? bvh::IndexKind::uint16 : bvh::IndexKind::uint32;
            return build;
        }
        if ([shape isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
            auto *boxes = (MTLAccelerationStructureBoundingBoxGeometryDescriptor *)shape;
            geometry.kind = bvh::GeometryKind::aabbs;
            geometry.count = nativeCount(boxes.boundingBoxCount);
            geometry.data_offset = boxes.boundingBoxBufferOffset;
            geometry.stride = boxes.boundingBoxStride ?: 24;
            build.input = nativeBuffer(boxes.boundingBoxBuffer);
            return build;
        }
    } else if ([descriptor isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        auto *instances = (MTLInstanceAccelerationStructureDescriptor *)descriptor;
        const auto type = instances.instanceDescriptorType;
        bool columnMajor = true;
        if (@available(macOS 15, iOS 18, *))
            columnMajor = instances.instanceTransformationMatrixLayout == MTLMatrixLayoutColumnMajor;
        if ((type == MTLAccelerationStructureInstanceDescriptorTypeDefault ||
             type == MTLAccelerationStructureInstanceDescriptorTypeUserID) && columnMajor) {
            build.top = true;
            build.instances.kind = type == MTLAccelerationStructureInstanceDescriptorTypeDefault
                                   ? bvh::InstanceKind::indexed : bvh::InstanceKind::indexed_user_id;
            build.instances.count = nativeCount(instances.instanceCount);
            build.instances.data_offset = instances.instanceDescriptorBufferOffset;
            build.instances.stride = instances.instanceDescriptorStride ?:
                (type == MTLAccelerationStructureInstanceDescriptorTypeDefault
                 ? sizeof(MTLAccelerationStructureInstanceDescriptor)
                 : sizeof(MTLAccelerationStructureUserIDInstanceDescriptor));
            build.children = [instances.instancedAccelerationStructures copy];
            build.instances.index_count = nativeCount(build.children.count);
            build.input = nativeBuffer(instances.instanceDescriptorBuffer);
            return build;
        }
    }
    throw std::invalid_argument("unsupported native acceleration structure descriptor");
}

static bvh::Sizes directASSizes(const DirectBuild& build)
{
    return build.top ? bvh::query_tlas_sizes(build.instances.count) :
                       bvh::query_blas_sizes(build.geometry.count);
}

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
        return gDirect->new_gpu_bvh_builder({(const std::byte *)air.bytes, air.length}).release();
    }();
    return *builder;
}

static bvh::GpuBvhBuffer bvhView(direct::Buffer buffer, size_t offset = 0)
{
    if (offset > buffer.size())
        throw std::invalid_argument("native BVH buffer offset exceeds storage");
    const size_t size = buffer.size() - offset;
    return {std::move(buffer), offset, size};
}

@interface NBAccelerationEncoder : NBEncoder
@end

@implementation NBAccelerationEncoder
- (void)build:(NBAccelerationStructure *)destination descriptor:(MTLAccelerationStructureDescriptor *)descriptor
      scratch:(id<MTLBuffer>)scratch offset:(NSUInteger)offset refit:(bool)refit {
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
        if (placement->buffer.size() < sizes.acceleration_structure_bytes)
            throw std::invalid_argument("native acceleration structure allocation is too small");
        if (refit && (build.top || !destination.nativeView.structure || destination.nativeView.top))
            throw std::invalid_argument("native refit requires an existing bottom-level acceleration structure");

        const size_t scratchSize = refit ? sizes.refit_scratch_bytes : sizes.build_scratch_bytes;
        auto temporary = scratch ? bvhView(directBuffer(nativeBuffer(scratch)), offset)
                                 : bvhView(gDirect->new_buffer(scratchSize));
        auto input = bvhView(directBuffer(build.input));
        auto out = bvhView(placement->buffer);
        std::vector<std::shared_ptr<const bvh::AccelerationStructure>> children;
        bvh::GpuBvhBuffer heap, indices;
        if (build.top && build.instances.count) {
            std::shared_ptr<DirectASHeap> pool;
            if (!build.instances.index_count)
                throw std::invalid_argument("native instances require bottom-level acceleration structures");
            auto table = gDirect->new_buffer(size_t(build.instances.index_count) * sizeof(uint64_t));
            for (id<MTLAccelerationStructure> child in build.children) {
                if (![(id)child isKindOfClass:[NBAccelerationStructure class]])
                    throw std::invalid_argument("native instances require native bottom-level acceleration structures");
                auto *as = (NBAccelerationStructure *)child;
                const auto view = as.nativeView;
                if (!view.structure || view.top || (pool && as.placement->pool != pool))
                    throw std::invalid_argument("native instances require bottom-level structures in one native heap");
                pool = as.placement->pool;
                const uint64_t address = view.structure->gpu_resource_id();
                memcpy(table.contents().data()+children.size()*sizeof(address), &address, sizeof(address));
                children.push_back(view.structure);
            }
            heap = bvhView(pool->storage.new_buffer(0, pool->storage.size()));
            indices = bvhView(std::move(table));
        } else if (!build.top) {
            indices = bvhView(directBuffer(build.indices));
        }

        auto view = directASView(placement, build.top, std::move(children));
        const auto structure = view.structure;
        const int queued = enqueueDirect(self.handle, [build, structure, out, temporary, input, heap, indices, refit] {
            auto& builder = directBvhBuilder();
            direct::Fence fence;
            if (build.top)
                fence = builder.gpu_build_tlas(build.instances, input, heap, indices, temporary, out);
            else if (refit)
                fence = builder.gpu_refit_blas(build.geometry, input, indices, temporary, out);
            else
                fence = builder.gpu_build_blas(build.geometry, input, indices, temporary, out);
            return gDirect->wait(fence) && structure->compacted_size() != 0;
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
    [self build:(NBAccelerationStructure *)destination descriptor:descriptor scratch:scratch offset:offset refit:false];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset {
    if (destination && destination != source) {
        [self.commandBuffer refuse:@"native BVH refit is in place"];
        return;
    }
    [self build:(NBAccelerationStructure *)source descriptor:descriptor scratch:scratch offset:offset refit:true];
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
        auto out = directASView(dst.placement, view.top, view.children);
        const auto from = bvhView(src.placement->buffer), to = bvhView(dst.placement->buffer);
        const auto finished = out.structure;
        const int queued = enqueueDirect(self.handle, [view, from, to, finished] {
            if (!view.structure->compacted_size() || view.structure->compacted_size() > to.bytes)
                return false;
            auto fence = directBvhBuilder().gpu_copy_as(from, to);
            return gDirect->wait(fence) && finished->compacted_size() != 0;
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
               memcpy(data + offset, &size, bytes);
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
