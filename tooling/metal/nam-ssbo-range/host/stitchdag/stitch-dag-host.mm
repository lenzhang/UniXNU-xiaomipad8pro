// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include "stitch-compiler-trace.h"
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

@protocol StitchingDevice
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag functions:(NSArray<id<MTLFunction>> *)functions
                             error:(NSError **)error;
- (void)newLibraryWithDAG:(NSString *)dag functions:(NSArray<id<MTLFunction>> *)functions
       completionHandler:(MTLNewLibraryCompletionHandler)handler;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(MTLStitchedLibraryDescriptor *)descriptor
                                             error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                         destinationBinaryArchive:(id<MTLBinaryArchive>)archive error:(NSError **)error;
@end

@protocol LibraryBytes
- (const uint8_t *)bytes;
- (size_t)length;
@end

@interface NSObject (AppleFunctionBitcode)
- (dispatch_data_t)bitcodeData;
@end

// A function wrapper with the bitcode accessor used by MetalTools functions.
@interface StitchFunctionProxy : NSObject
@property(nonatomic, strong) id wrapped;
@end

@implementation StitchFunctionProxy
- (dispatch_data_t)bitcodeData { return [self.wrapped bitcodeData]; }
@end

static void require(bool condition, NSString *check, NSError *error = nil) {
    if (!condition) {
        fprintf(stderr, "FAIL %s%s%s\n", check.UTF8String, error ? ": " : "",
                error ? error.localizedDescription.UTF8String : "");
        exit(1);
    }
}

static MTLFunctionStitchingInputNode *input(NSUInteger index) {
    return [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:index];
}

static MTLFunctionStitchingFunctionNode *node(NSString *name, NSArray *arguments) {
    return [[MTLFunctionStitchingFunctionNode alloc] initWithName:name arguments:arguments controlDependencies:@[]];
}

static MTLFunctionStitchingGraph *graph(NSString *name, bool deep) {
    auto sum = node(@"sum2", @[input(0), input(1)]);
    auto product = node(@"product2", @[sum, input(2)]);
    return [[MTLFunctionStitchingGraph alloc] initWithFunctionName:name
                                                         nodes:deep ? @[sum, product] : @[sum]
                                                    outputNode:deep ? node(@"sum2", @[product, input(3)]) : product
                                                    attributes:@[]];
}

static void appendWord(NSMutableData *request, uint32_t word) {
    uint32_t littleEndian = CFSwapInt32HostToLittle(word);
    [request appendBytes:&littleEndian length:sizeof littleEndian];
}

static NSData *goldenRequest(NSString *dag, NSArray<id<MTLFunction>> *appleFunctions) {
    NSMutableData *request = [NSMutableData data];
    appendWord(request, 0x64616720);
    [request appendData:[dag dataUsingEncoding:NSUTF8StringEncoding]];
    const uint8_t terminator = 0;
    [request appendBytes:&terminator length:1];
    appendWord(request, 0x6e756d66);
    appendWord(request, static_cast<uint32_t>(appleFunctions.count));
    for (id function in appleFunctions) {
        dispatch_data_t bitcode = [function bitcodeData];
        require(bitcode && dispatch_data_get_size(bitcode) > 0, @"Apple function supplies wrapped AIR");
        appendWord(request, 0x62697463);
        appendWord(request, static_cast<uint32_t>(dispatch_data_get_size(bitcode)));
        dispatch_data_apply(bitcode, ^bool(dispatch_data_t, size_t, const void *buffer, size_t size) {
            [request appendBytes:buffer length:size];
            return true;
        });
    }
    for (uint32_t tag : {0x6e756d73u, 0x7074666du, 0x61726964u}) {
        appendWord(request, tag);
        appendWord(request, 0);
    }
    return request;
}

static void checkLibrary(id<MTLLibrary> library, NSError *error) {
    require(library && !error && library.type == MTLLibraryTypeExecutable, @"executable stitched library", error);
    require(library.functionNames.count == 2, @"two stitched function names");
    for (NSString *name in @[@"fused", @"fused4"]) {
        id<MTLFunction> function = [library newFunctionWithName:name];
        require(function && function.functionType == MTLFunctionTypeVisible, name);
    }
}

static void checkAsync(void (^start)(MTLNewLibraryCompletionHandler), bool valid) {
    dispatch_semaphore_t completed = dispatch_semaphore_create(0);
    __block id<MTLLibrary> library = nil;
    __block NSError *error = nil;
    start(^(id<MTLLibrary> result, NSError *failure) {
        library = result;
        error = failure;
        dispatch_semaphore_signal(completed);
    });
    require(dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0,
            @"stitching completion handler ran");
    if (valid) checkLibrary(library, error);
    else require(!library && error, @"async invalid input supplies NSError");
}

static void writeFile(NSData *data, NSString *directory, NSString *filename) {
    NSError *error = nil;
    bool written = [data writeToFile:[directory stringByAppendingPathComponent:filename] options:0 error:&error];
    require(written, filename, error);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 6) {
            fprintf(stderr, "usage: stitch-dag-host NAM TURNIP CACHE INPUT_METALLIB OUTPUT_DIR\n");
            return 2;
        }
        require(dlsym(RTLD_DEFAULT, "host_gpu_calls") != nullptr, @"A830 host simulator loaded");
        using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!plugin) { fprintf(stderr, "FAIL dlopen: %s\n", dlerror()); return 1; }
        auto openDevice = reinterpret_cast<Open>(dlsym(plugin, "native_bridge_metal_open"));
        require(openDevice != nullptr, @"NAM device entry point");
        id<MTLDevice, StitchingDevice> device = openDevice(argv[2], argv[3], 0x4e41, nullptr);
        require(device && !strcmp(object_getClassName(device), "NativeBridgeMetalDevice"), @"bridge device came up");
        Class bridgeClass = object_getClass(device);
        SEL syncDAG = @selector(newLibraryWithDAG:functions:error:);
        Method bridgeDAG = class_getInstanceMethod(bridgeClass, syncDAG);
        Method implementation = class_getInstanceMethod(objc_getClass("NBDeviceMethods"), syncDAG);
        require(bridgeDAG && implementation &&
                method_getImplementation(bridgeDAG) == method_getImplementation(implementation),
                @"bridge installs the DAG compiler method");
        require([device respondsToSelector:@selector(newLibraryWithDAG:functions:completionHandler:)] &&
                [device respondsToSelector:@selector(newLibraryWithStitchedDescriptorSPI:error:)] &&
                [device respondsToSelector:@selector(newDagStringWithGraphs:)], @"stitching selectors available");
        puts("PASS stitching selectors");

        NSError *error = nil;
        NSURL *inputFile = [NSURL fileURLWithPath:@(argv[4])];
        id<MTLLibrary> inputs = [device newLibraryWithURL:inputFile error:&error];
        require(inputs != nil, @"load stitch inputs through NAM", error);
        id<MTLFunction> sum = [inputs newFunctionWithName:@"sum2"];
        id<MTLFunction> product = [inputs newFunctionWithName:@"product2"];
        require(sum && product, @"load sum2 and product2");
        NSArray<id<MTLFunction>> *functions = @[sum, product];
        NSArray *graphs = @[graph(@"fused", false), graph(@"fused4", true)];
        NSString *dag = [device newDagStringWithGraphs:graphs];
        require(dag.length != 0, @"inherited DAG graph serialization");

        id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
        require(apple != nil, @"Apple host Metal device");
        id<MTLLibrary> appleInputs = [apple newLibraryWithURL:inputFile error:&error];
        require(appleInputs != nil, @"load stitch inputs through Apple Metal", error);
        id<MTLFunction> appleSum = [appleInputs newFunctionWithName:@"sum2"];
        id<MTLFunction> appleProduct = [appleInputs newFunctionWithName:@"product2"];
        require(appleSum && appleProduct, @"load Apple reference functions");
        NSData *golden = goldenRequest(dag, @[appleSum, appleProduct]);

        NSString *out = @(argv[5]);
        id<MTLLibrary> stitched = [device newLibraryWithDAG:dag functions:functions error:&error];
        checkLibrary(stitched, error);
        writeFile(golden, out, @"golden.request");
        require(stitchHostLastRequest() != nil, @"capture the type 14 XPC request");
        writeFile(stitchHostLastRequest(), out, @"dag.request");
        require([stitchHostLastRequest() isEqualToData:golden], @"direct DAG bytes match the independently encoded request");
        id<LibraryBytes> storage = (id<LibraryBytes>)stitched;
        writeFile([NSData dataWithBytes:storage.bytes length:storage.length], out, @"bridge.metallib");
        puts("PASS direct DAG and golden request");

        MTLStitchedLibraryDescriptor *descriptor = [MTLStitchedLibraryDescriptor new];
        descriptor.functionGraphs = graphs;
        descriptor.functions = functions;
        stitchHostSetReply(Real);
        stitched = [device newLibraryWithStitchedDescriptor:descriptor error:&error];
        checkLibrary(stitched, error);
        require([stitchHostLastRequest() isEqualToData:golden], @"descriptor request matches direct DAG request");
        writeFile(stitchHostLastRequest(), out, @"descriptor.request");
        puts("PASS descriptor request");

        stitched = [device newLibraryWithStitchedDescriptorSPI:descriptor error:&error];
        checkLibrary(stitched, error);
        puts("PASS descriptor SPI");

        stitched = [device newLibraryWithStitchedDescriptor:descriptor destinationBinaryArchive:nil error:&error];
        checkLibrary(stitched, error);
        puts("PASS descriptor destination archive selector");

        checkAsync(^(MTLNewLibraryCompletionHandler handler) {
            [device newLibraryWithStitchedDescriptor:descriptor completionHandler:handler];
        }, true);
        puts("PASS async descriptor");

        StitchFunctionProxy *proxy = [StitchFunctionProxy new];
        proxy.wrapped = sum;
        stitchHostSetReply(Real);
        stitched = [device newLibraryWithDAG:dag functions:@[(id<MTLFunction>)proxy, product] error:&error];
        checkLibrary(stitched, error);
        require([stitchHostLastRequest() isEqualToData:golden], @"wrapped-function bitcode matches");
        puts("PASS wrapped function");

        for (NSString *name in @[@"fused", @"fused4"]) {
            NSString *kernel = [name isEqualToString:@"fused"] ? @"stitch_caller" : @"stitch_caller4";
            MTLComputePipelineDescriptor *compute = [MTLComputePipelineDescriptor new];
            compute.computeFunction = [inputs newFunctionWithName:kernel];
            require(compute.computeFunction != nil, kernel);
            MTLLinkedFunctions *links = [MTLLinkedFunctions linkedFunctions];
            links.privateFunctions = @[[stitched newFunctionWithName:name]];
            compute.linkedFunctions = links;
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:compute
                                                                                      options:0 reflection:nil error:&error];
            require(pipeline && !error, kernel, error);
        }
        puts("PASS candidate pipelines link both visible functions");

        checkAsync(^(MTLNewLibraryCompletionHandler handler) {
            [device newLibraryWithDAG:dag functions:functions completionHandler:handler];
        }, true);
        puts("PASS async DAG");
        checkAsync(^(MTLNewLibraryCompletionHandler handler) {
            [device newLibraryWithDAG:@"" functions:functions completionHandler:handler];
        }, false);
        puts("PASS async invalid DAG");

        stitchHostSetReply(Real);
        stitched = [device newLibraryWithDAG:@"" functions:functions error:&error];
        require(!stitched && error && !stitchHostLastRequest(), @"empty DAG supplies NSError without compiling");
        puts("PASS empty DAG");

        error = nil;
        stitched = [device newLibraryWithDAG:dag functions:@[] error:&error];
        require(!stitched && error && !stitchHostLastRequest(), @"empty function list supplies NSError without compiling");
        puts("PASS empty functions");

        Class bridgeFunction = objc_getClass("NBFunction");
        require(bridgeFunction != Nil, @"bridge function class");
        id<MTLFunction> noBitcode = [bridgeFunction new];
        error = nil;
        stitched = [device newLibraryWithDAG:dag functions:@[sum, noBitcode] error:&error];
        require(!stitched && error && !stitchHostLastRequest(), @"missing bitcode supplies NSError without compiling");
        puts("PASS missing bitcode");

        stitchHostSetReply(CompileFailure);
        error = nil;
        stitched = [device newLibraryWithDAG:dag functions:functions error:&error];
        require(!stitched && [error.domain isEqualToString:MTLLibraryErrorDomain] &&
                [error.localizedDescription containsString:@"host test compiler refusal"], @"compiler error propagated", error);
        puts("PASS compiler refusal");

        stitchHostSetReply(BadMetallib);
        error = nil;
        stitched = [device newLibraryWithDAG:dag functions:functions error:&error];
        require(!stitched && error, @"invalid compiled metallib supplies NSError");
        puts("PASS compiled metallib load refusal");
    }
    return 0;
}
