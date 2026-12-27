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
    [self encodeBuild:destination descriptor:descriptor scratch:scratch offset:offset refit:nil];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor*)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset
{
    [self encodeBuild:destination ?: source descriptor:descriptor scratch:scratch offset:offset refit:source];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source
                        descriptor:(MTLAccelerationStructureDescriptor*)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(id<MTLBuffer>)scratch scratchBufferOffset:(NSUInteger)offset
                           options:(MTLAccelerationStructureRefitOptions)options
{
    // Updating all data also covers the narrower change hints.
    (void)options;
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination
                       scratchBuffer:scratch scratchBufferOffset:offset];
}
- (void)encodeBuild:(id<MTLAccelerationStructure>)destination
         descriptor:(MTLAccelerationStructureDescriptor*)descriptor
            scratch:(id<MTLBuffer>)scratch offset:(NSUInteger)offset refit:(id<MTLAccelerationStructure>)source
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
        const auto previous = source ? directStructure(source).scene : DirectSceneRef{};
        if (source && (!previous || previous->top != build.top))
            throw std::invalid_argument("Direct refit requires a source build of the same level");
        if (previous)
            [self.commandBuffer trackRange:previous->range() write:false];
        const auto bytes = previous ? sizes.refit_scratch_bytes : sizes.build_scratch_bytes;
        const auto temporary = scratch ? directScratch(directBuildView(nativeBuffer(scratch), offset), bytes)
                                       : bvhView(engine.allocate(bytes));
        const auto input = directBuildView(build.input);
        const auto out = bvhView(target.placement->buffer);
        [self.commandBuffer trackRange:[target directRange] write:true];
        if (scratch)
            [self.commandBuffer trackRange:[(NAMDirectBuffer*)scratch directRange].region(offset, bytes)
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
            if (previous)
                previous->checkCurrent();
            auto& builder = nativeBvhBuilder();
            auto& gpu = *gDirectDeviceState->backend->compute;
            try {
                const auto wait = [&](const auto& fence) {
                    if (!gDirectDeviceState->bvh.wait(gpu, fence))
                        throw std::runtime_error("Direct BVH fence timed out");
                };
                scene->write([&] {
                    if (scene->top) {
                        wait(builder.gpu_build_tlas(instances, input, heap, indices, temporary, out));
                    } else if (previous) {
                        directRefitCopy(builder, previous, out, wait);
                        wait(builder.gpu_refit_blas(geometry, input, indices, temporary, out));
                    } else {
                        wait(builder.gpu_build_blas(geometry, input, indices, temporary, out));
                    }
                });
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
    [self.commandBuffer endAccelerationEncoder:^{
        for (dispatch_block_t build in builds)
            build();
    }];
    _builds = nil;
}
@end
