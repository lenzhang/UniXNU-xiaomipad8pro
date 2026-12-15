/* SPDX-License-Identifier: MIT */
#include "rt/bvh.hpp"
#include "rt/gpu_bvh.hpp"

namespace direct = native;
using DirectBuildBuffer = NAMDirectBuffer;
static native::Heap allocateBvhHeap(size_t bytes)
{
    return gDirectDeviceState->backend->compute->allocate_heap(bytes);
}

static NAMDirectBuffer* nativeBuffer(id<MTLBuffer> object)
{
    if (object && (![object isKindOfClass:NAMDirectBuffer.class] || object.device != gDirectDeviceState->device))
        throw std::invalid_argument("foreign Direct BVH buffer");
    return (NAMDirectBuffer*)object;
}

#include "DirectBvh.inc"

static bool directRayTracing()
{
    return native_adreno_direct_rt_requested() && gDirectDeviceState->backend->compute->supports_raytracing();
}

// A command can bind a scene before its build retires. Capture the generation
// at encode time and check the actual completed generations on the serial worker.
struct DirectScene {
    std::shared_ptr<DirectASPlacement> placement;
    std::shared_ptr<const bvh::AccelerationStructure> structure;
    std::vector<std::shared_ptr<const DirectScene>> children;
    bool top;

    DirectRange range() const { return {placement->buffer.gpu_address(), 0, 0, placement->buffer.size()}; }

    void checkReady() const
    {
        if (placement->completed.lock() != structure)
            throw std::invalid_argument("Direct acceleration structure build did not complete or was replaced");
        for (const auto& child : children)
            child->checkReady();
    }
};
using DirectSceneRef = std::shared_ptr<const DirectScene>;

@interface NAMDirectAccelerationStructure : NAMDirectResource <MTLAccelerationStructure>
@property(nonatomic) std::shared_ptr<DirectASPlacement> placement;
@property(nonatomic) NSUInteger size;
@property(atomic) DirectSceneRef scene;
@end

@implementation NAMDirectAccelerationStructure
- (DirectRange)directRange { return {_placement->buffer.gpu_address(), 0, 0, self.size}; }
- (NSUInteger)allocatedSize { return _placement->buffer.size(); }
- (MTLResourceID)gpuResourceID { return {_placement->buffer.gpu_address()}; }
@end

static NAMDirectAccelerationStructure* directStructure(id<MTLAccelerationStructure> object)
{
    if (![object isKindOfClass:NAMDirectAccelerationStructure.class] || object.device != gDirectDeviceState->device)
        throw std::invalid_argument("foreign Direct acceleration structure");
    return (NAMDirectAccelerationStructure*)object;
}

static bvh::GpuBvhBuilder& nativeBvhBuilder()
{
    [[clang::no_destroy]] static auto builder = [] {
        Dl_info image{};
        if (!dladdr(reinterpret_cast<const void*>(&nativeBvhBuilder), &image) || !image.dli_fname)
            throw std::runtime_error("cannot locate Direct BVH resources");
        NSString* contents = [@(image.dli_fname).stringByDeletingLastPathComponent stringByDeletingLastPathComponent];
        NSData* air = [NSData dataWithContentsOfFile:[contents stringByAppendingPathComponent:@"Resources/gpu_bvh.metallib"]];
        if (!air)
            throw std::runtime_error("missing gpu_bvh.metallib");
        return std::make_unique<bvh::GpuBvhBuilder>(*gDirectDeviceState->backend->compute,
            std::span<const std::byte>(static_cast<const std::byte*>(air.bytes), air.length));
    }();
    return *builder;
}

static bvh::GpuBvhBuffer directBuildView(NAMDirectBuffer* buffer, NSUInteger offset = 0)
{
    if (!buffer)
        return {};
    const auto view = [buffer viewAt:offset length:0];
    return {[buffer computeBinding], view.offset, view.length};
}
