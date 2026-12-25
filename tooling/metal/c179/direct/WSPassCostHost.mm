// SPDX-License-Identifier: MIT
// What one WindowServer-shaped command buffer costs the thread that records it, in instructions, on a Direct bundle over
// the fake PianoA830 of DirectBundleInterposer.cpp. The shape is a Finder window drag as recorded on the tablet
// (2026-12-25): about 60 render passes, 136 draws and 1,080 recorded entries per command buffer, with textures made for
// the frame, most from a heap and one not. CADesktopHost.mm drives Core Animation itself but begins about 14 passes.
// The phases are counted one by one: creating the frame's textures, beginning passes, binding, drawing, ending.
// usage: DYLD_INSERT_LIBRARIES=<phase3-iokit.dylib> ws-pass-cost <bundle> <metallib with cost_vs, cost_fs> [frames]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

extern "C" int thread_selfcounts(int type, void* buf, size_t nbytes);   // 1: instructions, cycles
@interface NSObject (WSPassCostInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

namespace {
constexpr unsigned kPasses = 60, kDraws = 136, kHeapTextures = 10, kTextures = 24, kBuffers = 6;
enum Phase { Create, Begin, Bind, Draw, End, Commit, Phases };
const char* const names[] = {"create", "begin", "bind", "draw", "end", "commit"};

[[noreturn]] void fail(const char* what) { std::printf("FAIL: %s\n", what); std::exit(1); }

uint64_t instructions()
{
    uint64_t counts[2]{};
    return thread_selfcounts(1, counts, sizeof(counts)) ? 0 : counts[0];
}

// What one reading costs itself: it is taken off every interval (a frame has about 650).
uint64_t readingCost()
{
    std::array<uint64_t, 1001> costs;
    for (auto& cost : costs) {
        const auto before = instructions();
        cost = instructions() - before;
    }
    std::sort(costs.begin(), costs.end());
    return costs[costs.size() / 2];
}

struct Meter {
    uint64_t cost = 0;
    std::array<uint64_t, Phases> sums{};
    uint64_t mark = 0;
    void start() { mark = instructions(); }
    void stop(Phase phase) { const auto now = instructions(); sums[phase] += now - mark - std::min(cost, now - mark); mark = now; }
};
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc < 3)
            fail("usage: ws-pass-cost BUNDLE METALLIB [FRAMES]");
        const int frames = argc > 3 ? atoi(argv[3]) : 40, warm = 5;
        auto setup = (void (*)(unsigned))dlsym(RTLD_DEFAULT, "piano_phase3_host_setup");
        if (!setup)
            fail("piano_phase3_host_setup missing (DYLD_INSERT_LIBRARIES)");
        setup(0);
        auto* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
        if (!dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW))
            fail(dlerror());
        id<MTLDevice> device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:0x1000u];
        NSError* error = nil;
        id<MTLLibrary> shaders = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
        auto* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [shaders newFunctionWithName:@"cost_vs"];
        pd.fragmentFunction = [shaders newFunctionWithName:@"cost_fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pipelines[2];
        for (auto& pipeline : pipelines) {
            pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!pipeline)
                fail(error.description.UTF8String ?: "pipeline");
            pd.colorAttachments[0].blendingEnabled = YES;
        }
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:128
                                                                       height:96 mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModePrivate;
        auto* hd = [MTLHeapDescriptor new];
        hd.storageMode = MTLStorageModePrivate;
        hd.size = 16u << 20;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        std::vector<id<MTLTexture>> textures;
        for (unsigned i = 0; i < kTextures; ++i)
            textures.push_back([device newTextureWithDescriptor:desc]);
        std::vector<id<MTLBuffer>> buffers;
        for (unsigned i = 0; i < kBuffers; ++i)
            buffers.push_back([device newBufferWithLength:64 << 10 options:MTLResourceStorageModeShared]);
        id<MTLBuffer> index = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        if (!queue || !sampler || !heap || !index || !textures.back() || !buffers.back())
            fail("resources");
        std::array<std::vector<uint64_t>, Phases + 1> samples;
        const uint64_t reading = readingCost();
        for (int frame = 0; frame < warm + frames; ++frame) {
            @autoreleasepool {
                Meter meter{.cost = reading};
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                std::array<id<MTLTexture>, kHeapTextures + 1> made;
                meter.start();
                for (unsigned i = 0; i < kHeapTextures; ++i)
                    made[i] = [heap newTextureWithDescriptor:desc];
                made[kHeapTextures] = [device newTextureWithDescriptor:desc];
                meter.stop(Create);
                for (auto& texture : made)
                    if (!texture)
                        fail("frame texture");
                unsigned draw = 0;
                for (unsigned p = 0; p < kPasses; ++p) {
                    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.colorAttachments[0].texture = made[p % made.size()];
                    pass.colorAttachments[0].loadAction = p < made.size() ? MTLLoadActionClear : MTLLoadActionLoad;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    meter.start();
                    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
                    meter.stop(Begin);
                    for (const unsigned last = (p + 1) * kDraws / kPasses; draw < last; ++draw) {
                        meter.start();
                        [encoder setRenderPipelineState:pipelines[draw & 1]];
                        [encoder setVertexBuffer:buffers[draw % kBuffers] offset:(draw & 63) * 256 atIndex:0];
                        [encoder setFragmentBuffer:buffers[(draw + 1) % kBuffers] offset:0 atIndex:0];
                        [encoder setFragmentTexture:textures[draw % kTextures] atIndex:0];
                        [encoder setFragmentTexture:textures[(draw * 7 + 3) % kTextures] atIndex:1];
                        [encoder setFragmentSamplerState:sampler atIndex:0];
                        [encoder setScissorRect:MTLScissorRect{0, 0, 64 + (draw & 31), 64}];
                        meter.stop(Bind);
                        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6
                                             indexType:MTLIndexTypeUInt16 indexBuffer:index indexBufferOffset:0];
                        meter.stop(Draw);
                    }
                    meter.start();
                    [encoder endEncoding];
                    meter.stop(End);
                }
                meter.start();
                [commands commit];
                meter.stop(Commit);
                [commands waitUntilCompleted];
                if (commands.status != MTLCommandBufferStatusCompleted)
                    fail(commands.error.description.UTF8String ?: "command buffer");
                if (frame < warm)
                    continue;
                uint64_t total = 0;
                for (unsigned i = 0; i < Phases; ++i) {
                    samples[i].push_back(meter.sums[i]);
                    total += meter.sums[i];
                }
                samples[Phases].push_back(total);
            }
        }
        const auto median = [](std::vector<uint64_t>& v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
        std::printf("ws_pass_cost frames=%d reading=%llu total=%llu", frames, (unsigned long long)reading,
                    (unsigned long long)median(samples[Phases]));
        for (unsigned i = 0; i < Phases; ++i)
            std::printf(" %s=%llu", names[i], (unsigned long long)median(samples[i]));
        std::puts("");
        std::fflush(stdout);
        _exit(0);
    }
}
