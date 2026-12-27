/* SPDX-License-Identifier: MIT */
// The production layout walk, ARC index and lookup counters with local storage only.
#import <Foundation/Foundation.h>
#include <atomic>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include "HandleTable.hpp"
#include "MappedCopy.hpp"

using IOSurfaceID = uint32_t;
#include "ranges.inc"
namespace native = piano::a830;
namespace piano::a830 { inline constexpr unsigned buffer_slots = 31; }
@protocol MTLHeap @end
@protocol MTLBuffer @end
@interface NAMDirectBuffer : NSObject <MTLBuffer>
@property(readonly) const void* contents;
@property NSUInteger length;
@end
@implementation NAMDirectBuffer
- (const void*)contents { return nullptr; }
@end

@interface NAMDirectTexture : NSObject {
@public
    DirectRange range;
    native::HandleID handle;
}
@property id<MTLHeap> heap;
@property id<MTLBuffer> buffer;
@property NAMDirectTexture* parentTexture;
- (DirectRange)directRange;
- (uint64_t)argumentID;
@end
struct Memory { std::vector<DirectRange> ranges; };
struct DirectResidentSet { std::shared_ptr<Memory> memory; bool queue; };
static DirectRange directAllocationRange(id obj) { return [obj directRange]; }
static bool directIsHeap(id obj) { return [obj conformsToProtocol:@protocol(MTLHeap)]; }
#include "index.inc"
@implementation NAMDirectTexture
- (DirectRange)directRange { return range; }
- (uint64_t)argumentID { return handle.get(native::HandleKind::texture); }
- (void)dealloc { directForgetArgumentTexture(self); }
@end

// Match the reflected ivars, including padded array and pointee strides.
@class NAMDirectStructType, NAMDirectArrayType, NAMDirectPointerType;
using NAMDirectTextureReferenceType = NSObject;
@interface NAMDirectStructMember : NSObject {
@public
    NSUInteger _offset;
    NAMDirectTextureReferenceType* _textureReferenceType;
    NAMDirectStructType* _structType;
    NAMDirectArrayType* _arrayType;
    NAMDirectPointerType* _pointerType;
}
@end
@interface NAMDirectStructType : NSObject {
@public
    NSArray<NAMDirectStructMember*>* _members;
}
@end
@interface NAMDirectArrayType : NSObject {
@public
    NSUInteger _arrayLength, _stride;
    NAMDirectTextureReferenceType* _elementTextureReferenceType;
    NAMDirectStructType* _elementStructType;
    NAMDirectArrayType* _elementArrayType;
    NAMDirectPointerType* _elementPointerType;
}
@end
@interface NAMDirectPointerType : NSObject {
@public
    NSUInteger _dataSize;
    NAMDirectStructType* _elementStructType;
    NAMDirectArrayType* _elementArrayType;
}
@end
constexpr int MTLBindingTypeBuffer = 0;
@interface NAMDirectArgument : NSObject {
@public
    struct { unsigned type, index; bool used; uint64_t data_size; } binding;
    NAMDirectPointerType* pointerType;
    NAMDirectStructType* structType;
}
@end
@implementation NAMDirectStructMember @end
@implementation NAMDirectStructType @end
@implementation NAMDirectArrayType @end
@implementation NAMDirectPointerType @end
@implementation NAMDirectArgument @end
using NAMDirectFunction = NSArray<NAMDirectArgument*>;
static auto directFunctionStageReflection(NAMDirectFunction* rows) { return rows; }
#include "lookup.inc"

static int checks, errors;
static void check(bool ok, const char* name)
{
    ++checks;
    if (!ok) {
        ++errors;
        fprintf(stderr, "FAIL %s\n", name);
    }
}

static void layouts()
{
    auto* member = [NAMDirectStructMember new];
    member->_offset = 8;
    member->_textureReferenceType = [NSObject new];
    auto* bag = [NAMDirectStructType new];
    bag->_members = @[member];
    auto* arg = [NAMDirectArgument new];
    arg->binding = {MTLBindingTypeBuffer, 3, true, 24};
    auto* ptr = [NAMDirectPointerType new];
    ptr->_elementStructType = bag;
    ptr->_dataSize = 24;
    arg->pointerType = ptr;
    uint64_t words[] = {999, 0, 101, 0, 0, 102, 0};
    NSData* bytes = [NSData dataWithBytes:words length:sizeof(words)];
    auto scan = [&](NSArray* rows, DirectBoundArguments at) {
        std::vector<uint64_t> seen;
        auto handles = directArgumentHandles(rows);
        directCountUnreachable(*handles, [&](unsigned slot) {
            check(slot == 3, "buffer index");
            return at;
        }, [&](uint64_t value) { seen.push_back(value); return true; }, gDirectReach.unreachableKernel);
        return seen;
    };
    auto unread = gDirectReach.unread.load();
    scan(nil, {});
    check(gDirectReach.unread == unread + 1, "reflection failure is unread");
    unread = gDirectReach.unread.load();
    check(scan(@[arg], {nil, bytes, 8}) == std::vector<uint64_t>{101, 102}, "second pointed-to structure");
    check(gDirectReach.unread == unread, "two complete records");
    check(scan(@[arg], {nil, [NSData dataWithBytes:words length:sizeof(words) - 1], 8}).size() == 1, "partial trailing record skipped");
    ptr->_dataSize = 0;
    check(scan(@[arg], {nil, bytes, 8}).size() == 1 && gDirectReach.unread == unread + 1, "unknown stride");
    ptr->_dataSize = 24;
    words[5] = 0;
    scan(@[arg], {nil, [NSData dataWithBytes:words length:sizeof(words)], 8});
    check(gDirectReach.unread == unread + 2, "unidentified tail is not an empty argument");
    auto* array = [NAMDirectArrayType new];
    array->_stride = 24;
    array->_arrayLength = 2;
    array->_elementStructType = bag;
    auto* nested = [NAMDirectStructMember new];
    nested->_arrayType = array;
    arg->pointerType = nil;
    arg->structType = [NAMDirectStructType new];
    arg->structType->_members = @[nested];
    arg->binding.data_size = 48;
    check(scan(@[arg], {nil, bytes, 8}) == std::vector<uint64_t>{101, 102}, "fixed array, padding and offset");
    unread = gDirectReach.unread.load();
    scan(@[arg], {nil, bytes, UINT64_MAX});
    check(gDirectReach.unread == unread + 2, "offset outside mapping");
    scan(@[arg], {[NAMDirectBuffer new], nil, 0});
    check(gDirectReach.unread == unread + 4, "private binding");
    scan(@[arg], {});
    check(gDirectReach.unread == unread + 6, "unbound argument unavailable");
    array->_stride = UINT64_MAX;
    check(scan(@[arg], {nil, bytes, 8}) == std::vector<uint64_t>{101} && gDirectReach.unread == unread + 7,
          "nested offset does not wrap");
    nested->_arrayType = nil;
    nested->_pointerType = ptr;
    scan(@[arg], {nil, bytes, 8});
    check(gDirectReach.unread == unread + 8, "nested pointer not followed");
    check(!gDirectReach.empty && !gDirectReach.unreachableKernel, "unavailable is not empty or missing");
}
int main()
{
    @autoreleasepool { layouts(); }
    printf("preview host %d checks, %d failed\n", checks, errors);
    return errors != 0;
}
