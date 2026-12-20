#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the Metal host checks that require only repository sources and Xcode."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TURNIP = HERE / "turnip-a830"
TESTS = TURNIP / "tests"
LINEAGE = HERE / "nam-ssbo-range/source/build/c179-frontend-inputs"
LINEAGE_BASE = LINEAGE / "AdrenoMetal/NativeBridgeMetalFrontend.mm"
LINEAGE_PATCHES = LINEAGE / "piano/tooling/metal/turnip-a830/frontend"
DIRECT_OVERLAY = HERE / "c179/direct/frontend-installed.patch"
DEDUP_PATCH = "0163-frontend-render-state-dedup.patch"

AIR_FIXTURE = """\
define void @fixture() {
  ret void
}
!air.visible = !{!0}
!0 = !{ptr @fixture, !1}
!1 = !{!"air.stitching_info", null}
"""

REPLAY_PREFIX = r"""// Generated frontend-level NBRenderEncoder replay harness.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <os/log.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct NmbCommandBuffer { int dummy; };
struct NmbEncoder { uint64_t id; };
struct NmbRenderPipeline { uint64_t tag; };
struct NmbDepthStencil { uint64_t tag; };
struct NmbBuffer { uint64_t tag; };
struct NmbTexture { uint64_t tag; };
struct NmbSampler { uint64_t tag; };
struct NmbRenderPassDescriptor { int dummy; };

static constexpr uint32_t NMB_ENCODER_STAGE_OBJECT = 3;
static constexpr uint32_t NMB_ENCODER_STAGE_MESH = 4;
static constexpr uint32_t NMB_ENCODER_STAGE_TILE = 5;
static constexpr bool gDrawStats = false;
enum : uint32_t {
    kDSPipeline = 1, kDSBuffer = 2, kDSOffset = 4, kDSBytes = 8,
    kDSTexture = 16, kDSSampler = 32, kDSDepth = 64, kDSViewport = 128, kDSOther = 256,
};
static std::atomic<uint64_t> gDraws{0};

using ParallelRecording = std::vector<std::function<void()>>;
static thread_local ParallelRecording *tParallelRecording = nullptr;
class RecordParallelCalls {
    ParallelRecording *previous;
public:
    explicit RecordParallelCalls(ParallelRecording &recording) : previous(tParallelRecording) { tParallelRecording = &recording; }
    ~RecordParallelCalls() { tParallelRecording = previous; }
};

template <class F> static void encodeLater(F &&work) {
    if (tParallelRecording) {
        tParallelRecording->emplace_back(std::forward<F>(work));
        return;
    }
    work();
}
#define ENCODE(...) encodeLater([=]{ __VA_ARGS__; })
#define NBLOG(...) do { if (false) NSLog(__VA_ARGS__); } while (0)

struct RuntimeState {
    uint64_t encoderId = 0;
    uint64_t pipeline = 0;
    bool hasPipeline = false;
    uint64_t depthStencil = 0;
    bool hasDepthStencil = false;
    uint64_t viewportBits[6] = {};
    size_t viewportCount = 0;
    uint64_t scissor[4] = {};
    size_t scissorCount = 0;
    uint64_t cull = 0;
    uint64_t winding = 0;
    uint64_t fill = 0;
    uint32_t blendBits[4] = {};
    bool hasBlend = false;
    uint32_t depthBiasBits[3] = {};
    bool hasDepthBias = false;
    uint32_t stencilFront = 0;
    uint32_t stencilBack = 0;
    bool hasStencil = false;
    bool ended = false;
};

struct DrawSnapshot {
    uint32_t drawIndex = 0;
    uint32_t vertexCount = 0;
    RuntimeState state;
};

struct RuntimeCounts {
    uint64_t pipeline = 0;
    uint64_t depthStencil = 0;
    uint64_t viewport = 0;
    uint64_t viewportsMulti = 0;
    uint64_t scissor = 0;
    uint64_t scissorsMulti = 0;
    uint64_t raster = 0;
    uint64_t depthBias = 0;
    uint64_t stencil = 0;
    uint64_t blend = 0;
    uint64_t draws = 0;
    uint64_t totalStateSetters() const {
        return pipeline + depthStencil + viewport + viewportsMulti + scissor + scissorsMulti +
               raster + depthBias + stencil + blend;
    }
};

static RuntimeCounts gCounts;
static std::vector<RuntimeState> gEncoders;
static std::vector<DrawSnapshot> gDrawSnapshots;
static std::vector<std::array<uint64_t, 3>> gRasterLog;

static RuntimeState &rtState(NmbEncoder *enc) {
    assert(enc && enc->id < gEncoders.size());
    return gEncoders[enc->id];
}

static NmbEncoder *rtNewEncoder() {
    uint64_t id = gEncoders.size();
    RuntimeState st;
    st.encoderId = id;
    gEncoders.push_back(st);
    auto *enc = new NmbEncoder{id};
    return enc;
}

static void rtResetAll() {
    gCounts = RuntimeCounts{};
    gEncoders.clear();
    gDrawSnapshots.clear();
    gRasterLog.clear();
}

extern "C" {
bool nmb_render_memory_barrier(NmbEncoder *, uint64_t, uint64_t, uint64_t) { return true; }
bool nmb_render_set_pipeline(NmbEncoder *e, NmbRenderPipeline *p) {
    gCounts.pipeline++;
    auto &s = rtState(e);
    s.hasPipeline = true;
    s.pipeline = p ? p->tag : 0;
    return p != nullptr;
}
bool nmb_render_set_depth_stencil(NmbEncoder *e, NmbDepthStencil *d) {
    gCounts.depthStencil++;
    auto &s = rtState(e);
    s.hasDepthStencil = true;
    s.depthStencil = d ? d->tag : 0;
    return true;
}
bool nmb_render_set_viewport(NmbEncoder *e, const double v[6]) {
    gCounts.viewport++;
    auto &s = rtState(e);
    memcpy(s.viewportBits, v, sizeof(s.viewportBits));
    s.viewportCount = 1;
    return true;
}
bool nmb_render_set_viewports(NmbEncoder *e, const double *v, size_t count) {
    gCounts.viewportsMulti++;
    auto &s = rtState(e);
    if (count > 0) memcpy(s.viewportBits, v, sizeof(s.viewportBits));
    s.viewportCount = count;
    return true;
}
bool nmb_render_set_scissor(NmbEncoder *e, const uint64_t r[4]) {
    gCounts.scissor++;
    auto &s = rtState(e);
    memcpy(s.scissor, r, sizeof(s.scissor));
    s.scissorCount = 1;
    return true;
}
bool nmb_render_set_scissors(NmbEncoder *e, const uint64_t *r, size_t count) {
    gCounts.scissorsMulti++;
    auto &s = rtState(e);
    if (count > 0) memcpy(s.scissor, r, sizeof(s.scissor));
    s.scissorCount = count;
    return true;
}
bool nmb_render_set_raster(NmbEncoder *e, uint64_t cull, uint64_t winding, uint64_t fill) {
    gCounts.raster++;
    gRasterLog.push_back({cull, winding, fill});
    if (cull > 2u || winding > 1u || fill > 1u) return false;
    auto &s = rtState(e);
    s.cull = cull;
    s.winding = winding;
    s.fill = fill;
    return true;
}
bool nmb_render_set_depth_bias(NmbEncoder *e, float bias, float slope, float clamp) {
    gCounts.depthBias++;
    auto &s = rtState(e);
    const float vals[3] = {bias, slope, clamp};
    memcpy(s.depthBiasBits, vals, sizeof(s.depthBiasBits));
    s.hasDepthBias = true;
    return true;
}
bool nmb_render_set_line_width(NmbEncoder *, float) { return true; }
bool nmb_render_set_depth_bounds(NmbEncoder *, float, float) { return true; }
bool nmb_render_set_depth_clip(NmbEncoder *, uint64_t) { return true; }
bool nmb_render_set_visibility_mode(NmbEncoder *, uint64_t, uint64_t) { return true; }
bool nmb_render_set_store(NmbEncoder *, uint32_t, uint64_t, bool) { return true; }
bool nmb_render_set_stencil_reference(NmbEncoder *e, uint32_t front, uint32_t back) {
    gCounts.stencil++;
    auto &s = rtState(e);
    s.stencilFront = front;
    s.stencilBack = back;
    s.hasStencil = true;
    return true;
}
bool nmb_render_set_blend_color(NmbEncoder *e, const float c[4]) {
    gCounts.blend++;
    auto &s = rtState(e);
    memcpy(s.blendBits, c, sizeof(s.blendBits));
    s.hasBlend = true;
    return true;
}
bool nmb_render_draw(NmbEncoder *e, uint64_t, uint32_t, uint32_t count, uint32_t, uint32_t) {
    gCounts.draws++;
    gDrawSnapshots.push_back({static_cast<uint32_t>(gDrawSnapshots.size() + 1), count, rtState(e)});
    return true;
}
bool nmb_render_draw_indexed(NmbEncoder *e, uint64_t, uint32_t count, uint64_t, NmbBuffer *, uint64_t, uint32_t, int32_t, uint32_t) {
    gCounts.draws++;
    gDrawSnapshots.push_back({static_cast<uint32_t>(gDrawSnapshots.size() + 1), count, rtState(e)});
    return true;
}
bool nmb_render_draw_indirect(NmbEncoder *, uint64_t, uint64_t, NmbBuffer *, uint64_t, NmbBuffer *, uint64_t) { return true; }
bool nmb_render_draw_mesh(NmbEncoder *, const uint64_t *, const uint64_t *, const uint64_t *, NmbBuffer *, uint64_t, bool) { return true; }
bool nmb_render_set_object_memory(NmbEncoder *, uint64_t, uint64_t) { return true; }
bool nmb_render_set_tile_threadgroup_memory(NmbEncoder *, uint64_t, uint64_t, uint32_t) { return true; }
bool nmb_render_dispatch_threads_per_tile(NmbEncoder *, const uint64_t[3]) { return true; }
bool nmb_render_dispatch_threads_per_tile_in_region(NmbEncoder *, const uint64_t[3], const uint64_t[6]) { return true; }
bool nmb_render_set_tessellation_factor_buffer(NmbEncoder *, NmbBuffer *, uint64_t, uint64_t) { return true; }
bool nmb_render_set_tessellation_factor_scale(NmbEncoder *, float) { return true; }
bool nmb_render_draw_patches(NmbEncoder *, uint32_t, uint32_t, uint32_t, NmbBuffer *, uint64_t, NmbBuffer *, uint64_t, uint32_t, uint32_t, NmbBuffer *, uint64_t) { return true; }
NmbEncoder *nmb_render_encoder_new_with_tile(NmbCommandBuffer *, const NmbRenderPassDescriptor *, uint64_t, uint64_t, uint64_t, uint64_t) { return rtNewEncoder(); }
bool nmb_render_begin_parallel_children(NmbEncoder *) { return true; }
bool nmb_render_next_parallel_child(NmbEncoder *e) {
    // Switching to the next secondary starts a fresh runtime render state (Metal defaults).
    auto &s = rtState(e);
    uint64_t id = s.encoderId;
    s = RuntimeState{};
    s.encoderId = id;
    return true;
}
bool nmb_encoder_end(NmbEncoder *e) {
    if (e) {
        rtState(e).ended = true;
        delete e;
    }
    return true;
}
}

static bool dumpDescribes() { return false; }
static bool dumpMaybe(id) { return false; }
static bool dumpShown(uint32_t) { return false; }
static void dumpLine(id, NSString *) {}
static void noteFormats(uint64_t) {}
static uint64_t hashBytes(const void *, size_t) { return 0; }
static void answerMissing(id, NSInvocation *) {}

@interface NBObject : NSObject
@property(nonatomic, copy) NSString *label;
@end
@implementation NBObject
@end

static std::atomic<int> gLivePipelines{0};
static std::atomic<int> gLiveDepthStencils{0};

@interface NBRenderPipeline : NBObject
@property(nonatomic) NmbRenderPipeline *handle;
@property(nonatomic) uint32_t stateFormat;
@end
@implementation NBRenderPipeline
- (instancetype)init {
    if ((self = [super init])) gLivePipelines++;
    return self;
}
- (void)dealloc {
    gLivePipelines--;
    delete _handle;
}
@end

@interface NBMeshRenderPipeline : NBRenderPipeline
@property(nonatomic) NSUInteger maxTotalThreadsPerObjectThreadgroup, maxTotalThreadsPerMeshThreadgroup;
@property(nonatomic) MTLSize requiredThreadsPerObjectThreadgroup, requiredThreadsPerMeshThreadgroup;
@end
@implementation NBMeshRenderPipeline
@end

@interface NBDepthStencil : NBObject
@property(nonatomic) NmbDepthStencil *handle;
@end
@implementation NBDepthStencil
- (instancetype)init {
    if ((self = [super init])) gLiveDepthStencils++;
    return self;
}
- (void)dealloc {
    gLiveDepthStencils--;
    delete _handle;
}
@end

@interface NBBuffer : NBObject
@property(nonatomic) NmbBuffer *handle;
@end
@implementation NBBuffer
- (void)dealloc { delete _handle; }
@end

struct EncodedWork { uint64_t draws = 0; };

@interface NBCommandBuffer : NBObject {
@public
    EncodedWork encodedWork;
}
@property(nonatomic) uint32_t dumpPasses;
@property(nonatomic, strong) NSMutableSet *resourceOwners;
@property(nonatomic, strong) NSMutableArray<NSString *> *refusals;
@property(nonatomic) BOOL parallelEncoderActive;
- (void)refuse:(NSString *)what;
@end
@implementation NBCommandBuffer
- (instancetype)init {
    if ((self = [super init])) {
        _resourceOwners = [NSMutableSet set];
        _refusals = [NSMutableArray array];
    }
    return self;
}
- (void)refuse:(NSString *)what {
    [_refusals addObject:what ?: @""];
}
@end

@interface NBEncoder : NBObject
@property(nonatomic) NmbEncoder *handle;
@property(nonatomic, strong) NBCommandBuffer *commandBuffer;
@property(nonatomic, strong) id dumpPipeline;
@property(nonatomic, strong) id dumpDepth;
@property(nonatomic) uint32_t dumpDraws;
@property(nonatomic) uint32_t drawIndex;
- (bool)check:(bool)ok what:(const char *)what;
- (void)noteState:(uint32_t)kind key:(uint32_t)key object:(const void *)object value:(uint64_t)value;
- (void)noteDraw;
- (void)dumpDraw:(NSString *)what;
- (void)closeDebugGroups;
- (void)pushDebugGroup:(NSString *)name;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)name;
- (void)recordEncoderInfo;
- (void)endEncoding;
- (void)bindVisibleTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables range:(NSRange)range stage:(uint32_t)stage;
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage;
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride;
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage;
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride;
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage;
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride;
- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage;
- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage;
- (void)sampler:(id<MTLSamplerState>)sampler lodMin:(float)a max:(float)b index:(NSUInteger)index stage:(uint32_t)stage;
- (void)useResourceObject:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(uint64_t)stages;
- (void)useHeap:(id<MTLHeap>)h stagesRaw:(uint64_t)stages;
- (void)fence:(id<MTLFence>)f stages:(uint64_t)stages update:(bool)update;
@end

@implementation NBEncoder
- (bool)check:(bool)ok what:(const char *)what {
    if (!ok) [_commandBuffer refuse:[NSString stringWithUTF8String:what]];
    return ok;
}
- (void)noteState:(uint32_t)kind key:(uint32_t)key object:(const void *)object value:(uint64_t)value { (void)kind; (void)key; (void)object; (void)value; }
- (void)noteDraw {}
- (void)dumpDraw:(NSString *)what { (void)what; }
- (void)closeDebugGroups {}
- (void)pushDebugGroup:(NSString *)name { (void)name; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)name { (void)name; }
- (void)recordEncoderInfo {}
- (void)endEncoding {
    NmbEncoder *h = _handle;
    _handle = nullptr;
    if (!h) { [_commandBuffer refuse:@"endEncoding twice"]; return; }
    [self check:nmb_encoder_end(h) what:"endEncoding"];
}
- (void)bindVisibleTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables range:(NSRange)range stage:(uint32_t)stage { (void)tables; (void)range; (void)stage; }
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage { (void)buffer; (void)offset; (void)index; (void)stage; }
- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride { (void)buffer; (void)offset; (void)index; (void)stage; (void)stride; }
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage { (void)offset; (void)index; (void)stage; }
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride { (void)offset; (void)index; (void)stage; (void)stride; }
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage { (void)bytes; (void)length; (void)index; (void)stage; }
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage stride:(NSUInteger)stride { (void)bytes; (void)length; (void)index; (void)stage; (void)stride; }
- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage { (void)texture; (void)index; (void)stage; }
- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage { (void)sampler; (void)index; (void)stage; }
- (void)sampler:(id<MTLSamplerState>)sampler lodMin:(float)a max:(float)b index:(NSUInteger)index stage:(uint32_t)stage { (void)sampler; (void)a; (void)b; (void)index; (void)stage; }
- (void)useResourceObject:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(uint64_t)stages { (void)r; (void)u; (void)stages; }
- (void)useHeap:(id<MTLHeap>)h stagesRaw:(uint64_t)stages { (void)h; (void)stages; }
- (void)fence:(id<MTLFence>)f stages:(uint64_t)stages update:(bool)update { (void)f; (void)stages; (void)update; }
@end

"""

REPLAY_SUFFIX = r"""
static NBRenderPipeline *makePipeline(uint64_t tag) {
    NBRenderPipeline *p = [NBRenderPipeline new];
    p.handle = new NmbRenderPipeline{tag};
    return p;
}

static NBDepthStencil *makeDepthStencil(uint64_t tag) {
    NBDepthStencil *d = [NBDepthStencil new];
    d.handle = new NmbDepthStencil{tag};
    return d;
}

static NBRenderEncoder *makeEncoder(NBCommandBuffer *cb) {
    NBRenderEncoder *enc = [NBRenderEncoder new];
    enc.commandBuffer = cb;
    enc.handle = rtNewEncoder();
    return enc;
}

static void printDrawJson(const DrawSnapshot &d) {
    const auto &s = d.state;
    printf("{\"draw\":%u,\"verts\":%u,\"enc\":%llu,"
           "\"pipe\":[%d,%llu],\"ds\":[%d,%llu],"
           "\"vp_n\":%zu,\"vp\":[%llu,%llu,%llu,%llu,%llu,%llu],"
           "\"sc_n\":%zu,\"sc\":[%llu,%llu,%llu,%llu],"
           "\"raster\":[%llu,%llu,%llu],"
           "\"blend\":[%d,%u,%u,%u,%u],"
           "\"bias\":[%d,%u,%u,%u],"
           "\"stencil\":[%d,%u,%u]}",
           d.drawIndex, d.vertexCount, (unsigned long long)s.encoderId,
           (int)s.hasPipeline, (unsigned long long)s.pipeline,
           (int)s.hasDepthStencil, (unsigned long long)s.depthStencil,
           s.viewportCount,
           (unsigned long long)s.viewportBits[0], (unsigned long long)s.viewportBits[1],
           (unsigned long long)s.viewportBits[2], (unsigned long long)s.viewportBits[3],
           (unsigned long long)s.viewportBits[4], (unsigned long long)s.viewportBits[5],
           s.scissorCount,
           (unsigned long long)s.scissor[0], (unsigned long long)s.scissor[1],
           (unsigned long long)s.scissor[2], (unsigned long long)s.scissor[3],
           (unsigned long long)s.cull, (unsigned long long)s.winding, (unsigned long long)s.fill,
           (int)s.hasBlend, s.blendBits[0], s.blendBits[1], s.blendBits[2], s.blendBits[3],
           (int)s.hasDepthBias, s.depthBiasBits[0], s.depthBiasBits[1], s.depthBiasBits[2],
           (int)s.hasStencil, s.stencilFront, s.stencilBack);
}

int main() {
    @autoreleasepool {
        rtResetAll();
        NBCommandBuffer *cb = [NBCommandBuffer new];
        id<MTLRenderPipelineState> p1 = (id<MTLRenderPipelineState>)makePipeline(0x101);
        id<MTLRenderPipelineState> p2 = (id<MTLRenderPipelineState>)makePipeline(0x102);
        id<MTLRenderPipelineState> p3 = (id<MTLRenderPipelineState>)makePipeline(0x103);
        id<MTLDepthStencilState> ds1 = (id<MTLDepthStencilState>)makeDepthStencil(0x201);

        const MTLViewport v1 = {0.0, 0.0, 3200.0, 2136.0, 0.0, 1.0};
        const MTLViewport v1NegZero = {0.0, 0.0, 3200.0, 2136.0, -0.0, 1.0};
        const MTLViewport v2 = {0.0, 0.0, 1600.0, 1068.0, 0.0, 1.0};
        const MTLViewport multiVp[2] = {v1, v2};
        const MTLScissorRect s1 = {0, 0, 3200, 2136};
        const MTLScissorRect s2 = {100, 200, 800, 600};
        const MTLScissorRect multiSc[2] = {s1, s2};

        // ---- Encoder 1: compositor-style pass with repeated state across 6 draws ----
        NBRenderEncoder *enc1 = makeEncoder(cb);
        // Draw 1: initial state + Metal raster defaults
        [enc1 setRenderPipelineState:p1];
        [enc1 setDepthStencilState:ds1];
        [enc1 setViewport:v1];
        [enc1 setScissorRect:s1];
        [enc1 setCullMode:MTLCullModeNone];
        [enc1 setFrontFacingWinding:MTLWindingClockwise];
        [enc1 setTriangleFillMode:MTLTriangleFillModeFill];
        [enc1 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:1.0f];
        [enc1 setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc1 setStencilReferenceValue:5];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        // Draw 2: 11 identical setters (including split stencil matching symmetric 5)
        [enc1 setRenderPipelineState:p1];
        [enc1 setDepthStencilState:ds1];
        [enc1 setViewport:v1];
        [enc1 setScissorRect:s1];
        [enc1 setCullMode:MTLCullModeNone];
        [enc1 setFrontFacingWinding:MTLWindingClockwise];
        [enc1 setTriangleFillMode:MTLTriangleFillModeFill];
        [enc1 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:1.0f];
        [enc1 setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc1 setStencilReferenceValue:5];
        [enc1 setStencilFrontReferenceValue:5 backReferenceValue:5];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];

        // Draw 3: only scissor (s2) and cull (Back) change
        [enc1 setRenderPipelineState:p1];
        [enc1 setDepthStencilState:ds1];
        [enc1 setViewport:v1];
        [enc1 setScissorRect:s2];
        [enc1 setCullMode:MTLCullModeBack];
        [enc1 setFrontFacingWinding:MTLWindingClockwise];
        [enc1 setTriangleFillMode:MTLTriangleFillModeFill];
        [enc1 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:1.0f];
        [enc1 setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc1 setStencilReferenceValue:5];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];

        // Draw 4: winding & fill transitions with duplicates
        [enc1 setCullMode:MTLCullModeBack];
        [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc1 setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc1 setTriangleFillMode:MTLTriangleFillModeLines];
        [enc1 setTriangleFillMode:MTLTriangleFillModeLines];
        [enc1 setScissorRect:s2];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:24];

        // Draw 5: p2, nil depthStencil, signed-zero viewport & blend, depth bias, split->sym stencil
        [enc1 setRenderPipelineState:p2];
        [enc1 setRenderPipelineState:p2];
        [enc1 setDepthStencilState:nil];
        [enc1 setDepthStencilState:nil];
        [enc1 setViewport:v1NegZero];
        [enc1 setViewport:v1NegZero];
        [enc1 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:-0.0f];
        [enc1 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:-0.0f];
        [enc1 setDepthBias:1.0f slopeScale:2.0f clamp:0.5f];
        [enc1 setDepthBias:1.0f slopeScale:2.0f clamp:0.5f];
        [enc1 setStencilFrontReferenceValue:3 backReferenceValue:9];
        [enc1 setStencilFrontReferenceValue:3 backReferenceValue:9];
        [enc1 setStencilReferenceValue:3];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:30];

        // Draw 6: multi-viewport & multi-scissor invalidate single-element caches
        [enc1 setViewports:multiVp count:2];
        [enc1 setViewport:v1NegZero];
        [enc1 setViewport:v1NegZero];
        [enc1 setScissorRects:multiSc count:2];
        [enc1 setScissorRect:s2];
        [enc1 setScissorRect:s2];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36];
        [enc1 endEncoding];

        // ---- Encoder 2: fresh encoder repeats Encoder 1's final state (must NOT dedup across encoders) ----
        NBRenderEncoder *enc2 = makeEncoder(cb);
        [enc2 setRenderPipelineState:p2];
        [enc2 setDepthStencilState:nil];
        [enc2 setViewport:v1NegZero];
        [enc2 setScissorRect:s2];
        [enc2 setCullMode:MTLCullModeBack];
        [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc2 setTriangleFillMode:MTLTriangleFillModeLines];
        [enc2 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:-0.0f];
        [enc2 setDepthBias:1.0f slopeScale:2.0f clamp:0.5f];
        [enc2 setStencilReferenceValue:3];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:42];

        // Repeat all 10 on Encoder 2 (all 10 dropped under dedup)
        [enc2 setRenderPipelineState:p2];
        [enc2 setDepthStencilState:nil];
        [enc2 setViewport:v1NegZero];
        [enc2 setScissorRect:s2];
        [enc2 setCullMode:MTLCullModeBack];
        [enc2 setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc2 setTriangleFillMode:MTLTriangleFillModeLines];
        [enc2 setBlendColorRed:1.0f green:0.5f blue:0.25f alpha:-0.0f];
        [enc2 setDepthBias:1.0f slopeScale:2.0f clamp:0.5f];
        [enc2 setStencilReferenceValue:3];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:48];
        [enc2 endEncoding];

        // ---- Encoder 3: fresh encoder raster default -> non-default -> back to default ----
        NBRenderEncoder *enc3 = makeEncoder(cb);
        [enc3 setRenderPipelineState:p3];
        [enc3 setCullMode:MTLCullModeNone];
        [enc3 setCullMode:MTLCullModeFront];
        [enc3 setCullMode:MTLCullModeNone];
        [enc3 setCullMode:MTLCullModeNone];
        [enc3 setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc3 setFrontFacingWinding:MTLWindingClockwise];
        [enc3 setFrontFacingWinding:MTLWindingClockwise];
        [enc3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:54];
        [enc3 endEncoding];

        assert(cb.refusals.count == 0);
        assert(gDrawSnapshots.size() == 9);
        const RuntimeCounts replayCounts = gCounts;
        const std::vector<DrawSnapshot> replayDraws = gDrawSnapshots;

#if DEDUP_AFTER
        // Exact per-setter counts on the replay prove every distinct state reached runtime once.
        assert(replayCounts.pipeline == 4);
        assert(replayCounts.depthStencil == 3);
        assert(replayCounts.viewport == 4);
        assert(replayCounts.viewportsMulti == 1);
        assert(replayCounts.scissor == 4);
        assert(replayCounts.scissorsMulti == 1);
        assert(replayCounts.raster == 10);
        assert(replayCounts.depthBias == 3);
        assert(replayCounts.stencil == 4);
        assert(replayCounts.blend == 3);
        assert(replayCounts.totalStateSetters() == 37);

        // ---- Extra check 1: out-of-range raster values forward intact without corrupting valid cache ----
        rtResetAll();
        NBCommandBuffer *cbErr = [NBCommandBuffer new];
        NBRenderEncoder *encErr = makeEncoder(cbErr);
        [encErr setCullMode:MTLCullModeBack];
        [encErr setFrontFacingWinding:MTLWindingCounterClockwise];
        [encErr setTriangleFillMode:MTLTriangleFillModeLines];
        assert(gRasterLog.size() == 3);
        [encErr setCullMode:(MTLCullMode)99];
        assert(gRasterLog.size() == 4 && gRasterLog.back() == (std::array<uint64_t, 3>{99, 1, 1}));
        assert(cbErr.refusals.count == 1);
        [encErr setCullMode:MTLCullModeBack]; // valid cache remained Back (2), so this drops
        assert(gRasterLog.size() == 4);
        [encErr setFrontFacingWinding:(MTLWinding)77];
        assert(gRasterLog.size() == 5 && gRasterLog.back() == (std::array<uint64_t, 3>{2, 77, 1}));
        [encErr setTriangleFillMode:(MTLTriangleFillMode)55];
        assert(gRasterLog.size() == 6 && gRasterLog.back() == (std::array<uint64_t, 3>{2, 1, 55}));
        [encErr setCullMode:MTLCullModeFront];
        assert(gRasterLog.size() == 7 && gRasterLog.back() == (std::array<uint64_t, 3>{1, 1, 1}));
        // Foreign pipeline/depthStencil refused without touching cache
        [encErr setRenderPipelineState:p1];
        const NSUInteger beforeForeign = cbErr.refusals.count;
        [encErr setRenderPipelineState:(id<MTLRenderPipelineState>)[NSObject new]];
        [encErr setDepthStencilState:(id<MTLDepthStencilState>)[NSObject new]];
        assert(cbErr.refusals.count == beforeForeign + 2);
        const uint64_t pipeBefore = gCounts.pipeline;
        [encErr setRenderPipelineState:p1]; // still cached!
        assert(gCounts.pipeline == pipeBefore);
        [encErr endEncoding];

        // ---- Extra check 2: strong cache retention prevents ABA reuse and releases on replacement/endEncoding ----
        const int basePipes = gLivePipelines.load();
        const int baseDS = gLiveDepthStencils.load();
        NBRenderEncoder *encKeep = makeEncoder(cb);
        @autoreleasepool {
            id<MTLRenderPipelineState> tmpP = (id<MTLRenderPipelineState>)makePipeline(0x901);
            id<MTLDepthStencilState> tmpD = (id<MTLDepthStencilState>)makeDepthStencil(0x902);
            [encKeep setRenderPipelineState:tmpP];
            [encKeep setDepthStencilState:tmpD];
            assert(gLivePipelines.load() == basePipes + 1);
            assert(gLiveDepthStencils.load() == baseDS + 1);
        }
        assert(gLivePipelines.load() == basePipes + 1);
        assert(gLiveDepthStencils.load() == baseDS + 1);
        [encKeep setRenderPipelineState:p1];
        [encKeep setDepthStencilState:nil];
        assert(gLivePipelines.load() == basePipes);
        assert(gLiveDepthStencils.load() == baseDS);
        @autoreleasepool {
            id<MTLRenderPipelineState> tmpP2 = (id<MTLRenderPipelineState>)makePipeline(0x903);
            [encKeep setRenderPipelineState:tmpP2];
            assert(gLivePipelines.load() == basePipes + 1);
        }
        assert(gLivePipelines.load() == basePipes + 1);
        [encKeep endEncoding];
        assert(gLivePipelines.load() == basePipes);

        // ---- Extra check 3: parallel render encoder children dedup independently (never across children) ----
        rtResetAll();
        NBCommandBuffer *cbPar = [NBCommandBuffer new];
        NBRenderEncoder *root = makeEncoder(cbPar);
        NBParallelRenderEncoder *par = [NBParallelRenderEncoder new];
        par.root = root;
        par.children = [NSMutableArray array];
        cbPar.parallelEncoderActive = YES;
        id<MTLRenderCommandEncoder> c1 = [par renderCommandEncoder];
        id<MTLRenderCommandEncoder> c2 = [par renderCommandEncoder];
        for (id<MTLRenderCommandEncoder> child : @[c1, c2]) {
            [child setRenderPipelineState:p1];
            [child setRenderPipelineState:p1];
            [child setViewport:v1];
            [child setViewport:v1];
            [child setScissorRect:s1];
            [child setScissorRect:s1];
            [child setCullMode:MTLCullModeBack];
            [child setCullMode:MTLCullModeBack];
            [child drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [child endEncoding];
        }
        [par endEncoding];
        assert(cbPar.refusals.count == 0);
        assert(gCounts.pipeline == 2 && gCounts.viewport == 2 && gCounts.scissor == 2 && gCounts.raster == 2);
        assert(gDrawSnapshots.size() == 2);
        for (const auto &snap : gDrawSnapshots) {
            assert(snap.state.hasPipeline && snap.state.pipeline == 0x101);
            assert(snap.state.viewportCount == 1 && snap.state.scissorCount == 1 && snap.state.cull == 2);
        }
#else
        assert(replayCounts.totalStateSetters() == 84);
#endif

        printf("{\"total\":%llu,\"pipeline\":%llu,\"depthStencil\":%llu,\"viewport\":%llu,"
               "\"viewportsMulti\":%llu,\"scissor\":%llu,\"scissorsMulti\":%llu,"
               "\"raster\":%llu,\"depthBias\":%llu,\"stencil\":%llu,\"blend\":%llu,\"draws\":[",
               (unsigned long long)replayCounts.totalStateSetters(),
               (unsigned long long)replayCounts.pipeline,
               (unsigned long long)replayCounts.depthStencil,
               (unsigned long long)replayCounts.viewport,
               (unsigned long long)replayCounts.viewportsMulti,
               (unsigned long long)replayCounts.scissor,
               (unsigned long long)replayCounts.scissorsMulti,
               (unsigned long long)replayCounts.raster,
               (unsigned long long)replayCounts.depthBias,
               (unsigned long long)replayCounts.stencil,
               (unsigned long long)replayCounts.blend);
        for (size_t i = 0; i < replayDraws.size(); i++) {
            if (i) printf(",");
            printDrawJson(replayDraws[i]);
        }
        printf("]}\n");
    }
    return 0;
}
"""


def stage_installed_frontend(out, include_dedup, include_direct=False):
    target = out / f"frontend-{'after' if include_dedup else 'before'}{'-direct' if include_direct else ''}.mm"
    env = {k: v for k, v in os.environ.items() if k != "NMB_FRAME_ROWS"}
    subprocess.run([sys.executable, "-B", LINEAGE_PATCHES / "piano-frontend-patch.py",
                    LINEAGE_BASE, target], env=env, check=True, capture_output=True)
    patches = sorted(LINEAGE_PATCHES.glob("*.patch"))
    names = [p.name for p in patches]
    if DEDUP_PATCH not in names:
        raise SystemExit(f"missing {DEDUP_PATCH} in {LINEAGE_PATCHES}")
    if not include_dedup:
        patches = patches[:names.index(DEDUP_PATCH)]
    if include_direct:
        patches = [*patches, DIRECT_OVERLAY]
    for patch in patches:
        with patch.open("rb") as src:
            res = subprocess.run(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", target],
                                 stdin=src, env={**env, "LC_ALL": "C"}, capture_output=True, text=True)
        if res.returncode != 0:
            raise SystemExit(f"patch {patch.name} failed at -F 0:\n{res.stdout}\n{res.stderr}")
    return target.read_text()


def run_render_state_dedup_replay(out):
    before_src = stage_installed_frontend(out, include_dedup=False)
    after_src = stage_installed_frontend(out, include_dedup=True)
    # Also verify the Direct A830 Hybrid frontend overlay still applies cleanly at -F 0 after 0163.
    stage_installed_frontend(out, include_dedup=True, include_direct=True)

    start_marker = "static constexpr uint32_t kDepthStore=8,kStencilStore=9;\n"
    end_marker = 'extern "C" bool nmb_blit_sync_resource('
    results = {}
    for label, src, after_flag, include_dir in (
        ("before", before_src, 0, LINEAGE_PATCHES),
        ("after", after_src, 1, TURNIP / "frontend"),
        ("after_fallback", after_src, 1, LINEAGE_PATCHES),
    ):
        begin = src.index(start_marker)
        end = src.index(end_marker, begin)
        unit = out / f"render_state_replay_{label}.mm"
        binary = out / f"render_state_replay_{label}"
        unit.write_text(REPLAY_PREFIX + src[begin:end] + REPLAY_SUFFIX)
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-mmacosx-version-min=14.0", "-fobjc-arc",
                        "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-Wno-deprecated-declarations", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", f"-DDEDUP_AFTER={after_flag}",
                        "-I", include_dir, unit, "-o", binary,
                        "-framework", "Foundation", "-framework", "Metal"], check=True)
        proc = subprocess.run([binary], check=True, capture_output=True, text=True, timeout=30)
        results[label] = json.loads(proc.stdout)

    if results["after"] != results["after_fallback"]:
        raise SystemExit("render-state dedup replay diverged between primary and fallback header include paths")
    before, after = results["before"], results["after"]
    if before["draws"] != after["draws"]:
        raise SystemExit(f"render-state dedup changed draw state!\nbefore={before['draws']}\nafter={after['draws']}")
    removed = before["total"] - after["total"]
    if removed <= 0 or removed != 47 or before["total"] != 84:
        raise SystemExit(f"unexpected replay counts: before={before['total']} after={after['total']}")
    print(f"PASS frontend NBRenderEncoder replay: {len(after['draws'])}/{len(before['draws'])} draws keep identical state, "
          f"calls-removed={removed}/{before['total']} (pipeline {before['pipeline']}->{after['pipeline']}, "
          f"ds {before['depthStencil']}->{after['depthStencil']}, vp {before['viewport']}->{after['viewport']}, "
          f"sc {before['scissor']}->{after['scissor']}, raster {before['raster']}->{after['raster']}, "
          f"bias {before['depthBias']}->{after['depthBias']}, stencil {before['stencil']}->{after['stencil']}, "
          f"blend {before['blend']}->{after['blend']}; out-of-range, retention, parallel-child, direct-overlay OK)")


def main():
    subprocess.run([sys.executable, HERE / "check-bundle-paths.py", "--self-test"], check=True)
    subprocess.run([sys.executable, TURNIP / "test-turnip-abi-contracts.py", "DeviceSelectors"], check=True)
    for script in (HERE / "build-turnip-a830.sh", TURNIP / "ab-pr20/build-turnip-ab.sh",
                   *sorted(TURNIP.glob("test-*-host.sh"))):
        subprocess.run(["bash", "-n", script], check=True)
    with tempfile.TemporaryDirectory(prefix="metal-host-") as tmp:
        out = Path(tmp)
        source, bitcode = out / "fixture.ll", out / "fixture.bc"
        source.write_text(AIR_FIXTURE)
        subprocess.run(["xcrun", "clang", "-Wno-override-module", "-x", "ir", "-emit-llvm", "-c",
                        source, "-o", bitcode], check=True)
        binary = out / "air_signature_host"
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", TURNIP / "frontend", TESTS / "air_signature_host.cpp", "-o", binary], check=True)
        subprocess.run([binary, bitcode], check=True, timeout=30)
        state_cache = out / "render_state_cache_host"
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", TURNIP / "frontend", TESTS / "test_render_state_cache.cpp", "-o", state_cache], check=True)
        subprocess.run([state_cache], check=True, timeout=30)
        run_render_state_dedup_replay(out)
        subprocess.run([sys.executable, TESTS / "frontend_pressure_host.py", "--mock-iosurface", "--out", tmp], check=True)
        trace = out / "render_trace_host"
        frameworks = ("Foundation", "Metal", "IOSurface", "CoreGraphics", "ImageIO", "QuartzCore", "CoreVideo", "CoreText")
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-mmacosx-version-min=14.0", "-fobjc-arc", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all", TURNIP / "render_trace_host.mm",
                        "-o", trace, *(arg for name in frameworks for arg in ("-framework", name))], check=True)
        for args, expected in ((("plugin", "64", "64", "only-plugin"), 2),
                               (("system", "-1", "64", "out.png"), 2),
                               (("plugin", "64", "64", "/usr/lib/libSystem.B.dylib", "turnip", "cache"), 1)):
            result = subprocess.run([trace, *args], capture_output=True, text=True, timeout=10)
            if result.returncode != expected:
                raise SystemExit(f"render trace: expected exit {expected}, got {result.returncode}\n{result.stderr}")
        print("PASS render trace rejects incomplete arguments, invalid dimensions and a missing plugin entry point")


if __name__ == "__main__":
    main()
