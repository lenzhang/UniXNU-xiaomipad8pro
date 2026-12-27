/* SPDX-License-Identifier: MIT */
// Replays a front-end recording (FrontendRecord.hpp, PFR1) through BUNDLE's Direct device over the bundle-host
// harness's fake PianoA830 (DirectBundleInterposer.cpp + DirectRenderMock.cpp, loaded with DYLD_INSERT_LIBRARIES as
// test-bundle-host.sh and test-ca-desktop-host.sh do). Every recorded object is created with its recorded sizes,
// formats and storage; buffers hold zeros (no payload is ever recorded). Render pipelines use the harness's
// mesh_vs / flat_fs with the recorded attachment formats and sample count; the replay binds its own vertex buffer at
// vertex slot 0 and moves the app's vertex bindings up by one slot, so the recorded buffers are bound (hazards,
// residency) without being fetched as vertices. A `commit CB 1` is commitAndWaitUntilSubmitted. A `swap CB TEX` is the swap
// the compositor programmed after it: the replay asks the harness's NativeGopDisplay hold table whether it may be
// programmed, and the display then shows TEX. A recording without `swaps=` in its header names no swaps: the replay asks
// after every such commit and no surface is ever the display's, so its hold counts say nothing.
//
// usage: frontend-replay-host BUNDLE RENDER-METALLIB RECORDING [--fast]
//   --fast: do not pace commits by their recorded time stamps.
// Prints `replay-...` lines (see analyze-frontend-replay.py) and exits 0 when the replay itself ran; command-buffer
// failures are results, not replay errors.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "FrontendRecord.hpp"

@interface NSObject (FrontendReplayDirectInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (uint64_t)globalTraceObjectID;
@end

namespace {

[[noreturn]] void fatal(const std::string& what)
{
    std::fprintf(stdout, "replay-error %s\n", what.c_str());
    std::fflush(stdout);
    std::exit(2);
}

// The shared prefix of DirectHostStats in every tree the replay runs on (fields after batchedJobs moved in v6).
struct HostStatsPrefix {
    unsigned openAttempts, opens, closes;
    unsigned icdLoads, legacy, compute, dispatches, renders, blits;
    unsigned waits, busy;
    unsigned boImports, boMaps;
    uint64_t boAllocatedBytes;
    uint64_t liveBOs, liveImports, liveImportBytes;
    unsigned retired, draws, binDraws, tiles, resolves, importedWrites;
    unsigned dependencyBarriers, cachedReadDispatches, pipelinedDispatches;
    unsigned scratchDispatches, scratchChanges;
    uint64_t scratchAddress;
    unsigned inlineBlits, dispatchesAtLastInlineBlit;
    uint64_t waitTimeoutNs;
    unsigned swaps, scanoutSuccess;
    uint32_t pixel;
    uint64_t order;
    unsigned peakInFlight;
    unsigned renderJobs, passes, batchedJobs;
};

bool readHostStats(HostStatsPrefix& out)
{
    auto stats = reinterpret_cast<void (*)(void*)>(dlsym(RTLD_DEFAULT, "piano_phase3_host_stats"));
    if (!stats)
        return false;
    struct { HostStatsPrefix prefix; unsigned spare[256]; } s{};
    stats(&s);
    out = s.prefix;
    return true;
}

uint32_t bytesPerElement(MTLPixelFormat format)
{
    switch (format) {
    case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Uint: case MTLPixelFormatStencil8:
        return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: case MTLPixelFormatDepth16Unorm:
    case MTLPixelFormatB5G6R5Unorm:
        return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRG32Float:
    case MTLPixelFormatDepth32Float_Stencil8: case MTLPixelFormatBGRA10_XR: case MTLPixelFormatBGRA10_XR_sRGB:
        return 8;
    case MTLPixelFormatRGBA32Float:
        return 16;
    default:
        return 4;
    }
}

uint32_t surfaceFourCC(MTLPixelFormat format)
{
    switch (format) {
    case MTLPixelFormatRGBA16Float: return 'RGhA';
    case MTLPixelFormatBGR10A2Unorm: return 'l10r';
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: return 'RGBA';
    case MTLPixelFormatR8Unorm: return 'L008';
    default: return 'BGRA';
    }
}

struct Counters {
    uint64_t lines = 0, unknown = 0, cbs = 0, committed = 0, syncCommits = 0, presents = 0;
    uint64_t render = 0, blit = 0, compute = 0, draws = 0, indexedDraws = 0, dispatches = 0, blitOps = 0;
    uint64_t fenceUpdates = 0, fenceWaits = 0, signals = 0, waits = 0, resources = 0, resourceBytes = 0;
    uint64_t swapsShown = 0, swapsDropped = 0, swapsTimedOut = 0, swapsNamed = 0, heapFull = 0, encoderRefused = 0, missingRefs = 0;
};

struct Completion {
    std::mutex lock;
    uint64_t completed = 0, failed = 0, other = 0;
    std::map<std::string, uint64_t> details;
};

class Replay {
public:
    Replay(id<MTLDevice> device, id<MTLLibrary> shaders, bool pace) : device_(device), shaders_(shaders), pace_(pace)
    {
        objects_ = [NSMutableDictionary dictionary];
        encoders_ = [NSMutableDictionary dictionary];
        cbs_ = [NSMutableDictionary dictionary];
        committed_ = [NSMutableArray array];
        holdSwap_ = reinterpret_cast<bool (*)(uint64_t*, uint64_t, uint64_t)>(
            dlsym(RTLD_DEFAULT, "piano_phase3_host_swap_fence_at"));
        admitSurface_ = reinterpret_cast<void (*)(uint32_t, unsigned)>(dlsym(RTLD_DEFAULT, "piano_phase3_host_admit_surface"));
        start_ = mach_absolute_time();
        mach_timebase_info(&timebase_);
    }

    void line(const std::string& text)
    {
        ++c_.lines;
        if (text.empty() || text[0] == '#')
            return;
        std::istringstream in(text);
        std::vector<std::string> t;
        for (std::string token; in >> token;)
            t.push_back(token);
        if (t.empty())
            return;
        if (t[0][0] == 'e' && t[0].size() > 1 && std::isdigit(static_cast<unsigned char>(t[0][1])) && t.size() >= 2) {
            encoderOp(t);
            return;
        }
        const auto& op = t[0];
        if (op == "pfr" || op == "eof") return;
        if (op == "queue") { put(n(t, 1), [device_ newCommandQueue]); return; }
        if (op == "buf") { newBuffer(n(t, 1), n(t, 2), n(t, 3), nil); return; }
        if (op == "hbuf") { newBuffer(n(t, 1), n(t, 3), n(t, 4), get(n(t, 2))); return; }
        if (op == "tex") { newTexture(t, 1, nil); return; }
        if (op == "htex") { newTexture(t, 2, get(n(t, 2))); return; }
        if (op == "heap") { newHeap(t); return; }
        if (op == "fence") { put(n(t, 1), [device_ newFence]); return; }
        if (op == "event") {
            put(n(t, 1), n(t, 2) ? (id)[device_ newSharedEvent] : (id)[device_ newEvent]);
            return;
        }
        if (op == "rpso") { newRenderPipeline(t); return; }
        if (op == "cpso") { newComputePipeline(n(t, 1)); return; }
        if (op == "free") { [objects_ removeObjectForKey:@(n(t, 1))]; return; }
        if (op == "cb") {
            id<MTLCommandQueue> queue = get(n(t, 2));
            if (!queue) { ++c_.missingRefs; return; }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            cbs_[@(n(t, 1))] = cb;
            ++c_.cbs;
            return;
        }
        if (op == "render") { beginRender(t); return; }
        if (op == "blit") { beginBlit(t); return; }
        if (op == "compute") { beginCompute(t); return; }
        if (op == "signal" || op == "wait") {
            id<MTLCommandBuffer> cb = cbs_[@(n(t, 1))];
            id<MTLEvent> event = get(n(t, 2));
            if (!cb || !event) { ++c_.missingRefs; return; }
            if (op == "signal") { [cb encodeSignalEvent:event value:n(t, 3)]; ++c_.signals; }
            else { [cb encodeWaitForEvent:event value:n(t, 3)]; ++c_.waits; }
            return;
        }
        if (op == "present") { ++c_.presents; return; }
        if (op == "commit") { commit(t); return; }
        if (op == "swap") {
            id<MTLTexture> shown = get(n(t, 2));
            if (!cbs_[@(n(t, 1))] || !shown.iosurface) { ++c_.missingRefs; return; }
            ++c_.swapsNamed;
            if (swap() && admitSurface_)
                admitSurface_(IOSurfaceGetID(shown.iosurface), 0);
            return;
        }
        if (op == "waitdone" || op == "waitsched") {
            id<MTLCommandBuffer> cb = cbs_[@(n(t, 1))];
            if (!cb) { ++c_.missingRefs; return; }
            if (cb.status < MTLCommandBufferStatusCommitted) return;   // the app waited on an uncommitted buffer
            if (op == "waitdone") [cb waitUntilCompleted]; else [cb waitUntilScheduled];
            return;
        }
        if (op == "evset") {
            id<MTLSharedEvent> event = get(n(t, 1));
            if (![event conformsToProtocol:@protocol(MTLSharedEvent)]) { ++c_.missingRefs; return; }
            event.signaledValue = n(t, 2);
            return;
        }
        ++c_.unknown;
        if (c_.unknown <= 5)
            std::printf("replay-unknown %s\n", text.substr(0, 160).c_str());
    }

    void finish()
    {
        // Encoders the recording never ended (recording window closed mid-buffer) are ended so the queue drains.
        for (NSNumber* key in encoders_.allKeys)
            [(id<MTLCommandEncoder>)encoders_[key] endEncoding];
        [encoders_ removeAllObjects];
        const uint64_t deadline = mach_absolute_time() + nanosToAbs(60ull * NSEC_PER_SEC);
        for (id<MTLCommandBuffer> cb in committed_) {
            while (cb.status < MTLCommandBufferStatusCompleted && mach_absolute_time() < deadline)
                usleep(1000);
        }
        uint64_t uncommitted = 0;
        for (NSNumber* key in cbs_) {
            id<MTLCommandBuffer> cb = cbs_[key];
            if (cb.status < MTLCommandBufferStatusCommitted)
                ++uncommitted;
        }
        // Give completion handlers a moment to run.
        for (int i = 0; i < 200; ++i) {
            std::lock_guard lock(done_.lock);
            if (done_.completed + done_.failed + done_.other >= c_.committed)
                break;
            usleep(5000);
        }
        HostStatsPrefix h{};
        const bool host = readHostStats(h);
        std::lock_guard lock(done_.lock);
        std::printf("replay-result program=%s lines=%llu unknown_lines=%llu missing_refs=%llu command_buffers=%llu "
                    "committed=%llu completed=%llu failed=%llu not_completed=%llu uncommitted=%llu "
                    "render_encoders=%llu blit_encoders=%llu compute_encoders=%llu encoder_refused=%llu draws=%llu "
                    "indexed_draws=%llu dispatches=%llu blit_ops=%llu fence_updates=%llu fence_waits=%llu "
                    "event_signals=%llu event_waits=%llu resources=%llu resource_bytes=%llu sync_commits=%llu "
                    "swaps_shown=%llu swaps_dropped=%llu swaps_timed_out=%llu swaps_named=%llu heap_full=%llu presents=%llu wall_ms=%llu\n",
                    program_.c_str(), U(c_.lines), U(c_.unknown), U(c_.missingRefs), U(c_.cbs), U(c_.committed),
                    U(done_.completed), U(done_.failed),
                    U(c_.committed - std::min(c_.committed, done_.completed + done_.failed + done_.other)),
                    U(uncommitted), U(c_.render), U(c_.blit), U(c_.compute), U(c_.encoderRefused), U(c_.draws),
                    U(c_.indexedDraws), U(c_.dispatches), U(c_.blitOps), U(c_.fenceUpdates), U(c_.fenceWaits),
                    U(c_.signals), U(c_.waits), U(c_.resources), U(c_.resourceBytes), U(c_.syncCommits),
                    U(c_.swapsShown), U(c_.swapsDropped), U(c_.swapsTimedOut), U(c_.swapsNamed), U(c_.heapFull), U(c_.presents),
                    U(absToNanos(mach_absolute_time() - start_) / 1000000));
        for (const auto& [detail, count] : done_.details)
            std::printf("replay-failure count=%llu detail=%s\n", U(count), detail.c_str());
        if (host)
            std::printf("replay-host renders=%u passes=%u render_jobs=%u batched_jobs=%u blits=%u compute=%u "
                        "dispatches=%u draws=%u bin_draws=%u tiles=%u resolves=%u waits=%u busy=%u bo_maps=%u "
                        "bo_allocated_bytes=%llu peak_in_flight=%u imports=%u\n",
                        h.renders, h.passes, h.renderJobs, h.batchedJobs, h.blits, h.compute, h.dispatches, h.draws,
                        h.binDraws, h.tiles, h.resolves, h.waits, h.busy, h.boMaps, U(h.boAllocatedBytes),
                        h.peakInFlight, h.boImports);
        std::fflush(stdout);
    }

    void release(uint64_t key) { [objects_ removeObjectForKey:@(key)]; }
    void setNamedSwaps(bool named) { namedSwaps_ = named; }
    void setProgram(const std::string& program) { program_ = program; }
    uint64_t elapsedNs() const { return absToNanos(mach_absolute_time() - start_); }

private:
    static unsigned long long U(uint64_t v) { return static_cast<unsigned long long>(v); }
    uint64_t absToNanos(uint64_t abs) const { return abs * timebase_.numer / timebase_.denom; }
    uint64_t nanosToAbs(uint64_t ns) const { return ns * timebase_.denom / timebase_.numer; }

    static uint64_t n(const std::vector<std::string>& t, size_t i)
    {
        if (i >= t.size())
            return 0;
        return std::strtoull(t[i].c_str(), nullptr, 10);
    }
    void put(uint64_t key, id object)
    {
        if (!object) {
            ++c_.missingRefs;
            return;
        }
        objects_[@(key)] = object;
    }
    id get(uint64_t key) { return key ? objects_[@(key)] : nil; }

    void newBuffer(uint64_t key, uint64_t length, uint64_t options, id<MTLHeap> heap)
    {
        length = std::max<uint64_t>(length, 4);
        id<MTLBuffer> buffer = heap ? [heap newBufferWithLength:length options:options]
                                    : [device_ newBufferWithLength:length options:options];
        ++c_.resources;
        c_.resourceBytes += length;
        put(key, buffer);
    }

    void newTexture(const std::vector<std::string>& t, size_t base, id<MTLHeap> heap)
    {
        // tex ID TYPE FORMAT W H D MIPS ARRAY SAMPLES USAGE STORAGE IOS
        const size_t o = heap ? 1 : 0;
        auto* desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType(n(t, 2 + o));
        desc.pixelFormat = MTLPixelFormat(n(t, 3 + o));
        desc.width = std::max<uint64_t>(1, n(t, 4 + o));
        desc.height = std::max<uint64_t>(1, n(t, 5 + o));
        desc.depth = std::max<uint64_t>(1, n(t, 6 + o));
        desc.mipmapLevelCount = std::max<uint64_t>(1, n(t, 7 + o));
        desc.arrayLength = std::max<uint64_t>(1, n(t, 8 + o));
        desc.sampleCount = std::max<uint64_t>(1, n(t, 9 + o));
        desc.usage = MTLTextureUsage(n(t, 10 + o));
        desc.storageMode = MTLStorageMode(n(t, 11 + o));
        const bool surfaceBacked = n(t, 12 + o) != 0;
        id<MTLTexture> texture = nil;
        const uint64_t bpe = bytesPerElement(desc.pixelFormat);
        if (surfaceBacked) {
            const uint64_t row = (desc.width * bpe + 63) & ~uint64_t(63);
            NSDictionary* props = @{
                (id)kIOSurfaceWidth: @(desc.width), (id)kIOSurfaceHeight: @(desc.height),
                (id)kIOSurfaceBytesPerElement: @(bpe), (id)kIOSurfaceBytesPerRow: @(row),
                (id)kIOSurfacePixelFormat: @(surfaceFourCC(desc.pixelFormat)),
            };
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (surface) {
                desc.storageMode = MTLStorageModeShared;
                texture = [device_ newTextureWithDescriptor:desc iosurface:surface plane:0];
                CFRelease(surface);
            }
        } else {
            texture = heap ? [heap newTextureWithDescriptor:desc] : [device_ newTextureWithDescriptor:desc];
            // The app reuses a heap's memory as its buffers complete, which is at other moments in a replay.
            if (!texture && heap) {
                texture = [device_ newTextureWithDescriptor:desc];
                ++c_.heapFull;
            }
        }
        ++c_.resources;
        c_.resourceBytes += desc.width * desc.height * desc.depth * desc.arrayLength * desc.sampleCount * bpe;
        put(n(t, 1), texture);
        (void)base;
    }

    void newHeap(const std::vector<std::string>& t)
    {
        auto* desc = [MTLHeapDescriptor new];
        desc.size = std::max<uint64_t>(n(t, 2), 4096);
        desc.storageMode = MTLStorageMode(n(t, 3));
        desc.type = MTLHeapType(n(t, 4));
        ++c_.resources;
        c_.resourceBytes += desc.size;
        put(n(t, 1), [device_ newHeapWithDescriptor:desc]);
    }

    void newRenderPipeline(const std::vector<std::string>& t)
    {
        // rpso ID SAMPLES DEPTH STENCIL C0 [C1 ...]
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [shaders_ newFunctionWithName:@"mesh_vs"];
        desc.rasterSampleCount = std::max<uint64_t>(1, n(t, 2));
        desc.depthAttachmentPixelFormat = MTLPixelFormat(n(t, 3));
        desc.stencilAttachmentPixelFormat = MTLPixelFormat(n(t, 4));
        bool anyColor = false;
        for (size_t i = 5; i < t.size() && i - 5 < 8; ++i) {
            desc.colorAttachments[i - 5].pixelFormat = MTLPixelFormat(n(t, i));
            anyColor |= n(t, i) != 0;
        }
        if (anyColor)
            desc.fragmentFunction = [shaders_ newFunctionWithName:@"flat_fs"];
        auto* vertex = [MTLVertexDescriptor new];
        vertex.attributes[0].format = MTLVertexFormatFloat4;
        vertex.attributes[3].format = MTLVertexFormatFloat2;
        vertex.attributes[3].offset = 16;
        vertex.layouts[0].stride = 24;
        desc.vertexDescriptor = vertex;
        NSError* error = nil;
        id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pso)
            std::printf("replay-note render pipeline %llu refused: %s\n", U(n(t, 1)),
                        error.localizedDescription.UTF8String ?: "?");
        put(n(t, 1), pso);
    }

    void newComputePipeline(uint64_t key)
    {
        NSError* error = nil;
        id<MTLFunction> function = [shaders_ newFunctionWithName:@"xr_compute"];
        id<MTLComputePipelineState> pso = function ? [device_ newComputePipelineStateWithFunction:function error:&error] : nil;
        put(key, pso);
    }

    static bool parseAttachment(const std::string& value, uint64_t out[4])
    {
        out[0] = out[1] = out[2] = out[3] = 0;
        size_t i = 0;
        std::stringstream in(value);
        for (std::string part; std::getline(in, part, ',') && i < 4; ++i)
            out[i] = std::strtoull(part.c_str(), nullptr, 10);
        return i >= 3;
    }

    void beginRender(const std::vector<std::string>& t)
    {
        // render E CB W H [cN=TEX,LOAD,STORE[,RESOLVE]]... [d=...] [s=...] [vis=BUF]
        id<MTLCommandBuffer> cb = cbs_[@(n(t, 2))];
        if (!cb) { ++c_.missingRefs; return; }
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        bool attachments = false;
        for (size_t i = 5; i < t.size(); ++i) {
            const auto eq = t[i].find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = t[i].substr(0, eq), value = t[i].substr(eq + 1);
            uint64_t a[4];
            if (key == "vis") {
                pass.visibilityResultBuffer = get(std::strtoull(value.c_str(), nullptr, 10));
                continue;
            }
            if (!parseAttachment(value, a))
                continue;
            MTLRenderPassAttachmentDescriptor* attachment = nil;
            if (key == "d") attachment = pass.depthAttachment;
            else if (key == "s") attachment = pass.stencilAttachment;
            else if (key.size() >= 2 && key[0] == 'c') {
                const unsigned index = unsigned(std::strtoul(key.c_str() + 1, nullptr, 10));
                if (index < 8) attachment = pass.colorAttachments[index];
            }
            if (!attachment)
                continue;
            attachment.texture = get(a[0]);
            if (a[0] && !attachment.texture)
                ++c_.missingRefs;
            attachment.loadAction = MTLLoadAction(a[1]);
            attachment.storeAction = MTLStoreAction(a[2]);
            if (a[3])
                attachment.resolveTexture = get(a[3]);
            attachments |= attachment.texture != nil;
        }
        if (!attachments) {
            pass.renderTargetWidth = std::max<uint64_t>(1, n(t, 3));
            pass.renderTargetHeight = std::max<uint64_t>(1, n(t, 4));
            pass.defaultRasterSampleCount = 1;
        }
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        ++c_.render;
        if (!encoder) { ++c_.encoderRefused; return; }
        encoders_[@(n(t, 1))] = encoder;
    }

    void beginBlit(const std::vector<std::string>& t)
    {
        id<MTLCommandBuffer> cb = cbs_[@(n(t, 2))];
        if (!cb) { ++c_.missingRefs; return; }
        id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];
        ++c_.blit;
        if (!encoder) { ++c_.encoderRefused; return; }
        encoders_[@(n(t, 1))] = encoder;
    }

    void beginCompute(const std::vector<std::string>& t)
    {
        id<MTLCommandBuffer> cb = cbs_[@(n(t, 2))];
        if (!cb) { ++c_.missingRefs; return; }
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoderWithDispatchType:MTLDispatchType(n(t, 3))];
        ++c_.compute;
        if (!encoder) { ++c_.encoderRefused; return; }
        encoders_[@(n(t, 1))] = encoder;
    }

    id<MTLBuffer> vertexBuffer(uint64_t vertices)
    {
        const uint64_t bytes = std::max<uint64_t>(vertices, 3) * 24;
        if (!vertices_ || vertices_.length < bytes) {
            const uint64_t size = std::max<uint64_t>(bytes, 64 * 1024);
            vertices_ = [device_ newBufferWithLength:size options:MTLResourceStorageModeShared];
            std::memset(vertices_.contents, 0, size);
        }
        return vertices_;
    }

    id<MTLTexture> computeTexture()
    {
        if (!computeTexture_) {
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16
                                                                           height:16 mipmapped:NO];
            computeTexture_ = [device_ newTextureWithDescriptor:desc];
            computeBuffer_ = [device_ newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        }
        return computeTexture_;
    }

    void encoderOp(const std::vector<std::string>& t)
    {
        const uint64_t key = std::strtoull(t[0].c_str() + 1, nullptr, 10);
        id encoder = encoders_[@(key)];
        const auto& op = t[1];
        if (!encoder) {
            // Ops of a refused encoder are dropped with it.
            return;
        }
        auto m = [&](size_t i) { return n(t, i + 1); };   // fields after the op
        if (op == "end") {
            [(id<MTLCommandEncoder>)encoder endEncoding];
            [encoders_ removeObjectForKey:@(key)];
            return;
        }
        if (op == "ufence" || op == "wfence") {
            id<MTLFence> fence = get(m(1));
            if (!fence) { ++c_.missingRefs; return; }
            const bool update = op == "ufence";
            update ? ++c_.fenceUpdates : ++c_.fenceWaits;
            if ([encoder conformsToProtocol:@protocol(MTLRenderCommandEncoder)]) {
                if (update) [(id<MTLRenderCommandEncoder>)encoder updateFence:fence afterStages:MTLRenderStages(m(2))];
                else [(id<MTLRenderCommandEncoder>)encoder waitForFence:fence beforeStages:MTLRenderStages(m(2))];
            } else if ([encoder conformsToProtocol:@protocol(MTLBlitCommandEncoder)]) {
                if (update) [(id<MTLBlitCommandEncoder>)encoder updateFence:fence];
                else [(id<MTLBlitCommandEncoder>)encoder waitForFence:fence];
            } else {
                if (update) [(id<MTLComputeCommandEncoder>)encoder updateFence:fence];
                else [(id<MTLComputeCommandEncoder>)encoder waitForFence:fence];
            }
            return;
        }
        if ([encoder conformsToProtocol:@protocol(MTLRenderCommandEncoder)]) {
            id<MTLRenderCommandEncoder> r = encoder;
            if (op == "pso") {
                id<MTLRenderPipelineState> pso = get(m(1));
                if (!pso) { ++c_.missingRefs; return; }
                [r setRenderPipelineState:pso];
                [r setVertexBuffer:vertexBuffer(3) offset:0 atIndex:0];
            } else if (op == "vb" || op == "fb") {
                id<MTLBuffer> buffer = get(m(2));
                if (!buffer) { ++c_.missingRefs; return; }
                const uint64_t offset = std::min<uint64_t>(m(3), buffer.length - 1);
                if (op == "vb" && m(1) + 1 < 31) [r setVertexBuffer:buffer offset:offset atIndex:m(1) + 1];
                else if (op == "fb" && m(1) < 31) [r setFragmentBuffer:buffer offset:offset atIndex:m(1)];
            } else if (op == "vbytes" || op == "fbytes") {
                std::vector<uint8_t> zeros(std::min<uint64_t>(std::max<uint64_t>(m(2), 4), 4096));
                if (op == "vbytes" && m(1) + 1 < 31) [r setVertexBytes:zeros.data() length:zeros.size() atIndex:m(1) + 1];
                else if (op == "fbytes" && m(1) < 31) [r setFragmentBytes:zeros.data() length:zeros.size() atIndex:m(1)];
            } else if (op == "vt" || op == "ft") {
                id<MTLTexture> texture = get(m(2));
                if (!texture) { ++c_.missingRefs; return; }
                if (op == "vt") [r setVertexTexture:texture atIndex:m(1)];
                else [r setFragmentTexture:texture atIndex:m(1)];
            } else if (op == "draw") {
                [r setVertexBuffer:vertexBuffer(m(2) + m(3)) offset:0 atIndex:0];
                [r drawPrimitives:MTLPrimitiveType(m(1)) vertexStart:m(2) vertexCount:m(3)
                    instanceCount:std::max<uint64_t>(1, m(4))];
                ++c_.draws;
            } else if (op == "drawi") {
                id<MTLBuffer> index = get(m(4));
                if (!index) { ++c_.missingRefs; return; }
                [r drawIndexedPrimitives:MTLPrimitiveType(m(1)) indexCount:m(2) indexType:MTLIndexType(m(3))
                             indexBuffer:index indexBufferOffset:m(5) instanceCount:std::max<uint64_t>(1, m(6))];
                ++c_.draws;
                ++c_.indexedDraws;
            } else if (op == "use") {
                id<MTLResource> resource = get(m(1));
                if (!resource) { ++c_.missingRefs; return; }
                [r useResource:resource usage:MTLResourceUsage(m(2)) stages:MTLRenderStageVertex | MTLRenderStageFragment];
            } else if (op == "useheap") {
                id<MTLHeap> heap = get(m(1));
                if (!heap) { ++c_.missingRefs; return; }
                [r useHeap:heap stages:MTLRenderStageVertex | MTLRenderStageFragment];
            } else {
                unknownOp(t);
            }
            return;
        }
        if ([encoder conformsToProtocol:@protocol(MTLBlitCommandEncoder)]) {
            id<MTLBlitCommandEncoder> b = encoder;
            ++c_.blitOps;
            if (op == "fill") {
                id<MTLBuffer> buffer = get(m(1));
                if (!buffer) { ++c_.missingRefs; return; }
                const uint64_t off = std::min<uint64_t>(m(2), buffer.length);
                const uint64_t len = std::min<uint64_t>(m(3), buffer.length - off);
                if (len) [b fillBuffer:buffer range:NSMakeRange(off, len) value:0];
            } else if (op == "cbb") {
                id<MTLBuffer> src = get(m(1)), dst = get(m(3));
                if (!src || !dst) { ++c_.missingRefs; return; }
                const uint64_t len = std::min({m(5), src.length - std::min<uint64_t>(m(2), src.length),
                                               dst.length - std::min<uint64_t>(m(4), dst.length)});
                if (len) [b copyFromBuffer:src sourceOffset:m(2) toBuffer:dst destinationOffset:m(4) size:len];
            } else if (op == "ctt") {
                id<MTLTexture> src = get(m(1)), dst = get(m(2));
                if (!src || !dst) { ++c_.missingRefs; return; }
                NSUInteger w = std::min(src.width, dst.width), h = std::min(src.height, dst.height);
                if (m(3) && m(4)) { w = std::min<NSUInteger>(w, m(3)); h = std::min<NSUInteger>(h, m(4)); }
                const MTLSize size = MTLSizeMake(w, h, 1);
                [b copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                         toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            } else if (op == "cbt" || op == "ctb") {
                const bool toTexture = op == "cbt";
                id<MTLBuffer> buffer = get(toTexture ? m(1) : m(2));
                id<MTLTexture> texture = get(toTexture ? m(2) : m(1));
                if (!buffer || !texture) { ++c_.missingRefs; return; }
                // Optional OFF PITCH W H (recorded); a synthetic line without them copies the whole texture.
                const uint64_t bpe = bytesPerElement(texture.pixelFormat);
                const uint64_t width = m(5) ? std::min<uint64_t>(m(5), texture.width) : texture.width;
                uint64_t height = m(6) ? std::min<uint64_t>(m(6), texture.height) : texture.height;
                const uint64_t row = std::max<uint64_t>(m(4), width * bpe);
                const uint64_t offset = std::min<uint64_t>(m(3), buffer.length);
                if (row * height > buffer.length - offset)
                    height = (buffer.length - offset) / std::max<uint64_t>(row, 1);
                if (!height || !width) return;
                const MTLSize size = MTLSizeMake(width, height, 1);
                if (toTexture)
                    [b copyFromBuffer:buffer sourceOffset:offset sourceBytesPerRow:row sourceBytesPerImage:row * height
                           sourceSize:size toTexture:texture destinationSlice:0 destinationLevel:0
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                else
                    [b copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                            sourceSize:size toBuffer:buffer destinationOffset:offset destinationBytesPerRow:row
                destinationBytesPerImage:row * height];
            } else if (op == "mips") {
                id<MTLTexture> texture = get(m(1));
                if (!texture) { ++c_.missingRefs; return; }
                [b generateMipmapsForTexture:texture];
            } else {
                --c_.blitOps;
                unknownOp(t);
            }
            return;
        }
        id<MTLComputeCommandEncoder> c = encoder;
        if (op == "cpso") {
            id<MTLComputePipelineState> pso = get(m(1));
            if (!pso) { ++c_.missingRefs; return; }
            [c setComputePipelineState:pso];
            [c setTexture:computeTexture() atIndex:0];
            [c setBuffer:computeBuffer_ offset:0 atIndex:0];
        } else if (op == "cbuf") {
            id<MTLBuffer> buffer = get(m(2));
            if (!buffer) { ++c_.missingRefs; return; }
            if (m(1) + 1 < 31) [c setBuffer:buffer offset:std::min<uint64_t>(m(3), buffer.length - 1) atIndex:m(1) + 1];
        } else if (op == "ctex") {
            id<MTLTexture> texture = get(m(2));
            if (!texture) { ++c_.missingRefs; return; }
            if (m(1) + 1 < 31) [c setTexture:texture atIndex:m(1) + 1];
        } else if (op == "cbytes") {
            std::vector<uint8_t> zeros(std::min<uint64_t>(std::max<uint64_t>(m(2), 4), 4096));
            if (m(1) + 1 < 31) [c setBytes:zeros.data() length:zeros.size() atIndex:m(1) + 1];
        } else if (op == "dispatch") {
            [c dispatchThreadgroups:MTLSizeMake(std::max<uint64_t>(1, m(1)), std::max<uint64_t>(1, m(2)),
                                                std::max<uint64_t>(1, m(3)))
              threadsPerThreadgroup:MTLSizeMake(std::max<uint64_t>(1, m(4)), std::max<uint64_t>(1, m(5)),
                                                std::max<uint64_t>(1, m(6)))];
            ++c_.dispatches;
        } else if (op == "use") {
            id<MTLResource> resource = get(m(1));
            if (!resource) { ++c_.missingRefs; return; }
            [c useResource:resource usage:MTLResourceUsage(m(2))];
        } else {
            unknownOp(t);
        }
    }

    void unknownOp(const std::vector<std::string>& t)
    {
        ++c_.unknown;
        if (c_.unknown <= 5)
            std::printf("replay-unknown %s %s\n", t[0].c_str(), t[1].c_str());
    }

    void commit(const std::vector<std::string>& t)
    {
        id<MTLCommandBuffer> cb = cbs_[@(n(t, 1))];
        if (!cb) { ++c_.missingRefs; return; }
        const bool sync = n(t, 2) != 0;
        const uint64_t at = n(t, 3);
        if (pace_ && at) {
            const uint64_t target = at * 1000;
            const uint64_t now = elapsedNs();
            if (target > now)
                usleep(useconds_t(std::min<uint64_t>((target - now) / 1000, 1000000)));
        }
        Completion* done = &done_;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            std::lock_guard lock(done->lock);
            if (buffer.status == MTLCommandBufferStatusCompleted) {
                ++done->completed;
            } else if (buffer.status == MTLCommandBufferStatusError) {
                ++done->failed;
                std::string detail = buffer.error.localizedDescription.UTF8String ?: "(no description)";
                for (auto& ch : detail)
                    if (ch == '\n' || ch == '\r') ch = ' ';
                if (detail.size() > 240)
                    detail.resize(240);
                ++done->details[detail];
            } else {
                ++done->other;
            }
        }];
        ++c_.committed;
        [committed_ addObject:cb];
        if (!sync) {
            [cb commit];
            return;
        }
        ++c_.syncCommits;
        ((BOOL (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commitAndWaitUntilSubmitted"));
        if (!namedSwaps_)
            swap();
    }

    // The compositor programs its swap after commitAndWaitUntilSubmitted returned; NativeGopDisplay defers it until the
    // hold ends (go) or fails (drop). True: programmed.
    bool swap()
    {
        if (!holdSwap_)
            return false;
        const uint64_t submittedAt = mach_absolute_time();
        uint64_t fence = 0;
        const uint64_t before = elapsedNs();
        if (holdSwap_(&fence, 2000, submittedAt)) {
            ++c_.swapsShown;
            return true;
        }
        if (elapsedNs() - before >= 1900ull * 1000000)
            ++c_.swapsTimedOut;
        else
            ++c_.swapsDropped;
        return false;
    }

    id<MTLDevice> device_;
    id<MTLLibrary> shaders_;
    bool pace_;
    NSMutableDictionary<NSNumber*, id>* objects_;
    NSMutableDictionary<NSNumber*, id>* encoders_;
    NSMutableDictionary<NSNumber*, id<MTLCommandBuffer>>* cbs_;
    NSMutableArray<id<MTLCommandBuffer>>* committed_;
    id<MTLBuffer> vertices_ = nil;
    id<MTLTexture> computeTexture_ = nil;
    id<MTLBuffer> computeBuffer_ = nil;
    bool (*holdSwap_)(uint64_t*, uint64_t, uint64_t) = nullptr;
    void (*admitSurface_)(uint32_t, unsigned) = nullptr;
    bool namedSwaps_ = false;
    uint64_t start_ = 0;
    mach_timebase_info_data_t timebase_{};
    Counters c_;
    Completion done_;
    std::string program_;
};

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc < 4) {
            std::fprintf(stderr, "usage: %s BUNDLE RENDER-METALLIB RECORDING [--fast]\n", argv[0]);
            return 2;
        }
        const bool pace = !(argc > 4 && std::strcmp(argv[4], "--fast") == 0);
        std::ifstream in(argv[3]);
        if (!in)
            fatal("cannot read the recording");
        std::string header;
        std::getline(in, header);
        std::string program;
        {
            std::istringstream fields(header);
            std::string magic, version;
            fields >> magic >> version;
            if (magic != "pfr" || std::atoi(version.c_str()) != piano::direct::record::kVersion)
                fatal("not a PFR1 recording");
            for (std::string token; fields >> token;)
                if (token.rfind("program=", 0) == 0)
                    program = token.substr(8);
        }
        // The front end reads the program name when the device opens (WindowServer gets its own defaults).
        if (!program.empty())
            setprogname(strdup(program.c_str()));
        auto setup = reinterpret_cast<void (*)(unsigned)>(dlsym(RTLD_DEFAULT, "piano_phase3_host_setup"));
        auto holds = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "piano_phase3_host_enable_display_holds"));
        if (!setup || !holds)
            fatal("piano_phase3_host_setup missing (DYLD_INSERT_LIBRARIES phase3-iokit.dylib)");
        setup(0);   // DirectHostMode::native
        holds();
        NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
        void* plugin = dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW);
        if (!plugin)
            fatal(std::string("dlopen: ") + dlerror());
        Class principal = NSClassFromString(@"NativeAdrenoMetalDevice");
        if (!principal)
            fatal("no NativeAdrenoMetalDevice");
        id<MTLDevice> device = [[principal alloc] initWithAcceleratorPort:0x1000u];
        if (!device)
            fatal("open the Direct device over the fake PianoA830");
        NSError* error = nil;
        id<MTLLibrary> shaders = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
        if (!shaders)
            fatal("load the render test metallib");
        Replay replay(device, shaders, pace);
        replay.setProgram(program.empty() ? "?" : program);
        replay.setNamedSwaps(header.find(" swaps=") != std::string::npos);
        std::vector<std::string> lines;
        for (std::string text; std::getline(in, text);)
            lines.push_back(std::move(text));
        // The recorder sees no release of a heap's texture, and a compositor makes thousands of them in the same few megabytes:
        // each one goes after the last line that has its number.
        std::unordered_map<uint64_t, size_t> lastUse;
        for (size_t i = 0; i < lines.size(); ++i) {
            const char* at = lines[i].c_str();
            const bool made = lines[i].rfind("htex ", 0) == 0;
            for (char* end; *at; at = end) {
                while (*at && !std::isdigit(static_cast<unsigned char>(*at)))
                    ++at;
                const uint64_t number = std::strtoull(at, &end, 10);
                if (end == at)
                    break;
                if (const auto use = lastUse.find(number); use != lastUse.end())
                    use->second = i;
                else if (made)
                    lastUse.emplace(number, i);
                if (made)
                    break;   // the texture's own number comes first
            }
        }
        std::unordered_map<size_t, std::vector<uint64_t>> releases;
        for (const auto& [number, line] : lastUse)
            releases[line].push_back(number);
        for (size_t i = 0; i < lines.size(); ++i) {
            @autoreleasepool {
                replay.line(lines[i]);
                if (const auto over = releases.find(i); over != releases.end())
                    for (const auto number : over->second)
                        replay.release(number);
            }
        }
        replay.finish();
        // The front end's batch statistics go out at most every 10 s on a render submission: one late frame makes
        // the run's line appear (analyze-frontend-replay.py reads it from the unified log when it can).
        if (std::getenv("FRONTEND_REPLAY_STATS_TAIL")) {
            const uint64_t elapsed = replay.elapsedNs();
            if (elapsed < 10500ull * 1000000)
                usleep(useconds_t((10500ull * 1000000 - elapsed) / 1000));
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16
                                                                           height:16 mipmapped:NO];
            desc.usage = MTLTextureUsageRenderTarget;
            desc.storageMode = MTLStorageModePrivate;
            id<MTLTexture> target = [device newTextureWithDescriptor:desc];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> tail = [[device newCommandQueue] commandBuffer];
            [[tail renderCommandEncoderWithDescriptor:pass] endEncoding];
            [tail commit];
            [tail waitUntilCompleted];
            std::printf("replay-tail status=%ld render_cb=%llu\n", long(tail.status),
                        (unsigned long long)[(id)tail globalTraceObjectID]);
        }
        std::fflush(stdout);
    }
    return 0;
}
