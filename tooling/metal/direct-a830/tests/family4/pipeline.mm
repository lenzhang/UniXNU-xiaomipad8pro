/* SPDX-License-Identifier: MIT */
// Exercise the device's compute factories with no device driver. The test
// supplies the compiler's result and its independently optional reflection.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <algorithm>
#include <string>
#include "Entries.inc"
#include <cstdio>
#include "piano_a830_direct.hpp"

namespace native = piano::a830;
namespace piano::a830 { struct DirectShaderArchiveAccess {}; }
namespace piano::direct { enum class FailureReason { dispatch_variant_failed }; }

@interface NAMDirectObject : NSObject
@property(nonatomic, weak) id<MTLDevice> device;
@end
@implementation NAMDirectObject
@end
@interface NAMDirectFunction : NAMDirectObject
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic, copy) NSString* name;
@property(nonatomic, strong) NSData* libraryBytes;
@end
@implementation NAMDirectFunction
@end
@interface NAMDirectDynamicLibrary : NAMDirectObject
@end
@implementation NAMDirectDynamicLibrary
@end

@interface NAMDirectArgument : NSObject
@property(nonatomic) MTLArgumentType type;
@property(nonatomic) NSUInteger index, arrayLength;
@property(nonatomic) MTLBindingAccess access;
@end
@implementation NAMDirectArgument
@end
@interface NAMDirectComputeReflection : MTLComputePipelineReflection
@property(nonatomic, copy) NSArray<NAMDirectArgument*>* entries;
@end
@implementation NAMDirectComputeReflection
@end
static NAMDirectComputeReflection* metadata;
static auto directComputePipelineReflection(MTLComputePipelineDescriptor*) { return metadata; }
static int directArgumentHandles(NSArray*) { return 0; }

@interface NAMDirectComputePipeline : NAMDirectObject {
@public
    std::array<bool, native::texture_slots> readOnlyTextures;
    std::array<bool, native::buffer_slots> readOnlyBuffers;
}
@property(nonatomic, strong) NAMDirectFunction* function;
@property(nonatomic) BOOL supportIndirectCommandBuffers;
@property(nonatomic) int argumentHandles;
@property(nonatomic, copy) NSArray *linkedFunctions, *privateFunctions, *binaryFunctions, *preloadedLibraries;
@property(nonatomic, copy) NSString* label;
@property(nonatomic, copy) NSData* tileInputs;
@end
@implementation NAMDirectComputePipeline
- (void)queryInfoWithMaxThreads:(uint32_t)threads archive:(const native::DirectShaderArchiveAccess&)archive
{
    // Use Direct's metadata reader on the linked fixture. There is no
    // native A830 compiler in this test.
    bool found = false;
    const bool valid = forEachMetallibEntry(self.function.libraryBytes, [&](const std::string& name, int type) {
        found = type == 2 && name == self.function.name.UTF8String;
        return !found;
    });
    if (!valid || !found)
        throw std::invalid_argument("missing kernel export");
}
@end

static void verifyObject(NAMDirectObject* object, Class type, id<MTLDevice> device)
{
    if (object && (![object isKindOfClass:type] || object.device != device))
        throw std::invalid_argument("foreign object");
}
static native::DirectShaderArchiveAccess directPipelineArchive(id, MTLPipelineOption, NSArray*) { return {}; }
static NSString* directFunctionDiagnosticName(id) { return @"fixture"; }
static void directSanitizeToken(char* out, size_t, NSString*, const char*) { *out = 0; }
struct DirectPipelineCreateScope { explicit DirectPipelineCreateScope(int) {} void failed(bool) {} };
static struct Stats { bool statsEnabled = true; unsigned pipelineErrors = 0; } stats, *gDirectDeviceState = &stats;

template<class Result, class Fn>
static Result makeMetal(NSError** error, NSString* domain, piano::direct::FailureReason, const char*, Fn fn)
{
    try {
        if (error) *error = nil;
        return (id)fn();
    } catch (const std::exception& e) {
        if (error) *error = [NSError errorWithDomain:domain code:1 userInfo:@{NSLocalizedDescriptionKey:@(e.what())}];
        return nil;
    }
}

static NAMDirectComputePipeline* makeDirectComputePipeline(id<MTLDevice>, MTLComputePipelineDescriptor*,
                                                           const native::DirectShaderArchiveAccess&, NSData* tileInputs = nil);
#include "Creation.inc"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@interface Host : NSObject <MTLDevice>
@end
@implementation Host
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
#include "Methods.inc"
@end
#pragma clang diagnostic pop

static void require(bool ok, const char* message)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", message);
        exit(1);
    }
}
#include "cases/180-legacy-feature-sets.inc"

static NAMDirectArgument* texture(NSUInteger slot, NSUInteger length, MTLBindingAccess access)
{
    auto* arg = [NAMDirectArgument new];
    arg.type = MTLArgumentTypeTexture;
    arg.index = slot;
    arg.arrayLength = length;
    arg.access = access;
    return arg;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        require(argc == 3, "full panel and capture-only libraries");
        NSData* full = [NSData dataWithContentsOfFile:@(argv[1])];
        NSData* partial = [NSData dataWithContentsOfFile:@(argv[2])];
        require(full.length && partial.length, "offline link");
        Host* device = [Host new];
        dm180(device, nullptr);
        require([device supportsFamily:MTLGPUFamilyApple3] && ![device supportsFamily:MTLGPUFamilyApple4] &&
                ![device supportsFamily:MTLGPUFamilyApple5], "desktop fallback");
        require([device supportsMTL4CommandQueue] && [device supportsMTL4ComputeCommandEncoder] &&
                [device supportsMTL4Compiler] && [device supportsFamily:MTLGPUFamilyMetal4] &&
                ![device supportsTileShaders] && ![device supportsImageBlocks], "API and family independence");

        auto* fn = [NAMDirectFunction new];
        fn.device = device;
        fn.functionType = MTLFunctionTypeKernel;
        fn.name = @"backdrop_capture_tile";
        fn.libraryBytes = partial;
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = (id)fn;
        NSError* error = nil;
        MTLComputePipelineReflection* info = nil;
        const auto create = [&] {
            return (NAMDirectComputePipeline*)[device newComputePipelineStateWithDescriptor:desc
                options:MTLPipelineOptionBindingInfo reflection:&info error:&error];
        };
        metadata = [NAMDirectComputeReflection new];
        metadata.entries = @[texture(0, 1, MTLBindingAccessReadOnly), texture(1, 1, MTLBindingAccessReadWrite)];
        auto* capture = create();
        require(capture && !error && info == metadata && capture->readOnlyTextures[0] &&
                !capture->readOnlyTextures[1], "capture source and destination");
        fn.name = @"panel_vertical";
        require(!create() && error && !info, "missing export");
        fn.libraryBytes = full;
        for (NSString* name in @[@"backdrop_capture_tile", @"panel_downsample", @"panel_horizontal", @"panel_vertical"]) {
            fn.name = name;
            require(create() && !error && info == metadata, "linked kernel");
        }
        fn.functionType = MTLFunctionTypeFragment;
        require(![device newComputePipelineStateWithDescriptor:desc error:&error] && error, "wrong stage");
        fn.functionType = MTLFunctionTypeKernel;
        require([device newComputePipelineStateWithFunction:(id)fn error:&error] && !error, "retry after failure");
        puts("PASS API, legacy sets, four linked exports, missing export, wrong stage, retry");

        metadata = nil;
        auto* unknown = create();
        require(unknown && !error && !info && !unknown->readOnlyTextures[0] && !unknown->readOnlyTextures[1] &&
                !unknown->readOnlyBuffers[0], "optional reflection unavailable after successful compile");
        require(stats.pipelineErrors == 2, "only real pipeline errors counted");
        puts("PASS absent reflection retains conservative access");

        metadata = [NAMDirectComputeReflection new];
        auto* read = texture(0, 3, MTLBindingAccessReadOnly);
        auto* write = texture(1, 1, MTLBindingAccessWriteOnly);
        for (NSArray* order in @[@[read, write], @[write, read]]) {
            metadata.entries = [order arrayByAddingObject:texture(native::texture_slots - 2, 4, MTLBindingAccessReadOnly)];
            auto* pipeline = create();
            require(pipeline && pipeline->readOnlyTextures[0] && !pipeline->readOnlyTextures[1] &&
                    pipeline->readOnlyTextures[2] && !pipeline->readOnlyTextures[3] &&
                    pipeline->readOnlyTextures.back(), "array slots, overlapping write and end of table");
        }
        puts("PASS reflected texture ranges in both orders");

        for (NSData* bytes in @[partial, full]) {
            fn.libraryBytes = bytes;
            const bool success = bytes == full;
            dispatch_semaphore_t completed = dispatch_semaphore_create(0);
            __block unsigned calls = 0;
            [device newComputePipelineStateWithDescriptor:desc completionHandler:^(id<MTLComputePipelineState> p, NSError* e) {
                require(success ? p && !e : !p && e, "async pipeline result");
                ++calls;
                dispatch_semaphore_signal(completed);
            }];
            require(!dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) &&
                    calls == 1, "pipeline completion");
        }
        puts("PASS asynchronous error and success completions");
    }
}
