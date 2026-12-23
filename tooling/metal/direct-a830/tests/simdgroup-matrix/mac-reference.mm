// SPDX-License-Identifier: MIT
// Runs every case of forms.metal on this Mac's GPU and writes the reference file the translator's
// interpreter test reads (cases.ref): per case the kernel, the bytes of each bound buffer, of each
// argument-buffer member's allocation and of the immediate data, and the bytes the GPU left in each
// of them. The inputs are generated here, deterministically.
//   mac-reference FORMS.metal OUT.ref
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

uint32_t lcg(uint32_t& s) { return s = s * 1664525u + 1013904223u; }

// Small integers in -4..4: every product and sum is exact in every format.
float small_int(uint32_t& s) { return float(int((lcg(s) >> 9) % 9u) - 4); }
// Non-integer bfloat values: 8 significant bits in [-4, 4).
float bf16_fraction(uint32_t& s) { return float(int((lcg(s) >> 8) % 2048u) - 1024) / 256.0f; }

uint16_t to_bf16(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return uint16_t(u >> 16);  // every value generated here is exact in bfloat
}

uint16_t to_half(float f) { return __fp16(f) == f ? [&] { __fp16 h = __fp16(f); uint16_t b; memcpy(&b, &h, 2); return b; }() : 0; }

template <class T> void put(Bytes& b, T v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b.insert(b.end(), p, p + sizeof(T));
}

Bytes bf16s(size_t n, uint32_t seed, bool fraction = false) {
    Bytes b;
    for (size_t i = 0; i < n; ++i) put(b, to_bf16(fraction ? bf16_fraction(seed) : small_int(seed)));
    return b;
}
Bytes halves(size_t n, uint32_t seed) {
    Bytes b;
    for (size_t i = 0; i < n; ++i) put(b, to_half(small_int(seed)));
    return b;
}
Bytes floats(size_t n, uint32_t seed) {
    Bytes b;
    for (size_t i = 0; i < n; ++i) put(b, small_int(seed));
    return b;
}
Bytes sentinel(size_t bytes) { return Bytes(bytes, 0xA5); }
Bytes words(std::initializer_list<uint32_t> w) {
    Bytes b;
    for (uint32_t x : w) put(b, x);
    return b;
}

struct Case {
    std::string name, kernel;
    std::vector<std::pair<unsigned, Bytes>> buffers;  // bound at [[buffer(i)]]
    std::vector<Bytes> members;                        // argument-buffer members, [[id(i)]]
    Bytes immediate;                                   // [[buffer(30)]]
};

std::vector<Case> cases() {
    std::vector<Case> c;
    c.push_back({"bf16_mma_acc", "bf16_mma_acc", {{0, bf16s(128, 1)}, {1, bf16s(64, 2)}}, {}, {}});
    c.push_back({"bf16_mma_zero", "bf16_mma_zero", {{0, bf16s(128, 3)}, {1, sentinel(128)}}, {}, {}});
    c.push_back({"bf16_scalar", "bf16_scalar", {{0, bf16s(64, 4)}, {1, sentinel(128)}}, {}, {}});
    c.push_back({"bf16_round", "bf16_round", {{0, bf16s(192, 5, true)}, {1, sentinel(128)}}, {}, {}});
    c.push_back({"ab_f32_store", "ab_f32_store", {}, {sentinel(640)}, {}});
    c.push_back({"ab_f32_load_dyn_fits", "ab_f32_load_dyn", {}, {floats(128, 6), sentinel(512)}, words({0, 16, 120})});
    c.push_back({"ab_f32_load_dyn_clamped", "ab_f32_load_dyn", {}, {floats(128, 7), sentinel(512)}, words({0, 32, 119})});
    c.push_back({"ab_f16_mma_stride8", "ab_f16_mma", {}, {halves(128, 8), halves(64, 9)}, words({0, 0, 8})});
    c.push_back({"ab_f16_mma_stride16", "ab_f16_mma", {}, {halves(192, 10), halves(64, 11)}, words({0, 0, 16})});
    c.push_back({"ab_f16_f32_mma", "ab_f16_f32_mma", {}, {halves(128, 12), floats(64, 13)}, {}});
    c.push_back({"ab_bf16_mma", "ab_bf16_mma", {}, {bf16s(128, 14), bf16s(64, 15)}, {}});
    c.push_back({"ab_tg_roundtrip", "ab_tg_roundtrip", {}, {floats(64, 16), sentinel(288)}, {}});
    return c;
}

void hex(FILE* f, const char* tag, int index, const uint8_t* p, size_t n) {
    fprintf(f, "%s %d ", tag, index);
    for (size_t i = 0; i < n; ++i) fprintf(f, "%02x", p[i]);
    fputc('\n', f);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: mac-reference FORMS.metal OUT.ref\n");
        return 2;
    }
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
        NSError* err = nil;
        NSString* src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&err];
        if (!src) { fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:[MTLCompileOptions new] error:&err];
        if (!lib) { fprintf(stderr, "compile: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        FILE* out = fopen(argv[2], "w");
        if (!out) { fprintf(stderr, "cannot write %s\n", argv[2]); return 1; }
        fprintf(out, "# %s, macOS %s\n", dev.name.UTF8String,
                NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        for (const Case& c : cases()) {
            id<MTLFunction> fn = [lib newFunctionWithName:@(c.kernel.c_str())];
            id<MTLComputePipelineState> pipe = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
            if (!pipe) { fprintf(stderr, "%s: no pipeline\n", c.kernel.c_str()); return 1; }
            auto make = [&](const Bytes& b) {
                id<MTLBuffer> m = [dev newBufferWithLength:b.size() options:MTLResourceStorageModeShared];
                memcpy(m.contents, b.data(), b.size());
                return m;
            };
            std::vector<id<MTLBuffer>> bound, members;
            for (const auto& [i, b] : c.buffers) bound.push_back(make(b));
            for (const auto& b : c.members) members.push_back(make(b));
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:pipe];
            for (size_t k = 0; k < bound.size(); ++k) [enc setBuffer:bound[k] offset:0 atIndex:c.buffers[k].first];
            if (!members.empty()) {
                Bytes table;
                for (id<MTLBuffer> m : members) put(table, uint64_t(m.gpuAddress));
                [enc setBytes:table.data() length:table.size() atIndex:24];
                for (id<MTLBuffer> m : members)
                    [enc useResource:m usage:MTLResourceUsageRead | MTLResourceUsageWrite];
            }
            if (!c.immediate.empty()) [enc setBytes:c.immediate.data() length:c.immediate.size() atIndex:30];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted) {
                fprintf(stderr, "%s: command buffer failed\n", c.name.c_str());
                return 1;
            }
            fprintf(out, "case %s %s\n", c.name.c_str(), c.kernel.c_str());
            for (size_t k = 0; k < bound.size(); ++k) hex(out, "in-buffer", c.buffers[k].first, c.buffers[k].second.data(), c.buffers[k].second.size());
            for (size_t k = 0; k < members.size(); ++k) hex(out, "in-member", int(k), c.members[k].data(), c.members[k].size());
            if (!c.immediate.empty()) hex(out, "immediate", 30, c.immediate.data(), c.immediate.size());
            for (size_t k = 0; k < bound.size(); ++k)
                hex(out, "out-buffer", c.buffers[k].first, (const uint8_t*)bound[k].contents, bound[k].length);
            for (size_t k = 0; k < members.size(); ++k)
                hex(out, "out-member", int(k), (const uint8_t*)members[k].contents, members[k].length);
            fprintf(out, "end\n");
        }
        fclose(out);
        printf("mac-reference: %zu cases on %s\n", cases().size(), dev.name.UTF8String);
    }
    return 0;
}
