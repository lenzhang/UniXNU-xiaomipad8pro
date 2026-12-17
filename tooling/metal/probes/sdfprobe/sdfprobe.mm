/* SPDX-License-Identifier: MIT */
// sdfprobe: standalone arm64 per-pass color0 dump & comparison tool for QuartzCore's CASDFGenerator.
// Calls CASDFGenerator on the same 640x240 "12:00" glyph image as CAGlassTextScene.inc, hooks the
// Metal device/commandBuffer/renderEncoder classes via ObjC swizzling, blits color0 of EVERY
// generator render pass to a shared buffer right after endEncoding on the same command buffer,
// writes passNN.raw + passes.txt + field.raw + state.log, and supports `--compare A B`.
//
// Usage:
//   sdfprobe OUTDIR
//   sdfprobe --dump OUTDIR
//   sdfprobe --compare A B [--tol FLOAT]

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CommonCrypto/CommonDigest.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../../c179/direct/CAGlassTextScene.inc"

namespace {

struct FormatInfo {
    const char *name;
    size_t bpp;
};

static FormatInfo formatInfo(NSUInteger fmt) {
    switch (fmt) {
    case 10:  return {"R8Unorm", 1};
    case 25:  return {"R16Float", 2};
    case 30:  return {"RG8Unorm", 2};
    case 55:  return {"R32Float", 4};
    case 60:  return {"RG16Unorm", 4};
    case 62:  return {"RG16Snorm", 4};
    case 63:  return {"RG16Uint", 4};
    case 64:  return {"RG16Sint", 4};
    case 65:  return {"RG16Float", 4};
    case 70:  return {"RGBA8Unorm", 4};
    case 71:  return {"RGBA8Unorm_sRGB", 4};
    case 80:  return {"BGRA8Unorm", 4};
    case 81:  return {"BGRA8Unorm_sRGB", 4};
    case 90:  return {"RGB10A2Unorm", 4};
    case 94:  return {"BGR10A2Unorm", 4};
    case 115: return {"RGBA16Float", 8};
    case 125: return {"RGBA32Float", 16};
    default:  return {"Unknown", 0};
    }
}

static std::string sha256Hex(const void *data, size_t len) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)len, digest);
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(CC_SHA256_DIGEST_LENGTH * 2);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 0xf]);
    }
    return out;
}

static float fp16ToFloat(uint16_t bits) {
    __fp16 h;
    std::memcpy(&h, &bits, sizeof(h));
    return (float)h;
}

static bool pixelNonZero(const uint8_t *px, NSUInteger fmt, size_t bpp) {
    if (fmt == 115 && bpp == 8) {
        uint16_t h[4];
        std::memcpy(h, px, 8);
        return ((h[0] & 0x7fffu) | (h[1] & 0x7fffu) | (h[2] & 0x7fffu) | (h[3] & 0x7fffu)) != 0;
    }
    for (size_t i = 0; i < bpp; ++i) {
        if (px[i] != 0) return true;
    }
    return false;
}

static std::string formatPixel(const uint8_t *px, NSUInteger fmt, size_t bpp) {
    char buf[128];
    if (fmt == 63 && bpp == 4) {
        uint16_t rg[2];
        std::memcpy(rg, px, 4);
        std::snprintf(buf, sizeof(buf), "(%u,%u)", rg[0], rg[1]);
        return buf;
    }
    if (fmt == 64 && bpp == 4) {
        int16_t rg[2];
        std::memcpy(rg, px, 4);
        std::snprintf(buf, sizeof(buf), "(%d,%d)", rg[0], rg[1]);
        return buf;
    }
    if ((fmt == 80 || fmt == 81 || fmt == 70 || fmt == 71) && bpp == 4) {
        std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);
        return buf;
    }
    if (fmt == 115 && bpp == 8) {
        uint16_t h[4];
        std::memcpy(h, px, 8);
        std::snprintf(buf, sizeof(buf), "(%.5g,%.5g,%.5g,%.5g)",
                      fp16ToFloat(h[0]), fp16ToFloat(h[1]), fp16ToFloat(h[2]), fp16ToFloat(h[3]));
        return buf;
    }
    if (fmt == 55 && bpp == 4) {
        float v;
        std::memcpy(&v, px, 4);
        std::snprintf(buf, sizeof(buf), "(%.5g)", v);
        return buf;
    }
    std::string out = "0x";
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < bpp; ++i) {
        out.push_back(hex[px[i] >> 4]);
        out.push_back(hex[px[i] & 0xf]);
    }
    return out;
}

struct PassRecord {
    unsigned index = 0;
    id<MTLCommandBuffer> cb = nil;
    id<MTLTexture> color0 = nil;
    id<MTLBuffer> readbackBuf = nil;
    NSUInteger slice = 0;
    NSUInteger level = 0;
    NSUInteger width = 0;
    NSUInteger height = 0;
    NSUInteger format = 0;
    NSUInteger usage = 0;
    NSUInteger storageMode = 0;
    NSUInteger loadAction = 0;
    NSUInteger storeAction = 0;
    bool hasIOSurface = false;
    bool hasColor1 = false;
    NSUInteger color1Format = 0;
    size_t bpp = 0;
    size_t rowBytes = 0;
    size_t byteSize = 0;
    unsigned draws = 0;
    std::vector<std::string> pipelines;
    std::string skipReason;
    bool blitAttempted = false;
    bool blitOk = false;
};

static std::mutex gLock;
static FILE *gStateLog = nullptr;
static bool gCaptureActive = false;
static bool gUsageWidened = false;
static thread_local bool gInInternalBlit = false;

static unsigned gPassCounter = 0;
static unsigned gTotalDraws = 0;
static unsigned gTotalBarriers = 0;

static std::map<void *, std::string> gPipelineNames;
static std::map<void *, std::shared_ptr<PassRecord>> gActiveEncoders;
static std::vector<std::shared_ptr<PassRecord>> gPasses;
static std::vector<id<MTLCommandBuffer>> gSeenCBs;
static std::set<void *> gSeenCBSet;
static std::set<Class> gSwizzledRenderEncClasses;

static std::map<std::pair<Class, SEL>, IMP> gOrigImps;

static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char *fmt, ...) {
    if (!gStateLog) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(gStateLog, fmt, ap);
    va_end(ap);
    std::fflush(gStateLog);
}

static bool swizzleMethod(Class cls, SEL sel, IMP newImp) {
    if (!cls) return false;
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) {
        logf("swizzle: no %s on %s\n", sel_getName(sel), class_getName(cls));
        return false;
    }
    auto key = std::make_pair(cls, sel);
    if (gOrigImps.count(key)) return true;
    // Ensure we swizzle on cls itself (not mutating a shared superclass unexpectedly if cls didn't override),
    // OR replace the method where it lives and record under cls.
    IMP orig = method_getImplementation(m);
    if (orig == newImp) return true;
    if (class_addMethod(cls, sel, newImp, method_getTypeEncoding(m))) {
        gOrigImps[key] = orig;
    } else {
        gOrigImps[key] = method_setImplementation(m, newImp);
    }
    return true;
}

static IMP findOrigImp(id self, SEL sel) {
    Class c = object_getClass(self);
    while (c) {
        auto it = gOrigImps.find(std::make_pair(c, sel));
        if (it != gOrigImps.end()) return it->second;
        c = class_getSuperclass(c);
    }
    return nullptr;
}

static NSString *funcName(id f) { return f ? [f name] : @"-"; }

static void notePipeline(id p, MTLRenderPipelineDescriptor *d) {
    if (!p || !d) return;
    NSString *n = [NSString stringWithFormat:@"%@/%@", funcName(d.vertexFunction), funcName(d.fragmentFunction)];
    NSString *full = [NSString stringWithFormat:@"%@ c0fmt=%lu blend=%d c1fmt=%lu",
                      n, (unsigned long)d.colorAttachments[0].pixelFormat,
                      (int)d.colorAttachments[0].blendingEnabled,
                      (unsigned long)d.colorAttachments[1].pixelFormat];
    std::lock_guard<std::mutex> lk(gLock);
    gPipelineNames[(__bridge void *)p] = n.UTF8String;
    logf("  [pipe-created] %s\n", full.UTF8String);
}

static id tNewPipe(id self, SEL s, MTLRenderPipelineDescriptor *d, NSError **e) {
    IMP orig = findOrigImp(self, s);
    id p = ((id (*)(id, SEL, id, NSError **))orig)(self, s, d, e);
    notePipeline(p, d);
    if (!p) logf("PIPELINE FAILED %s: %s\n", funcName(d.fragmentFunction).UTF8String, e && *e ? (*e).description.UTF8String : "?");
    return p;
}

static id tNewPipeRefl(id self, SEL s, MTLRenderPipelineDescriptor *d, NSUInteger o, id *r, NSError **e) {
    IMP orig = findOrigImp(self, s);
    id p = ((id (*)(id, SEL, id, NSUInteger, id *, NSError **))orig)(self, s, d, o, r, e);
    notePipeline(p, d);
    if (!p) logf("PIPELINE FAILED %s: %s\n", funcName(d.fragmentFunction).UTF8String, e && *e ? (*e).description.UTF8String : "?");
    return p;
}

static void tNewPipeAsync(id self, SEL s, MTLRenderPipelineDescriptor *d, void (^h)(id, NSError *)) {
    IMP orig = findOrigImp(self, s);
    MTLRenderPipelineDescriptor *k = [d copy];
    ((void (*)(id, SEL, id, id))orig)(self, s, d, ^(id p, NSError *e) {
        notePipeline(p, k);
        if (!p) logf("PIPELINE FAILED async %s: %s\n", funcName(k.fragmentFunction).UTF8String, e.description.UTF8String);
        h(p, e);
    });
}

static void tNewPipeAsyncRefl(id self, SEL s, MTLRenderPipelineDescriptor *d, NSUInteger o, void (^h)(id, id, NSError *)) {
    IMP orig = findOrigImp(self, s);
    MTLRenderPipelineDescriptor *k = [d copy];
    ((void (*)(id, SEL, id, NSUInteger, id))orig)(self, s, d, o, ^(id p, id r, NSError *e) {
        notePipeline(p, k);
        if (!p) logf("PIPELINE FAILED async %s: %s\n", funcName(k.fragmentFunction).UTF8String, e.description.UTF8String);
        h(p, r, e);
    });
}

static id tNewTex(id self, SEL s, MTLTextureDescriptor *desc) {
    IMP orig = findOrigImp(self, s);
    MTLTextureDescriptor *useDesc = desc;
    // Note: In Metal (both AGX and Direct), blit copyFromTexture:toBuffer: does not require
    // widening MTLTextureUsage bits; every non-memoryless texture can be blitted directly.
    // We still hook newTextureWithDescriptor: to log exact requested descriptors and allow
    // optional opt-in widening if ever needed via SDFPROBE_WIDEN_USAGE=1.
    bool widenedHere = false;
    if (gCaptureActive && desc && getenv("SDFPROBE_WIDEN_USAGE") &&
        desc.storageMode != MTLStorageModeMemoryless &&
        (desc.usage & MTLTextureUsageRenderTarget) &&
        !(desc.usage & MTLTextureUsageShaderRead)) {
        useDesc = [desc copy];
        useDesc.usage = desc.usage | MTLTextureUsageShaderRead;
        widenedHere = true;
        std::lock_guard<std::mutex> lk(gLock);
        gUsageWidened = true;
    }
    id<MTLTexture> t = ((id (*)(id, SEL, id))orig)(self, s, useDesc);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("TEXTURE %lux%lu fmt %lu (%s) usage 0x%lx%s storage %lu mip %lu -> %p\n",
             (unsigned long)useDesc.width, (unsigned long)useDesc.height,
             (unsigned long)useDesc.pixelFormat, formatInfo(useDesc.pixelFormat).name,
             (unsigned long)useDesc.usage, widenedHere ? " (widened)" : "",
             (unsigned long)useDesc.storageMode, (unsigned long)useDesc.mipmapLevelCount,
             (__bridge void *)t);
    }
    return t;
}

static id tNewSurfaceTex(id self, SEL s, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane) {
    IMP orig = findOrigImp(self, s);
    id<MTLTexture> t = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))orig)(self, s, desc, surface, plane);
    if (gCaptureActive) {
        const uint32_t code = surface ? IOSurfaceGetPixelFormat(surface) : 0;
        const char name[5] = {(char)(code >> 24), (char)(code >> 16), (char)(code >> 8), (char)code, 0};
        std::lock_guard<std::mutex> lk(gLock);
        logf("SURFACE TEXTURE %lux%lu fmt %lu (%s) usage 0x%lx storage %lu plane %lu over '%s' %zux%zu -> %p\n",
             (unsigned long)desc.width, (unsigned long)desc.height,
             (unsigned long)desc.pixelFormat, formatInfo(desc.pixelFormat).name,
             (unsigned long)desc.usage, (unsigned long)desc.storageMode, (unsigned long)plane,
             name, surface ? IOSurfaceGetWidth(surface) : 0, surface ? IOSurfaceGetHeight(surface) : 0,
             (__bridge void *)t);
    }
    return t;
}

static void dumpBufWords(const char *what, const void *p, size_t n, NSUInteger idx) {
    if (!p || !n) return;
    const size_t count = std::min<size_t>(n / 4, 16);
    const float *f = (const float *)p;
    const uint32_t *u = (const uint32_t *)p;
    logf("    %s[%lu] %zuB f:", what, (unsigned long)idx, n);
    for (size_t k = 0; k < count; ++k) logf(" %.4g", f[k]);
    logf(" | u32:");
    for (size_t k = 0; k < std::min<size_t>(count, 8); ++k) logf(" 0x%08x", u[k]);
    logf("\n");
}

static void tSetPipe(id self, SEL s, id p) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        std::string name = "-";
        auto pit = gPipelineNames.find((__bridge void *)p);
        if (pit != gPipelineNames.end()) name = pit->second;
        auto eit = gActiveEncoders.find((__bridge void *)self);
        if (eit != gActiveEncoders.end()) {
            auto &pipes = eit->second->pipelines;
            if (std::find(pipes.begin(), pipes.end(), name) == pipes.end())
                pipes.push_back(name);
        }
        logf("  pipeline %s\n", name.c_str());
    }
    ((void (*)(id, SEL, id))orig)(self, s, p);
}

static void tSetFragTex(id self, SEL s, id<MTLTexture> t, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("  fragTex[%lu] %p %lux%lu fmt %lu (%s) usage 0x%lx storage %lu%s\n",
             (unsigned long)i, (__bridge void *)t,
             (unsigned long)t.width, (unsigned long)t.height,
             (unsigned long)t.pixelFormat, formatInfo(t.pixelFormat).name,
             (unsigned long)t.usage, (unsigned long)t.storageMode,
             t.iosurface ? " iosurface" : "");
    }
    ((void (*)(id, SEL, id, NSUInteger))orig)(self, s, t, i);
}

static void tSetFragTexs(id self, SEL s, const id<MTLTexture> *ts, NSRange range) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive && ts) {
        std::lock_guard<std::mutex> lk(gLock);
        for (NSUInteger k = 0; k < range.length; ++k) {
            id<MTLTexture> t = ts[k];
            if (!t) continue;
            logf("  fragTex[%lu] %p %lux%lu fmt %lu (%s) usage 0x%lx storage %lu%s\n",
                 (unsigned long)(range.location + k), (__bridge void *)t,
                 (unsigned long)t.width, (unsigned long)t.height,
                 (unsigned long)t.pixelFormat, formatInfo(t.pixelFormat).name,
                 (unsigned long)t.usage, (unsigned long)t.storageMode,
                 t.iosurface ? " iosurface" : "");
        }
    }
    ((void (*)(id, SEL, const id<MTLTexture> *, NSRange))orig)(self, s, ts, range);
}

static void tVBytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        dumpBufWords("vbytes", p, n, i);
    }
    ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))orig)(self, s, p, n, i);
}

static void tFBytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        dumpBufWords("fbytes", p, n, i);
    }
    ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))orig)(self, s, p, n, i);
}

static void tVBuf(id self, SEL s, id<MTLBuffer> b, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        if (b && b.storageMode != MTLStorageModePrivate && b.contents && o < b.length)
            dumpBufWords("vbuf", (const uint8_t *)b.contents + o, std::min<size_t>(96, b.length - o), i);
        else
            logf("    vbuf[%lu] %p +%lu\n", (unsigned long)i, (__bridge void *)b, (unsigned long)o);
    }
    ((void (*)(id, SEL, id, NSUInteger, NSUInteger))orig)(self, s, b, o, i);
}

static void tFBuf(id self, SEL s, id<MTLBuffer> b, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        if (b && b.storageMode != MTLStorageModePrivate && b.contents && o < b.length)
            dumpBufWords("fbuf", (const uint8_t *)b.contents + o, std::min<size_t>(64, b.length - o), i);
        else
            logf("    fbuf[%lu] %p +%lu\n", (unsigned long)i, (__bridge void *)b, (unsigned long)o);
    }
    ((void (*)(id, SEL, id, NSUInteger, NSUInteger))orig)(self, s, b, o, i);
}

static void tVBufOff(id self, SEL s, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("    vbufoffset[%lu] %lu\n", (unsigned long)i, (unsigned long)o);
    }
    ((void (*)(id, SEL, NSUInteger, NSUInteger))orig)(self, s, o, i);
}

static void tFBufOff(id self, SEL s, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("    fbufoffset[%lu] %lu\n", (unsigned long)i, (unsigned long)o);
    }
    ((void (*)(id, SEL, NSUInteger, NSUInteger))orig)(self, s, o, i);
}

static void noteDraw(id enc, const char *kind, NSUInteger prim, NSUInteger count, NSUInteger inst) {
    if (!gCaptureActive) return;
    std::lock_guard<std::mutex> lk(gLock);
    ++gTotalDraws;
    auto it = gActiveEncoders.find((__bridge void *)enc);
    if (it != gActiveEncoders.end()) ++it->second->draws;
    logf("  %s prim %lu count %lu inst %lu\n", kind, (unsigned long)prim, (unsigned long)count, (unsigned long)inst);
}

static void tDraw(id self, SEL s, NSUInteger prim, NSUInteger start, NSUInteger count) {
    IMP orig = findOrigImp(self, s);
    noteDraw(self, "draw", prim, count, 1);
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, prim, start, count);
}

static void tDrawInst(id self, SEL s, NSUInteger prim, NSUInteger start, NSUInteger count, NSUInteger inst) {
    IMP orig = findOrigImp(self, s);
    noteDraw(self, "drawInst", prim, count, inst);
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, prim, start, count, inst);
}

static void tDrawIdx(id self, SEL s, NSUInteger prim, NSUInteger count, NSUInteger type, id buf, NSUInteger off) {
    IMP orig = findOrigImp(self, s);
    noteDraw(self, "drawIndexed", prim, count, 1);
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger))orig)(self, s, prim, count, type, buf, off);
}

static void tDrawIdxInst(id self, SEL s, NSUInteger prim, NSUInteger count, NSUInteger type, id buf, NSUInteger off, NSUInteger inst) {
    IMP orig = findOrigImp(self, s);
    noteDraw(self, "drawIndexedInst", prim, count, inst);
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, id, NSUInteger, NSUInteger))orig)(self, s, prim, count, type, buf, off, inst);
}

static void tBarrierScope(id self, SEL s, NSUInteger scope, NSUInteger after, NSUInteger before) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  BARRIER scope 0x%lx after 0x%lx before 0x%lx\n", (unsigned long)scope, (unsigned long)after, (unsigned long)before);
    }
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, scope, after, before);
}

static void tBarrierRes(id self, SEL s, const id *r, NSUInteger n, NSUInteger after, NSUInteger before) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  BARRIER resources %lu after 0x%lx before 0x%lx\n", (unsigned long)n, (unsigned long)after, (unsigned long)before);
    }
    ((void (*)(id, SEL, const id *, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, r, n, after, before);
}

static void tTexBarrier(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  TEXTUREBARRIER\n");
    }
    ((void (*)(id, SEL))orig)(self, s);
}

static void tEnd(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    ((void (*)(id, SEL))orig)(self, s);

    std::shared_ptr<PassRecord> rec;
    {
        std::lock_guard<std::mutex> lk(gLock);
        auto it = gActiveEncoders.find((__bridge void *)self);
        if (it != gActiveEncoders.end()) {
            rec = it->second;
            gActiveEncoders.erase(it);
        }
        if (gCaptureActive) logf("  end\n");
    }
    if (!rec) return;

    if (!rec->color0) {
        rec->skipReason = "no_color0";
        return;
    }
    if (rec->storageMode == MTLStorageModeMemoryless) {
        rec->skipReason = "memoryless";
        return;
    }
    if (rec->bpp == 0) {
        rec->skipReason = "unsupported_format";
        return;
    }
    if (!rec->cb) {
        rec->skipReason = "no_cb";
        return;
    }

    rec->blitAttempted = true;
    id<MTLBuffer> buf = [rec->cb.device newBufferWithLength:rec->byteSize options:MTLResourceStorageModeShared];
    if (!buf) {
        rec->skipReason = "alloc_shared_buffer_failed";
        return;
    }
    std::memset(buf.contents, 0, rec->byteSize);

    gInInternalBlit = true;
    id<MTLBlitCommandEncoder> blit = [rec->cb blitCommandEncoder];
    if (blit) {
        [blit copyFromTexture:rec->color0
                  sourceSlice:rec->slice
                  sourceLevel:rec->level
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(rec->width, rec->height, 1)
                     toBuffer:buf
            destinationOffset:0
       destinationBytesPerRow:rec->rowBytes
     destinationBytesPerImage:rec->byteSize];
        [blit endEncoding];
        rec->readbackBuf = buf;
        rec->blitOk = true;
        std::lock_guard<std::mutex> lk(gLock);
        logf("  [sdfprobe] blitted pass %02u color0 %p (%lux%lu fmt %lu, %zuB) -> shared buf %p\n",
             rec->index, (__bridge void *)rec->color0,
             (unsigned long)rec->width, (unsigned long)rec->height,
             (unsigned long)rec->format, rec->byteSize, (__bridge void *)buf);
    } else {
        rec->skipReason = "blit_encoder_nil";
        std::lock_guard<std::mutex> lk(gLock);
        logf("  [sdfprobe] FAIL: blitCommandEncoder returned nil after pass %02u\n", rec->index);
    }
    gInInternalBlit = false;
}

static void ensureRenderEncoderSwizzled(Class ec) {
    if (!ec) return;
    if (gSwizzledRenderEncClasses.count(ec)) return;
    gSwizzledRenderEncClasses.insert(ec);
    logf("swizzling render encoder class: %s\n", class_getName(ec));
    swizzleMethod(ec, @selector(setRenderPipelineState:), (IMP)tSetPipe);
    swizzleMethod(ec, @selector(setFragmentTexture:atIndex:), (IMP)tSetFragTex);
    if (class_getInstanceMethod(ec, @selector(setFragmentTextures:withRange:)))
        swizzleMethod(ec, @selector(setFragmentTextures:withRange:), (IMP)tSetFragTexs);
    swizzleMethod(ec, @selector(setVertexBytes:length:atIndex:), (IMP)tVBytes);
    swizzleMethod(ec, @selector(setFragmentBytes:length:atIndex:), (IMP)tFBytes);
    swizzleMethod(ec, @selector(setVertexBuffer:offset:atIndex:), (IMP)tVBuf);
    swizzleMethod(ec, @selector(setFragmentBuffer:offset:atIndex:), (IMP)tFBuf);
    swizzleMethod(ec, @selector(setVertexBufferOffset:atIndex:), (IMP)tVBufOff);
    if (class_getInstanceMethod(ec, @selector(setFragmentBufferOffset:atIndex:)))
        swizzleMethod(ec, @selector(setFragmentBufferOffset:atIndex:), (IMP)tFBufOff);
    swizzleMethod(ec, @selector(drawPrimitives:vertexStart:vertexCount:), (IMP)tDraw);
    swizzleMethod(ec, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)tDrawInst);
    swizzleMethod(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:), (IMP)tDrawIdx);
    swizzleMethod(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:), (IMP)tDrawIdxInst);
    swizzleMethod(ec, @selector(memoryBarrierWithScope:afterStages:beforeStages:), (IMP)tBarrierScope);
    swizzleMethod(ec, @selector(memoryBarrierWithResources:count:afterStages:beforeStages:), (IMP)tBarrierRes);
    if (class_getInstanceMethod(ec, sel_registerName("textureBarrier")))
        swizzleMethod(ec, sel_registerName("textureBarrier"), (IMP)tTexBarrier);
    swizzleMethod(ec, @selector(endEncoding), (IMP)tEnd);
}

static id tRenderEnc(id self, SEL s, MTLRenderPassDescriptor *d) {
    IMP orig = findOrigImp(self, s);
    id enc = ((id (*)(id, SEL, id))orig)(self, s, d);
    if (!gCaptureActive || !enc) return enc;

    std::lock_guard<std::mutex> lk(gLock);
    ensureRenderEncoderSwizzled([enc class]);

    auto rec = std::make_shared<PassRecord>();
    rec->index = ++gPassCounter;
    rec->cb = (id<MTLCommandBuffer>)self;
    if (gSeenCBSet.insert((__bridge void *)self).second) {
        gSeenCBs.push_back((id<MTLCommandBuffer>)self);
    }
    MTLRenderPassColorAttachmentDescriptor *c0 = d.colorAttachments[0];
    id<MTLTexture> t = c0.texture;
    rec->color0 = t;
    rec->slice = c0.slice;
    rec->level = c0.level;
    if (t) {
        rec->width = std::max<NSUInteger>(1, t.width >> c0.level);
        rec->height = std::max<NSUInteger>(1, t.height >> c0.level);
        rec->format = t.pixelFormat;
        rec->usage = t.usage;
        rec->storageMode = t.storageMode;
        rec->hasIOSurface = (t.iosurface != nil);
        rec->bpp = formatInfo(rec->format).bpp;
        rec->rowBytes = rec->width * rec->bpp;
        rec->byteSize = rec->rowBytes * rec->height;
    }
    rec->loadAction = c0.loadAction;
    rec->storeAction = c0.storeAction;
    if (d.colorAttachments[1].texture) {
        rec->hasColor1 = true;
        rec->color1Format = d.colorAttachments[1].texture.pixelFormat;
    }

    logf("PASS %02u: cb %p color0 %p %lux%lu fmt %lu (%s) usage 0x%lx storage %lu load %lu store %lu iosurface %d | color1 %s (fmt %lu)\n",
         rec->index, (__bridge void *)self, (__bridge void *)t,
         (unsigned long)rec->width, (unsigned long)rec->height,
         (unsigned long)rec->format, formatInfo(rec->format).name,
         (unsigned long)rec->usage, (unsigned long)rec->storageMode,
         (unsigned long)rec->loadAction, (unsigned long)rec->storeAction,
         (int)rec->hasIOSurface, rec->hasColor1 ? "yes" : "no", (unsigned long)rec->color1Format);
    for (int i = 1; i < 4; ++i) {
        id<MTLTexture> ti = d.colorAttachments[i].texture;
        if (ti) {
            logf("   color%d %p %lux%lu fmt %lu load %lu store %lu storage %lu\n",
                 i, (__bridge void *)ti, (unsigned long)ti.width, (unsigned long)ti.height,
                 (unsigned long)ti.pixelFormat, (unsigned long)d.colorAttachments[i].loadAction,
                 (unsigned long)d.colorAttachments[i].storeAction, (unsigned long)ti.storageMode);
        }
    }

    gActiveEncoders[(__bridge void *)enc] = rec;
    gPasses.push_back(rec);
    return enc;
}

static void tCommit(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) {
        std::lock_guard<std::mutex> lk(gLock);
        if (gSeenCBSet.insert((__bridge void *)self).second) {
            gSeenCBs.push_back((id<MTLCommandBuffer>)self);
        }
        logf("COMMIT cb %p\n", (__bridge void *)self);
    }
    ((void (*)(id, SEL))orig)(self, s);
}

static id tCompute0(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) { std::lock_guard<std::mutex> lk(gLock); logf("COMPUTE ENCODER cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL))orig)(self, s);
}

static id tCompute1(id self, SEL s, NSUInteger arg) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) { std::lock_guard<std::mutex> lk(gLock); logf("COMPUTE ENCODER (dispatchType=%lu) cb %p\n", (unsigned long)arg, (__bridge void *)self); }
    return ((id (*)(id, SEL, NSUInteger))orig)(self, s, arg);
}

static id tComputeDesc(id self, SEL s, id arg) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive) { std::lock_guard<std::mutex> lk(gLock); logf("COMPUTE ENCODER (descriptor) cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL, id))orig)(self, s, arg);
}

static id tBlit0(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive && !gInInternalBlit) { std::lock_guard<std::mutex> lk(gLock); logf("APP BLIT ENCODER cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL))orig)(self, s);
}

static id tBlitDesc(id self, SEL s, id arg) {
    IMP orig = findOrigImp(self, s);
    if (gCaptureActive && !gInInternalBlit) { std::lock_guard<std::mutex> lk(gLock); logf("APP BLIT ENCODER (descriptor) cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL, id))orig)(self, s, arg);
}

static void installHooks(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    // Use a single clean render pass on a dedicated probe command buffer so we never trigger
    // "cannot begin another encoder" on strict drivers (unlike render_trace_host's empty probe).
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t = [device newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    Class dc = [device class];
    Class cc = [cb class];
    Class ec = [e class];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    logf("classes: device %s cb %s render_encoder %s\n",
         class_getName(dc), class_getName(cc), ec ? class_getName(ec) : "nil");

    auto swizzleCB = [](Class c) {
        if (!c) return;
        swizzleMethod(c, @selector(renderCommandEncoderWithDescriptor:), (IMP)tRenderEnc);
        swizzleMethod(c, @selector(commit), (IMP)tCommit);
        swizzleMethod(c, @selector(computeCommandEncoder), (IMP)tCompute0);
        if (class_getInstanceMethod(c, @selector(computeCommandEncoderWithDispatchType:)))
            swizzleMethod(c, @selector(computeCommandEncoderWithDispatchType:), (IMP)tCompute1);
        if (class_getInstanceMethod(c, @selector(computeCommandEncoderWithDescriptor:)))
            swizzleMethod(c, @selector(computeCommandEncoderWithDescriptor:), (IMP)tComputeDesc);
        swizzleMethod(c, @selector(blitCommandEncoder), (IMP)tBlit0);
        if (class_getInstanceMethod(c, @selector(blitCommandEncoderWithDescriptor:)))
            swizzleMethod(c, @selector(blitCommandEncoderWithDescriptor:), (IMP)tBlitDesc);
    };

    id<MTLCommandBuffer> cbUnret = [queue commandBufferWithUnretainedReferences];
    Class ccUnret = cbUnret ? [cbUnret class] : Nil;

    std::lock_guard<std::mutex> lk(gLock);
    swizzleCB(cc);
    if (ccUnret && ccUnret != cc) {
        logf("also swizzling unretained cb class: %s\n", class_getName(ccUnret));
        swizzleCB(ccUnret);
    }

    if (ec) ensureRenderEncoderSwizzled(ec);

    swizzleMethod(dc, @selector(newTextureWithDescriptor:), (IMP)tNewTex);
    swizzleMethod(dc, @selector(newTextureWithDescriptor:iosurface:plane:), (IMP)tNewSurfaceTex);
    swizzleMethod(dc, @selector(newRenderPipelineStateWithDescriptor:error:), (IMP)tNewPipe);
    swizzleMethod(dc, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), (IMP)tNewPipeRefl);
    swizzleMethod(dc, @selector(newRenderPipelineStateWithDescriptor:completionHandler:), (IMP)tNewPipeAsync);
    swizzleMethod(dc, @selector(newRenderPipelineStateWithDescriptor:options:completionHandler:), (IMP)tNewPipeAsyncRefl);
}

static int runDump(const std::string &outDir) {
    (void)clockAddScene;
    (void)clockExportSurface;

    NSString *outNS = [NSString stringWithUTF8String:outDir.c_str()];
    NSError *dirErr = nil;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:outNS
                                   withIntermediateDirectories:YES
                                                    attributes:nil
                                                         error:&dirErr]) {
        std::fprintf(stderr, "FAIL: cannot create %s: %s\n",
                     outDir.c_str(), dirErr.localizedDescription.UTF8String);
        return 1;
    }

    std::string stateLogPath = outDir + "/state.log";
    gStateLog = std::fopen(stateLogPath.c_str(), "w");
    if (!gStateLog) {
        std::fprintf(stderr, "FAIL: cannot open %s\n", stateLogPath.c_str());
        return 1;
    }

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        std::fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice returned nil\n");
        std::fclose(gStateLog);
        return 1;
    }
    id<MTLCommandQueue> q = [device newCommandQueue];
    if (!q) {
        std::fprintf(stderr, "FAIL: newCommandQueue returned nil\n");
        std::fclose(gStateLog);
        return 1;
    }

    logf("device: %s\n", device.name.UTF8String);
    for (int f = 1001; f <= 1010; ++f)
        logf("family Apple%d: %d\n", f - 1000, (int)[device supportsFamily:(MTLGPUFamily)f]);
    logf("family Mac2: %d Common3: %d Metal3: %d\n",
         (int)[device supportsFamily:MTLGPUFamilyMac2],
         (int)[device supportsFamily:MTLGPUFamilyCommon3],
         (int)[device supportsFamily:MTLGPUFamilyMetal3]);
    logf("rasterOrderGroups %d readWrite tier %lu argbuf tier %lu\n",
         (int)device.rasterOrderGroupsSupported,
         (unsigned long)device.readWriteTextureSupport,
         (unsigned long)device.argumentBuffersSupport);

    installHooks(device, q);

    for (NSString *name in @[@"CASDFGenerator", @"CASDFGeneratorRequest"]) {
        if (NSClassFromString(name) == Nil) {
            std::fprintf(stderr, "FAIL: required class %s unavailable\n", name.UTF8String);
            std::fclose(gStateLog);
            return 1;
        }
    }

    NSArray *allEffects = clockEffects(@"all");
    id request = [NSClassFromString(@"CASDFGeneratorRequest") requestForEffects:allEffects];
    clockRequire(request != nil, "SDF generator request unavailable");
    [request setValue:@YES forKey:@"includeGradient"];
    [request setValue:@0 forKey:@"padding"];
    double zero = [[request valueForKey:@"zeroValueDistance"] doubleValue];
    double one = [[request valueForKey:@"oneValueDistance"] doubleValue];
    clockRequire(std::isfinite(zero) && std::isfinite(one) && zero != one, "invalid SDF decode range");

    CGImageRef glyph = clockGlyphImage();
    clockRequire(clockWriteImage(glyph, [outNS stringByAppendingPathComponent:@"glyph.png"]), "export glyph.png");

    gCaptureActive = true;
    id generator = [NSClassFromString(@"CASDFGenerator") new];
    CGImageRef field = [generator generateSDFWithRequest:request forImage:glyph];
    gCaptureActive = false;

    // Wait for every command buffer we intercepted to finish before reading back shared buffers.
    std::vector<id<MTLCommandBuffer>> cbs;
    {
        std::lock_guard<std::mutex> lk(gLock);
        cbs = gSeenCBs;
    }
    for (id<MTLCommandBuffer> cb : cbs) {
        if (cb.status >= MTLCommandBufferStatusCommitted && cb.status < MTLCommandBufferStatusCompleted) {
            [cb waitUntilCompleted];
        }
        logf("CB_DONE cb %p status %lu error %s\n",
             (__bridge void *)cb, (unsigned long)cb.status,
             cb.error ? cb.error.localizedDescription.UTF8String : "none");
    }

    clockRequire(field != nullptr, "CASDFGenerator returned nil field");

    // Write field.raw and field.txt
    CFDataRef fieldData = CGDataProviderCopyData(CGImageGetDataProvider(field));
    clockRequire(fieldData != nullptr, "CGDataProviderCopyData failed");
    const uint8_t *fieldPtr = CFDataGetBytePtr(fieldData);
    const size_t fieldLen = (size_t)CFDataGetLength(fieldData);
    const size_t fw = CGImageGetWidth(field), fh = CGImageGetHeight(field);
    std::string fieldPath = outDir + "/field.raw";
    {
        std::ofstream f(fieldPath, std::ios::binary);
        f.write((const char *)fieldPtr, (std::streamsize)fieldLen);
        clockRequire(f.good(), "write field.raw");
    }
    NSString *fieldMeta = [NSString stringWithFormat:
        @"width=%zu\nheight=%zu\nbpc=%zu\nbpp=%zu\nrow=%zu\nbitmap=%u\nzero=%.17g\none=%.17g\n",
        fw, fh, CGImageGetBitsPerComponent(field), CGImageGetBitsPerPixel(field),
        CGImageGetBytesPerRow(field), (unsigned)CGImageGetBitmapInfo(field), zero, one];
    clockRequire([fieldMeta writeToFile:[outNS stringByAppendingPathComponent:@"field.txt"]
                             atomically:YES encoding:NSUTF8StringEncoding error:nil], "write field.txt");

    // Write passes.txt + passNN.raw + print summary lines
    std::string passesTxtPath = outDir + "/passes.txt";
    std::ofstream ptxt(passesTxtPath);
    clockRequire(ptxt.good(), "open passes.txt");

    std::string devHeader = std::string("# device=") + device.name.UTF8String +
                            " passes=" + std::to_string(gPasses.size()) +
                            " draws=" + std::to_string(gTotalDraws) +
                            " barriers=" + std::to_string(gTotalBarriers) +
                            " usage_widened=" + (gUsageWidened ? "yes" : "no");
    ptxt << devHeader << "\n";
    std::printf("%s\n", devHeader.c_str());

    for (const auto &rec : gPasses) {
        char fname[32];
        std::snprintf(fname, sizeof(fname), "pass%02u.raw", rec->index);
        std::string rawPath = outDir + "/" + fname;

        std::string pipeStr = "-";
        if (!rec->pipelines.empty()) {
            pipeStr.clear();
            for (size_t i = 0; i < rec->pipelines.size(); ++i) {
                if (i) pipeStr += ",";
                pipeStr += rec->pipelines[i];
            }
        }

        size_t totalPx = rec->width * rec->height;
        size_t nonZeroPx = 0;
        std::string first4 = "-";
        std::string hash = "-";

        if (rec->blitOk && rec->readbackBuf && rec->readbackBuf.contents) {
            const uint8_t *bytes = (const uint8_t *)rec->readbackBuf.contents;
            {
                std::ofstream rf(rawPath, std::ios::binary);
                rf.write((const char *)bytes, (std::streamsize)rec->byteSize);
                clockRequire(rf.good(), "write passNN.raw");
            }
            for (size_t p = 0; p < totalPx; ++p) {
                if (pixelNonZero(bytes + p * rec->bpp, rec->format, rec->bpp)) ++nonZeroPx;
            }
            std::ostringstream f4;
            size_t show = std::min<size_t>(4, totalPx);
            for (size_t p = 0; p < show; ++p) {
                if (p) f4 << ";";
                f4 << formatPixel(bytes + p * rec->bpp, rec->format, rec->bpp);
            }
            first4 = f4.str();
            hash = sha256Hex(bytes, rec->byteSize);
        }

        std::ostringstream line;
        line << "pass=" << std::setw(2) << std::setfill('0') << rec->index
             << " file=" << fname
             << " fmt=" << rec->format << "(" << formatInfo(rec->format).name << ")"
             << " size=" << rec->width << "x" << rec->height
             << " usage=0x" << std::hex << rec->usage << std::dec
             << " storage=" << rec->storageMode
             << " c1=" << (rec->hasColor1 ? std::to_string(rec->color1Format) : "none")
             << " draws=" << rec->draws
             << " pipe=" << pipeStr
             << " nonzero=" << nonZeroPx << "/" << totalPx
             << " first4=" << first4
             << " sha256=" << hash;
        if (!rec->blitOk) line << " skip=" << rec->skipReason;

        std::string s = line.str();
        ptxt << s << "\n";
        std::printf("%s\n", s.c_str());
    }

    // Field summary line: detect RGBA8 (70) vs BGRA8 (80) from CGImage bitmapInfo
    const CGBitmapInfo bi = CGImageGetBitmapInfo(field);
    const bool isBGRA = ((bi & kCGBitmapByteOrderMask) == kCGBitmapByteOrder32Little) &&
                        ((bi & kCGBitmapAlphaInfoMask) == kCGImageAlphaPremultipliedFirst ||
                         (bi & kCGBitmapAlphaInfoMask) == kCGImageAlphaFirst ||
                         (bi & kCGBitmapAlphaInfoMask) == kCGImageAlphaNoneSkipFirst);
    const NSUInteger fieldFmt = isBGRA ? 80 : 70;
    size_t fieldPx = fw * fh;
    size_t fieldNZ = 0;
    std::ostringstream fieldF4;
    if (fieldLen >= fieldPx * 4) {
        for (size_t p = 0; p < fieldPx; ++p) {
            if (pixelNonZero(fieldPtr + p * 4, fieldFmt, 4)) ++fieldNZ;
        }
        for (size_t p = 0; p < std::min<size_t>(4, fieldPx); ++p) {
            if (p) fieldF4 << ";";
            fieldF4 << formatPixel(fieldPtr + p * 4, fieldFmt, 4);
        }
    }
    std::ostringstream fline;
    fline << "pass=field file=field.raw fmt=" << fieldFmt << "(" << formatInfo(fieldFmt).name << ")"
          << " size=" << fw << "x" << fh
          << " usage=0x0 storage=0 c1=none draws=0 pipe=CASDFGenerator"
          << " nonzero=" << fieldNZ << "/" << fieldPx
          << " first4=" << (fieldF4.str().empty() ? "-" : fieldF4.str())
          << " sha256=" << sha256Hex(fieldPtr, fieldLen);
    ptxt << fline.str() << "\n";
    std::printf("%s\n", fline.str().c_str());

    ptxt.flush();
    CFRelease(fieldData);
    CGImageRelease(glyph);

    logf("SUMMARY passes=%zu draws=%u barriers=%u usage_widened=%d\n",
         gPasses.size(), gTotalDraws, gTotalBarriers, (int)gUsageWidened);
    std::fclose(gStateLog);
    gStateLog = nullptr;
    return 0;
}

// --- Compare mode ---

struct ManifestEntry {
    std::string passId;
    std::string file;
    NSUInteger fmt = 0;
    size_t width = 0;
    size_t height = 0;
    std::string pipe;
    std::string sha256;
};

static bool parseManifest(const std::string &dir, std::vector<ManifestEntry> &entries) {
    std::ifstream in(dir + "/passes.txt");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        ManifestEntry e;
        std::istringstream iss(line);
        std::string tok;
        while (iss >> tok) {
            auto eq = tok.find('=');
            if (eq == std::string::npos) continue;
            std::string k = tok.substr(0, eq);
            std::string v = tok.substr(eq + 1);
            if (k == "pass") e.passId = v;
            else if (k == "file") e.file = v;
            else if (k == "fmt") e.fmt = (NSUInteger)std::strtoul(v.c_str(), nullptr, 10);
            else if (k == "size") {
                auto x = v.find('x');
                if (x != std::string::npos) {
                    e.width = (size_t)std::strtoull(v.substr(0, x).c_str(), nullptr, 10);
                    e.height = (size_t)std::strtoull(v.substr(x + 1).c_str(), nullptr, 10);
                }
            } else if (k == "pipe") e.pipe = v;
            else if (k == "sha256") e.sha256 = v;
        }
        if (!e.passId.empty() && !e.file.empty()) entries.push_back(e);
    }
    return !entries.empty();
}

static bool readFileBytes(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    auto sz = in.tellg();
    if (sz < 0) return false;
    out.resize((size_t)sz);
    in.seekg(0);
    return (bool)in.read((char *)out.data(), sz);
}

static int runCompare(const std::string &dirA, const std::string &dirB, float tol115) {
    std::vector<ManifestEntry> entA, entB;
    if (!parseManifest(dirA, entA)) {
        std::fprintf(stderr, "FAIL: cannot parse %s/passes.txt\n", dirA.c_str());
        return 2;
    }
    if (!parseManifest(dirB, entB)) {
        std::fprintf(stderr, "FAIL: cannot parse %s/passes.txt\n", dirB.c_str());
        return 2;
    }

    std::map<std::string, ManifestEntry> mapA, mapB;
    std::vector<std::string> order;
    for (const auto &e : entA) {
        mapA[e.passId] = e;
        if (e.passId != "field") order.push_back(e.passId);
    }
    for (const auto &e : entB) {
        mapB[e.passId] = e;
        if (e.passId != "field" && !mapA.count(e.passId)) order.push_back(e.passId);
    }
    std::sort(order.begin(), order.end());
    if (mapA.count("field") || mapB.count("field")) order.push_back("field");

    bool anyDiff = false;
    std::printf("COMPARE A=%s B=%s tol115=%.6g\n", dirA.c_str(), dirB.c_str(), tol115);

    for (const auto &id : order) {
        auto itA = mapA.find(id);
        auto itB = mapB.find(id);
        if (itA == mapA.end() || itB == mapB.end()) {
            anyDiff = true;
            const auto &present = (itA != mapA.end()) ? itA->second : itB->second;
            std::printf("pass=%-5s MISSING in %s (present in %s: fmt=%lu %zux%zu pipe=%s)\n",
                        id.c_str(),
                        (itA == mapA.end()) ? "A" : "B",
                        (itA == mapA.end()) ? "B" : "A",
                        (unsigned long)present.fmt, present.width, present.height, present.pipe.c_str());
            continue;
        }
        const auto &a = itA->second;
        const auto &b = itB->second;
        if (a.fmt != b.fmt || a.width != b.width || a.height != b.height) {
            anyDiff = true;
            std::printf("pass=%-5s SHAPE_MISMATCH A=(fmt=%lu %zux%zu pipe=%s) B=(fmt=%lu %zux%zu pipe=%s)\n",
                        id.c_str(),
                        (unsigned long)a.fmt, a.width, a.height, a.pipe.c_str(),
                        (unsigned long)b.fmt, b.width, b.height, b.pipe.c_str());
            continue;
        }
        std::vector<uint8_t> bytesA, bytesB;
        bool okA = readFileBytes(dirA + "/" + a.file, bytesA);
        bool okB = readFileBytes(dirB + "/" + b.file, bytesB);
        if (!okA || !okB) {
            anyDiff = true;
            std::printf("pass=%-5s READ_ERROR okA=%d okB=%d\n", id.c_str(), (int)okA, (int)okB);
            continue;
        }
        size_t bpp = formatInfo(a.fmt).bpp;
        size_t expected = a.width * a.height * bpp;
        if (bpp == 0 || bytesA.size() != expected || bytesB.size() != expected) {
            anyDiff = true;
            std::printf("pass=%-5s SIZE_ERROR bpp=%zu lenA=%zu lenB=%zu expected=%zu\n",
                        id.c_str(), bpp, bytesA.size(), bytesB.size(), expected);
            continue;
        }

        const size_t totalPx = a.width * a.height;
        size_t diffPx = 0;
        size_t firstIdx = SIZE_MAX;
        double maxAbs = 0.0;
        bool bitwiseEq = (bytesA == bytesB);

        if (a.fmt == 63) {
            // RG16Uint: exact uint16 comparison
            for (size_t p = 0; p < totalPx; ++p) {
                uint16_t va[2], vb[2];
                std::memcpy(va, bytesA.data() + p * 4, 4);
                std::memcpy(vb, bytesB.data() + p * 4, 4);
                if (va[0] != vb[0] || va[1] != vb[1]) {
                    if (firstIdx == SIZE_MAX) firstIdx = p;
                    ++diffPx;
                    double d0 = std::abs((int)va[0] - (int)vb[0]);
                    double d1 = std::abs((int)va[1] - (int)vb[1]);
                    maxAbs = std::max(maxAbs, std::max(d0, d1));
                }
            }
        } else if (a.fmt == 80 || a.fmt == 81 || a.fmt == 70 || a.fmt == 71) {
            // 8-bit 4-channel: exact comparison (plus track maxAbs)
            for (size_t p = 0; p < totalPx; ++p) {
                const uint8_t *pa = bytesA.data() + p * 4;
                const uint8_t *pb = bytesB.data() + p * 4;
                int md = 0;
                for (int c = 0; c < 4; ++c) md = std::max(md, std::abs((int)pa[c] - (int)pb[c]));
                if (md > 0) {
                    if (firstIdx == SIZE_MAX) firstIdx = p;
                    ++diffPx;
                    maxAbs = std::max(maxAbs, (double)md);
                }
            }
        } else if (a.fmt == 115) {
            // RGBA16Float: compare each channel within tolerance tol115 (handling NaN/Inf)
            for (size_t p = 0; p < totalPx; ++p) {
                uint16_t ha[4], hb[4];
                std::memcpy(ha, bytesA.data() + p * 8, 8);
                std::memcpy(hb, bytesB.data() + p * 8, 8);
                bool bad = false;
                for (int c = 0; c < 4; ++c) {
                    float fa = fp16ToFloat(ha[c]);
                    float fb = fp16ToFloat(hb[c]);
                    if (std::isnan(fa) || std::isnan(fb)) {
                        if (!(std::isnan(fa) && std::isnan(fb))) bad = true;
                    } else if (std::isinf(fa) || std::isinf(fb)) {
                        if (fa != fb) bad = true;
                    } else {
                        double d = std::fabs((double)fa - (double)fb);
                        maxAbs = std::max(maxAbs, d);
                        if (d > (double)tol115) bad = true;
                    }
                }
                if (bad) {
                    if (firstIdx == SIZE_MAX) firstIdx = p;
                    ++diffPx;
                }
            }
        } else {
            for (size_t p = 0; p < totalPx; ++p) {
                if (std::memcmp(bytesA.data() + p * bpp, bytesB.data() + p * bpp, bpp) != 0) {
                    if (firstIdx == SIZE_MAX) firstIdx = p;
                    ++diffPx;
                }
            }
        }

        if (diffPx == 0) {
            std::printf("pass=%-5s EQUAL fmt=%lu(%s) size=%zux%zu pipe=%s bitwise=%s max_delta=%.6g\n",
                        id.c_str(), (unsigned long)a.fmt, formatInfo(a.fmt).name,
                        a.width, a.height, a.pipe.c_str(),
                        bitwiseEq ? "yes" : "no", maxAbs);
        } else {
            anyDiff = true;
            size_t fx = firstIdx % a.width;
            size_t fy = firstIdx / a.width;
            std::string pa = formatPixel(bytesA.data() + firstIdx * bpp, a.fmt, bpp);
            std::string pb = formatPixel(bytesB.data() + firstIdx * bpp, a.fmt, bpp);
            std::printf("pass=%-5s DIFF  fmt=%lu(%s) size=%zux%zu pipe=%s diff_pixels=%zu/%zu max_delta=%.6g first=(%zu,%zu) A=%s B=%s\n",
                        id.c_str(), (unsigned long)a.fmt, formatInfo(a.fmt).name,
                        a.width, a.height, a.pipe.c_str(),
                        diffPx, totalPx, maxAbs, fx, fy, pa.c_str(), pb.c_str());
        }
    }
    return anyDiff ? 1 : 0;
}

static void usage() {
    std::fprintf(stderr,
        "usage:\n"
        "  sdfprobe OUTDIR\n"
        "  sdfprobe --dump OUTDIR\n"
        "  sdfprobe --compare A B [--tol FLOAT]\n");
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        try {
            if (argc >= 4 && std::strcmp(argv[1], "--compare") == 0) {
                float tol = 1e-2f;
                if (argc == 6 && std::strcmp(argv[4], "--tol") == 0) {
                    tol = std::strtof(argv[5], nullptr);
                } else if (argc != 4) {
                    usage();
                    return 2;
                }
                return runCompare(argv[2], argv[3], tol);
            }
            if (argc == 3 && std::strcmp(argv[1], "--dump") == 0) {
                return runDump(argv[2]);
            }
            if (argc == 2 && argv[1][0] != '-') {
                return runDump(argv[1]);
            }
            usage();
            return 2;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "FAIL: %s\n", e.what());
            return 1;
        }
    }
}
