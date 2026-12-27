/* SPDX-License-Identifier: MIT */
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <array>
#include <atomic>
#include <cassert>
#include <stdexcept>
#include <utility>
#include <vector>

namespace native {
constexpr size_t buffer_slots = 31, texture_slots = 128, sampler_slots = 16;
}
namespace piano::direct {
enum class FailureReason { dispatch_texture_unbindable, dispatch_buffer_unbindable };
void record_failure(FailureReason, const char*) { assert(false); }
}
@interface NAMDirectObject : NSObject
@property(strong) id<MTLDevice> device;
@property(copy) NSString* label;
@end
@implementation NAMDirectObject
@end
@class NAMDirectTexture, NAMDirectSampler, NAMDirectTable;
@interface NAMDirectBuffer : NSObject
@property unsigned word;
@end
@implementation NAMDirectBuffer
@end
#include "binding.inc"

@interface Stages : NSObject {
@public
    std::array<NAMDirect4ArgumentTable*, 2> _tables;
    bool failed;
}
@end
@implementation Stages
- (void)fail:(NSString*)reason { failed = true; }
#include "stage.inc"
@end

@interface NAMDirectComputeEncoder : NSObject
@property unsigned word;
@end
@implementation NAMDirectComputeEncoder
- (void)setBuffer:(NAMDirectBuffer*)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    assert(index == 0 && (!buffer || offset == 4));
    self.word = buffer.word;
}
- (void)setTexture:(NAMDirectTexture*)t atIndex:(NSUInteger)i { assert(false); }
- (void)setSamplerState:(NAMDirectSampler*)s atIndex:(NSUInteger)i { assert(false); }
@end
struct Replay {
    NAMDirectComputeEncoder* compute = [NAMDirectComputeEncoder new];
    Direct4Bound bound[1];
    const Direct4Bindings* bindings = nullptr;
    bool failed = false;
    void fail(const char*) { failed = true; }
#include "kernel.inc"
};

@interface NAMDirectComputePipeline : NSObject
@end
@implementation NAMDirectComputePipeline
@end
@interface Receiver : NSObject
@end
@implementation Receiver
- (MTLFunctionType)functionType { return MTLFunctionTypeKernel; }
- (id<MTLFunction>)newFunctionWithName:(NSString*)name
{
    return [name isEqual:@"step"] ? (id<MTLFunction>)self : nil;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d
                  options:(MTLPipelineOption)opts reflection:(MTLComputePipelineReflection**)reflection error:(NSError**)error
{
    assert(d.computeFunction == (id)self && d.requiredThreadsPerThreadgroup.width == 8);
    return (id<MTLComputePipelineState>)[NAMDirectComputePipeline new];
}
@end
#include "pipeline.inc"

int main()
{
    @autoreleasepool {
        auto* receiver = [Receiver new];
        auto device = (id<MTLDevice>)receiver;
        auto* function = [MTL4LibraryFunctionDescriptor new];
        function.library = (id<MTLLibrary>)receiver;
        function.name = @"step";
        auto* pipeline = [MTL4ComputePipelineDescriptor new];
        pipeline.computeFunctionDescriptor = function;
        pipeline.requiredThreadsPerThreadgroup = MTLSizeMake(8, 1, 1);
        assert(direct4ComputePipeline(device, pipeline, nil));
        for (MTL4PipelineDescriptor* d in @[[MTL4TileRenderPipelineDescriptor new], [MTL4MeshRenderPipelineDescriptor new]]) {
            bool fallback = false;
            try { direct4RenderDescriptor(d); }
            catch (const std::invalid_argument&) { fallback = true; }
            assert(fallback && direct4RenderDescriptor([MTL4RenderPipelineDescriptor new]));
        }

        auto* d = [MTL4ArgumentTableDescriptor new];
        d.maxBufferBindCount = 1;
        d.supportAttributeStrides = YES;
        auto* table = [[NAMDirect4ArgumentTable alloc] initWithDescriptor:d device:device];
        [table setAddress:0x1004 attributeStride:24 atIndex:0];
        auto* encoder = [Stages new];
        [encoder setArgumentTable:table atStages:MTLRenderStageVertex | MTLRenderStageFragment |
                                                 MTLRenderStageTile | MTLRenderStageObject | MTLRenderStageMesh];
        [encoder setArgumentTable:nil atStages:MTLRenderStageFragment | MTLRenderStageTile];
        auto slot = table->_buffers[0];
        Direct4Bindings::Buffer buffer{[NAMDirectBuffer new], NSUInteger(slot.value - 0x1000), slot.stride};
        buffer.buffer.word = 37;
        Direct4Bindings bindings{1, 0, 0, &buffer};
        Replay replay;
        replay.bindKernel(bindings);
        const bool renderOK = !encoder->failed && encoder->_tables[0] == table && !encoder->_tables[1];
        const bool computeOK = !replay.failed && replay.compute.word == 37 && table->_buffers[0].stride == 24;
        printf("pipeline=1 fallbacks=2 mixed-stages=%d compute=%d\n", renderOK, computeOK);
        replay.bindKernel({});
        return !(renderOK && computeOK && !replay.compute.word);
    }
}
