/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "benchmark.hpp"
#include "workloads.hpp"

#include <charconv>
#include <cstring>
#include <filesystem>
#include <mach-o/dyld.h>
#include <string>

namespace {
using namespace piano::a830;
namespace fs = std::filesystem;

bool turnip_loaded()
{
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char* image = _dyld_get_image_name(i);
        if (image && fs::path(image).filename() == "libvulkan_freedreno.dylib")
            return true;
    }
    return false;
}

id<MTLDevice> select_device(bool allow_system)
{
    for (id<MTLDevice> device in MTLCopyAllDevices())
        if ([device.name localizedCaseInsensitiveContainsString:@"Adreno"])
            return device;
    if (allow_system)
        return MTLCreateSystemDefaultDevice();
    throw std::runtime_error("no Adreno Metal device exposed to the baseline process");
}

std::runtime_error metal_error(const char* operation, NSError* error)
{
    const char* detail = error.localizedDescription.UTF8String;
    return std::runtime_error(std::string(operation) + ": " + (detail ? detail : "no diagnostic"));
}

struct MetalWorkload {
    MetalWorkload(id<MTLDevice> device, const fs::path& fixtures, const Workload& workload)
        : workload(workload)
    {
        NSError* error = nil;
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:
                                             (fixtures / workload.library).c_str()]];
        id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
        if (!library)
            throw metal_error("load Metal library", error);
        id<MTLFunction> function = [library newFunctionWithName:
            [[NSString alloc] initWithBytes:workload.entry.data() length:workload.entry.size()
                                  encoding:NSUTF8StringEncoding]];
        if (!function)
            throw std::runtime_error("missing Metal kernel " + std::string(workload.entry));
        pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline)
            throw metal_error("create Metal compute pipeline", error);

        for (const auto& values : workload.sources) {
            id<MTLBuffer> buffer = [device newBufferWithBytes:values.data()
                length:values.size() * sizeof(float) options:MTLResourceStorageModeShared];
            if (!buffer)
                throw std::runtime_error("allocate Metal input buffer");
            inputs.push_back(buffer);
        }
        for (auto& buffer : outputs) {
            buffer = [device newBufferWithLength:workload.expected.size() * sizeof(float)
                                         options:MTLResourceStorageModeShared];
            if (!buffer)
                throw std::runtime_error("allocate Metal output buffer");
            std::memset(buffer.contents, 0xff, buffer.length);
        }
    }

    void run(id<MTLCommandQueue> queue, unsigned depth, unsigned iterations,
             std::string_view unit, bool allow_system)
    {
        auto submit = [&](unsigned slot) -> id<MTLCommandBuffer> {
            @autoreleasepool {
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
                if (!encoder)
                    throw std::runtime_error("create Metal compute command buffer or encoder");
                [encoder setComputePipelineState:pipeline];
                for (unsigned i = 0; i < inputs.size(); ++i)
                    [encoder setBuffer:inputs[i] offset:0 atIndex:i + (i >= workload.output_slot)];
                [encoder setBuffer:outputs[slot] offset:0 atIndex:workload.output_slot];
                const auto& g = workload.groups;
                const auto& t = workload.threads;
                [encoder dispatchThreadgroups:MTLSizeMake(g[0], g[1], g[2])
                        threadsPerThreadgroup:MTLSizeMake(t[0], t[1], t[2])];
                [encoder endEncoding];
                [command commit];
                return command;
            }
        };
        auto wait = [](id<MTLCommandBuffer> command) {
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted)
                throw metal_error("Metal command buffer failed", command.error);
        };
        auto result = measure(depth, iterations, submit, wait, [](unsigned queued) { return queued; });
        const bool turnip = turnip_loaded();
        if (!turnip && !allow_system)
            throw std::runtime_error("Metal baseline did not load the Turnip runtime");
        for (unsigned i = 0; i < depth; ++i) {
            id<MTLBuffer> buffer = outputs[i];
            verify_workload(workload, {static_cast<const std::byte*>(buffer.contents), buffer.length});
        }
        report_benchmark(turnip ? "metal2vulkan-turnip" : "system-metal",
                         workload.entry, depth, iterations, result, workload.work, unit);
    }

    const Workload& workload;
    id<MTLComputePipelineState> pipeline;
    std::vector<id<MTLBuffer>> inputs;
    std::array<id<MTLBuffer>, queue_depth> outputs{};
};
} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            if (argc < 2 || argc > 4)
                throw std::invalid_argument("usage: piano-metal-baseline FIXTURES [ITERATIONS] "
                                            "[--allow-system-metal]");
            const fs::path fixtures = argv[1];
            bool allow_system = false;
            unsigned iterations = 4096;
            bool iteration_given = false;
            for (int i = 2; i < argc; ++i) {
                const std::string_view option(argv[i]);
                if (option == "--allow-system-metal" && !allow_system) {
                    allow_system = true;
                } else {
                    const auto end = option.data() + option.size();
                    auto result = std::from_chars(option.data(), end, iterations);
                    if (iteration_given || result.ec != std::errc{} || result.ptr != end || !iterations)
                        throw std::invalid_argument("invalid benchmark iteration count or option");
                    iteration_given = true;
                }
            }
            id<MTLDevice> device = select_device(allow_system);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            if (!queue)
                throw std::runtime_error("create Metal baseline command queue");
            std::cout << "Metal baseline device=" << device.name.UTF8String << '\n';
            const auto add = add_workload();
            MetalWorkload vectors(device, fixtures, add);
            for (unsigned depth : {1u, 2u, 4u})
                vectors.run(queue, depth, iterations, "", allow_system);
            const auto matrix = matrix_workload(true);
            MetalWorkload(device, fixtures, matrix).run(queue, queue_depth, 64, "GFLOPS", allow_system);
            const auto triad = triad_workload();
            MetalWorkload(device, fixtures, triad).run(queue, queue_depth, 128, "GB_per_sec", allow_system);
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
}
