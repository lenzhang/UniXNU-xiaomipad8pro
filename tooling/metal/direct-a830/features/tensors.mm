/* SPDX-License-Identifier: MIT */
// Host buffers only. No Metal device, allocation service or queue.
#import <Metal/Metal.h>
#include <array>
#include <cassert>
#include <stdexcept>
#include <vector>
#include "DirectFailureAccounting.hpp"
#include "MappedCopy.hpp"
namespace native = piano::a830;

static unsigned failures;
void piano::direct::record_failure(FailureReason, const char*) noexcept { ++failures; }
struct DirectRange {
    size_t offset, length;
    DirectRange region(size_t start, size_t size) const { return {start, size}; }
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

@interface NAMDirectBuffer : NAMDirectResource <MTLBuffer>
@property(strong) NSMutableData* bytes;
@end
@implementation NAMDirectBuffer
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

int main()
{
    @autoreleasepool {
        auto* device = [Device new];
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
        for (auto type : {MTLTensorDataTypeMetalFloat8E4M3, MTLTensorDataTypeMetalFloat8E5M2, MTLTensorDataTypeMetalFloat8UE8M0,
                          MTLTensorDataTypeInt4, MTLTensorDataTypeUInt2}) {
            d.dataType = type;
            auto plane = [device newTensorWithDescriptor:d error:&error];
            const size_t bytes = type == MTLTensorDataTypeUInt2 ? 8 : type == MTLTensorDataTypeInt4 ? 16 : 32;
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
