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
    using Table = std::shared_ptr<native::ArgumentResources>;

    // What equal declarations reach, for all the encoders and stages of the command buffer that made them.
    struct Reached {
        NSSet* declared;   // a copy: a pass adds what it reaches to its own
        Found textures;    // without the declared ones
        bool read = false, written = false;   // the command buffer uses them so (settleLookups)
        // The complete tables of the kernels, by what they look up (directArgumentTables). Only those with nothing
        // staged or decoded for one encoder.
        std::array<Table, 8> tables;
        uint64_t twins = 0, memory = 0, set = 0, queueSet = 0, surfaces = 0;   // of `textures`, for the statistics
    };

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
    // The textures an encoder that declared `declared` reaches without naming them.
    Reached& through(NSSet* declared)
    {
        size_t key = 0;
        for (id object in declared)
            key += std::hash<const void*>{}((__bridge const void*)object);
        const auto [first, last] = _byDeclared.equal_range(key);
        const auto known = std::find_if(first, last, [&](const auto& one) {
            return declared.count == one.second->declared.count &&
                   (!declared.count || [declared isEqualToSet:one.second->declared]);
        });
        auto& reached = known != last ? *known->second : *_byDeclared.emplace(key, &resolve(declared))->second;
        const auto count = [](std::atomic<uint64_t>& cause, uint64_t many) {
            if (many)
                cause.fetch_add(many, std::memory_order_relaxed);
        };
        count(gDirectReach.impliedTwin, reached.twins);
        count(gDirectReach.impliedMemory, reached.memory);
        count(gDirectReach.impliedSet, reached.set);
        count(gDirectReach.impliedQueueSet, reached.queueSet);
        count(gDirectReach.impliedSurface, reached.surfaces);
        return reached;
    }

    // The samplers of the kernels: those that are live now, and any that was when a dispatch was recorded.
    std::vector<native::ArgumentResources::State> samplers;
    void addSamplers(const std::vector<native::ArgumentResources::State>& states)
    {
        for (const auto& state : states)
            if (_samplerSlots.insert(uint32_t(state.id)).second)   // a table has one ID of a slot (HandleTable.hpp)
                samplers.push_back(state);
    }
    // The table a dispatch takes in place of the one it was recorded with.
    std::unordered_map<const native::ArgumentResources*, Table> instead;

private:
    // One declared object: the textures placed in it, when it is a heap, and the others on its memory.
    struct Allocation { Found members, sharing; };

    const Allocation& on(id object)
    {
        const void* self = (__bridge const void*)object;   // alive: a Reached holds the set it is of
        const auto [entry, fresh] = _allocations.try_emplace(self);
        if (fresh) {
            std::unordered_set<const void*> seen;
            const auto wanted = [&](const void* texture) { return texture != self && seen.insert(texture).second; };
            if (directIsHeap(object))
                directArgumentTextures().inHeap(object, wanted, entry->second.members);
            directArgumentTextures().sharing(directAllocationRange(object), wanted, entry->second.sharing);
        }
        return entry->second;
    }
    Reached& resolve(NSSet* declared)
    {
        auto& reached = _reached.emplace_back();
        reached.declared = [declared copy];
        std::unordered_set<const void*> seen;
        const auto add = [&](NAMDirectTexture* texture, uint64_t Reached::*cause) {
            const auto* key = (__bridge const void*)texture;
            if ([reached.declared containsObject:texture] || !seen.insert(key).second)
                return;
            reached.textures.push_back(texture);
            if (cause) {
                ++(reached.*cause);
                reached.surfaces += [texture directRange].surface != 0;
            }
        };
        std::vector<const Allocation*> allocations;
        for (id object in reached.declared)
            allocations.push_back(&on(object));
        for (const auto* allocation : allocations)
            for (NAMDirectTexture* texture : allocation->members)
                add(texture, nullptr);
        for (const auto* allocation : allocations)
            for (NAMDirectTexture* texture : allocation->sharing) {
                const bool under = (texture.parentTexture && [reached.declared containsObject:texture.parentTexture]) ||
                                   (texture.buffer && [reached.declared containsObject:texture.buffer]);
                add(texture, under || ![texture directRange].surface ? &Reached::memory : &Reached::twins);
            }
        for (size_t i = 0; i < _resident.size(); ++i)
            add(_resident[i], i < _own ? &Reached::set : &Reached::queueSet);
        return reached;
    }

    Found _resident;   // on the memory of the sets, those of the command buffer first
    size_t _own = 0;
    std::deque<Reached> _reached;
    std::unordered_multimap<size_t, Reached*> _byDeclared;
    std::unordered_map<const void*, Allocation> _allocations;
    std::unordered_set<uint32_t> _samplerSlots;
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
        std::unordered_set<NSUInteger> renders, copies, computes;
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
        std::swap(_computeTasks, other.computes);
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
        result.passes.push_back({other.tasks[i], other.renders.contains(i) || other.copies.contains(i) || other.computes.contains(i)});
    return result;
}
- (std::shared_ptr<const DirectReach>)settleLookups
{
    if (_encoderLookups.empty() && _passLookups.empty())
        return nullptr;
    const auto encoders = std::exchange(_encoderLookups, {});
    const auto passes = std::exchange(_passLookups, {});
    const auto reach = std::make_shared<DirectReach>(_commandResidency->resident);
    // The passes added here count as recorded: they and the textures join what the command buffer uses.
    _active = true;
    std::unordered_map<const void*, bool> kept;   // written
    const auto keep = [&](DirectReach::Reached& reached, bool writes) {
        if (writes ? reached.written : reached.read)
            return;
        for (NAMDirectTexture* texture : reached.textures) {
            const bool stores = writes && [texture shaderStorageWritable];
            const auto [use, fresh] = kept.try_emplace((__bridge const void*)texture, stores);
            if (fresh || (stores && !std::exchange(use->second, true)))
                [self retainResource:texture usage:MTLResourceUsageRead | (stores ? MTLResourceUsageWrite : 0)];
        }
        reached.read = true;
        reached.written = writes;
    };
    try {
        if (!encoders.empty())
            reach->addSamplers(directSamplerTable()->kernels);
        for (const auto& encoder : encoders)
            for (const native::ArgumentResources* last = nullptr; const auto& kernel : encoder->kernels)
                if (kernel.found.get() != std::exchange(last, kernel.found.get()))
                    reach->addSamplers(last->samplers);
        for (const auto& encoder : encoders)
            [self settleEncoder:*encoder reach:*reach keep:keep];
        for (const auto& pass : passes)
            [self settlePass:pass reach:*reach keep:keep];
        for (auto& kernel : _kernelLookups)
            if (const auto other = reach->instead.find(kernel.found.get()); other != reach->instead.end())
                kernel.found = other->second;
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
- (void)settleEncoder:(DirectEncoderLookups&)lookups reach:(DirectReach&)reach
                 keep:(const std::function<void(DirectReach::Reached&, bool)>&)keep
{
    auto& engine = *gDirectDeviceState->backend->compute;
    auto* encoder = [NAMDirectEncoder new];   // for its conversions only
    encoder.device = self.device;
    encoder->_commandBuffer = self;
    std::vector<native::Engine::Batch::Dispatch*> dispatches;   // before addedPasses: takes _compute away
    for (const auto& kernel : lookups.kernels)
        dispatches.push_back(&(kernel.at.task == _computeTask ? _compute : kernel.at.task->batch).dispatches[kernel.at.dispatch]);
    std::vector<render::Blit> writebacks;
    auto before = [self addedPasses:[&] {
        directPendingLinearWritebacksList().clear();
        DirectLinearShadowScope shadows(lookups.shadows);
        DirectReach::Reached* reached = nullptr;
        NSSet* declared = nil;
        std::unordered_set<const native::ArgumentResources*> settled;
        for (size_t i = 0; i < lookups.kernels.size(); ++i) {
            const auto& kernel = lookups.kernels[i];
            if (!reached || kernel.declared != declared) {
                reached = &reach.through(kernel.declared);
                declared = kernel.declared;
            }
            keep(*reached, kernel.writes);
            auto& dispatch = *dispatches[i];
            auto& uploads = kernel.at.task->uploads;
            const unsigned tables = directArgumentTables(dispatch.pipeline);
            const bool staged = !lookups.shadows.empty() ||
                std::ranges::binary_search(uploads, kernel.at.dispatch, {}, &DirectTextureUpload::dispatch);
            if (const auto& complete = reached->tables[tables]; complete && !staged) {
                if (kernel.found != complete)
                    reach.instead.emplace(kernel.found.get(), complete);
                dispatch.arguments = complete;
                continue;
            }
            auto found = kernel.found;
            if (!settled.insert(found.get()).second) {
                // An earlier dispatch has completed it with copies that were staged for that one.
                found = std::make_shared<native::ArgumentResources>(*found);
                std::unordered_set<uint64_t> added;
                for (NAMDirectTexture* texture : reached->textures)
                    added.insert([texture argumentID]);
                std::erase_if(found->images, [&](const auto& image) { return added.contains(image.id); });
                dispatch.arguments = found;
            }
            bool own = !staged;
            for (NAMDirectTexture* texture : reached->textures) {
                own &= directAddImage(encoder, *found, texture, engine, uploads, kernel.at.dispatch);
                // The encoder shares one copy of a surface with narrow rows, filled for the kernel that bound it first.
                // This one may run before that.
                if (const auto shadow = lookups.shadows.find((__bridge const void*)texture); shadow != lookups.shadows.end())
                    for (auto& upload : uploads)
                        if (upload.dispatch > kernel.at.dispatch && upload.copy.destination.buffer.gpu_address() ==
                                                                        shadow->second->storage.gpu_address())
                            upload.dispatch = kernel.at.dispatch;
            }
            if (!reached->textures.empty()) {
                directSortImages(*found);
                std::ranges::stable_sort(uploads, {}, &DirectTextureUpload::dispatch);
            }
            if (tables & 2)
                found->samplers = reach.samplers;
            for (auto& copy : takeDirectLinearWritebacks(kernel.writes))
                writebacks.push_back(std::move(copy));
            if (own)
                reached->tables[tables] = std::move(found);
        }
        for (const auto& replay : lookups.replays) {
            auto& found = reach.through(replay.declared);
            keep(found, true);
            for (NAMDirectTexture* texture : found.textures)
                if (texture->backing)
                    directKernelTexture(encoder, texture, directShaderWritesCoded(texture));
            [replay.encoder reach:found.textures conversions:encoder->_conversions];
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
    _hostCompute |= !before.passes.empty() || !after.passes.empty();
    if (!before.passes.empty())
        lookups.first.task->cuts[lookups.first.dispatch].before.append(std::move(before));
    if (!after.passes.empty())
        lookups.last.task->cuts[lookups.last.dispatch].after.append(std::move(after));
}
// The draws read the textures only (gfx/air.rs refuses a storage texture in an argument buffer).
- (void)settlePass:(const DirectPassLookups&)pass reach:(DirectReach&)reach
              keep:(const std::function<void(DirectReach::Reached&, bool)>&)keep
{
    auto* encoder = [NAMDirectEncoder new];   // for its conversions only
    encoder.device = self.device;
    encoder->_commandBuffer = self;
    auto& link = *pass.link;
    auto before = [self addedPasses:[&] {
        for (unsigned stage = 0; stage < 2; ++stage) {
            if (!pass.stages[stage])
                continue;
            auto& reached = reach.through(pass.declared[stage]);
            keep(reached, false);
            for (NAMDirectTexture* texture : reached.textures) {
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
