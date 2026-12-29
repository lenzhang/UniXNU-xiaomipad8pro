// SPDX-License-Identifier: MIT
// MPSGraph's shape of a compute pipeline (docs of the donor's 96a13357): functions with their own export names and constant
// values are stitched into a graph, and a kernel links the graph's function. Metal specializes each function before the graph
// is stitched (request 15, then 14), and the Direct compiler sees the result once. dag_host.py runs this in the plugin bundle
// and compares the native code.
//   dag-host BUNDLE stitched|literal FIRST SECOND
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>

#include "DirectBundleHost.hpp"

@interface NSObject (NativeAdrenoMetalDevice)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static void need(id value, const char* what, NSError* error)
{
    if (!value) {
        printf("FAIL %s: %s\n", what, error.localizedDescription.UTF8String ?: "nil");
        exit(1);
    }
}

// Two uses of one function differ only in their constants: an integer, a float and a flag.
static NSString* const parts = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "%@"
    "[[stitchable]] uint part%@(uint x) { return NEGATE ? ~(x * SCALE) : x * SCALE + uint(float(x) * WEIGHT); }\n";

static id<MTLLibrary> compile(id<MTLDevice> device, NSString* source)
{
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    need(library, "compile Metal source", error);
    return library;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc != 5)
            return 2;
        const bool stitched = !strcmp(argv[2], "stitched");
        const auto setup = reinterpret_cast<decltype(&piano_phase3_host_setup)>(dlsym(RTLD_DEFAULT, "piano_phase3_host_setup"));
        setup(DirectHostMode::native);
        dlopen([@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"].fileSystemRepresentation, RTLD_NOW);
        id<MTLDevice> device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
        need(device, "open the driver", nil);

        NSError* error = nil;
        NSMutableArray<id<MTLFunction>>* functions = [NSMutableArray array];
        id<MTLLibrary> shared = stitched ? compile(device, [NSString stringWithFormat:parts,
            @"constant uint SCALE [[function_constant(2)]];\nconstant float WEIGHT [[function_constant(5)]];\n"
             "constant bool NEGATE [[function_constant(9)]];\n", @""]) : nil;
        for (int i = 0; i < 2; i++) {
            const uint32_t scale = uint32_t(atoi(argv[3 + i]));
            const float weight = float(scale) + 0.5f;
            const bool negate = i == 1;
            NSString* name = [NSString stringWithFormat:@"part%d", i];
            id<MTLFunction> function = nil;
            if (stitched) {
                MTLFunctionDescriptor* descriptor = [MTLFunctionDescriptor functionDescriptor];
                descriptor.name = @"part";
                descriptor.specializedName = name;
                descriptor.constantValues = [MTLFunctionConstantValues new];
                [descriptor.constantValues setConstantValue:&scale type:MTLDataTypeUInt atIndex:2];
                [descriptor.constantValues setConstantValue:&weight type:MTLDataTypeFloat atIndex:5];
                [descriptor.constantValues setConstantValue:&negate type:MTLDataTypeBool atIndex:9];
                function = [shared newFunctionWithDescriptor:descriptor error:&error];
            } else {
                NSString* values = [NSString stringWithFormat:@"constant uint SCALE = %u;\nconstant float WEIGHT = %a;\n"
                    "constant bool NEGATE = %d;\n", scale, double(weight), negate];
                function = [compile(device, [NSString stringWithFormat:parts, values, @(i).stringValue]) newFunctionWithName:name];
            }
            need(function, "specialize a function", error);
            [functions addObject:function];
        }

        auto* input = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
        auto* first = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"part0" arguments:@[input] controlDependencies:@[]];
        auto* second = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"part1" arguments:@[first] controlDependencies:@[]];
        MTLStitchedLibraryDescriptor* graph = [MTLStitchedLibraryDescriptor new];
        graph.functions = functions;
        graph.functionGraphs = @[[[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"graph" nodes:@[first] outputNode:second
                                                                             attributes:@[]]];
        id<MTLLibrary> library = [device newLibraryWithStitchedDescriptor:graph error:&error];
        need(library, "stitch the graph", error);
        id<MTLFunction> transform = [library newFunctionWithName:@"graph"];
        need(transform, "the graph's function", nil);

        MTLComputePipelineDescriptor* descriptor = [MTLComputePipelineDescriptor new];
        descriptor.computeFunction = [compile(device, @"[[visible]] uint graph(uint x);\n"
            "kernel void entry(device uint* out [[buffer(0)]], uint lane [[thread_position_in_grid]]) { out[lane] = graph(lane); }")
            newFunctionWithName:@"entry"];
        descriptor.linkedFunctions = [MTLLinkedFunctions linkedFunctions];
        descriptor.linkedFunctions.privateFunctions = @[transform];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:descriptor
                                                                                    options:MTLPipelineOptionNone
                                                                                 reflection:nil error:&error];
        need(pipeline, "link the graph into a kernel", error);
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:[device newBufferWithLength:16 options:MTLResourceStorageModeShared] offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        need(commands.status == MTLCommandBufferStatusCompleted ? commands : nil, "run the kernel", commands.error);
        printf("PASS %s %s %s\n", argv[2], argv[3], argv[4]);
        fflush(stdout);
        _exit(0);
    }
}
