/* SPDX-License-Identifier: MIT */

@interface NAMDirectAccelerationEncoder : NAMDirectEncoder <MTLAccelerationStructureCommandEncoder>
@end

@implementation NAMDirectAccelerationEncoder {
    NSMutableArray<dispatch_block_t>* _builds;
}
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)destination
                        descriptor:(MTLAccelerationStructureDescriptor*)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset
{
    if (self.ended) {
        [self fail:@"Direct BVH encoder already ended"];
        return;
    }
    try {
        auto* target = directStructure(destination);
        const auto build = describeDirectBuild(descriptor);
        const auto sizes = directASSizes(build);
        if (target.size < sizes.acceleration_structure_bytes)
            throw std::invalid_argument("Direct acceleration structure allocation is too small");
        auto& engine = *gDirectDeviceState->backend->compute;
        const auto temporary = scratch ? directBuildView(nativeBuffer(scratch), offset)
                                       : bvhView(engine.allocate(sizes.build_scratch_bytes));
        const auto input = directBuildView(build.input);
        const auto out = bvhView(target.placement->buffer);
        [self.commandBuffer trackRange:[target directRange] write:true];
        if (scratch)
            [self.commandBuffer trackRange:[(NAMDirectBuffer*)scratch directRange].region(offset, sizes.build_scratch_bytes)
                                     write:true];
        if (build.input)
            [self.commandBuffer trackRange:[build.input directRange] write:false];
        if (build.indices)
            [self.commandBuffer trackRange:[build.indices directRange] write:false];
        auto scene = std::make_shared<DirectScene>();
        scene->placement = target.placement;
        scene->top = build.top;
        bvh::GpuBvhBuffer heap, indices;
        if (build.top && build.instances.count) {
            if (!build.instances.index_count)
                throw std::invalid_argument("Direct TLAS has no bottom-level structures");
            auto table = engine.allocate(size_t(build.instances.index_count) * sizeof(uint64_t));
            std::shared_ptr<DirectASHeap> pool;
            for (id<MTLAccelerationStructure> child in build.children) {
                auto ref = directStructure(child).scene;
                if (!ref || ref->top || (pool && pool != ref->placement->pool))
                    throw std::invalid_argument("Direct TLAS requires bottom-level structures in one GPU heap");
                pool = ref->placement->pool;
                [self.commandBuffer trackRange:ref->range() write:false];
                const uint64_t address = ref->structure->gpu_resource_id();
                std::memcpy(table.contents().data() + scene->children.size() * sizeof(address), &address, sizeof(address));
                scene->children.push_back(std::move(ref));
            }
            heap = bvhView(pool->storage.new_buffer(0, pool->storage.size()));
            indices = bvhView(std::move(table));
        } else if (!build.top) {
            indices = directBuildView(build.indices);
        }
        scene->structure = bvh::AccelerationStructure::from_gpu_build(out.buffer, build.top, scene->placement,
                                                                      heap.buffer);
        const auto geometry = build.geometry;
        const auto instances = build.instances;
        if (!_builds)
            _builds = [NSMutableArray array];
        [_builds addObject:[^{
            for (const auto& child : scene->children)
                child->checkReady();
            auto& builder = nativeBvhBuilder();
            auto& gpu = *gDirectDeviceState->backend->compute;
            scene->placement->completed.reset();
            try {
                const auto fence = scene->top
                    ? builder.gpu_build_tlas(instances, input, heap, indices, temporary, out)
                    : builder.gpu_build_blas(geometry, input, indices, temporary, out);
                if (!gDirectDeviceState->bvh.wait(gpu, fence))
                    throw std::runtime_error("Direct BVH fence timed out");
                if (!scene->structure->compacted_size())
                    throw std::runtime_error("Direct GPU rejected BVH input");
                scene->placement->completed = scene->structure;
            } catch (...) {
                if (gpu.lost())
                    directLoseDevice();
                throw;
            }
        } copy]];
        target.scene = scene;
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)updateFence:(id<MTLFence>)fence { [self recordUpdateFence:fence]; }
- (void)waitForFence:(id<MTLFence>)fence { [self recordWaitForFence:fence]; }
- (void)endEncoding
{
    if (![self finish])
        return;
    NSArray<dispatch_block_t>* builds = [_builds copy];
    // The builds are the sampled pass's work: its sampling closes after they are queued.
    const DirectPassSamplingClose closeSampling{self.commandBuffer};
    [self.commandBuffer endEncoder:^{
        for (dispatch_block_t build in builds)
            build();
    }];
    _builds = nil;
}
@end
