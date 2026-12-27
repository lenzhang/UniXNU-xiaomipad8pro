/* SPDX-License-Identifier: MIT */

#include "DirectRayScene.inc"

namespace {
struct DirectASHeap {
    explicit DirectASHeap(size_t bytes) : storage(allocateBvhHeap(bytes)) {}
    direct::Heap storage;
    std::map<size_t, size_t> used;
};

[[clang::no_destroy]] static std::mutex gASLock;
[[clang::no_destroy]] static std::vector<std::weak_ptr<DirectASHeap>> gASPools;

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
    DirectBuildBuffer *input = nil;
    DirectBuildBuffer *indices = nil;
    NSArray<id<MTLAccelerationStructure>> *children = nil;
};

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
    if (!build.top)
        return bvh::query_blas_sizes(build.geometry.count);
    // The instance builder regenerates the hierarchy from updated BLASes.
    auto sizes = bvh::query_tlas_sizes(build.instances.count);
    sizes.refit_scratch_bytes = sizes.build_scratch_bytes;
    return sizes;
}

static bvh::GpuBvhBuffer bvhView(direct::Buffer buffer, size_t offset = 0)
{
    if (offset > buffer.size())
        throw std::invalid_argument("native BVH buffer offset exceeds storage");
    const size_t size = buffer.size() - offset;
    return {std::move(buffer), offset, size};
}

// Bind only the scratch interval the planner consumes. A larger buffer
// may have a byte tail or contain other, nonoverlapping data.
static bvh::GpuBvhBuffer directScratch(bvh::GpuBvhBuffer view, size_t bytes)
{
    if (view.bytes < bytes)
        throw std::invalid_argument("native BVH scratch buffer is too small");
    view.bytes = bytes;
    return view;
}

static void directRefitCopy(bvh::GpuBvhBuilder& builder, const DirectSceneRef& source,
                            const bvh::GpuBvhBuffer& out, auto&& wait)
{
    if (source->placement->buffer.gpu_address() == out.buffer.gpu_address())
        return;
    if (source->structure->compacted_size() > out.bytes)
        throw std::invalid_argument("Direct refit destination is too small");
    wait(builder.gpu_copy_as(bvhView(source->placement->buffer), out));
}

} // namespace
