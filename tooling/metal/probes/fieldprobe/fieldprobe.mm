/* SPDX-License-Identifier: MIT */
// fieldprobe: reproduces the macOS 27.3 login-clock RenderBox analytic path
// distance field (`path_distance_vertex`, TriangleStrip + UInt16 0xffff
// primitive restart) on Mac host and on A830 pads (installed or --bundle).
//
// Usage:
//   fieldprobe [--bundle <plugin .bundle, or the folder that holds this tree's>] [--out <dir> | <dir>]

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "NativeAdrenoABI.h"   // the plugin bundle's name

@interface NSObject (FieldProbeDirectInit)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

namespace {

static FILE *gLog = nullptr;
static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    if (gLog) {
        va_start(ap, fmt);
        vfprintf(gLog, fmt, ap);
        va_end(ap);
        fflush(gLog);
    }
}

static std::string sha256Hex(const void *data, size_t len) {
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)len, d);
    static const char hex[] = "0123456789abcdef";
    std::string out(CC_SHA256_DIGEST_LENGTH * 2, '0');
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out[i * 2] = hex[d[i] >> 4];
        out[i * 2 + 1] = hex[d[i] & 0xf];
    }
    return out;
}

static float halfToFloat(uint16_t h) {
    uint32_t s = (h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1fu;
    uint32_t m = h & 0x03ffu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) {
            f = s;
        } else {
            float v = ldexpf((float)m, -24);
            return s ? -v : v;
        }
    } else if (e == 31) {
        f = s | 0x7f800000u | (m << 13);
    } else {
        f = s | ((e + 112u) << 23) | (m << 13);
    }
    float out = 0.0f;
    memcpy(&out, &f, 4);
    return out;
}

static size_t bytesPerPixel(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatA8Unorm:
        return 1;
    case MTLPixelFormatR16Float:
    case MTLPixelFormatR16Unorm:
        return 2;
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatR32Float:
        return 4;
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG32Float:
        return 8;
    case MTLPixelFormatRGBA32Float:
        return 16;
    default:
        return 0;
    }
}

static void saveRGBA8PNG(const std::string &path, const uint8_t *rgba, size_t w, size_t h) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, rgba, w * h * 4, nullptr);
    CGImageRef img = CGImageCreate(
        w, h, 8, 32, w * 4, cs,
        (CGBitmapInfo)(kCGBitmapByteOrderDefault | kCGImageAlphaLast),
        prov, nullptr, false, kCGRenderingIntentDefault);
    if (img) {
        NSURL *url = [NSURL fileURLWithPath:@(path.c_str())];
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(
            (__bridge CFURLRef)url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
        if (dst) {
            CGImageDestinationAddImage(dst, img, nullptr);
            CGImageDestinationFinalize(dst);
            CFRelease(dst);
        }
        CGImageRelease(img);
    }
    CGDataProviderRelease(prov);
    CGColorSpaceRelease(cs);
}

// Convert captured raw bytes of a known format into RGBA8 for visual inspection.
static void decodeToRGBA8(const uint8_t *src, size_t w, size_t h, size_t bpr,
                          MTLPixelFormat fmt, std::vector<uint8_t> &rgba) {
    rgba.assign(w * h * 4, 0);
    auto clampU8 = [](float v) -> uint8_t {
        if (!isfinite(v)) return 255;
        if (v <= 0.0f) return 0;
        if (v >= 1.0f) return 255;
        return (uint8_t)lrintf(v * 255.0f);
    };
    for (size_t y = 0; y < h; ++y) {
        const uint8_t *row = src + y * bpr;
        for (size_t x = 0; x < w; ++x) {
            uint8_t *dst = &rgba[(y * w + x) * 4];
            if (fmt == MTLPixelFormatBGRA8Unorm || fmt == MTLPixelFormatBGRA8Unorm_sRGB) {
                dst[0] = row[x * 4 + 2];
                dst[1] = row[x * 4 + 1];
                dst[2] = row[x * 4 + 0];
                dst[3] = 255;
            } else if (fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB) {
                dst[0] = row[x * 4 + 0];
                dst[1] = row[x * 4 + 1];
                dst[2] = row[x * 4 + 2];
                dst[3] = 255;
            } else if (fmt == MTLPixelFormatBGR10A2Unorm) {
                uint32_t v = 0;
                memcpy(&v, row + x * 4, 4);
                // Metal BGR10A2Unorm: bits [0..9]=B, [10..19]=G, [20..29]=R, [30..31]=A
                float b = (float)(v & 0x3ffu) / 1023.0f;
                float g = (float)((v >> 10) & 0x3ffu) / 1023.0f;
                float r = (float)((v >> 20) & 0x3ffu) / 1023.0f;
                dst[0] = clampU8(r);
                dst[1] = clampU8(g);
                dst[2] = clampU8(b);
                dst[3] = 255;
            } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
                uint32_t v = 0;
                memcpy(&v, row + x * 4, 4);
                float r = (float)(v & 0x3ffu) / 1023.0f;
                float g = (float)((v >> 10) & 0x3ffu) / 1023.0f;
                float b = (float)((v >> 20) & 0x3ffu) / 1023.0f;
                dst[0] = clampU8(r);
                dst[1] = clampU8(g);
                dst[2] = clampU8(b);
                dst[3] = 255;
            } else if (fmt == MTLPixelFormatRGBA16Float) {
                const uint16_t *p = (const uint16_t *)(row + x * 8);
                float r = halfToFloat(p[0]);
                float g = halfToFloat(p[1]);
                float b = halfToFloat(p[2]);
                dst[0] = clampU8(r);
                dst[1] = clampU8(g);
                dst[2] = clampU8(b);
                dst[3] = 255;
            } else if (fmt == MTLPixelFormatR16Float) {
                const uint16_t *p = (const uint16_t *)(row + x * 2);
                uint8_t v = clampU8(halfToFloat(p[0]));
                dst[0] = v; dst[1] = v; dst[2] = v; dst[3] = 255;
            } else if (fmt == MTLPixelFormatRG16Float) {
                const uint16_t *p = (const uint16_t *)(row + x * 4);
                dst[0] = clampU8(halfToFloat(p[0]));
                dst[1] = clampU8(halfToFloat(p[1]));
                dst[2] = 0;
                dst[3] = 255;
            }
        }
    }
}

// --- Isolated bundle loader (--bundle PATH), matching brsprepro.mm ---
static id<MTLDevice> openIsolatedBundleDevice(const char *bundlePath) {
    setenv("PIANO_DIRECT_SHADER_CACHE", "0", 0);
    setenv("NATIVE_METAL_NO_SHADER_CACHE", "1", 0);
    setenv("PIANO_METAL_DIRECT_RENDER", "1", 0);

    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    if (!service)
        service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoA830"));
    if (!service)
        service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!service) {
        fprintf(stderr, "FAIL: no AGXAccelerator / PianoA830 / IOAccelerator IOKit service\n");
        return nil;
    }

    NSString *path = [[@(bundlePath) stringByExpandingTildeInPath] stringByStandardizingPath];
    NSString *nested = [path stringByAppendingPathComponent:@NATIVE_ADRENO_PLUGIN_NAME ".bundle"];
    if (![path hasSuffix:@".bundle"] && [[NSFileManager defaultManager] fileExistsAtPath:nested])
        path = nested;

    NSBundle *bundle = [NSBundle bundleWithPath:path];
    if (!bundle) {
        fprintf(stderr, "FAIL: NSBundle bundleWithPath:%s returned nil\n", path.UTF8String);
        IOObjectRelease(service);
        return nil;
    }
    NSError *err = nil;
    if (![bundle loadAndReturnError:&err]) {
        fprintf(stderr, "FAIL: NSBundle load %s: %s\n", path.UTF8String,
                err ? err.localizedDescription.UTF8String : "unknown");
        IOObjectRelease(service);
        return nil;
    }
    Class principal = [bundle principalClass];
    if (!principal) principal = NSClassFromString(@"NativeAdrenoMetalDevice");
    if (!principal) {
        fprintf(stderr, "FAIL: principal class NativeAdrenoMetalDevice missing in %s\n", path.UTF8String);
        IOObjectRelease(service);
        return nil;
    }
    id<MTLDevice> device = [[principal alloc] initWithAcceleratorPort:service];
    IOObjectRelease(service);
    if (!device) {
        fprintf(stderr, "FAIL: [%s initWithAcceleratorPort:0x%x] returned nil\n",
                class_getName(principal), service);
        return nil;
    }
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *img = _dyld_get_image_name(i);
        if (img && (strstr(img, "NativeAdrenoMetal") || strstr(img, "piano_a830")))
            logf("LOADED_IMAGE %s\n", img);
    }
    return device;
}

// --- Metal pass/draw tracer + per-pass color0 readback ---
struct DrawRecord {
    std::string pipe;
    bool indexed = false;
    uint32_t prim = 0;
    uint32_t count = 0;
    uint32_t instances = 1;
    uint32_t indexType = 0;
    uint32_t restartIndices = 0;
};

struct PassRecord {
    uint32_t index = 0;
    size_t width = 0;
    size_t height = 0;
    size_t bpr = 0;
    MTLPixelFormat format = MTLPixelFormatInvalid;
    MTLLoadAction loadAction = MTLLoadActionDontCare;
    std::vector<DrawRecord> draws;
    id<MTLBuffer> readback = nil;
    bool blitOk = false;
};

struct EncoderState {
    id<MTLCommandBuffer> cb = nil;
    id<MTLTexture> color0 = nil;
    std::shared_ptr<PassRecord> pass;
    std::string currentPipe = "?";
};

static std::mutex gLock;
static bool gTraceEnabled = false;
static id<MTLDevice> gTraceDevice = nil;
static std::map<const void *, std::string> gPipeNames;
static std::map<const void *, EncoderState> gEncoders;
static std::vector<std::shared_ptr<PassRecord>> gPasses;
static std::vector<id<MTLCommandBuffer>> gTrackedCBs;

static std::string pipeLabel(MTLRenderPipelineDescriptor *desc) {
    NSString *vs = desc.vertexFunction.name ?: @"?";
    NSString *fs = desc.fragmentFunction.name ?: @"none";
    return std::string(vs.UTF8String) + "/" + fs.UTF8String;
}

static uint32_t countRestartIndices(id<MTLBuffer> buf, NSUInteger offset, NSUInteger count, MTLIndexType type) {
    if (!buf || !buf.contents) return 0;
    size_t elem = (type == MTLIndexTypeUInt16) ? 2 : 4;
    if (offset > buf.length || count > (buf.length - offset) / elem) return 0;
    const uint8_t *p = (const uint8_t *)buf.contents + offset;
    uint32_t n = 0;
    if (type == MTLIndexTypeUInt16) {
        const uint16_t *u = (const uint16_t *)p;
        for (NSUInteger i = 0; i < count; ++i)
            if (u[i] == 0xFFFFu) ++n;
    } else {
        const uint32_t *u = (const uint32_t *)p;
        for (NSUInteger i = 0; i < count; ++i)
            if (u[i] == 0xFFFFFFFFu) ++n;
    }
    return n;
}

static IMP oNewPipe = nullptr;
static IMP oNewPipeRefl = nullptr;
static IMP oNewPipeAsync = nullptr;
static IMP oNewPipeAsyncRefl = nullptr;
static IMP oRenderEnc = nullptr;
static IMP oSetPipe = nullptr;
static IMP oDraw = nullptr;
static IMP oDrawInst = nullptr;
static IMP oDrawInstBase = nullptr;
static IMP oDrawIdx = nullptr;
static IMP oDrawIdxInst = nullptr;
static IMP oDrawIdxFull = nullptr;
static IMP oEndEnc = nullptr;
static IMP oCommit = nullptr;

static void recordPipe(id pso, MTLRenderPipelineDescriptor *desc) {
    if (!pso || !desc) return;
    std::lock_guard<std::mutex> lk(gLock);
    gPipeNames[(__bridge const void *)pso] = pipeLabel(desc);
}

static id tNewPipe(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, NSError **err) {
    id pso = ((id (*)(id, SEL, id, NSError **))oNewPipe)(self, _cmd, desc, err);
    recordPipe(pso, desc);
    return pso;
}
static id tNewPipeRefl(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opt,
                       MTLRenderPipelineReflection **refl, NSError **err) {
    id pso = ((id (*)(id, SEL, id, MTLPipelineOption, MTLRenderPipelineReflection **, NSError **))oNewPipeRefl)(
        self, _cmd, desc, opt, refl, err);
    recordPipe(pso, desc);
    return pso;
}
static void tNewPipeAsync(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc,
                          MTLNewRenderPipelineStateCompletionHandler handler) {
    std::string lbl = pipeLabel(desc);
    ((void (*)(id, SEL, id, MTLNewRenderPipelineStateCompletionHandler))oNewPipeAsync)(
        self, _cmd, desc, ^(id<MTLRenderPipelineState> pso, NSError *err) {
            if (pso) {
                std::lock_guard<std::mutex> lk(gLock);
                gPipeNames[(__bridge const void *)pso] = lbl;
            }
            if (handler) handler(pso, err);
        });
}
static void tNewPipeAsyncRefl(id self, SEL _cmd, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opt,
                              MTLNewRenderPipelineStateWithReflectionCompletionHandler handler) {
    std::string lbl = pipeLabel(desc);
    ((void (*)(id, SEL, id, MTLPipelineOption, MTLNewRenderPipelineStateWithReflectionCompletionHandler))oNewPipeAsyncRefl)(
        self, _cmd, desc, opt, ^(id<MTLRenderPipelineState> pso, MTLRenderPipelineReflection *refl, NSError *err) {
            if (pso) {
                std::lock_guard<std::mutex> lk(gLock);
                gPipeNames[(__bridge const void *)pso] = lbl;
            }
            if (handler) handler(pso, refl, err);
        });
}

static id tRenderEnc(id self, SEL _cmd, MTLRenderPassDescriptor *desc) {
    id enc = ((id (*)(id, SEL, id))oRenderEnc)(self, _cmd, desc);
    if (!enc) return nil;
    std::lock_guard<std::mutex> lk(gLock);
    if (!gTraceEnabled) return enc;
    auto pr = std::make_shared<PassRecord>();
    pr->index = (uint32_t)gPasses.size();
    id<MTLTexture> tex = desc.colorAttachments[0].texture;
    if (tex) {
        pr->width = tex.width;
        pr->height = tex.height;
        pr->format = tex.pixelFormat;
        pr->loadAction = desc.colorAttachments[0].loadAction;
    }
    gPasses.push_back(pr);
    EncoderState st;
    st.cb = (id<MTLCommandBuffer>)self;
    st.color0 = tex;
    st.pass = pr;
    gEncoders[(__bridge const void *)enc] = std::move(st);
    return enc;
}

static void tSetPipe(id self, SEL _cmd, id<MTLRenderPipelineState> pso) {
    ((void (*)(id, SEL, id))oSetPipe)(self, _cmd, pso);
    std::lock_guard<std::mutex> lk(gLock);
    auto it = gEncoders.find((__bridge const void *)self);
    if (it != gEncoders.end()) {
        auto pit = gPipeNames.find((__bridge const void *)pso);
        it->second.currentPipe = (pit != gPipeNames.end()) ? pit->second : "?";
    }
}

static thread_local int gDrawDepth = 0;

static void logDrawRec(id enc, bool indexed, MTLPrimitiveType prim, NSUInteger count, NSUInteger inst,
                       MTLIndexType idxType, id<MTLBuffer> idxBuf, NSUInteger idxOff) {
    if (gDrawDepth > 0) return;
    std::lock_guard<std::mutex> lk(gLock);
    auto it = gEncoders.find((__bridge const void *)enc);
    if (it == gEncoders.end() || !it->second.pass) return;
    DrawRecord d;
    d.pipe = it->second.currentPipe;
    d.indexed = indexed;
    d.prim = (uint32_t)prim;
    d.count = (uint32_t)count;
    d.instances = (uint32_t)inst;
    d.indexType = (uint32_t)idxType;
    if (indexed) d.restartIndices = countRestartIndices(idxBuf, idxOff, count, idxType);
    it->second.pass->draws.push_back(std::move(d));
}

static void tDraw(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger s, NSUInteger c) {
    logDrawRec(self, false, p, c, 1, MTLIndexTypeUInt16, nil, 0);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger))oDraw)(self, _cmd, p, s, c);
    --gDrawDepth;
}
static void tDrawInst(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger s, NSUInteger c, NSUInteger i) {
    logDrawRec(self, false, p, c, i, MTLIndexTypeUInt16, nil, 0);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger))oDrawInst)(self, _cmd, p, s, c, i);
    --gDrawDepth;
}
static void tDrawInstBase(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger s, NSUInteger c, NSUInteger i, NSUInteger bi) {
    logDrawRec(self, false, p, c, i, MTLIndexTypeUInt16, nil, 0);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))oDrawInstBase)(self, _cmd, p, s, c, i, bi);
    --gDrawDepth;
}
static void tDrawIdx(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger c, MTLIndexType t, id<MTLBuffer> b, NSUInteger o) {
    logDrawRec(self, true, p, c, 1, t, b, o);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger))oDrawIdx)(self, _cmd, p, c, t, b, o);
    --gDrawDepth;
}
static void tDrawIdxInst(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger c, MTLIndexType t, id<MTLBuffer> b, NSUInteger o, NSUInteger i) {
    logDrawRec(self, true, p, c, i, t, b, o);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger))oDrawIdxInst)(self, _cmd, p, c, t, b, o, i);
    --gDrawDepth;
}
static void tDrawIdxFull(id self, SEL _cmd, MTLPrimitiveType p, NSUInteger c, MTLIndexType t, id<MTLBuffer> b, NSUInteger o, NSUInteger i, NSInteger bv, NSUInteger bi) {
    logDrawRec(self, true, p, c, i, t, b, o);
    ++gDrawDepth;
    ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, MTLIndexType, id, NSUInteger, NSUInteger, NSInteger, NSUInteger))oDrawIdxFull)(self, _cmd, p, c, t, b, o, i, bv, bi);
    --gDrawDepth;
}

static void tEndEnc(id self, SEL _cmd) {
    ((void (*)(id, SEL))oEndEnc)(self, _cmd);
    EncoderState st;
    {
        std::lock_guard<std::mutex> lk(gLock);
        auto it = gEncoders.find((__bridge const void *)self);
        if (it == gEncoders.end()) return;
        st = std::move(it->second);
        gEncoders.erase(it);
    }
    if (!st.color0 || !st.cb || !st.pass) return;
    size_t bpp = bytesPerPixel(st.color0.pixelFormat);
    if (!bpp || st.color0.width == 0 || st.color0.height == 0 || st.color0.width > 2048 || st.color0.height > 2048)
        return;
    // Only blit if texture isn't memoryless
    if (st.color0.storageMode == MTLStorageModeMemoryless) return;
    size_t bpr = ((st.color0.width * bpp) + 255) & ~size_t(255);
    size_t total = bpr * st.color0.height;
    id<MTLBuffer> rb = [gTraceDevice newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!rb) return;
    id<MTLBlitCommandEncoder> blit = [st.cb blitCommandEncoder];
    if (blit) {
        [blit copyFromTexture:st.color0
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(st.color0.width, st.color0.height, 1)
                     toBuffer:rb
            destinationOffset:0
       destinationBytesPerRow:bpr
     destinationBytesPerImage:total];
        [blit endEncoding];
        st.pass->bpr = bpr;
        st.pass->readback = rb;
        st.pass->blitOk = true;
    }
}

static void tCommit(id self, SEL _cmd) {
    {
        std::lock_guard<std::mutex> lk(gLock);
        if (gTraceEnabled) gTrackedCBs.push_back((id<MTLCommandBuffer>)self);
    }
    ((void (*)(id, SEL))oCommit)(self, _cmd);
}

static void swiz(Class cls, SEL sel, IMP fn, IMP *orig) {
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return;
    *orig = method_setImplementation(m, fn);
}

static void installTracer(id<MTLDevice> dev) {
    gTraceDevice = dev;
    id<MTLCommandQueue> q = [dev newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:16 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    Class dc = [dev class], cc = [cb class], ec = [enc class];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    swiz(dc, @selector(newRenderPipelineStateWithDescriptor:error:), (IMP)tNewPipe, &oNewPipe);
    swiz(dc, @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:), (IMP)tNewPipeRefl, &oNewPipeRefl);
    swiz(dc, @selector(newRenderPipelineStateWithDescriptor:completionHandler:), (IMP)tNewPipeAsync, &oNewPipeAsync);
    swiz(dc, @selector(newRenderPipelineStateWithDescriptor:options:completionHandler:), (IMP)tNewPipeAsyncRefl, &oNewPipeAsyncRefl);
    swiz(cc, @selector(renderCommandEncoderWithDescriptor:), (IMP)tRenderEnc, &oRenderEnc);
    swiz(cc, @selector(commit), (IMP)tCommit, &oCommit);
    swiz(ec, @selector(setRenderPipelineState:), (IMP)tSetPipe, &oSetPipe);
    swiz(ec, @selector(drawPrimitives:vertexStart:vertexCount:), (IMP)tDraw, &oDraw);
    swiz(ec, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:), (IMP)tDrawInst, &oDrawInst);
    swiz(ec, @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:), (IMP)tDrawInstBase, &oDrawInstBase);
    swiz(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:), (IMP)tDrawIdx, &oDrawIdx);
    swiz(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:), (IMP)tDrawIdxInst, &oDrawIdxInst);
    swiz(ec, @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:), (IMP)tDrawIdxFull, &oDrawIdxFull);
    swiz(ec, @selector(endEncoding), (IMP)tEndEnc, &oEndEnc);
}

static void waitTrackedCBs() {
    std::vector<id<MTLCommandBuffer>> cbs;
    {
        std::lock_guard<std::mutex> lk(gLock);
        cbs.swap(gTrackedCBs);
    }
    for (id<MTLCommandBuffer> cb : cbs)
        [cb waitUntilCompleted];
}

// Build a real vector CGPath for "4:47" centered in WxH (608x226) using CoreText bold UI glyph outlines.
static CGPathRef createClockGlyphPath(size_t W, size_t H) {
    CTFontRef base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 220.0, nullptr);
    CTFontRef font = base ? CTFontCreateCopyWithSymbolicTraits(base, 220.0, nullptr, kCTFontBoldTrait, kCTFontBoldTrait) : nullptr;
    if (base) CFRelease(base);
    if (!font) font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), 220.0, nullptr);
    NSAttributedString *as = [[NSAttributedString alloc] initWithString:@"4:47" attributes:@{
        (__bridge NSString *)kCTFontAttributeName: (__bridge id)font
    }];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);
    CFArrayRef runs = CTLineGetGlyphRuns(line);

    CGMutablePathRef raw = CGPathCreateMutable();
    CFIndex runCount = CFArrayGetCount(runs);
    for (CFIndex r = 0; r < runCount; ++r) {
        CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, r);
        CFIndex n = CTRunGetGlyphCount(run);
        std::vector<CGGlyph> glyphs(n);
        std::vector<CGPoint> pos(n);
        CTRunGetGlyphs(run, CFRangeMake(0, n), glyphs.data());
        CTRunGetPositions(run, CFRangeMake(0, n), pos.data());
        CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        if (!rf) rf = font;
        for (CFIndex i = 0; i < n; ++i) {
            CGPathRef gp = CTFontCreatePathForGlyph(rf, glyphs[i], nullptr);
            if (gp) {
                CGAffineTransform t = CGAffineTransformMakeTranslation(pos[i].x, pos[i].y);
                CGPathAddPath(raw, &t, gp);
                CGPathRelease(gp);
            }
        }
    }
    CFRelease(line);
    CFRelease(font);

    // Center & flip Y so glyphs sit upright in RenderBox's Y-down 608x226 coordinate space,
    // leaving ~40 px exterior margin on all sides (matching loginwindow's 594x226 / 640x256).
    CGRect bb = CGPathGetPathBoundingBox(raw);
    double tx = ((double)W - bb.size.width) * 0.5 - bb.origin.x;
    // Flip Y around midpoint of H
    CGAffineTransform flip = CGAffineTransformMake(
        1.0, 0.0,
        0.0, -1.0,
        tx,
        ((double)H + bb.size.height) * 0.5 + bb.origin.y);
    CGPathRef centered = CGPathCreateCopyByTransformingPath(raw, &flip);
    CGPathRelease(raw);
    return centered;
}

// --- Workload 1: Real RenderBox analytic path distance field ("4:47", flags=0x804) ---
static void runRenderBoxField(id<MTLDevice> device, const std::string &outDir) {
    void *rb = dlopen("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", RTLD_LAZY);
    if (!rb) {
        logf("RB_ERR: dlopen RenderBox failed: %s\n", dlerror() ?: "?");
        return;
    }
    Class rbDeviceCls = NSClassFromString(@"RBDevice");
    Class rbListCls = NSClassFromString(@"RBDisplayList");
    Class rbSurfCls = NSClassFromString(@"RBSurface");
    Class rbShapeCls = NSClassFromString(@"RBShape");
    Class rbFillCls = NSClassFromString(@"RBFill");
    if (!rbDeviceCls || !rbListCls || !rbSurfCls || !rbShapeCls || !rbFillCls) {
        logf("RB_ERR: missing RenderBox classes\n");
        return;
    }

    const size_t W = 608, H = 226;
    id rbDev = ((id (*)(id, SEL, id))objc_msgSend)([rbDeviceCls alloc], sel_registerName("initWithDevice:"), device);
    if (!rbDev) {
        logf("RB_ERR: initWithDevice returned nil\n");
        return;
    }

    CGPathRef glyphPath = createClockGlyphPath(W, H);
    CGRect gbb = CGPathGetPathBoundingBox(glyphPath);
    logf("RB_GLYPH_PATH: bounds=(%.1f,%.1f,%.1f,%.1f) in %zux%zu\n",
         gbb.origin.x, gbb.origin.y, gbb.size.width, gbb.size.height, W, H);

    id dl = [rbListCls new];
    ((void (*)(id, SEL, CGRect))objc_msgSend)(dl, sel_registerName("setContentRect:"), CGRectMake(0, 0, (CGFloat)W, (CGFloat)H));
    ((void (*)(id, SEL, double))objc_msgSend)(dl, sel_registerName("setDeviceScale:"), 1.0);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(dl, sel_registerName("setLinearColors:"), YES);

    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("save"));
    // flags = 0x804: format=2 (distance + gradient RGBA), edges=4 (0x800 = analytic vector path
    // distance via RB::Path::Renderer::resolve -> path_distance_vertex TriangleStrip + 0xffff restart).
    ((void (*)(id, SEL, double, double, double, uint32_t))objc_msgSend)(
        dl, sel_registerName("addDistanceFilterWithZeroDistance:oneDistance:scale:flags:"),
        24.0, -24.0, 1.0, 0x804u);
    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("beginLayer"));

    id shape = [rbShapeCls new];
    ((void (*)(id, SEL, CGPathRef))objc_msgSend)(shape, sel_registerName("setPath:"), glyphPath);
    // renderingMode=3 (analytic path distance) + renderingModeArgument=24.0 (distance radius):
    // matches loginwindow's exact RB::Path::Renderer::resolve path:
    //   1) expands ROI by radius (24px around every glyph),
    //   2) sets w27=0 -> path_distance_vertex (TriangleStrip, count=64, 12x 0xffff restarts)
    //      + path_interior_vertex (Triangle, count=63) + accumulator_color_fragment,
    //      with NO stencil-only AA edge pass.
    if ([shape respondsToSelector:sel_registerName("setRenderingMode:")])
        ((void (*)(id, SEL, int32_t))objc_msgSend)(shape, sel_registerName("setRenderingMode:"), 3);
    if ([shape respondsToSelector:sel_registerName("setRenderingModeArgument:")])
        ((void (*)(id, SEL, double))objc_msgSend)(shape, sel_registerName("setRenderingModeArgument:"), 24.0);
    id fill = [rbFillCls new];
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB);
    const CGFloat white[4] = {1.0, 1.0, 1.0, 1.0};
    CGColorRef wc = CGColorCreate(cs, white);
    ((void (*)(id, SEL, CGColorRef))objc_msgSend)(fill, sel_registerName("setCGColor:"), wc);
    ((void (*)(id, SEL, id, id, float, int32_t))objc_msgSend)(
        dl, sel_registerName("drawShape:fill:alpha:blendMode:"), shape, fill, 1.0f, 0);
    CGColorRelease(wc);
    CGColorSpaceRelease(cs);

    ((void (*)(id, SEL, float, int32_t))objc_msgSend)(
        dl, sel_registerName("drawLayerWithAlpha:blendMode:"), 1.0f, 0);
    ((void (*)(id, SEL))objc_msgSend)(dl, sel_registerName("restore"));

    // Select the first colorMode that yields BGR10A2Unorm (90, loginwindow's exact
    // output format) or RGBA16Float (115, forcing RGBA16Float working passes matching
    // loginwindow), falling back to linear BGRA8/RGBA8.
    int32_t colorMode = 0;
    MTLPixelFormat chosenFmt = MTLPixelFormatInvalid;
    SEL pfSel = sel_registerName("pixelFormatForColorMode:displayList:flags:");
    if ([rbDev respondsToSelector:pfSel]) {
        for (int32_t m = 0; m < 16; ++m) {
            MTLPixelFormat pf = (MTLPixelFormat)((NSUInteger (*)(id, SEL, int32_t, id, uint32_t))objc_msgSend)(
                rbDev, pfSel, m, dl, 0u);
            if (pf != 0 && m < 8)
                logf("RB_COLORMODE %d -> fmt=%lu\n", m, (unsigned long)pf);
            if (pf == MTLPixelFormatBGR10A2Unorm && chosenFmt != MTLPixelFormatBGR10A2Unorm) {
                colorMode = m;
                chosenFmt = pf;
            } else if (pf == MTLPixelFormatRGBA16Float &&
                       chosenFmt != MTLPixelFormatBGR10A2Unorm &&
                       chosenFmt != MTLPixelFormatRGBA16Float) {
                colorMode = m;
                chosenFmt = pf;
            } else if (chosenFmt == MTLPixelFormatInvalid &&
                       (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatRGBA8Unorm)) {
                colorMode = m;
                chosenFmt = pf;
            }
        }
    }

    size_t passStart = 0;
    {
        std::lock_guard<std::mutex> lk(gLock);
        passStart = gPasses.size();
        gTraceEnabled = true;
    }

    id surf = [rbSurfCls new];
    ((void (*)(id, SEL, int32_t))objc_msgSend)(surf, sel_registerName("setColorMode:"), colorMode);
    ((void (*)(id, SEL, CGSize))objc_msgSend)(surf, sel_registerName("setSize:"), CGSizeMake((CGFloat)W, (CGFloat)H));
    ((void (*)(id, SEL, double))objc_msgSend)(surf, sel_registerName("setScale:"), 1.0);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(surf, sel_registerName("setClearsBackground:"), YES);
    ((void (*)(id, SEL, id))objc_msgSend)(surf, sel_registerName("setDisplayList:"), dl);
    BOOL updated = ((BOOL (*)(id, SEL, id))objc_msgSend)(surf, sel_registerName("updateUsingDevice:"), rbDev);
    waitTrackedCBs();
    {
        std::lock_guard<std::mutex> lk(gLock);
        gTraceEnabled = false;
    }

    std::vector<std::shared_ptr<PassRecord>> rbPasses;
    {
        std::lock_guard<std::mutex> lk(gLock);
        for (size_t i = passStart; i < gPasses.size(); ++i)
            rbPasses.push_back(gPasses[i]);
    }
    logf("RB_RESULT: updated=%d colorMode=%d targetFmt=%lu passes=%zu\n",
         (int)updated, colorMode, (unsigned long)chosenFmt, rbPasses.size());

    bool sawPathDistanceStrip = false;
    for (size_t pi = 0; pi < rbPasses.size(); ++pi) {
        const auto &p = rbPasses[pi];
        logf("RB_PASS %zu: %zux%zu fmt=%lu load=%lu draws=%zu blitOk=%d\n",
             pi, p->width, p->height, (unsigned long)p->format,
             (unsigned long)p->loadAction, p->draws.size(), (int)p->blitOk);
        for (size_t di = 0; di < p->draws.size(); ++di) {
            const auto &d = p->draws[di];
            logf("  draw %zu: pipe=%s indexed=%d prim=%u count=%u inst=%u idxType=%u restarts=%u\n",
                 di, d.pipe.c_str(), (int)d.indexed, d.prim, d.count, d.instances, d.indexType, d.restartIndices);
            if (d.indexed && d.prim == 4 && d.count == 64 && d.restartIndices > 0)
                sawPathDistanceStrip = true;
        }
        if (p->blitOk && p->readback && p->readback.contents) {
            const uint8_t *raw = (const uint8_t *)p->readback.contents;
            std::vector<uint8_t> rgba;
            decodeToRGBA8(raw, p->width, p->height, p->bpr, p->format, rgba);
            char pngName[128];
            snprintf(pngName, sizeof(pngName), "%s/rb_pass%zu_%zux%zu_f%lu.png",
                     outDir.c_str(), pi, p->width, p->height, (unsigned long)p->format);
            saveRGBA8PNG(pngName, rgba.data(), p->width, p->height);

            // Save raw tightly packed bytes for final pass and for pass 0 (path_distance)
            if (pi == 0 || pi + 1 == rbPasses.size()) {
                size_t bpp = bytesPerPixel(p->format);
                std::vector<uint8_t> tight(p->width * p->height * bpp);
                for (size_t y = 0; y < p->height; ++y)
                    memcpy(tight.data() + y * p->width * bpp, raw + y * p->bpr, p->width * bpp);
                std::string sha = sha256Hex(tight.data(), tight.size());
                const char *tag = (pi == 0) ? "rb_pass0" : "rb_final";
                std::string rawPath = outDir + "/" + tag + ".raw";
                if (FILE *f = fopen(rawPath.c_str(), "wb")) {
                    fwrite(tight.data(), 1, tight.size(), f);
                    fclose(f);
                }
                // Quantitative exterior-streak check:
                // Evaluate pixels outside the glyph bounding box (x < gbb_x - 16 OR y > gbb_max_y + 16)
                // AND between the glyphs and NDC (-2, -2) (bottom-left of the pass), plus inter-glyph
                // holes where true distance is saturated (zero on clean Mac).
                // On both pass 0 (pre-blur) and final pass, compare against the clean upper-right corner.
                if (p->width >= 64 && p->height >= 64) {
                    auto readR = [&](size_t x, size_t y) -> float {
                        const uint8_t *q = raw + y * p->bpr;
                        if (p->format == MTLPixelFormatRGBA16Float) {
                            const uint16_t *h = (const uint16_t *)(q + x * 8);
                            return halfToFloat(h[0]);
                        } else if (p->format == MTLPixelFormatBGR10A2Unorm) {
                            uint32_t v = 0; memcpy(&v, q + x * 4, 4);
                            return (float)((v >> 20) & 0x3ffu) / 1023.0f;
                        } else if (p->format == MTLPixelFormatBGRA8Unorm || p->format == MTLPixelFormatBGRA8Unorm_sRGB) {
                            return (float)q[x * 4 + 2] / 255.0f;
                        } else if (p->format == MTLPixelFormatRGBA8Unorm || p->format == MTLPixelFormatRGBA8Unorm_sRGB) {
                            return (float)q[x * 4 + 0] / 255.0f;
                        }
                        return 0.0f;
                    };
                    // Top-left (4,4) of "4:47" is always pure background exterior (0.0);
                    // measure total non-zero pixels plus the empty lower-left / inter-glyph zones
                    // where missing primitive restart shoots diagonal streaks toward NDC (-2,-2).
                    float refR = readR(4, 4);
                    size_t totalNonRef = 0, topLeftCorrupt = 0, midGapCorrupt = 0;
                    // Top-left empty triangle of '4': x in [2..45], y in [2..45]
                    // Gap below '7' crossbar: x in [p->width*3/4 .. p->width*3/4 + 30], y in [p->height*2/3 .. p->height-4]
                    for (size_t y = 2; y < p->height - 2; ++y) {
                        for (size_t x = 2; x < p->width - 2; ++x) {
                            float v = readR(x, y);
                            float d = fabsf(v - refR);
                            if (d > 0.02f) ++totalNonRef;
                            if (x < 45 && y < 45 && d > 0.02f) ++topLeftCorrupt;
                            if (p->width < W && x >= p->width / 3 - 8 && x < p->width / 3 + 8 &&
                                y >= p->height - 24 && y < p->height - 4 && d > 0.02f)
                                ++midGapCorrupt;
                        }
                    }
                    logf("METRIC %s: %zux%zu fmt=%lu sha256=%s refR=%.4f totalNonRef=%zu topLeftCorrupt=%zu midGapCorrupt=%zu\n",
                         tag, p->width, p->height, (unsigned long)p->format, sha.c_str(), refR, totalNonRef, topLeftCorrupt, midGapCorrupt);
                }
            }
        }
    }
    logf("RB_PATH_DISTANCE_STRIP_HIT=%d\n", (int)sawPathDistanceStrip);
    CGPathRelease(glyphPath);
}

// --- Workload 2: Direct Metal TriangleStrip + 0xffff restart micro-test (256x128 RGBA16F) ---
static void runMicroStripRestart(id<MTLDevice> device, const std::string &outDir) {
    static NSString *const kSrc = @R"(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float4 color;
};

vertex VOut vs_strip(uint vid [[vertex_id]]) {
    // 2 quads on the right half (x in [0.25..0.85] NDC -> pixels [160..236]):
    //   quad 0: vid 0..3 (upper right)
    //   quad 1: vid 4..7 (lower right)
    // Out-of-bounds vid (e.g. 0xffff if primitive restart is OFF!) emits (-2, -2, 0, 1)
    // matching RenderBox path_distance_vertex.
    VOut o;
    if (vid >= 8u) {
        o.pos = float4(-2.0, -2.0, 0.0, 1.0);
        o.color = float4(1.0, 0.0, 0.0, 1.0);
        return o;
    }
    uint q = vid >> 2;
    uint c = vid & 3u;
    float x0 = (q == 0u) ? 0.25 : 0.35;
    float x1 = (q == 0u) ? 0.75 : 0.85;
    float y0 = (q == 0u) ? 0.20 : -0.70;
    float y1 = (q == 0u) ? 0.70 : -0.20;
    float x = (c & 2u) ? x1 : x0;
    float y = (c & 1u) ? y1 : y0;
    o.pos = float4(x, y, 0.0, 1.0);
    o.color = float4(0.0, 1.0, 0.0, 1.0);
    return o;
}

fragment float4 fs_strip(VOut in [[stage_in]]) {
    return in.color;
}
)";
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:kSrc options:nil error:&err];
    if (!lib) {
        logf("MICRO_ERR: compile failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
        return;
    }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_strip"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) {
        logf("MICRO_ERR: pipeline failed: %s\n", err ? err.localizedDescription.UTF8String : "?");
        return;
    }

    const size_t W = 256, H = 128;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td];

    // 2 quads separated by 0xFFFF primitive restart in a TriangleStrip!
    const uint16_t indices[9] = {0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7};
    id<MTLBuffer> ib = [device newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];

    size_t bpr = W * 8;
    id<MTLBuffer> rb = [device newBufferWithLength:bpr * H options:MTLResourceStorageModeShared];

    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = tex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:pso];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                    indexCount:9
                     indexType:MTLIndexTypeUInt16
                   indexBuffer:ib
             indexBufferOffset:0];
    [enc endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex
              sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(W, H, 1)
                 toBuffer:rb destinationOffset:0
   destinationBytesPerRow:bpr destinationBytesPerImage:bpr * H];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    const uint8_t *raw = (const uint8_t *)rb.contents;
    std::vector<uint8_t> rgba;
    decodeToRGBA8(raw, W, H, bpr, MTLPixelFormatRGBA16Float, rgba);
    saveRGBA8PNG(outDir + "/micro_strip.png", rgba.data(), W, H);

    size_t leftNonZero = 0, greenPx = 0, redPx = 0;
    for (size_t y = 0; y < H; ++y) {
        const uint16_t *row = (const uint16_t *)(raw + y * bpr);
        for (size_t x = 0; x < W; ++x) {
            float r = halfToFloat(row[x * 4 + 0]);
            float g = halfToFloat(row[x * 4 + 1]);
            if (x < 140 && (r > 0.01f || g > 0.01f)) ++leftNonZero;
            if (r > 0.05f) ++redPx;
            if (g > 0.5f && r < 0.05f) ++greenPx;
        }
    }
    logf("MICRO_RESTART: greenPx=%zu redPx=%zu leftHalfCorruptPx=%zu (expected 0)\n",
         greenPx, redPx, leftNonZero);
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        std::string bundlePath;
        std::string outDir;
        bool alsoSystemBefore = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                bundlePath = argv[++i];
            } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
                outDir = argv[++i];
            } else if (strcmp(argv[i], "--also-system-before") == 0) {
                alsoSystemBefore = true;
            } else if (argv[i][0] != '-') {
                outDir = argv[i];
            }
        }
        if (outDir.empty()) {
            fprintf(stderr, "Usage: fieldprobe [--bundle <plugin .bundle or its folder>] [--also-system-before] [--out <dir> | <dir>]\n");
            return 2;
        }
        mkdir(outDir.c_str(), 0755);

        // Optional clean child-process baseline run on the installed system driver
        // BEFORE this process loads --bundle (avoids any ObjC class collision).
        if (alsoSystemBefore && !bundlePath.empty()) {
            std::string beforeDir = outDir + "/before";
            mkdir(beforeDir.c_str(), 0755);
            char *childArgv[] = {
                argv[0],
                const_cast<char *>("--out"),
                const_cast<char *>(beforeDir.c_str()),
                nullptr
            };
            pid_t pid = 0;
            int sp = posix_spawn(&pid, argv[0], nullptr, nullptr, childArgv, environ);
            if (sp == 0 && pid > 0) {
                int st = 0;
                waitpid(pid, &st, 0);
                fprintf(stdout, "SYSTEM_BEFORE_CHILD: exit=%d dir=%s\n",
                        WIFEXITED(st) ? WEXITSTATUS(st) : -1, beforeDir.c_str());
                fflush(stdout);
            } else {
                fprintf(stderr, "WARN: posix_spawn system-before failed (%d)\n", sp);
            }
        }

        std::string logPath = outDir + "/summary.txt";
        gLog = fopen(logPath.c_str(), "w");

        id<MTLDevice> device = nil;
        if (!bundlePath.empty()) {
            logf("DEVICE_MODE: isolated --bundle %s\n", bundlePath.c_str());
            device = openIsolatedBundleDevice(bundlePath.c_str());
        } else {
            logf("DEVICE_MODE: MTLCreateSystemDefaultDevice\n");
            device = MTLCreateSystemDefaultDevice();
        }
        if (!device) {
            logf("FAIL: no Metal device\n");
            if (gLog) fclose(gLog);
            return 1;
        }
        logf("DEVICE_NAME: %s\n", device.name ? device.name.UTF8String : "?");

        installTracer(device);
        runMicroStripRestart(device, outDir);
        runRenderBoxField(device, outDir);

        if (gLog) fclose(gLog);
        return 0;
    }
}
