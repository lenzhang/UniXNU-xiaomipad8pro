/* SPDX-License-Identifier: MIT */
// CADesktopHost (from the wsdrag workload): a WindowServer-shaped Core Animation scene rendered by CARenderer.
//
// A desktop-like layer tree (wallpaper image, menu bar with text, a dock with icons and a backdrop blur, four windows with
// shadows, rounded corners, title bars, image content and text lines) is rendered into an IOSurface texture, frame after frame,
// while the front window moves a few points per frame, as a window drag does. Per frame it measures the wall time from the layer
// change to the GPU's completion and the CPU time of every thread by name.
//
// usage: CADesktopHost [frames=240] [warmup=30] [W=1280] [H=800]
// env: WSDRAG_STATIC=1 leaves the window in place (an unchanged frame), WSDRAG_NOBLUR=1 drops the dock's backdrop blur,
//      WSDRAG_SHAPES=1 adds the rounded primitives the pad renders as polygons (a circle, a pill, a clipped image, bordered keys),
//      WSDRAG_SHADOW=1 adds shadow panels with and without a shadowPath, WSDRAG_BLUR=1 adds the vibrancy backdrop and a
//      backgroundFilters panel, WSDRAG_PARTIAL=1 renders frame 1 whole, then re-renders a changed text sublayer's region alone
//      (CARenderer's update rect),
//      WSDRAG_SURFACES=1 backs each window with an IOSurface (as client windows are), WSDRAG_WINDOWS=N windows (4),
//      WSDRAG_CENSUS=1 counts every Metal call and state Core Animation asks for, attributed to the calling image
//      (census lines at exit; WSDRAG_CENSUS_STREAM=1 also prints each first sighting at once; WSDRAG_CENSUS_ARGS=1 also counts
//      the arguments and answer of every integer device query),
//      WSDRAG_DEVICE_BUNDLE=<NativeAdrenoMetal.bundle> renders on that bundle's Direct device over the fake PianoA830 of
//      DirectBundleInterposer.cpp (DYLD_INSERT_LIBRARIES; see test-ca-desktop-host.sh),
//      WSDRAG_SIGSHIM=1 (with the census, Direct device) lends Direct objects the signature of a selector they lack from the
//      host's real Metal class, so a run lists every missing selector instead of ending at the first,
//      WSDRAG_LIBPROBE=<metallib> only loads that library on the device and prints the outcome.
//      WSDRAG_GLASS_TEXT=all|fill|displacement|highlight|shadow|inner-shadow replaces the desktop with glyph SDF glass;
//      WSDRAG_GLASS_TEXT_OUT=<external directory> exports pixels on system Metal only (not DirectRenderMock).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <pthread.h>
#include <atomic>
#include <map>
#include <string>
#include <vector>
#include <algorithm>

#include "CAGlassTextScene.inc"

static std::atomic<uint64_t> gDraws{0};
static IMP gOrig[4];
static void cnt0(id s, SEL c, MTLPrimitiveType t, NSUInteger a, NSUInteger b) { gDraws++; ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger))gOrig[0])(s, c, t, a, b); }
static void cnt1(id s, SEL c, MTLPrimitiveType t, NSUInteger a, NSUInteger b, NSUInteger n) { gDraws++; ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger))gOrig[1])(s, c, t, a, b, n); }
static void cnt2(id s, SEL c, MTLPrimitiveType t, NSUInteger n, MTLIndexType it, id ib, NSUInteger o) { gDraws++; ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger))gOrig[2])(s, c, t, n, it, ib, o); }
static void cnt3(id s, SEL c, MTLPrimitiveType t, NSUInteger n, MTLIndexType it, id ib, NSUInteger o, NSUInteger k) { gDraws++; ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger))gOrig[3])(s, c, t, n, it, ib, o, k); }

static void swizzleDraws(Class ec) {
    struct { SEL s; IMP f; } m[4] = {
        {@selector(drawPrimitives:vertexStart:vertexCount:), (IMP)cnt0},
        {@selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)cnt1},
        {@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:), (IMP)cnt2},
        {@selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:), (IMP)cnt3},
    };
    for (int i = 0; i < 4; i++) {
        Method me = class_getInstanceMethod(ec, m[i].s);
        if (me) gOrig[i] = method_setImplementation(me, m[i].f);
    }
}

// Swap-sync per-frame GPU timing capture (only installed when WSDRAG_SWAP_SYNC=1).
static std::mutex gSwapSyncCBMutex;
static __unsafe_unretained id gSwapSyncQueue = nil;
static bool gSwapSyncCapture = false;
static std::vector<id<MTLCommandBuffer>> gSwapSyncFrameCBs;
static IMP gOrigQueueCB[3];
static id recordSwapSyncCB(id self, id cb) {
    if (cb && self == gSwapSyncQueue) {
        std::lock_guard<std::mutex> lock(gSwapSyncCBMutex);
        if (gSwapSyncCapture) gSwapSyncFrameCBs.push_back((id<MTLCommandBuffer>)cb);
    }
    return cb;
}
static id swizCB0(id s, SEL c) { return recordSwapSyncCB(s, ((id (*)(id, SEL))gOrigQueueCB[0])(s, c)); }
static id swizCB1(id s, SEL c) { return recordSwapSyncCB(s, ((id (*)(id, SEL))gOrigQueueCB[1])(s, c)); }
static id swizCB2(id s, SEL c, id d) { return recordSwapSyncCB(s, ((id (*)(id, SEL, id))gOrigQueueCB[2])(s, c, d)); }
static void swizzleQueueCommandBuffers(Class qc, id queue) {
    gSwapSyncQueue = queue;
    struct { SEL s; IMP f; } m[3] = {
        {@selector(commandBuffer), (IMP)swizCB0},
        {@selector(commandBufferWithUnretainedReferences), (IMP)swizCB1},
        {@selector(commandBufferWithDescriptor:), (IMP)swizCB2},
    };
    for (int i = 0; i < 3; i++) {
        Method me = class_getInstanceMethod(qc, m[i].s);
        if (me) gOrigQueueCB[i] = method_setImplementation(me, m[i].f);
    }
}


// ---- census (WSDRAG_CENSUS=1): every Metal call Core Animation makes through the queue it was given, with the state it asks for.
// The queue handed to CARenderer is a forwarding proxy; so are the device, command buffers and encoders it hands out (never
// resources, which go back into real calls). Each call is counted by kind and selector; descriptors, textures and functions are
// summarised into unique strings with counts. Printed as `census <kind> <count> <what>` lines at exit.
#include <mutex>
#include <set>
#include <execinfo.h>
#include <dlfcn.h>
#include "DirectBundleHost.hpp"
static std::mutex gCensusLock;
static std::map<std::string, uint64_t> gCensus;
// Each key's first sighting is printed at once (a run that aborts still shows how far it got); the counts come at exit.
static void note(const std::string &k) {
    std::lock_guard<std::mutex> l(gCensusLock);
    if (gCensus[k]++ == 0 && getenv("WSDRAG_CENSUS_STREAM")) fprintf(stderr, "census-first %s\n", k.c_str());
}
static const char *fmtName(MTLPixelFormat f) {
    switch (f) {
#define F(x) case MTLPixelFormat##x: return #x;
    F(Invalid) F(A8Unorm) F(R8Unorm) F(R8Unorm_sRGB) F(RG8Unorm) F(R16Float) F(RG16Float) F(RGBA16Float) F(R32Float) F(RG32Float) F(RGBA32Float)
    F(RGBA8Unorm) F(RGBA8Unorm_sRGB) F(BGRA8Unorm) F(BGRA8Unorm_sRGB) F(BGR10A2Unorm) F(RGB10A2Unorm) F(RG11B10Float) F(RGB9E5Float)
    F(BGR10_XR) F(BGR10_XR_sRGB) F(BGRA10_XR) F(BGRA10_XR_sRGB) F(Depth16Unorm) F(Depth32Float) F(Stencil8) F(Depth24Unorm_Stencil8)
    F(Depth32Float_Stencil8) F(R16Unorm) F(RG16Unorm) F(RGBA16Unorm) F(R8Uint) F(R16Uint) F(R32Uint) F(RGBA8Uint) F(GBGR422) F(BGRG422)
#undef F
    default: { static thread_local char b[24]; snprintf(b, sizeof b, "fmt%lu", (unsigned long)f); return b; }
    }
}
static std::string fourcc(uint32_t v) { char s[5] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v, 0}; for (int i = 0; i < 4; i++) if (s[i] < 32 || s[i] > 126) s[i] = '?'; return s; }
static std::string texSummary(id<MTLTexture> t) {
    if (!t) return "nil";
    char b[256];
    IOSurfaceRef s = t.iosurface;
    snprintf(b, sizeof b, "tex(%s type=%lu %lux%lu mips=%lu samples=%lu usage=0x%lx storage=%lu ios=%s%s%s)", fmtName(t.pixelFormat),
             (unsigned long)t.textureType, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.mipmapLevelCount,
             (unsigned long)t.sampleCount, (unsigned long)t.usage, (unsigned long)t.storageMode,
             s ? fourcc(IOSurfaceGetPixelFormat(s)).c_str() : "-", s ? (" plane=" + std::to_string(t.iosurfacePlane)).c_str() : "",
             t.parentTexture ? " view" : (t.buffer ? " buffer-backed" : ""));
    // sizes vary per window: keep the class of texture, not its size
    std::string r = b; size_t x = r.find(' ', r.find("type=")); size_t y = r.find(' ', x + 1); r.erase(x, y - x); return r;
}
static std::string blendSummary(MTLRenderPipelineColorAttachmentDescriptor *c) {
    char b[160];
    snprintf(b, sizeof b, "%s blend=%d rgb(%lu:%lu,%lu) a(%lu:%lu,%lu) mask=%lx", fmtName(c.pixelFormat), (int)c.blendingEnabled,
             (unsigned long)c.rgbBlendOperation, (unsigned long)c.sourceRGBBlendFactor, (unsigned long)c.destinationRGBBlendFactor,
             (unsigned long)c.alphaBlendOperation, (unsigned long)c.sourceAlphaBlendFactor, (unsigned long)c.destinationAlphaBlendFactor,
             (unsigned long)c.writeMask);
    return b;
}
static std::string fnSummary(id<MTLFunction> f) {
    if (!f) return "-";
    std::string s = f.name.UTF8String;
    NSDictionary *cs = f.functionConstantsDictionary;
    if (cs.count) s += "{" + std::to_string(cs.count) + " consts}";
    return s;
}
static std::string pipeSummary(MTLRenderPipelineDescriptor *d) {
    std::string s = "vs=" + fnSummary(d.vertexFunction) + " fs=" + fnSummary(d.fragmentFunction);
    for (int i = 0; i < 8; i++) if (d.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid) s += " c" + std::to_string(i) + "=" + blendSummary(d.colorAttachments[i]);
    if (d.depthAttachmentPixelFormat) s += std::string(" depth=") + fmtName(d.depthAttachmentPixelFormat);
    if (d.stencilAttachmentPixelFormat) s += std::string(" stencil=") + fmtName(d.stencilAttachmentPixelFormat);
    if (d.rasterSampleCount > 1) s += " samples=" + std::to_string(d.rasterSampleCount);
    if (d.alphaToCoverageEnabled) s += " a2c";
    if (!d.rasterizationEnabled) s += " norast";
    if (d.vertexDescriptor) { int n = 0; for (int i = 0; i < 31; i++) if (d.vertexDescriptor.attributes[i].format) n++; if (n) s += " vattrs=" + std::to_string(n); }
    if (d.inputPrimitiveTopology) s += " topo=" + std::to_string(d.inputPrimitiveTopology);
    return s;
}
static std::string passSummary(MTLRenderPassDescriptor *d) {
    std::string s;
    for (int i = 0; i < 8; i++) {
        auto *c = d.colorAttachments[i];
        if (!c.texture) continue;
        s += " c" + std::to_string(i) + "=" + texSummary(c.texture) + " load=" + std::to_string(c.loadAction) + " store=" + std::to_string(c.storeAction);
        if (c.resolveTexture) s += " resolve=" + texSummary(c.resolveTexture);
        if (c.level || c.slice) s += " sub";
    }
    if (d.depthAttachment.texture) s += " depth=" + texSummary(d.depthAttachment.texture) + " load=" + std::to_string(d.depthAttachment.loadAction) + " store=" + std::to_string(d.depthAttachment.storeAction);
    if (d.stencilAttachment.texture) s += " stencil=" + texSummary(d.stencilAttachment.texture) + " load=" + std::to_string(d.stencilAttachment.loadAction) + " store=" + std::to_string(d.stencilAttachment.storeAction);
    if (d.renderTargetArrayLength > 1) s += " layers=" + std::to_string(d.renderTargetArrayLength);
    if (d.visibilityResultBuffer) s += " visibility";
    if (d.rasterizationRateMap) s += " ratemap";
    if (d.imageblockSampleLength || d.threadgroupMemoryLength || d.tileWidth) s += " tile/imageblock";
    if (d.defaultRasterSampleCount > 1) s += " defaultSamples";
    return s;
}
static std::string samplerSummary(MTLSamplerDescriptor *d) {
    char b[200];
    snprintf(b, sizeof b, "min=%lu mag=%lu mip=%lu s=%lu t=%lu r=%lu norm=%d aniso=%lu cmp=%lu border=%lu lod=[%g,%g] argbuf=%d",
             (unsigned long)d.minFilter, (unsigned long)d.magFilter, (unsigned long)d.mipFilter, (unsigned long)d.sAddressMode,
             (unsigned long)d.tAddressMode, (unsigned long)d.rAddressMode, (int)d.normalizedCoordinates, (unsigned long)d.maxAnisotropy,
             (unsigned long)d.compareFunction, (unsigned long)d.borderColor, d.lodMinClamp, d.lodMaxClamp, (int)d.supportArgumentBuffers);
    return b;
}
// Each Metal object class CA meets (device, queue, command buffer, every encoder kind) gets each of its methods routed through
// forwardInvocation: (its IMP set to _objc_msgForward, the original kept under census_<sel>), so the real objects keep their identity.
static void inspect(NSInvocation *inv, const std::string &kind);
static void censusClass(Class c, const char *kind);
static std::map<Class, IMP> gOrigForward;
static std::map<Class, std::string> gKinds;
static std::set<std::string> gSkip = {"retain", "release", "autorelease", "dealloc", "retainCount", "class", "hash", "isEqual:", "description",
    "debugDescription", "respondsToSelector:", "conformsToProtocol:", "isKindOfClass:", "isMemberOfClass:", "methodSignatureForSelector:",
    "forwardInvocation:", "forwardingTargetForSelector:", "self", "zone", "superclass", "isProxy", "allowsWeakReference", "retainWeakReference",
    "performSelector:", "init", "copy", "mutableCopy", "copyWithZone:", "_tryRetain", "_isDeallocating"};
static SEL aliasOf(SEL s) { return sel_registerName((std::string("census_") + sel_getName(s)).c_str()); }
// The image that made the call: the first frame outside the forwarding machinery (libobjc, CoreFoundation, this tool).
static thread_local const char *gCaller = "?";
static const char *callerImage() {
    void *frames[12]; int n = backtrace(frames, 12);
    static const void *self_base = nullptr;
    if (!self_base) { Dl_info me; dladdr((void *)&callerImage, &me); self_base = me.dli_fbase; }
    for (int i = 1; i < n; i++) {
        Dl_info d; if (!dladdr(frames[i], &d) || !d.dli_fname) continue;
        if (d.dli_fbase == self_base) continue;
        const char *b = strrchr(d.dli_fname, '/'); b = b ? b + 1 : d.dli_fname;
        if (!strcmp(b, "libobjc.A.dylib") || !strcmp(b, "CoreFoundation") || !strcmp(b, "Foundation")) continue;
        return b;
    }
    return "?";
}
// WSDRAG_CENSUS_ARGS=1: a call whose arguments and result are all integers (a device query) is also counted as
// `answer <kind> <selector> <arguments> = <result>`, so a run shows which answer sent Core Animation down a path
// (a device gate: the Apple4 answer moves Core Animation's backdrop blur from fragment shaders to compute kernels;
// it was YES in Step 3.6.76 and is NO again, `answer device supportsFamily: 1004 = 0`).
static bool gCensusArgs;
static void queryAnswer(NSInvocation *inv, const std::string &kind) {
    NSMethodSignature *sig = inv.methodSignature;
    const char *rt = sig.methodReturnType;
    std::string s = "answer " + kind + " " + sel_getName(inv.selector);
    for (NSUInteger i = 2; i < sig.numberOfArguments; i++) {
        const char *ty = [sig getArgumentTypeAtIndex:i];
        uint64_t v = 0;
        [inv getArgument:&v atIndex:i];
        switch (ty[0]) {
            case 'Q': case 'q': break;
            case 'I': case 'i': case 'L': case 'l': v = uint32_t(v); break;
            case 'C': case 'c': v = uint8_t(v); break;
            case 'B': v &= 1; break;
            default: return;   // an object, a float or a struct: not a gate
        }
        s += " " + std::to_string(v);
    }
    switch (rt[0]) {
        case 'v': break;
        case 'Q': case 'q': case 'I': case 'i': case 'L': case 'l': case 'C': case 'c': case 'B': {
            uint64_t v = 0;
            [inv getReturnValue:&v];
            s += " = " + std::to_string(v);
            break;
        }
        default: return;
    }
    note(s);
}
static void censusForward(id self, SEL _cmd, NSInvocation *inv) {
    Class c = object_getClass(self);
    gCaller = callerImage();
    const bool iosurfaceTexture = inv.selector == @selector(newTextureWithDescriptor:iosurface:plane:);
    const bool newLibrary = strncmp(sel_getName(inv.selector), "newLibraryWith", 14) == 0;
    SEL alias = aliasOf(inv.selector);
    for (Class k = c; k; k = class_getSuperclass(k)) {
        auto it = gKinds.find(k);
        if (it != gKinds.end() && class_getInstanceMethod(k, alias)) {
            inspect(inv, it->second);
            // Core Animation's command buffers: a completed one in error is counted with its error (the render server's frames
            // that would come out black or stale).
            if (it->second == "cmdbuf" && inv.selector == @selector(commit) && strcmp(gCaller, "QuartzCore") == 0) {
                void (*add)(id, SEL, MTLCommandBufferHandler) = (void (*)(id, SEL, MTLCommandBufferHandler))
                    method_getImplementation(class_getInstanceMethod(k, aliasOf(@selector(addCompletedHandler:))) ?:
                                             class_getInstanceMethod(k, @selector(addCompletedHandler:)));
                add(self, @selector(addCompletedHandler:), ^(id<MTLCommandBuffer> b) {
                    if (b.status == MTLCommandBufferStatusError)
                        note(std::string("ca-command-buffer-error ") + (b.error.localizedDescription.UTF8String ?: "?"));
                });
            }
            inv.selector = alias;
            [inv invokeWithTarget:self];
            if (gCensusArgs) queryAnswer(inv, it->second);
            // The library a newLibraryWith... call hands out is censused from then on: the functions Core Animation
            // makes from it (newFunctionWithDescriptor:'s metallib entry, its specializedName, its constants).
            if (newLibrary) {
                __unsafe_unretained id library = nil;
                [inv getReturnValue:&library];
                censusClass(object_getClass(library), "library");
            }
            if (iosurfaceTexture) {
                IOSurfaceRef surface = nullptr;
                __unsafe_unretained id texture = nil;
                [inv getArgument:&surface atIndex:3];
                [inv getReturnValue:&texture];
                if (surface)
                    note(std::string(texture ? "iosurface-textured " : "iosurface-refused ") +
                         fourcc(IOSurfaceGetPixelFormat(surface)));
            }
            return;
        }
    }
    for (Class k = c; k; k = class_getSuperclass(k)) {
        auto it = gKinds.find(k);
        if (it != gKinds.end()) { note("unanswered " + it->second + " " + sel_getName(inv.selector) + " <" + gCaller + ">"); break; }
    }
    for (Class k = c; k; k = class_getSuperclass(k)) {
        auto it = gOrigForward.find(k);
        if (it != gOrigForward.end()) { ((void (*)(id, SEL, NSInvocation *))it->second)(self, _cmd, inv); return; }
    }
    [self doesNotRecognizeSelector:inv.selector];
}
static void censusClass(Class c, const char *kind) {
    if (!c || gKinds.count(c)) return;
    gKinds[c] = kind;
    gOrigForward[c] = class_getMethodImplementation(c, @selector(forwardInvocation:));
    int n = 0;
    std::set<std::string> done;
    // A Direct device method whose IMP several selectors share is the missing-selector logging trampoline (it answers
    // with the _MTLDevice base implementation and resolves it by the selector it was sent). Aliasing it under
    // census_<sel> would make it resolve census_<sel> and report a base-answered call as unanswered, so leave it alone.
    std::map<IMP, int> impUses;
    {
        unsigned count = 0;
        Method *own = class_copyMethodList(c, &count);
        for (unsigned i = 0; i < count; i++) impUses[method_getImplementation(own[i])]++;
        free(own);
    }
    for (Class k = c; k && k != [NSObject class]; k = class_getSuperclass(k)) {
        unsigned count = 0;
        Method *ms = class_copyMethodList(k, &count);
        for (unsigned i = 0; i < count; i++) {
            SEL s = method_getName(ms[i]);
            std::string name = sel_getName(s);
            if (name[0] == '_' || name[0] == '.' || gSkip.count(name) || done.count(name) || name.rfind("census_", 0) == 0) continue;
            const char *types = method_getTypeEncoding(ms[i]);
            if (!types || strpbrk(types, "!b[(")) continue;   // vectors, bitfields, arrays, unions: NSInvocation cannot carry them
            @try { if (![NSMethodSignature signatureWithObjCTypes:types]) continue; } @catch (id) { continue; }
            done.insert(name);
            Method live = class_getInstanceMethod(c, s);
            if (impUses[method_getImplementation(live)] >= 3) continue;
            class_addMethod(c, aliasOf(s), method_getImplementation(live), types);
            class_replaceMethod(c, s, _objc_msgForward, types);
            n++;
        }
        free(ms);
    }
    class_replaceMethod(c, @selector(forwardInvocation:), (IMP)censusForward, "v@:@");
    note(std::string("class ") + kind + " " + class_getName(c) + " methods=" + std::to_string(n));
}
static void inspect(NSInvocation *inv, const std::string &kind) {
    const char *sel = sel_getName(inv.selector);
    // Only Core Animation's own calls (and other outside callers) count; the Metal framework's and the driver's calls into
    // themselves (super implementations, internal bookkeeping) are tallied apart.
    const bool internal = !strcmp(gCaller, "Metal") || !strncmp(gCaller, "AGX", 3) || !strcmp(gCaller, "IOGPU") ||
                          !strcmp(gCaller, "NativeAdrenoMetal") || !strcmp(gCaller, "libpiano_a830_direct.dylib");
    if (internal) { note(std::string("internal ") + gCaller + " " + kind + " " + sel); return; }
    note("call " + kind + " " + sel + " <" + gCaller + ">");
    NSMethodSignature *sig = inv.methodSignature;
    for (NSUInteger i = 2; i < sig.numberOfArguments; i++) {
        const char *ty = [sig getArgumentTypeAtIndex:i];
        if (ty[0] == '@') {
            __unsafe_unretained id a = nil; [inv getArgument:&a atIndex:i];
            if (!a) continue;
            if ([a isKindOfClass:[MTLRenderPipelineDescriptor class]]) note("pipeline " + pipeSummary(a));
            else if ([a isKindOfClass:[MTLRenderPassDescriptor class]]) note("pass" + passSummary(a));
            else if ([a isKindOfClass:[MTLSamplerDescriptor class]]) note("sampler " + samplerSummary(a));
            else if ([a isKindOfClass:[MTLDepthStencilDescriptor class]]) { MTLDepthStencilDescriptor *d = a; note("depthstencil cmp=" + std::to_string(d.depthCompareFunction) + " write=" + std::to_string(d.depthWriteEnabled) + " front_stencil=" + std::to_string(d.frontFaceStencil != nil) + " back_stencil=" + std::to_string(d.backFaceStencil != nil)); }
            else if ([a isKindOfClass:[MTLComputePipelineDescriptor class]]) note("compute-pipeline " + fnSummary(((MTLComputePipelineDescriptor *)a).computeFunction));
            // newFunctionWithDescriptor:: the metallib entry `name` and the label Core Animation gives its specialization.
            else if ([a isKindOfClass:[MTLFunctionDescriptor class]]) {
                MTLFunctionDescriptor *d = a;
                // The constant arrays are SPI (MTLFunctionConstantValuesSPI): read them as the frontend does.
                auto count = ^(const char *array) {
                    SEL selector = sel_registerName(array);
                    return [d.constantValues respondsToSelector:selector]
                        ? [(NSArray *)(((id (*)(id, SEL))objc_msgSend)(d.constantValues, selector)) count] : 0;
                };
                NSUInteger constants = d.constantValues ? count("newIndexedConstantArray") + count("newNamedConstantArray") : 0;
                note(std::string("function-descriptor ") + sel + " " + (d.name.UTF8String ?: "?") + " as " +
                     (d.specializedName.UTF8String ?: "-") + (d.constantValues ? " consts=" + std::to_string(constants) : ""));
            }
            else if ([a conformsToProtocol:@protocol(MTLFunction)] && strstr(sel, "ompute")) note("compute-pipeline " + fnSummary(a));
            else if ([a isKindOfClass:[MTLTextureDescriptor class]]) { MTLTextureDescriptor *d = a; note(std::string("texdesc ") + fmtName(d.pixelFormat) + " type=" + std::to_string(d.textureType) + " usage=" + std::to_string(d.usage) + " storage=" + std::to_string(d.storageMode) + " samples=" + std::to_string(d.sampleCount) + " mips=" + std::to_string(d.mipmapLevelCount > 1) + " " + sel); }
            else if ([a conformsToProtocol:@protocol(MTLTexture)]) {
                std::string binding = kind + " " + sel + " arg " + texSummary(a);
                // The slot a binding goes to (setTexture:atIndex:): which texture a shader argument reads or writes.
                const char *nt = i + 1 < sig.numberOfArguments ? [sig getArgumentTypeAtIndex:i + 1] : "";
                if (strstr(sel, "atIndex:") && (nt[0] == 'Q' || nt[0] == 'q' || nt[0] == 'I' || nt[0] == 'i')) {
                    uint64_t index = 0;
                    [inv getArgument:&index atIndex:i + 1];
                    binding += " @" + std::to_string(index);
                }
                note(binding);
            }
            else if ([a isKindOfClass:[NSString class]] && strstr(sel, "unction")) note(std::string("function ") + sel + " " + [(NSString *)a UTF8String]);
            else if ([a isKindOfClass:[MTLFunctionConstantValues class]]) note(std::string("constants ") + sel);
            else if ([a isKindOfClass:[NSURL class]] || [a isKindOfClass:[NSBundle class]] || [a isKindOfClass:[NSData class]]) {
                // A URL is named by its file: which shader library Core Animation renders with (its whole path with the args).
                const bool url = [a isKindOfClass:[NSURL class]];
                note(std::string("library ") + sel + " " + (url ? [(NSString *)[(NSURL *)a lastPathComponent] UTF8String]
                                                                : class_getName(object_getClass(a))));
                if (gCensusArgs && url) note(std::string("library-path ") + [(NSString *)[(NSURL *)a path] UTF8String]);
            }
            else if (strstr(sel, "ibrary")) note(std::string("library-arg ") + sel + " " + class_getName(object_getClass(a)));
        } else if (ty[0] == '^' && strstr(ty, "IOSurface")) {
            IOSurfaceRef s = nullptr; [inv getArgument:&s atIndex:i];
            if (s) note(std::string("iosurface ") + sel + " " + fourcc(IOSurfaceGetPixelFormat(s)) + " planes=" + std::to_string(IOSurfaceGetPlaneCount(s)));
        } else if ((strstr(sel, "drawPrimitives") || strstr(sel, "drawIndexedPrimitives")) && i == 2) {
            NSUInteger p = 0; [inv getArgument:&p atIndex:i]; note(std::string("draw ") + sel + " prim=" + std::to_string(p));
        } else if (strstr(sel, "Bytes:length:") && i == 3) {
            NSUInteger n = 0; [inv getArgument:&n atIndex:i]; note(std::string("bytes ") + sel + " len<=" + std::to_string(n <= 256 ? 256 : n <= 4096 ? 4096 : n));
        }
    }
}
// WSDRAG_SIGSHIM=1 (Direct runs): a selector a Direct object has no signature for (an SPI one outside the public protocols) would
// end the process in doesNotRecognizeSelector:. Its signature is taken from the host's real Metal class of the same kind, so the
// call reaches the Direct object's own forwardInvocation: (its "unsupported" handler, a zero return) and one run lists them all.
static std::map<std::string, Class> gRealKinds;
static std::map<Class, IMP> gOrigSignature;
static NSMethodSignature *shimSignature(id self, SEL _cmd, SEL sel) {
    for (Class k = object_getClass(self); k; k = class_getSuperclass(k)) {
        auto it = gOrigSignature.find(k);
        if (it == gOrigSignature.end()) continue;
        NSMethodSignature *s = ((NSMethodSignature * (*)(id, SEL, SEL))it->second)(self, _cmd, sel);
        if (s) return s;
        auto kind = gKinds.find(k);
        auto real = kind == gKinds.end() ? gRealKinds.end() : gRealKinds.find(kind->second);
        if (real != gRealKinds.end()) {
            s = [real->second instanceMethodSignatureForSelector:sel];
            if (s) note("shimmed " + kind->second + " " + sel_getName(sel) + " <" + callerImage() + ">");
        }
        return s;
    }
    return nil;
}
static void realKinds() {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) return;
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = [d newTextureWithDescriptor:td]; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    gRealKinds["device"] = object_getClass(d); gRealKinds["queue"] = object_getClass(q); gRealKinds["cmdbuf"] = object_getClass(cb);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp]; gRealKinds["render"] = object_getClass(re); [re endEncoding];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; gRealKinds["blit"] = object_getClass(be); [be endEncoding];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; gRealKinds["compute"] = object_getClass(ce); [ce endEncoding];
    [cb commit]; [cb waitUntilCompleted];
}
static void shimClasses() {
    realKinds();
    for (auto &kv : gKinds) {
        if (strncmp(class_getName(kv.first), "NAMDirect", 9) != 0) continue;
        gOrigSignature[kv.first] = class_getMethodImplementation(kv.first, @selector(methodSignatureForSelector:));
        class_replaceMethod(kv.first, @selector(methodSignatureForSelector:), (IMP)shimSignature, "@24@0:8:16");
    }
}
static void censusDiscover(id<MTLDevice> device, id<MTLCommandQueue> q, id<MTLTexture> target) {
    gCensusArgs = getenv("WSDRAG_CENSUS_ARGS") && atoi(getenv("WSDRAG_CENSUS_ARGS")) > 0;
    censusClass(object_getClass(device), "device");
    censusClass(object_getClass(q), "queue");
    id<MTLCommandBuffer> cb = [q commandBuffer];
    censusClass(object_getClass(cb), "cmdbuf");
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp]; censusClass(object_getClass(re), "render"); [re endEncoding];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; censusClass(object_getClass(be), "blit"); [be endEncoding];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; censusClass(object_getClass(ce), "compute"); [ce endEncoding];
    // The parallel encoder is not on Core Animation's path; probing it here would count against the device.
    if (getenv("WSDRAG_DISCOVER_PARALLEL")) {
        id<MTLParallelRenderCommandEncoder> pe = [cb parallelRenderCommandEncoderWithDescriptor:rp];
        censusClass(object_getClass(pe), "parallel");
        [pe endEncoding];
    }
    [cb commit]; [cb waitUntilCompleted];
    if (getenv("WSDRAG_SIGSHIM")) shimClasses();
    std::lock_guard<std::mutex> l(gCensusLock); gCensus.clear();   // discovery's own calls are not Core Animation's
    gCensus["discovered"] = 1;
}
static void printCensus() {
    std::lock_guard<std::mutex> l(gCensusLock);
    std::vector<std::pair<std::string, uint64_t>> v(gCensus.begin(), gCensus.end());
    std::sort(v.begin(), v.end());
    for (auto &e : v) printf("census %llu %s\n", (unsigned long long)e.second, e.first.c_str());
}


// WSDRAG_DEVICE_BUNDLE=<NativeAdrenoMetal.bundle>: the Direct device of that bundle over the host harness's fake PianoA830
// (run with DYLD_INSERT_LIBRARIES=<phase3-iokit.dylib>, as tooling/metal/c179/direct/test-bundle-host.sh does), so Core
// Animation's real renderer drives the Direct frontend on this Mac: what it asks of Direct and what Direct refuses.
@interface NSObject (WsdragDirectInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end
static void *gDirectBundleHandle = nullptr;
static id<MTLDevice> directHostDevice(const char *bundle) {
    auto setup = (void (*)(unsigned))dlsym(RTLD_DEFAULT, "piano_phase3_host_setup");
    if (!setup) { puts("FAIL: piano_phase3_host_setup missing (DYLD_INSERT_LIBRARIES phase3-iokit.dylib)"); exit(1); }
    setup(0);   // DirectHostMode::native
    NSString *exe = [@(bundle) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    void *h = dlopen(exe.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW);
    if (!h) { printf("FAIL: dlopen %s\n", dlerror()); exit(1); }
    gDirectBundleHandle = h;
    Class principal = NSClassFromString(@"NativeAdrenoMetalDevice");
    if (!principal) { puts("FAIL: no NativeAdrenoMetalDevice"); exit(1); }
    return [[principal alloc] initWithAcceleratorPort:0x1000u];   // an init-family call, so ARC hands over the allocation
}
struct HostStats { unsigned v[64]; };
struct FbfSyncStatsSnapshot {
    uint64_t render_chunks, fbf_chunks, fbf_draws, full_wait_sets;
    uint64_t sysmem_flushes, clear_invalidates, gmem_invalidates, general_discharges, elided;
};
static bool readFbfSyncStats(FbfSyncStatsSnapshot &out) {
    auto fn = (void (*)(FbfSyncStatsSnapshot *))dlsym(RTLD_DEFAULT, "piano_render_fbf_sync_stats");
    if (!fn && gDirectBundleHandle)
        fn = (void (*)(FbfSyncStatsSnapshot *))dlsym(gDirectBundleHandle, "piano_render_fbf_sync_stats");
    if (!fn) return false;
    fn(&out);
    return true;
}
static bool readHostStats(DirectHostStats *out) {
    auto stats = (void (*)(void *))dlsym(RTLD_DEFAULT, "piano_phase3_host_stats");
    if (!stats || !out) return false;
    struct { DirectHostStats stats; unsigned spare[64]; } s{};
    stats(&s);
    *out = s.stats;
    return true;
}
static void printHostStats() {
    DirectHostStats h{};
    if (!readHostStats(&h)) return;
    // waits and boMaps count the fake kernel's fence waits and BO maps: what each cost the real kernel a call.
    printf("host_stats opens=%u compute=%u dispatches=%u renders=%u blits=%u draws=%u binDraws=%u tiles=%u resolves=%u imports=%u importedWrites=%u retired=%u liveImports=%llu waits=%u busy=%u boMaps=%u boAllocatedBytes=%llu liveBOs=%llu peakInFlight=%u\n",
           h.opens, h.compute, h.dispatches, h.renders, h.blits, h.draws, h.binDraws, h.tiles, h.resolves, h.boImports, h.importedWrites, h.retired,
           (unsigned long long)h.liveImports, h.waits, h.busy, h.boMaps, (unsigned long long)h.boAllocatedBytes,
           (unsigned long long)h.liveBOs, h.peakInFlight);
    FbfSyncStatsSnapshot fbf{};
    if (readFbfSyncStats(fbf)) {
        printf("fbf_sync_stats render_chunks=%llu fbf_chunks=%llu fbf_draws=%llu full_wait_sets=%llu sysmem_flushes=%llu clear_invalidates=%llu gmem_invalidates=%llu general_discharges=%llu elided=%llu\n",
               (unsigned long long)fbf.render_chunks, (unsigned long long)fbf.fbf_chunks,
               (unsigned long long)fbf.fbf_draws, (unsigned long long)fbf.full_wait_sets,
               (unsigned long long)fbf.sysmem_flushes, (unsigned long long)fbf.clear_invalidates,
               (unsigned long long)fbf.gmem_invalidates, (unsigned long long)fbf.general_discharges,
               (unsigned long long)fbf.elided);
    }
}

static double nowMs() {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static double processCpuMs() {
    task_thread_times_info_data_t live; mach_msg_type_number_t c = TASK_THREAD_TIMES_INFO_COUNT;
    task_info(mach_task_self(), TASK_THREAD_TIMES_INFO, (task_info_t)&live, &c);
    task_basic_info_64_data_t dead; mach_msg_type_number_t d = TASK_BASIC_INFO_64_COUNT;
    task_info(mach_task_self(), TASK_BASIC_INFO_64, (task_info_t)&dead, &d);
    return (live.user_time.seconds + dead.user_time.seconds + live.system_time.seconds + dead.system_time.seconds) * 1e3 +
           (live.user_time.microseconds + dead.user_time.microseconds + live.system_time.microseconds + dead.system_time.microseconds) / 1e3;
}

// CPU ms by thread name (threads of one name summed); unnamed threads are keyed by their index.
static std::map<std::string, double> threadCpu() {
    std::map<std::string, double> out;
    thread_act_array_t a; mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &a, &n) != KERN_SUCCESS) return out;
    for (unsigned i = 0; i < n; i++) {
        thread_basic_info_data_t bi; mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT; char name[64] = "";
        if (thread_info(a[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &c) == KERN_SUCCESS) {
            pthread_t pt = pthread_from_mach_thread_np(a[i]);
            if (pt) pthread_getname_np(pt, name, sizeof name);
            std::string key = name[0] ? name : (i == 0 ? "main" : "(unnamed)");
            out[key] += bi.user_time.seconds * 1e3 + bi.user_time.microseconds / 1e3 + bi.system_time.seconds * 1e3 + bi.system_time.microseconds / 1e3;
        }
        mach_port_deallocate(mach_task_self(), a[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)a, n * sizeof *a);
    return out;
}

static CGColorRef rgb(double r, double g, double b, double a) {
    static NSMutableArray *keep = [NSMutableArray new];
    CGColorRef c = CGColorCreateGenericRGB(r, g, b, a);
    [keep addObject:(__bridge_transfer id)c];
    return c;
}

// A W x H image: a two-colour gradient with a few bands, so it is a real texture, not a flat colour.
static id image(int w, int h, double r, double g, double b) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(nullptr, w, h, 8, 0, cs, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    for (int y = 0; y < h; y += 4) {
        double t = (double)y / h;
        CGContextSetRGBFillColor(ctx, r * (1 - t) + 0.2 * t, g * (1 - t) + 0.4 * t, b * (1 - t) + 0.7 * t, 1);
        CGContextFillRect(ctx, CGRectMake(0, y, w, 4));
    }
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    return (__bridge_transfer id)img;
}

static CATextLayer *text(NSString *s, CGRect f, double size, CGColorRef color) {
    CATextLayer *t = [CATextLayer layer];
    t.frame = f;
    t.string = s;
    t.fontSize = size;
    t.foregroundColor = color;
    t.contentsScale = 2;
    return t;
}

static CALayer *window(CGRect f, NSString *title, id content) {
    CALayer *w = [CALayer layer];
    w.frame = f;
    w.cornerRadius = 10;
    w.backgroundColor = rgb(0.97, 0.97, 0.97, 1);
    w.shadowOpacity = 0.45;
    w.shadowRadius = 18;
    w.shadowOffset = CGSizeMake(0, 8);
    w.shadowPath = (__bridge CGPathRef)CFBridgingRelease(CGPathCreateWithRoundedRect(CGRectMake(0, 0, f.size.width, f.size.height), 10, 10, nullptr));
    CALayer *clip = [CALayer layer];
    clip.frame = w.bounds;
    clip.cornerRadius = 10;
    clip.masksToBounds = YES;
    [w addSublayer:clip];
    CALayer *bar = [CALayer layer];
    bar.frame = CGRectMake(0, 0, f.size.width, 28);
    bar.backgroundColor = rgb(0.90, 0.90, 0.91, 1);
    [clip addSublayer:bar];
    const double lights[3][3] = {{1, 0.37, 0.34}, {1, 0.75, 0.2}, {0.15, 0.78, 0.25}};
    for (int i = 0; i < 3; i++) {
        CALayer *l = [CALayer layer];
        l.frame = CGRectMake(10 + i * 20, 8, 12, 12);
        l.cornerRadius = 6;
        l.backgroundColor = rgb(lights[i][0], lights[i][1], lights[i][2], 1);
        [bar addSublayer:l];
    }
    [bar addSublayer:text(title, CGRectMake(80, 6, f.size.width - 160, 18), 13, rgb(0.2, 0.2, 0.2, 1))];
    // WSDRAG_SURFACES=1: the window's backing store is an IOSurface, as a client window's is in the render server: the
    // whole content area shows a surface of its own (filled once), which Core Animation binds as a surface texture each frame.
    if (getenv("WSDRAG_SURFACES")) {
        NSDictionary *sp = @{(id)kIOSurfaceWidth: @((int)f.size.width), (id)kIOSurfaceHeight: @((int)f.size.height - 28),
                             (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)sp);
        IOSurfaceLock(s, 0, nullptr);
        uint8_t *px = (uint8_t *)IOSurfaceGetBaseAddress(s);
        for (size_t y = 0; y < IOSurfaceGetHeight(s); y++)
            memset(px + y * IOSurfaceGetBytesPerRow(s), (int)(0x40 + (y * 3) % 0x80), IOSurfaceGetBytesPerRow(s));
        IOSurfaceUnlock(s, 0, nullptr);
        CALayer *back = [CALayer layer];
        back.frame = CGRectMake(0, 28, f.size.width, f.size.height - 28);
        back.contents = (__bridge_transfer id)s;
        [clip addSublayer:back];
    }
    CALayer *pic = [CALayer layer];
    pic.frame = CGRectMake(12, 40, f.size.width * 0.4, f.size.height - 52);
    pic.contents = content;
    pic.cornerRadius = 6;
    pic.masksToBounds = YES;
    [clip addSublayer:pic];
    for (int i = 0; i < 8; i++)
        [clip addSublayer:text([NSString stringWithFormat:@"Line %d of the document, some words to set", i + 1],
                               CGRectMake(f.size.width * 0.4 + 24, 44 + i * 22, f.size.width * 0.6 - 36, 18), 12, rgb(0.1, 0.1, 0.1, 1))];
    return w;
}

// WSDRAG_SHAPES=1: the rounded primitives the pad renders wrong (its photos show them as polygons): a circle (cornerRadius
// half its size), a pill (cornerRadius half its height), both with cornerCurve continuous, an image clipped by
// masksToBounds, and keyboard-key style rounded rects — a fill with a 1 px border. Each takes a different shader/mask
// path in Core Animation's renderer; the census shows which one each layer hits.
static void addShapes(CALayer *root, double W, double H) {
    if (!getenv("WSDRAG_SHAPES") && !getenv("WSDRAG_FBF_WAITSET")) return;
    CALayer *circle = [CALayer layer];
    circle.frame = CGRectMake(24, H * 0.55, 120, 120);
    circle.cornerRadius = 60;                       // half its size: a circle
    circle.cornerCurve = kCACornerCurveContinuous;
    circle.backgroundColor = rgb(0.85, 0.35, 0.2, 1);
    [root addSublayer:circle];
    CALayer *pill = [CALayer layer];
    pill.frame = CGRectMake(170, H * 0.55 + 36, 220, 48);
    pill.cornerRadius = 24;                         // half its height: a pill
    pill.cornerCurve = kCACornerCurveContinuous;
    pill.backgroundColor = rgb(0.2, 0.6, 0.9, 1);
    [root addSublayer:pill];
    CALayer *photo = [CALayer layer];
    photo.frame = CGRectMake(24, H * 0.55 + 150, 130, 130);
    photo.contents = image(130, 130, 0.9, 0.75, 0.25);
    photo.cornerRadius = 26;
    photo.cornerCurve = kCACornerCurveContinuous;
    photo.masksToBounds = YES;                      // the clipped-image path
    [root addSublayer:photo];
    for (int i = 0; i < 8; i++) {                   // keyboard keys: a rounded rect, a fill and a 1 px border
        CALayer *key = [CALayer layer];
        key.frame = CGRectMake(24 + i * 34, H - 44, 30, 30);
        key.cornerRadius = 6;
        key.cornerCurve = kCACornerCurveContinuous;
        key.borderWidth = 1;
        key.borderColor = rgb(0.35, 0.35, 0.4, 1);
        key.backgroundColor = rgb(1, 1, 1, 0.92);
        [root addSublayer:key];
    }
    puts("shapes: circle/pill/clipped-image/keys added");
}

static void addShapeMask(CALayer *root, double W, double H) {
    if (!getenv("WSDRAG_SHAPE_MASK") && !getenv("WSDRAG_FBF_WAITSET")) return;
    // Exact pad1 row c (window corner) + row e (login avatar circle & password pill) primitives:
    // masksToBounds=YES with sublayers forces Core Animation onto the fc_dest_count=1 corner-mask
    // pass (fixed_vert_lph_spc + fixed_frag_lph_cpf, hardware blend OFF) that draws four corner
    // triangles and requires framebuffer fetch (isFramebufferReadSupported == YES).
    if (!getenv("WSDRAG_FBF_WAITSET")) {
        CALayer *bg = [CALayer layer];
        bg.frame = CGRectMake(0, 0, W, H);
        bg.backgroundColor = rgb(0.2, 0.5, 0.85, 1);
        [root addSublayer:bg];
    }

    CALayer *win = [CALayer layer];
    win.frame = CGRectMake(32, 36, 220, 160);
    win.cornerRadius = 24;
    win.cornerCurve = kCACornerCurveContinuous;
    win.masksToBounds = YES;
    win.backgroundColor = rgb(0.97, 0.97, 0.97, 1);
    CALayer *bar = [CALayer layer];
    bar.frame = CGRectMake(0, 0, 220, 32);
    bar.backgroundColor = rgb(0.88, 0.88, 0.90, 1);
    [win addSublayer:bar];
    CALayer *body = [CALayer layer];
    body.frame = CGRectMake(0, 32, 220, 128);
    body.backgroundColor = rgb(0.99, 0.99, 0.99, 1);
    [win addSublayer:body];
    [root addSublayer:win];

    CALayer *avatar = [CALayer layer];
    avatar.frame = CGRectMake(284, 44, 106, 106);
    avatar.cornerRadius = 53;
    avatar.masksToBounds = YES;
    avatar.backgroundColor = rgb(0.92, 0.92, 0.94, 1);
    CALayer *head = [CALayer layer];
    head.frame = CGRectMake(33, 18, 40, 40);
    head.cornerRadius = 20;
    head.backgroundColor = rgb(0.35, 0.37, 0.42, 1);
    [avatar addSublayer:head];
    CALayer *shoulders = [CALayer layer];
    shoulders.frame = CGRectMake(15, 62, 76, 56);
    shoulders.cornerRadius = 28;
    shoulders.backgroundColor = rgb(0.35, 0.37, 0.42, 1);
    [avatar addSublayer:shoulders];
    [root addSublayer:avatar];

    CALayer *pill = [CALayer layer];
    pill.frame = CGRectMake(284, 184, 220, 56);
    pill.cornerRadius = 28;
    pill.masksToBounds = YES;
    pill.backgroundColor = rgb(0.90, 0.92, 0.95, 1);
    [pill addSublayer:text(@"Enter Password", CGRectMake(22, 18, 176, 20), 14, rgb(0.25, 0.25, 0.28, 1))];
    [root addSublayer:pill];

    puts("shape_mask: rounded-window/circle-avatar/password-pill added");
}

static BOOL forceNoFbfAnswer(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }

// WSDRAG_SHADOW=1: the shadow path both ways — a panel with a shadowPath (CA shadows the path itself) and the same panel
// with the shadowPath cleared, where Core Animation must derive the shadow from the layer's own content (an offscreen
// mask pass). The pad renders both as hard grey slabs.
static void addShadow(CALayer *root, double W, double H) {
    if (!getenv("WSDRAG_SHADOW")) return;
    const CGSize off = CGSizeMake(0, -8);
    CALayer *path = [CALayer layer];
    path.frame = CGRectMake(W * 0.52, H * 0.16, 230, 150);
    path.backgroundColor = rgb(0.97, 0.97, 0.97, 1);
    path.cornerRadius = 12;
    path.shadowOpacity = 0.5;
    path.shadowRadius = 20;
    path.shadowOffset = off;
    path.shadowPath = (__bridge CGPathRef)CFBridgingRelease(CGPathCreateWithRoundedRect(path.bounds, 12, 12, nullptr));
    [path addSublayer:text(@"shadow with a path", CGRectMake(14, 60, 200, 20), 15, rgb(0.1, 0.1, 0.1, 1))];
    [root addSublayer:path];
    CALayer *nopath = [CALayer layer];
    nopath.frame = CGRectMake(W * 0.52 + 30, H * 0.16 + 40, 230, 150);
    nopath.backgroundColor = rgb(0.93, 0.95, 0.98, 1);
    nopath.cornerRadius = 12;
    nopath.shadowOpacity = 0.5;
    nopath.shadowRadius = 20;
    nopath.shadowOffset = off;
    nopath.shadowPath = nil;                        // CA must derive the shadow from the layer itself
    [nopath addSublayer:text(@"shadow without a path", CGRectMake(14, 60, 210, 20), 15, rgb(0.1, 0.1, 0.1, 1))];
    [root addSublayer:nopath];
    puts("shadow: with-shadowPath and without added");
}

// WSDRAG_BLUR=1: the vibrancy material path as far as CA's API reaches — a CABackdropLayer with a gaussianBlur filter
// over the coloured wallpaper, with the vibrancy keys it answers (probed by KVC, each outcome printed), traffic lights
// and text over it like the Finder sidebar the pad renders empty with offset duplicate lights; plus a panel whose
// backgroundFilters carry a gaussianBlur (the background-filter compositor path).
static void addBlur(CALayer *root, double W, double H) {
    if (!getenv("WSDRAG_BLUR")) return;
    id blur = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("CAFilter"), sel_registerName("filterWithType:"), @"gaussianBlur");
    if (blur) [blur setValue:@20 forKey:@"inputRadius"];
    Class backdrop = objc_getClass("CABackdropLayer");
    if (backdrop && blur) {
        CALayer *bd = [backdrop layer];
        bd.frame = CGRectMake(8, 40, 200, H - 130);
        bd.cornerRadius = 10;
        bd.masksToBounds = YES;
        bd.filters = @[blur];
        const char *keys[] = {"vibrancy", "vibrancyBlendingColor"};
        for (const char *key : keys) {   // the material keys the backdrop answers, if it does
            @try {
                NSString *k = @(key);
                if (!strcmp(key, "vibrancy")) [bd setValue:@"sidebar" forKey:k];
                else [bd setValue:(__bridge id)rgb(1, 1, 1, 0.5) forKey:k];
                printf("blur-key %s=ok\n", key);
            } @catch (id e) { printf("blur-key %s=refused (%s)\n", key, [e description].UTF8String ?: "?"); }
        }
        [root addSublayer:bd];
        CALayer *side = [CALayer layer];            // the sidebar content over the material
        side.frame = bd.frame;
        side.backgroundColor = rgb(1, 1, 1, 0.18);
        [root addSublayer:side];
        const double lights[3][3] = {{1, 0.37, 0.34}, {1, 0.75, 0.2}, {0.15, 0.78, 0.25}};
        for (int i = 0; i < 3; i++) {
            CALayer *l = [CALayer layer];
            l.frame = CGRectMake(16 + i * 20, 48, 12, 12);
            l.cornerRadius = 6;
            l.backgroundColor = rgb(lights[i][0], lights[i][1], lights[i][2], 1);
            [root addSublayer:l];
        }
        [root addSublayer:text(@"Vibrancy", CGRectMake(16, 70, 160, 18), 14, rgb(0, 0, 0, 1))];
        for (int i = 0; i < 5; i++)
            [root addSublayer:text([NSString stringWithFormat:@"Sidebar item %d", i + 1],
                                   CGRectMake(24, 100 + i * 26, 150, 18), 12, rgb(0.15, 0.15, 0.15, 1))];
    }
    if (blur) {                                     // the backgroundFilters path: a panel that blurs what is behind it
        CALayer *bf = [CALayer layer];
        bf.frame = CGRectMake(W * 0.62, H - 190, 170, 120);
        bf.backgroundColor = rgb(1, 1, 1, 0.3);
        bf.cornerRadius = 12;
        bf.backgroundFilters = @[blur];
        bf.masksToBounds = YES;
        [root addSublayer:bf];
    }
    puts("blur: vibrancy backdrop and backgroundFilters panel added");
}

// The first text sublayer in a layer's subtree (WSDRAG_PARTIAL changes one of them and re-renders its region alone).
static CATextLayer *firstTextLayer(CALayer *l) {
    for (CALayer *s in l.sublayers) {
        if ([s isKindOfClass:CATextLayer.class]) return (CATextLayer *)s;
        CATextLayer *t = firstTextLayer(s);
        if (t) return t;
    }
    return nil;
}

// The WindowServer stack's Metal selectors (SkyLight, QuartzCore, CoreImage, CoreDisplay, CoreVideo, IOSurface) that a real
// device's objects answer. Each row is "kind selector" or "kind selector n/a reason"; every row without n/a must be a method the
// device under test's object of that kind implements itself (an explicit implementation or an explicit error), never a forward.
// With WSDRAG_SELREAL the file is instead any selector list, and the rows the real device answers and this device does not are printed.
static NSDictionary *selectorObjects(id<MTLDevice> d) {
    NSMutableDictionary *o = [NSMutableDictionary dictionary];
    o[@"device"] = d;
    id<MTLCommandQueue> q = [d newCommandQueue]; if (q) o[@"queue"] = q;
    id<MTLCommandBuffer> cb = [q commandBuffer]; if (cb) o[@"cmdbuf"] = cb;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [d newTextureWithDescriptor:td]; if (tex) o[@"texture"] = tex;
    id<MTLBuffer> buf = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared]; if (buf) o[@"buffer"] = buf;
    id<MTLSamplerState> s = [d newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]]; if (s) o[@"sampler"] = s;
    id<MTLEvent> ev = [d newEvent]; if (ev) o[@"event"] = ev;
    id<MTLSharedEvent> sev = [d newSharedEvent]; if (sev) o[@"sharedevent"] = sev;
    if ([d respondsToSelector:@selector(newFence)]) { id<MTLFence> fe = [d newFence]; if (fe) o[@"fence"] = fe; }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    if (tex) { id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp]; if (re) { o[@"render"] = re; [re endEncoding]; } }
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; if (be) { o[@"blit"] = be; [be endEncoding]; }
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; if (ce) { o[@"compute"] = ce; [ce endEncoding]; }
    return o;
}
static int selectorGate(id<MTLDevice> device, const char *path, bool real) {
    NSString *text = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:nil];
    if (!text) { printf("selectors FAIL: cannot read %s\n", path); return 1; }
    NSDictionary *t = selectorObjects(device);
    unsigned rows = 0, missing = 0, waived = 0;
    if (real) {
        NSDictionary *r = selectorObjects(MTLCreateSystemDefaultDevice());
        for (NSString *kind in [r.allKeys sortedArrayUsingSelector:@selector(compare:)])
            for (NSString *s in [text componentsSeparatedByString:@"\n"]) {
                if (!s.length) continue;
                SEL sel = NSSelectorFromString(s);
                if (![r[kind] respondsToSelector:sel] || (t[kind] && [t[kind] respondsToSelector:sel])) continue;
                ++missing;
                printf("%s %s%s\n", kind.UTF8String, s.UTF8String, !t[kind] ? " (no object)" :
                       [t[kind] methodSignatureForSelector:sel] ? " (forwards)" : " (throws)");
            }
        printf("selectors real-diff rows=%u\n", missing);
        return 0;
    }
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        NSArray *f = [[line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] componentsSeparatedByString:@" "];
        if (f.count < 2 || [f[0] hasPrefix:@"#"]) continue;
        ++rows;
        if (f.count > 2 && [f[2] isEqual:@"n/a"]) { ++waived; continue; }
        id object = t[f[0]];
        if (object && [object respondsToSelector:NSSelectorFromString(f[1])]) continue;
        ++missing;
        printf("selector-missing %s %s%s\n", [f[0] UTF8String], [f[1] UTF8String], !object ? " (no object)" :
               [object methodSignatureForSelector:NSSelectorFromString(f[1])] ? " (forwards to a zero return)" : " (throws)");
    }
    printf("selectors rows=%u missing=%u n/a=%u\n", rows, missing, waived);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const int frames = argc > 1 ? atoi(argv[1]) : 240, warm = argc > 2 ? atoi(argv[2]) : 30;
        const int W = argc > 3 ? atoi(argv[3]) : 1280, H = argc > 4 ? atoi(argv[4]) : 800;
        const double t0 = nowMs(), c0 = processCpuMs();
        id<MTLDevice> device = getenv("WSDRAG_DEVICE_BUNDLE") ? directHostDevice(getenv("WSDRAG_DEVICE_BUNDLE")) : MTLCreateSystemDefaultDevice();
        if (!device) { puts("FAIL: no device"); return 1; }
        if (getenv("WSDRAG_FORCE_NO_FBF") && !getenv("WSDRAG_DEVICE_BUNDLE")) {
            SEL sel = sel_registerName("isFramebufferReadSupported");
            Method m = class_getInstanceMethod(object_getClass(device), sel);
            if (m) method_setImplementation(m, (IMP)forceNoFbfAnswer);
        }
        const bool shapeMask = getenv("WSDRAG_SHAPE_MASK") != nullptr;
        const bool fbfWaitset = getenv("WSDRAG_FBF_WAITSET") != nullptr;
        if (shapeMask || fbfWaitset) {
            SEL sel = sel_registerName("isFramebufferReadSupported");
            const bool fbf = [(id)device respondsToSelector:sel] &&
                             ((BOOL (*)(id, SEL))objc_msgSend)(device, sel);
            printf("%s fbf_supported=%d\n", shapeMask ? "shape_mask" : "fbf_waitset_cap", int(fbf));
        }
        if (getenv("WSDRAG_IOSPROBE")) {   // IOSurface/linear texture creation matrix: which (size, format, usage) the Direct device refuses
            struct Fmt { MTLPixelFormat mtl; OSType fourcc; int bpe; const char *name; };
            const Fmt fmts[] = {{MTLPixelFormatBGRA8Unorm, 'BGRA', 4, "BGRA8"}, {MTLPixelFormatRGBA16Float, 'RGhA', 8, "RGBA16F"},
                                {MTLPixelFormatBGR10A2Unorm, 'l10r', 4, "BGR10A2"}, {MTLPixelFormatRGBA16Unorm, 'l64r', 8, "RGBA16U"}};
            const int sizes[][2] = {{3200, 2136}, {3200, 2144}, {384, 384}, {640, 400}, {3200, 72}, {1, 1}};
            const MTLTextureUsage usages[] = {MTLTextureUsageShaderRead, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                              MTLTextureUsageRenderTarget, MTLTextureUsageUnknown};
            for (const auto &f : fmts) for (const auto &s : sizes) for (auto u : usages) {
                NSDictionary *props = @{(id)kIOSurfaceWidth: @(s[0]), (id)kIOSurfaceHeight: @(s[1]), (id)kIOSurfaceBytesPerElement: @(f.bpe),
                                        (id)kIOSurfacePixelFormat: @(f.fourcc)};
                IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.mtl width:s[0] height:s[1] mipmapped:NO];
                d.usage = u; d.storageMode = MTLStorageModeShared;
                id<MTLTexture> tx = surf ? [device newTextureWithDescriptor:d iosurface:surf plane:0] : nil;
                const size_t bpr = surf ? IOSurfaceGetBytesPerRow(surf) : 0, alloc = surf ? IOSurfaceGetAllocSize(surf) : 0;
                // CA's buffer-backed image path: a shared buffer of exactly rows*bpr, then a linear texture.
                const size_t pitch = (size_t)s[0] * f.bpe, len = pitch * s[1];
                id<MTLBuffer> b = [device newBufferWithLength:len options:MTLResourceStorageModeShared];
                id<MTLTexture> lt = b ? [b newTextureWithDescriptor:d offset:0 bytesPerRow:pitch] : nil;
                printf("iosprobe %-7s %4dx%-4d usage=%lu iosurface=%s (bpr %zu alloc %zu) linear=%s (pitch %zu len %zu)\n", f.name, s[0], s[1], (unsigned long)u,
                       tx ? "ok" : "NIL", bpr, alloc, lt ? "ok" : "NIL", pitch, len);
                if (surf) CFRelease(surf);
            }
            return 0;
        }
        if (const char *lib = getenv("WSDRAG_LIBPROBE")) {   // load one metallib and print why it fails, then exit
            NSError *err = nil; const double a = nowMs();
            id<MTLLibrary> l = [device newLibraryWithURL:[NSURL fileURLWithPath:@(lib)] error:&err];
            printf("libprobe %s ms=%.0f lib=%s functions=%lu error=%s\n", lib, nowMs() - a, l ? "ok" : "nil", (unsigned long)l.functionNames.count,
                   err ? err.description.UTF8String : "-");
            if (l && getenv("WSDRAG_LIBPROBE_NAMES")) for (NSString *n in l.functionNames) printf("fn %s\n", n.UTF8String);
            return l ? 0 : 1;
        }
        if (const char *rows = getenv("WSDRAG_SELREQUIRE")) return selectorGate(device, rows, getenv("WSDRAG_SELREAL") != nullptr);
        id<MTLCommandQueue> q = [device newCommandQueue];
        printf("device %s\n", device.name.UTF8String);
        NSDictionary *props = @{(id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
                                (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surface plane:0];
        if (!target) { puts("FAIL: target"); return 1; }
        // The render encoder's class, to count draws.
        {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            swizzleDraws(object_getClass(e));
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }

        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.geometryFlipped = YES;
        CALayer *wall = [CALayer layer];
        wall.frame = root.bounds;
        wall.contents = image(W, H, 0.1, 0.5, 0.6);
        if (const char *path = getenv("WSDRAG_WALLPAPER")) {
            // The pad's pinned wallpaper file (a large JPEG/HEIC), decoded the way an image layer gets it, aspect-filled.
            CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@(path)], nullptr);
            CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
            if (src) CFRelease(src);
            if (!img) { printf("FAIL: wallpaper %s\n", path); return 1; }
            printf("wallpaper %zux%zu bpc=%zu bpp=%zu alpha=%d\n", CGImageGetWidth(img), CGImageGetHeight(img), CGImageGetBitsPerComponent(img),
                   CGImageGetBitsPerPixel(img), (int)CGImageGetAlphaInfo(img));
            wall.contents = (__bridge_transfer id)img;
            wall.contentsGravity = kCAGravityResizeAspectFill;
            wall.masksToBounds = YES;
        }
        [root addSublayer:wall];
        CALayer *menu = [CALayer layer];
        menu.frame = CGRectMake(0, 0, W, 24);
        menu.backgroundColor = rgb(0.95, 0.95, 0.95, 0.8);
        [root addSublayer:menu];
        NSArray *items = @[@"Finder", @"File", @"Edit", @"View", @"Go", @"Window", @"Help"];
        for (NSUInteger i = 0; i < items.count; i++)
            [menu addSublayer:text(items[i], CGRectMake(16 + i * 62, 4, 60, 16), 13, rgb(0, 0, 0, 1))];
        [menu addSublayer:text(@"Mon 06:30", CGRectMake(W - 100, 4, 90, 16), 13, rgb(0, 0, 0, 1))];
        NSMutableArray *wins = [NSMutableArray array];
        id pic = image(256, 256, 0.8, 0.3, 0.2);
        const int nwin = getenv("WSDRAG_WINDOWS") ? atoi(getenv("WSDRAG_WINDOWS")) : 4;
        for (int i = 0; i < nwin; i++) {
            CALayer *w = window(CGRectMake(80 + (i % 6) * 110, 70 + (i % 5) * 50, 560, 380), [NSString stringWithFormat:@"Window %d", i + 1], pic);
            [root addSublayer:w];
            [wins addObject:w];
        }
        CALayer *dock = [CALayer layer];
        dock.frame = CGRectMake(W / 2 - 330, H - 84, 660, 76);
        dock.cornerRadius = 18;
        dock.backgroundColor = rgb(1, 1, 1, 0.25);
        if (!getenv("WSDRAG_NOBLUR")) {
            CALayer *bd = [objc_getClass("CABackdropLayer") layer];
            bd.frame = dock.frame;
            bd.cornerRadius = 18;
            bd.masksToBounds = YES;
            id blur = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("CAFilter"), sel_registerName("filterWithType:"), @"gaussianBlur");
            if (blur) { [blur setValue:@20 forKey:@"inputRadius"]; bd.filters = @[blur]; [root addSublayer:bd]; }
        }
        [root addSublayer:dock];
        id icon = image(64, 64, 0.3, 0.6, 0.9);
        for (int i = 0; i < 12; i++) {
            CALayer *ic = [CALayer layer];
            ic.frame = CGRectMake(12 + i * 54, 10, 50, 50);
            ic.contents = icon;
            ic.cornerRadius = 11;
            ic.masksToBounds = YES;
            [dock addSublayer:ic];
        }
        addShapes(root, W, H);
        addShapeMask(root, W, H);
        addShadow(root, W, H);
        addBlur(root, W, H);
        const char *glassText = getenv("WSDRAG_GLASS_TEXT");
        if (glassText) {
            clockAddScene(root, @(glassText), getenv("WSDRAG_GLASS_TEXT_OUT") ? @(getenv("WSDRAG_GLASS_TEXT_OUT")) : nil);
            [wins removeAllObjects];
        }
        if (shapeMask) {
            // Keep a small unobstructed moving layer off to the side so CARenderer renders every frame
            // without moving or covering the rounded window, circle avatar, or password pill.
            CALayer *ticker = [CALayer layer];
            ticker.frame = CGRectMake(W - 24, H - 24, 12, 12);
            ticker.backgroundColor = rgb(0.2, 0.5, 0.85, 1);
            [root addSublayer:ticker];
            [wins addObject:ticker];
        }
        [CATransaction commit];
        [CATransaction flush];

        const bool swapSync = getenv("WSDRAG_SWAP_SYNC") && !strcmp(getenv("WSDRAG_SWAP_SYNC"), "1");
        id<MTLBuffer> swapPixels = nil;
        const NSUInteger swapPixelOffset = IOSurfaceGetBytesPerRow(surface) * (H - 1) + (W - 1) * 4;
        const auto enableHolds = reinterpret_cast<decltype(&piano_phase3_host_enable_display_holds)>(
            dlsym(RTLD_DEFAULT, "piano_phase3_host_enable_display_holds"));
        const auto swapFence = reinterpret_cast<decltype(&piano_phase3_host_swap_fence)>(
            dlsym(RTLD_DEFAULT, "piano_phase3_host_swap_fence"));
        if (swapSync) {
            swizzleQueueCommandBuffers(object_getClass(q), q);
            if (enableHolds)
                enableHolds();
            swapPixels = ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
                device, sel_registerName("newBufferWithIOSurface:"), surface);
            if (!swapPixels) {
                puts("FAIL: swap-sync pixel buffer");
                return 1;
            }
        }
        const bool census = getenv("WSDRAG_CENSUS") && atoi(getenv("WSDRAG_CENSUS")) > 0;
        if (census) censusDiscover(device, q, target);
        CARenderer *r = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: q}];
        if (!r) { puts("FAIL: renderer"); return 1; }
        r.layer = root;
        r.bounds = CGRectMake(0, 0, W, H);
        CALayer *front = wins.lastObject;
        const CGPoint p0 = front.position;
        // WSDRAG_PARTIAL=1: the window stays put; frame 1 renders whole, every later frame re-renders only the region a
        // changed text sublayer covers (CARenderer's update rect) — the partial-redraw path the pad loses content on.
        const bool partial = getenv("WSDRAG_PARTIAL") != nullptr;
        bool moving = !getenv("WSDRAG_STATIC");
        if (glassText) moving = false;
        if (partial) moving = false;
        CATextLayer *edit = partial ? firstTextLayer(front) : nil;
        if (partial && !edit) { puts("FAIL: partial has no text layer to change"); return 1; }
        std::vector<double> wall_ms;
        std::vector<double> swap_wait_ms;
        std::vector<double> swap_gpu_ms;
        std::vector<uint64_t> draws;
        std::map<std::string, double> th0;
        double cpuStart = 0, tStart = 0;
        bool failed = false;
        const bool poisonCheck =
            (getenv("PIANO_DIRECT_HEAP_POISON_ON_FREE") && !strcmp(getenv("PIANO_DIRECT_HEAP_POISON_ON_FREE"), "1")) ||
            (getenv("WSDRAG_POISON_CHECK") && !strcmp(getenv("WSDRAG_POISON_CHECK"), "1"));
        id<MTLSharedEvent> wsEvent = swapSync ? [device newSharedEvent] : nil;
        uint64_t poisonPixels = 0, unsubmittedFrames = 0, unsubmittedRenders = 0, swapSyncTotalRenders = 0;
        uint64_t pixelHash = UINT64_C(14695981039346656037);
        size_t swapSyncTotalCBs = 0;
        printf("startup_ms=%.1f startup_cpu_ms=%.1f\n", nowMs() - t0, processCpuMs() - c0);
        for (int f = 0; f < warm + frames; f++) {
            if (f == warm) { th0 = threadCpu(); cpuStart = processCpuMs(); tStart = nowMs(); }
            const double a = nowMs();
            const uint64_t d0 = gDraws.load();
            DirectHostStats beforeStats{};
            if (swapSync) readHostStats(&beforeStats);
            if (moving) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                front.position = CGPointMake(p0.x + (f % 120) * 4, p0.y + (f % 120) * 2);
                [CATransaction commit];
                [CATransaction flush];
            }
            CGRect damage = CGRectMake(0, 0, W, H);
            if (partial && edit && f > 0) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                edit.string = [NSString stringWithFormat:@"Frame %d, the line that changed", f];
                [CATransaction commit];
                [CATransaction flush];
                damage = [edit convertRect:edit.bounds toLayer:root];   // the changed region alone
            }
            if (swapSync) {
                std::lock_guard<std::mutex> lock(gSwapSyncCBMutex);
                gSwapSyncFrameCBs.clear();
                gSwapSyncCapture = true;
            }
            [r beginFrameAtTime:CACurrentMediaTime() timeStamp:nullptr];
            [r addUpdateRect:damage];
            [r render];
            [r endFrame];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            if (swapSync) {
                {
                    std::lock_guard<std::mutex> lock(gSwapSyncCBMutex);
                    gSwapSyncCapture = false;
                }
                // WindowServer's MetalContext::Flush -> IOMFB::swap_submit contract:
                // wait on the prior frame's satisfied timeline event, encode the flush pass into the swap target,
                // signal this frame's event and call commitAndWaitUntilSubmitted. A held swap waits for a
                // covering fence before it can be programmed. The timeline event advances at GPU retirement.
                if (f > 0 && wsEvent)
                    [cb encodeWaitForEvent:wsEvent value:(uint64_t)f];
                MTLRenderPassDescriptor *flushPass = [MTLRenderPassDescriptor renderPassDescriptor];
                flushPass.colorAttachments[0].texture = target;
                flushPass.colorAttachments[0].loadAction = MTLLoadActionLoad;
                flushPass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> fe = [cb renderCommandEncoderWithDescriptor:flushPass];
                [fe endEncoding];
                // The mock executes blits. Leave a distinct pixel in each
                // frame to test the buffer read independently of shader replay.
                auto blit = [cb blitCommandEncoder];
                [blit fillBuffer:swapPixels range:NSMakeRange(swapPixelOffset, 4) value:uint8_t(f + 1)];
                [blit endEncoding];
                if (wsEvent)
                    [cb encodeSignalEvent:wsEvent value:(uint64_t)(f + 1)];
                const double waitStartMs = nowMs();
                const BOOL submitted = ((BOOL (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commitAndWaitUntilSubmitted"));
                const double submitWaitMs = nowMs() - waitStartMs;
                uint64_t fence = 0;
                const bool programmed = !swapFence || (swapFence(&fence, 2000) && fence != 0);
                DirectHostStats atSwapStats{};
                const bool haveStats = readHostStats(&atSwapStats);
                [cb waitUntilCompleted];
                DirectHostStats afterStats{};
                if (haveStats) readHostStats(&afterStats);
                double frameGpuMs = 0.0;
                size_t frameCBs = 0;
                {
                    std::lock_guard<std::mutex> lock(gSwapSyncCBMutex);
                    for (id<MTLCommandBuffer> b : gSwapSyncFrameCBs) {
                        if (b.status == MTLCommandBufferStatusCompleted && b.GPUEndTime > b.GPUStartTime) {
                            frameGpuMs += (b.GPUEndTime - b.GPUStartTime) * 1000.0;
                            ++frameCBs;
                        }
                    }
                    gSwapSyncFrameCBs.clear();
                }
                if (f >= warm) {
                    swap_wait_ms.push_back(submitWaitMs);
                    swap_gpu_ms.push_back(frameGpuMs);
                    swapSyncTotalCBs += frameCBs;
                }
                const uint32_t frameRenders = afterStats.renders - beforeStats.renders;
                const uint32_t submittedAtSwap = atSwapStats.renders - beforeStats.renders;
                swapSyncTotalRenders += frameRenders;
                if (!submitted || !programmed || cb.status != MTLCommandBufferStatusCompleted || !haveStats || frameRenders == 0 ||
                    atSwapStats.renders < afterStats.renders || atSwapStats.draws < afterStats.draws ||
                    (wsEvent && wsEvent.signaledValue < (uint64_t)(f + 1))) {
                    const uint32_t missingRenders = afterStats.renders > atSwapStats.renders ? afterStats.renders - atSwapStats.renders : 0;
                    printf("FAIL: swap-sync frame %d: swap programmed with %u/%u render passes submitted "
                           "(draws %u/%u fence %llu event %llu/%llu accepted=%d status=%lu)\n",
                           f, submittedAtSwap, frameRenders,
                           atSwapStats.draws - beforeStats.draws, afterStats.draws - beforeStats.draws,
                           (unsigned long long)fence, (unsigned long long)wsEvent.signaledValue,
                           (unsigned long long)(f + 1), (int)submitted,
                           (unsigned long)cb.status);
                    ++unsubmittedFrames;
                    unsubmittedRenders += missingRenders;
                    failed = true;
                }
            } else {
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) failed = true;
            }
            if (poisonCheck) {
                IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
                const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
                const size_t bpr = IOSurfaceGetBytesPerRow(surface);
                uint64_t framePoison = 0;
                if (base) {
                    for (int y = 0; y < H; y++) {
                        const uint32_t *row = (const uint32_t *)(base + (size_t)y * bpr);
                        for (int x = 0; x < W; x++) {
                            if (row[x] == 0xd17a11a5u)
                                ++framePoison;
                            pixelHash = (pixelHash ^ row[x]) * UINT64_C(1099511628211);
                        }
                    }
                    if (swapSync && base[swapPixelOffset] != uint8_t(f + 1)) {
                        printf("FAIL: swap-sync frame %d read a stale marker pixel\n", f);
                        failed = true;
                    }
                }
                IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
                if (framePoison) {
                    printf("FAIL: heap poison 0xd17a11a5 in presented frame %d (%llu pixels)\n",
                           f, (unsigned long long)framePoison);
                    poisonPixels += framePoison;
                    failed = true;
                }
            }
            if (f >= warm) { wall_ms.push_back(nowMs() - a); draws.push_back(gDraws.load() - d0); }
        }
        if (poisonCheck) {
            printf("poison_check=1 poison_pixels=%llu\n", (unsigned long long)poisonPixels);
            printf("pixel_hash=%016llx\n", (unsigned long long)pixelHash);
        }
        if (shapeMask && getenv("WSDRAG_SHAPE_MASK_PIXELS") && !getenv("WSDRAG_DEVICE_BUNDLE")) {
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
            const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
            const size_t bpr = IOSurfaceGetBytesPerRow(surface);
            auto is_zero_px = [&](int x, int y) {
                const int ty = H - 1 - y; // root.geometryFlipped = YES flips Y in the target IOSurface
                const uint8_t *p = base + (size_t)ty * bpr + (size_t)x * 4;
                return p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 0;
            };
            // Inside the 45-degree corner triangles of the rounded window (TL r=24), circle avatar (TL r=53),
            // and password pill (TL r=28), outside the 45-degree chamfer line but inside the true curve:
            // with FBF=YES these are bright opaque interior pixels; with FBF=NO they collapse to (0,0,0,0).
            const int probes[][2] = {
                {32 + 12, 36 + 12},    // window TL inside curve (dist from center (24,24) = 17 < 24), outside chamfer (12+12 == 24)
                {32 + 10, 36 + 10},    // window TL inside curve (dist = 19.8 < 24), outside chamfer (10+10 < 24)
                {284 + 20, 44 + 20},   // avatar TL inside circle (dist from (53,53) = 46.7 < 53), outside diamond (20+20 < 53)
                {284 + 22, 44 + 22},   // avatar TL inside circle (dist = 43.8 < 53), outside diamond (22+22 < 53)
                {284 + 10, 184 + 10},  // pill TL inside semicircle (dist from (28,28) = 25.5 < 28), outside 45-deg cap (10+10 < 28)
                {284 + 12, 184 + 12},  // pill TL inside semicircle (dist = 22.6 < 28), outside 45-deg cap (12+12 < 28)
            };
            int zeros = 0;
            for (const auto &pt : probes) zeros += is_zero_px(pt[0], pt[1]);
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
            printf("shape_mask_pixels probes=6 zero_holes=%d\n", zeros);
            const bool expectChamfer = getenv("WSDRAG_FORCE_NO_FBF") != nullptr;
            if (expectChamfer ? (zeros == 0) : (zeros != 0)) {
                printf("FAIL: shape_mask_pixels zero_holes=%d (expectChamfer=%d)\n", zeros, int(expectChamfer));
                failed = true;
            }
        }
        if (swapSync) {
            auto sortedPct = [](std::vector<double> v, double p) {
                if (v.empty()) return 0.0;
                std::sort(v.begin(), v.end());
                return v[std::min(v.size() - 1, (size_t)(p * v.size()))];
            };
            auto sortedMax = [](const std::vector<double> &v) {
                return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end());
            };
            printf("swap_sync=1 unsubmitted_frames=%llu unsubmitted_renders=%llu total_renders=%llu\n",
                   (unsigned long long)unsubmittedFrames, (unsigned long long)unsubmittedRenders,
                   (unsigned long long)swapSyncTotalRenders);
            printf("swap_sync_wait submit_wait_ms_p50=%.3f submit_wait_ms_p95=%.3f submit_wait_ms_max=%.3f "
                   "gpu_ms_p50=%.3f gpu_ms_p95=%.3f gpu_ms_max=%.3f measured_frames=%zu avg_cbs=%.1f\n",
                   sortedPct(swap_wait_ms, 0.50), sortedPct(swap_wait_ms, 0.95), sortedMax(swap_wait_ms),
                   sortedPct(swap_gpu_ms, 0.50), sortedPct(swap_gpu_ms, 0.95), sortedMax(swap_gpu_ms),
                   swap_wait_ms.size(), swap_wait_ms.empty() ? 0.0 : (double)swapSyncTotalCBs / swap_wait_ms.size());
        }
        const double span = nowMs() - tStart, cpu = processCpuMs() - cpuStart;
        std::map<std::string, double> th1 = threadCpu();
        std::vector<double> s = wall_ms;
        std::sort(s.begin(), s.end());
        auto pct = [&](double p) { return s.empty() ? 0 : s[std::min(s.size() - 1, (size_t)(p * s.size()))]; };
        std::vector<uint64_t> ds = draws;
        std::sort(ds.begin(), ds.end());
        printf("frames=%d warmup=%d moving=%d partial=%d wall_p50=%.2f wall_p90=%.2f wall_max=%.2f fps_span=%.1f cpu_ms_per_frame=%.2f draws_per_frame_p50=%llu status=%s\n",
               frames, warm, moving, partial, pct(0.5), pct(0.9), s.empty() ? 0 : s.back(), frames * 1e3 / span, cpu / frames,
               ds.empty() ? 0ull : (unsigned long long)ds[ds.size() / 2], failed ? "FAIL" : "OK");
        std::vector<std::pair<double, std::string>> per;
        for (auto &kv : th1) {
            double was = th0.count(kv.first) ? th0[kv.first] : 0;
            if (kv.second - was > 0.05 * frames / 100) per.push_back({(kv.second - was) / frames, kv.first});
        }
        std::sort(per.rbegin(), per.rend());
        for (auto &p : per) printf("thread_cpu_ms_per_frame %.3f %s\n", p.first, p.second.c_str());
        if (census) printCensus();
        if (getenv("WSDRAG_DEVICE_BUNDLE")) printHostStats();
        if (fbfWaitset && getenv("WSDRAG_DEVICE_BUNDLE")) {
            FbfSyncStatsSnapshot fbf{};
            const int totalFrames = warm + frames;
            if (!readFbfSyncStats(fbf)) {
                puts("FAIL: fbf_waitset could not resolve piano_render_fbf_sync_stats");
                failed = true;
            } else {
                const double denom = totalFrames > 0 ? double(totalFrames) : 1.0;
                printf("fbf_waitset frames=%d fbf_draws=%llu fbf_draws_per_frame=%.2f "
                       "full_wait_sets=%llu full_wait_sets_per_frame=%.2f "
                       "sysmem_flushes=%llu clear_invalidates=%llu gmem_invalidates=%llu elided=%llu\n",
                       totalFrames, (unsigned long long)fbf.fbf_draws, fbf.fbf_draws / denom,
                       (unsigned long long)fbf.full_wait_sets, fbf.full_wait_sets / denom,
                       (unsigned long long)fbf.sysmem_flushes, (unsigned long long)fbf.clear_invalidates,
                       (unsigned long long)fbf.gmem_invalidates, (unsigned long long)fbf.elided);
                if (fbf.fbf_draws == 0 || fbf.full_wait_sets != 0) {
                    printf("FAIL: fbf_waitset fbf_draws=%llu full_wait_sets=%llu\n",
                           (unsigned long long)fbf.fbf_draws, (unsigned long long)fbf.full_wait_sets);
                    failed = true;
                }
            }
        }
        if (glassText && getenv("WSDRAG_GLASS_TEXT_OUT")) {
            // DirectRenderMock does not execute shaders: never export it as a pixel result.
            if (getenv("WSDRAG_DEVICE_BUNDLE")) {
                puts("FAIL: mock glass text output has no pixel oracle");
                failed = true;
            } else if (!clockExportSurface(surface, @(getenv("WSDRAG_GLASS_TEXT_OUT")))) {
                puts("FAIL: glass text export");
                failed = true;
            }
        }
        fflush(stdout);
        CFRelease(surface);
        return failed ? 1 : 0;
    }
}
