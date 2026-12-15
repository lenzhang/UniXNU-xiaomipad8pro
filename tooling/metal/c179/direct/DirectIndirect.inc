/* SPDX-License-Identifier: MIT */

// The mapped record contains values only. ARC owners live in a parallel table,
// never in bytes addressable by a shader. Command handles retain the ICB and
// an index, so a reset or copy also updates handles already held by the app.
struct DirectICBRecord {
    MTLIndirectCommandType type;
    uint32_t barrier;
    uint32_t offsets[2][native::buffer_slots];
    uint32_t strides[native::buffer_slots];
    uint32_t threadgroup[native::buffer_slots];
    MTLSize grid, local;
    MTLPrimitiveType primitive;
    MTLIndexType indexType;
    NSUInteger start, count, instances, baseInstance, indexOffset;
    NSInteger baseVertex;
};
static_assert(std::is_trivially_copyable_v<DirectICBRecord>);

struct DirectICBResources {
    id pipeline;
    NAMDirectBuffer* indices;
    std::vector<NAMDirectBuffer*> buffers[2];
    NSString* error;
};

struct DirectICBEntry {
    DirectICBRecord record;
    DirectICBResources resources;
};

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
        resources = _resources.at(index);
        auto record = _records[index];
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
    if (!directICBRange(range, self.size))
        return;
    std::vector<DirectICBResources> retired(range.length);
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
    std::memcpy(&range, view.buffer.contents().data() + view.offset, sizeof(range));
    return NSMakeRange(range.location, range.length);
}

@implementation NAMDirectIndirectCommand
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
- (void)concurrentDispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.type = MTLIndirectCommandTypeConcurrentDispatch;
        r.grid = grid;
        r.local = local;
    }];
}
- (void)concurrentDispatchThreads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local
{
    [self edit:^(DirectICBRecord& r, DirectICBResources&) {
        r.type = MTLIndirectCommandTypeConcurrentDispatchThreads;
        r.grid = grid;
        r.local = local;
    }];
}
@end

@implementation NAMDirectIndirectRenderCommand
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline
{
    [self pipeline:pipeline type:objc_getClass("NAMDirectRenderPipeline")];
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
