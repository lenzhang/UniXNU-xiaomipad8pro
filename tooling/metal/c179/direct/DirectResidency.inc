/* SPDX-License-Identifier: MIT */
// What argument buffers reach beyond the textures an encoder names. Residency is an allocation's, not one object's
// (measured on an M5): a handle also works for a texture in a declared heap, for one that shares memory with a declared
// resource, and for one whose memory a residency set of the command buffer or of its queue holds. Sets and handles can
// change until the command buffer is committed, so the commit looks once, for every encoder, and keeps what it finds:
// the worker looks nothing up again. A coded texture (DirectCompanion.inc) found here is decoded before its encoder and
// encoded after it, although both have been recorded.

class DirectReach {
public:
    using Found = DirectArgumentTextures::Found;

    explicit DirectReach(const std::vector<DirectResidentSet>& sets)
    {
        std::unordered_set<const void*> seen;
        const auto wanted = [&](const void* texture) { return seen.insert(texture).second; };
        for (const bool queue : {false, true}) {
            for (const auto& set : sets)
                if (set.queue == queue)
                    for (const auto& range : set.memory->ranges)
                        directArgumentTextures().sharing(range, wanted, _resident);
            if (!queue)
                _own = _resident.size();
        }
    }
    // The textures an encoder that declared `declared` reaches without naming them. Valid until the next call.
    const Found& through(NSSet* declared) const
    {
        if (!declared.count) {
            count(_resident.begin(), _own, gDirectReach.impliedSet);
            count(_resident.begin() + _own, _resident.size() - _own, gDirectReach.impliedQueueSet);
            return _resident;
        }
        std::unordered_set<const void*> seen;
        const auto wanted = [&](const void* texture) {
            return ![declared containsObject:(__bridge id)texture] && seen.insert(texture).second;
        };
        _found.clear();
        auto& textures = directArgumentTextures();
        for (id object in declared)
            if (directIsHeap(object))
                textures.inHeap(object, wanted, _found);
        const size_t members = _found.size();
        for (id object in declared)
            textures.sharing(directAllocationRange(object), wanted, _found);
        for (size_t i = members; i < _found.size(); ++i) {
            NAMDirectTexture* texture = _found[i];
            const bool under = (texture.parentTexture && [declared containsObject:texture.parentTexture]) ||
                               (texture.buffer && [declared containsObject:texture.buffer]);
            count(_found.begin() + i, 1, under || ![texture directRange].surface ? gDirectReach.impliedMemory
                                                                                  : gDirectReach.impliedTwin);
        }
        for (size_t i = 0; i < _resident.size(); ++i)
            if (wanted((__bridge const void*)_resident[i])) {
                _found.push_back(_resident[i]);
                count(_found.end() - 1, 1, i < _own ? gDirectReach.impliedSet : gDirectReach.impliedQueueSet);
            }
        return _found;
    }

private:
    static void count(Found::const_iterator texture, size_t many, std::atomic<uint64_t>& cause)
    {
        if (!many)
            return;
        cause.fetch_add(many, std::memory_order_relaxed);
        for (; many; --many, ++texture)
            if ([*texture directRange].surface)
                directCount(gDirectReach.impliedSurface);
    }

    Found _resident;   // on the memory of the sets, those of the command buffer first
    size_t _own = 0;
    mutable Found _found;
};

@implementation NAMDirectCommandBuffer (Residency)
- (void)lookUp:(DirectPassLookups&&)pass
{
    @synchronized(self) {
        if (_status < MTLCommandBufferStatusCommitted)
            _passLookups.push_back(std::move(pass));
    }
}
// Records `body`'s passes apart from the tasks of the command buffer, which are complete.
- (DirectAddedPasses)addedPasses:(const std::function<void()>&)body
{
    struct Recording {
        NSMutableArray<void (^)(void)>* tasks = [NSMutableArray array];
        std::unordered_set<NSUInteger> renders, copies;
        native::Engine::Batch compute;
        std::shared_ptr<DirectComputeTask> computeTask;
        std::vector<DirectSceneRef> scenes;
        std::vector<render::Blit> blits;
        std::vector<render::Blit> inlineBlits;
        size_t inlineBlitBytes = 0;
        std::shared_ptr<DirectRenderLink> link;
        NSUInteger renderTask = 0;
        uint64_t renderEncoder = 0, computeEncoder = 0, blitEncoder = 0, drained = 0;
    } other;
    const auto swap = [&] {
        std::swap(_tasks, other.tasks);
        std::swap(_pipelinedRenderTasks, other.renders);
        std::swap(_pipelinedBlitTasks, other.copies);
        std::swap(_compute, other.compute);
        std::swap(_computeTask, other.computeTask);
        std::swap(_scenes, other.scenes);
        std::swap(_blits, other.blits);
        std::swap(_inlineBlits, other.inlineBlits);
        std::swap(_inlineBlitBytes, other.inlineBlitBytes);
        std::swap(_lastRenderLink, other.link);
        std::swap(_lastRenderTask, other.renderTask);
        std::swap(_lastRenderEncoder, other.renderEncoder);
        std::swap(_computeLastEncoder, other.computeEncoder);
        std::swap(_blitsLastEncoder, other.blitEncoder);
        std::swap(_drainedEncoder, other.drained);
    };
    swap();
    try {
        body();
        [self flushBlits];
    } catch (...) {
        swap();
        throw;
    }
    swap();
    DirectAddedPasses result;
    for (NSUInteger i = 0; i < other.tasks.count; ++i)
        result.passes.push_back({other.tasks[i], other.renders.contains(i) || other.copies.contains(i)});
    return result;
}
- (std::shared_ptr<const DirectReach>)settleLookups
{
    if (_encoderLookups.empty() && _passLookups.empty())
        return nullptr;
    const auto encoders = std::exchange(_encoderLookups, {});
    const auto passes = std::exchange(_passLookups, {});
    const auto reach = std::make_shared<const DirectReach>(_commandResidency->resident);
    // The passes added here count as recorded: they and the textures join what the command buffer uses.
    _active = true;
    std::unordered_map<const void*, bool> kept;   // written
    const auto keep = [&](NAMDirectTexture* texture, bool writes) {
        const auto [use, fresh] = kept.try_emplace((__bridge const void*)texture, writes);
        if (fresh || (writes && !std::exchange(use->second, true)))
            [self retainResource:texture usage:MTLResourceUsageRead | (writes ? MTLResourceUsageWrite : 0)];
    };
    try {
        for (const auto& encoder : encoders)
            [self settleEncoder:*encoder reach:*reach keep:keep];
        for (const auto& pass : passes)
            [self settlePass:pass reach:*reach keep:keep];
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
    _active = false;
    if (_computeTask && _computeTask->changed()) {
        [self flushCompute];
        [self flushBlits];
    }
    return reach;
}
// A kernel names the textures it takes from argument buffers by their handles, which nobody reads here. One that can
// store to such a texture may store to every one it reaches that takes stores: the CPU, a later reader and the display
// wait for it (trackRange:write:). The commands of an indirect command buffer may bring any kernel.
- (void)settleEncoder:(DirectEncoderLookups&)lookups reach:(const DirectReach&)reach
                 keep:(const std::function<void(NAMDirectTexture*, bool)>&)keep
{
    auto& engine = *gDirectDeviceState->backend->compute;
    auto* encoder = [NAMDirectEncoder new];   // for its conversions only
    encoder.device = self.device;
    encoder->_commandBuffer = self;
    std::vector<render::Blit> writebacks;
    auto before = [self addedPasses:[&] {
        directPendingLinearWritebacksList().clear();
        DirectLinearShadowScope shadows(lookups.shadows);
        const DirectReach::Found* reached = nullptr;
        NSSet* declared = nil;
        for (auto& kernel : lookups.kernels) {
            if (!reached || kernel.declared != declared) {
                reached = &reach.through(kernel.declared);
                declared = kernel.declared;
            }
            if (reached->empty())
                continue;
            for (NAMDirectTexture* texture : *reached)
                keep(texture, kernel.writes && [texture shaderStorageWritable]);
            auto& uploads = kernel.at.task->uploads;
            for (NAMDirectTexture* texture : *reached) {
                directAddImage(encoder, *kernel.found, texture, engine, uploads, kernel.at.dispatch);
                // The encoder shares one copy of a surface with narrow rows, filled for the kernel that bound it first.
                // This one may run before that.
                if (const auto shadow = lookups.shadows.find((__bridge const void*)texture); shadow != lookups.shadows.end())
                    for (auto& upload : uploads)
                        if (upload.dispatch > kernel.at.dispatch && upload.copy.destination.buffer.gpu_address() ==
                                                                        shadow->second->storage.gpu_address())
                            upload.dispatch = kernel.at.dispatch;
            }
            directSortImages(*kernel.found);
            std::ranges::stable_sort(uploads, {}, &DirectTextureUpload::dispatch);
            for (auto& copy : takeDirectLinearWritebacks(kernel.writes))
                writebacks.push_back(std::move(copy));
        }
        for (const auto& replay : lookups.replays) {
            const auto& found = reach.through(replay.declared);
            for (NAMDirectTexture* texture : found) {
                keep(texture, [texture shaderStorageWritable]);
                if (texture->backing)
                    directKernelTexture(encoder, texture, directShaderWritesCoded(texture));
            }
            [replay.encoder reach:found conversions:encoder->_conversions];
        }
    }];
    auto after = [self addedPasses:[&] {
        if (!writebacks.empty()) {
            auto copies = std::make_shared<std::vector<render::Blit>>(std::move(writebacks));
            [_tasks addObject:[^{
                render::unwrap(gDirectDeviceState->backend->render).blit(*copies, "compute-writeback");
            } copy]];
        }
        directFinishConversions(encoder);
    }];
    encoder->_commandBuffer = nil;
    if (!before.passes.empty())
        lookups.first.task->cuts[lookups.first.dispatch].before.append(std::move(before));
    if (!after.passes.empty())
        lookups.last.task->cuts[lookups.last.dispatch].after.append(std::move(after));
}
// The draws read the textures only (gfx/air.rs refuses a storage texture in an argument buffer).
- (void)settlePass:(const DirectPassLookups&)pass reach:(const DirectReach&)reach
              keep:(const std::function<void(NAMDirectTexture*, bool)>&)keep
{
    auto* encoder = [NAMDirectEncoder new];   // for its conversions only
    encoder.device = self.device;
    encoder->_commandBuffer = self;
    auto& link = *pass.link;
    auto before = [self addedPasses:[&] {
        for (unsigned stage = 0; stage < 2; ++stage) {
            if (!pass.stages[stage])
                continue;
            for (NAMDirectTexture* texture : reach.through(pass.declared[stage])) {
                keep(texture, false);
                [pass.declared[stage] addObject:texture];
                // The replay may stage a copy of it (declareIndirect:).
                link.readsAttachment = link.readsAttachment || directOverlapsAny(pass.attachments, [texture directRange]);
                if (texture->backing && directReadsCompanion(texture))
                    [self retainResource:directShaderTexture(encoder, texture, false) usage:MTLResourceUsageRead];
            }
        }
    }];
    encoder->_commandBuffer = nil;
    if (before.passes.empty())
        return;
    link.before = std::move(before);
    if (auto previous = std::exchange(link.previous, nullptr)) {
        previous->continued = false;
        previous->unlinked = DirectPassEnd::task;
    }
}
@end
