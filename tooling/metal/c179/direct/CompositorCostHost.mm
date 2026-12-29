/* SPDX-License-Identifier: MIT */
// What one displayed frame costs WindowServer in our driver: Core Animation's own renderer draws a full-size desktop into a
// chain of IOSurfaces on the Direct device, over the fake PianoA830 with a GPU that takes time (piano_phase3_host_gpu_timeline),
// so two or three frames are in flight as on the tablet. compositor-cost.sh runs it on two bundles and compares the lines.
//
// usage: compositor-cost-host BUNDLE SCENE FRAMES IN-FLIGHT [WIDTH HEIGHT]
//   SCENE  desktop   wallpaper, menu bar, four windows with rounded clips and shadows (one moves), a blurred dock with icons
//          weather   the desktop, and in front a 2116x1288 window whose picture changes every frame, with twelve blurred cards
//                    of rounded, clipped content: many backdrop copies and several composite passes per frame
//          capture   weather; every fifth frame is also drawn into a new IOSurface and handed to a reader after
//                    commitAndWaitUntilSubmitted, as WindowServer answers a screenshot. ring_late_ms is how long after
//                    that the ring has all of its passes: until then the reader's lock finds nothing to wait for (W-220)
//          editor    no Core Animation: a video editor's or a game's frame of 56 render and 4 compute encoders that take their
//                    textures from argument buffers, eight declared per encoder, with 2,000 such textures alive
//          editor500 the same frame with 500 alive: what the frame costs must not follow the textures it does not use
//          editorset that frame with nothing declared and all 500 in a residency set of the queue. Every encoder reaches
//                    them all, so this one does follow the set, and most of the worker's number is the mock's check of
//                    each descriptor: to compare two drivers, not in compositor-cost.sh
//
// COMPOSITOR_COST_APPLE4=0|1 replaces the device's answer for MTLGPUFamilyApple4 alone: the fragment and the compute backdrop
// blur in one and the same bundle.
//
// COMPOSITOR_COST_SAMPLES=N makes the fake GPU count N samples per draw instead of 1: with the pixels of a window, the passes
// whose layers the driver has counted go to tiles, as they do on the tablet.
//
// COMPOSITOR_COST_STEADY=NAME:SECONDS runs a process that never stops drawing instead, as WindowServer does: SECONDS at
// 60 frames per second (motion), 8 s with one frame per second (slow: a desktop at rest that still draws a blur now and then),
// 6 s without any (rest), and prints at the end of each what the process holds: its GPU memory (_mib) and its own heap (_heap_mib).
// The fake kernel's BOs lie on that heap and are taken off. The line's scene is SCENE_NAME.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <libproc.h>
#include <objc/runtime.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <malloc/malloc.h>
#include <objc/message.h>
#include <sys/resource.h>
#include <algorithm>
#include <deque>
#include <optional>
#include <string>
#include <vector>
#include "DirectBundleHost.hpp"
#include "../../direct-a830/render/DirectRenderC.h"

@interface NSObject (CompositorCost)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (BOOL)commitAndWaitUntilSubmitted;
@end

namespace {
template<class F> F* host(const char* name)
{
    auto* fn = reinterpret_cast<F*>(dlsym(RTLD_DEFAULT, name));
    if (!fn) { std::printf("FAIL: %s is missing (DYLD_INSERT_LIBRARIES)\n", name); std::exit(1); }
    return fn;
}
DirectHostStats stats()
{
    struct { DirectHostStats s; unsigned spare[64]; } room{};
    host<decltype(piano_phase3_host_stats)>("piano_phase3_host_stats")(&room.s);
    return room.s;
}
double cpuMs()
{
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3;
}
// Instructions so far in millions, the fake kernel's taken off: [0] on the main thread, [1] on all others. They repeat within
// 1 %, where CPU time moves by a tenth with what else the host runs.
struct Instructions { double main, workers; };
Instructions instructions()
{
    uint64_t self[2]{}, kernel[2]{};
    thread_selfcounts(1, self, sizeof(self));
    host<decltype(piano_phase3_host_kernel_instructions)>("piano_phase3_host_kernel_instructions")(kernel);
    rusage_info_v4 all{};
    proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&all));
    return {(double(self[0]) - double(kernel[0])) / 1e6,
            (double(all.ri_instructions) - double(self[0]) - double(kernel[1])) / 1e6};
}
// Core Animation compiles the scene's shaders in the background for seconds after the first frames, which a session does
// once. Wait until the process uses no CPU: three times 50 ms with less than half a millisecond, at most half a minute.
bool quiet()
{
    double last = cpuMs();
    for (int tries = 0, still = 0; tries < 600; ++tries) {
        usleep(50000);
        const double now = cpuMs();
        still = now - last < 0.5 ? still + 1 : 0;
        if (still == 3)
            return true;
        last = now;
    }
    return false;
}
struct Memory { double gpu, heap, footprint; };   // MiB
Memory memory()
{
    malloc_statistics_t all{};
    malloc_zone_statistics(nullptr, &all);
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count);
    const double gpu = stats().liveBytes / 1048576.0;
    return {gpu, all.size_in_use / 1048576.0 - gpu, vm.phys_footprint / 1048576.0};
}
CGColorRef rgb(double r, double g, double b, double a)
{
    static NSMutableArray* keep = [NSMutableArray new];
    CGColorRef c = CGColorCreateGenericRGB(r, g, b, a);
    [keep addObject:(__bridge_transfer id)c];
    return c;
}
id picture(int w, int h, double r, double g, double b)
{
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef c = CGBitmapContextCreate(nullptr, w, h, 8, 0, cs, uint32_t(kCGImageAlphaPremultipliedFirst) | uint32_t(kCGBitmapByteOrder32Little));
    for (int y = 0; y < h; y += 8) {
        const double t = double(y) / h;
        CGContextSetRGBFillColor(c, r * (1 - t) + 0.2 * t, g * (1 - t) + 0.4 * t, b * (1 - t) + 0.7 * t, 1);
        CGContextFillRect(c, CGRectMake(0, y, w, 8));
    }
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    CGColorSpaceRelease(cs);
    return (__bridge_transfer id)image;
}
CALayer* box(CGRect frame, CGColorRef color, double radius = 0, bool clip = false)
{
    CALayer* l = [CALayer layer];
    l.frame = frame;
    l.backgroundColor = color;
    l.cornerRadius = radius;
    l.masksToBounds = clip;
    return l;
}
CALayer* backdrop(CGRect frame, double radius, double blurRadius)
{
    CALayer* l = [objc_getClass("CABackdropLayer") layer];
    l.frame = frame;
    l.cornerRadius = radius;
    l.masksToBounds = YES;
    id blur = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("CAFilter"), sel_registerName("filterWithType:"), @"gaussianBlur");
    [blur setValue:@(blurRadius) forKey:@"inputRadius"];
    l.filters = @[blur];
    return l;
}
// A clipped, rounded container with content: Core Animation masks its corners with framebuffer fetch.
CALayer* card(CGRect frame, double radius, id content)
{
    CALayer* l = box(frame, rgb(0.95, 0.96, 0.98, 0.35), radius, true);
    CALayer* head = box(CGRectMake(0, 0, frame.size.width, 40), rgb(0.3, 0.4, 0.6, 0.4));
    [l addSublayer:head];
    CALayer* icon = box(CGRectMake(16, 56, 78, 78), nullptr, 18, true);
    icon.contents = content;
    [l addSublayer:icon];
    return l;
}
// The editor scene's frame.
struct Editor {
    static constexpr size_t used = 480, each = 8, encoders = 60;
    std::vector<id<MTLTexture>> textures;
    std::vector<id<MTLBuffer>> arguments;   // one per encoder: the handles of its eight textures
    id<MTLRenderPipelineState> pipeline;
    id<MTLComputePipelineState> kernel;
    id<MTLBuffer> result;
    const bool declares;   // each encoder its textures; else a residency set of the queue holds all

    Editor(id<MTLDevice> device, size_t alive, id<MTLCommandQueue> resident) : declares(!resident)
    {
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@R"(#include <metal_stdlib>
            using namespace metal;
            struct Layers { array<texture2d<float>, 8> t [[id(0)]]; };
            struct V { float4 p [[position]]; uint layer [[flat]]; };
            vertex V full(uint i [[vertex_id]], uint n [[instance_id]]) { return {float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1), n}; }
            fragment float4 layer(V v [[stage_in]], constant Layers& l [[buffer(0)]]) { return l.t[v.layer & 7].read(uint2(v.p.xy) & 31); }
            kernel void mix(constant Layers& l [[buffer(0)]], device float4* o [[buffer(1)]], uint i [[thread_position_in_grid]])
            { o[i] = l.t[i & 7].read(uint2(i, 0)); })" options:nil error:&error];
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"full"];
        desc.fragmentFunction = [library newFunctionWithName:@"layer"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pipeline = library ? [device newRenderPipelineStateWithDescriptor:desc error:&error] : nil;
        kernel = pipeline ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"mix"] error:&error] : nil;
        if (!kernel) { std::printf("FAIL: editor scene: %s\n", error.localizedDescription.UTF8String); std::exit(1); }
        auto* picture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        picture.storageMode = MTLStorageModeShared;
        std::vector<MTLResourceID> handles;
        for (size_t i = 0; i < alive; ++i) {
            textures.push_back([device newTextureWithDescriptor:picture]);
            handles.push_back(textures.back().gpuResourceID);
        }
        for (size_t e = 0; e < encoders; ++e)
            arguments.push_back([device newBufferWithBytes:&handles[e * each] length:each * sizeof(MTLResourceID) options:MTLResourceStorageModeShared]);
        result = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        if (declares)
            return;
        id<MTLResidencySet> set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
        for (id<MTLTexture> texture : textures)
            [set addAllocation:texture];
        [set commit];
        [resident addResidencySet:set];
    }
    void eachOf(size_t encoder, auto use) const
    {
        for (size_t i = encoder * each; declares && i < (encoder + 1) * each; ++i)
            use(textures[i]);
    }
    void encode(id<MTLCommandBuffer> commands, id<MTLTexture> target) const
    {
        for (size_t e = 0; e < encoders; ++e) {
            if (e % 15 == 14) {
                id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
                [encoder setComputePipelineState:kernel];
                [encoder setBuffer:arguments[e] offset:0 atIndex:0];
                [encoder setBuffer:result offset:0 atIndex:1];
                eachOf(e, [&](id<MTLTexture> t) { [encoder useResource:t usage:MTLResourceUsageRead]; });
                for (int i = 0; i < 4; ++i)
                    [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [encoder endEncoding];
                continue;
            }
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:pipeline];
            [encoder setFragmentBuffer:arguments[e] offset:0 atIndex:0];
            eachOf(e, [&](id<MTLTexture> t) { [encoder useResource:t usage:MTLResourceUsageRead stages:MTLRenderStageFragment]; });
            for (int i = 0; i < 8; ++i)
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:i];
            [encoder endEncoding];
        }
    }
};
IOSurfaceRef newSurface(int w, int h)
{
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(uint32_t('BGRA'))});
}
} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc < 5) { std::puts("usage: compositor-cost-host BUNDLE SCENE FRAMES IN-FLIGHT [WIDTH HEIGHT]"); return 2; }
        const std::string scene = argv[2];
        const int frames = atoi(argv[3]), inFlight = atoi(argv[4]), warm = 48;
        const int W = argc > 6 ? atoi(argv[5]) : 3048, H = argc > 6 ? atoi(argv[6]) : 2032;
        const bool capture = scene == "capture", weather = capture || scene == "weather";
        const bool editing = scene.starts_with("editor");
        host<void(unsigned)>("piano_phase3_host_setup")(0);
        void* bundle = dlopen([@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"].fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW);
        if (!bundle) { std::printf("FAIL: dlopen %s\n", dlerror()); return 1; }
        id<MTLDevice> device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:0x1000u];
        if (!device) { std::puts("FAIL: no device"); return 1; }
        if (const char* answer = getenv("COMPOSITOR_COST_APPLE4")) {
            Method method = class_getInstanceMethod(object_getClass(device), @selector(supportsFamily:));
            auto original = reinterpret_cast<BOOL (*)(id, SEL, MTLGPUFamily)>(method_getImplementation(method));
            const BOOL apple4 = atoi(answer) != 0;
            class_replaceMethod(object_getClass(device), @selector(supportsFamily:),
                imp_implementationWithBlock(^BOOL(id self, MTLGPUFamily family) {
                    return family == MTLGPUFamilyApple4 ? apple4 : original(self, @selector(supportsFamily:), family);
                }), method_getTypeEncoding(method));
        }
        void* engine = dlopen([@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/libpiano_a830_direct.dylib"].fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW);
        auto* fetches = reinterpret_cast<decltype(&piano_render_fbf_sync_stats)>(engine ? dlsym(engine, "piano_render_fbf_sync_stats") : nullptr);
        if (!fetches) { std::puts("FAIL: no piano_render_fbf_sync_stats in the engine"); return 1; }
        struct piano_render_fbf_sync_stats fetchedBefore{}, fetched{};
        // Engines before 12-26 build their register blocks for every stream and do not count them.
        auto* blocks = reinterpret_cast<decltype(&piano_render_state_blocks_built)>(dlsym(engine, "piano_render_state_blocks_built"));
        uint64_t blocksBefore = 0;
        host<void()>("piano_phase3_host_enable_display_holds")();
        host<void(uint32_t, uint32_t)>("piano_phase3_host_gpu_timeline")(20000, weather ? 60000 : 30000);
        // Tablet 1, u5-m, Weather: 6.9 ms and 3.7 ms for a 52 MiB BO (WindowServer's samples over its allocations).
        host<void(uint32_t, uint32_t)>("piano_phase3_host_large_bo_cost")(133000, 71000);
        if (const char* samples = getenv("COMPOSITOR_COST_SAMPLES"))
            host<decltype(piano_phase3_host_samples_per_draw)>("piano_phase3_host_samples_per_draw")(strtoull(samples, nullptr, 0));
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        std::vector<id<MTLTexture>> chain;
        for (int i = 0; i < inFlight + 1; ++i) {
            IOSurfaceRef surface = newSurface(W, H);
            chain.push_back([device newTextureWithDescriptor:td iosurface:surface plane:0]);
            CFRelease(surface);
        }

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        CALayer* root = box(CGRectMake(0, 0, W, H), nullptr);
        root.geometryFlipped = YES;
        CALayer* wall = box(root.bounds, nullptr);
        wall.contents = picture(W / 2, H / 2, 0.1, 0.5, 0.6);
        [root addSublayer:wall];
        id photo = picture(256, 256, 0.8, 0.3, 0.2), glyph = picture(100, 100, 0.3, 0.6, 0.9);
        CALayer* moved = nil;
        for (int i = 0; i < 4; ++i) {
            CALayer* w = box(CGRectMake(160 + i * 420, 140 + i * 130, 1120, 760), rgb(0.97, 0.97, 0.97, 1), 20);
            w.shadowOpacity = 0.45;
            w.shadowRadius = 36;
            w.shadowPath = (__bridge CGPathRef)CFBridgingRelease(CGPathCreateWithRoundedRect(w.bounds, 20, 20, nullptr));
            CALayer* clip = card(w.bounds, 20, photo);
            [w addSublayer:clip];
            [root addSublayer:w];
            moved = w;
        }
        CALayer* menu = box(CGRectMake(0, 0, W, 66), rgb(0.95, 0.95, 0.95, 0.5));
        [root addSublayer:backdrop(menu.frame, 0, 30)];
        [root addSublayer:menu];
        CALayer* sky = nil;
        if (weather) {
            CALayer* window = box(CGRectMake(466, 330, 2116, 1288), rgb(0.2, 0.4, 0.8, 1), 24, true);
            sky = box(window.bounds, nullptr);
            sky.contents = picture(1058, 644, 0.2, 0.4, 0.9);
            [window addSublayer:sky];
            for (int i = 0; i < 12; ++i) {
                const CGRect place = CGRectMake(560 + (i % 4) * 380, 40 + (i / 4) * 410, 350, 380);
                [window addSublayer:backdrop(place, 28, 40)];
                [window addSublayer:card(place, 28, glyph)];
            }
            [root addSublayer:window];
        }
        const CGRect dockFrame = CGRectMake(W / 2 - 760, H - 190, 1520, 160);
        [root addSublayer:backdrop(dockFrame, 44, 40)];
        CALayer* dock = box(dockFrame, rgb(1, 1, 1, 0.25), 44);
        for (int i = 0; i < 13; ++i) {
            CALayer* icon = box(CGRectMake(22 + i * 114, 30, 100, 100), nullptr, 22, true);
            icon.contents = glyph;
            [dock addSublayer:icon];
        }
        [root addSublayer:dock];
        [CATransaction commit];
        [CATransaction flush];

        CARenderer* renderer = [CARenderer rendererWithMTLTexture:chain[0] options:@{kCARendererMetalCommandQueue: queue}];
        renderer.layer = root;
        renderer.bounds = root.bounds;
        std::optional<Editor> editor;
        if (editing)
            editor.emplace(device, scene == "editor" ? 2000 : 500, scene == "editorset" ? queue : nil);
        const auto draw = [&](id<MTLTexture> target) {
            if (editor) {
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                editor->encode(commands, target);
                [commands commit];
                return commands;
            }
            [renderer setDestination:target];
            [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:nullptr];
            [renderer addUpdateRect:root.bounds];
            [renderer render];
            [renderer endFrame];
            // WindowServer's MetalContext::Flush.
            id<MTLCommandBuffer> flush = [queue commandBuffer];
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            [[flush renderCommandEncoderWithDescriptor:pass] endEncoding];
            [(id)flush commitAndWaitUntilSubmitted];
            return flush;
        };
        std::deque<id<MTLCommandBuffer>> shown;
        const CGPoint home = moved.position;
        const auto animate = [&](int f) {
            if (editor)
                return;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (weather)
                sky.contentsRect = CGRectMake(0, 0, 1, 1 - (f % 20) * 0.01);
            else
                moved.position = CGPointMake(home.x + (f % 60) * 6, home.y + (f % 60) * 3);
            [CATransaction commit];
            [CATransaction flush];
        };
        if (const char* plan = getenv("COMPOSITOR_COST_STEADY")) {
            const std::string name(plan, strcspn(plan, ":"));
            const double motion = atof(plan + std::min(name.size() + 1, strlen(plan)));
            int f = 0;
            unsigned failed = 0;
            const auto finish = [&](size_t left) {
                for (; shown.size() > left; shown.pop_front()) {
                    [shown.front() waitUntilCompleted];
                    failed += shown.front().status != MTLCommandBufferStatusCompleted;
                }
            };
            const auto play = [&](double seconds, double period) {
                const double end = CACurrentMediaTime() + seconds;
                for (double next = CACurrentMediaTime(); next < end; next = std::max(next + period, CACurrentMediaTime())) {
                    if (const double wait = next - CACurrentMediaTime(); wait > 0)
                        usleep(useconds_t(wait * 1e6));
                    @autoreleasepool {
                        animate(f);
                        shown.push_back(draw(chain[f++ % chain.size()]));
                        finish(size_t(inFlight));
                    }
                }
                return memory();
            };
            const Memory moving = play(motion, 1 / 60.0), slow = play(8, 1);
            finish(0);
            usleep(6000000);
            const Memory rest = memory();
            std::printf("compositor-cost scene=%s_%s frames=%d in_flight=%d size=%dx%d failed=%u motion_mib=%.1f motion_heap_mib=%.1f slow_mib=%.1f "
                        "slow_heap_mib=%.1f rest_mib=%.1f rest_heap_mib=%.1f motion_footprint=%.1f rest_footprint=%.1f frees_refused=%u refused_left=%u\n",
                        scene.c_str(), name.c_str(), f, inFlight, W, H, failed, moving.gpu, moving.heap, slow.gpu, slow.heap, rest.gpu, rest.heap,
                        moving.footprint, rest.footprint, stats().freesRefused, stats().refusedLeft);
            return failed ? 1 : 0;
        }
        DirectHostStats before{};
        Instructions began{};
        unsigned early = 0, handed = 0;
        double lateMs = 0, latestMs = 0;   // from the reader's turn to the ring having all of the picture's passes
        for (int f = 0; f < warm + frames; ++f) {
            @autoreleasepool {
                if (f && f <= warm && f % 12 == 0 && !quiet()) {
                    std::puts("FAIL: the process never came to rest between the warm frames");
                    return 1;
                }
                if (f == warm) {
                    host<void()>("piano_phase3_host_reset_peaks")();
                    before = stats();
                    fetches(&fetchedBefore);
                    blocksBefore = blocks ? blocks() : 0;
                    began = instructions();
                }
                animate(f);
                shown.push_back(draw(chain[f % chain.size()]));
                if (capture && f % 5 == 0) {
                    // A frame of its own surface, and the reader the moment the call returns.
                    IOSurfaceRef surface = newSurface(W, H);
                    id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surface plane:0];
                    id<MTLCommandBuffer> done = draw(target);
                    const auto at = stats().submits;
                    const auto returned = CACurrentMediaTime();
                    [done waitUntilScheduled];   // a buffer that writes an IOSurface: every job of it is in the ring
                    const double late = (CACurrentMediaTime() - returned) * 1e3;
                    [done waitUntilCompleted];
                    if (f >= warm) {
                        ++handed;
                        if (at < stats().submits) {
                            ++early;
                            lateMs += late;
                            latestMs = std::max(latestMs, late);
                        }
                    }
                    CFRelease(surface);
                }
                while (shown.size() > size_t(inFlight)) {
                    [shown.front() waitUntilCompleted];
                    shown.pop_front();
                }
            }
        }
        [shown.back() waitUntilCompleted];
        const auto ended = instructions();
        const auto after = stats();
        fetches(&fetched);
        const uint64_t blocksBuilt = blocks ? blocks() - blocksBefore : 0;
        unsigned failed = 0;
        for (auto cb : shown)
            failed += cb.status != MTLCommandBufferStatusCompleted;
        shown.clear();
        if (!getenv("COMPOSITOR_COST_NO_IDLE"))
            usleep(6000000);   // longer than the idle pool (250 ms) and the pass scratch (two periods of 2 s, each up to 0.5 s late)
        const auto idle = stats();
        const auto per = [&](double v) { return v / frames; };
        std::printf("compositor-cost scene=%s frames=%d in_flight=%d size=%dx%d failed=%u main_minsn=%.3f worker_minsn=%.3f kernel_calls=%.1f submits=%.2f "
                    "waits=%.2f sleeping_waits=%.2f allocs=%.2f frees=%.2f frees_refused=%.2f maps=%.2f passes=%.1f draws=%.1f tiles=%.1f flushes=%.1f compute_jobs=%.2f joined_computes=%.1f transient_mib=%.2f "
                    "peak_transient_mib=%.1f peak_mib=%.1f end_mib=%.1f idle_mib=%.1f captures=%u early_captures=%u ring_late_ms=%.2f ring_latest_ms=%.2f",
                    scene.c_str(), frames, inFlight, W, H, failed, per(ended.main - began.main), per(ended.workers - began.workers), per(after.kernelCalls - before.kernelCalls),
                    per(after.submits - before.submits), per(after.waits - before.waits), per(after.sleepingWaits - before.sleepingWaits),
                    per(after.boAllocs - before.boAllocs), per(after.boFrees - before.boFrees), per(after.freesRefused - before.freesRefused), per(after.boMaps - before.boMaps),
                    per(after.renders - before.renders), per(after.draws - before.draws), per(after.tiles - before.tiles), per(fetched.sysmem_flushes - fetchedBefore.sysmem_flushes),
                    per(after.compute - before.compute), per(after.joinedComputes - before.joinedComputes),
                    per((after.transientBytes - before.transientBytes) / 1048576.0), after.peakTransientBytes / 1048576.0,
                    after.peakLiveBytes / 1048576.0, after.liveBytes / 1048576.0, idle.liveBytes / 1048576.0, handed, early, early ? lateMs / early : 0, latestMs);
        if (blocks)
            std::printf(" state_blocks=%llu", (unsigned long long)blocksBuilt);
        std::puts("");
        return failed ? 1 : 0;
    }
}
