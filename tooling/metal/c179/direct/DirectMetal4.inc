/* SPDX-License-Identifier: MIT */
// Metal 4's command objects on Direct's one path to the GPU.
//
// A Metal 4 command buffer is a list of what the app encoded, and nothing else: it exists before a queue
// is known, is committed together with others, and a render pass may start in one of them and end in the
// next. So encoding only records (Direct4Recording), and a commit replays the recordings of its command
// buffers, in order, into ONE NAMDirectCommandBuffer of an inner Metal 3 queue. From there on a commit
// is a Metal 3 commit: one owner of the resources until the GPU is done, one hazard tracking, one worker,
// one completion, and therefore one feedback.
//
//  - A recording holds the objects it names until its commit has replayed it; the command buffer it was
//    replayed into holds them until the GPU is done with them. So a command allocator may be reset, and a
//    command buffer begun again, as soon as Metal 4 allows either.
//  - An error in a recording, or in how a commit puts recordings together, fails that commit: nothing of
//    it runs, its feedback carries the error in its turn, and the next commit is not affected: what the queue
//    was told to wait for before the failed one holds for the next.
//  - An argument table is read at the draw or dispatch, as Metal 4 has it: the addresses and resource IDs that
//    are not what the encoder has bound already are looked up among the living objects there
//    (DirectObjectAddresses, DirectObjectIDs in DirectMetal.inc) and recorded as the Metal 3 bindings they are.
//    What names no living object binds nothing and is counted.
//  - Metal 4 tracks no hazards between commands. Direct's command buffer does, for every access it sees,
//    and members of the residency sets count as accessed; a queue barrier states the rest.

API_AVAILABLE_BEGIN(macos(26.0))

#include "DirectMetal4Tensor.inc"
#include "DirectMetal4TensorBlit.inc"

namespace {

struct Direct4Replay;
static bool direct4HeapIndex(NAMDirectObject* owner, id<MTL4CounterHeap> heap, NSUInteger index);

struct Direct4Op {
    void (*run)(Direct4Op*, Direct4Replay&);
    Direct4Op* next = nullptr;
};
template <class Fn>
struct Direct4Call : Direct4Op {
    Fn fn;
    explicit Direct4Call(Fn&& call) : Direct4Op{[](Direct4Op* op, Direct4Replay& replay) {
        static_cast<Direct4Call*>(op)->fn(replay);
    }}, fn(std::move(call)) {}
};

// One slot of an argument table that a draw or dispatch found changed: what it names now, looked up and held.
struct Direct4Binding {
    enum class Kind : uint8_t { buffer, texture, sampler };
    Kind kind;
    uint8_t index;
    id object = nil;   // nil: nothing
    NSUInteger offset = 0, stride = MTLAttributeStrideStatic;
    NAMDirectTable* table = nil;   // the function table whose storage `object` is
};

struct Direct4Sample {
    NAMDirectCounterHeap* heap;
    NSUInteger index;
    DirectSamplePoint point;
};

// One encoder of a recording, or what stands between two.
struct Direct4Part {
    enum class Kind : uint8_t { compute, render, timestamp, resolve, event };
    Kind kind;
    Direct4Op* first = nullptr;
    Direct4Op* last = nullptr;
    MTLRenderPassDescriptor* pass = nil;
    MTL4RenderEncoderOptions options = MTL4RenderEncoderOptionNone;
    std::vector<Direct4Sample> samples;
    std::vector<id<MTLFence>> waits, updates;
    bool consumes = false;   // waits for the queue's earlier work (barrierAfterQueueStages:)
    bool produces = false;   // the queue's later work waits for it (barrierAfterStages:)
    NSString* label = nil;
    // A counter resolve.
    NAMDirectBuffer* destination = nil;
    NSUInteger offset = 0;
    NSRange range{};
};

struct Direct4Recording {
    piano::direct::DirectCommandArena arena;
    std::deque<Direct4Part> parts;   // an encoder keeps a pointer to its own
    std::vector<id<MTLResidencySet>> residency;
    id<MTLLogState> logState = nil;
    NSString* error = nil;

    void fail(NSString* reason)
    {
        if (!error)
            error = reason;
    }
};

template <class Fn>
static void direct4Record(Direct4Recording& recording, Direct4Part& part, Fn&& fn)
{
    Direct4Op* op = recording.arena.make<Direct4Call<std::decay_t<Fn>>>(std::forward<Fn>(fn));
    (part.last ? part.last->next : part.first) = op;
    part.last = op;
}

static NSString* direct4Message(const char* format, ...) __attribute__((format(printf, 1, 2)));
static NSString* direct4Message(const char* format, ...)
{
    char text[320];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    return @(text);
}

static id direct4Refuse(NSError** error, NSString* reason, NSString* domain)
{
    piano::direct::record_failure(piano::direct::FailureReason::selector_fallthrough, reason.UTF8String);
    if (error)
        *error = directError(reason, domain);
    return nil;
}

} // namespace

#pragma mark - Argument tables

@interface NAMDirect4ArgumentTable : NAMDirectObject <MTL4ArgumentTable> {
@public
    struct Direct4Address {
        uint64_t value = 0;
        NSUInteger stride = MTLAttributeStrideStatic;
        bool resource = false;   // a resource ID, not an address
        bool operator==(const Direct4Address&) const = default;
    };
    std::vector<Direct4Address> _buffers;
    std::vector<uint64_t> _textures, _samplers;
    uint64_t _version;   // of its contents, unlike any other table's
}
- (instancetype)initWithDescriptor:(MTL4ArgumentTableDescriptor*)descriptor device:(id<MTLDevice>)device;
@end

static uint64_t direct4NextVersion()
{
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

@implementation NAMDirect4ArgumentTable {
    bool _strides;
}
- (instancetype)initWithDescriptor:(MTL4ArgumentTableDescriptor*)descriptor device:(id<MTLDevice>)device
{
    if ((self = [super init])) {
        self.device = device;
        self.label = descriptor.label;
        _buffers.resize(descriptor.maxBufferBindCount);
        _textures.resize(descriptor.maxTextureBindCount);
        _samplers.resize(descriptor.maxSamplerStateBindCount);
        _strides = descriptor.supportAttributeStrides;
        _version = direct4NextVersion();
    }
    return self;
}
- (void)set:(std::vector<uint64_t>&)slots index:(NSUInteger)index value:(uint64_t)value __attribute__((objc_direct))
{
    if (index >= slots.size()) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_texture_unbindable,
                                      "op=argumentTable cause=index_out_of_bounds");
        return;
    }
    if (std::exchange(slots[index], value) != value)
        _version = direct4NextVersion();
}
- (void)setBuffer:(Direct4Address)value index:(NSUInteger)index __attribute__((objc_direct))
{
    if (index >= _buffers.size()) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_buffer_unbindable,
                                      "op=argumentTable cause=index_out_of_bounds");
        return;
    }
    auto& slot = _buffers[index];
    if (slot == value)
        return;
    slot = value;
    _version = direct4NextVersion();
}
- (void)setAddress:(MTLGPUAddress)address atIndex:(NSUInteger)index
{
    [self setBuffer:{address, MTLAttributeStrideStatic, false} index:index];
}
- (void)setAddress:(MTLGPUAddress)address attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (!_strides) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_buffer_unbindable,
                                      "op=argumentTable cause=table_without_attribute_strides");
        return;
    }
    [self setBuffer:{address, stride, false} index:index];
}
- (void)setResource:(MTLResourceID)resource atBufferIndex:(NSUInteger)index
{
    [self setBuffer:{resource._impl, MTLAttributeStrideStatic, true} index:index];
}
- (void)setTexture:(MTLResourceID)resource atIndex:(NSUInteger)index
{
    [self set:_textures index:index value:resource._impl];
}
- (void)setSamplerState:(MTLResourceID)resource atIndex:(NSUInteger)index
{
    [self set:_samplers index:index value:resource._impl];
}
@end

namespace {

static void direct4Unbound(piano::direct::FailureReason reason, const char* kind, size_t index, uint64_t value)
{
    char detail[160];
    std::snprintf(detail, sizeof(detail), "op=argumentTable kind=%s index=%zu value=0x%llx cause=no_living_object",
                  kind, index, (unsigned long long)value);
    piano::direct::record_failure(reason, detail);
}

// The living buffer that contains `address`, and where in it.
static NAMDirectBuffer* direct4Buffer(uint64_t address, NSUInteger& offset)
{
    NAMDirectBuffer* buffer = address ? directObjectAddresses().find(address) : nil;
    offset = buffer ? NSUInteger(address - buffer.gpuAddress) : 0;
    return buffer;
}

// What one stage of an encoder has bound, in the names of the table. What the recording has bound it holds, so a
// name stays its object's; a name without an object is not bound and is looked up again at the next change.
struct Direct4Stage {
    std::array<Direct4Address, native::buffer_slots> buffers{};
    std::array<uint64_t, native::texture_slots> textures{};
    std::array<uint64_t, native::sampler_slots> samplers{};
    uint64_t version = 0;   // of the table it was read from; 0: no table

    // Gives `bind` each slot of `table` that is not bound yet.
    template <class Fn>
    void change(NAMDirect4ArgumentTable* table, Fn&& bind)
    {
        using piano::direct::FailureReason;
        using Kind = Direct4Binding::Kind;
        const uint64_t next = table ? table->_version : 0;
        if (std::exchange(version, next) == next)
            return;
        for (size_t i = 0; i < buffers.size(); ++i) {
            auto wanted = table && i < table->_buffers.size() ? table->_buffers[i] : Direct4Address{};
            if (!wanted.value)
                wanted = {};
            if (wanted == buffers[i])
                continue;
            Direct4Binding binding{.kind = Kind::buffer, .index = uint8_t(i), .stride = wanted.stride};
            if (wanted.resource) {
                if (id object = directObjectIDs().find(wanted.value); [object isKindOfClass:NAMDirectTable.class]) {
                    binding.table = object;
                    binding.object = binding.table.storage;
                }
            } else {
                binding.object = direct4Buffer(wanted.value, binding.offset);
            }
            if (wanted.value && !binding.object) {
                direct4Unbound(FailureReason::dispatch_buffer_unbindable, wanted.resource ? "resource" : "address", i, wanted.value);
                wanted = {};
                binding.stride = MTLAttributeStrideStatic;
            }
            if (std::exchange(buffers[i], wanted) != wanted)
                bind(std::move(binding));
        }
        const auto named = [&](auto& bound, const std::vector<uint64_t>* slots, Kind kind, Class type, FailureReason reason, const char* name) {
            for (size_t i = 0; i < bound.size(); ++i) {
                uint64_t wanted = slots && i < slots->size() ? (*slots)[i] : 0;
                if (wanted == bound[i])
                    continue;
                Direct4Binding binding{.kind = kind, .index = uint8_t(i)};
                if (id object = wanted ? directObjectIDs().find(wanted) : nil; [object isKindOfClass:type]) {
                    binding.object = object;
                } else if (wanted) {
                    direct4Unbound(reason, name, i, wanted);
                    wanted = 0;
                }
                if (std::exchange(bound[i], wanted) != wanted)
                    bind(std::move(binding));
            }
        };
        named(textures, table ? &table->_textures : nullptr, Kind::texture, NAMDirectTexture.class,
              FailureReason::dispatch_texture_unbindable, "texture");
        named(samplers, table ? &table->_samplers : nullptr, Kind::sampler, NAMDirectSampler.class,
              FailureReason::dispatch_sampler_unbindable, "sampler");
    }
};

#pragma mark - Replay

struct Direct4Member {
    id object;
    MTLResourceUsage usage;
    bool heap;
};

// What the encoder being replayed has bound for one stage: the bindings as they are in the recording.
struct Direct4Bound {
    std::array<const Direct4Binding*, native::buffer_slots> buffers{};
    std::array<const Direct4Binding*, native::texture_slots> textures{};
    std::array<const Direct4Binding*, native::sampler_slots> samplers{};

    void keep(const Direct4Binding& binding)
    {
        const auto* bound = binding.object ? &binding : nullptr;
        switch (binding.kind) {
        case Direct4Binding::Kind::buffer: buffers[binding.index] = bound; break;
        case Direct4Binding::Kind::texture: textures[binding.index] = bound; break;
        case Direct4Binding::Kind::sampler: samplers[binding.index] = bound; break;
        }
    }
    template <class Fn>
    void each(Fn&& fn) const
    {
        for (const auto* binding : buffers)
            if (binding)
                fn(*binding);
        for (const auto* binding : textures)
            if (binding)
                fn(*binding);
        for (const auto* binding : samplers)
            if (binding)
                fn(*binding);
    }
};

// Order between the queue's encoders that the commits so far have asked for.
struct Direct4QueueOrder {
    bool compute = false, render = false;   // the next such encoder waits for all earlier work
    void produce() { compute = render = true; }
};

static id<MTLRenderPipelineState> direct4PassPipeline(id<MTLRenderPipelineState> pipeline, MTLPixelFormat depth, MTLPixelFormat stencil);

// Puts the recordings of one commit into its command buffer.
struct Direct4Replay {
    __unsafe_unretained NAMDirectCommandBuffer* work;
    Direct4QueueOrder& order;
    std::vector<Direct4Member> members;

    // The open Metal 3 encoder. A Metal 4 compute encoder is a sequence of Metal 3 compute and blit ones.
    NAMDirectComputeEncoder* compute = nil;
    NAMDirectBlitEncoder* blit = nil;
    NAMDirectRenderEncoder* render = nil;
    Direct4Part* part = nullptr;
    bool waited = false;        // the part's waits are on an encoder
    bool barrier = false;       // the next compute encoder waits for the work before it

    id<MTLComputePipelineState> kernel = nil;
    std::array<NSUInteger, native::buffer_slots> threadgroup{};
    MTLSize imageblock{};
    std::array<Direct4Bound, 2> bound{};

    MTLRenderPassDescriptor* pass = nil;   // of the open render pass's first part
    bool split = false;
    MTLPixelFormat depth = MTLPixelFormatInvalid, stencil = MTLPixelFormatInvalid;
    MTLSize extent{};

    Direct4Replay(NAMDirectCommandBuffer* commands, Direct4QueueOrder& queueOrder) : work(commands), order(queueOrder) {}

    void fail(NSString* reason) { [work fail:reason]; }
    void fail(const char* reason) { [work fail:@(reason)]; }

    // What the shaders can reach through memory. A texture or buffer whose ID or address nobody has asked for yet cannot
    // be named there; its usage does not matter (some apps sample what they made as a render target only).
    void addMembers(NSSet<id<MTLResidencySet>>* sets, NSHashTable* seen, NSHashTable* drawables)
    {
        for (id<MTLResidencySet> set in sets)
            for (id object in set.allAllocations) {
                if ([seen containsObject:object])
                    continue;
                [seen addObject:object];
                if ([object device] != work->_device)
                    continue;
                if ([object conformsToProtocol:@protocol(MTLHeap)]) {
                    members.push_back({object, MTLResourceUsageRead | MTLResourceUsageWrite, true});
                } else if ([object isKindOfClass:NAMDirectTexture.class]) {
                    auto* texture = (NAMDirectTexture*)object;
                    const MTLTextureUsage usage = texture.usage;
                    if (![texture directNamed])
                        continue;
                    // A layer's residency set has all its drawables: only the ones the app took are in use, or
                    // the layer would never get one back while the queue is busy.
                    if (texture.isDrawable && ![drawables containsObject:texture])
                        continue;
                    const bool writes = !usage || usage & (MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic);
                    members.push_back({object, writes ? MTLResourceUsageRead | MTLResourceUsageWrite : MTLResourceUsageRead, false});
                } else if ([object isKindOfClass:NAMDirectTensor.class]) {
                    auto* tensor = (NAMDirectTensor*)object;
                    members.push_back({tensor->_storage, MTLResourceUsageRead | MTLResourceUsageWrite, false});
                    if (tensor->_scales)
                        members.push_back({tensor->_scales->_storage, MTLResourceUsageRead | MTLResourceUsageWrite, false});
                } else if ([object isKindOfClass:NAMDirectResource.class] &&
                           (![object isKindOfClass:NAMDirectBuffer.class] || [(NAMDirectBuffer*)object directNamed])) {
                    members.push_back({object, MTLResourceUsageRead | MTLResourceUsageWrite, false});
                }
            }
    }

    // --- compute encoders
    void open(NAMDirectEncoder* encoder)
    {
        if (part->label)
            encoder.label = part->label;
        if (!std::exchange(waited, true))
            for (id<MTLFence> fence : part->waits)
                [encoder recordWaitForFence:fence];
    }
    void close()
    {
        if (compute)
            [compute endEncoding];
        if (blit)
            [blit endEncoding];
        compute = nil;
        blit = nil;
    }
    NAMDirectComputeEncoder* kernels()
    {
        if (compute)
            return compute;
        close();
        compute = (NAMDirectComputeEncoder*)[work computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        if (!compute)
            return nil;
        open(compute);
        if (std::exchange(barrier, false) | std::exchange(order.compute, false))
            [compute barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageAll];
        for (const auto& member : members) {
            if (member.heap)
                [compute useHeap:member.object];
            else
                [compute useResource:member.object usage:member.usage];
        }
        if (kernel)
            [compute setComputePipelineState:kernel];
        for (size_t i = 0; i < threadgroup.size(); ++i)
            if (threadgroup[i])
                [compute setThreadgroupMemoryLength:threadgroup[i] atIndex:i];
        if (imageblock.width)
            [compute setImageblockWidth:imageblock.width height:imageblock.height];
        bound[0].each([&](const Direct4Binding& binding) { bindKernel(binding); });
        return compute;
    }
    NAMDirectBlitEncoder* copies()
    {
        if (blit)
            return blit;
        close();
        blit = (NAMDirectBlitEncoder*)[work blitCommandEncoder];
        if (blit)
            open(blit);
        return blit;
    }
    void bindKernel(const Direct4Binding& binding)
    {
        __unsafe_unretained NAMDirectComputeEncoder* encoder = compute;
        switch (binding.kind) {
        case Direct4Binding::Kind::buffer:
            // A shared table can specify a vertex fetch stride. Kernel arguments
            // use the address alone. bindStage still passes the stride to vertex.
            [encoder setBuffer:binding.object offset:binding.offset atIndex:binding.index];
            break;
        case Direct4Binding::Kind::texture: [encoder setTexture:binding.object atIndex:binding.index]; break;
        case Direct4Binding::Kind::sampler: [encoder setSamplerState:binding.object atIndex:binding.index]; break;
        }
    }
    void encoderBarrier()
    {
        if (render)
            [render memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                               afterStages:MTLRenderStageVertex | MTLRenderStageFragment
                              beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
        else if (compute)
            [compute memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
        else
            barrier = true;
    }
    void stamp(NAMDirectCounterHeap* heap, NSUInteger index)
    {
        // An encoder without work of its own, sampled when the work before it is done.
        close();
        auto* encoder = (NAMDirectBlitEncoder*)[work blitCommandEncoder];
        if (!encoder)
            return;
        auto sampling = std::make_shared<DirectPassSampling>();
        sampling->targets.push_back({(NAMDirectSamples*)(NAMDirectCounterStorage*)heap, index, DirectSamplePoint::end});
        [work beginPassSampling:std::move(sampling)];
        [encoder endEncoding];
    }
    void computePart()
    {
        kernel = nil;
        threadgroup = {};
        imageblock = {};
        bound[0] = {};
        for (Direct4Op* op = part->first; op; op = op->next)
            op->run(op, *this);
        if (!compute && !blit && (!part->updates.empty() || !waited && !part->waits.empty()))
            kernels();   // fences without work
        if (__unsafe_unretained NAMDirectEncoder* encoder = compute ? (NAMDirectEncoder*)compute : blit)
            for (id<MTLFence> fence : part->updates)
                [encoder recordUpdateFence:fence];
        close();
        barrier = false;
    }

    // --- render passes
    static bool samePlace(MTLRenderPassAttachmentDescriptor* a, MTLRenderPassAttachmentDescriptor* b)
    {
        return a.texture == b.texture && a.level == b.level && a.slice == b.slice && a.depthPlane == b.depthPlane &&
               a.resolveTexture == b.resolveTexture && a.resolveLevel == b.resolveLevel && a.resolveSlice == b.resolveSlice &&
               a.resolveDepthPlane == b.resolveDepthPlane;
    }
    static bool samePass(MTLRenderPassDescriptor* a, MTLRenderPassDescriptor* b)
    {
        for (NSUInteger i = 0; i < 8; ++i)
            if (!samePlace(a.colorAttachments[i], b.colorAttachments[i]))
                return false;
        return samePlace(a.depthAttachment, b.depthAttachment) && samePlace(a.stencilAttachment, b.stencilAttachment) &&
               a.renderTargetArrayLength == b.renderTargetArrayLength && a.renderTargetWidth == b.renderTargetWidth &&
               a.renderTargetHeight == b.renderTargetHeight && a.visibilityResultBuffer == b.visibilityResultBuffer;
    }
    template <class Fn>
    static void eachAttachment(MTLRenderPassDescriptor* descriptor, Fn&& fn)
    {
        for (NSUInteger i = 0; i < 8; ++i)
            if (descriptor.colorAttachments[i].texture)
                fn(descriptor.colorAttachments[i]);
        if (descriptor.depthAttachment.texture)
            fn(descriptor.depthAttachment);
        if (descriptor.stencilAttachment.texture)
            fn(descriptor.stencilAttachment);
    }
    // `samples`: of every part of the pass; `waits`: one of them waits for the queue's earlier work.
    void beginPass(const std::vector<Direct4Sample>& samples, bool waits)
    {
        pass = part->pass;
        split = part->options & MTL4RenderEncoderOptionSuspending;
        MTLRenderPassDescriptor* descriptor = pass;
        const bool stages = std::ranges::any_of(samples, [](const auto& sample) { return sample.point == DirectSamplePoint::vertexEnd; });
        if (split || stages)
            descriptor = [pass copy];
        if (split)   // the last part has the pass's store actions
            eachAttachment(descriptor, [](MTLRenderPassAttachmentDescriptor* a) { a.storeAction = MTLStoreActionUnknown; });
        if (stages) {
            // Asks the engine to stamp where the vertex work ends; the samples themselves go to the heap below.
            descriptor.sampleBufferAttachments[0].sampleBuffer =
                (id<MTLCounterSampleBuffer>)newDirectCounterStorage(NAMDirectSamples.class, work->_device, 1, nil);
            descriptor.sampleBufferAttachments[0].startOfVertexSampleIndex = MTLCounterDontSample;
            descriptor.sampleBufferAttachments[0].endOfVertexSampleIndex = 0;
            descriptor.sampleBufferAttachments[0].startOfFragmentSampleIndex = MTLCounterDontSample;
            descriptor.sampleBufferAttachments[0].endOfFragmentSampleIndex = MTLCounterDontSample;
        }
        depth = pass.depthAttachment.texture.pixelFormat;
        stencil = pass.stencilAttachment.texture.pixelFormat;
        extent = MTLSizeMake(pass.renderTargetWidth, pass.renderTargetHeight, 1);
        if (!extent.width || !extent.height)
            eachAttachment(pass, [&](MTLRenderPassAttachmentDescriptor* a) {
                extent = MTLSizeMake(std::max<NSUInteger>(1, a.texture.width >> a.level),
                                     std::max<NSUInteger>(1, a.texture.height >> a.level), 1);
            });
        render = (NAMDirectRenderEncoder*)[work renderCommandEncoderWithDescriptor:descriptor];
        if (!render)
            return;
        // The pass before this one goes to the GPU first (DirectRenderLink::readsAttachment).
        render->readsAttachment |= std::exchange(order.render, false) || waits;
        if (!samples.empty()) {
            auto sampling = std::make_shared<DirectPassSampling>();
            for (const auto& sample : samples)
                sampling->targets.push_back({(NAMDirectSamples*)(NAMDirectCounterStorage*)sample.heap, sample.index, sample.point});
            [work beginPassSampling:std::move(sampling)];
        }
        for (const auto& member : members) {
            if (member.heap) {
                [render useHeap:member.object stages:MTLRenderStageVertex | MTLRenderStageFragment];
                continue;
            }
            bool attached = false;
            eachAttachment(pass, [&](MTLRenderPassAttachmentDescriptor* a) {
                attached |= a.texture == member.object || a.resolveTexture == member.object;
            });
            if (!attached)
                [render useResource:member.object usage:member.usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
        }
        bound = {};
    }
    // A Metal 4 render encoder starts with Metal's defaults, also when it goes on with a pass.
    void resetPass()
    {
        [render setViewport:MTLViewport{0, 0, double(extent.width), double(extent.height), 0, 1}];
        [render setScissorRect:MTLScissorRect{0, 0, extent.width, extent.height}];
        [render setCullMode:MTLCullModeNone];
        [render setFrontFacingWinding:MTLWindingClockwise];
        [render setTriangleFillMode:MTLTriangleFillModeFill];
        [render setDepthClipMode:MTLDepthClipModeClip];
        [render setDepthBias:0 slopeScale:0 clamp:0];
        [render setBlendColorRed:0 green:0 blue:0 alpha:0];
        [render setDepthStencilState:nil];
        [render setStencilReferenceValue:0];
        [render setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [render setVertexAmplificationCount:1 viewMappings:nil];
        for (unsigned stage = 0; stage < 2; ++stage)
            std::exchange(bound[stage], {}).each([&](const Direct4Binding& binding) {
                bindStage(stage, {.kind = binding.kind, .index = binding.index});
            });
    }
    void bindStage(unsigned stage, const Direct4Binding& binding)
    {
        __unsafe_unretained NAMDirectRenderEncoder* encoder = render;
        const NSUInteger i = binding.index;
        switch (binding.kind) {
        case Direct4Binding::Kind::buffer:
            if (stage)
                [encoder setFragmentBuffer:binding.object offset:binding.offset atIndex:i];
            else
                [encoder setVertexBuffer:binding.object offset:binding.offset attributeStride:binding.stride atIndex:i];
            break;
        case Direct4Binding::Kind::texture:
            stage ? [encoder setFragmentTexture:binding.object atIndex:i] : [encoder setVertexTexture:binding.object atIndex:i];
            break;
        case Direct4Binding::Kind::sampler:
            stage ? [encoder setFragmentSamplerState:binding.object atIndex:i] : [encoder setVertexSamplerState:binding.object atIndex:i];
            break;
        }
    }
    void setPipeline(id<MTLRenderPipelineState> pipeline)
    {
        try {
            [render setRenderPipelineState:direct4PassPipeline(pipeline, depth, stencil)];
        } catch (const std::exception& error) {
            fail(error.what());
        }
    }
    void renderPart(const std::vector<Direct4Sample>& samples, bool waits)
    {
        const bool resumes = part->options & MTL4RenderEncoderOptionResuming;
        const bool suspends = part->options & MTL4RenderEncoderOptionSuspending;
        if (resumes != bool(render))
            return fail(resumes ? "Metal 4 render encoder resumes a pass that is not suspended"
                                : "Metal 4 render pass is suspended and the next encoder does not resume it");
        if (!resumes)
            beginPass(samples, waits);
        else if (!samePass(pass, part->pass))
            return fail("Metal 4 render encoder resumes a pass with other attachments");
        if (!render)
            return;   // the command buffer has the reason
        if (part->label)
            render.label = part->label;
        if (resumes)
            resetPass();
        for (id<MTLFence> fence : part->waits)
            [render recordWaitForFence:fence];
        if (resumes && !suspends) {
            const auto stores = [](MTLRenderPassAttachmentDescriptor* a) { return a.texture && a.storeAction != MTLStoreActionUnknown; };
            for (NSUInteger i = 0; i < 8; ++i)
                if (auto* a = part->pass.colorAttachments[i]; stores(a))
                    [render setColorStoreAction:a.storeAction atIndex:i];
            if (stores(part->pass.depthAttachment))
                [render setDepthStoreAction:part->pass.depthAttachment.storeAction];
            if (stores(part->pass.stencilAttachment))
                [render setStencilStoreAction:part->pass.stencilAttachment.storeAction];
        }
        for (Direct4Op* op = part->first; op; op = op->next)
            op->run(op, *this);
        for (id<MTLFence> fence : part->updates)
            [render recordUpdateFence:fence];
        if (suspends)
            return;
        [render endEncoding];
        render = nil;
    }

    void resolvePart()
    {
        auto* encoder = (NAMDirectBlitEncoder*)[work blitCommandEncoder];
        if (!encoder)
            return;
        open(encoder);
        NAMDirectCounterHeap* heap = part->samples.front().heap;
        NAMDirectBuffer* destination = part->destination;
        const NSRange range = part->range;
        const auto bytes = range.length * sizeof(MTL4TimestampHeapEntry);
        const auto view = [destination viewAt:part->offset length:bytes];
        [work holdReference:heap];
        [work holdReference:destination];
        [work trackRange:[destination directRange].region(part->offset, bytes) write:true];
        [work recordEncoderTask:^{
            // The CPU writes; earlier GPU work may still use the destination.
            render::unwrap(gDirectDeviceState->backend->render).drain();
            NSData* values = resolveSamples(heap, range);
            if (values.length != bytes)
                throw std::runtime_error("Direct counter heap resolve failed");
            std::memcpy(view.buffer.contents().data() + view.offset, values.bytes, bytes);
        } afterCompute:nullptr uploads:nullptr blits:nullptr];
        for (id<MTLFence> fence : part->updates)
            [encoder recordUpdateFence:fence];
        [encoder endEncoding];
    }

    void run(std::span<const std::shared_ptr<Direct4Recording>> recordings)
    {
        std::vector<Direct4Part*> parts;
        for (const auto& recording : recordings)
            for (auto& entry : recording->parts)
                parts.push_back(&entry);
        for (size_t i = 0; i < parts.size() && !work.error; ++i) {
            part = parts[i];
            waited = false;
            const bool renders = part->kind == Direct4Part::Kind::render;
            if (render && !renders)
                return fail("Metal 4 render pass is suspended and the next encoder does not resume it");
            switch (part->kind) {
            case Direct4Part::Kind::compute:
                order.compute |= part->consumes;
                computePart();
                break;
            case Direct4Part::Kind::timestamp: stamp(part->samples.front().heap, part->samples.front().index); break;
            case Direct4Part::Kind::resolve: resolvePart(); break;
            case Direct4Part::Kind::event: part->first->run(part->first, *this); break;
            case Direct4Part::Kind::render: {
                std::vector<Direct4Sample> samples;
                bool waits = false;
                for (size_t j = i; !render && j < parts.size() && parts[j]->kind == Direct4Part::Kind::render; ++j) {
                    waits |= parts[j]->consumes;
                    samples.insert(samples.end(), parts[j]->samples.begin(), parts[j]->samples.end());
                    if (!(parts[j]->options & MTL4RenderEncoderOptionSuspending))
                        break;
                }
                renderPart(samples, waits);
                break;
            }
            }
            if (part->produces)
                order.produce();
        }
        if (render && !work.error)
            fail("Metal 4 commit ends with a suspended render pass");
    }
};

} // namespace

#pragma mark - Command buffers

@class NAMDirect4Allocator;

@interface NAMDirect4CommandBuffer : NAMDirectObject <MTL4CommandBuffer> {
@public
    std::shared_ptr<Direct4Recording> _recording;
    bool _open;        // between beginCommandBuffer and endCommandBuffer
    bool _encoding;    // one of its encoders has not ended
}
- (std::shared_ptr<Direct4Recording>)takeRecording __attribute__((objc_direct));
@end

@interface NAMDirect4Allocator : NAMDirectObject <MTL4CommandAllocator> {
@public
    std::atomic<uint64_t> _bytes;
    std::atomic<bool> _used;   // by the command buffer that has begun with it and not ended
}
@end
@implementation NAMDirect4Allocator
- (uint64_t)allocatedSize { return _bytes.load(std::memory_order_relaxed); }
// The recordings own their memory and return it when their commit is done, whichever comes first.
- (void)reset
{
    if (_used.load(std::memory_order_relaxed))
        piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed,
                                      "op=commandAllocator.reset cause=command_buffer_still_open");
    _bytes.store(0, std::memory_order_relaxed);
}
@end

@interface NAMDirect4Encoder : NAMDirectObject <MTL4CommandEncoder> {
@public
    NAMDirect4CommandBuffer* _buffer;
    std::shared_ptr<Direct4Recording> _recording;   // and its part of it, until it ends
    Direct4Part* _part;
}
- (instancetype)initWithBuffer:(NAMDirect4CommandBuffer*)buffer kind:(Direct4Part::Kind)kind;
- (bool)live __attribute__((objc_direct));
- (bool)records __attribute__((objc_direct));
- (void)fail:(NSString*)reason;
- (bool)address:(MTLGPUAddress)address length:(uint64_t)length name:(const char*)name
           into:(NAMDirectBuffer* __strong*)buffer offset:(NSUInteger*)offset __attribute__((objc_direct));
@end

@implementation NAMDirect4Encoder
- (instancetype)initWithBuffer:(NAMDirect4CommandBuffer*)buffer kind:(Direct4Part::Kind)kind
{
    if ((self = [super init])) {
        self.device = buffer.device;
        _buffer = buffer;
        _recording = buffer->_recording;
        _part = &_recording->parts.emplace_back(Direct4Part{.kind = kind});
        buffer->_encoding = true;
    }
    return self;
}
- (id<MTL4CommandBuffer>)commandBuffer { return _buffer; }
// Until it ends, or its command buffer does without it: from then on the recording may be on its way.
- (bool)live { return _part && _buffer->_open && _buffer->_recording == _recording; }
- (void)fail:(NSString*)reason
{
    if ([self live])
        _recording->fail(reason);
    else
        piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed, reason.UTF8String);
}
- (bool)records
{
    const bool live = [self live];
    if (!live)
        [self fail:@"Metal 4 encoder already ended"];
    return live;
}
// The buffer at a GPU address with `length` bytes there.
- (bool)address:(MTLGPUAddress)address length:(uint64_t)length name:(const char*)name
           into:(NAMDirectBuffer* __strong*)buffer offset:(NSUInteger*)offset
{
    *buffer = direct4Buffer(address, *offset);
    if (*buffer && length <= (*buffer).length - *offset)
        return true;
    [self fail:direct4Message("Metal 4 %s at 0x%llx: %s", name, (unsigned long long)address,
                              *buffer ? "the record exceeds its buffer" : "no buffer has this address")];
    return false;
}
- (void)unsupported:(SEL)selector
{
    if (!directEncoderWritesResources(selector)) {
        [super unsupported:selector];
        return;
    }
    logMissingDirectSelector(self, selector);
    [self fail:direct4Message("Unsupported Metal 4 encoder operation %.200s", sel_getName(selector))];
}
- (void)setLabel:(NSString*)label
{
    [super setLabel:label];
    if ([self live])
        _part->label = [label copy];
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility
{
    if ([self records] && after && before)
        _part->consumes = true;
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility
{
    if ([self records] && after && before)
        _part->produces = true;
}
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility
{
    if ([self records] && after && before)
        direct4Record(*_recording, *_part, [](Direct4Replay& r) { r.encoderBarrier(); });
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages
{
    if ([self records])
        _part->updates.push_back(fence);
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages
{
    if ([self records])
        _part->waits.push_back(fence);
}
- (void)insertDebugSignpost:(NSString*)string {}
- (void)pushDebugGroup:(NSString*)string {}
- (void)popDebugGroup {}
- (void)endEncoding
{
    if (![self records])
        return;
    _buffer->_encoding = false;
    _part = nullptr;
    _recording.reset();
}
// The other name capture tools end an encoder by. There is no such table.
- (id)endEncodingAndRetrieveProgramAddressTable
{
    [self endEncoding];
    return nil;
}
@end

#pragma mark - Compute encoders

@interface NAMDirect4ComputeEncoder : NAMDirect4Encoder <MTL4ComputeCommandEncoder> {
    NAMDirect4ArgumentTable* _table;
    Direct4Stage _bound;
    bool _hasPipeline;
    MTLStages _stages;
}
@end

@implementation NAMDirect4ComputeEncoder
- (MTLStages)stages { return _stages; }
- (void)setArgumentTable:(id<MTL4ArgumentTable>)table
{
    if (table && ![(id)table isKindOfClass:NAMDirect4ArgumentTable.class])
        [self fail:@"foreign Metal 4 argument table"];
    else
        _table = (NAMDirect4ArgumentTable*)table;
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline
{
    if (![self records])
        return;
    _hasPipeline = pipeline != nil;
    direct4Record(*_recording, *_part, [pipeline](Direct4Replay& r) {
        r.kernel = pipeline;
        if (r.compute && pipeline)
            [r.compute setComputePipelineState:pipeline];
    });
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (![self records])
        return;
    if (index >= native::buffer_slots) {
        [self fail:@"invalid Metal 4 threadgroup memory index"];
        return;
    }
    direct4Record(*_recording, *_part, [=](Direct4Replay& r) {
        r.threadgroup[index] = length;
        if (r.compute)
            [r.compute setThreadgroupMemoryLength:length atIndex:index];
    });
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
    if ([self records])
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) {
            r.imageblock = MTLSizeMake(width, height, 1);
            if (r.compute)
                [r.compute setImageblockWidth:width height:height];
        });
}
// The table as it is now, for the dispatch about to be recorded.
- (bool)dispatches __attribute__((objc_direct))
{
    if (![self records])
        return false;
    if (!_hasPipeline) {
        [self fail:@"Metal 4 dispatch without a compute pipeline"];
        return false;
    }
    [self bindTable];
    return true;
}
- (void)bindTable __attribute__((objc_direct))
{
    _stages |= MTLStageDispatch;
    _bound.change(_table, [&](Direct4Binding binding) {
        direct4Record(*_recording, *_part, [binding = std::move(binding)](Direct4Replay& r) {
            r.bound[0].keep(binding);
            if (r.compute)
                r.bindKernel(binding);
        });
    });
}
- (void)dispatchThreads:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    if ([self dispatches])
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) { [r.kernels() dispatchThreads:size threadsPerThreadgroup:local]; });
}
- (void)dispatchThreadgroups:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    if ([self dispatches])
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) { [r.kernels() dispatchThreadgroups:size threadsPerThreadgroup:local]; });
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerThreadgroup:(MTLSize)local
{
    NAMDirectBuffer* buffer = nil;
    NSUInteger offset = 0;
    if ([self dispatches] && [self address:address length:sizeof(MTLDispatchThreadgroupsIndirectArguments)
                                      name:"indirect dispatch" into:&buffer offset:&offset])
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) {
            [r.kernels() dispatchThreadgroupsWithIndirectBuffer:buffer indirectBufferOffset:offset threadsPerThreadgroup:local];
        });
}
- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)address
{
    // The threadgroup size would be the GPU's to choose; the kernels are compiled for theirs.
    [self fail:@"Metal 4 dispatchThreadsWithIndirectBuffer: is not supported"];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range
{
    if (![self records])
        return;
    [self bindTable];
    direct4Record(*_recording, *_part, [=](Direct4Replay& r) { [r.kernels() executeCommandsInBuffer:commands withRange:range]; });
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(MTLGPUAddress)address
{
    NAMDirectBuffer* buffer = nil;
    NSUInteger offset = 0;
    if (![self records] || ![self address:address length:sizeof(MTLIndirectCommandBufferExecutionRange)
                                     name:"indirect execution range" into:&buffer offset:&offset])
        return;
    [self bindTable];
    direct4Record(*_recording, *_part, [=](Direct4Replay& r) {
        [r.kernels() executeCommandsInBuffer:commands indirectBuffer:buffer indirectBufferOffset:offset];
    });
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index
{
    if (![self records] || !direct4HeapIndex(self, heap, index))
        return;
    direct4Record(*_recording, *_part, [heap = (NAMDirectCounterHeap*)heap, index](Direct4Replay& r) { r.stamp(heap, index); });
}

// A copy of the blit encoder: recorded with its arguments, run on a Metal 3 blit encoder.
#define DIRECT4_COPY(call) \
    if ([self records]) { \
        _stages |= MTLStageBlit; \
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) { [r.copies() call]; }); \
    }
- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
{ DIRECT4_COPY(copyFromTexture:source toTexture:destination) }
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destination destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
             sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels
{ DIRECT4_COPY(copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel toTexture:destination
               destinationSlice:slice destinationLevel:level sliceCount:slices levelCount:levels) }
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)to
{ DIRECT4_COPY(copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:origin sourceSize:size
               toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:to) }
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)pitch destinationBytesPerImage:(NSUInteger)image
{ DIRECT4_COPY(copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
               toBuffer:destination destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:image) }
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)pitch destinationBytesPerImage:(NSUInteger)image
                options:(MTLBlitOption)options
{ DIRECT4_COPY(copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
               toBuffer:destination destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:image options:options) }
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)from toBuffer:(id<MTLBuffer>)destination
     destinationOffset:(NSUInteger)to size:(NSUInteger)size
{ DIRECT4_COPY(copyFromBuffer:source sourceOffset:from toBuffer:destination destinationOffset:to size:size) }
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)pitch
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{ DIRECT4_COPY(copyFromBuffer:source sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:image sourceSize:size
               toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:origin) }
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)pitch
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options
{ DIRECT4_COPY(copyFromBuffer:source sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:image sourceSize:size
               toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:origin options:options) }
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture { DIRECT4_COPY(generateMipmapsForTexture:texture) }
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{ DIRECT4_COPY(fillBuffer:buffer range:range value:value) }
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range pattern4:(uint32_t)pattern
{ DIRECT4_COPY(fillBuffer:buffer range:range pattern4:pattern) }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { DIRECT4_COPY(optimizeContentsForGPUAccess:texture) }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level
{ DIRECT4_COPY(optimizeContentsForGPUAccess:texture slice:slice level:level) }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { DIRECT4_COPY(optimizeContentsForCPUAccess:texture) }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level
{ DIRECT4_COPY(optimizeContentsForCPUAccess:texture slice:slice level:level) }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{ DIRECT4_COPY(resetCommandsInBuffer:buffer withRange:range) }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)range
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)index
{ DIRECT4_COPY(copyIndirectCommandBuffer:source sourceRange:range destination:destination destinationIndex:index) }
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{ DIRECT4_COPY(optimizeIndirectCommandBuffer:buffer withRange:range) }
- (void)copyFromTensor:(id<MTLTensor>)source sourceOrigin:(MTLTensorExtents*)from sourceDimensions:(MTLTensorExtents*)size
              toTensor:(id<MTLTensor>)destination destinationOrigin:(MTLTensorExtents*)to
 destinationDimensions:(MTLTensorExtents*)extent
{ DIRECT4_COPY(copyFromTensor:source sourceOrigin:from sourceDimensions:size toTensor:destination
               destinationOrigin:to destinationDimensions:extent) }
- (void)copyFromTensor:(id<MTLTensor>)source sourceOrigin:(MTLTensorExtents*)from sourceDimensions:(MTLTensorExtents*)size
           sourcePlane:(MTLTensorPlaneType)sourcePlane toTensor:(id<MTLTensor>)destination destinationOrigin:(MTLTensorExtents*)to
 destinationDimensions:(MTLTensorExtents*)extent destinationPlane:(MTLTensorPlaneType)plane
    API_AVAILABLE(macos(27.0))
{ DIRECT4_COPY(copyFromTensor:source sourceOrigin:from sourceDimensions:size sourcePlane:sourcePlane toTensor:destination
               destinationOrigin:to destinationDimensions:extent destinationPlane:plane) }
#undef DIRECT4_COPY

#define DIRECT4_REFUSED(what) { [self fail:@"Metal 4 " what " is not supported"]; }
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)structure descriptor:(MTL4AccelerationStructureDescriptor*)descriptor
                     scratchBuffer:(MTL4BufferRange)scratch DIRECT4_REFUSED("acceleration structure build")
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTL4AccelerationStructureDescriptor*)descriptor
                       destination:(id<MTLAccelerationStructure>)destination
                     scratchBuffer:(MTL4BufferRange)scratch DIRECT4_REFUSED("acceleration structure refit")
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTL4AccelerationStructureDescriptor*)descriptor
                       destination:(id<MTLAccelerationStructure>)destination scratchBuffer:(MTL4BufferRange)scratch
                           options:(MTLAccelerationStructureRefitOptions)options DIRECT4_REFUSED("acceleration structure refit")
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source
          toAccelerationStructure:(id<MTLAccelerationStructure>)destination DIRECT4_REFUSED("acceleration structure copy")
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure
                                       toBuffer:(MTL4BufferRange)buffer DIRECT4_REFUSED("acceleration structure size query")
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source
                    toAccelerationStructure:(id<MTLAccelerationStructure>)destination DIRECT4_REFUSED("acceleration structure compaction")
@end

#pragma mark - Render encoders

@interface NAMDirect4RenderEncoder : NAMDirect4Encoder <MTL4RenderCommandEncoder> {
    std::array<NAMDirect4ArgumentTable*, 2> _tables;
    std::array<Direct4Stage, 2> _bound;
    bool _hasPipeline;
}
@end

@implementation NAMDirect4RenderEncoder
- (NSUInteger)tileWidth { return _part ? _part->pass.tileWidth : 0; }
- (NSUInteger)tileHeight { return _part ? _part->pass.tileHeight : 0; }
- (void)setArgumentTable:(id<MTL4ArgumentTable>)table atStages:(MTLRenderStages)stages
{
    if (table && ![(id)table isKindOfClass:NAMDirect4ArgumentTable.class])
        [self fail:@"foreign Metal 4 argument table"];
    else {
        // A table may cover more stages than the pipeline uses. Only the
        // active stages consume bindings. Mesh and tile pipelines fail at creation.
        if (stages & MTLRenderStageVertex)
            _tables[0] = (NAMDirect4ArgumentTable*)table;
        if (stages & MTLRenderStageFragment)
            _tables[1] = (NAMDirect4ArgumentTable*)table;
    }
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline
{
    if (![self records])
        return;
    _hasPipeline = pipeline != nil;
    direct4Record(*_recording, *_part, [pipeline](Direct4Replay& r) { r.setPipeline(pipeline); });
}
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap*)map
{
    for (NSUInteger i = 0; map && i < 8; ++i)
        if ([map getPhysicalIndexForLogicalIndex:i] != i) {
            [self fail:@"Metal 4 colour attachment map is not supported"];
            return;
        }
}

#define DIRECT4_STATE(call) \
    if ([self records]) \
        direct4Record(*_recording, *_part, [=](Direct4Replay& r) { [r.render call]; });
- (void)setViewport:(MTLViewport)viewport { DIRECT4_STATE(setViewport:viewport) }
- (void)setViewports:(const MTLViewport*)viewports count:(NSUInteger)count
{
    if (!count || !viewports || ![self records])
        return;
    auto* copy = _recording->arena.make_array<MTLViewport>(count);
    std::copy_n(viewports, count, copy);
    DIRECT4_STATE(setViewports:copy count:count)
}
- (void)setScissorRect:(MTLScissorRect)rect { DIRECT4_STATE(setScissorRect:rect) }
- (void)setScissorRects:(const MTLScissorRect*)rects count:(NSUInteger)count
{
    if (!count || !rects || ![self records])
        return;
    auto* copy = _recording->arena.make_array<MTLScissorRect>(count);
    std::copy_n(rects, count, copy);
    DIRECT4_STATE(setScissorRects:copy count:count)
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping*)mappings
{
    if (![self records])
        return;
    MTLVertexAmplificationViewMapping* copy = nullptr;
    if (mappings && count && count <= kDirectVertexAmplificationMax) {
        copy = _recording->arena.make_array<MTLVertexAmplificationViewMapping>(count);
        std::copy_n(mappings, count, copy);
    }
    DIRECT4_STATE(setVertexAmplificationCount:count viewMappings:copy)
}
- (void)setCullMode:(MTLCullMode)mode { DIRECT4_STATE(setCullMode:mode) }
- (void)setFrontFacingWinding:(MTLWinding)winding { DIRECT4_STATE(setFrontFacingWinding:winding) }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { DIRECT4_STATE(setDepthClipMode:mode) }
- (void)setDepthClipModeSPI:(MTLDepthClipMode)mode { [self setDepthClipMode:mode]; }
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp { DIRECT4_STATE(setDepthBias:bias slopeScale:scale clamp:clamp) }
- (void)setDepthTestMinBound:(float)minimum maxBound:(float)maximum
{
    if (minimum > 0 || maximum < 1)
        [self fail:@"Metal 4 depth bounds test is not supported"];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { DIRECT4_STATE(setTriangleFillMode:mode) }
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{ DIRECT4_STATE(setBlendColorRed:red green:green blue:blue alpha:alpha) }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state { DIRECT4_STATE(setDepthStencilState:state) }
- (void)setStencilReferenceValue:(uint32_t)value { DIRECT4_STATE(setStencilReferenceValue:value) }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{ DIRECT4_STATE(setStencilFrontReferenceValue:front backReferenceValue:back) }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{ DIRECT4_STATE(setVisibilityResultMode:mode offset:offset) }
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { DIRECT4_STATE(setColorStoreAction:action atIndex:index) }
- (void)setDepthStoreAction:(MTLStoreAction)action { DIRECT4_STATE(setDepthStoreAction:action) }
- (void)setStencilStoreAction:(MTLStoreAction)action { DIRECT4_STATE(setStencilStoreAction:action) }
- (void)setLineWidth:(float)width { DIRECT4_STATE(setLineWidth:width) }

// The tables as they are now, for the draw about to be recorded.
- (bool)draws __attribute__((objc_direct))
{
    if (![self records])
        return false;
    if (!_hasPipeline) {
        [self fail:@"Metal 4 draw without a render pipeline"];
        return false;
    }
    [self bindTables];
    return true;
}
- (void)bindTables __attribute__((objc_direct))
{
    for (unsigned stage = 0; stage < 2; ++stage)
        _bound[stage].change(_tables[stage], [&](Direct4Binding binding) {
            direct4Record(*_recording, *_part, [stage, binding = std::move(binding)](Direct4Replay& r) {
                r.bound[stage].keep(binding);
                r.bindStage(stage, binding);
            });
        });
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    if ([self draws])
        DIRECT4_STATE(drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:base)
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{ [self drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:0]; }
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{ [self drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:1 baseInstance:0]; }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)base
{
    if (![self draws] || !count || !instances)
        return;
    NAMDirectBuffer* indices = nil;
    NSUInteger offset = 0;
    if (![self address:address length:0 name:"index buffer" into:&indices offset:&offset])
        return;
    // Metal reads vertex zero for an index past the length: whole primitives of it cover nothing.
    const NSUInteger element = type == MTLIndexTypeUInt16 ? 2 : 4;
    const NSUInteger readable = std::min(length, indices.length - offset) / element;
    if (count > readable) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "op=metal4DrawIndexed cause=indices_past_the_length count=%lu readable=%lu",
                      (unsigned long)count, (unsigned long)readable);
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_indirect_unbindable, detail);
        count = readable;
        if (!count)
            return;
    }
    DIRECT4_STATE(drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:indices indexBufferOffset:offset
                  instanceCount:instances baseVertex:baseVertex baseInstance:base)
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances
{
    [self drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:address indexBufferLength:length
                  instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length
{
    [self drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:address indexBufferLength:length
                  instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive indirectBuffer:(MTLGPUAddress)address
{
    NAMDirectBuffer* arguments = nil;
    NSUInteger offset = 0;
    if ([self draws] && [self address:address length:sizeof(MTLDrawPrimitivesIndirectArguments) name:"indirect draw"
                                 into:&arguments offset:&offset])
        DIRECT4_STATE(drawPrimitives:primitive indirectBuffer:arguments indirectBufferOffset:offset)
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexType:(MTLIndexType)type indexBuffer:(MTLGPUAddress)indexAddress
            indexBufferLength:(NSUInteger)length indirectBuffer:(MTLGPUAddress)address
{
    NAMDirectBuffer *indices = nil, *arguments = nil;
    NSUInteger indexOffset = 0, offset = 0;
    if ([self draws] && [self address:indexAddress length:length name:"index buffer" into:&indices offset:&indexOffset] &&
        [self address:address length:sizeof(MTLDrawIndexedPrimitivesIndirectArguments) name:"indirect draw"
                 into:&arguments offset:&offset])
        DIRECT4_STATE(drawIndexedPrimitives:primitive indexType:type indexBuffer:indices indexBufferOffset:indexOffset
                      indirectBuffer:arguments indirectBufferOffset:offset)
}
// The commands may bring their own pipelines; what they inherit is the encoder's.
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands withRange:(NSRange)range
{
    if (![self records])
        return;
    [self bindTables];
    DIRECT4_STATE(executeCommandsInBuffer:commands withRange:range)
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)commands indirectBuffer:(MTLGPUAddress)address
{
    NAMDirectBuffer* buffer = nil;
    NSUInteger offset = 0;
    if (![self records] || ![self address:address length:sizeof(MTLIndirectCommandBufferExecutionRange)
                                     name:"indirect execution range" into:&buffer offset:&offset])
        return;
    [self bindTables];
    DIRECT4_STATE(executeCommandsInBuffer:commands indirectBuffer:buffer indirectBufferOffset:offset)
}
#undef DIRECT4_STATE
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity afterStage:(MTLRenderStages)stage
                             intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index
{
    if ([self records] && direct4HeapIndex(self, heap, index))
        _part->samples.push_back({(NAMDirectCounterHeap*)heap, index,
            stage & MTLRenderStageFragment ? DirectSamplePoint::end : DirectSamplePoint::vertexEnd});
}
// This device has no mesh and no tile shaders.
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index DIRECT4_REFUSED("object stage")
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index DIRECT4_REFUSED("tile stage")
- (void)drawMeshThreadgroups:(MTLSize)size threadsPerObjectThreadgroup:(MTLSize)object
   threadsPerMeshThreadgroup:(MTLSize)mesh DIRECT4_REFUSED("mesh draw")
- (void)drawMeshThreads:(MTLSize)size threadsPerObjectThreadgroup:(MTLSize)object
    threadsPerMeshThreadgroup:(MTLSize)mesh DIRECT4_REFUSED("mesh draw")
- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerObjectThreadgroup:(MTLSize)object
                     threadsPerMeshThreadgroup:(MTLSize)mesh DIRECT4_REFUSED("mesh draw")
- (void)dispatchThreadsPerTile:(MTLSize)size DIRECT4_REFUSED("tile dispatch")
#undef DIRECT4_REFUSED
@end

static MTLRenderPassDescriptor* direct4Pass(MTL4RenderPassDescriptor* from)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger i = 0; i < 8; ++i)
        pass.colorAttachments[i] = from.colorAttachments[i];
    pass.depthAttachment = from.depthAttachment;
    pass.stencilAttachment = from.stencilAttachment;
    pass.renderTargetArrayLength = from.renderTargetArrayLength;
    pass.imageblockSampleLength = from.imageblockSampleLength;
    pass.threadgroupMemoryLength = from.threadgroupMemoryLength;
    pass.tileWidth = from.tileWidth;
    pass.tileHeight = from.tileHeight;
    pass.defaultRasterSampleCount = from.defaultRasterSampleCount;
    pass.renderTargetWidth = from.renderTargetWidth;
    pass.renderTargetHeight = from.renderTargetHeight;
    pass.rasterizationRateMap = from.rasterizationRateMap;
    pass.visibilityResultBuffer = from.visibilityResultBuffer;
    pass.visibilityResultType = from.visibilityResultType;
    if (const NSUInteger count = [from getSamplePositions:nullptr count:0]) {
        std::vector<MTLSamplePosition> positions(count);
        [from getSamplePositions:positions.data() count:count];
        [pass setSamplePositions:positions.data() count:count];
    }
    return pass;
}

@implementation NAMDirect4CommandBuffer {
    NAMDirect4Allocator* _allocator;
}
- (uint64_t)currentGeneration { return self.globalTraceObjectID; }
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator
{
    [self beginCommandBufferWithAllocator:allocator options:nil];
}
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions*)options
{
    // Begun again without a commit: what it held is dropped, as Metal has it.
    const bool open = _open;
    [self releaseAllocator];
    _recording = std::make_shared<Direct4Recording>();
    _recording->logState = options.logState;
    _open = true;
    _encoding = false;
    if (open)
        _recording->fail(@"Metal 4 command buffer begun again before endCommandBuffer");
    if (![(id)allocator isKindOfClass:NAMDirect4Allocator.class] || allocator.device != self.device) {
        _recording->fail(@"Metal 4 command buffer begun without an allocator of its device");
        return;
    }
    if (((NAMDirect4Allocator*)allocator)->_used.exchange(true)) {
        _recording->fail(@"Metal 4 command allocator is in use by another open command buffer");
        return;
    }
    _allocator = (NAMDirect4Allocator*)allocator;
}
- (void)releaseAllocator __attribute__((objc_direct))
{
    if (!_allocator)
        return;
    if (_recording)
        _allocator->_bytes.fetch_add(_recording->arena.stats().bytes, std::memory_order_relaxed);
    _allocator->_used.store(false);
    _allocator = nil;
}
- (void)dealloc { [self releaseAllocator]; }
- (void)endCommandBuffer
{
    if (!_open) {
        piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed,
                                      "op=metal4CommandBuffer.end cause=not_begun");
        return;
    }
    if (_encoding)
        _recording->fail(@"Metal 4 command buffer ended with an open encoder");
    [self releaseAllocator];
    _open = false;
}
- (bool)records __attribute__((objc_direct))
{
    if (!_open) {
        piano::direct::record_failure(piano::direct::FailureReason::command_buffer_failed,
                                      "op=metal4CommandBuffer.encode cause=not_begun");
        return false;
    }
    if (_encoding)
        _recording->fail(@"Metal 4 command buffer cannot begin another encoder");
    return true;
}
- (std::shared_ptr<Direct4Recording>)takeRecording
{
    if (_open)
        return nullptr;
    return std::exchange(_recording, nullptr);
}
- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor*)descriptor
{
    return [self renderCommandEncoderWithDescriptor:descriptor options:MTL4RenderEncoderOptionNone];
}
- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor*)descriptor options:(MTL4RenderEncoderOptions)options
{
    if (![self records])
        return nil;
    if (!descriptor) {
        _recording->fail(@"Metal 4 render encoder without a descriptor");
        return nil;
    }
    auto* encoder = [[NAMDirect4RenderEncoder alloc] initWithBuffer:self kind:Direct4Part::Kind::render];
    encoder->_part->pass = direct4Pass(descriptor);
    encoder->_part->options = options;
    return encoder;
}
- (id<MTL4ComputeCommandEncoder>)computeCommandEncoder
{
    return [self records] ? [[NAMDirect4ComputeEncoder alloc] initWithBuffer:self kind:Direct4Part::Kind::compute] : nil;
}
- (id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder
{
    if ([self records])
        _recording->fail(@"Metal 4 machine learning encoder is not supported");
    return nil;
}
- (void)useResidencySet:(id<MTLResidencySet>)set { [self useResidencySets:&set count:1]; }
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained[])sets count:(NSUInteger)count
{
    if ([self records])
        for (NSUInteger i = 0; i < count; ++i)
            if (sets[i])
                _recording->residency.push_back(sets[i]);
}
- (void)pushDebugGroup:(NSString*)string {}
- (void)popDebugGroup {}
// System frameworks order the work of a command buffer by events, as in Metal 3.
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    if ([self records])
        direct4Record(*_recording, _recording->parts.emplace_back(Direct4Part{.kind = Direct4Part::Kind::event}),
                      [=](Direct4Replay& r) { [r.work encodeSignalEvent:event value:value]; });
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    if ([self records])
        direct4Record(*_recording, _recording->parts.emplace_back(Direct4Part{.kind = Direct4Part::Kind::event}),
                      [=](Direct4Replay& r) { [r.work encodeWaitForEvent:event value:value]; });
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout
{
    [self encodeWaitForEvent:event value:value];
}
- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index
{
    if ([self records] && direct4HeapIndex(self, heap, index))
        _recording->parts.push_back({.kind = Direct4Part::Kind::timestamp,
                                     .samples = {{(NAMDirectCounterHeap*)heap, index, DirectSamplePoint::end}}});
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)heap withRange:(NSRange)range intoBuffer:(MTL4BufferRange)destination
                 waitFence:(id<MTLFence>)wait updateFence:(id<MTLFence>)update
{
    if (![self records])
        return;
    NSUInteger offset = 0;
    NAMDirectBuffer* buffer = direct4Buffer(destination.bufferAddress, offset);
    if (!buffer) {
        _recording->fail(@"Metal 4 counter resolve into an address of no buffer");
        return;
    }
    const uint64_t room = std::min<uint64_t>(destination.length, buffer.length - offset);
    [self resolve:heap range:range into:buffer offset:offset room:room wait:wait update:update];
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)heap withRange:(NSRange)range intoBuffer:(id<MTLBuffer>)buffer
                  atOffset:(NSUInteger)offset waitFence:(id<MTLFence>)wait updateFence:(id<MTLFence>)update
{
    if (![self records])
        return;
    if (![buffer isKindOfClass:NAMDirectBuffer.class] || buffer.device != self.device || offset > buffer.length) {
        _recording->fail(@"Metal 4 counter resolve into a foreign or too short buffer");
        return;
    }
    [self resolve:heap range:range into:(NAMDirectBuffer*)buffer offset:offset room:buffer.length - offset wait:wait update:update];
}
- (void)resolve:(id<MTL4CounterHeap>)heap range:(NSRange)range into:(NAMDirectBuffer*)buffer offset:(NSUInteger)offset
           room:(uint64_t)room wait:(id<MTLFence>)wait update:(id<MTLFence>)update __attribute__((objc_direct))
{
    if (![(id)heap isKindOfClass:NAMDirectCounterHeap.class] || ((NAMDirectCounterHeap*)heap).device != self.device ||
        !directCounterRange(range, heap.count) || range.length > room / sizeof(MTL4TimestampHeapEntry)) {
        piano::direct::record_failure(piano::direct::FailureReason::counter_range_invalid,
                                      "op=metal4ResolveCounterHeap cause=range_out_of_bounds");
        return;
    }
    if (!range.length)
        return;
    Direct4Part part{.kind = Direct4Part::Kind::resolve, .samples = {{(NAMDirectCounterHeap*)heap, 0, DirectSamplePoint::end}},
                     .destination = buffer, .offset = offset, .range = range};
    if (wait)
        part.waits.push_back(wait);
    if (update)
        part.updates.push_back(update);
    _recording->parts.push_back(std::move(part));
}
@end

namespace {
static bool direct4HeapIndex(NAMDirectObject* owner, id<MTL4CounterHeap> heap, NSUInteger index)
{
    if ([(id)heap isKindOfClass:NAMDirectCounterHeap.class] && ((NAMDirectCounterHeap*)heap).device == owner.device)
        return directCounterWriteIndexValid(index, heap.count);
    piano::direct::record_failure(piano::direct::FailureReason::counter_range_invalid, "op=metal4Timestamp cause=foreign_heap");
    return false;
}
} // namespace

#pragma mark - Queue

@interface NAMDirect4Feedback : NAMDirectObject <MTL4CommitFeedback> {
@public
    NSError* _error;
    CFTimeInterval _start, _end;
}
@end
@implementation NAMDirect4Feedback
- (NSError*)error { return _error; }
- (CFTimeInterval)GPUStartTime { return _start; }
- (CFTimeInterval)GPUEndTime { return _end; }
- (id)logs { return @[]; }
@end

static NSError* direct4QueueError(NSError* error)
{
    if (!error)
        return nil;
    auto code = MTL4CommandQueueErrorInternal;
    if ([error.domain isEqualToString:MTLCommandBufferErrorDomain]) {
        switch (error.code) {
        case MTLCommandBufferErrorTimeout: code = MTL4CommandQueueErrorTimeout; break;
        case MTLCommandBufferErrorNotPermitted: code = MTL4CommandQueueErrorNotPermitted; break;
        case MTLCommandBufferErrorOutOfMemory: code = MTL4CommandQueueErrorOutOfMemory; break;
        case MTLCommandBufferErrorAccessRevoked: code = MTL4CommandQueueErrorAccessRevoked; break;
        default: break;
        }
    }
    return [NSError errorWithDomain:MTL4CommandQueueErrorDomain code:code userInfo:@{
        NSLocalizedDescriptionKey: error.localizedDescription ?: @"Direct commit failed", NSUnderlyingErrorKey: error}];
}

static id direct4DrawableTexture(id drawable)
{
    return [drawable respondsToSelector:@selector(texture)] ? ((id (*)(id, SEL))objc_msgSend)(drawable, @selector(texture)) : nil;
}

@interface NAMDirect4Queue : NAMDirectObject <MTL4CommandQueue>
- (instancetype)initWithDescriptor:(MTL4CommandQueueDescriptor*)descriptor device:(id<MTLDevice>)device;
@end

@implementation NAMDirect4Queue {
    NAMDirectQueue* _queue;
    std::mutex _mutex;   // commits, signals and waits reach the inner queue in the order of the calls
    Direct4QueueOrder _order;
    std::vector<std::pair<id<MTLEvent>, uint64_t>> _waits;   // for the next work that runs
    NSHashTable* _drawables;   // textures between waitForDrawable: and signalDrawable:
    __weak id<MTL4CommandBuffer> _last;
}
- (instancetype)initWithDescriptor:(MTL4CommandQueueDescriptor*)descriptor device:(id<MTLDevice>)device
{
    if ((self = [super init])) {
        self.device = device;
        self.label = descriptor.label;
        _queue = [NAMDirectQueue new];
        _queue.device = device;
        _queue.label = descriptor.label;
        // Metal 4 has no limit to the commits in flight.
        [_queue configureQueuePolicyWithMax:NSUInteger(1) << 30 logState:nil];
        [_queue setCompletionQueue:descriptor.feedbackQueue ?:
            dispatch_queue_create("com.unixnu.piano.direct.metal4-feedback", DISPATCH_QUEUE_SERIAL)];
        _drawables = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    }
    return self;
}
// A command buffer of the inner queue that starts with the waits that were asked for. Under the lock.
- (NAMDirectCommandBuffer*)workWithLogState:(id<MTLLogState>)logState __attribute__((objc_direct))
{
    MTLCommandBufferDescriptor* descriptor = nil;
    if (logState) {
        descriptor = [MTLCommandBufferDescriptor new];
        descriptor.logState = logState;
    }
    auto* work = (NAMDirectCommandBuffer*)(descriptor ? [_queue commandBufferWithDescriptor:descriptor] : [_queue commandBuffer]);
    for (const auto& [event, value] : _waits)
        [work encodeWaitForEvent:event value:value];
    return work;
}
// A command buffer that has failed runs none of its waits. Under the lock.
- (void)commitWork:(NAMDirectCommandBuffer*)work __attribute__((objc_direct))
{
    if (!work.error)
        _waits.clear();
    [work commit];
}
- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained[])buffers count:(NSUInteger)count
{
    [self commit:buffers count:count options:nil];
}
- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained[])buffers count:(NSUInteger)count options:(MTL4CommitOptions*)options
{
    // The handlers are this commit's: options used again start without them.
    id handlers = nil;
    if (options) {
        handlers = ((id (*)(id, SEL))objc_msgSend)(options, sel_registerName("commitFeedbackDispatch"));
        ((void (*)(id, SEL, id))objc_msgSend)(options, sel_registerName("setCommitFeedbackDispatch:"), nil);
    }
    std::vector<std::shared_ptr<Direct4Recording>> recordings;   // released after the lock
    recordings.reserve(count);
    NSString* error = nil;
    id<MTLLogState> logState = nil;
    for (NSUInteger i = 0; i < count; ++i) {
        std::shared_ptr<Direct4Recording> recording;
        if ([(id)buffers[i] isKindOfClass:NAMDirect4CommandBuffer.class] && buffers[i].device == self.device)
            recording = [(NAMDirect4CommandBuffer*)buffers[i] takeRecording];
        if (!recording) {
            error = error ?: @"Metal 4 commit of a command buffer that has not been begun and ended since its last commit";
            continue;
        }
        error = error ?: recording->error;
        logState = logState ?: recording->logState;
        recordings.push_back(std::move(recording));
    }
    std::lock_guard lock(_mutex);
    if (count)
        _last = buffers[count - 1];
    @autoreleasepool {
        NAMDirectCommandBuffer* work = [self workWithLogState:logState];
        if (error) {
            [work fail:error];
        } else if (!recordings.empty()) {
            auto* sets = [NSMutableSet<id<MTLResidencySet>> setWithSet:[_queue residencySets] ?: NSSet.set];
            for (const auto& recording : recordings)
                for (id<MTLResidencySet> set : recording->residency) {
                    [sets addObject:set];
                    [work useResidencySet:set];
                }
            const auto order = _order;
            Direct4Replay replay(work, _order);
            if (sets.count)
                replay.addMembers(sets, [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], _drawables);
            try {
                replay.run(recordings);
            } catch (const std::exception& failure) {
                [work fail:@(failure.what())];
            }
            if (work.error)
                _order = order;
        }
        if (handlers)
            [work addCompletedHandler:^(id<MTLCommandBuffer> done) {
                auto* feedback = [NAMDirect4Feedback new];
                feedback.device = done.device;
                feedback->_error = direct4QueueError(done.error);
                feedback->_start = done.GPUStartTime;
                feedback->_end = done.GPUEndTime;
                ((void (*)(id, SEL, id))objc_msgSend)(handlers, sel_registerName("executeBlocksWithCommitFeedback:"), feedback);
            }];
        [self commitWork:work];
    }
}
// Core Animation shows a drawable with this: the block runs once the queue's work so far is with the GPU.
- (void)commitBlock:(void (^)(void))block
{
    if (!block)
        return;
    std::lock_guard lock(_mutex);
    NAMDirectCommandBuffer* work = [self workWithLogState:nil];
    [work addPresent:block];
    [self commitWork:work];
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    if (!event)
        return;
    std::lock_guard lock(_mutex);
    NAMDirectCommandBuffer* work = [self workWithLogState:nil];
    [work encodeSignalEvent:event value:value];
    [self commitWork:work];
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    if (!event)
        return;
    std::lock_guard lock(_mutex);
    _waits.emplace_back(event, value);
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout
{
    [self waitForEvent:event value:value];
}
- (void)waitForDrawable:(id<MTLDrawable>)drawable
{
    if (id texture = direct4DrawableTexture(drawable)) {
        std::lock_guard lock(_mutex);
        [_drawables addObject:texture];
    }
    if (const SEL wait = sel_registerName("waitOnCommandQueue:"); [(id)drawable respondsToSelector:wait])
        ((void (*)(id, SEL, id))objc_msgSend)(drawable, wait, self);
}
- (void)signalDrawable:(id<MTLDrawable>)drawable
{
    if (const SEL signal = sel_registerName("signalOnCommandQueue:"); [(id)drawable respondsToSelector:signal])
        ((void (*)(id, SEL, id))objc_msgSend)(drawable, signal, self);
    if (id texture = direct4DrawableTexture(drawable)) {
        std::lock_guard lock(_mutex);
        [_drawables removeObject:texture];
    }
}
- (void)addResidencySet:(id<MTLResidencySet>)set { [_queue addResidencySet:set]; }
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained[])sets count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; ++i)
        [_queue addResidencySet:sets[i]];
}
- (void)removeResidencySet:(id<MTLResidencySet>)set { [_queue removeResidencySet:set]; }
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained[])sets count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; ++i)
        [_queue removeResidencySet:sets[i]];
}
- (BOOL)setGPUPriority:(NSUInteger)priority { return [_queue setGPUPriority:priority]; }
- (NSUInteger)getGPUPriority { return [_queue getGPUPriority]; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { return [_queue setBackgroundGPUPriority:priority]; }
- (NSUInteger)getBackgroundGPUPriority { return [_queue getBackgroundGPUPriority]; }
- (id<MTL4CommandBuffer>)lastCommittedCommandBuffer
{
    std::lock_guard lock(_mutex);
    return _last;
}
- (uint64_t)lastCommittedCommandBufferGeneration
{
    std::lock_guard lock(_mutex);
    return [(NAMDirect4CommandBuffer*)_last currentGeneration];
}
// This device has no sparse resources: there is nothing to map.
- (void)updateTextureMappings:(id<MTLTexture>)texture heap:(id<MTLHeap>)heap
                   operations:(const MTL4UpdateSparseTextureMappingOperation*)operations count:(NSUInteger)count
{ [self unsupported:_cmd]; }
- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
                            operations:(const MTL4CopySparseTextureMappingOperation*)operations count:(NSUInteger)count
{ [self unsupported:_cmd]; }
- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(id<MTLHeap>)heap
                  operations:(const MTL4UpdateSparseBufferMappingOperation*)operations count:(NSUInteger)count
{ [self unsupported:_cmd]; }
- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)source toBuffer:(id<MTLBuffer>)destination
                          operations:(const MTL4CopySparseBufferMappingOperation*)operations count:(NSUInteger)count
{ [self unsupported:_cmd]; }
@end

API_AVAILABLE_END
