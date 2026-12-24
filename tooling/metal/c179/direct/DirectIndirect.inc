/* SPDX-License-Identifier: MIT */

#include "DirectICBRecord.inc"
static_assert(directICBBufferSlots == native::buffer_slots);

// Command handles retain the ICB and index so they follow resets and copies.
struct DirectICBResources {
    id pipeline;
    id<MTLDepthStencilState> depth;
    NAMDirectBuffer* indices;
    std::vector<NAMDirectBuffer*> buffers[2];
    NSString* error;
};

struct DirectICBEntry {
    DirectICBRecord record;
    DirectICBResources resources;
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
@property(nonatomic,readonly) BOOL compute;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLIndirectCommandBufferDescriptor*)descriptor
                         count:(NSUInteger)count options:(MTLResourceOptions)options;
- (void)editAt:(NSUInteger)index update:(void (^)(DirectICBRecord&, DirectICBResources&))update;
- (std::vector<DirectICBEntry>)snapshot:(NSRange)range;
- (void)replaceAt:(NSUInteger)index entries:(std::vector<DirectICBEntry>&)entries;
- (void)resetRange:(NSRange)range retired:(std::vector<DirectICBResources>&)retired;
@end

@implementation NAMDirectIndirectCommandBuffer {
    DirectICBRecord* _records;
    std::vector<DirectICBResources> _resources;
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
    if (!count || count > device.maxBufferLength / sizeof(DirectICBRecord) ||
        !types || (types & ~(_compute ? compute : render)))
        return nil;
    self.device = device;
    self.resourceOptions = options;
    _directCommandStorage = (NAMDirectBuffer*)[device newBufferWithLength:count * sizeof(DirectICBRecord) options:options];
    if (!_directCommandStorage)
        return nil;
    _records = static_cast<DirectICBRecord*>(piano_render_buffer_contents(_directCommandStorage->backing.get()));
    if (!_records)
        return nil;
    std::uninitialized_value_construct_n(_records, count);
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
// Argument encoders can retain directCommandStorage and use this address.
// GPU-authored resource IDs will need resolution against resident objects.
- (MTLResourceID)gpuResourceID { return {_directCommandStorage.gpuAddress}; }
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
        if (record.resetGeneration == record.commandGeneration) {
            resources = _resources.at(index);
        } else {
            const auto generation = record.resetGeneration;
            record = {};
            record.resetGeneration = record.commandGeneration = generation;
        }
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
        for (NSUInteger i = range.location; i < NSMaxRange(range); ++i) {
            const auto& record = _records[i];
            if (record.version != directICBLayoutVersion)
                throw std::invalid_argument("invalid Direct indirect slot layout version");
            if (record.resetGeneration == record.commandGeneration)
                entries.push_back({record, _resources[i]});
            else
                entries.push_back({});
        }
    }
    return entries;
}
- (void)replaceAt:(NSUInteger)index entries:(std::vector<DirectICBEntry>&)entries
{
    if (!directICBRange(NSMakeRange(index, entries.size()), self.size))
        throw std::out_of_range("Direct indirect command copy exceeds destination");
    @synchronized(self) {
        for (auto& entry : entries) {
            auto& record = _records[index];
            const auto generation = record.resetGeneration + 1;
            record = entry.record;
            record.resetGeneration = record.commandGeneration = generation;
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
            auto& record = _records[range.location + i];
            const auto generation = record.resetGeneration + 1;
            record = {};
            record.resetGeneration = record.commandGeneration = generation;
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
    [self edit:^(DirectICBRecord&, DirectICBResources& refs) {
        if (![pipeline isKindOfClass:type] || [pipeline device] != self.owner.device)
            refs.error = @"foreign Direct indirect pipeline";
        else
            refs.pipeline = pipeline;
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
        r.offsets[stage][index] = buffer ? uint32_t(offset) : 0;
        if (!stage)
            r.strides[index] = uint32_t(stride);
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
        r.stageIn = {{region.origin.x, region.origin.y, region.origin.z},
                     {region.size.width, region.size.height, region.size.depth}};
    }];
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.imageWidth = width;
        r.imageHeight = height;
    }];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.type = MTLIndirectCommandTypeConcurrentDispatch;
        r.grid = {grid.width, grid.height, grid.depth};
        r.local = {local.width, local.height, local.depth};
    }];
}
- (void)concurrentDispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.type = MTLIndirectCommandTypeConcurrentDispatchThreads;
        r.grid = {grid.width, grid.height, grid.depth};
        r.local = {local.width, local.height, local.depth};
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
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.bias = bias;
        r.scale = scale;
        r.clamp = clamp;
    }];
}
- (void)setCullMode:(MTLCullMode)mode
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.cull = mode; }];
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.clip = mode; }];
}
- (void)setFrontFacingWinding:(MTLWinding)winding
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.winding = winding; }];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) { r.fill = mode; }];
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
        r.type = MTLIndirectCommandTypeDraw;
        r.primitive = primitive;
        r.start = start;
        r.count = count;
        r.instances = instances;
        r.baseInstance = base;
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
        r.type = MTLIndirectCommandTypeDrawIndexed;
        r.primitive = primitive;
        r.indexType = type;
        r.indexOffset = offset;
        r.count = count;
        r.instances = instances;
        r.baseVertex = vertex;
        r.baseInstance = base;
        refs.indices = (NAMDirectBuffer*)indices;
    }];
}
@end

// An ICB operation is a host step within an open encoder. Flush both earlier
// encoders and the current prefix before it. Keep the original encoder live
// for subsequent dispatches/blits, with its bindings and pipeline unchanged.
@implementation NAMDirectCommandBuffer (IndirectCommands)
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
    const auto entries = [icb snapshot:range];
    const bool previousReplay = std::exchange(_inReplay, true);
    for (const auto& entry : entries) {
        const auto& r = entry.record;
        const auto& refs = entry.resources;
        if (refs.error)
            throw std::invalid_argument(refs.error.UTF8String);
        if (!r.type)
            continue;
        if (r.type != MTLIndirectCommandTypeConcurrentDispatch && r.type != MTLIndirectCommandTypeConcurrentDispatchThreads)
            throw std::invalid_argument("invalid Direct indirect dispatch type");
        if (r.barrier) {
            gDirectDeviceState->replayBarrierDrains.fetch_add(1, std::memory_order_relaxed);
            [self drainIndirectDispatches];
        }
        if (!icb.descriptor.inheritPipelineState)
            _pipeline = refs.pipeline;
        if (!icb.descriptor.inheritBuffers) {
            _buffers = {};
            for (NSUInteger i = 0; i < refs.buffers[0].size(); ++i)
                [self setBuffer:refs.buffers[0][i] offset:r.offsets[0][i] atIndex:i];
        }
        for (unsigned i = 0; i < _threadgroup.size(); ++i)
            _threadgroup[i] = r.threadgroup[i];
        [self setImageblockWidth:r.imageWidth height:r.imageHeight];
        [self record:MTLSizeMake(r.grid.width, r.grid.height, r.grid.depth)
               local:MTLSizeMake(r.local.width, r.local.height, r.local.depth)
             threads:r.type == MTLIndirectCommandTypeConcurrentDispatchThreads
             indirect:nil offset:0];
        // record: reports failures to the enclosing command buffer. Stop
        // the worker's task loop as well, including any following events.
        if (NSError* error = self.commandBuffer.error)
            throw std::invalid_argument(error.localizedDescription.UTF8String);
    }
    [self drainIndirectDispatches];
    if (!previousReplay)
        _inReplay = false;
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

// Take this snapshot on the worker at the position of the execute operation.
// Each block owns one draw and its resources. The render lane supplies a live
// replay encoder with the parent state and restores that state afterwards.
using DirectIndirectDraw = void (^)(id<MTLRenderCommandEncoder>);

@implementation NAMDirectIndirectCommandBuffer (IndirectDraws)
- (NSArray<DirectIndirectDraw>*)directDrawsInRange:(NSRange)range indirectBuffer:(id<MTLBuffer>)indirect
                                           offset:(NSUInteger)offset
{
    if (self.compute)
        throw std::invalid_argument("Direct compute ICB used for rendering");
    if (indirect)
        range = directICBExecutionRange(self.device, indirect, offset);
    auto* desc = self.descriptor;
    auto* draws = [NSMutableArray<DirectIndirectDraw> array];
    for (auto& item : [self snapshot:range]) {
        if (item.resources.error)
            throw std::invalid_argument(item.resources.error.UTF8String);
        if (!item.record.type)
            continue;
        if ((item.record.type != MTLIndirectCommandTypeDraw && item.record.type != MTLIndirectCommandTypeDrawIndexed) ||
            (!desc.inheritPipelineState && !item.resources.pipeline))
            throw std::invalid_argument("invalid Direct indirect draw");
        // Capture a value, not a reference into the temporary snapshot.
        auto entry = std::move(item);
        [draws addObject:[^(id<MTLRenderCommandEncoder> encoder) {
            const auto& r = entry.record;
            const auto& refs = entry.resources;
            if (r.barrier)
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                    afterStages:MTLRenderStageVertex | MTLRenderStageFragment
                    beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
            if (!desc.inheritPipelineState)
                [encoder setRenderPipelineState:refs.pipeline];
            if (@available(macOS 26, *)) {
                if (!desc.inheritDepthStencilState) [encoder setDepthStencilState:refs.depth];
                if (!desc.inheritDepthBias) [encoder setDepthBias:r.bias slopeScale:r.scale clamp:r.clamp];
                if (!desc.inheritDepthClipMode) [encoder setDepthClipMode:MTLDepthClipMode(r.clip)];
                if (!desc.inheritCullMode) [encoder setCullMode:MTLCullMode(r.cull)];
                if (!desc.inheritFrontFacingWinding) [encoder setFrontFacingWinding:MTLWinding(r.winding)];
                if (!desc.inheritTriangleFillMode) [encoder setTriangleFillMode:MTLTriangleFillMode(r.fill)];
            }
            if (!desc.inheritBuffers) {
                for (NSUInteger i = 0; i < native::buffer_slots; ++i) {
                    auto* vertex = i < refs.buffers[0].size() ? refs.buffers[0][i] : nil;
                    auto* fragment = i < refs.buffers[1].size() ? refs.buffers[1][i] : nil;
                    if (vertex && desc.supportDynamicAttributeStride && r.strides[i] != UINT32_MAX)
                        [encoder setVertexBuffer:vertex offset:r.offsets[0][i] attributeStride:r.strides[i] atIndex:i];
                    else
                        [encoder setVertexBuffer:vertex offset:r.offsets[0][i] atIndex:i];
                    [encoder setFragmentBuffer:fragment offset:r.offsets[1][i] atIndex:i];
                }
            }
            if (r.type == MTLIndirectCommandTypeDrawIndexed)
                [encoder drawIndexedPrimitives:MTLPrimitiveType(r.primitive) indexCount:r.count indexType:MTLIndexType(r.indexType)
                    indexBuffer:refs.indices indexBufferOffset:r.indexOffset instanceCount:r.instances
                    baseVertex:r.baseVertex baseInstance:r.baseInstance];
            else
                [encoder drawPrimitives:MTLPrimitiveType(r.primitive) vertexStart:r.start vertexCount:r.count
                    instanceCount:r.instances baseInstance:r.baseInstance];
        } copy]];
    }
    return [draws copy];
}
@end
