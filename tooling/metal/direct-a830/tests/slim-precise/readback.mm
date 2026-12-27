// SPDX-License-Identifier: MIT
// readback VECTORS LIBRARY OUTDIR: run every probe kernel of a metallib on this machine's GPU over the reference rows
// and report each answer's distance in units of the last place, the special values and the signs apart.
//   OUTDIR/KERNEL.tsv   per row: x y answer want ulp verdict
//   standard output     host.cpp's table, then the time of each kernel over 2^20 rows (median of nine command buffers)
// Compile probes.metal with host.sh's flags of each mode. A failed command buffer ends the run.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "judge.hpp"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4) return 2;
        const Rows rows(argv[1]);
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [gpu newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
        if (!library) { fprintf(stderr, "%s\n", error.description.UTF8String); return 2; }
        id<MTLCommandQueue> queue = [gpu newCommandQueue];
        printf("%s, %s\n", gpu.name.UTF8String, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        const auto buffer = [&](const std::vector<uint32_t> &words) { return [gpu newBufferWithBytes:words.data() length:words.size() * 4 options:MTLResourceStorageModeShared]; };
        const auto run = [&](id<MTLComputePipelineState> state, id<MTLBuffer> x, id<MTLBuffer> y, id<MTLBuffer> out, size_t threads) {
            id<MTLCommandBuffer> work = [queue commandBuffer];
            id<MTLComputeCommandEncoder> pass = [work computeCommandEncoder];
            [pass setComputePipelineState:state];
            [pass setBuffer:x offset:0 atIndex:0], [pass setBuffer:y offset:0 atIndex:1], [pass setBuffer:out offset:0 atIndex:2];
            [pass dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [pass endEncoding], [work commit], [work waitUntilCompleted];
            if (work.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s\n", work.error.description.UTF8String); exit(3); }
            return (work.GPUEndTime - work.GPUStartTime) * 1e3;
        };
        std::vector<std::pair<std::string, double>> times;
        Tally::head();
        for (NSString *entry in [library.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
            const std::string kernel = entry.UTF8String, prefix = kernel.substr(0, kernel.find('_')), name = kernel.substr(kernel.find('_') + 1);
            id<MTLComputePipelineState> state = [gpu newComputePipelineStateWithFunction:[library newFunctionWithName:entry] error:&error];
            if (!state) { fprintf(stderr, "%s: %s\n", kernel.c_str(), error.description.UTF8String); return 2; }
            FILE *file = fopen((std::string(argv[3]) + "/" + kernel + ".tsv").c_str(), "w");
            if (!file) { perror(argv[3]); return 2; }
            std::vector<uint32_t> x, y;
            if (kernel == "half_div") {
                // Every pair of significands, and every sixty-first dividend by every hundred and twenty-seventh divisor.
                for (uint32_t a = 0; a < 1024; ++a)
                    for (uint32_t b = 0; b < 1024; b += 2) x.push_back((0x3c00 | a) * 0x10001), y.push_back((0x3c00 | b) | (0x3c00 | (b + 1)) << 16);
                for (uint32_t a = 0; a < 0x10000; a += 61)
                    for (uint32_t b = 0; b < 0x10000; b += 127) x.push_back(a | b << 16), y.push_back(b | a << 16);
                id<MTLBuffer> out = [gpu newBufferWithLength:x.size() * 4 options:MTLResourceStorageModeShared];
                run(state, buffer(x), buffer(y), out, x.size());
                const auto *got = static_cast<const uint32_t *>(out.contents);
                size_t wrong = 0;
                for (size_t i = 0; i < x.size() * 2; ++i) {
                    const auto part = [&](uint32_t w) { return uint16_t(w >> 16 * (i & 1)); };
                    const uint16_t a = part(x[i / 2]), b = part(y[i / 2]), g = part(got[i / 2]);
                    const __fp16 want = __fp16(double(std::bit_cast<__fp16>(a)) / double(std::bit_cast<__fp16>(b)));
                    if (std::isnan(float(want)) ? std::isnan(float(std::bit_cast<__fp16>(g))) : std::bit_cast<uint16_t>(want) == g) continue;
                    ++wrong, fprintf(file, "%04x\t%04x\t%04x\t%04x\n", a, b, g, std::bit_cast<uint16_t>(want));
                }
                printf("%-16s %zu pairs, %zu not correctly rounded\n", kernel.c_str(), x.size() * 2, wrong);
            } else {
                const bool pair = kernel == "sincos_pair";
                const size_t width = prefix == "v" ? 4 : 1, results = pair ? 2 : width;
                const auto found = rows.find(pair ? "sin" : name);
                if (found == rows.end()) { fprintf(stderr, "no rows for %s\n", kernel.c_str()); return 2; }
                const std::vector<Row> &r = found->second;
                const size_t padded = (r.size() + width - 1) / width * width;
                for (size_t i = 0; i < padded; ++i) x.push_back(r[i % r.size()].x), y.push_back(r[i % r.size()].y);
                id<MTLBuffer> out = [gpu newBufferWithLength:padded / width * results * 4 options:MTLResourceStorageModeShared];
                run(state, buffer(x), buffer(y), out, padded / width);
                const auto *got = static_cast<const uint32_t *>(out.contents);
                for (size_t part = 0; part <= size_t(pair); ++part) {
                    const std::vector<Row> &want = part ? rows.at("cos") : r;
                    Tally t;
                    for (size_t i = 0; i < want.size(); ++i) {
                        const uint32_t answer = got[pair ? 2 * i + part : i];
                        const Verdict v = judge(want[i], answer);
                        static const char *const kinds[] = {"fine", "off", "special", "sign"};
                        fprintf(file, "%08x\t%08x\t%08x\t%08x\t%.6g\t%s\n", want[i].x, want[i].y, answer, want[i].want, v.ulp, kinds[int(v.kind)]);
                        t.take(want[i], answer);
                    }
                    t.print(kernel + (part ? ".cos" : ""), 0);
                }
            }
            fclose(file);
            const size_t threads = 1 << 20, n = x.size();
            const size_t lanes = threads * (prefix == "v" ? 4 : 1);
            for (size_t i = n; i < lanes; ++i) x.push_back(x[i - n]), y.push_back(y[i - n]);
            x.resize(lanes), y.resize(lanes);
            id<MTLBuffer> bx = buffer(x), by = buffer(y), out = [gpu newBufferWithLength:threads * 16 options:MTLResourceStorageModePrivate];
            std::vector<double> ms;
            for (int k = 0; k < 9; ++k) ms.push_back(run(state, bx, by, out, threads));
            std::nth_element(ms.begin(), ms.begin() + 4, ms.end());
            times.push_back({kernel, ms[4]});
        }
        for (const auto &[kernel, ms] : times) printf("time %-16s %8.3f ms\n", kernel.c_str(), ms);
    }
    return 0;
}
