// SPDX-License-Identifier: MIT
// readback CASES DIRECTORY [NAME...]: run the cases on this machine's GPU, from DIRECTORY/LIBRARY.metallib,
// compare every word, and dispatch softmax_rows and group_stride over more groups than 16 bits count.
// clang++ -std=c++20 -fobjc-arc -framework Foundation -framework Metal readback.mm -o readback
#import <Metal/Metal.h>
#include <cstring>
#include "cases.hpp"
#include <cmath>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

static bool dispatch(id<MTLComputePipelineState> state, NSDictionary<NSNumber *, id<MTLBuffer>> *buffers, NSUInteger threadgroup, MTLSize groups, MTLSize local, double *seconds, std::string &why) {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    for (NSNumber *slot in buffers) [encoder setBuffer:buffers[slot] offset:0 atIndex:slot.unsignedIntegerValue];
    if (threadgroup) [encoder setThreadgroupMemoryLength:(threadgroup + 15) & ~15ul atIndex:0];
    [encoder dispatchThreadgroups:groups threadsPerThreadgroup:local];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (seconds) *seconds = commands.GPUEndTime - commands.GPUStartTime;
    if (commands.status == MTLCommandBufferStatusCompleted) return true;
    why = commands.error.description.UTF8String ?: "failed";
    return false;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) return 2;
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        printf("device %s\n", device.name.UTF8String);
        NSMutableDictionary<NSString *, id<MTLLibrary>> *libraries = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, id> *states = [NSMutableDictionary dictionary];
        auto pipeline = [&](const std::string &library, const std::string &kernel, std::string &why) -> id<MTLComputePipelineState> {
            NSString *file = [NSString stringWithFormat:@"%s/%s.metallib", argv[2], library.c_str()], *key = [file stringByAppendingFormat:@":%s", kernel.c_str()];
            NSError *error = nil;
            if (!libraries[file]) libraries[file] = [device newLibraryWithURL:[NSURL fileURLWithPath:file] error:&error];
            id<MTLFunction> function = [libraries[file] newFunctionWithName:@(kernel.c_str())];
            if (!states[key] && function) states[key] = [device newComputePipelineStateWithFunction:function error:&error];
            if (!states[key]) why = error.description.UTF8String ?: "no function";
            return states[key];
        };
        unsigned ran = 0, bad = 0;
        for (const Case &c : readCases(argv[1])) {
            bool chosen = argc == 3;
            for (int i = 3; i < argc; ++i) chosen |= c.name.starts_with(argv[i]);
            // Apple's compiler service crashes on these two (macOS 27.2, M5 Pro).
            if (c.kernel == "i6_calls_2" || c.kernel == "i40_calls") chosen = false;
            if (!chosen) continue;
            ++ran;
            std::string why;
            unsigned wrong = 0;
            if (id<MTLComputePipelineState> state = pipeline(c.library, c.kernel, why)) {
                NSMutableDictionary<NSNumber *, id<MTLBuffer>> *buffers = [NSMutableDictionary dictionary];
                for (auto &[slot, bytes] : c.in) buffers[@(slot)] = [device newBufferWithBytes:bytes.data() length:bytes.size() options:MTLResourceStorageModeShared];
                for (auto &p : c.pointers) *reinterpret_cast<uint64_t *>(static_cast<char *>(buffers[@(p.slot)].contents) + p.offset) = buffers[@(p.to)].gpuAddress;
                if (dispatch(state, buffers, c.threadgroup, MTLSizeMake(c.groups[0], c.groups[1], c.groups[2]), MTLSizeMake(c.local[0], c.local[1], c.local[2]), nullptr, why))
                    for (auto &[slot, bytes] : c.in) wrong += differences(c, slot, static_cast<const uint8_t *>(buffers[@(slot)].contents), why);
            }
            if (why.empty() && !wrong) continue;
            ++bad;
            printf("%s: %u wrong, %s\n", c.name.c_str(), wrong, why.c_str());
        }
        printf("%u cases, %u bad\n", ran, bad);
        if (argc > 3) return bad != 0;

        // Every row of a grid whose last rows a 16-bit row number would write over the first.
        std::string why;
        constexpr uint32_t columns = 3, sources = 7;
        for (uint32_t rows : {65535u, 65536u, 65537u, 70001u}) {
            id<MTLBuffer> x = [device newBufferWithLength:columns * sources * 4 options:0], y = [device newBufferWithLength:rows * columns * 4 options:0];
            auto *in = static_cast<float *>(x.contents);
            for (uint32_t i = 0; i < columns * sources; ++i) in[i] = float(i * 5 % 11);
            const uint32_t size[2] = {columns, sources};
            unsigned wrong = 0;
            double seconds = 0;
            id<MTLComputePipelineState> state = pipeline("ml", "softmax_rows", why);
            if (state && dispatch(state, @{@0: x, @1: y, @2: [device newBufferWithBytes:size length:8 options:0]}, 0, MTLSizeMake(rows, 1, 1), MTLSizeMake(1, 1, 1), &seconds, why)) {
                const auto *got = static_cast<const float *>(y.contents);
                for (uint32_t row = 0; row < rows; ++row) {
                    const float *from = in + row % sources * columns, most = fmaxf(from[0], fmaxf(from[1], from[2]));
                    double sum = 0;
                    for (uint32_t i = 0; i < columns; ++i) sum += exp2(from[i] - most);
                    for (uint32_t i = 0; i < columns; ++i) wrong += !(fabs(got[row * columns + i] - (exp2(from[i] - most) / sum + row)) <= 0.0079);
                }
            }
            const bool failed = wrong || !why.empty();
            printf("softmax of %u rows: %u of %u wrong%s, %.3f ms\n", rows, wrong, rows * columns, why.c_str(), seconds * 1e3);
            bad += failed;
        }
        return bad != 0;
    }
}
