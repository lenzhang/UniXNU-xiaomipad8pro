/* SPDX-License-Identifier: MIT */
// Host buffers only. No Metal device, allocation service or queue.
#import <Metal/Metal.h>
#include <array>
#include <deque>
#include "DirectCommandArena.hpp"
#include <cassert>
#include <stdexcept>
#include <vector>
#include "DirectFailureAccounting.hpp"
#include "MappedCopy.hpp"
namespace native = piano::a830;

static unsigned failures;
void piano::direct::record_failure(FailureReason, const char*) noexcept { ++failures; }
struct DirectRange {
    uintptr_t allocation;
    size_t offset, length;
    bool overlaps(DirectRange other) const {
        return allocation == other.allocation && offset < other.offset + other.length && other.offset < offset + length;
    }
    DirectRange region(size_t start, size_t size) const { return {allocation, start, size}; }
};
@interface NAMDirectResource : NSObject
@property(strong) id<MTLDevice> device;
@property MTLResourceOptions resourceOptions;
@property(strong) id<MTLHeap> heap;
@property NSUInteger heapOffset;
@end
@implementation NAMDirectResource
- (uint64_t)argumentID { return uintptr_t((__bridge void*)self); }
- (void)unsupported:(SEL)selector { ++failures; }
- (DirectRange)directRange { return {}; }
@end

namespace render {
struct BufferView { NSMutableData* data; size_t offset, length; };
struct Blit {
    BufferView source, destination;
    uint32_t row_bytes, rows, source_pitch, destination_pitch;
    uint8_t fill;
    bool byte_granular;
};
}
@interface NAMDirectBuffer : NAMDirectResource <MTLBuffer>
@property(strong) NSMutableData* bytes;
@end
@implementation NAMDirectBuffer
- (DirectRange)directRange { return {uintptr_t(self.bytes.mutableBytes), 0, self.length}; }
- (render::BufferView)viewAt:(NSUInteger)start length:(NSUInteger)length
{
    assert(start < self.length && length <= self.length - start);
    return {self.bytes, start, length};
}
- (NSUInteger)length { return self.bytes.length; }
- (void*)contents { return self.resourceOptions & MTLResourceStorageModePrivate ? nullptr : self.bytes.mutableBytes; }
@end

#include "DirectMetal4Tensor.inc"
@interface Device : NSObject <MTLDevice>
@end
@implementation Device
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    auto* b = [NAMDirectBuffer new];
    b.device = self;
    b.bytes = [NSMutableData dataWithLength:length];
    b.resourceOptions = options;
    return b;
}
#include "DirectMetal4TensorDevice.inc"
@end

static MTLTensorExtents* ext(std::initializer_list<NSInteger> values)
{
    return [[MTLTensorExtents alloc] initWithRank:values.size() values:values.begin()];
}

@interface NAMDirectBlitEncoder : NSObject {
@public
    std::vector<render::Blit> ops;
}
@property(strong) id<MTLDevice> device;
@property bool ended;
@property bool failed;
@end
@implementation NAMDirectBlitEncoder
- (void)fail:(NSString*)why { self.failed = true; }
- (void)recordBlit:(const render::Blit&)op source:(id)src destination:(id)dst
{
    assert(src && dst && op.byte_granular && op.source.length == op.row_bytes + (op.rows - 1) * op.source_pitch);
    ops.push_back(op);
}
- (void)execute
{
    assert(!self.failed);
    for (const auto& op : ops)
        for (size_t i = 0; i < op.rows; ++i)
            memcpy(static_cast<char*>(op.destination.data.mutableBytes) + op.destination.offset + i * op.destination_pitch,
                   static_cast<const char*>(op.source.data.bytes) + op.source.offset + i * op.source_pitch, op.row_bytes);
    ops.clear();
}
@end
#include "DirectMetal4TensorBlit.inc"
@class NAMDirectTable, NAMDirectTexture, NAMDirectSampler, NAMDirectCounterHeap;
enum class DirectSamplePoint {};
struct Direct4Replay {
    NAMDirectBlitEncoder* target;
    NAMDirectBlitEncoder* copies() { return target; }
};
#include "record.inc"
@interface Recording : NSObject {
@public
    Direct4Recording* _recording;
    Direct4Part* _part;
    MTLStages _stages;
}
@end
@implementation Recording
- (bool)records { return true; }
#include "copies.inc"
@end

static void copies(Device* device)
{
    auto* d = [MTLTensorDescriptor new];
    d.dataType = MTLTensorDataTypeUInt8;
    d.usage = MTLTensorUsageCompute;
    d.dimensions = ext({3, 2});
    d.strides = ext({1, 5});
    auto b = [device newBufferWithLength:12 options:MTLResourceStorageModeShared];
    auto c = [device newBufferWithLength:12 options:MTLResourceStorageModeShared];
    auto src = [b newTensorWithDescriptor:d offset:1 error:nil];
    auto mid = [c newTensorWithDescriptor:d offset:2 error:nil];
    d.dimensions = ext({6});
    d.strides = nil;
    auto dst = [device newTensorWithDescriptor:d error:nil];
    auto* blit = [NAMDirectBlitEncoder new];
    blit.device = device;
    Direct4Recording recording;
    auto* encoder = [Recording new];
    encoder->_recording = &recording;
    encoder->_part = &recording.parts.emplace_back();
    [encoder copyFromTensor:src sourceOrigin:ext({0, 0}) sourceDimensions:ext({3, 2}) toTensor:mid
          destinationOrigin:ext({0, 0}) destinationDimensions:ext({3, 2})];
    [encoder copyFromTensor:mid sourceOrigin:ext({0, 0}) sourceDimensions:ext({3, 2}) sourcePlane:MTLTensorPlaneTypeData
                   toTensor:dst destinationOrigin:ext({0}) destinationDimensions:ext({6}) destinationPlane:MTLTensorPlaneTypeData];
    assert(encoder->_stages == MTLStageBlit && blit->ops.empty());
    Direct4Replay replay{blit};
    for (auto* op = encoder->_part->first; op; op = op->next)
        op->run(op, replay);
    assert(blit->ops.size() == 3 && blit->ops.front().rows == 2);
    // Simulate an earlier producer writing only after recording and replay.
    memcpy(b.contents, ".abc..def...", 12);
    [blit execute];
    char out[6];
    [dst getBytes:out strides:ext({1}) fromSliceOrigin:ext({0}) sliceDimensions:ext({6})];
    assert(!memcmp(c.contents, "\0\0abc\0\0def\0\0", 12) && !memcmp(out, "abcdef", 6));
    [blit copyFromTensor:dst sourceOrigin:ext({0}) sourceDimensions:ext({5}) toTensor:dst
       destinationOrigin:ext({1}) destinationDimensions:ext({5})];
    assert(blit->ops.size() == 2);
    [blit execute];
    [dst getBytes:out strides:ext({1}) fromSliceOrigin:ext({0}) sliceDimensions:ext({6})];
    assert(!memcmp(out, "aabcde", 6));
    [blit copyFromTensor:dst sourceOrigin:ext({0}) sourceDimensions:ext({4}) toTensor:dst
       destinationOrigin:ext({1}) destinationDimensions:ext({5})];
    assert(blit.failed && blit->ops.empty());
    puts("recorded copies=2 pitched+reshape=abcdef overlap=aabcde rejected=1");
}

static void scales(Device* device)
{
    auto* d = [MTLTensorDescriptor new];
    d.dimensions = ext({128});
    d.dataType = MTLTensorDataTypeMetalFloat8E4M3;
    d.usage = MTLTensorUsageCompute;
    assert([device tensorSizeAndAlignWithDescriptor:d].align == 128);
    d.auxiliaryPlanes = [MTLTensorAuxiliaryPlaneDescriptorMap new];
    auto* scale = [MTLTensorAuxiliaryPlaneDescriptor new];
    scale.dataType = MTLTensorDataTypeMetalFloat8UE8M0;
    scale.blockFactors = ext({32});
    [d.auxiliaryPlanes setDescriptor:scale forPlane:MTLTensorPlaneTypeScales];
    assert(![device tensorSizeAndAlignWithDescriptor:d].size);
    auto* buffers = [MTLTensorBufferAttachments new];
    auto data = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
    auto aux = [device newBufferWithLength:132 options:MTLResourceStorageModeShared];
    [buffers setBuffer:data offset:0 forPlane:MTLTensorPlaneTypeData];
    NSError* error = nil;
    assert(![device newTensorWithDescriptor:d attachments:buffers error:&error] && error);
    auto shortPlane = [device newBufferWithLength:131 options:MTLResourceStorageModeShared];
    [buffers setBuffer:shortPlane offset:128 forPlane:MTLTensorPlaneTypeScales];
    assert(![device newTensorWithDescriptor:d attachments:buffers error:&error] && error);
    [buffers setBuffer:aux offset:128 forPlane:MTLTensorPlaneTypeScales];
    auto a = [device newTensorWithDescriptor:d attachments:buffers error:&error];
    auto b = [device newTensorWithDescriptor:d error:&error];
    assert(a && b && !error && a.allocatedSize == 132 && b.allocatedSize == 132);
    auto plane = a.auxiliaryPlanes.firstObject;
    assert(plane.buffer == aux && plane.bufferOffset == 128 && [plane.blockFactors extentAtDimensionIndex:0] == 32);
    const uint8_t codes[] = {123, 126, 127, 130};
    [a replaceSliceOrigin:ext({0}) sliceDimensions:ext({4}) plane:MTLTensorPlaneTypeScales withBytes:codes strides:ext({1})];
    assert(!memcmp(static_cast<uint8_t*>(aux.contents) + 128, codes, 4) && !static_cast<uint8_t*>(data.contents)[0]);
    auto* blit = [NAMDirectBlitEncoder new];
    blit.device = device;
    [blit copyFromTensor:a sourceOrigin:ext({1}) sourceDimensions:ext({3}) sourcePlane:MTLTensorPlaneTypeScales
                toTensor:b destinationOrigin:ext({0}) destinationDimensions:ext({3}) destinationPlane:MTLTensorPlaneTypeScales];
    [blit execute];
    uint8_t actual[3]{};
    [b getBytes:actual strides:ext({1}) fromSliceOrigin:ext({0}) sliceDimensions:ext({3}) plane:MTLTensorPlaneTypeScales];
    assert(!memcmp(actual, codes + 1, 3));
    puts("FP8 scales=126/127/130 offset=128");
}

int main()
{
    @autoreleasepool {
        auto* device = [Device new];
        copies(device);
        scales(device);
        auto* d = [MTLTensorDescriptor new];
        d.dataType = MTLTensorDataTypeUInt16;
        d.dimensions = ext({4, 3, 2});
        d.strides = ext({1, 6, 24});
        d.usage = MTLTensorUsageCompute;
        d.storageMode = MTLStorageModeShared;
        auto layout = [device tensorSizeAndAlignWithDescriptor:d];
        assert(layout.size == 80 && layout.align == 2);
        auto b = [device newBufferWithLength:88 options:MTLResourceStorageModeShared];
        NSError* error = nil;
        assert(![b newTensorWithDescriptor:d offset:10 error:&error] && error.code == MTLTensorErrorInvalidDescriptor);
        auto t = [b newTensorWithDescriptor:d offset:8 error:&error];
        assert(t && !error && t.buffer == b && t.bufferOffset == 8 && t.allocatedSize == 80);
        auto* attachment = [MTLTensorBufferAttachments new];
        [attachment setBuffer:b offset:8 forPlane:MTLTensorPlaneTypeData];
        auto alias = [device newTensorWithDescriptor:d attachments:attachment error:&error];
        assert(alias.buffer == b && alias.bufferOffset == 8);
        d.dimensions = ext({3});
        d.strides = nil;
        assert(t.dimensions.rank == 3 && t.strides.rank == 3);
        const uint16_t src[] = {1, 2, 3, 99, 4, 5, 6, 99, 7, 8, 9, 99, 10, 11, 12};
        auto* origin = ext({1, 1, 0});
        auto* size = ext({3, 2, 2});
        [t replaceSliceOrigin:origin sliceDimensions:size withBytes:src strides:ext({1, 4, 8})];
        auto* data = static_cast<uint16_t*>(b.contents);
        assert(data[11] == 1 && !data[14] && !data[16] && data[43] == 12);
        uint16_t out[12]{};
        [alias getBytes:out strides:ext({1, 3, 6}) fromSliceOrigin:origin sliceDimensions:size plane:MTLTensorPlaneTypeData];
        unsigned sum = 0;
        for (unsigned i = 0; i < 12; ++i) {
            assert(out[i] == i + 1);
            sum += (i + 1) * out[i];
        }
        assert(sum == 650 && !failures);
        [t replaceSliceOrigin:ext({2, 1, 0}) sliceDimensions:size withBytes:src strides:ext({1, 4, 8})];
        assert(failures == 1 && data[12] == 2);
        auto owned = [device newTensorWithDescriptor:d error:&error];
        assert(owned && !owned.buffer && !owned.strides && owned.allocatedSize == 6);
        [owned replaceSliceOrigin:ext({0}) sliceDimensions:ext({3}) plane:MTLTensorPlaneTypeData withBytes:src strides:ext({1})];
        [owned getBytes:out strides:ext({1}) fromSliceOrigin:ext({1}) sliceDimensions:ext({2})];
        assert(out[0] == 2 && out[1] == 3);
        d.dimensions = ext({});
        assert([device tensorSizeAndAlignWithDescriptor:d].size == 2);
        d.dimensions = ext({NSIntegerMax, 2});
        assert(![device tensorSizeAndAlignWithDescriptor:d].size);
        d.dimensions = ext({32});
        for (auto type : {MTLTensorDataTypeMetalFloat8E4M3, MTLTensorDataTypeMetalFloat8E5M2, MTLTensorDataTypeMetalFloat4E2M1,
                          MTLTensorDataTypeInt4, MTLTensorDataTypeUInt2}) {
            d.dataType = type;
            auto plane = [device newTensorWithDescriptor:d error:&error];
            const size_t bytes = type == MTLTensorDataTypeUInt2 ? 8 : (type == MTLTensorDataTypeInt4 || type == MTLTensorDataTypeMetalFloat4E2M1) ? 16 : 32;
            assert(plane && plane.allocatedSize == bytes);
            uint8_t ramp[32], copy[32]{};
            for (unsigned i = 0; i < 32; ++i)
                ramp[i] = 255 - i;
            [plane replaceSliceOrigin:ext({0}) sliceDimensions:d.dimensions withBytes:ramp strides:ext({1})];
            [plane getBytes:copy strides:ext({1}) fromSliceOrigin:ext({0}) sliceDimensions:d.dimensions];
            assert(!memcmp(copy, ramp, bytes) && (bytes == 32 || copy[bytes] == 0));
        }
        assert(failures == 1);
        puts("tensor view=80 checksum=650 scalar=2 packed round trips=5");
    }
}
