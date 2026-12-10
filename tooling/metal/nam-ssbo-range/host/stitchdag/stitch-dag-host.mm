// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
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

@protocol ComputePipelineICB <NSObject>
- (BOOL)supportIndirectCommandBuffers;
- (BOOL)supportsIndirectCommandBuffers;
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

static dispatch_data_t libraryData(id<MTLLibrary> library) {
    id<LibraryBytes> storage = (id<LibraryBytes>)library;
    return dispatch_data_create(storage.bytes, storage.length, nullptr, ^{ (void)storage; });
}

static void checkBitcode(id<MTLFunction> function) {
    dispatch_data_t air = [(id)function bitcodeData];
    require(air && dispatch_data_get_size(air) > 0, function.name ?: @"function with wrapped AIR");
}

static void dispatchKernel(id<MTLDevice> device, id<MTLLibrary> inputs, id<MTLLibrary> stitched,
                           NSString *kernel, NSString *function, bool readback, float expected) {
    NSError *error = nil;
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = [inputs newFunctionWithName:kernel];
    auto links = [MTLLinkedFunctions linkedFunctions];
    id<MTLFunction> helper = [stitched newFunctionWithName:function];
    require(descriptor.computeFunction && helper, @"stitched pipeline functions");
    links.privateFunctions = @[helper];
    descriptor.linkedFunctions = links;
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithDescriptor:descriptor options:0 reflection:nil error:&error];
    require(pipeline && !error, @"create stitched compute pipeline", error);

    float values[] = {2.0f, 4.0f};
    auto in = [device newBufferWithBytes:values length:sizeof values options:MTLResourceStorageModeShared];
    auto out = [device newBufferWithLength:sizeof(float) options:MTLResourceStorageModeShared];
    auto command = [[device newCommandQueue] commandBuffer];
    auto encoder = [command computeCommandEncoder];
    require(in && out && command && encoder, @"stitched compute resources");
    *static_cast<float *>(out.contents) = -100.0f;
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:out offset:0 atIndex:0];
    [encoder setBuffer:in offset:0 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted, @"stitched compute submission", command.error);
    if (readback) {
        const float result = *static_cast<const float *>(out.contents);
        require(result == expected, [NSString stringWithFormat:@"%@ output %g, expected %g", kernel, result, expected]);
    }
}

static void checkSourceStitching(id<MTLDevice, StitchingDevice> device, id<MTLLibrary> inputs,
                                 id<MTLDevice> apple, id<MTLLibrary> appleInputs, id<MTLFunction> product,
                                 id<MTLFunction> sum) {
    NSString *name = @"constant_0000000000000000_f";
    NSString *plain = @"#include <metal_stdlib>\nusing namespace metal;\n"
                       "[[stitchable]] float constant_0000000000000000_f(float a) { return a + 3.0f; }\n"
                       "[[stitchable]] float unrelated(float a) { return a - 2.0f; }\n";
    NSString *generic = @"#include <metal_stdlib>\nusing namespace metal;\n"
                         "constant float delta [[function_constant(7)]];\n"
                         "[[stitchable]] float constant_0000000000000000_f(float a) { return a + delta; }\n";
    NSError *error = nil;
    stitchHostSetReply(OmitSourceBitcodeSizes);
    id<MTLLibrary> plainLibrary = [device newLibraryWithSource:plain options:nil error:&error];
    stitchHostSetReply(Real);
    require(plainLibrary && !error, @"compile source with optional AIR size tags omitted", error);
    id<MTLFunction> ordinary = [plainLibrary newFunctionWithName:name];
    checkBitcode(ordinary);
    checkBitcode([plainLibrary newFunctionWithName:@"unrelated"]);

    id<MTLLibrary> genericLibrary = [device newLibraryWithSource:generic options:nil error:&error];
    require(genericLibrary && !error, @"compile generic source synchronously", error);
    float byIndex = 7.0f;
    auto values = [MTLFunctionConstantValues new];
    [values setConstantValue:&byIndex type:MTLDataTypeFloat atIndex:7];
    id<MTLFunction> indexed = [genericLibrary newFunctionWithName:name constantValues:values error:&error];
    require(indexed && !error, @"specialize source by index", error);
    checkBitcode(indexed);

    dispatch_semaphore_t completed = dispatch_semaphore_create(0);
    __block id<MTLLibrary> asyncLibrary = nil;
    [device newLibraryWithSource:generic options:nil completionHandler:^(id<MTLLibrary> library, NSError *failure) {
        require(library && !failure, @"compile generic source asynchronously", failure);
        asyncLibrary = library;
        dispatch_semaphore_signal(completed);
    }];
    require(dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) == 0,
            @"source completion handler ran");
    auto named = [MTLFunctionConstantValues new];
    float byName = 11.0f;
    [named setConstantValue:&byName type:MTLDataTypeFloat withName:@"delta"];
    auto alias = [MTLFunctionDescriptor new];
    alias.name = name;
    alias.specializedName = @"constant_specialized_alias";
    alias.constantValues = named;
    id<MTLFunction> renamed = [asyncLibrary newFunctionWithDescriptor:alias error:&error];
    require(renamed && !error && [renamed.name isEqualToString:alias.specializedName], @"specialize source by name and rename it", error);
    checkBitcode(renamed);

    id<MTLFunction> chainedInput = nil;
    NSArray<id<MTLFunction>> *sourceFunctions = @[ordinary, indexed, renamed];
    const float expected[] = {20.0f, 36.0f, 52.0f};
    for (NSUInteger i = 0; i < sourceFunctions.count; ++i) {
        id<MTLFunction> source = sourceFunctions[i];
        auto helper = node(source.name, @[input(0)]);
        auto output = node(product.name, @[helper, input(1)]);
        auto graph = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"source_fused"
                                                                      nodes:@[helper] outputNode:output attributes:@[]];
        id<MTLLibrary> stitched;
        if (i == 2) {
            auto descriptor = [MTLStitchedLibraryDescriptor new];
            descriptor.functionGraphs = @[graph];
            descriptor.functions = @[source, product];
            stitched = [device newLibraryWithStitchedDescriptor:descriptor error:&error];
        } else {
            NSString *dag = [device newDagStringWithGraphs:@[graph]];
            stitched = [device newLibraryWithDAG:dag functions:@[source, product] error:&error];
        }
        require(stitched && !error, @"stitch source AIR with a function loaded from a metallib", error);
        chainedInput = [stitched newFunctionWithName:@"source_fused"];
        checkBitcode(chainedInput);
        dispatchKernel(device, inputs, stitched, @"source_caller", @"source_fused", false, 0.0f);
        id<MTLLibrary> reference = [apple newLibraryWithData:libraryData(stitched) error:&error];
        require(reference && !error, @"load the candidate's stitched AIR on the host GPU", error);
        dispatchKernel(apple, appleInputs, reference, @"source_caller", @"source_fused", true, expected[i]);
        printf("PASS stitched source case %lu submitted on NAM and executed on host GPU = %g\n",
               (unsigned long)i+1, expected[i]);
    }

    auto first = node(chainedInput.name, @[input(0), input(1)]);
    auto last = node(sum.name, @[first, input(1)]);
    auto graph = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"source_chained"
                                                                  nodes:@[first] outputNode:last attributes:@[]];
    NSString *dag = [device newDagStringWithGraphs:@[graph]];
    id<MTLLibrary> stitched = [device newLibraryWithDAG:dag functions:@[chainedInput, sum] error:&error];
    require(stitched && !error, @"stitch again with the first stitched library", error);
    checkBitcode([stitched newFunctionWithName:@"source_chained"]);
    dispatchKernel(device, inputs, stitched, @"source_chained_caller", @"source_chained", false, 0.0f);
    id<MTLLibrary> reference = [apple newLibraryWithData:libraryData(stitched) error:&error];
    require(reference && !error, @"load chained AIR on the host GPU", error);
    dispatchKernel(apple, appleInputs, reference, @"source_chained_caller", @"source_chained", true, 56.0f);
    puts("PASS chained library submitted on NAM and executed on host GPU = 56");
}

static void checkICB(id<MTLDevice> device, id<MTLLibrary> inputs) {
    NSError *error = nil;
    id<MTLFunction> kernel = [inputs newFunctionWithName:@"icb_value"];
    require(kernel, @"ICB fixture function");
    id<ComputePipelineICB> simple = (id<ComputePipelineICB>)[device newComputePipelineStateWithFunction:kernel error:&error];
    require(simple && !error && [simple respondsToSelector:@selector(supportIndirectCommandBuffers)] &&
            [simple respondsToSelector:@selector(supportsIndirectCommandBuffers)] &&
            ![simple supportIndirectCommandBuffers] && ![simple supportsIndirectCommandBuffers],
            @"function-only pipeline answers both ICB selectors with NO", error);
    auto descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = kernel;
    for (BOOL enabled : {NO, YES}) {
        descriptor.supportIndirectCommandBuffers = enabled;
        id<ComputePipelineICB> pipeline = (id<ComputePipelineICB>)
            [device newComputePipelineStateWithDescriptor:descriptor options:0 reflection:nil error:&error];
        require(pipeline && !error && [pipeline supportIndirectCommandBuffers] == enabled &&
                [pipeline supportsIndirectCommandBuffers] == enabled, @"both ICB selectors reflect the descriptor", error);
    }
    puts("PASS ICB selector aliases for default, disabled and enabled pipelines");
}

static void runMPSGraph(id<MTLDevice> device, bool readback) {
    auto graph = [MPSGraph new];
    NSArray *shape = @[@1, @8, @8, @1];
    auto a = [graph constantWithScalar:3.0 shape:shape dataType:MPSDataTypeFloat32];
    auto b = [graph constantWithScalar:2.0 shape:shape dataType:MPSDataTypeFloat32];
    auto sum = [graph additionWithPrimaryTensor:a secondaryTensor:b name:nil];
    auto output = [graph multiplicationWithPrimaryTensor:sum secondaryTensor:a name:nil];
    auto result = [graph runWithMTLCommandQueue:[device newCommandQueue] feeds:@{}
                                  targetTensors:@[output] targetOperations:nil];
    if (!readback) require(false, @"MPSGraph did not call the bridge DAG selector");
    MPSNDArray *array = result[output].mpsndarray;
    require(array, @"Apple Metal ran the MPSGraph");
    float values[64] = {};
    [array readBytes:values strideBytes:nil];
    for (float value : values) require(value == 15.0f, @"MPSGraph host GPU output is exactly 15");
    puts("PASS MPSGraph host GPU readback (64 values = 15)");
}

static void checkMPSGraphStitch(id<MTLDevice, StitchingDevice> device, Method bridgeDAG) {
    runMPSGraph(MTLCreateSystemDefaultDevice(), true);
    using Stitch = id<MTLLibrary> (*)(id, SEL, NSString *, NSArray<id<MTLFunction>> *, NSError **);
    auto original = reinterpret_cast<Stitch>(method_getImplementation(bridgeDAG));
    method_setImplementation(bridgeDAG, imp_implementationWithBlock(
        ^id<MTLLibrary>(id sender, NSString *dag, NSArray<id<MTLFunction>> *functions, NSError **error) {
            id<MTLLibrary> stitched = original(sender, @selector(newLibraryWithDAG:functions:error:), dag, functions, error);
            require(stitched && stitched.functionNames.count && stitchHostLastRequest().length,
                    @"MPSGraph stitched a real DAG through NAM", error ? *error : nil);
            printf("PASS MPSGraph stitched through NAM (%lu inputs, %lu exports)\n",
                   (unsigned long)functions.count, (unsigned long)stitched.functionNames.count);
            // This process tests the real MPS stitch entry point. The A830 simulator does not execute shaders.
            exit(0);
        }));
    stitchHostSetReply(Real);
    runMPSGraph(device, false);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 6 && (argc != 7 || strcmp(argv[6], "mps"))) {
            fprintf(stderr, "usage: stitch-dag-host NAM TURNIP CACHE INPUT_METALLIB OUTPUT_DIR [mps]\n");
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
        if (argc == 7) checkMPSGraphStitch(device, bridgeDAG);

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
        checkSourceStitching(device, inputs, apple, appleInputs, product, sum);
        checkICB(device, inputs);
    }
    return 0;
}
