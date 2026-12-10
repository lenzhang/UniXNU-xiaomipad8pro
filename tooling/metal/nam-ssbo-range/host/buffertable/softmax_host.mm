// SPDX-License-Identifier: MIT
// Run with no arguments for stock Metal, or pass the NAM executable, Vulkan loader
// and cache directory. The Vulkan driver must execute shaders for this readback.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>

using Open = id(*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));

static id<MTLDevice> openDevice(int argc, const char **argv) {
    if (argc == 1) return MTLCreateSystemDefaultDevice();
    void *plugin = dlopen(argv[1], RTLD_LOCAL | RTLD_NOW);
    if (!plugin) {
        std::fprintf(stderr, "%s\n", dlerror());
        return nil;
    }
    auto open = reinterpret_cast<Open>(dlsym(plugin, "native_bridge_metal_open"));
    if (!open) {
        std::fprintf(stderr, "%s\n", dlerror());
        return nil;
    }
    return open(argv[2], argv[3], 0x6e6d62, nullptr);
}

int main(int argc, const char **argv) {
    if (argc != 1 && argc != 4) {
        std::fprintf(stderr, "Usage: %s [NAM_EXECUTABLE VULKAN_LOADER CACHE_DIR]\n", argv[0]);
        return 2;
    }
    @autoreleasepool {
        id<MTLDevice> device = openDevice(argc, argv);
        if (!device) {
            std::fprintf(stderr, "Metal device creation failed\n");
            return 2;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        constexpr size_t width = 256, height = 144, channels = 21;
        constexpr size_t pixels = width * height;
        constexpr size_t bytes = pixels * channels * sizeof(float);
        NSArray<NSNumber *> *shape = @[@1, @(height), @(width), @(channels)];
        id<MTLBuffer> input = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> output = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        float *values = static_cast<float *>(input.contents);
        float *results = static_cast<float *>(output.contents);
        if (!queue || !values || !results) {
            std::fprintf(stderr, "Queue or tensor buffer creation failed\n");
            return 2;
        }
        for (size_t pixel = 0; pixel < pixels; ++pixel) {
            for (size_t channel = 0; channel < channels; ++channel) {
                values[pixel * channels + channel] =
                    static_cast<float>((pixel * 7 + channel * 13) % 31) / 8.0f;
            }
        }
        std::fill_n(results, pixels * channels, -1.0f);

        MPSGraph *graph = [MPSGraph new];
        MPSGraphTensor *source = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:nil];
        MPSGraphTensor *result = [graph softMaxWithTensor:source axis:3 name:nil];
        MPSGraphTensorData *inputData =
            [[MPSGraphTensorData alloc] initWithMTLBuffer:input shape:shape dataType:MPSDataTypeFloat32];
        MPSGraphTensorData *outputData =
            [[MPSGraphTensorData alloc] initWithMTLBuffer:output shape:shape dataType:MPSDataTypeFloat32];
        MPSGraphExecutionDescriptor *descriptor = [MPSGraphExecutionDescriptor new];
        descriptor.waitUntilCompleted = YES;
        [graph runAsyncWithMTLCommandQueue:queue
                                   feeds:@{source: inputData}
                        targetOperations:nil
                        resultsDictionary:@{result: outputData}
                      executionDescriptor:descriptor];

        std::array<size_t, 4> differences{};
        for (size_t pixel = 0; pixel < pixels; ++pixel) {
            const float *row = values + pixel * channels;
            const float max = *std::max_element(row, row + channels);
            double denominator = 0;
            for (size_t channel = 0; channel < channels; ++channel) {
                denominator += std::exp(static_cast<double>(row[channel] - max));
            }
            for (size_t channel = 0; channel < channels; ++channel) {
                const double expected = std::exp(static_cast<double>(row[channel] - max)) / denominator;
                const float actual = results[pixel * channels + channel];
                if (!std::isfinite(actual) || std::abs(actual - expected) > 1e-5) {
                    ++differences[pixel % differences.size()];
                }
            }
        }
        std::printf("%s softmax mismatches by address residue 0/4/8/12: %zu/%zu/%zu/%zu of %zu\n",
                    device.name.UTF8String, differences[0], differences[1], differences[2], differences[3],
                    pixels * channels);
        return std::any_of(differences.begin(), differences.end(), [](size_t n) { return n != 0; });
    }
}
