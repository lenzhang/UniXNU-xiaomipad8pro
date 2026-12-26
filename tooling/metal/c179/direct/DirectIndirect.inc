/* SPDX-License-Identifier: MIT */

#include "DirectICBRecord.inc"
static_assert(directICBBufferSlots == native::buffer_slots);

// What a command keeps beside its record: the objects the CPU's setters named, which the record names by address or
// ID, and the render states only the CPU can set.
struct DirectICBResources {
    id pipeline;
    id<MTLDepthStencilState> depth;
    NAMDirectBuffer* indices;
    std::vector<NAMDirectBuffer*> buffers[2];
    uint32_t cull, winding, fill, clip;
    float bias, scale, clamp;
    NSString* error;
};

struct DirectICBEntry {
    DirectICBRecord record;
    DirectICBResources resources;
};

// The buffer covering a whole heap, whose shader addresses can point anywhere in it (DirectDevice.inc).
static NAMDirectBuffer* directHeapBuffer(id<MTLHeap> heap);

// Pipelines whose resource ID was asked for: a shader sets one in a command by the ID.
static NSMapTable<NSNumber*, id>* directIdentifiedPipelines()
{
    static NSMapTable* pipelines = [NSMapTable strongToWeakObjectsMapTable];
    return pipelines;
}
static MTLResourceID directPipelineID(NAMDirectObject* pipeline)
{
    const uint64_t identity = [pipeline globalTraceObjectID];
    auto* pipelines = directIdentifiedPipelines();
    @synchronized(pipelines) { [pipelines setObject:pipeline forKey:@(identity)]; }
    return {identity};
}

@interface NAMDirectCommandBuffer (IndirectStorage)
- (NSSet*)reachableStorage;
@end

// Finds the objects a shader named in a record. Metal has the program make them resident for the encoder that
// executes the commands (useResource, useHeap); what the command buffer holds or its residency sets name is
// resident for it too.
class DirectICBResolver {
public:
    DirectICBResolver(NSSet* declared, NAMDirectCommandBuffer* commands) : declared_(declared), commands_(commands) {}

    NAMDirectBuffer* buffer(uint64_t address, NAMDirectBuffer* owner, NSUInteger& offset)
    {
        offset = 0;
        if (!address)
            return nil;
        if (owner && covers({owner.gpuAddress, owner.length, owner}, address, offset))
            return owner;
        for (; stage_ <= 2; ++stage_) {
            if (auto* found = find(address, offset))
                return found;
            if (stage_ == 0)
                add(declared_);
            else if (stage_ == 1)
                add([commands_ reachableStorage]);
        }
        --stage_;
        throw std::invalid_argument("an indirect command names a buffer that is not resident for its encoder");
    }
    id pipeline(uint64_t identity, id owner, Class type)
    {
        if (!identity || (owner && [owner globalTraceObjectID] == identity))
            return owner;
        auto* pipelines = directIdentifiedPipelines();
        id found = nil;
        @synchronized(pipelines) { found = [pipelines objectForKey:@(identity)]; }
        if (![found isKindOfClass:type])
            throw std::invalid_argument("an indirect command names an unknown pipeline state");
        return found;
    }

private:
    struct Storage {
        uint64_t address, length;
        NAMDirectBuffer* buffer;
    };
    static bool covers(const Storage& storage, uint64_t address, NSUInteger& offset)
    {
        offset = NSUInteger(address - storage.address);
        return address >= storage.address && offset < storage.length;
    }
    NAMDirectBuffer* find(uint64_t address, NSUInteger& offset)
    {
        if (last_ < storage_.size() && covers(storage_[last_], address, offset))
            return storage_[last_].buffer;
        auto at = std::ranges::upper_bound(storage_, address, {}, &Storage::address);
        while (at != storage_.begin()) {
            if (covers(*--at, address, offset)) {
                last_ = size_t(at - storage_.begin());
                return at->buffer;
            }
        }
        return nil;
    }
    void add(NSSet* objects)
    {
        for (id object in objects) {
            NAMDirectBuffer* buffer = [object isKindOfClass:NAMDirectBuffer.class] ? object
                : [object conformsToProtocol:@protocol(MTLHeap)] ? directHeapBuffer(object) : nil;
            if (buffer && buffer.gpuAddress)
                storage_.push_back({buffer.gpuAddress, buffer.length, buffer});
        }
        std::ranges::sort(storage_, {}, &Storage::address);
        last_ = 0;
    }
    NSSet* declared_;
    NAMDirectCommandBuffer* commands_;
    std::vector<Storage> storage_;
    size_t last_ = 0;
    int stage_ = 0;
};

template<class T>
static void directICBReleaseAsync(std::unique_ptr<T> retired)
{
    // Dropping a no-copy buffer can call client code that waits on Direct.
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), retired.release(),
                     [](void* owners) { delete static_cast<T*>(owners); });
}

static bool directICBRange(NSRange range, NSUInteger size)
{
    return range.location <= size && range.length <= size - range.location;
}

@class NAMDirectIndirectCommandBuffer;
@interface NAMDirectIndirectCommand : NSObject
@property(nonatomic,strong) NAMDirectIndirectCommandBuffer* owner;
@property(nonatomic) NSUInteger index;
- (void)edit:(void (^)(DirectICBRecord&, DirectICBResources&))update;
@end
@interface NAMDirectIndirectComputeCommand : NAMDirectIndirectCommand <MTLIndirectComputeCommand>
@end
@interface NAMDirectIndirectRenderCommand : NAMDirectIndirectCommand <MTLIndirectRenderCommand>
@end

@interface NAMDirectIndirectCommandBuffer : NAMDirectResource <MTLIndirectCommandBuffer>
@property(nonatomic,readonly) MTLIndirectCommandBufferDescriptor* descriptor;
@property(nonatomic,readonly) NAMDirectBuffer* directCommandStorage;
@property(nonatomic,readonly) uint64_t recordsAddress; // where a shader finds the storage
@property(nonatomic,readonly) BOOL compute;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLIndirectCommandBufferDescriptor*)descriptor
                         count:(NSUInteger)count options:(MTLResourceOptions)options;
- (void)editAt:(NSUInteger)index update:(void (^)(DirectICBRecord&, DirectICBResources&))update;
- (std::vector<DirectICBEntry>)snapshot:(NSRange)range;
- (void)replaceAt:(NSUInteger)index entries:(std::vector<DirectICBEntry>&)entries;
- (void)resetRange:(NSRange)range retired:(std::vector<DirectICBResources>&)retired;
- (void)checkFault;
@end

@implementation NAMDirectIndirectCommandBuffer {
    DirectICBHeader* _header;
    DirectICBRecord* _records;
    std::vector<DirectICBResources> _resources;
    uint64_t _identity;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLIndirectCommandBufferDescriptor*)descriptor
                         count:(NSUInteger)count options:(MTLResourceOptions)options
{
    if (!(self = [super init]))
        return nil;
    _descriptor = [descriptor copy];
    const auto types = _descriptor.commandTypes;
    const auto compute = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    const auto render = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    _compute = (types & compute) != 0;
    if (!count || count > std::min<NSUInteger>(UINT32_MAX, (device.maxBufferLength - sizeof(DirectICBHeader)) / sizeof(DirectICBRecord)) ||
        !types || (types & ~(_compute ? compute : render)))
        return nil;
    self.device = device;
    self.resourceOptions = options;
    const auto bytes = sizeof(DirectICBHeader) + count * sizeof(DirectICBRecord);
    _directCommandStorage = (NAMDirectBuffer*)[device newBufferWithLength:(bytes + 15) & ~NSUInteger(15) options:options];
    if (!_directCommandStorage)
        return nil;
    auto* storage = static_cast<std::byte*>(piano_render_buffer_contents(_directCommandStorage->backing.get()));
    if (!storage)
        return nil;
    std::memset(storage, 0, bytes);
    _header = reinterpret_cast<DirectICBHeader*>(storage);
    _records = reinterpret_cast<DirectICBRecord*>(storage + sizeof(DirectICBHeader));
    uint32_t policy = _compute ? directICBCompute : directICBRender;
    if (types & MTLIndirectCommandTypeConcurrentDispatch) policy |= directICBGroups;
    if (types & MTLIndirectCommandTypeConcurrentDispatchThreads) policy |= directICBThreads;
    if (types & MTLIndirectCommandTypeDraw) policy |= directICBDraw;
    if (types & MTLIndirectCommandTypeDrawIndexed) policy |= directICBDrawIndexed;
    if (_descriptor.inheritPipelineState) policy |= directICBInheritPipeline;
    if (_descriptor.inheritBuffers) policy |= directICBInheritBuffers;
    if (@available(macOS 14, *))
        if (_descriptor.supportDynamicAttributeStride) policy |= directICBDynamicStride;
    const auto held = [](NSUInteger bindings) { return uint32_t(std::min<NSUInteger>(bindings, directICBBufferSlots)); };
    *_header = {.capacity = uint32_t(count), .policy = policy,
                .counts = _compute ? held(_descriptor.maxKernelBufferBindCount) |
                                         held(_descriptor.maxKernelThreadgroupMemoryBindCount) << 24
                                   : held(_descriptor.maxVertexBufferBindCount) << 8 |
                                         held(_descriptor.maxFragmentBufferBindCount) << 16};
    // Metal's IDs are small integers from 1 as well; records_address takes 31 bits of them.
    static std::atomic<uint64_t> identities{0};
    _identity = identities.fetch_add(1, std::memory_order_relaxed) + 1;
    if (_identity >> 31)
        return nil;
    _resources.resize(count);
    return self;
}
- (NSUInteger)size { return _resources.size(); }
- (NSUInteger)allocatedSize { return _directCommandStorage.allocatedSize; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)identity
{
    (void)identity;
    return KERN_NOT_SUPPORTED; // The Direct allocation belongs to the creating task.
}
- (MTLResourceID)gpuResourceID { return {_identity}; }
- (uint64_t)recordsAddress { return directICBRecordsAddress(_identity); }
- (DirectRange)directRange { return [_directCommandStorage directRange]; }
// On the worker, after the shaders that encode commands have finished.
- (void)checkFault
{
    if (std::exchange(_header->fault, 0))
        throw std::invalid_argument("a shader encoded a command its indirect command buffer's descriptor does not allow");
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)index
{
    if (!_compute || index >= self.size)
        return nil;
    auto* command = [NAMDirectIndirectComputeCommand new];
    command.owner = self;
    command.index = index;
    return command;
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)index
{
    if (_compute || index >= self.size)
        return nil;
    auto* command = [NAMDirectIndirectRenderCommand new];
    command.owner = self;
    command.index = index;
    return command;
}
- (void)editAt:(NSUInteger)index update:(void (^)(DirectICBRecord&, DirectICBResources&))update
{
    // Release displaced no-copy resources outside the lock. Their client
    // deallocators may themselves encode commands.
    DirectICBResources resources;
    @synchronized(self) {
        auto record = _records[index];
        resources = _resources.at(index);
        update(record, resources);
        _records[index] = record;
        std::swap(resources, _resources[index]);
    }
}
- (std::vector<DirectICBEntry>)snapshot:(NSRange)range
{
    if (!directICBRange(range, self.size))
        throw std::out_of_range("Direct indirect command range exceeds buffer");
    std::vector<DirectICBEntry> entries;
    entries.reserve(range.length);
    @synchronized(self) {
        for (NSUInteger i = range.location; i < NSMaxRange(range); ++i)
            entries.push_back({_records[i], _resources[i]});
    }
    return entries;
}
- (void)replaceAt:(NSUInteger)index entries:(std::vector<DirectICBEntry>&)entries
{
    if (!directICBRange(NSMakeRange(index, entries.size()), self.size))
        throw std::out_of_range("Direct indirect command copy exceeds destination");
    @synchronized(self) {
        for (auto& entry : entries) {
            _records[index] = entry.record;
            std::swap(_resources[index++], entry.resources);
        }
    }
}
- (void)resetWithRange:(NSRange)range
{
    std::vector<DirectICBResources> retired;
    [self resetRange:range retired:retired];
}
- (void)resetRange:(NSRange)range retired:(std::vector<DirectICBResources>&)retired
{
    if (!directICBRange(range, self.size))
        return;
    retired.resize(range.length);
    @synchronized(self) {
        for (NSUInteger i = 0; i < range.length; ++i) {
            _records[range.location + i] = {};
            std::swap(retired[i], _resources[range.location + i]);
        }
    }
}
@end

static NAMDirectIndirectCommandBuffer* directICB(id<MTLDevice> device, id<MTLIndirectCommandBuffer> buffer)
{
    if (![buffer isKindOfClass:NAMDirectIndirectCommandBuffer.class] || buffer.device != device)
        throw std::invalid_argument("invalid Direct indirect command buffer");
    return (NAMDirectIndirectCommandBuffer*)buffer;
}

static NSRange directICBExecutionRange(id<MTLDevice> device, id<MTLBuffer> indirect, NSUInteger offset)
{
    verifyObject((NAMDirectObject*)indirect, NAMDirectBuffer.class, device);
    MTLIndirectCommandBufferExecutionRange range;
    if (!indirect || offset % 4)
        throw std::invalid_argument("invalid Direct indirect execution range buffer");
    const auto view = [(NAMDirectBuffer*)indirect viewAt:offset length:sizeof(range)];
    // The indirect range lives in the app's buffer, which can be a no-copy Device mapping.
    piano::a830::copy_from_mapped(&range, view.buffer.contents().data() + view.offset, sizeof(range));
    return NSMakeRange(range.location, range.length);
}

// Metal keeps the low 32 bits of each value.
template <class... Values>
static void directICBPut(uint32_t* words, Values... values)
{
    ((*words++ = uint32_t(values)), ...);
}

@implementation NAMDirectIndirectCommand
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
- (void)edit:(void (^)(DirectICBRecord&, DirectICBResources&))update
{
    [_owner editAt:_index update:update];
}
- (void)reset { [_owner resetWithRange:NSMakeRange(_index, 1)]; }
- (void)setBarrier { [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.barrier = 1; }]; }
- (void)clearBarrier { [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.barrier = 0; }]; }
- (void)pipeline:(id)pipeline type:(Class)type
{
    [self edit:^(DirectICBRecord& r, DirectICBResources& refs) {
        if (![pipeline isKindOfClass:type] || [pipeline device] != self.owner.device) {
            refs.error = @"foreign Direct indirect pipeline";
        } else {
            refs.pipeline = pipeline;
            r.pipeline = [pipeline globalTraceObjectID];
            r.state = 0;
        }
    }];
}
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride
         index:(NSUInteger)index stage:(unsigned)stage
{
    auto* desc = _owner.descriptor;
    const auto limit = _owner.compute ? desc.maxKernelBufferBindCount :
        (stage ? desc.maxFragmentBufferBindCount : desc.maxVertexBufferBindCount);
    [self edit:^(DirectICBRecord& r, DirectICBResources& refs) {
        if (index >= native::buffer_slots || index >= limit ||
            (buffer && (![buffer isKindOfClass:NAMDirectBuffer.class] || buffer.device != self.owner.device ||
                        offset >= buffer.length || offset > UINT32_MAX))) {
            refs.error = @"invalid Direct indirect buffer binding";
            return;
        }
        auto& slots = refs.buffers[stage];
        if (slots.size() <= index)
            slots.resize(index + 1);
        slots[index] = (NAMDirectBuffer*)buffer;
        // A vertex buffer follows the kernel's in the record, a fragment buffer the vertex's.
        r.buffers[self.owner.compute ? 0 : stage + 1][index] = {buffer ? buffer.gpuAddress + offset : 0,
                                                                 buffer ? uint64_t(stride) : 0};
    }];
}
@end

@implementation NAMDirectIndirectComputeCommand
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline
{
    [self pipeline:pipeline type:NAMDirectComputePipeline.class];
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self setKernelBuffer:buffer offset:offset attributeStride:NSUIntegerMax atIndex:index];
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    [self buffer:buffer offset:offset stride:stride index:index stage:0];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    [self edit:^(DirectICBRecord& r, DirectICBResources& refs) {
        if (index >= native::buffer_slots || index >= self.owner.descriptor.maxKernelThreadgroupMemoryBindCount ||
            length > UINT32_MAX)
            refs.error = @"invalid Direct indirect threadgroup memory";
        else
            r.threadgroup[index] = uint32_t(length);
    }];
}
// Preserve stage-in state across edits and copies for the compute stage-input path.
- (void)setStageInRegion:(MTLRegion)region
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        directICBPut(r.arguments + 6, region.origin.x, region.origin.y, region.origin.z,
                     region.size.width, region.size.height, region.size.depth);
    }];
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.imageblock[0] = uint16_t(width);
        r.imageblock[1] = uint16_t(height);
    }];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.action = DirectICBAction::groups;
        directICBPut(r.arguments, grid.width, grid.height, grid.depth, local.width, local.height, local.depth);
    }];
}
- (void)concurrentDispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.action = DirectICBAction::threads;
        directICBPut(r.arguments, grid.width, grid.height, grid.depth, local.width, local.height, local.depth);
    }];
}
@end

@implementation NAMDirectIndirectRenderCommand
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline
{
    [self pipeline:pipeline type:objc_getClass("NAMDirectRenderPipeline")];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depth
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) {
        if (depth && (![depth isKindOfClass:objc_getClass("NAMDirectDepthStencil")] || depth.device != self.owner.device))
            refs.error = @"foreign Direct indirect depth state";
        else
            refs.depth = depth;
    }];
}
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) {
        refs.bias = bias;
        refs.scale = scale;
        refs.clamp = clamp;
    }];
}
- (void)setCullMode:(MTLCullMode)mode
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) { refs.cull = uint32_t(mode); }];
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) { refs.clip = uint32_t(mode); }];
}
- (void)setFrontFacingWinding:(MTLWinding)winding
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) { refs.winding = uint32_t(winding); }];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode
{
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) { refs.fill = uint32_t(mode); }];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self setVertexBuffer:buffer offset:offset attributeStride:NSUIntegerMax atIndex:index];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    [self buffer:buffer offset:offset stride:stride index:index stage:0];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self buffer:buffer offset:offset stride:NSUIntegerMax index:index stage:1];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    [self edit:^(DirectICBRecord& r, DirectICBResources& refs) {
        r.action = DirectICBAction::draw;
        directICBPut(r.arguments, primitive, start, count, instances, base);
        refs.indices = nil;
    }];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(id<MTLBuffer>)indices indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)vertex baseInstance:(NSUInteger)base
{
    [self edit:^(DirectICBRecord& r, DirectICBResources& refs) {
        const auto element = type == MTLIndexTypeUInt16 ? 2u : 4u;
        if (![indices isKindOfClass:NAMDirectBuffer.class] || indices.device != self.owner.device ||
            (type != MTLIndexTypeUInt16 && type != MTLIndexTypeUInt32) || offset % element ||
            offset > indices.length || count > (indices.length - offset) / element) {
            refs.error = @"invalid Direct indirect index buffer";
            return;
        }
        const uint64_t address = indices.gpuAddress + offset;
        r.action = DirectICBAction::draw_indexed;
        directICBPut(r.arguments, primitive, count, type, instances, address, address >> 32, vertex, base);
        refs.indices = (NAMDirectBuffer*)indices;
    }];
}
@end

// An ICB operation is a host step within an open encoder. Flush both earlier
// encoders and the current prefix before it. Keep the original encoder live
// for subsequent dispatches/blits, with its bindings and pipeline unchanged.
@implementation NAMDirectCommandBuffer (IndirectCommands)
- (NSSet*)reachableStorage
{
    auto* storage = [NSMutableSet set];
    @synchronized(self) {
        if (_residency)
            [storage unionSet:_residency];
        if (_heldReferences)
            [storage addObjectsFromArray:_heldReferences];
        if (_commandArena)   // what its render encoders bound
            for (CFTypeRef object : _commandArena->held())
                [storage addObject:(__bridge id)object];
        for (NSSet* sets in @[_declaredResidencySets ?: NSSet.set, _queueResidencySets ?: NSSet.set])
            for (id<MTLResidencySet> set in sets)
                [storage addObjectsFromArray:set.allAllocations];
    }
    return storage;
}
- (void)checkIndirectScenes
{
    // record: retains only the scene generations the selected pipelines use.
    // Prior and subsequent direct batches have their own lists in flushCompute.
    std::vector<DirectSceneRef> scenes;
    @synchronized(self) {
        scenes.swap(_scenes);
    }
    for (const auto& scene : scenes)
        scene->checkReady();
}
- (void)recordIndirectTask:(dispatch_block_t)task afterCompute:(native::Engine::Batch*)compute
                     blits:(std::vector<render::Blit>*)blits
{
    [self recordEncoderTask:task afterCompute:compute uploads:uploads blits:blits pipelined:NO];
}
// A pipelined task orders its own engine work in the render queue (or waits per allocation on its
// CPU path), so the task loop runs it without draining the queue first (W-098 review F1).
- (void)recordEncoderTask:(dispatch_block_t)task afterCompute:(native::Engine::Batch*)compute
                   uploads:(std::vector<DirectTextureUpload>*)uploads
                     blits:(std::vector<render::Blit>*)blits
                 pipelined:(BOOL)pipelined
{
    @synchronized(self) {
        if (!_active || _status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct indirect operation outside an active encoder"];
            return;
        }
        if (_error)
            return;
        [self flushCompute];
        [self flushBlits];
        if (compute && !compute->dispatches.empty()) {
            std::swap(_compute, *compute);
            _compute.single_encoder = true;
            [self flushCompute];
        }
        if (blits && !blits->empty()) {
            _blits.swap(*blits);
            [self flushBlits];
        }
        if (pipelined)
            _pipelinedBlitTasks.insert(_tasks.count);
        [_tasks addObject:[task copy]];
    }
}
@end

static void directConvertDeclared(NAMDirectEncoder* encoder, NSSet* residency);

@implementation NAMDirectComputeEncoder (IndirectCommands)
- (void)drainIndirectDispatches
{
    if (_batch.dispatches.empty())
        return;
    gDirectDeviceState->replayDrains.fetch_add(1, std::memory_order_relaxed);
    [self.commandBuffer checkIndirectScenes];
    _batch.single_encoder = true;
    DirectComputeWindow window;
    try {
        window.issue(_batch);
        window.drain();
    } catch (...) {
        window.checkLoss();
        throw;
    }
    _batch.dispatches.clear();
}
- (void)replayIndirectCommands:(NAMDirectIndirectCommandBuffer*)icb range:(NSRange)range
{
    [icb checkFault];
    const auto entries = [icb snapshot:range];
    DirectICBResolver resolver(_indirectResources, self.commandBuffer);
    const bool previousReplay = std::exchange(_inReplay, true);
    for (const auto& entry : entries) {
        const auto& r = entry.record;
        const auto& refs = entry.resources;
        if (refs.error)
            throw std::invalid_argument(refs.error.UTF8String);
        if (r.action == DirectICBAction::none)
            continue;
        if (r.action != DirectICBAction::groups && r.action != DirectICBAction::threads)
            throw std::invalid_argument("invalid Direct indirect dispatch type");
        if (r.barrier) {
            gDirectDeviceState->replayBarrierDrains.fetch_add(1, std::memory_order_relaxed);
            [self drainIndirectDispatches];
        }
        if (!icb.descriptor.inheritPipelineState)
            _pipeline = resolver.pipeline(r.pipeline, refs.pipeline, NAMDirectComputePipeline.class);
        if (!icb.descriptor.inheritBuffers) {
            _buffers = {};
            for (NSUInteger i = 0; i < directICBBufferSlots; ++i) {
                if (!r.buffers[0][i].address)
                    continue;
                NSUInteger offset = 0;
                auto* buffer = resolver.buffer(r.buffers[0][i].address, i < refs.buffers[0].size() ? refs.buffers[0][i] : nil, offset);
                [self setBuffer:buffer offset:offset atIndex:i];
            }
        }
        for (unsigned i = 0; i < _threadgroup.size(); ++i)
            _threadgroup[i] = r.threadgroup[i];
        [self setImageblockWidth:r.imageblock[0] height:r.imageblock[1]];
        const auto* a = r.arguments;
        [self record:MTLSizeMake(a[0], a[1], a[2]) local:MTLSizeMake(a[3], a[4], a[5])
             threads:r.action == DirectICBAction::threads indirect:nil offset:0];
        // record: reports failures to the enclosing command buffer. Stop
        // the worker's task loop as well, including any following events.
        if (NSError* error = self.commandBuffer.error)
            throw std::invalid_argument(error.localizedDescription.UTF8String);
    }
    [self drainIndirectDispatches];
    if (!previousReplay)
        _inReplay = false;
}
// The commands are read after the commit, too late to convert a coded texture for them or to add to what the command
// buffer writes. So both are settled here, for every texture their kernels can reach and every buffer they inherit.
- (void)settleIndirectWrites:(bool)inheritsBuffers
{
    for (NAMDirectTexture* texture : _textures) {
        if (!texture)
            continue;
        directKernelTexture(self, texture, true);
        [self.commandBuffer holdReference:texture];
        [self.commandBuffer trackRange:[texture directRange] write:[texture shaderStorageWritable]];
    }
    for (const auto& slot : _buffers)
        if (inheritsBuffers && slot.buffer)
            [self.commandBuffer trackRange:[slot.buffer directRange] write:true];
    if (_indirectResources.count)
        directConvertDeclared(self, _indirectResources);
}
- (void)executeIndirect:(id<MTLIndirectCommandBuffer>)buffer range:(NSRange)range
               indirect:(id<MTLBuffer>)indirect offset:(NSUInteger)offset
{
    try {
        auto* icb = directICB(self.device, buffer);
        [self.commandBuffer holdReference:icb];
        [self.commandBuffer holdReference:indirect];
        if (self.ended || !icb.compute || (!indirect && !directICBRange(range, icb.size)))
            throw std::invalid_argument("invalid Direct indirect compute execution");

        // Snapshot only the enclosing encoder state here. The serial worker
        // reads the range and slots after prior writes and event waits retire.
        auto* replay = [NAMDirectComputeEncoder new];
        replay.device = self.device;
        replay.dispatchType = self.dispatchType;
        gDirectDeviceState->replayRanges.fetch_add(1, std::memory_order_relaxed);
        [self settleIndirectWrites:icb.descriptor.inheritBuffers];
        replay->_conversions = _conversions;
        replay->_indirectResources = _indirectResources;
        replay->_textures = _textures;
        replay->_samplers = _samplers;
        if (icb.descriptor.inheritPipelineState)
            replay->_pipeline = _pipeline;
        if (icb.descriptor.inheritBuffers)
            replay->_buffers = _buffers;
        __weak NAMDirectCommandBuffer* owner = self.commandBuffer;
        [self.commandBuffer recordIndirectTask:^{
            auto selected = indirect ? directICBExecutionRange(icb.device, indirect, offset) : range;
            replay.commandBuffer = owner;
            @try {
                [replay replayIndirectCommands:icb range:selected];
            } @finally {
                replay.commandBuffer = nil;
            }
        } afterCompute:&_batch blits:nullptr];
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
    [self executeIndirect:buffer range:range indirect:nil offset:0];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer indirectBuffer:(id<MTLBuffer>)indirect
           indirectBufferOffset:(NSUInteger)offset
{
    if (!indirect)
        [self fail:@"missing Direct indirect execution range buffer"];
    else
        [self executeIndirect:buffer range:NSMakeRange(0, 0) indirect:indirect offset:offset];
}
@end

// The draws of a range as calls on a render encoder. The render encoder's replay (DirectRender.inc) runs it on the
// worker at the position of the execute call, with an encoder that records them, and restores its state afterwards.
@implementation NAMDirectIndirectCommandBuffer (IndirectDraws)
- (void)recordDraws:(NSRange)range into:(id<MTLRenderCommandEncoder>)encoder declared:(NSSet*)declared
           commands:(NAMDirectCommandBuffer*)commands
{
    if (self.compute)
        throw std::invalid_argument("Direct compute ICB used for rendering");
    [self checkFault];
    auto* desc = self.descriptor;
    DirectICBResolver resolver(declared, commands);
    std::array<uint32_t, 2> bound{UINT32_MAX, UINT32_MAX}; // slots a command before this one, or the encoder, set
    for (const auto& entry : [self snapshot:range]) {
        const auto& r = entry.record;
        const auto& refs = entry.resources;
        const auto* a = r.arguments;
        if (refs.error)
            throw std::invalid_argument(refs.error.UTF8String);
        if (r.action == DirectICBAction::none)
            continue;
        if ((r.action != DirectICBAction::draw && r.action != DirectICBAction::draw_indexed) ||
            a[0] > MTLPrimitiveTypeTriangleStrip)
            throw std::invalid_argument("invalid Direct indirect draw");
        if (r.barrier)
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                afterStages:MTLRenderStageVertex | MTLRenderStageFragment
                beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
        if (!desc.inheritPipelineState) {
            id pipeline = resolver.pipeline(r.pipeline, refs.pipeline, objc_getClass("NAMDirectRenderPipeline"));
            if (!pipeline)
                throw std::invalid_argument("a Direct indirect draw has no pipeline state");
            [encoder setRenderPipelineState:pipeline];
        }
        if (@available(macOS 26, *)) {
            if (!desc.inheritDepthStencilState) [encoder setDepthStencilState:refs.depth];
            if (!desc.inheritDepthBias) [encoder setDepthBias:refs.bias slopeScale:refs.scale clamp:refs.clamp];
            if (!desc.inheritDepthClipMode) [encoder setDepthClipMode:MTLDepthClipMode(refs.clip)];
            if (!desc.inheritCullMode) [encoder setCullMode:MTLCullMode(refs.cull)];
            if (!desc.inheritFrontFacingWinding) [encoder setFrontFacingWinding:MTLWinding(refs.winding)];
            if (!desc.inheritTriangleFillMode) [encoder setTriangleFillMode:MTLTriangleFillMode(refs.fill)];
        }
        for (unsigned stage = 0; stage < 2 && !desc.inheritBuffers; ++stage) {
            const auto previous = std::exchange(bound[stage], 0);
            for (NSUInteger i = 0; i < directICBBufferSlots; ++i) {
                const auto& slot = r.buffers[1 + stage][i];
                NSUInteger offset = 0;
                auto* buffer = resolver.buffer(slot.address, i < refs.buffers[stage].size() ? refs.buffers[stage][i] : nil, offset);
                bound[stage] |= uint32_t(buffer != nil) << i;
                if (!buffer && !(previous >> i & 1))
                    continue;
                if (stage)
                    [encoder setFragmentBuffer:buffer offset:offset atIndex:i];
                else if (buffer && desc.supportDynamicAttributeStride && slot.stride != UINT64_MAX)
                    [encoder setVertexBuffer:buffer offset:offset attributeStride:slot.stride atIndex:i];
                else
                    [encoder setVertexBuffer:buffer offset:offset atIndex:i];
            }
        }
        if (r.action == DirectICBAction::draw) {
            [encoder drawPrimitives:MTLPrimitiveType(a[0]) vertexStart:a[1] vertexCount:a[2] instanceCount:a[3] baseInstance:a[4]];
            continue;
        }
        NSUInteger offset = 0;
        auto* indices = resolver.buffer(uint64_t(a[5]) << 32 | a[4], refs.indices, offset);
        [encoder drawIndexedPrimitives:MTLPrimitiveType(a[0]) indexCount:a[1] indexType:MTLIndexType(a[2])
            indexBuffer:indices indexBufferOffset:offset instanceCount:a[3]
            baseVertex:int32_t(a[6]) baseInstance:a[7]];
    }
}
@end
