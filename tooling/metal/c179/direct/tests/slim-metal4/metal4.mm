/* SPDX-License-Identifier: MIT */
// What a Metal 4 commit asks of Direct's Metal 3 command buffer, call by call. The frontend is real; the command
// buffers of the inner queue and their encoders only write down the calls.
#import <Foundation/Foundation.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"

static decltype(&directMetalResidencyStats) residencyStats;
extern "C" void piano_render_set_metal_residency_stats(decltype(residencyStats) fn) { residencyStats = fn; }
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

static unsigned checks, failures, looked;
static std::string calls;
static void check(bool ok, const char* what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what);
    }
}
static void log(const char* format, ...) __attribute__((format(printf, 1, 2)));
static void log(const char* format, ...)
{
    char text[200];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    calls += (calls.empty() ? "" : " ");
    calls += text;
}
static void expect(const char* wanted, const char* what)
{
    const auto seen = std::exchange(calls, {});
    check(seen == wanted, what);
    if (seen != wanted)
        std::fprintf(stderr, "  wanted %s\n  seen   %s\n", wanted, seen.c_str());
}

// Named objects. A look-up of one is a load of a weak reference.
@interface HostBuffer : NAMDirectBuffer {
@public
    uint64_t address;
    int number;
}
@end
@implementation HostBuffer
- (uint64_t)gpuAddress { return address; }
- (BOOL)directNamed { return YES; }
- (BOOL)retainWeakReference { ++looked; return [super retainWeakReference]; }
- (void)dealloc { directObjectAddresses().remove(address, (__bridge const void*)self); }
@end
@interface HostTexture : NAMDirectTexture {
@public
    int number;
}
@end
@implementation HostTexture
- (BOOL)retainWeakReference { ++looked; return [super retainWeakReference]; }
@end

static HostBuffer* buffer(uint64_t address, int number)
{
    auto* made = [HostBuffer new];
    made->address = address;
    made->number = number;
    made.length = 0x100;
    directObjectAddresses().add(address, 0x100, made);
    return made;
}
static HostTexture* texture(int number)
{
    auto* made = [HostTexture new];
    made->number = number;
    return made;
}
static int number(id object) { return object ? ((HostBuffer*)object)->number : 0; }
static int textureNumber(id object) { return object ? ((HostTexture*)object)->number : 0; }

@interface HostCompute : NAMDirectComputeEncoder {
@public
    __unsafe_unretained NAMDirectCommandBuffer* work;
}
@end
@implementation HostCompute
- (void)setLabel:(NSString*)label {}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline { log("pipeline"); }
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{ log("b%lu=%d+%lu", index, number(buffer), offset); }
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { log("t%lu=%d", index, textureNumber(texture)); }
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { log("s%lu", index); }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { log("local%lu=%lu", index, length); }
- (void)dispatchThreadgroups:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    log("dispatch%lu", size.width);
    if (size.width == 13)
        [work fail:@"thirteen"];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { log("barrier"); }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { log("queue-barrier"); }
- (void)recordWaitForFence:(id<MTLFence>)fence { log("wait-fence"); }
- (void)recordUpdateFence:(id<MTLFence>)fence { log("update-fence"); }
- (void)endEncoding { log("}"); }
@end
@interface HostBlit : NAMDirectBlitEncoder
@end
@implementation HostBlit
- (void)setLabel:(NSString*)label {}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value { log("fill%d", number(buffer)); }
- (void)recordWaitForFence:(id<MTLFence>)fence { log("wait-fence"); }
- (void)recordUpdateFence:(id<MTLFence>)fence { log("update-fence"); }
- (void)endEncoding { log("}"); }
@end
@interface HostRender : NAMDirectRenderEncoder {
@public
    bool begun;
}
@end
@implementation HostRender
- (void)setLabel:(NSString*)label {}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline { log("pipeline"); }
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (stride == MTLAttributeStrideStatic)
        log("vb%lu=%d+%lu", index, number(buffer), offset);
    else
        log("vb%lu=%d+%lu/%lu", index, number(buffer), offset, stride);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{ log("fb%lu=%d+%lu", index, number(buffer), offset); }
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { log("vt%lu=%d", index, textureNumber(texture)); }
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { log("ft%lu=%d", index, textureNumber(texture)); }
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base { log("draw%lu", count); }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { log("clip%lu", mode); }
// What a resumed encoder starts with is not this test's.
- (void)setViewport:(MTLViewport)viewport {}
- (void)setScissorRect:(MTLScissorRect)rect {}
- (void)setCullMode:(MTLCullMode)mode {}
- (void)setFrontFacingWinding:(MTLWinding)winding {}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {}
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp {}
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {}
- (void)setStencilReferenceValue:(uint32_t)value {}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping*)mappings {}
- (void)endEncoding { log("}"); }
@end

@interface HostWork : NAMDirectCommandBuffer {
@public
    NSMutableArray* handlers;
}
@end
static NSMutableArray<HostWork*>* committed;
@implementation HostWork
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
    log("compute{");
    auto* encoder = [HostCompute new];
    encoder->work = self;
    return encoder;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder { log("blit{"); return [HostBlit new]; }
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor*)descriptor
{
    log("render{");
    return [HostRender new];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { log("wait%llu", value); }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { log("signal%llu", value); }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
    handlers = handlers ?: [NSMutableArray new];
    [handlers addObject:[handler copy]];
}
- (void)commit { log(self.error ? "failed" : "commit"); [committed addObject:self]; }
@end
@implementation NAMDirectQueue (Host)
- (id<MTLCommandBuffer>)commandBuffer
{
    auto* work = [HostWork new];
    work.device = self.device;
    work.queue = self;
    return work;
}
@end

// The GPU is done with the oldest commit.
static void complete(NSError* error = nil)
{
    HostWork* work = committed.firstObject;
    [committed removeObjectAtIndex:0];
    if (error)
        [work setValue:error forKey:@"error"];
    for (MTLCommandBufferHandler handler in work->handlers)
        handler(work);
}

@interface HostDevice : NAMDirectDeviceMethods
@end
@implementation HostDevice
- (id<MTLLibrary>)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options error:(NSError**)error
{
    if (error)
        *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                 userInfo:@{NSLocalizedDescriptionKey: @"line 3"}];
    return nil;
}
@end

static HostDevice* device;
static id<MTL4ArgumentTable> table(NSUInteger buffers, NSUInteger textures, bool strides = false)
{
    auto* descriptor = [MTL4ArgumentTableDescriptor new];
    descriptor.maxBufferBindCount = buffers;
    descriptor.maxTextureBindCount = textures;
    descriptor.supportAttributeStrides = strides;
    return [device newArgumentTableWithDescriptor:descriptor error:nil];
}
template <class Fn>
static id<MTL4CommandBuffer> record(id<MTL4CommandAllocator> allocator, Fn&& fn, id<MTL4CommandBuffer> into = nil)
{
    id<MTL4CommandBuffer> commands = into ?: [device newCommandBuffer];
    [commands beginCommandBufferWithAllocator:allocator];
    fn(commands);
    [commands endCommandBuffer];
    return commands;
}
static id<MTL4ComputeCommandEncoder> kernels(id<MTL4CommandBuffer> commands)
{
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:(id<MTLComputePipelineState>)[NSObject new]];
    return encoder;
}
static void dispatch(id<MTL4ComputeCommandEncoder> encoder, NSUInteger groups)
{
    [encoder dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}
static id<MTL4CommandBuffer> work(id<MTL4CommandAllocator> allocator, NSUInteger groups)
{
    return record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        dispatch(encoder, groups);
        [encoder endEncoding];
    });
}
static void commit(id<MTL4CommandQueue> queue, std::vector<id<MTL4CommandBuffer>> buffers, NSMutableArray* answers = nil)
{
    MTL4CommitOptions* options = nil;
    if (answers) {
        options = [MTL4CommitOptions new];
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) { [answers addObject:feedback.error ?: NSNull.null]; }];
    }
    [queue commit:buffers.data() count:buffers.size() options:options];
}
static void drain() { [committed removeAllObjects]; }

// Every draw and dispatch has the table as it was there; a slot nobody touched is neither looked up nor bound again.
static void tables()
{
    auto queue = [device newMTL4CommandQueue];
    auto allocator = [device newCommandAllocator];
    auto arguments = table(31, 128);
    HostBuffer *a = buffer(0x10000, 1), *b = buffer(0x20000, 2);
    HostTexture *x = texture(7), *y = texture(8);
    NSMutableArray* others = [NSMutableArray new];
    for (NSUInteger i = 2; i < 31; ++i) {
        auto* other = buffer(0x100000 + i * 0x1000, int(100 + i));
        [others addObject:other];
        [arguments setAddress:other.gpuAddress atIndex:i];
    }
    [arguments setAddress:a.gpuAddress atIndex:0];
    [arguments setTexture:x.gpuResourceID atIndex:5];
    unsigned first = 0, second = 0, third = 0;
    uint64_t bytes = 0;
    auto commands = record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setArgumentTable:arguments];
        looked = 0;
        dispatch(encoder, 1);
        first = std::exchange(looked, 0);
        [arguments setAddress:b.gpuAddress + 16 atIndex:0];
        dispatch(encoder, 2);
        second = std::exchange(looked, 0);
        [arguments setTexture:y.gpuResourceID atIndex:5];
        dispatch(encoder, 3);
        dispatch(encoder, 4);
        third = std::exchange(looked, 0);
        [encoder endEncoding];
    });
    commit(queue, {commands});
    std::string all = "compute{ pipeline b0=1+0";
    for (int i = 2; i < 31; ++i)
        all += " b" + std::to_string(i) + "=" + std::to_string(100 + i) + "+0";
    expect((all + " t5=7 dispatch1 b0=2+16 dispatch2 t5=8 dispatch3 dispatch4 } commit").c_str(), "table at each dispatch");
    check(first == 31 && second == 1 && third == 1, "one changed slot is one look-up");
    std::printf("look-ups: first use %u, one changed address %u, one changed texture %u\n", first, second, third);

    auto many = record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setArgumentTable:arguments];
        for (int i = 0; i < 1001; ++i) {
            [arguments setAddress:a.gpuAddress + (i & 15) * 16 atIndex:0];
            dispatch(encoder, 1);
        }
        [encoder endEncoding];
    });
    bytes = allocator.allocatedSize;
    std::printf("recording of 1001 dispatches with one changed address each: %llu bytes\n", bytes);
    many = nil;
    drain();

    // Copies between two dispatches are another Metal 3 encoder: the second compute encoder has it all again, once.
    auto small = table(4, 2);
    [small setAddress:a.gpuAddress atIndex:0];
    [small setAddress:b.gpuAddress atIndex:3];
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setThreadgroupMemoryLength:32 atIndex:0];
        [encoder setArgumentTable:small];
        dispatch(encoder, 1);
        [encoder fillBuffer:b range:NSMakeRange(0, 4) value:0];
        [small setAddress:a.gpuAddress + 32 atIndex:0];
        dispatch(encoder, 2);
        [small setAddress:0 atIndex:3];
        dispatch(encoder, 3);
        [encoder setArgumentTable:nil];
        dispatch(encoder, 4);
        [encoder endEncoding];
        encoder = kernels(commands);
        dispatch(encoder, 5);
        [encoder endEncoding];
    })});
    expect("compute{ pipeline local0=32 b0=1+0 b3=2+0 dispatch1 } blit{ fill2 } "
           "compute{ pipeline local0=32 b0=1+32 b3=2+0 dispatch2 b3=0+0 dispatch3 b0=0+0 dispatch4 } "
           "compute{ pipeline dispatch5 } commit", "table over copies, taken away, and not kept by the next encoder");
    drain();

    // One table at both stages, and strides that change at the same address.
    auto vertices = table(2, 0, true);
    auto* pass = [MTL4RenderPassDescriptor new];
    pass.renderTargetWidth = pass.renderTargetHeight = 16;
    pass.defaultRasterSampleCount = 1;
    auto draw = [&](id<MTL4RenderCommandEncoder> encoder, NSUInteger count) {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:count];
    };
    auto pipeline = (id<MTLRenderPipelineState>)[NAMDirectRenderPipeline new];
    auto part = [&](MTL4RenderEncoderOptions options, NSUInteger first) {
        return record([device newCommandAllocator], [&](id<MTL4CommandBuffer> commands) {
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass options:options];
            [encoder setRenderPipelineState:pipeline];
            [encoder setArgumentTable:vertices atStages:MTLRenderStageVertex | MTLRenderStageFragment];
            [vertices setAddress:a.gpuAddress attributeStride:12 atIndex:1];
            draw(encoder, first);
            [vertices setAddress:a.gpuAddress attributeStride:16 atIndex:1];
            draw(encoder, first + 1);
            [encoder endEncoding];
        });
    };
    commit(queue, {part(MTL4RenderEncoderOptionSuspending, 3), part(MTL4RenderEncoderOptionResuming, 6)});
    expect("render{ pipeline vb1=1+0/12 fb1=1+0 draw3 vb1=1+0/16 fb1=1+0 draw4 "
           "clip0 vb1=0+0 fb1=0+0 pipeline vb1=1+0/12 fb1=1+0 draw6 vb1=1+0/16 fb1=1+0 draw7 } commit",
           "strides, both stages and a pass in two parts");
    drain();
}

// The recording keeps what a draw named, not the table; an address belongs to whoever has it at the draw.
static void lifetimes()
{
    auto queue = [device newMTL4CommandQueue];
    auto allocator = [device newCommandAllocator];
    __weak id gone = nil, held = nil;
    auto arguments = table(2, 0);
    id<MTL4CommandBuffer> commands = nil;
    @autoreleasepool {
        auto* old = buffer(0x30000, 3);
        held = old;
        auto passing = table(1, 0);
        gone = passing;
        [passing setAddress:old.gpuAddress atIndex:0];
        [arguments setAddress:old.gpuAddress atIndex:0];
        commands = record(allocator, [&](id<MTL4CommandBuffer> commands) {
            auto encoder = kernels(commands);
            [encoder setArgumentTable:passing];
            dispatch(encoder, 1);
            [encoder endEncoding];
        });
    }
    check(!gone && held, "a recording holds the buffer and not the table");
    commit(queue, {commands});
    expect("compute{ pipeline b0=3+0 dispatch1 } commit", "buffer let go of before the commit");
    drain();
    check(!held, "and lets go of it after the commit");

    // Nobody has the address: nothing is bound, and it is said. The next buffer there is another object.
    const auto reported = piano::direct::total_failure_count();
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setArgumentTable:arguments];
        dispatch(encoder, 1);
        [encoder endEncoding];
    })});
    expect("compute{ pipeline dispatch1 } commit", "address of a buffer that is gone");
    check(piano::direct::total_failure_count() == reported + 1, "one report of it");
    HostBuffer *next = buffer(0x30000, 4), *side = buffer(0x31000, 5);
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setArgumentTable:arguments];
        dispatch(encoder, 1);
        [encoder endEncoding];
    })});
    expect("compute{ pipeline b0=4+0 dispatch1 } commit", "address given to another buffer");
    // Within one encoder: the slot was dead at the first dispatch and is alive at the next look.
    auto late = table(2, 0);
    [late setAddress:0x32000 atIndex:0];
    HostBuffer* born = nil;
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        [encoder setArgumentTable:late];
        dispatch(encoder, 1);
        born = buffer(0x32000, 6);
        [late setAddress:side.gpuAddress atIndex:1];
        dispatch(encoder, 2);
        [encoder endEncoding];
    })});
    expect("compute{ pipeline dispatch1 b0=6+0 b1=5+0 dispatch2 } commit", "address taken between two dispatches");
    drain();
    check(next && born, "fixtures");
}

// Two frames in flight, each with its allocator, and one command buffer that both use.
static void frames()
{
    auto queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocators[] = {[device newCommandAllocator], [device newCommandAllocator]};
    auto commands = [device newCommandBuffer];
    auto arguments = table(1, 0);
    HostBuffer* memory = buffer(0x40000, 9);
    auto* answers = [NSMutableArray new];
    for (NSUInteger frame = 0; frame < 6; ++frame) {
        if (frame >= 2)
            complete();
        [allocators[frame & 1] reset];
        record(allocators[frame & 1], [&](id<MTL4CommandBuffer> commands) {
            auto encoder = kernels(commands);
            [encoder setArgumentTable:arguments];
            [arguments setAddress:memory.gpuAddress + frame * 16 atIndex:0];
            dispatch(encoder, frame + 1);
            [encoder endEncoding];
        }, commands);
        commit(queue, {commands}, answers);
        char wanted[100];
        std::snprintf(wanted, sizeof(wanted), "compute{ pipeline b0=9+%lu dispatch%lu } commit", frame * 16, frame + 1);
        expect(wanted, "frame of two in flight");
    }
    complete();
    complete();
    check(answers.count == 6 && [answers isEqual:@[NSNull.null, NSNull.null, NSNull.null, NSNull.null, NSNull.null, NSNull.null]],
          "one answer for each frame");
}

// A commit that fails runs nothing and answers once. What the queue was told to wait for still holds back the next one.
static void failedCommits()
{
    auto queue = [device newMTL4CommandQueue];
    auto allocator = [device newCommandAllocator];
    auto event = (id<MTLEvent>)[NSObject new];
    auto* answers = [NSMutableArray new];
    commit(queue, {work(allocator, 1), work(allocator, 13), work(allocator, 3)}, answers);
    expect("compute{ pipeline dispatch1 } compute{ pipeline dispatch13 } failed", "the second of three buffers fails");
    commit(queue, {work(allocator, 4)}, answers);
    expect("compute{ pipeline dispatch4 } commit", "the next commit");
    complete();
    complete();
    check(answers.count == 2 && [answers[0] isKindOfClass:NSError.class] && answers[1] == NSNull.null &&
          [[answers[0] domain] isEqual:MTL4CommandQueueErrorDomain] &&
          [[answers[0] localizedDescription] isEqual:@"thirteen"], "one error, its own, and none for the next");

    [queue waitForEvent:event value:5];
    commit(queue, {work(allocator, 13)});
    calls.clear();
    commit(queue, {work(allocator, 1)});
    expect("wait5 compute{ pipeline dispatch1 } commit", "wait after a commit that failed at the commit");
    commit(queue, {work(allocator, 1)});
    expect("compute{ pipeline dispatch1 } commit", "one wait is one commit's");

    [queue waitForEvent:event value:6];
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) { dispatch([commands computeCommandEncoder], 1); })});
    calls.clear();
    [queue signalEvent:event value:7];
    expect("wait6 signal7 commit", "wait after a commit that failed in its recording");

    // A queue barrier that a failed commit took along.
    commit(queue, {record(allocator, [&](id<MTL4CommandBuffer> commands) {
        auto encoder = kernels(commands);
        dispatch(encoder, 1);
        [encoder barrierAfterStages:MTLStageDispatch beforeQueueStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
        [encoder endEncoding];
    })});
    commit(queue, {work(allocator, 13)});
    calls.clear();
    commit(queue, {work(allocator, 2)});
    expect("compute{ queue-barrier pipeline dispatch2 } commit", "queue barrier after a commit that failed");
    commit(queue, {work(allocator, 2)});
    expect("compute{ pipeline dispatch2 } commit", "one queue barrier is one encoder's");
    drain();
}

// Events within a command buffer hold their place between its encoders.
@protocol HostCommandEvents
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)timeout;
@end
static void events()
{
    auto queue = [device newMTL4CommandQueue];
    auto event = (id<MTLEvent>)[NSObject new];
    commit(queue, {record([device newCommandAllocator], [&](id<MTL4CommandBuffer> commands) {
        auto buffer = (id<HostCommandEvents>)commands;
        if (![(id)commands respondsToSelector:@selector(encodeWaitForEvent:value:timeout:)])
            return;
        [buffer encodeWaitForEvent:event value:1];
        auto encoder = kernels(commands);
        dispatch(encoder, 1);
        [encoder endEncoding];
        [buffer encodeSignalEvent:event value:2];
        [buffer encodeWaitForEvent:event value:3 timeout:100];
        encoder = kernels(commands);
        dispatch(encoder, 2);
        [encoder endEncoding];
    })});
    expect("wait1 compute{ pipeline dispatch1 } signal2 wait3 compute{ pipeline dispatch2 } commit", "events of a command buffer");
    drain();
}

// What system frameworks call on an encoder.
@protocol HostEncoderSPI
- (id)endEncodingAndRetrieveProgramAddressTable;
- (void)setDepthClipModeSPI:(MTLDepthClipMode)mode;
@end
static void encoders()
{
    auto queue = [device newMTL4CommandQueue];
    auto* pass = [MTL4RenderPassDescriptor new];
    pass.renderTargetWidth = pass.renderTargetHeight = 16;
    pass.defaultRasterSampleCount = 1;
    commit(queue, {record([device newCommandAllocator], [&](id<MTL4CommandBuffer> commands) {
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        if ([(id)encoder respondsToSelector:@selector(setDepthClipModeSPI:)])
            [(id<HostEncoderSPI>)encoder setDepthClipModeSPI:MTLDepthClipModeClamp];
        id table = encoder;
        if ([(id)encoder respondsToSelector:@selector(endEncodingAndRetrieveProgramAddressTable)])
            table = [(id<HostEncoderSPI>)encoder endEncodingAndRetrieveProgramAddressTable];
        else
            [encoder endEncoding];
        check(!table, "no program address table");
        encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder endEncoding];
    })});
    expect("render{ clip1 } render{ } commit", "depth clip mode by its other name");
    drain();
}

static void errors()
{
    auto queue = [device newMTL4CommandQueue];
    auto allocator = [device newCommandAllocator];
    const std::pair<NSInteger, NSInteger> codes[] = {
        {MTLCommandBufferErrorTimeout, MTL4CommandQueueErrorTimeout},
        {MTLCommandBufferErrorNotPermitted, MTL4CommandQueueErrorNotPermitted},
        {MTLCommandBufferErrorOutOfMemory, MTL4CommandQueueErrorOutOfMemory},
        {MTLCommandBufferErrorAccessRevoked, MTL4CommandQueueErrorAccessRevoked},
        {MTLCommandBufferErrorInternal, MTL4CommandQueueErrorInternal},
    };
    auto* answers = [NSMutableArray new];
    for (const auto& [from, to] : codes) {
        commit(queue, {work(allocator, 1)}, answers);
        complete([NSError errorWithDomain:MTLCommandBufferErrorDomain code:from userInfo:nil]);
        check([answers.lastObject code] == to && [[answers.lastObject userInfo][NSUnderlyingErrorKey] code] == from, "error of a commit");
    }
    check(answers.count == std::size(codes), "one answer for each error");
    calls.clear();

    auto compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:nil];
    auto* source = [MTL4LibraryDescriptor new];
    source.source = @"not Metal";
    NSError* error = nil;
    check(![compiler newLibraryWithDescriptor:source error:&error] && [error.localizedDescription isEqual:@"line 3"], "compiler error");
    __block unsigned answered = 0;
    __block bool own = false;
    auto done = dispatch_semaphore_create(0);
    auto task = [compiler newLibraryWithDescriptor:source completionHandler:^(id<MTLLibrary> library, NSError* error) {
        ++answered;
        own = !library && [error.localizedDescription isEqual:@"line 3"];
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    [task waitUntilCompleted];
    check(answered == 1 && own && task.status == MTL4CompilerTaskStatusFinished, "compiler error of a task");
}

// A specialization without constants is the function it names, a stitched or specialized one too.
@interface HostLibrary : NSObject
@end
@implementation HostLibrary
- (id)newFunctionWithName:(NSString*)name { return name; }
- (id)newFunctionWithDescriptor:(MTLFunctionDescriptor*)descriptor error:(NSError**)error
{
    return [descriptor.name stringByAppendingString:descriptor.specializedName ?: @"/constants"];
}
@end
static void functions()
{
    auto* named = [MTL4LibraryFunctionDescriptor new];
    named.library = (id<MTLLibrary>)[HostLibrary new];
    named.name = @"kernel";
    auto* one = [MTL4SpecializedFunctionDescriptor new];
    one.functionDescriptor = named;
    one.specializedName = @"/special";
    auto* two = [MTL4SpecializedFunctionDescriptor new];
    two.functionDescriptor = one;
    id made = nil;
    try {
        made = direct4Function(device, two);
    } catch (const std::exception&) {
    }
    check([made isEqual:@"kernel/special"], "specialization of a specialization, without constants");
    two.constantValues = [MTLFunctionConstantValues new];
    bool refused = false;
    try {
        direct4Function(device, two);
    } catch (const std::exception&) {
        refused = true;
    }
    check(refused, "constants for what is not a library function");
}

int main()
{
    @autoreleasepool {
        directrecord::gGate = directrecord::kOff;
        gDirectDeviceState = new DirectDeviceState;
        auto& state = *gDirectDeviceState;
        state.worker = dispatch_queue_create("metal4.worker", DISPATCH_QUEUE_SERIAL);
        state.cleanup = dispatch_queue_create("metal4.cleanup", DISPATCH_QUEUE_SERIAL);
        state.callbacks = dispatch_queue_create("metal4.callbacks", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
        piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        committed = [NSMutableArray new];
        device = [HostDevice alloc];
        tables();
        lifetimes();
        frames();
        failedCommits();
        events();
        encoders();
        errors();
        functions();
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        return failures != 0;
    }
}
