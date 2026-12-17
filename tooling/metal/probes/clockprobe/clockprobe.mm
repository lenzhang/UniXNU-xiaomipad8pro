/* SPDX-License-Identifier: MIT */
// clockprobe: standalone arm64 per-pass color0 dump & comparison tool for the macOS 27.3
// Liquid Glass login clock consumer chain.
//
// Builds the real loginwindow clock consumer stack headless via offscreen CARenderer on the
// system Metal device:
//   - Deterministic 960x540 twilight sunset/horizon/water backdrop photo
//   - Large rounded bold "12:00" glyph image (SFNSRounded weight 700, 210 pt) -> CASDFGenerator
//     (720x280 RGBA8 distance+gradient field, waited explicitly to completion)
//   - Sub-rect CABackdropLayer (120, 170, 720, 280) with CAFilter("glassBackground") consuming
//     sublayer CASDFLayer(CASDFOutputEffect) -> CASDFElementLayer(mode="contents", contents=field)
//   - Additive specular rim CASDFLayer(CASDFKeyFillHighlightEffect, compositingFilter="plusL")
//
// Hooks Metal device/commandBuffer/renderEncoder via ObjC swizzling, blits color0 of EVERY
// CARenderer render pass (plus the glassBackground fragTex[3] backdrop mip pyramid and
// fragTex[4] decoded SDF surface) to shared readback buffers on the same command buffer,
// writes passNN.raw (+ passNN.png for 8-bit color), glass_fN_src_mipM.raw, glass_fN_sdf.raw,
// final.raw, final.png, field.raw, passes.txt, state.log, and supports `--compare A B`.
//
// Usage:
//   clockprobe OUTDIR
//   clockprobe --dump OUTDIR [--frames N]
//   clockprobe --compare A B [--tol FLOAT]

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CommonCrypto/CommonDigest.h>
#import <dlfcn.h>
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
    case 1:   return {"A8Unorm", 1};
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
    if (fmt == 65 && bpp == 4) {
        uint16_t h[2];
        std::memcpy(h, px, 4);
        return ((h[0] & 0x7fffu) | (h[1] & 0x7fffu)) != 0;
    }
    if (fmt == 25 && bpp == 2) {
        uint16_t h;
        std::memcpy(&h, px, 2);
        return (h & 0x7fffu) != 0;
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
    if (fmt == 65 && bpp == 4) {
        uint16_t h[2];
        std::memcpy(h, px, 4);
        std::snprintf(buf, sizeof(buf), "(%.5g,%.5g)", fp16ToFloat(h[0]), fp16ToFloat(h[1]));
        return buf;
    }
    if (fmt == 25 && bpp == 2) {
        uint16_t h;
        std::memcpy(&h, px, 2);
        std::snprintf(buf, sizeof(buf), "(%.5g)", fp16ToFloat(h));
        return buf;
    }
    if ((fmt == 80 || fmt == 81 || fmt == 70 || fmt == 71) && bpp == 4) {
        std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);
        return buf;
    }
    if ((fmt == 1 || fmt == 10) && bpp == 1) {
        std::snprintf(buf, sizeof(buf), "(%u)", px[0]);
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

static bool writeRawAsPNG(const uint8_t *data, size_t w, size_t h, NSUInteger fmt,
                          bool flipY, const std::string &path) {
    if (w == 0 || h == 0) return false;
    CGBitmapInfo info = 0;
    if (fmt == 80 || fmt == 81) {
        info = kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst;
    } else if (fmt == 70 || fmt == 71) {
        info = kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast;
    } else {
        return false;
    }
    std::vector<uint8_t> tmp(w * h * 4);
    for (size_t y = 0; y < h; ++y) {
        size_t sy = flipY ? (h - 1 - y) : y;
        std::memcpy(tmp.data() + y * w * 4, data + sy * w * 4, w * 4);
    }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(tmp.data(), w, h, 8, w * 4, cs, info);
    CGColorSpaceRelease(cs);
    if (!c) return false;
    CGImageRef img = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    if (!img) return false;
    bool ok = clockWriteImage(img, [NSString stringWithUTF8String:path.c_str()]);
    CGImageRelease(img);
    return ok;
}

struct ExtraReadback {
    std::string filename;
    id<MTLTexture> tex = nil;
    id<MTLBuffer> buf = nil;
    NSUInteger level = 0;
    NSUInteger width = 0;
    NSUInteger height = 0;
    NSUInteger format = 0;
    size_t bpp = 0;
    size_t rowBytes = 0;
    size_t byteSize = 0;
    bool blitOk = false;
};

struct PassRecord {
    unsigned index = 0;
    int frameIndex = -1;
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
    bool sawGlassBg = false;
    id<MTLTexture> glassSrcTex = nil;
    id<MTLTexture> glassSdfTex = nil;
    std::vector<ExtraReadback> extras;
    std::string skipReason;
    bool blitAttempted = false;
    bool blitOk = false;
};

static std::mutex gLock;
static FILE *gStateLog = nullptr;
static bool gTrackCBs = false;
static bool gCapturePasses = false;
static int gCurrentFrame = -1;
static thread_local bool gInInternalBlit = false;

static unsigned gPassCounter = 0;
static unsigned gTotalDraws = 0;
static unsigned gTotalBarriers = 0;
static unsigned gTotalComputes = 0;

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
    if (!m) return false;
    auto key = std::make_pair(cls, sel);
    if (gOrigImps.count(key)) return true;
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
    MTLRenderPipelineColorAttachmentDescriptor *a0 = d.colorAttachments[0];
    NSString *n = [NSString stringWithFormat:@"%@/%@", funcName(d.vertexFunction), funcName(d.fragmentFunction)];
    NSString *full = [NSString stringWithFormat:@"%@ c0fmt=%lu blend=%d op=(%lu,%lu) f=(%lu,%lu,%lu,%lu) mask=0x%lx c1fmt=%lu",
                      n, (unsigned long)a0.pixelFormat, (int)a0.blendingEnabled,
                      (unsigned long)a0.rgbBlendOperation, (unsigned long)a0.alphaBlendOperation,
                      (unsigned long)a0.sourceRGBBlendFactor, (unsigned long)a0.destinationRGBBlendFactor,
                      (unsigned long)a0.sourceAlphaBlendFactor, (unsigned long)a0.destinationAlphaBlendFactor,
                      (unsigned long)a0.writeMask,
                      (unsigned long)d.colorAttachments[1].pixelFormat];
    std::lock_guard<std::mutex> lk(gLock);
    gPipelineNames[(__bridge void *)p] = n.UTF8String;
    if (gCapturePasses) logf("  [pipe-created] %s\n", full.UTF8String);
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
    id<MTLTexture> t = ((id (*)(id, SEL, id))orig)(self, s, desc);
    if (gCapturePasses && desc) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("TEXTURE %lux%lu fmt %lu (%s) usage 0x%lx storage %lu mip %lu -> %p\n",
             (unsigned long)desc.width, (unsigned long)desc.height,
             (unsigned long)desc.pixelFormat, formatInfo(desc.pixelFormat).name,
             (unsigned long)desc.usage, (unsigned long)desc.storageMode,
             (unsigned long)desc.mipmapLevelCount, (__bridge void *)t);
    }
    return t;
}

static id tNewSurfaceTex(id self, SEL s, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane) {
    IMP orig = findOrigImp(self, s);
    id<MTLTexture> t = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger))orig)(self, s, desc, surface, plane);
    if (gCapturePasses && desc) {
        const uint32_t code = surface ? IOSurfaceGetPixelFormat(surface) : 0;
        const char name[5] = {(char)(code >> 24), (char)(code >> 16), (char)(code >> 8), (char)code, 0};
        std::lock_guard<std::mutex> lk(gLock);
        logf("SURFACE TEXTURE %lux%lu fmt %lu (%s) usage 0x%lx storage %lu plane %lu over '%s' %zux%zu bpr=%zu -> %p\n",
             (unsigned long)desc.width, (unsigned long)desc.height,
             (unsigned long)desc.pixelFormat, formatInfo(desc.pixelFormat).name,
             (unsigned long)desc.usage, (unsigned long)desc.storageMode, (unsigned long)plane,
             name, surface ? IOSurfaceGetWidth(surface) : 0, surface ? IOSurfaceGetHeight(surface) : 0,
             surface ? IOSurfaceGetBytesPerRow(surface) : 0,
             (__bridge void *)t);
    }
    return t;
}

static void dumpBufWords(const char *what, const void *p, size_t n, NSUInteger idx) {
    if (!p || !n) return;
    const size_t count = std::min<size_t>(n / 4, 60);
    const float *f = (const float *)p;
    const uint32_t *u = (const uint32_t *)p;
    logf("    %s[%lu] %zuB f:", what, (unsigned long)idx, n);
    for (size_t k = 0; k < count; ++k) logf(" %.4g", f[k]);
    logf(" | u32:");
    for (size_t k = 0; k < std::min<size_t>(count, 16); ++k) logf(" 0x%08x", u[k]);
    logf("\n");
}

static void recordFragTexOnPass(id enc, id<MTLTexture> t, NSUInteger idx) {
    auto eit = gActiveEncoders.find((__bridge void *)enc);
    if (eit == gActiveEncoders.end() || !t) return;
    auto &rec = eit->second;
    if (rec->sawGlassBg) {
        if (idx == 3 && !rec->glassSrcTex) rec->glassSrcTex = t;
        if (idx == 4 && !rec->glassSdfTex) rec->glassSdfTex = t;
    }
}

static void tSetPipe(id self, SEL s, id p) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        std::string name = "-";
        auto pit = gPipelineNames.find((__bridge void *)p);
        if (pit != gPipelineNames.end()) name = pit->second;
        auto eit = gActiveEncoders.find((__bridge void *)self);
        if (eit != gActiveEncoders.end()) {
            auto &pipes = eit->second->pipelines;
            if (std::find(pipes.begin(), pipes.end(), name) == pipes.end())
                pipes.push_back(name);
            if (name.find("glass_background") != std::string::npos)
                eit->second->sawGlassBg = true;
        }
        logf("  pipeline %s\n", name.c_str());
    }
    ((void (*)(id, SEL, id))orig)(self, s, p);
}

static void tSetViewport(id self, SEL s, MTLViewport vp) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("  viewport %.1f,%.1f %.1fx%.1f z=[%.2f,%.2f]\n",
             vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar);
    }
    ((void (*)(id, SEL, MTLViewport))orig)(self, s, vp);
}

static void tSetScissor(id self, SEL s, MTLScissorRect sc) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        logf("  scissor %lu,%lu %lux%lu\n",
             (unsigned long)sc.x, (unsigned long)sc.y,
             (unsigned long)sc.width, (unsigned long)sc.height);
    }
    ((void (*)(id, SEL, MTLScissorRect))orig)(self, s, sc);
}

static void tSetFragTex(id self, SEL s, id<MTLTexture> t, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        if (t) {
            logf("  fragTex[%lu] %p %lux%lu fmt %lu (%s) mip %lu usage 0x%lx storage %lu%s\n",
                 (unsigned long)i, (__bridge void *)t,
                 (unsigned long)t.width, (unsigned long)t.height,
                 (unsigned long)t.pixelFormat, formatInfo(t.pixelFormat).name,
                 (unsigned long)t.mipmapLevelCount,
                 (unsigned long)t.usage, (unsigned long)t.storageMode,
                 t.iosurface ? " iosurface" : "");
            recordFragTexOnPass(self, t, i);
        }
    }
    ((void (*)(id, SEL, id, NSUInteger))orig)(self, s, t, i);
}

static void tSetFragTexs(id self, SEL s, const id<MTLTexture> *ts, NSRange range) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses && ts) {
        std::lock_guard<std::mutex> lk(gLock);
        for (NSUInteger k = 0; k < range.length; ++k) {
            id<MTLTexture> t = ts[k];
            if (!t) continue;
            NSUInteger idx = range.location + k;
            logf("  fragTex[%lu] %p %lux%lu fmt %lu (%s) mip %lu usage 0x%lx storage %lu%s\n",
                 (unsigned long)idx, (__bridge void *)t,
                 (unsigned long)t.width, (unsigned long)t.height,
                 (unsigned long)t.pixelFormat, formatInfo(t.pixelFormat).name,
                 (unsigned long)t.mipmapLevelCount,
                 (unsigned long)t.usage, (unsigned long)t.storageMode,
                 t.iosurface ? " iosurface" : "");
            recordFragTexOnPass(self, t, idx);
        }
    }
    ((void (*)(id, SEL, const id<MTLTexture> *, NSRange))orig)(self, s, ts, range);
}

static void tVBytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); dumpBufWords("vbytes", p, n, i); }
    ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))orig)(self, s, p, n, i);
}

static void tFBytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); dumpBufWords("fbytes", p, n, i); }
    ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))orig)(self, s, p, n, i);
}

static void tVBuf(id self, SEL s, id<MTLBuffer> b, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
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
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        if (b && b.storageMode != MTLStorageModePrivate && b.contents && o < b.length)
            dumpBufWords("fbuf", (const uint8_t *)b.contents + o, std::min<size_t>(240, b.length - o), i);
        else
            logf("    fbuf[%lu] %p +%lu\n", (unsigned long)i, (__bridge void *)b, (unsigned long)o);
    }
    ((void (*)(id, SEL, id, NSUInteger, NSUInteger))orig)(self, s, b, o, i);
}

static void tVBufOff(id self, SEL s, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); logf("    vbufoffset[%lu] %lu\n", (unsigned long)i, (unsigned long)o); }
    ((void (*)(id, SEL, NSUInteger, NSUInteger))orig)(self, s, o, i);
}

static void tFBufOff(id self, SEL s, NSUInteger o, NSUInteger i) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); logf("    fbufoffset[%lu] %lu\n", (unsigned long)i, (unsigned long)o); }
    ((void (*)(id, SEL, NSUInteger, NSUInteger))orig)(self, s, o, i);
}

static void noteDraw(id enc, const char *kind, NSUInteger prim, NSUInteger count, NSUInteger inst) {
    if (!gCapturePasses) return;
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
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  BARRIER scope 0x%lx after 0x%lx before 0x%lx\n", (unsigned long)scope, (unsigned long)after, (unsigned long)before);
    }
    ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, scope, after, before);
}

static void tBarrierRes(id self, SEL s, const id *r, NSUInteger n, NSUInteger after, NSUInteger before) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  BARRIER resources %lu after 0x%lx before 0x%lx\n", (unsigned long)n, (unsigned long)after, (unsigned long)before);
    }
    ((void (*)(id, SEL, const id *, NSUInteger, NSUInteger, NSUInteger))orig)(self, s, r, n, after, before);
}

static void tTexBarrier(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) {
        std::lock_guard<std::mutex> lk(gLock);
        ++gTotalBarriers;
        logf("  TEXTUREBARRIER\n");
    }
    ((void (*)(id, SEL))orig)(self, s);
}

static void encodeExtraBlit(id<MTLBlitCommandEncoder> blit, id<MTLDevice> dev,
                            id<MTLTexture> tex, NSUInteger level, const std::string &name,
                            std::vector<ExtraReadback> &out) {
    if (!tex || tex.storageMode == MTLStorageModeMemoryless || level >= tex.mipmapLevelCount) return;
    FormatInfo fi = formatInfo(tex.pixelFormat);
    if (fi.bpp == 0) return;
    NSUInteger w = std::max<NSUInteger>(1, tex.width >> level);
    NSUInteger h = std::max<NSUInteger>(1, tex.height >> level);
    size_t rowBytes = w * fi.bpp;
    size_t byteSize = rowBytes * h;
    id<MTLBuffer> buf = [dev newBufferWithLength:byteSize options:MTLResourceStorageModeShared];
    if (!buf) return;
    std::memset(buf.contents, 0, byteSize);
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:level
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:buf
        destinationOffset:0
   destinationBytesPerRow:rowBytes
 destinationBytesPerImage:byteSize];
    ExtraReadback er;
    er.filename = name;
    er.tex = tex;
    er.buf = buf;
    er.level = level;
    er.width = w;
    er.height = h;
    er.format = tex.pixelFormat;
    er.bpp = fi.bpp;
    er.rowBytes = rowBytes;
    er.byteSize = byteSize;
    er.blitOk = true;
    out.push_back(std::move(er));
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
        if (gCapturePasses) logf("  end\n");
    }
    if (!rec) return;

    if (!rec->color0) { rec->skipReason = "no_color0"; return; }
    if (rec->storageMode == MTLStorageModeMemoryless) { rec->skipReason = "memoryless"; return; }
    if (rec->bpp == 0) { rec->skipReason = "unsupported_format"; return; }
    if (!rec->cb) { rec->skipReason = "no_cb"; return; }

    rec->blitAttempted = true;
    id<MTLBuffer> buf = [rec->cb.device newBufferWithLength:rec->byteSize options:MTLResourceStorageModeShared];
    if (!buf) { rec->skipReason = "alloc_shared_buffer_failed"; return; }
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
        rec->readbackBuf = buf;
        rec->blitOk = true;

        // Also capture the exact glassBackground inputs (fragTex[3] backdrop mips + fragTex[4] SDF).
        if (rec->sawGlassBg) {
            if (rec->glassSrcTex) {
                NSUInteger mips = rec->glassSrcTex.mipmapLevelCount;
                for (NSUInteger m = 0; m < mips; ++m) {
                    char fname[64];
                    std::snprintf(fname, sizeof(fname), "glass_f%d_src_mip%lu.raw",
                                  rec->frameIndex, (unsigned long)m);
                    encodeExtraBlit(blit, rec->cb.device, rec->glassSrcTex, m, fname, rec->extras);
                }
            }
            if (rec->glassSdfTex) {
                char fname[64];
                std::snprintf(fname, sizeof(fname), "glass_f%d_sdf.raw", rec->frameIndex);
                encodeExtraBlit(blit, rec->cb.device, rec->glassSdfTex, 0, fname, rec->extras);
            }
        }
        [blit endEncoding];
        std::lock_guard<std::mutex> lk(gLock);
        logf("  [clockprobe] blitted pass %02u (f%d) color0 %p (%lux%lu mip %lu fmt %lu, %zuB) extras=%zu\n",
             rec->index, rec->frameIndex, (__bridge void *)rec->color0,
             (unsigned long)rec->width, (unsigned long)rec->height, (unsigned long)rec->level,
             (unsigned long)rec->format, rec->byteSize, rec->extras.size());
    } else {
        rec->skipReason = "blit_encoder_nil";
        std::lock_guard<std::mutex> lk(gLock);
        logf("  [clockprobe] FAIL: blitCommandEncoder returned nil after pass %02u\n", rec->index);
    }
    gInInternalBlit = false;
}

static void ensureRenderEncoderSwizzled(Class ec) {
    if (!ec) return;
    if (gSwizzledRenderEncClasses.count(ec)) return;
    gSwizzledRenderEncClasses.insert(ec);
    logf("swizzling render encoder class: %s\n", class_getName(ec));
    swizzleMethod(ec, @selector(setRenderPipelineState:), (IMP)tSetPipe);
    swizzleMethod(ec, @selector(setViewport:), (IMP)tSetViewport);
    swizzleMethod(ec, @selector(setScissorRect:), (IMP)tSetScissor);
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
    if (gTrackCBs) {
        std::lock_guard<std::mutex> lk(gLock);
        if (gSeenCBSet.insert((__bridge void *)self).second)
            gSeenCBs.push_back((id<MTLCommandBuffer>)self);
    }
    if (!gCapturePasses || !enc) return enc;

    std::lock_guard<std::mutex> lk(gLock);
    ensureRenderEncoderSwizzled([enc class]);

    auto rec = std::make_shared<PassRecord>();
    rec->index = ++gPassCounter;
    rec->frameIndex = gCurrentFrame;
    rec->cb = (id<MTLCommandBuffer>)self;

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

    logf("PASS %02u (f%d): cb %p color0 %p %lux%lu mip %lu fmt %lu (%s) usage 0x%lx storage %lu load %lu store %lu iosurface %d | color1 %s (fmt %lu)\n",
         rec->index, rec->frameIndex, (__bridge void *)self, (__bridge void *)t,
         (unsigned long)rec->width, (unsigned long)rec->height, (unsigned long)rec->level,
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
    if (gTrackCBs) {
        std::lock_guard<std::mutex> lk(gLock);
        if (gSeenCBSet.insert((__bridge void *)self).second)
            gSeenCBs.push_back((id<MTLCommandBuffer>)self);
        if (gCapturePasses) logf("COMMIT cb %p\n", (__bridge void *)self);
    }
    ((void (*)(id, SEL))orig)(self, s);
}

static id tCompute0(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); ++gTotalComputes; logf("COMPUTE ENCODER cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL))orig)(self, s);
}

static id tCompute1(id self, SEL s, NSUInteger arg) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); ++gTotalComputes; logf("COMPUTE ENCODER (dispatchType=%lu) cb %p\n", (unsigned long)arg, (__bridge void *)self); }
    return ((id (*)(id, SEL, NSUInteger))orig)(self, s, arg);
}

static id tComputeDesc(id self, SEL s, id arg) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses) { std::lock_guard<std::mutex> lk(gLock); ++gTotalComputes; logf("COMPUTE ENCODER (descriptor) cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL, id))orig)(self, s, arg);
}

static id tBlit0(id self, SEL s) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses && !gInInternalBlit) { std::lock_guard<std::mutex> lk(gLock); logf("APP BLIT ENCODER cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL))orig)(self, s);
}

static id tBlitDesc(id self, SEL s, id arg) {
    IMP orig = findOrigImp(self, s);
    if (gCapturePasses && !gInInternalBlit) { std::lock_guard<std::mutex> lk(gLock); logf("APP BLIT ENCODER (descriptor) cb %p\n", (__bridge void *)self); }
    return ((id (*)(id, SEL, id))orig)(self, s, arg);
}

static void installHooks(id<MTLDevice> device, id<MTLCommandQueue> queue) {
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

static void waitTrackedCBs() {
    std::vector<id<MTLCommandBuffer>> cbs;
    {
        std::lock_guard<std::mutex> lk(gLock);
        cbs = gSeenCBs;
        gSeenCBs.clear();
        gSeenCBSet.clear();
    }
    for (id<MTLCommandBuffer> cb : cbs) {
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            logf("WARN: cb %p status=%lu error=%s\n", (__bridge void *)cb,
                 (unsigned long)cb.status,
                 cb.error ? cb.error.localizedDescription.UTF8String : "none");
        }
    }
}

static void cleanStaleOutputs(NSString *outNS) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:outNS error:nil];
    for (NSString *name in items) {
        if ([name hasPrefix:@"pass"] || [name hasPrefix:@"glass_"] || [name hasPrefix:@"rb_"] ||
            [name hasPrefix:@"field."] || [name hasPrefix:@"final."] ||
            [name isEqualToString:@"state.log"] || [name isEqualToString:@"passes.txt"] ||
            [name isEqualToString:@"extras.txt"] || [name isEqualToString:@"glyph.png"] ||
            [name isEqualToString:@"backdrop.png"]) {
            [fm removeItemAtPath:[outNS stringByAppendingPathComponent:name] error:nil];
        }
    }
}

static void exportCGImageRaw(CGImageRef img, const std::string &outDir, const std::string &stem,
                             double zeroDist, double oneDist, std::string &outSha, size_t &outNZ) {
    outSha = "none";
    outNZ = 0;
    if (!img) return;
    size_t fw = CGImageGetWidth(img), fh = CGImageGetHeight(img), frow = CGImageGetBytesPerRow(img);
    CFDataRef fdata = CGDataProviderCopyData(CGImageGetDataProvider(img));
    if (!fdata) return;
    const uint8_t *src = CFDataGetBytePtr(fdata);
    size_t len = (size_t)CFDataGetLength(fdata);
    std::vector<uint8_t> packed(fw * fh * 4, 0);
    for (size_t y = 0; y < fh; ++y) {
        size_t off = y * frow;
        if (off + fw * 4 <= len)
            std::memcpy(packed.data() + y * fw * 4, src + off, fw * 4);
    }
    CFRelease(fdata);
    for (size_t i = 0; i < fw * fh; ++i)
        if (pixelNonZero(packed.data() + i * 4, 70, 4)) ++outNZ;
    outSha = sha256Hex(packed.data(), packed.size());
    {
        std::ofstream ofs(outDir + "/" + stem + ".raw", std::ios::binary);
        ofs.write((const char *)packed.data(), (std::streamsize)packed.size());
    }
    {
        std::ofstream meta(outDir + "/" + stem + ".txt");
        meta << "width=" << fw << "\nheight=" << fh << "\nformat=70\nfmt_name=RGBA8Unorm\nbpp=4\n"
             << "zero=" << zeroDist << "\none=" << oneDist
             << "\nnonzero=" << outNZ << "\nsha256=" << outSha << "\n";
    }
    clockWriteImage(img, [NSString stringWithUTF8String:(outDir + "/" + stem + ".png").c_str()]);
}

static CALayer *buildGlassClockScene(size_t W, size_t H, CGRect clockRect,
                                     CGImageRef photo, CGImageRef field,
                                     double zeroDist, double oneDist) {
    const double minDist = std::min(zeroDist, oneDist);
    const double maxDist = std::max(zeroDist, oneDist);
    CALayer *root = [CALayer layer];
    root.bounds = CGRectMake(0, 0, W, H);
    root.position = CGPointMake(W / 2.0, H / 2.0);

    CALayer *bg = [CALayer layer];
    bg.frame = root.bounds;
    bg.contents = (__bridge id)photo;
    [root addSublayer:bg];

    auto makeElem = [&](CGRect bounds) -> CALayer * {
        CALayer *e = [NSClassFromString(@"CASDFElementLayer") layer];
        e.frame = bounds;
        [e setValue:@"contents" forKey:@"mode"];
        [e setValue:@(zeroDist) forKey:@"contentsZeroValueDistance"];
        [e setValue:@(oneDist) forKey:@"contentsOneValueDistance"];
        e.contents = (__bridge id)field;
        e.contentsScale = 1.0;
        return e;
    };

    // Layer 1: Dedicated CASDFShadowEffect layer (matches DesignLibrary Glass+Layers SDFLayer.shadow
    // with knockout=true, exercising UberShader::sdf_shadow_punchout).
    if (NSClassFromString(@"CASDFShadowEffect") != Nil) {
        CALayer *shLayer = [NSClassFromString(@"CASDFLayer") layer];
        shLayer.frame = clockRect;
        id shEff = [NSClassFromString(@"CASDFShadowEffect") new];
        CGColorRef dropCol = CGColorCreateGenericRGB(0.0, 0.0, 0.0, 0.50);
        [shEff setValue:(__bridge id)dropCol forKey:@"color"];
        [shEff setValue:@18.0 forKey:@"radius"];
        [shEff setValue:[NSValue valueWithSize:CGSizeMake(-12.0, -16.0)] forKey:@"offset"];
        [shEff setValue:@YES forKey:@"punchout"];
        [shEff setValue:@NO forKey:@"invert"];
        [shLayer setValue:shEff forKey:@"effect"];
        [shLayer addSublayer:makeElem(shLayer.bounds)];
        [root addSublayer:shLayer];
        CGColorRelease(dropCol);
    }

    // Layer 2: CABackdropLayer with CAFilter("glassBackground") consuming CASDFOutputEffect,
    // including DesignLibrary TextRegularClearSpec + V2TextDefaults shadow, ringShadow, and darkSpecular.
    CALayer *bd = [NSClassFromString(@"CABackdropLayer") layer];
    bd.frame = clockRect;
    [bd setValue:@YES forKey:@"enabled"];
    [bd setValue:@1.0 forKey:@"scale"];
    [bd setValue:@NO forKey:@"sourceSublayerDefinesBounds"];
    [bd setValue:@YES forKey:@"disableFilterCache"];

    CALayer *sdfOut = [NSClassFromString(@"CASDFLayer") layer];
    sdfOut.name = @"sdf_source";
    sdfOut.frame = bd.bounds;
    id outEff = [NSClassFromString(@"CASDFOutputEffect") new];
    [outEff setValue:@(minDist) forKey:@"minimum"];
    [outEff setValue:@(maxDist) forKey:@"maximum"];
    [sdfOut setValue:outEff forKey:@"effect"];
    [sdfOut addSublayer:makeElem(sdfOut.bounds)];
    [bd addSublayer:sdfOut];

    id gf = ((id (*)(id, SEL, id))objc_msgSend)(NSClassFromString(@"CAFilter"),
                                                sel_registerName("filterWithType:"), @"glassBackground");
    [gf setValue:@"sdf_source" forKey:@"inputSourceSublayerName"];
    [gf setValue:@10.0 forKey:@"inputBlurRadius"];
    [gf setValue:@0.0 forKey:@"inputBlurDistance0"];
    [gf setValue:@(-4.0) forKey:@"inputBlurDistance1"];
    [gf setValue:@(-12.0) forKey:@"inputBlurDistance2"];
    [gf setValue:@(-24.0) forKey:@"inputBlurDistance3"];
    [gf setValue:@0.25 forKey:@"inputBlurOpacity0"];
    [gf setValue:@0.60 forKey:@"inputBlurOpacity1"];
    [gf setValue:@0.85 forKey:@"inputBlurOpacity2"];
    [gf setValue:@1.00 forKey:@"inputBlurOpacity3"];
    [gf setValue:@(-22.0) forKey:@"inputInnerRefractionAmount"];
    [gf setValue:@16.0 forKey:@"inputInnerRefractionHeight"];
    [gf setValue:@(-6.0) forKey:@"inputOuterRefractionAmount"];
    [gf setValue:@8.0 forKey:@"inputOuterRefractionHeight"];
    [gf setValue:@1.0 forKey:@"inputRefractionOpacity"];
    [gf setValue:@6.0 forKey:@"inputBleedBlurRadius"];
    [gf setValue:@0.35 forKey:@"inputBleedAmount"];
    [gf setValue:@10.0 forKey:@"inputBleedHeight"];
    [gf setValue:@0.25 forKey:@"inputBleedOpacity"];
    CGColorRef whiteFill = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.36);
    CGColorRef shadowCol = CGColorCreateGenericRGB(0.0, 0.0, 0.0, 0.72);
    [gf setValue:(__bridge id)whiteFill forKey:@"inputFaceColorMatrixFillColor"];
    [gf setValue:@1.0 forKey:@"inputFaceOpacity"];
    [gf setValue:@0.18 forKey:@"inputFaceColorMatrixBlack"];
    [gf setValue:@1.04 forKey:@"inputFaceColorMatrixWhite"];
    [gf setValue:@1.18 forKey:@"inputFaceColorMatrixSaturation"];
    // V2TextDefaults.darkSpecular -> glassBackground key/fill highlight
    [gf setValue:@0.50 forKey:@"inputKeyFillHighlightAmount"];
    [gf setValue:@(M_PI_2) forKey:@"inputKeyFillHighlightAngle"];
    [gf setValue:@1.0 forKey:@"inputKeyFillHighlightHeight"];
    [gf setValue:@(M_PI_2) forKey:@"inputKeyFillHighlightSpread"];
    [gf setValue:@(2.0 * M_PI / 3.0) forKey:@"inputKeyFillHighlightSpreadSDR"];
    [gf setValue:@(-1.0) forKey:@"inputKeyFillHighlightEffectOffset"];
    [gf setValue:@(-0.2) forKey:@"inputKeyFillHighlightColorBias"];
    // glassBackground shadow (direction-dependent backdrop sample + soft erfc falloff)
    [gf setValue:(__bridge id)shadowCol forKey:@"inputShadowColorMatrixFillColor"];
    [gf setValue:@0.0 forKey:@"inputShadowColorMatrixBlack"];
    [gf setValue:@0.42 forKey:@"inputShadowColorMatrixWhite"];
    [gf setValue:@0.85 forKey:@"inputShadowColorMatrixSaturation"];
    [gf setValue:@0.55 forKey:@"inputShadowOpacity"];
    [gf setValue:@0.50 forKey:@"inputShadowVibrancyContribution"];
    [gf setValue:@14.0 forKey:@"inputShadowAmount"];
    [gf setValue:@18.0 forKey:@"inputShadowHeight"];
    [gf setValue:@20.0 forKey:@"inputShadowRadius"];
    [gf setValue:@14.0 forKey:@"inputShadowBlurRadius"];
    [gf setValue:@0.0 forKey:@"inputShadowDistanceOffset"];
    [gf setValue:[NSValue valueWithPoint:NSMakePoint(-10.0, -14.0)] forKey:@"inputShadowOffset"];
    // V2TextDefaults.ringShadow
    [gf setValue:[NSValue valueWithSize:CGSizeMake(0.0, 8.0)] forKey:@"inputRingShadowOffset"];
    [gf setValue:@4.0 forKey:@"inputRingShadowStrokeWidth"];
    [gf setValue:@5.0 forKey:@"inputRingShadowBlurRadius"];
    [gf setValue:@0.38 forKey:@"inputRingShadowOpacity"];
    [gf setValue:@0.0 forKey:@"inputRingShadowMask"];
    [gf setValue:@YES forKey:@"inputClamp"];
    [gf setValue:@YES forKey:@"inputClampPreserveHue"];
    bd.filters = @[gf];
    [root addSublayer:bd];

    // Layer 3: Additive specular rim CASDFKeyFillHighlightEffect
    CALayer *hlLayer = [NSClassFromString(@"CASDFLayer") layer];
    hlLayer.frame = clockRect;
    id hlEff = [NSClassFromString(@"CASDFKeyFillHighlightEffect") new];
    CGColorRef keyCol = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.55);
    CGColorRef fillCol = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.25);
    [hlEff setValue:(__bridge id)keyCol forKey:@"keyColor"];
    [hlEff setValue:(__bridge id)fillCol forKey:@"fillColor"];
    [hlEff setValue:@(0.785) forKey:@"keyAngle"];
    [hlEff setValue:@(-2.356) forKey:@"fillAngle"];
    [hlEff setValue:@9.0 forKey:@"keyHeight"];
    [hlEff setValue:@9.0 forKey:@"fillHeight"];
    [hlEff setValue:@0.55 forKey:@"keyAmount"];
    [hlEff setValue:@0.28 forKey:@"fillAmount"];
    [hlEff setValue:@2.2 forKey:@"keySpread"];
    [hlEff setValue:@2.2 forKey:@"fillSpread"];
    [hlLayer setValue:hlEff forKey:@"effect"];
    hlLayer.compositingFilter = @"plusL";
    [hlLayer addSublayer:makeElem(hlLayer.bounds)];
    [root addSublayer:hlLayer];

    // Layer 4: CASDFGlassHighlightEffect (curved directional glass highlight)
    if (NSClassFromString(@"CASDFGlassHighlightEffect") != Nil) {
        CALayer *ghLayer = [NSClassFromString(@"CASDFLayer") layer];
        ghLayer.frame = clockRect;
        id ghEff = [NSClassFromString(@"CASDFGlassHighlightEffect") new];
        CGColorRef ghCol = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.30);
        [ghEff setValue:(__bridge id)ghCol forKey:@"color"];
        [ghEff setValue:@8.0 forKey:@"height"];
        [ghEff setValue:@(0.785) forKey:@"angle"];
        [ghEff setValue:@0.75 forKey:@"spread"];
        [ghEff setValue:@0.55 forKey:@"amount"];
        [ghEff setValue:@0.50 forKey:@"curvature"];
        [ghLayer setValue:ghEff forKey:@"effect"];
        ghLayer.compositingFilter = @"plusL";
        [ghLayer addSublayer:makeElem(ghLayer.bounds)];
        [root addSublayer:ghLayer];
        CGColorRelease(ghCol);
    }

    CGColorRelease(whiteFill); CGColorRelease(shadowCol);
    CGColorRelease(keyCol); CGColorRelease(fillCol);
    return root;
}

static CGImageRef generateRenderBoxSDF(id<MTLDevice> device, CGImageRef glyph,
                                       size_t w, size_t h, double zeroDist, double oneDist) {
    void *rb = dlopen("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", RTLD_LAZY);
    if (!rb) {
        logf("RB: dlopen RenderBox failed: %s\n", dlerror() ?: "?");
        return nullptr;
    }
    Class rbDeviceCls = NSClassFromString(@"RBDevice");
    Class rbListCls = NSClassFromString(@"RBDisplayList");
    Class rbSurfCls = NSClassFromString(@"RBSurface");
    if (!rbDeviceCls || !rbListCls || !rbSurfCls) {
        logf("RB: missing RenderBox classes\n");
        return nullptr;
    }
    id rbDev = ((id (*)(id, SEL, id))objc_msgSend)([rbDeviceCls alloc], sel_registerName("initWithDevice:"), device);
    if (!rbDev) {
        logf("RB: initWithDevice returned nil\n");
        return nullptr;
    }
    id dl = [rbListCls new];
    ((void (*)(id, SEL, CGRect))objc_msgSend)(dl, sel_registerName("setContentRect:"), CGRectMake(0, 0, (CGFloat)w, (CGFloat)h));
    ((void (*)(id, SEL, double))objc_msgSend)(dl, sel_registerName("setDeviceScale:"), 1.0);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(dl, sel_registerName("setLinearColors:"), YES);
    // SwiftUI.SDFLayer.update calls RBDrawingStateAddDistanceFilter2(zero=+96, one=-96, scale=1, flags=0x04)
    // so exterior corners (0,0,0,0) naturally represent +maxDist and glyph interiors approach 1.0 (-maxDist).
    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("save"));
    ((void (*)(id, SEL, double, double, double, uint32_t))objc_msgSend)(
        dl, sel_registerName("addDistanceFilterWithZeroDistance:oneDistance:scale:flags:"),
        oneDist, zeroDist, 1.0, 0x04u);
    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("beginLayer"));
    CGContextRef ctx = ((CGContextRef (*)(id, SEL, float))objc_msgSend)(
        dl, sel_registerName("beginCGContextWithAlpha:"), 1.0f);
    if (ctx) {
        CGContextTranslateCTM(ctx, 0, (CGFloat)h);
        CGContextScaleCTM(ctx, 1.0, -1.0);
        CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), glyph);
        ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("endCGContext"));
    }
    ((void (*)(id, SEL, float, int32_t))objc_msgSend)(
        dl, sel_registerName("drawLayerWithAlpha:blendMode:"), 1.0f, 0);
    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("restore"));

    size_t passesBefore = 0;
    {
        std::lock_guard<std::mutex> lk(gLock);
        passesBefore = gPasses.size();
    }
    id surf = [rbSurfCls new];
    // Select a linear 8-bit colorMode (BGRA8Unorm/RGBA8Unorm, non-sRGB) so CASDFElementLayer
    // reads linear distance/gradient values directly without sRGB gamma skew.
    int32_t linearMode = 0;
    SEL pfSel = sel_registerName("pixelFormatForColorMode:displayList:flags:");
    if ([rbDev respondsToSelector:pfSel]) {
        for (int32_t m = 0; m < 16; ++m) {
            NSUInteger pf = ((NSUInteger (*)(id, SEL, int32_t, id, uint32_t))objc_msgSend)(
                rbDev, pfSel, m, nil, 0u);
            if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatRGBA8Unorm) {
                linearMode = m;
                break;
            }
        }
    }
    ((void (*)(id, SEL, int32_t))objc_msgSend)(surf, sel_registerName("setColorMode:"), linearMode);
    ((void (*)(id, SEL, CGSize))objc_msgSend)(surf, sel_registerName("setSize:"), CGSizeMake((CGFloat)w, (CGFloat)h));
    ((void (*)(id, SEL, double))objc_msgSend)(surf, sel_registerName("setScale:"), 1.0);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(surf, sel_registerName("setClearsBackground:"), YES);
    ((void (*)(id, SEL, id))objc_msgSend)(surf, sel_registerName("setDisplayList:"), dl);
    BOOL updated = ((BOOL (*)(id, SEL, id))objc_msgSend)(
        surf, sel_registerName("updateUsingDevice:"), rbDev);
    waitTrackedCBs();
    logf("RB: colorMode=%d updateUsingDevice=%d\n", linearMode, (int)updated);

    // Find the last pass written by RenderBox matching (w, h) and build a CGImage from our shared readback buffer
    // (avoiding -[RBSurface copyCGImageUsingDevice:] which calls getBytes: on a Private texture on AGX).
    std::shared_ptr<PassRecord> finalPass;
    {
        std::lock_guard<std::mutex> lk(gLock);
        for (size_t i = passesBefore; i < gPasses.size(); ++i) {
            const auto &p = gPasses[i];
            if (p->width == w && p->height == h && p->blitOk && p->readbackBuf &&
                (p->format == 80 || p->format == 81 || p->format == 70 || p->format == 71)) {
                finalPass = p;
            }
        }
    }
    logf("RB: updateUsingDevice=%d passes=%zu finalPass=%u fmt=%lu\n",
         (int)updated, gPasses.size() - passesBefore,
         finalPass ? finalPass->index : 0u,
         finalPass ? (unsigned long)finalPass->format : 0ul);
    if (!finalPass || !finalPass->readbackBuf.contents) return nullptr;

    const uint8_t *src = (const uint8_t *)finalPass->readbackBuf.contents;
    std::vector<uint8_t> rgba(w * h * 4);
    bool isBGRA = (finalPass->format == 80 || finalPass->format == 81);
    for (size_t i = 0; i < w * h; ++i) {
        if (isBGRA) {
            rgba[i * 4 + 0] = src[i * 4 + 2];
            rgba[i * 4 + 1] = src[i * 4 + 1];
            rgba[i * 4 + 2] = src[i * 4 + 0];
            rgba[i * 4 + 3] = src[i * 4 + 3];
        } else {
            std::memcpy(rgba.data() + i * 4, src + i * 4, 4);
        }
    }
    bool isSRGB = (finalPass->format == 81 || finalPass->format == 71);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(isSRGB ? kCGColorSpaceSRGB : kCGColorSpaceLinearSRGB);
    CGContextRef outCtx = CGBitmapContextCreate(rgba.data(), w, h, 8, w * 4, cs,
                                                kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    if (!outCtx) return nullptr;
    CGImageRef outImg = CGBitmapContextCreateImage(outCtx);
    CGContextRelease(outCtx);
    return outImg;
}

static int runDump(const std::string &outDir, int numFrames) {
    (void)clockGlyphImage;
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
    cleanStaleOutputs(outNS);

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

    BOOL fbf = NO, memless = NO;
    if ([device respondsToSelector:sel_registerName("isFramebufferReadSupported")])
        fbf = ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("isFramebufferReadSupported"));
    if ([device respondsToSelector:sel_registerName("supportsMemorylessRenderTargets")])
        memless = ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsMemorylessRenderTargets"));

    logf("device: %s\n", device.name.UTF8String ?: "unknown");
    for (int f = 1; f <= 10; ++f)
        logf("family Apple%d: %d\n", f, (int)[device supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + f - 1)]);
    logf("family Metal3: %d\n", (int)[device supportsFamily:MTLGPUFamilyMetal3]);
    logf("isFramebufferReadSupported: %d supportsMemorylessRenderTargets: %d\n", (int)fbf, (int)memless);
    logf("rasterOrderGroups: %d readWriteTextureSupport: %lu argumentBuffersSupport: %lu\n",
         (int)device.areRasterOrderGroupsSupported,
         (unsigned long)device.readWriteTextureSupport,
         (unsigned long)device.argumentBuffersSupport);

    for (NSString *clsName in @[@"CASDFGenerator", @"CASDFGeneratorRequest", @"CASDFLayer",
                                @"CASDFElementLayer", @"CASDFOutputEffect", @"CASDFKeyFillHighlightEffect",
                                @"CABackdropLayer", @"CAFilter"]) {
        if (NSClassFromString(clsName) == Nil) {
            std::fprintf(stderr, "FAIL: required QuartzCore class %s unavailable\n", clsName.UTF8String);
            std::fclose(gStateLog);
            return 1;
        }
    }

    installHooks(device, q);

    // Phase 1: Generate glyph SDF via CASDFGenerator at non-64-byte-aligned dimensions (683x317)
    // with generous padding around "12:00" and maxDistance=96 (so JFA covers all corners cleanly with zero
    // top-left sentinel artifact and soft shadows reach full falloff).
    constexpr size_t W = 960, H = 540;
    constexpr size_t GW = 683, GH = 317;
    constexpr double kMinDist = -96.0, kMaxDist = 96.0;
    CGImageRef glyph = clockRoundedGlyphImage(GW, GH);
    CGImageRef photo = clockBackdropPhotoImage(W, H);
    clockWriteImage(glyph, [outNS stringByAppendingPathComponent:@"glyph.png"]);
    clockWriteImage(photo, [outNS stringByAppendingPathComponent:@"backdrop.png"]);

    id req = [NSClassFromString(@"CASDFGeneratorRequest") new];
    [req setValue:@(kMaxDist) forKey:@"maximumDistance"];
    [req setValue:@(kMinDist) forKey:@"zeroValueDistance"];
    [req setValue:@(kMaxDist) forKey:@"oneValueDistance"];
    [req setValue:@YES forKey:@"includeGradient"];
    [req setValue:@3.0 forKey:@"gradientSmoothing"];
    [req setValue:@0.0 forKey:@"padding"];

    gTrackCBs = true;
    gCapturePasses = false;
    id gen = [NSClassFromString(@"CASDFGenerator") new];
    CGImageRef field = [gen generateSDFWithRequest:req forImage:glyph];
    waitTrackedCBs();
    if (!field) {
        std::fprintf(stderr, "FAIL: CASDFGenerator returned nil\n");
        CGImageRelease(glyph); CGImageRelease(photo);
        std::fclose(gStateLog);
        return 1;
    }

    std::string fieldSha;
    size_t fieldNZ = 0;
    exportCGImageRaw(field, outDir, "field", kMinDist, kMaxDist, fieldSha, fieldNZ);
    logf("SDF field (CASDFGenerator): %zux%zu nonzero=%zu sha256=%s\n",
         CGImageGetWidth(field), CGImageGetHeight(field), fieldNZ, fieldSha.c_str());

    // Phase 2: Build real macOS 27.3 login clock + soft shadow scene on offscreen IOSurface + CARenderer.
    NSDictionary *sprops = @{
        (id)kIOSurfaceWidth: @(W),
        (id)kIOSurfaceHeight: @(H),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)sprops);
    if (!surf) {
        std::fprintf(stderr, "FAIL: IOSurfaceCreate failed\n");
        CGImageRelease(glyph); CGImageRelease(photo);
        std::fclose(gStateLog);
        return 1;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surf plane:0];

    // Sub-rect clock frame (non-zero, non-64-aligned origin and size matching loginwindow LUI2GlassTextView)
    CGRect clockRect = CGRectMake(139, 131, GW, GH);
    CALayer *root = buildGlassClockScene(W, H, clockRect, photo, field, kMinDist, kMaxDist);

    [CATransaction commit];
    [CATransaction flush];

    CARenderer *r = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: q}];
    if (!r) {
        std::fprintf(stderr, "FAIL: CARenderer creation failed\n");
        CFRelease(surf); CGImageRelease(glyph); CGImageRelease(photo);
        std::fclose(gStateLog);
        return 1;
    }
    r.layer = root;
    r.bounds = CGRectMake(0, 0, W, H);

    gCapturePasses = true;
    for (int f = 0; f < numFrames; ++f) {
        gCurrentFrame = f;
        logf("=== CA render frame %d ===\n", f);
        [CATransaction flush];
        [r beginFrameAtTime:CACurrentMediaTime() + f timeStamp:nullptr];
        [r addUpdateRect:CGRectMake(0, 0, W, H)];
        [r render];
        [r endFrame];
        waitTrackedCBs();
        id<MTLCommandBuffer> fence = [q commandBuffer];
        [fence commit];
        [fence waitUntilCompleted];
    }

    // Export final IOSurface as final.raw (tightly packed Metal row order) and final.png (upright)
    // BEFORE running the RenderBox sub-probe so final.raw/final.png is purely the CASDFGenerator+shadow scene.
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        std::fprintf(stderr, "FAIL: IOSurfaceLock failed\n");
        CFRelease(surf); CGImageRelease(glyph); CGImageRelease(photo);
        std::fclose(gStateLog);
        return 1;
    }
    const uint8_t *sbase = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t srow = IOSurfaceGetBytesPerRow(surf);
    std::vector<uint8_t> finalRaw(W * H * 4);
    size_t finalNZ = 0;
    for (size_t y = 0; y < H; ++y)
        std::memcpy(finalRaw.data() + y * W * 4, sbase + y * srow, W * 4);
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);

    // Phase 3: Sub-probe RenderBox RBDisplayList + addDistanceFilterWithZeroDistance (real SwiftUI.SDFLayer
    // text SDF path, using RG16Float / R16Float filter_distance_fragment + distanceGradient_v1) + consumer.
    gCurrentFrame = numFrames;
    logf("=== RenderBox distance filter sub-probe (frame %d) ===\n", gCurrentFrame);
    CGImageRef rbField = generateRenderBoxSDF(device, glyph, GW, GH, kMinDist, kMaxDist);
    if (rbField) {
        std::string rbSha;
        size_t rbNZ = 0;
        exportCGImageRaw(rbField, outDir, "rb_field", kMinDist, kMaxDist, rbSha, rbNZ);
        logf("SDF field (RenderBox): %zux%zu nonzero=%zu sha256=%s\n",
             CGImageGetWidth(rbField), CGImageGetHeight(rbField), rbNZ, rbSha.c_str());

        gCurrentFrame = numFrames + 1;
        logf("=== CA render with RenderBox SDF (frame %d) ===\n", gCurrentFrame);
        CALayer *rbRoot = buildGlassClockScene(W, H, clockRect, photo, rbField, kMaxDist, kMinDist);
        [CATransaction commit];
        [CATransaction flush];
        CARenderer *rbRenderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: q}];
        rbRenderer.layer = rbRoot;
        rbRenderer.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [rbRenderer beginFrameAtTime:CACurrentMediaTime() + gCurrentFrame timeStamp:nullptr];
        [rbRenderer addUpdateRect:CGRectMake(0, 0, W, H)];
        [rbRenderer render];
        [rbRenderer endFrame];
        waitTrackedCBs();
        id<MTLCommandBuffer> fence = [q commandBuffer];
        [fence commit];
        [fence waitUntilCompleted];

        if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            const uint8_t *rbBase = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
            size_t rbRow = IOSurfaceGetBytesPerRow(surf);
            std::vector<uint8_t> rbFinalRaw(W * H * 4);
            size_t rbFinalNZ = 0;
            for (size_t y = 0; y < H; ++y)
                std::memcpy(rbFinalRaw.data() + y * W * 4, rbBase + y * rbRow, W * 4);
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
            for (size_t i = 0; i < W * H; ++i)
                if (pixelNonZero(rbFinalRaw.data() + i * 4, 80, 4)) ++rbFinalNZ;
            std::string rbFinalSha = sha256Hex(rbFinalRaw.data(), rbFinalRaw.size());
            {
                std::ofstream fout(outDir + "/rb_final.raw", std::ios::binary);
                fout.write((const char *)rbFinalRaw.data(), (std::streamsize)rbFinalRaw.size());
            }
            writeRawAsPNG(rbFinalRaw.data(), W, H, 80, true, outDir + "/rb_final.png");
            {
                std::ofstream fmeta(outDir + "/rb_final.txt");
                fmeta << "width=" << W << "\nheight=" << H << "\nformat=80\nfmt_name=BGRA8Unorm\nbpp=4\n"
                      << "nonzero=" << rbFinalNZ << "\nsha256=" << rbFinalSha << "\n";
            }
            logf("RB final: nonzero=%zu sha256=%s\n", rbFinalNZ, rbFinalSha.c_str());
        }
        CGImageRelease(rbField);
    }

    gCapturePasses = false;
    gTrackCBs = false;

    // Export every pass color0 + extra glassBackground inputs + passes.txt manifest.
    std::ofstream manifest(outDir + "/passes.txt");
    manifest << "# clockprobe per-pass color0 manifest\n";
    manifest << "# device=" << (device.name.UTF8String ?: "unknown")
             << " fbf=" << (int)fbf << " memless=" << (int)memless
             << " frames=" << numFrames << " passes=" << gPasses.size()
             << " draws=" << gTotalDraws << " computes=" << gTotalComputes
             << " barriers=" << gTotalBarriers << "\n";
    manifest << "# columns: pass frame width height mip format fmt_name bpp load store draws nonzero sha256 pipelines status\n";

    std::ofstream extrasManifest(outDir + "/extras.txt");
    extrasManifest << "# filename width height mip format fmt_name bpp nonzero sha256\n";

    for (const auto &rec : gPasses) {
        char rawName[32];
        std::snprintf(rawName, sizeof(rawName), "pass%02u.raw", rec->index);
        std::string pipeList;
        for (size_t i = 0; i < rec->pipelines.size(); ++i) {
            if (i) pipeList += ",";
            pipeList += rec->pipelines[i];
        }
        if (pipeList.empty()) pipeList = "-";

        size_t nz = 0;
        std::string sha = "none";
        std::string status = rec->blitOk ? "ok" : ("skip:" + rec->skipReason);
        if (rec->blitOk && rec->readbackBuf && rec->readbackBuf.contents) {
            const uint8_t *bytes = (const uint8_t *)rec->readbackBuf.contents;
            std::ofstream rawOut(outDir + "/" + rawName, std::ios::binary);
            rawOut.write((const char *)bytes, (std::streamsize)rec->byteSize);
            sha = sha256Hex(bytes, rec->byteSize);
            size_t totalPx = rec->width * rec->height;
            for (size_t i = 0; i < totalPx; ++i)
                if (pixelNonZero(bytes + i * rec->bpp, rec->format, rec->bpp)) ++nz;
            if (rec->format == 80 || rec->format == 81 || rec->format == 70 || rec->format == 71) {
                char pngName[32];
                std::snprintf(pngName, sizeof(pngName), "pass%02u.png", rec->index);
                writeRawAsPNG(bytes, rec->width, rec->height, rec->format, true, outDir + "/" + pngName);
            }
        }
        manifest << rawName
                 << " " << rec->frameIndex
                 << " " << rec->width
                 << " " << rec->height
                 << " " << rec->level
                 << " " << rec->format
                 << " " << formatInfo(rec->format).name
                 << " " << rec->bpp
                 << " " << rec->loadAction
                 << " " << rec->storeAction
                 << " " << rec->draws
                 << " " << nz
                 << " " << sha
                 << " " << pipeList
                 << " " << status << "\n";

        for (const auto &er : rec->extras) {
            if (!er.blitOk || !er.buf || !er.buf.contents) continue;
            const uint8_t *eb = (const uint8_t *)er.buf.contents;
            std::ofstream eout(outDir + "/" + er.filename, std::ios::binary);
            eout.write((const char *)eb, (std::streamsize)er.byteSize);
            size_t enz = 0;
            for (size_t i = 0; i < er.width * er.height; ++i)
                if (pixelNonZero(eb + i * er.bpp, er.format, er.bpp)) ++enz;
            std::string esha = sha256Hex(eb, er.byteSize);
            extrasManifest << er.filename << " " << er.width << " " << er.height << " "
                           << er.level << " " << er.format << " " << formatInfo(er.format).name
                           << " " << er.bpp << " " << enz << " " << esha << "\n";
            if ((er.format == 80 || er.format == 81 || er.format == 70 || er.format == 71) &&
                er.level <= 2) {
                std::string pngPath = outDir + "/" + er.filename;
                if (pngPath.size() > 4) pngPath.replace(pngPath.size() - 4, 4, ".png");
                writeRawAsPNG(eb, er.width, er.height, er.format, true, pngPath);
            }
        }
    }

    // Export final.raw + final.png + final.txt (captured immediately after Phase 2 above).
    for (size_t i = 0; i < W * H; ++i)
        if (pixelNonZero(finalRaw.data() + i * 4, 80, 4)) ++finalNZ;
    std::string finalSha = sha256Hex(finalRaw.data(), finalRaw.size());
    {
        std::ofstream fout(outDir + "/final.raw", std::ios::binary);
        fout.write((const char *)finalRaw.data(), (std::streamsize)finalRaw.size());
    }
    writeRawAsPNG(finalRaw.data(), W, H, 80, true, outDir + "/final.png");
    {
        std::ofstream fmeta(outDir + "/final.txt");
        fmeta << "width=" << W << "\nheight=" << H << "\nformat=80\nfmt_name=BGRA8Unorm\nbpp=4\n"
              << "nonzero=" << finalNZ << "\nsha256=" << finalSha << "\n"
              << "device=" << (device.name.UTF8String ?: "unknown") << "\n"
              << "fbf=" << (int)fbf << "\nmemless=" << (int)memless << "\n"
              << "frames=" << numFrames << "\npasses=" << gPasses.size() << "\n";
    }

    logf("SUMMARY: frames=%d passes=%zu draws=%u computes=%u barriers=%u final_nz=%zu final_sha=%s\n",
         numFrames, gPasses.size(), gTotalDraws, gTotalComputes, gTotalBarriers, finalNZ, finalSha.c_str());
    std::printf("clockprobe dump OK: out=%s device=%s fbf=%d memless=%d frames=%d passes=%zu draws=%u computes=%u final_sha=%s\n",
                outDir.c_str(), device.name.UTF8String ?: "unknown", (int)fbf, (int)memless,
                numFrames, gPasses.size(), gTotalDraws, gTotalComputes, finalSha.substr(0, 16).c_str());

    CFRelease(surf);
    CGImageRelease(glyph);
    CGImageRelease(photo);
    std::fclose(gStateLog);
    gStateLog = nullptr;
    return 0;
}

// --- Compare implementation ---

struct ManifestRow {
    std::string file;
    int frame = 0;
    size_t width = 0, height = 0, mip = 0;
    NSUInteger format = 0;
    std::string fmtName;
    size_t bpp = 0;
    unsigned load = 0, store = 0, draws = 0;
    size_t nonzero = 0;
    std::string sha256;
    std::string pipelines;
    std::string status;
};

static bool loadPassesManifest(const std::string &path, std::vector<ManifestRow> &rows) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream iss(line);
        ManifestRow r;
        if (!(iss >> r.file >> r.frame >> r.width >> r.height >> r.mip >> r.format >> r.fmtName
                  >> r.bpp >> r.load >> r.store >> r.draws >> r.nonzero >> r.sha256 >> r.pipelines >> r.status))
            continue;
        rows.push_back(std::move(r));
    }
    return true;
}

struct ExtraRow {
    std::string file;
    size_t width = 0, height = 0, mip = 0;
    NSUInteger format = 0;
    std::string fmtName;
    size_t bpp = 0;
    size_t nonzero = 0;
    std::string sha256;
};

static bool loadExtrasManifest(const std::string &path, std::map<std::string, ExtraRow> &rows) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream iss(line);
        ExtraRow r;
        if (!(iss >> r.file >> r.width >> r.height >> r.mip >> r.format >> r.fmtName
                  >> r.bpp >> r.nonzero >> r.sha256))
            continue;
        rows[r.file] = std::move(r);
    }
    return true;
}

static bool readFileBytes(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    std::streamsize sz = in.tellg();
    if (sz < 0) return false;
    out.resize((size_t)sz);
    in.seekg(0, std::ios::beg);
    return (bool)in.read((char *)out.data(), sz);
}

struct DiffStats {
    bool comparable = false;
    bool equal = false;
    size_t diffPixels = 0;
    size_t totalPixels = 0;
    size_t minX = 0, minY = 0, maxX = 0, maxY = 0;
    double maxDelta = 0.0;
    size_t firstX = 0, firstY = 0;
    std::string firstA, firstB;
    std::string note;
};

static DiffStats compareRaw(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b,
                            size_t w, size_t h, NSUInteger fmt, size_t bpp, double tol) {
    DiffStats st;
    st.totalPixels = w * h;
    size_t expected = w * h * bpp;
    if (a.size() != expected || b.size() != expected || bpp == 0) {
        st.note = "size_mismatch";
        return st;
    }
    st.comparable = true;
    st.minX = w; st.minY = h;
    bool isFloat = (fmt == 115 || fmt == 55 || fmt == 25 || fmt == 65 || fmt == 125);
    double useTol = (tol >= 0.0) ? tol : (isFloat ? 0.01 : 0.0);

    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            const uint8_t *pa = a.data() + (y * w + x) * bpp;
            const uint8_t *pb = b.data() + (y * w + x) * bpp;
            double d = 0.0;
            bool differs = false;
            if (fmt == 115 && bpp == 8) {
                uint16_t ha[4], hb[4];
                std::memcpy(ha, pa, 8); std::memcpy(hb, pb, 8);
                for (int c = 0; c < 4; ++c) {
                    float fa = fp16ToFloat(ha[c]), fb = fp16ToFloat(hb[c]);
                    if (std::isnan(fa) != std::isnan(fb)) { differs = true; d = 1e9; }
                    else if (!std::isnan(fa)) {
                        double cd = std::fabs((double)fa - (double)fb);
                        if (cd > d) d = cd;
                        if (cd > useTol) differs = true;
                    }
                }
            } else if (fmt == 65 && bpp == 4) {
                uint16_t ha[2], hb[2];
                std::memcpy(ha, pa, 4); std::memcpy(hb, pb, 4);
                for (int c = 0; c < 2; ++c) {
                    float fa = fp16ToFloat(ha[c]), fb = fp16ToFloat(hb[c]);
                    if (std::isnan(fa) != std::isnan(fb)) { differs = true; d = 1e9; }
                    else if (!std::isnan(fa)) {
                        double cd = std::fabs((double)fa - (double)fb);
                        if (cd > d) d = cd;
                        if (cd > useTol) differs = true;
                    }
                }
            } else if (fmt == 25 && bpp == 2) {
                uint16_t ha, hb;
                std::memcpy(&ha, pa, 2); std::memcpy(&hb, pb, 2);
                float fa = fp16ToFloat(ha), fb = fp16ToFloat(hb);
                if (std::isnan(fa) != std::isnan(fb)) { differs = true; d = 1e9; }
                else if (!std::isnan(fa)) {
                    d = std::fabs((double)fa - (double)fb);
                    if (d > useTol) differs = true;
                }
            } else if ((fmt == 80 || fmt == 81 || fmt == 70 || fmt == 71 || fmt == 1 || fmt == 10 || fmt == 30) && bpp >= 1) {
                for (size_t c = 0; c < bpp; ++c) {
                    double cd = std::fabs((double)pa[c] - (double)pb[c]);
                    if (cd > d) d = cd;
                    if (cd > useTol) differs = true;
                }
            } else if (fmt == 63 && bpp == 4) {
                uint16_t va[2], vb[2];
                std::memcpy(va, pa, 4); std::memcpy(vb, pb, 4);
                for (int c = 0; c < 2; ++c) {
                    double cd = std::fabs((double)va[c] - (double)vb[c]);
                    if (cd > d) d = cd;
                    if (cd > useTol) differs = true;
                }
            } else {
                if (std::memcmp(pa, pb, bpp) != 0) { differs = true; d = 1.0; }
            }
            if (d > st.maxDelta) st.maxDelta = d;
            if (differs) {
                if (st.diffPixels == 0) {
                    st.firstX = x; st.firstY = y;
                    st.firstA = formatPixel(pa, fmt, bpp);
                    st.firstB = formatPixel(pb, fmt, bpp);
                }
                if (x < st.minX) st.minX = x;
                if (y < st.minY) st.minY = y;
                if (x > st.maxX) st.maxX = x;
                if (y > st.maxY) st.maxY = y;
                ++st.diffPixels;
            }
        }
    }
    st.equal = (st.diffPixels == 0);
    return st;
}

static void printDiffLine(const std::string &label, const DiffStats &st, size_t w, size_t h, const std::string &fmtName) {
    if (!st.comparable) {
        std::printf("  %-24s %zux%zu %-14s NOT_COMPARABLE (%s)\n",
                    label.c_str(), w, h, fmtName.c_str(), st.note.c_str());
        return;
    }
    if (st.equal) {
        std::printf("  %-24s %zux%zu %-14s EQUAL (max_delta=%.4g)\n",
                    label.c_str(), w, h, fmtName.c_str(), st.maxDelta);
    } else {
        std::printf("  %-24s %zux%zu %-14s DIFF pixels=%zu/%zu bbox=(%zu,%zu)-(%zu,%zu) max_delta=%.4g first=(%zu,%zu) A=%s B=%s\n",
                    label.c_str(), w, h, fmtName.c_str(),
                    st.diffPixels, st.totalPixels,
                    st.minX, st.minY, st.maxX, st.maxY,
                    st.maxDelta, st.firstX, st.firstY,
                    st.firstA.c_str(), st.firstB.c_str());
    }
}

static int runCompare(const std::string &dirA, const std::string &dirB, double tol) {
    std::vector<ManifestRow> rowsA, rowsB;
    bool hasPassesA = loadPassesManifest(dirA + "/passes.txt", rowsA);
    bool hasPassesB = loadPassesManifest(dirB + "/passes.txt", rowsB);

    std::string firstDiff = "none";
    size_t firstDiffPixels = 0;
    std::string firstDiffBbox = "none";
    bool anyDiff = false;

    auto noteDiff = [&](const std::string &name, const DiffStats &st) {
        if (!st.equal) {
            anyDiff = true;
            if (firstDiff == "none") {
                firstDiff = name;
                firstDiffPixels = st.diffPixels;
                char bb[64];
                std::snprintf(bb, sizeof(bb), "(%zu,%zu)-(%zu,%zu)", st.minX, st.minY, st.maxX, st.maxY);
                firstDiffBbox = bb;
            }
        }
    };

    std::printf("clockprobe --compare\n  A=%s\n  B=%s\n  tol=%s\n",
                dirA.c_str(), dirB.c_str(), tol < 0 ? "default(0/0.01)" : std::to_string(tol).c_str());

    auto loadMetaWH = [](const std::string &path, size_t &w, size_t &h, NSUInteger &fmt, size_t &bpp) -> bool {
        std::ifstream in(path);
        if (!in) return false;
        std::string line;
        w = h = bpp = 0; fmt = 0;
        while (std::getline(in, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "width") w = (size_t)std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "height") h = (size_t)std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "format") fmt = (NSUInteger)std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "bpp") bpp = (size_t)std::strtoull(v.c_str(), nullptr, 10);
        }
        return w > 0 && h > 0 && bpp > 0;
    };

    // 1. Compare field.raw and rb_field.raw if present in both.
    for (const char *stem : {"field", "rb_field"}) {
        size_t wa = 0, ha = 0, bppa = 0, wb = 0, hb = 0, bppb = 0;
        NSUInteger fmta = 0, fmtb = 0;
        std::vector<uint8_t> fa, fb;
        if (loadMetaWH(dirA + "/" + stem + ".txt", wa, ha, fmta, bppa) &&
            loadMetaWH(dirB + "/" + stem + ".txt", wb, hb, fmtb, bppb) &&
            wa == wb && ha == hb && bppa == bppb &&
            readFileBytes(dirA + "/" + stem + ".raw", fa) &&
            readFileBytes(dirB + "/" + stem + ".raw", fb) &&
            fa.size() == fb.size()) {
            DiffStats st = compareRaw(fa, fb, wa, ha, fmta, bppa, tol);
            std::string label = std::string(stem) + ".raw";
            printDiffLine(label, st, wa, ha, formatInfo(fmta).name);
            noteDiff(label, st);
        }
    }

    // 2. Compare per-pass color0 dumps.
    if (hasPassesA && hasPassesB) {
        std::printf("Passes (A=%zu, B=%zu):\n", rowsA.size(), rowsB.size());
        if (rowsA.size() == rowsB.size()) {
            for (size_t i = 0; i < rowsA.size(); ++i) {
                const auto &ra = rowsA[i];
                const auto &rb = rowsB[i];
                std::string label = ra.file + "(f" + std::to_string(ra.frame) + ")";
                if (ra.width != rb.width || ra.height != rb.height || ra.format != rb.format) {
                    std::printf("  %-24s SHAPE_MISMATCH A=%zux%zu:%s B=%zux%zu:%s\n",
                                label.c_str(), ra.width, ra.height, ra.fmtName.c_str(),
                                rb.width, rb.height, rb.fmtName.c_str());
                    anyDiff = true;
                    if (firstDiff == "none") { firstDiff = label; firstDiffBbox = "shape_mismatch"; }
                    continue;
                }
                std::vector<uint8_t> ba, bb;
                if (!readFileBytes(dirA + "/" + ra.file, ba) || !readFileBytes(dirB + "/" + rb.file, bb)) {
                    std::printf("  %-24s MISSING_RAW\n", label.c_str());
                    continue;
                }
                DiffStats st = compareRaw(ba, bb, ra.width, ra.height, ra.format, ra.bpp, tol);
                printDiffLine(label, st, ra.width, ra.height, ra.fmtName);
                noteDiff(label, st);
            }
        } else {
            // Different pass counts (e.g. Mac compute blur vs Pad1 render blur):
            // align passes with matching (frame, width, height, format) & pipeline keyword.
            std::printf("  (Pass count differs: aligning by frame + geometry/format + role)\n");
            std::set<size_t> usedB;
            for (size_t i = 0; i < rowsA.size(); ++i) {
                const auto &ra = rowsA[i];
                int bestJ = -1;
                for (size_t j = 0; j < rowsB.size(); ++j) {
                    if (usedB.count(j)) continue;
                    const auto &rb = rowsB[j];
                    if (ra.frame == rb.frame && ra.width == rb.width && ra.height == rb.height &&
                        ra.format == rb.format && ra.mip == rb.mip) {
                        bool bothGlass = (ra.pipelines.find("glass_background") != std::string::npos) ==
                                         (rb.pipelines.find("glass_background") != std::string::npos);
                        if (bothGlass) { bestJ = (int)j; break; }
                    }
                }
                if (bestJ < 0) {
                    std::printf("  %-24s UNMATCHED_IN_B (%zux%zu %s %s)\n",
                                ra.file.c_str(), ra.width, ra.height, ra.fmtName.c_str(), ra.pipelines.c_str());
                    continue;
                }
                usedB.insert((size_t)bestJ);
                const auto &rb = rowsB[(size_t)bestJ];
                std::string label = ra.file + "<->" + rb.file + "(f" + std::to_string(ra.frame) + ")";
                std::vector<uint8_t> ba, bb;
                if (!readFileBytes(dirA + "/" + ra.file, ba) || !readFileBytes(dirB + "/" + rb.file, bb))
                    continue;
                DiffStats st = compareRaw(ba, bb, ra.width, ra.height, ra.format, ra.bpp, tol);
                printDiffLine(label, st, ra.width, ra.height, ra.fmtName);
                noteDiff(label, st);
            }
        }
    }

    // 3. Compare semantic glassBackground input checkpoints (extras.txt: mip0..N backdrop + SDF).
    std::map<std::string, ExtraRow> exA, exB;
    if (loadExtrasManifest(dirA + "/extras.txt", exA) && loadExtrasManifest(dirB + "/extras.txt", exB) &&
        !exA.empty() && !exB.empty()) {
        std::printf("Glass inputs (extras):\n");
        for (const auto &kv : exA) {
            auto it = exB.find(kv.first);
            if (it == exB.end()) {
                std::printf("  %-24s MISSING_IN_B\n", kv.first.c_str());
                continue;
            }
            const auto &ra = kv.second;
            const auto &rb = it->second;
            if (ra.width != rb.width || ra.height != rb.height || ra.format != rb.format) {
                std::printf("  %-24s SHAPE_MISMATCH A=%zux%zu:%s B=%zux%zu:%s\n",
                            kv.first.c_str(), ra.width, ra.height, ra.fmtName.c_str(),
                            rb.width, rb.height, rb.fmtName.c_str());
                continue;
            }
            std::vector<uint8_t> ba, bb;
            if (!readFileBytes(dirA + "/" + ra.file, ba) || !readFileBytes(dirB + "/" + rb.file, bb))
                continue;
            DiffStats st = compareRaw(ba, bb, ra.width, ra.height, ra.format, ra.bpp, tol);
            printDiffLine(kv.first, st, ra.width, ra.height, ra.fmtName);
            noteDiff(kv.first, st);
        }
    }

    // 4. Compare final.raw (and rb_final.raw if present).
    std::vector<uint8_t> fina, finb;
    if (readFileBytes(dirA + "/final.raw", fina) && readFileBytes(dirB + "/final.raw", finb) &&
        fina.size() == finb.size() && fina.size() == 960 * 540 * 4) {
        std::printf("Final image:\n");
        DiffStats st = compareRaw(fina, finb, 960, 540, 80, 4, tol);
        printDiffLine("final.raw", st, 960, 540, "BGRA8Unorm");
        noteDiff("final.raw", st);
    } else {
        std::printf("Final image: MISSING_OR_SIZE_MISMATCH\n");
        anyDiff = true;
    }
    std::vector<uint8_t> rbfa, rbfb;
    if (readFileBytes(dirA + "/rb_final.raw", rbfa) && readFileBytes(dirB + "/rb_final.raw", rbfb) &&
        rbfa.size() == rbfb.size() && rbfa.size() == 960 * 540 * 4) {
        DiffStats st = compareRaw(rbfa, rbfb, 960, 540, 80, 4, tol);
        printDiffLine("rb_final.raw", st, 960, 540, "BGRA8Unorm");
        noteDiff("rb_final.raw", st);
    }

    std::printf("RESULT: %s FIRST_DIFF=%s diff_pixels=%zu bbox=%s\n",
                anyDiff ? "DIFF" : "EQUAL", firstDiff.c_str(), firstDiffPixels, firstDiffBbox.c_str());
    return anyDiff ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::fprintf(stderr, "Usage:\n  %s [--dump] OUTDIR [--frames N]\n  %s --compare A B [--tol FLOAT]\n",
                         argv[0], argv[0]);
            return 2;
        }
        std::string cmd = argv[1];
        if (cmd == "--compare") {
            if (argc < 4) {
                std::fprintf(stderr, "Usage: %s --compare A B [--tol FLOAT]\n", argv[0]);
                return 2;
            }
            std::string dirA = argv[2], dirB = argv[3];
            double tol = -1.0;
            for (int i = 4; i < argc; ++i) {
                if (std::string(argv[i]) == "--tol" && i + 1 < argc)
                    tol = std::atof(argv[++i]);
            }
            return runCompare(dirA, dirB, tol);
        }

        std::string outDir;
        int numFrames = 2;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--dump" && i + 1 < argc) outDir = argv[++i];
            else if (a == "--frames" && i + 1 < argc) numFrames = std::max(1, std::atoi(argv[++i]));
            else if (outDir.empty()) outDir = a;
        }
        if (outDir.empty()) {
            std::fprintf(stderr, "FAIL: missing OUTDIR\n");
            return 2;
        }
        return runDump(outDir, numFrames);
    }
}
