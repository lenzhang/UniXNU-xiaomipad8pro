// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#include <cmath>
#include <dlfcn.h>

extern "C" void gb71_trace_device(id<MTLDevice> device);

static int fail(NSString *message) {
    fprintf(stderr, "REFUSED\t%s\n", message.UTF8String);
    return 1;
}

static int library(id<MTLDevice> device, NSString *path, NSString *selection, bool icb, NSArray<NSString *> *linkedPaths) {
    NSError *error = nil;
    id<MTLLibrary> lib;
    if ([path.pathExtension isEqualToString:@"metal"]) {
        NSString *source = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&error];
        if (!source) return fail(error.localizedDescription);
        lib = [device newLibraryWithSource:source options:[MTLCompileOptions new] error:&error];
    } else {
        lib = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
    }
    if (!lib) return fail(error.localizedDescription ?: path);
    NSArray<NSString *> *names = selection ? @[selection] : lib.functionNames;
    MTLLinkedFunctions *linked = nil;
    if (linkedPaths.count) {
        NSMutableArray<id<MTLFunction>> *publicFunctions = [NSMutableArray new];
        NSMutableArray<id<MTLFunction>> *privateFunctions = [NSMutableArray new];
        for (NSUInteger i = 0; i < linkedPaths.count; i += 3) {
            id<MTLLibrary> input = [device newLibraryWithURL:[NSURL fileURLWithPath:linkedPaths[i + 1]] error:&error];
            id<MTLFunction> function = [input newFunctionWithName:linkedPaths[i + 2]];
            if (!function) return fail(error.localizedDescription ?: linkedPaths[i + 2]);
            [[linkedPaths[i] isEqualToString:@"public"] ? publicFunctions : privateFunctions addObject:function];
        }
        linked = [MTLLinkedFunctions new];
        linked.functions = publicFunctions;
        linked.privateFunctions = privateFunctions;
    }
    unsigned failures = 0;
    unsigned kernels = 0;
    for (NSString *name in names) {
        @autoreleasepool {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) {
                failures += fail([NSString stringWithFormat:@"%@ %@", path.lastPathComponent, name]);
                continue;
            }
            if (fn.functionType != MTLFunctionTypeKernel) continue;
            ++kernels;
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            desc.computeFunction = fn;
            desc.supportIndirectCommandBuffers = icb;
            desc.linkedFunctions = linked;
            error = nil;
            if (![device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error])
                failures += fail([NSString stringWithFormat:@"%@ %@ %@", path.lastPathComponent, name, error]);
        }
    }
    fprintf(stderr, "LIBRARY\t%s\t%u\t%u\n", path.lastPathComponent.UTF8String, kernels, failures);
    return failures || !kernels;
}

static bool complete(id<MTLCommandBuffer> command) {
    [command commit];
    [command waitUntilCompleted];
    return command.status == MTLCommandBufferStatusCompleted;
}

static int image(id<MTLDevice> device, NSString *family, bool verify) {
    const float weights[9] = {0, 0, 0, 0, 1, 0, 0, 0, 0};
    MPSUnaryImageKernel *kernel = nil;
    if ([family isEqualToString:@"gaussian"])
        kernel = [[MPSImageGaussianBlur alloc] initWithDevice:device sigma:2];
    else if ([family isEqualToString:@"image-convolution"])
        kernel = [[MPSImageConvolution alloc] initWithDevice:device kernelWidth:3 kernelHeight:3 weights:weights];
    else if ([family isEqualToString:@"tent"])
        kernel = [[MPSImageTent alloc] initWithDevice:device kernelWidth:5 kernelHeight:5];
    else if ([family isEqualToString:@"box"])
        kernel = [[MPSImageBox alloc] initWithDevice:device kernelWidth:5 kernelHeight:5];
    else if ([family isEqualToString:@"sobel"])
        kernel = [[MPSImageSobel alloc] initWithDevice:device];
    if (!kernel) return fail(family);
    kernel.edgeMode = MPSImageEdgeModeClamp;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
        width:32 height:32 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> source = [device newTextureWithDescriptor:desc];
    id<MTLTexture> destination = [device newTextureWithDescriptor:desc];
    if (!source || !destination) return fail(@"image allocation");
    float data[32 * 32];
    for (float &value : data) value = 4.0f;
    MTLRegion region = MTLRegionMake2D(0, 0, 32, 32);
    [source replaceRegion:region mipmapLevel:0 withBytes:data bytesPerRow:32 * sizeof(float)];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    [kernel encodeToCommandBuffer:command sourceTexture:source destinationTexture:destination];
    if (!complete(command)) return fail(command.error.localizedDescription ?: family);
    if (verify) {
        [destination getBytes:data bytesPerRow:32 * sizeof(float) fromRegion:region mipmapLevel:0];
        float expected = [family isEqualToString:@"sobel"] ? 0.0f : 4.0f;
        for (float value : data) if (std::abs(value - expected) > 0.0001f) return fail(@"image readback");
    }
    return 0;
}

static int matrix(id<MTLDevice> device, bool verify) {
    const NSUInteger size = 32;
    MPSMatrixDescriptor *desc = [MPSMatrixDescriptor matrixDescriptorWithRows:size columns:size
        rowBytes:size * sizeof(float) dataType:MPSDataTypeFloat32];
    MPSMatrix *left = [[MPSMatrix alloc] initWithDevice:device descriptor:desc];
    MPSMatrix *right = [[MPSMatrix alloc] initWithDevice:device descriptor:desc];
    MPSMatrix *result = [[MPSMatrix alloc] initWithDevice:device descriptor:desc];
    if (!left || !right || !result) return fail(@"matrix allocation");
    for (NSUInteger i = 0; i < size * size; ++i) {
        static_cast<float *>(left.data.contents)[i] = 2.0f;
        static_cast<float *>(right.data.contents)[i] = 3.0f;
    }
    MPSMatrixMultiplication *kernel = [[MPSMatrixMultiplication alloc] initWithDevice:device
        transposeLeft:NO transposeRight:NO resultRows:size resultColumns:size interiorColumns:size alpha:1 beta:0];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    [kernel encodeToCommandBuffer:command leftMatrix:left rightMatrix:right resultMatrix:result];
    if (!complete(command)) return fail(command.error.localizedDescription ?: @"matrix command");
    if (verify) {
        for (NSUInteger i = 0; i < size * size; ++i)
            if (static_cast<float *>(result.data.contents)[i] != 6.0f * size) return fail(@"matrix readback");
    }
    return 0;
}

static MPSNDArray *array(id<MTLDevice> device, NSArray<NSNumber *> *shape) {
    return [[MPSNDArray alloc] initWithDevice:device
        descriptor:[MPSNDArrayDescriptor descriptorWithDataType:MPSDataTypeFloat32 shape:shape]];
}

static int identity(id<MTLDevice> device, bool verify) {
    MPSNDArray *source = array(device, @[@1, @16, @16, @4]);
    MPSNDArray *dest = array(device, @[@1, @16, @16, @4]);
    float data[1024];
    for (unsigned i = 0; i < 1024; ++i) data[i] = i * 0.125f;
    [source writeBytes:data strideBytes:nil];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    MPSNDArrayIdentity *kernel = [[MPSNDArrayIdentity alloc] initWithDevice:device];
    [kernel encodeToCommandBuffer:command sourceArray:source destinationArray:dest];
    if (!complete(command)) return fail(command.error.localizedDescription ?: @"identity command");
    if (verify) {
        [dest readBytes:data strideBytes:nil];
        for (unsigned i = 0; i < 1024; ++i) if (data[i] != i * 0.125f) return fail(@"identity readback");
    }
    return 0;
}

static int graph(id<MTLDevice> device, NSString *operation, bool verify) {
    MPSGraph *graph = [MPSGraph new];
    const bool matmul = [operation isEqualToString:@"matmul"];
    const bool pool = [operation hasSuffix:@"pool"];
    const bool depthwise = [operation isEqualToString:@"depthwise"];
    const NSUInteger side = 16;
    NSArray<NSNumber *> *shape = matmul ? @[@16, @16] : @[@1, @16, @16, @4];
    MPSGraphTensor *input = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
    MPSGraphTensor *result = nil;
    float expected = 0.0f;
    if (matmul) {
        MPSGraphTensor *weights = [graph constantWithScalar:3 shape:@[@16, @16] dataType:MPSDataTypeFloat32];
        result = [graph matrixMultiplicationWithPrimaryTensor:input secondaryTensor:weights name:nil];
        expected = 6 * side;
    } else if (pool) {
        MPSGraphPooling2DOpDescriptor *desc = [MPSGraphPooling2DOpDescriptor descriptorWithKernelWidth:2
            kernelHeight:2 strideInX:2 strideInY:2 paddingStyle:MPSGraphPaddingStyleTF_VALID dataLayout:MPSGraphTensorNamedDataLayoutNHWC];
        if ([operation isEqualToString:@"avgpool"])
            result = [graph avgPooling2DWithSourceTensor:input descriptor:desc name:nil];
        else
            result = [graph maxPooling2DWithSourceTensor:input descriptor:desc name:nil];
        expected = 2;
    } else if (depthwise) {
        MPSGraphTensor *weights = [graph constantWithScalar:1 shape:@[@3, @3, @4, @1] dataType:MPSDataTypeFloat32];
        MPSGraphDepthwiseConvolution2DOpDescriptor *desc = [MPSGraphDepthwiseConvolution2DOpDescriptor
            descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1 dilationRateInY:1
            paddingLeft:0 paddingRight:0 paddingTop:0 paddingBottom:0
            paddingStyle:MPSGraphPaddingStyleTF_VALID dataLayout:MPSGraphTensorNamedDataLayoutNHWC
            weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
        result = [graph depthwiseConvolution2DWithSourceTensor:input weightsTensor:weights descriptor:desc name:nil];
        expected = 18;
    } else {
        MPSGraphTensor *weights = [graph constantWithScalar:1 shape:@[@3, @3, @4, @4] dataType:MPSDataTypeFloat32];
        MPSGraphConvolution2DOpDescriptor *desc = [MPSGraphConvolution2DOpDescriptor
            descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1 dilationRateInY:1 groups:1
            paddingStyle:MPSGraphPaddingStyleTF_VALID dataLayout:MPSGraphTensorNamedDataLayoutNHWC
            weightsLayout:MPSGraphTensorNamedDataLayoutHWIO];
        result = [graph convolution2DWithSourceTensor:input weightsTensor:weights descriptor:desc name:nil];
        expected = 72;
    }
    if (!result) return fail(operation);
    MPSNDArray *source = array(device, shape);
    float data[1024];
    for (float &value : data) value = 2;
    [source writeBytes:data strideBytes:nil];
    MPSGraphTensorData *feed = [[MPSGraphTensorData alloc] initWithMPSNDArray:source];
    MPSNDArray *output = [graph runWithMTLCommandQueue:[device newCommandQueue]
        feeds:@{input: feed} targetTensors:@[result] targetOperations:nil][result].mpsndarray;
    if (!output) return fail(@"graph result");
    if (verify) {
        [output readBytes:data strideBytes:nil];
        NSUInteger count = 1;
        for (NSUInteger i = 0; i < output.numberOfDimensions; ++i) count *= [output lengthOfDimension:i];
        if (count == 0 || count > 1024) return fail(@"graph result shape");
        for (NSUInteger i = 0; i < count; ++i)
            if (std::abs(data[i] - expected) > 0.0001f) return fail(@"graph readback");
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return fail(@"usage: census CASE [METALLIB_OR_SOURCE [FUNCTION]]");
        const char *nam = getenv("GB71_NAM");
        id<MTLDevice> device;
        if (nam) {
            using Open = id (*)(const char *, const char *, uint64_t, void *);
            void *plugin = dlopen(nam, RTLD_NOW | RTLD_LOCAL);
            if (!plugin) return fail(@(dlerror()));
            auto open = reinterpret_cast<Open>(dlsym(plugin, "native_bridge_metal_open"));
            if (!open || !dlsym(RTLD_DEFAULT, "host_gpu_calls")) return fail(@"A830 host simulator or bridge missing");
            device = open(getenv("GB71_TURNIP"), getenv("GB71_CACHE"), 0x4e41, nullptr);
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        if (!device) return fail(@"device creation");
        gb71_trace_device(device);
        NSString *mode = @(argv[1]);
        if (argc >= 3) {
            if (argc > 4 && (argc - 4) % 3) return fail(@"expected linked function triplets");
            NSMutableArray<NSString *> *linked = [NSMutableArray new];
            for (int i = 4; i < argc; ++i) [linked addObject:@(argv[i])];
            return library(device, @(argv[2]), argc > 3 ? @(argv[3]) : nil, [mode isEqualToString:@"icb"], linked);
        }
        if (!MPSSupportsMTLDevice(device)) return fail(@"device does not support MPS");
        int status;
        if ([mode isEqualToString:@"identity"]) status = identity(device, !nam);
        else if ([mode isEqualToString:@"matrix"]) status = matrix(device, !nam);
        else if ([mode hasPrefix:@"graph-"]) status = graph(device, [mode substringFromIndex:6], !nam);
        else status = image(device, mode, !nam);
        if (!status) fprintf(stderr, "PASS\t%s%s\n", argv[1], nam ? "" : "\treadback");
        return status;
    }
}
