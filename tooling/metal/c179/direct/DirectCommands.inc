/* SPDX-License-Identifier: MIT */
#include <chrono>
#include <condition_variable>
#include <deque>

@interface NAMDirectSharedEvent : NAMDirectObject <MTLSharedEvent>
@end

@implementation NAMDirectSharedEvent {
    struct Notification {
        dispatch_queue_t queue;
        MTLSharedEventNotificationBlock block;
    };
    std::mutex _mutex;
    std::condition_variable _changed;
    uint64_t _value;
    std::multimap<uint64_t, Notification> _notifications;
}
- (uint64_t)signaledValue
{
    const std::lock_guard lock(_mutex);
    return _value;
}
- (void)setSignaledValue:(uint64_t)value
{
    {
        const std::lock_guard lock(_mutex);
        if (value <= _value)
            return;
        _value = value;
        auto pending = _notifications.upper_bound(value);
        for (auto it = _notifications.begin(); it != pending; ++it) {
            auto block = it->second.block;
            dispatch_async(it->second.queue, ^{ block(self, value); });
        }
        _notifications.erase(_notifications.begin(), pending);
    }
    _changed.notify_all();
}
- (void)notifyListener:(MTLSharedEventListener*)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
    if (!block)
        return;
    const std::lock_guard lock(_mutex);
    auto queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    if (value <= _value) {
        const uint64_t reached = _value;
        dispatch_async(queue, ^{ block(self, reached); });
    } else {
        _notifications.emplace(value, Notification{queue, [block copy]});
    }
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto maxWait = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    const auto wait = std::chrono::milliseconds(std::min<uint64_t>(milliseconds, maxWait.count()));
    std::unique_lock lock(_mutex);
    return _changed.wait_until(lock, now + wait, [&] { return _value >= value; });
}
- (MTLSharedEventHandle*)newSharedEventHandle { return nil; }
@end

@class NAMDirectQueue;

@interface NAMDirectCommandBuffer : NAMDirectObject <MTLCommandBuffer>
@property(nonatomic,strong) NAMDirectQueue* queue;
- (void)fail:(NSString*)reason;
- (BOOL)beginEncoder;
- (void)endEncoder:(void (^)(void))task;
@end

@interface NAMDirectQueue : NAMDirectObject <MTLCommandQueue>
- (void)queueBuffer:(NAMDirectCommandBuffer*)buffer task:(dispatch_block_t)task;
@end

@implementation NAMDirectQueue {
    struct Submission {
        __weak NAMDirectCommandBuffer* buffer;
        dispatch_block_t task;
    };
    std::deque<Submission> _pending;
}
- (void)queueBuffer:(NAMDirectCommandBuffer*)buffer task:(dispatch_block_t)task
{
    @synchronized(self) {
        auto entry = std::ranges::find_if(_pending, [&](const auto& submit) { return submit.buffer == buffer; });
        if (entry == _pending.end())
            _pending.push_back({buffer, task});
        else
            entry->task = task;
        while (!_pending.empty()) {
            const auto& next = _pending.front();
            if (next.task)
                dispatch_async(gDirectDeviceState->worker, next.task);
            else if (next.buffer)
                break;
            _pending.pop_front();
        }
    }
}
- (id<MTLCommandBuffer>)commandBuffer
{
    auto* buffer = [NAMDirectCommandBuffer new];
    buffer.device = self.device;
    buffer.queue = self;
    return buffer;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor*)descriptor
{
    (void)descriptor;
    return [self commandBuffer];
}
@end

@implementation NAMDirectCommandBuffer {
    NSMutableArray<void (^)(void)>* _tasks;
    NSMutableArray<MTLCommandBufferHandler>* _scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler>* _doneHandlers;
    NSMutableArray<void (^)(void)>* _presents;
    dispatch_group_t _scheduled;
    dispatch_group_t _done;
    MTLCommandBufferStatus _status;
    NSError* _error;
    bool _active;
}
- (instancetype)init
{
    if ((self = [super init])) {
        _tasks = [NSMutableArray array];
        _scheduledHandlers = [NSMutableArray array];
        _doneHandlers = [NSMutableArray array];
        _presents = [NSMutableArray array];
        _scheduled = dispatch_group_create();
        _done = dispatch_group_create();
        dispatch_group_enter(_scheduled);
        dispatch_group_enter(_done);
    }
    return self;
}
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferStatus)status { @synchronized(self) { return _status; } }
- (NSError*)error { @synchronized(self) { return _error; } }
- (void)fail:(NSString*)reason
{
    @synchronized(self) {
        if (!_error)
            _error = directError(reason);
    }
}
- (void)unsupported:(SEL)selector { [self fail:@(sel_getName(selector))]; }
- (BOOL)beginEncoder
{
    @synchronized(self) {
        if (_active || _error || _status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct command buffer cannot begin another encoder"];
            return NO;
        }
        _active = true;
        return YES;
    }
}
- (void)endEncoder:(void (^)(void))task
{
    @synchronized(self) {
        if (!_active || _status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct encoder ended outside an active command buffer"];
            return;
        }
        _active = false;
        if (task && !_error)
            [_tasks addObject:[task copy]];
    }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    @synchronized(self) {
        if (_active || _status >= MTLCommandBufferStatusCommitted ||
            ![event isKindOfClass:NAMDirectSharedEvent.class] || event.device != self.device) {
            [self fail:@"Invalid Direct shared event signal"];
            return;
        }
        auto* shared = (NAMDirectSharedEvent*)event;
        if (!_error)
            [_tasks addObject:[^{ shared.signaledValue = value; } copy]];
    }
}
- (void)enqueue
{
    @synchronized(self) {
        if (_status == MTLCommandBufferStatusNotEnqueued) {
            _status = MTLCommandBufferStatusEnqueued;
            [self.queue queueBuffer:self task:nil];
        }
    }
}
- (void)addHandler:(MTLCommandBufferHandler)handler scheduled:(BOOL)scheduled
{
    if (!handler)
        return;
    @synchronized(self) {
        auto list = scheduled ? _scheduledHandlers : _doneHandlers;
        if (list)
            [list addObject:[handler copy]];
        else
            dispatch_async(gDirectDeviceState->callbacks, ^{ handler(self); });
    }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler scheduled:YES]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler scheduled:NO]; }
- (void)commit
{
    @synchronized(self) {
        if (_status >= MTLCommandBufferStatusCommitted)
            return;
        if (_active)
            [self fail:@"Direct command buffer committed with an open encoder"];
        _status = MTLCommandBufferStatusCommitted;
        [self.queue queueBuffer:self task:^{
            @autoreleasepool {
                @synchronized(self) {
                    self->_status = MTLCommandBufferStatusScheduled;
                    for (MTLCommandBufferHandler handler in self->_scheduledHandlers)
                        dispatch_async(gDirectDeviceState->callbacks, ^{ handler(self); });
                    self->_scheduledHandlers = nil;
                }
                dispatch_group_leave(self->_scheduled);
                if (gDirectDeviceState->lost)
                    [self fail:@"PianoA830 connection has unretired work"];
                if (!self.error) {
                    @try {
                        try {
                            for (void (^task)(void) in self->_tasks)
                                task();
                            for (void (^present)(void) in self->_presents) {
                                // The drawable can synchronously wait for the display handoff.
                                dispatch_async(gDirectDeviceState->presentation, ^{
                                    @try { present(); }
                                    @catch (NSException* exception) {
                                        fprintf(stderr, "native-metal direct: present: %s\n", exception.reason.UTF8String);
                                    }
                                });
                            }
                        } catch (const std::exception& error) {
                            [self fail:@(error.what())];
                        }
                    } @catch (NSException* exception) {
                        [self fail:exception.reason];
                    }
                }
                self->_tasks = nil;
                self->_presents = nil;
                @synchronized(self) {
                    self->_status = self->_error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
                    for (MTLCommandBufferHandler handler in self->_doneHandlers)
                        dispatch_async(gDirectDeviceState->callbacks, ^{ handler(self); });
                    self->_doneHandlers = nil;
                }
                dispatch_group_leave(self->_done);
            }
        }];
    }
}
- (void)waitUntilScheduled { dispatch_group_wait(_scheduled, DISPATCH_TIME_FOREVER); }
- (void)waitUntilCompleted { dispatch_group_wait(_done, DISPATCH_TIME_FOREVER); }
- (void)addPresent:(void (^)(void))operation
{
    @synchronized(self) {
        if (_status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct presentation must be encoded before commit"];
            return;
        }
        [_presents addObject:[operation copy]];
    }
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { [self addPresent:^{ [drawable present]; }]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time
{
    [self addPresent:^{ [drawable presentAtTime:time]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
    [self addPresent:^{ [drawable presentAfterMinimumDuration:duration]; }];
}
@end

@interface NAMDirectEncoder : NAMDirectObject
@property(nonatomic,strong) NAMDirectCommandBuffer* commandBuffer;
@property(nonatomic,readonly) BOOL ended;
- (BOOL)finish;
- (void)fail:(NSString*)reason;
@end
@implementation NAMDirectEncoder {
    BOOL _ended;
}
- (BOOL)ended { return _ended; }
- (BOOL)finish
{
    if (_ended) {
        [self fail:@"Direct encoder already ended"];
        return NO;
    }
    _ended = YES;
    return YES;
}
- (void)fail:(NSString*)reason { [self.commandBuffer fail:reason]; }
- (void)unsupported:(SEL)selector { [self fail:@(sel_getName(selector))]; }
- (void)insertDebugSignpost:(NSString*)label { (void)label; }
- (void)pushDebugGroup:(NSString*)label { (void)label; }
- (void)popDebugGroup {}
@end

static void verifyObject(NAMDirectObject* object, Class type, id<MTLDevice> device)
{
    if (object && (![object isKindOfClass:type] || object.device != device))
        throw std::invalid_argument("foreign Direct Metal object");
}

static native::Size nativeSize(MTLSize value) { return {u32(value.width), u32(value.height), u32(value.depth)}; }

@interface NAMDirectComputePipeline : NAMDirectObject <MTLComputePipelineState> {
@public
    std::mutex mutex;
    std::map<native::Size,native::Pipeline> variants;
}
@property(nonatomic,strong) NAMDirectFunction* function;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* linkedFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* privateFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* binaryFunctions;
@property(nonatomic) NSUInteger maxTotalThreadsPerThreadgroup;
- (native::Pipeline)variant:(native::Size)local;
@end
@implementation NAMDirectComputePipeline
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (native::Pipeline)variant:(native::Size)local
{
    uint64_t count = 1;
    for (auto axis : local) {
        if (!axis || axis > self.maxTotalThreadsPerThreadgroup / count)
            throw std::invalid_argument("Direct threadgroup exceeds the pipeline limit");
        count *= axis;
    }
    std::lock_guard lock(mutex);
    auto it = variants.find(local);
    if (it != variants.end())
        return it->second;
    auto& engine = *gDirectDeviceState->backend->compute;
    NSData* data = self.function.libraryBytes;
    const auto bytes = std::span(static_cast<const std::byte*>(data.bytes), size_t(data.length));
    const auto constants = computeConstants(self.function);
    std::vector<std::vector<native::FunctionConstant>> linkConstants;
    std::vector<native::LinkedAirFunction> links;
    auto append = [&](NSArray<NAMDirectFunction*>* functions, native::LinkedAirVisibility visibility) {
        for (NAMDirectFunction* function in functions) {
            NSData* library = function.libraryBytes;
            const auto& values = linkConstants.emplace_back(computeConstants(function));
            links.push_back({
                {static_cast<const std::byte*>(library.bytes), library.length},
                (function.entryName ?: function.name).UTF8String,
                function.entryName ? function.name.UTF8String : "",
                values, visibility,
            });
        }
    };
    append(self.linkedFunctions, native::LinkedAirVisibility::public_function);
    append(self.privateFunctions, native::LinkedAirVisibility::private_function);
    append(self.binaryFunctions, native::LinkedAirVisibility::binary_function);
    const char* entry = (self.function.entryName ?: self.function.name).UTF8String;
    return variants.emplace(local, engine.compile_linked_air(bytes, entry, local, constants, links)).first->second;
}
@end

@interface NAMDirectSampler : NAMDirectObject <MTLSamplerState>
@property(nonatomic,strong) MTLSamplerDescriptor* descriptor;
@end
@implementation NAMDirectSampler
@end

static uint32_t samplerAddress(MTLSamplerAddressMode mode)
{
    switch (mode) {
    case MTLSamplerAddressModeRepeat: return 0;
    case MTLSamplerAddressModeClampToEdge: return 1;
    case MTLSamplerAddressModeMirrorRepeat: return 2;
    default: throw std::invalid_argument("unsupported Direct sampler address mode");
    }
}

static piano_render_sampler_desc samplerState(MTLSamplerDescriptor* desc, float min, float max)
{
    return {u32(desc.minFilter), u32(desc.magFilter), u32(desc.mipFilter),
        samplerAddress(desc.sAddressMode), samplerAddress(desc.tAddressMode), samplerAddress(desc.rAddressMode),
        u32(desc.maxAnisotropy), u32(desc.compareFunction), min, max, 0, 0, uint8_t(desc.normalizedCoordinates)};
}

static native::Sampler computeSampler(MTLSamplerDescriptor* desc, float min, float max)
{
    const auto state = samplerState(desc, min, max);
    if (!state.normalized_coordinates || state.max_anisotropy > 1 || state.depth_compare != MTLCompareFunctionNever ||
        state.mip_filter > 2)
        throw std::invalid_argument("unsupported Direct compute sampler state");
    native::Sampler sampler;
    sampler.min_filter = state.min_filter ? native::SamplerFilter::linear : native::SamplerFilter::nearest;
    sampler.mag_filter = state.mag_filter ? native::SamplerFilter::linear : native::SamplerFilter::nearest;
    const auto address = [](uint32_t mode) {
        return mode == 0 ? native::SamplerAddress::repeat :
               mode == 2 ? native::SamplerAddress::mirror_repeat : native::SamplerAddress::clamp_to_edge;
    };
    sampler.address_s = address(state.s);
    sampler.address_t = address(state.t);
    return sampler;
}

@interface NAMDirectComputeEncoder : NAMDirectEncoder <MTLComputeCommandEncoder>
@end

@implementation NAMDirectComputeEncoder {
    NAMDirectComputePipeline* _pipeline;
    struct BufferSlot {
        NAMDirectBuffer* buffer;
        NSData* bytes;
        NSUInteger offset = 0;
    };
    std::array<BufferSlot, native::buffer_slots> _buffers;
    std::array<NAMDirectTexture*, native::texture_slots> _textures;
    std::array<std::optional<native::Sampler>, native::sampler_slots> _samplers;
    std::array<size_t, native::buffer_slots> _threadgroup;
    native::Engine::Batch _batch;
}
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline
{
    if (![pipeline isKindOfClass:[NAMDirectComputePipeline class]] || pipeline.device != self.device)
        [self fail:@"foreign Direct compute pipeline"];
    else
        _pipeline = (NAMDirectComputePipeline*)pipeline;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (index >= _buffers.size() || (buffer && (![buffer isKindOfClass:[NAMDirectBuffer class]] || buffer.device != self.device)))
        [self fail:@"invalid Direct compute buffer binding"];
    else
        _buffers[index] = {(NAMDirectBuffer*)buffer, nil, offset};
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (index >= _buffers.size())
        [self fail:@"invalid Direct compute buffer slot"];
    else
        _buffers[index].offset = offset;
}
- (void)setBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (index >= _buffers.size() || (!bytes && length))
        [self fail:@"invalid Direct compute inline bytes"];
    else
        _buffers[index] = {nil, length ? [NSData dataWithBytes:bytes length:length] : nil, 0};
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    if (range.location > _buffers.size() || range.length > _buffers.size() - range.location) {
        [self fail:@"invalid Direct compute buffer range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    if (index >= _textures.size() || (texture && (![texture isKindOfClass:[NAMDirectTexture class]] || texture.device != self.device)))
        [self fail:@"invalid Direct compute texture binding"];
    else
        _textures[index] = (NAMDirectTexture*)texture;
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)min lodMaxClamp:(float)max atIndex:(NSUInteger)index
{
    try {
        verifyObject((NAMDirectObject*)sampler, [NAMDirectSampler class], self.device);
        auto& slot = _samplers.at(index);
        if (sampler)
            slot = computeSampler(((NAMDirectSampler*)sampler).descriptor, min, max);
        else
            slot.reset();
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    [self setSamplerState:sampler lodMinClamp:0 lodMaxClamp:0 atIndex:index];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (index >= _threadgroup.size())
        [self fail:@"invalid Direct threadgroup-memory slot"];
    else
        _threadgroup[index] = length;
}
- (void)record:(MTLSize)size local:(MTLSize)local threads:(BOOL)threads indirect:(id<MTLBuffer>)indirect offset:(NSUInteger)offset
{
    if (self.ended || self.commandBuffer.error)
        return;
    try {
        if (!_pipeline)
            throw std::invalid_argument("Direct dispatch has no pipeline");
        if (!indirect && (!size.width || !size.height || !size.depth))
            return;
        auto& engine = *gDirectDeviceState->backend->compute;
        native::Engine::Batch::Dispatch dispatch;
        dispatch.pipeline = [_pipeline variant:nativeSize(local)];
        dispatch.groups = nativeSize(size);
        dispatch.threads = threads;
        dispatch.indirect_offset = offset;
        if (indirect) {
            verifyObject((NAMDirectObject*)indirect, [NAMDirectBuffer class], self.device);
            const auto view = [(NAMDirectBuffer*)indirect viewAt:offset length:3 * sizeof(uint32_t)];
            dispatch.indirect = view.buffer.compute_binding(engine, true);
            dispatch.indirect_offset = view.offset;
        }
        for (unsigned i = 0; i < _buffers.size(); ++i) {
            const auto& slot = _buffers[i];
            if (_threadgroup[i])
                dispatch.threadgroup.push_back({i, _threadgroup[i]});
            if (!(dispatch.pipeline.buffer_mask() & (1u << i)))
                continue;
            native::Buffer buffer;
            size_t offset = slot.offset, length = 0;
            if (slot.bytes) {
                buffer = engine.allocate(slot.bytes.length);
                std::memcpy(buffer.contents().data(), slot.bytes.bytes, slot.bytes.length);
                length = offset < buffer.size() ? buffer.size() - offset : 0;
            } else if (slot.buffer) {
                const auto view = [slot.buffer viewAt:offset length:0];
                buffer = view.buffer.compute_binding(engine);
                offset = view.offset;
                length = view.length;
            }
            if (!buffer || !length)
                throw std::invalid_argument("missing or out-of-range Direct compute buffer");
            dispatch.bindings.push_back({i, std::move(buffer), offset, length});
        }
        for (unsigned i = 0; i < _textures.size(); ++i) {
            if (dispatch.pipeline.uses_texture(i) && _textures[i])
                dispatch.textures.push_back({i, [_textures[i] computeTexture:engine]});
        }
        for (unsigned i = 0; i < _samplers.size(); ++i) {
            if (dispatch.pipeline.uses_sampler(i) && _samplers[i])
                dispatch.samplers.push_back({i, *_samplers[i]});
        }
        engine.validate(dispatch);
        _batch.dispatches.push_back(std::move(dispatch));
    } catch (const std::exception& error) {
        NSString* message = @(error.what());
        if ([message containsString:@"AddressSpace("])
            message = [message stringByAppendingString:
                @". Supported AIR pointer spaces: Thread Device Constant Threadgroup ThreadgroupImageblock ObjectData MeshOutput Generic (private provenance)."];
        [self fail:message];
    }
}
- (void)dispatchThreadgroups:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    [self record:size local:local threads:NO indirect:nil offset:0];
}
- (void)dispatchThreads:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    [self record:size local:local threads:YES indirect:nil offset:0];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
                          threadsPerThreadgroup:(MTLSize)local
{
    [self record:MTLSizeMake(1, 1, 1) local:local threads:NO indirect:indirect offset:offset];
}
- (void)endEncoding
{
    if (![self finish])
        return;
    auto batch = std::make_shared<native::Engine::Batch>(std::move(_batch));
    [self.commandBuffer endEncoder:^{
        auto& engine = *gDirectDeviceState->backend->compute;
        if (batch->dispatches.empty())
            return;
        try {
            if (!engine.wait(engine.submit(*batch)))
                throw std::runtime_error("Direct compute fence timed out");
        } catch (...) {
            gDirectDeviceState->lost = engine.has_unretired_work();
            if (gDirectDeviceState->lost)
                gDirectDeviceState->backend->transport->abandon();
            throw;
        }
    }];
}
@end
