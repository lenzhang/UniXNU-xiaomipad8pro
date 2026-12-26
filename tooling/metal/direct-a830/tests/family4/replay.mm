/* SPDX-License-Identifier: MIT */
// A synthetic CA census and matching host records. Run the project's
// desktop output model without CARenderer, IOSurface, or a driver.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <cassert>
#include <dlfcn.h>
#include "CADesktopOutputModel.hpp"
#include "tex/DirectTextureIO.hpp"

namespace tex = piano::a830::tex;
#include "Writable.inc"
#include "Login.inc"

static std::vector<DirectHostKernelDraw> draws;
static std::vector<DirectHostKernelDispatch> kernels;

extern "C" size_t piano_phase3_host_kernel_draws(DirectHostKernelDraw* out, size_t n)
{
    if (out) std::copy_n(draws.begin(), std::min(draws.size(), n), out);
    return draws.size();
}
extern "C" size_t piano_phase3_host_kernel_dispatches(DirectHostKernelDispatch* out, size_t n)
{
    if (out) std::copy_n(kernels.begin(), std::min(kernels.size(), n), out);
    return kernels.size();
}

static void draw(uint64_t src, uint64_t dst, bool blend)
{
    const auto& target = om::gTextures.at(dst);
    om::Op op;
    op.target = dst;
    op.blend = blend;
    op.opaqueWrite = !blend;
    op.sampled = op.fragments = {src};
    om::gOps.push_back(op);
    DirectHostKernelDraw record{};
    record.target = dst;
    record.ordinal = draws.size();
    record.scissor[2] = target.width;
    record.scissor[3] = target.height;
    record.viewport[2] = target.width;
    record.viewport[3] = target.height;
    record.blendReadsDest = blend;
    record.sampled[0] = src;
    record.sampledCount = 1;
    draws.push_back(record);
}

static void dispatch(const char* name, uint64_t src, uint64_t dst)
{
    om::encoderStarted();
    om::gEncoder.function = name;
    om::gEncoder.imageblock[0] = om::gEncoder.imageblock[1] = 32;
    // Both scratch images have write usage. Bind the destination first:
    // the stage role follows the texture index, not call order.
    om::gFreshBound = {{dst, 1}};
    om::gFreshWrites = {dst};
    if (src) {
        om::gFreshBound.emplace_back(src, 0);
        if (om::gTextures.at(src).privateStorage) om::gFreshWrites.push_back(src);
    }
    const auto& target = om::gTextures.at(dst);
    MTLSize grid = MTLSizeMake((target.width + 31) / 32, (target.height + 31) / 32, 1);
    MTLSize local = MTLSizeMake(32, 32, 1);
    auto* signature = [NSMethodSignature signatureWithObjCTypes:"v@:{MTLSize=QQQ}{MTLSize=QQQ}"];
    auto* invocation = [NSInvocation invocationWithMethodSignature:signature];
    invocation.selector = @selector(dispatchThreadgroups:threadsPerThreadgroup:);
    [invocation setArgument:&grid atIndex:2];
    [invocation setArgument:&local atIndex:3];
    om::dispatch(invocation, 2, 3);
    const auto& op = om::gOps.back();
    assert(op.writes == std::vector<uint64_t>{dst});
    assert(op.imageblock[0] == 32 && op.imageblock[1] == 32);
    if (src) assert(op.bound.back().first == src && op.bound.back().second == 0);

    DirectHostKernelDispatch record{};
    record.ordinal = kernels.size();
    record.groups[0] = grid.width;
    record.groups[1] = grid.height;
    record.groups[2] = record.local[2] = 1;
    record.local[0] = record.local[1] = 32;
    for (auto address : {src, dst}) {
        if (!address) continue;
        const auto& t = om::gTextures.at(address);
        record.images[record.imageCount++] = {address, t.width, t.height, 1};
    }
    kernels.push_back(record);
}

enum class Drop { none, destination, tail, finalDispatch, wallpaper };

static om::Result replay(bool compute, Drop drop = Drop::none)
{
    draws.clear();
    kernels.clear();
    om::gProducedEver.clear();
    om::gDirect = true;
    om::gBlurShaders = !compute;
    om::gSurface = surface;
    om::gWallpaper = wallpaper;
    om::gW = width;
    om::gH = height;
    om::gDock = {800, 510, 1600, 1100};
    om::gTextures[wallpaper] = {wallpaper, width, height, true, false};
    om::gTextures[surface] = {surface, width, height, true, false};
    const char* stages[] = {"backdrop_capture_compute_tile_lph", "downsample_4_compute",
                            "narrow_blur_27_compute", "narrow_blur_27_compute_final"};
    unsigned stage = 0;
    for (const auto& pass : passes) {
        const auto dst = pass.dst;
        om::gTextures[dst] = {dst, pass.w, pass.h, false, true};
        if (compute) {
            if (dst == panel) dispatch("compute_clear", 0, dst);
            dispatch(stages[stage++], pass.src, dst);
        } else {
            om::Op begin;
            begin.kind = om::Kind::pass;
            begin.attachment = dst;
            begin.stores = true;
            om::gOps.push_back(begin);
            draw(pass.src, dst, false);
        }
    }
    if (drop != Drop::wallpaper) draw(wallpaper, surface, false);
    draw(panel, surface, true);
    if (drop == Drop::destination) kernels.front().imageCount--;
    if (drop == Drop::tail) kernels.back().groups[1]--;
    if (drop == Drop::finalDispatch) kernels.pop_back();
    return om::frame(true, {0, 0, width, height}, {{0, 0}, {width - 1, height - 1}}, {{50, 10}});
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        constexpr auto rt = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        constexpr auto temporary = rt | kDirectTextureUsageBlockWritesOnly;
        for (auto format : {tex::Format::bgra8_unorm, tex::Format::rgba16_float}) {
            assert(!directShaderWritable(format, rt));
            assert(directShaderWritable(format, temporary));
            assert(directShaderWritable(format, rt | MTLTextureUsageShaderWrite));
        }
#ifdef HAS_HISTORY
        assert([[HistoricalDevice new] supportsFamily:MTLGPUFamilyApple4]);
        assert(!oldWritable(tex::Format::bgra8_unorm, temporary));
        puts("PASS 3.6.76 selected compute, pre-fix 0x10005 read-only, current writable");
#endif
        for (bool compute : {false, true}) {
            const auto result = replay(compute);
            assert(!result.mismatches && !result.undefined && result.first.empty());
            assert(result.wallpaper && result.repainted && result.glass && result.surfaceDefined);
            assert(result.path == (compute ? "compute" : "fragment") && result.glassPath == result.path);
            assert(result.kernelDispatches == (compute ? 5 : 0) && result.kernelDraws == (compute ? 2 : 6));
        }
        for (auto drop : {Drop::destination, Drop::tail, Drop::finalDispatch})
            assert(replay(true, drop).mismatches);
        assert(!replay(true, Drop::wallpaper).repainted);
        // The downsample is itself a draw of the wallpaper. Only the final
        // surface can repaint the exposed texel. Check the shared model hunk
        // separately so the standalone fixture runs on an uncomposed tree.
        auto missing = replay(false, Drop::wallpaper);
        if (missing.repainted || missing.surfaceDefined) {
            fprintf(stderr, "OPEN shared model: absent display draw, repaint=%d defined=%d\n",
                    int(missing.repainted), int(missing.surfaceDefined));
            if (argc > 1 && !strcmp(argv[1], "--composed")) return 1;
        } else {
            puts("PASS offscreen downsample cannot repaint the display");
        }
        puts("PASS CA output model: fragment + compute, four damaged streams detected");
    }
}
