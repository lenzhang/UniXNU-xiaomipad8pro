/* SPDX-License-Identifier: MIT */
// Where does the picture of a software-decoded H.264 frame get lost? Decodes a clip made here, in VideoToolbox's SOFTWARE
// decoder, then takes the frames through each path an app can use, one at a time, and reads every result back.
//
// usage: swdecode-probe [WIDTH HEIGHT]     (default: 640 360, then 1920 1080, then 1080 1920)
// exit 0: every row PASS. 1: a row is not. 2: the probe itself could not run.
//
// The clip is I_PCM macroblocks: every sample is ours and the decoded value is exact, so nothing here compares by eye.
// Each path takes a frame of its own that no CPU has read (a CPU read first could hide a cache fault), and every frame
// has another pattern, so a stale frame is WRONG and not PASS. Public API only (one row names a pixel format by its number);
// no window, no file. After the decoder's frames come surfaces made here, whose rows and planes do not lie at multiples of
// 64 bytes, and surfaces that a second process of this probe writes while this one reads them.
#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/sysctl.h>

enum { BLOCK = 32, FRAMES = 19 };

// ---- The clip

static void pattern(int f, int x, int y, int out[3])
{
    const int bx = x / BLOCK, by = y / BLOCK;
    out[0] = 60 + (bx * 37 + by * 59 + f * 23) % 150;
    out[1] = 100 + (bx * 29 + by * 13 + f * 7) % 56;
    out[2] = 100 + (bx * 11 + by * 31 + f * 17) % 56;
}

typedef struct { NSMutableData *bytes; unsigned bits, count; } Writer;
static void put(Writer *w, unsigned n, uint32_t v)
{
    while (n--) {
        w->bits = w->bits << 1 | ((v >> n) & 1);
        if (++w->count == 8) {
            const uint8_t b = (uint8_t)w->bits;
            [w->bytes appendBytes:&b length:1];
            w->bits = w->count = 0;
        }
    }
}
static void ue(Writer *w, uint32_t v)
{
    unsigned n = 0;
    while ((v + 1) >> (n + 1))
        ++n;
    put(w, n, 0);
    put(w, n + 1, v + 1);
}
static NSData *finish(Writer *w, uint8_t header)
{
    put(w, 1, 1);
    while (w->count)
        put(w, 1, 0);
    // Emulation prevention.
    const uint8_t *p = w->bytes.bytes;
    NSMutableData *out = [NSMutableData dataWithBytes:&header length:1];
    NSUInteger from = 0, zeros = 0;
    for (NSUInteger i = 0; i < w->bytes.length; ++i) {
        if (zeros >= 2 && p[i] <= 3) {
            const uint8_t three = 3;
            [out appendBytes:p + from length:i - from];
            [out appendBytes:&three length:1];
            from = i;
            zeros = 0;
        }
        zeros = p[i] ? 0 : zeros + 1;
    }
    [out appendBytes:p + from length:w->bytes.length - from];
    return out;
}

static NSData *sequence(int width, int height)
{
    const int mw = (width + 15) / 16, mh = (height + 15) / 16;
    Writer w = {[NSMutableData data], 0, 0};
    put(&w, 8, 100), put(&w, 8, 0), put(&w, 8, 42);         // High, level 4.2, as stock clips are
    ue(&w, 0), ue(&w, 1), ue(&w, 0), ue(&w, 0), put(&w, 2, 0);
    ue(&w, 0), ue(&w, 2), ue(&w, 1), put(&w, 1, 0);         // frame_num of 4 bits, output in decode order, one reference
    ue(&w, mw - 1), ue(&w, mh - 1), put(&w, 2, 3);
    const int right = (mw * 16 - width) / 2, bottom = (mh * 16 - height) / 2;
    put(&w, 1, right || bottom);
    if (right || bottom)
        ue(&w, 0), ue(&w, right), ue(&w, 0), ue(&w, bottom);
    put(&w, 1, 1), put(&w, 2, 0);                           // VUI: BT.709, video range, no reordering
    put(&w, 1, 1), put(&w, 3, 5), put(&w, 1, 0), put(&w, 1, 1), put(&w, 8, 1), put(&w, 8, 1), put(&w, 8, 1);
    put(&w, 5, 0);
    put(&w, 1, 1), put(&w, 1, 1), ue(&w, 0), ue(&w, 0), ue(&w, 10), ue(&w, 10), ue(&w, 0), ue(&w, 1);
    return finish(&w, 0x67);
}
static NSData *parameters(void)
{
    Writer w = {[NSMutableData data], 0, 0};
    ue(&w, 0), ue(&w, 0), put(&w, 2, 0), ue(&w, 0), ue(&w, 0), ue(&w, 0), put(&w, 3, 0);
    ue(&w, 0), ue(&w, 0), ue(&w, 0), put(&w, 3, 4);         // deblocking control present
    return finish(&w, 0x68);
}
static NSData *picture(int width, int height, int f)
{
    Writer w = {[NSMutableData dataWithCapacity:(NSUInteger)(width * height * 2)], 0, 0};
    ue(&w, 0), ue(&w, 7), ue(&w, 0), put(&w, 4, 0), ue(&w, f & 1), put(&w, 2, 0), ue(&w, 0), ue(&w, 1);
    for (int my = 0; my < (height + 15) / 16; ++my)
        for (int mx = 0; mx < (width + 15) / 16; ++mx) {
            int v[3];
            uint8_t samples[384];
            ue(&w, 25);                                     // I_PCM
            while (w.count)
                put(&w, 1, 0);
            pattern(f, mx * 16, my * 16, v);                // a macroblock lies in one block
            memset(samples, v[0], 256), memset(samples + 256, v[1], 64), memset(samples + 320, v[2], 64);
            [w.bytes appendBytes:samples length:sizeof(samples)];
        }
    return finish(&w, 0x65);
}

// ---- Rows

static int gBad;
typedef void (^Pixel)(int x, int y, double out[3]);

static void toRGB(const int c[3], double out[3])
{
    const double y = (c[0] - 16) / 219.0, b = (c[1] - 128) / 224.0, r = (c[2] - 128) / 224.0;
    const double v[3] = {y + 1.5748 * r, y - 0.18732 * b - 0.46812 * r, y + 1.8556 * b};
    for (int i = 0; i < 3; ++i)
        out[i] = 255 * fmin(1, fmax(0, v[i]));
}

typedef enum { RGB, YUV, YUVFULL } Kind;

static bool gOnlyBad;       // of the rows that repeat one path, those that pass are not printed
static void line(const char *path, const char *format, int w, int h, const char *means, const char *verdict)
{
    if (gOnlyBad && !strncmp(verdict, "PASS", 4))
        return;
    printf("%-34s %-10s %4dx%-4d %s %s\n", path, format, w, h, means, verdict);
    if (strncmp(verdict, "PASS", 4) && strncmp(verdict, "SKIP", 4))
        gBad = 1;
}
static void missing(const char *path, const char *format, int w, int h, NSString *why)
{
    char verdict[200];
    snprintf(verdict, sizeof(verdict), "REFUSED: %.180s", why.UTF8String ?: "nil");
    line(path, format, w, h, "                                                         -", verdict);
}

// Compares the middle of every block. `turned`: the picture is rotated by 180 degrees. `scale`: source pixels per pixel.
static void judge(const char *path, const char *format, int w, int h, Kind kind, int f, int scale, bool turned, double tolerance, Pixel at)
{
    double mean[3] = {0}, want[3] = {0}, top[3] = {0}, worst = 0;
    int n = 0;
    for (int y = BLOCK / 2; y < h * scale; y += BLOCK)
        for (int x = BLOCK / 2; x < w * scale; x += BLOCK, ++n) {
            int code[3];
            double e[3], v[3];
            pattern(f, x, y, code);
            if (kind == RGB)
                toRGB(code, e);
            else
                for (int i = 0; i < 3; ++i)
                    e[i] = kind == YUV ? code[i] : i ? (code[i] - 128) * 255 / 224.0 + 128 : (code[i] - 16) * 255 / 219.0;
            const int px = x / scale, py = y / scale;
            at(turned ? w - 1 - px : px, turned ? h - 1 - py : py, v);
            for (int i = 0; i < 3; ++i) {
                mean[i] += v[i], want[i] += e[i];
                top[i] = fmax(top[i], v[i]);
                worst = fmax(worst, fabs(v[i] - e[i]));
            }
        }
    char means[160];
    snprintf(means, sizeof(means), "%5.1f %5.1f %5.1f | %5.1f %5.1f %5.1f | %3.0f %3.0f %3.0f | %5.1f", mean[0] / n, mean[1] / n, mean[2] / n,
             want[0] / n, want[1] / n, want[2] / n, top[0], top[1], top[2], worst);
    const bool black = kind == RGB ? fmax(top[0], fmax(top[1], top[2])) <= 8 : top[0] <= 20;
    line(path, format, w, h, means, worst <= tolerance ? "PASS" : black ? "BLACK" : "WRONG");
}

static const char *name(OSType t)
{
    static char s[4][5];
    static int i;
    char *r = s[i++ & 3];
    r[0] = (char)(t >> 24), r[1] = (char)(t >> 16), r[2] = (char)(t >> 8), r[3] = (char)t, r[4] = 0;
    return r;
}

static void judgeBuffer(const char *path, CVPixelBufferRef b, int f, int scale, bool turned, double tolerance)
{
    const OSType t = CVPixelBufferGetPixelFormatType(b);
    const int w = (int)CVPixelBufferGetWidth(b), h = (int)CVPixelBufferGetHeight(b);
    CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    if (t == kCVPixelFormatType_32BGRA) {
        const uint8_t *p = CVPixelBufferGetBaseAddress(b);
        const size_t row = CVPixelBufferGetBytesPerRow(b);
        judge(path, name(t), w, h, RGB, f, scale, turned, tolerance, ^(int x, int y, double v[3]) {
            const uint8_t *q = p + (size_t)y * row + 4 * x;
            v[0] = q[2], v[1] = q[1], v[2] = q[0];
        });
    } else if (CVPixelBufferGetPlaneCount(b) == 2) {
        const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(b, 0), *c = CVPixelBufferGetBaseAddressOfPlane(b, 1);
        const size_t row = CVPixelBufferGetBytesPerRowOfPlane(b, 0), crow = CVPixelBufferGetBytesPerRowOfPlane(b, 1);
        judge(path, name(t), w, h, t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? YUVFULL : YUV, f, scale, turned, tolerance,
              ^(int x, int y, double v[3]) {
                  v[0] = p[(size_t)y * row + x];
                  const uint8_t *q = c + (size_t)(y / 2) * crow + x / 2 * 2;
                  v[1] = q[0], v[2] = q[1];
              });
    } else {
        missing(path, name(t), w, h, @"unexpected pixel format");
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
}

// The CPU writes picture `f`.
static void fill(CVPixelBufferRef b, int f)
{
    const int w = (int)CVPixelBufferGetWidth(b), h = (int)CVPixelBufferGetHeight(b);
    const OSType t = CVPixelBufferGetPixelFormatType(b);
    CVPixelBufferLockBaseAddress(b, 0);
    for (size_t p = 0; p < (CVPixelBufferIsPlanar(b) ? 2 : 1); ++p) {
        uint8_t *to = CVPixelBufferIsPlanar(b) ? CVPixelBufferGetBaseAddressOfPlane(b, p) : CVPixelBufferGetBaseAddress(b);
        const size_t row = CVPixelBufferIsPlanar(b) ? CVPixelBufferGetBytesPerRowOfPlane(b, p) : CVPixelBufferGetBytesPerRow(b);
        for (int y = 0; y < h >> p; ++y)
            for (int x = 0; x < w >> p; ++x) {
                int v[3];
                double c[3];
                pattern(f, x << p, y << p, v);
                uint8_t *q = to + (size_t)y * row;
                if (t == kCVPixelFormatType_32BGRA) {
                    toRGB(v, c);
                    q[4 * x] = (uint8_t)lround(c[2]), q[4 * x + 1] = (uint8_t)lround(c[1]), q[4 * x + 2] = (uint8_t)lround(c[0]), q[4 * x + 3] = 255;
                    continue;
                }
                const bool full = t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
                if (p)
                    for (int i = 0; i < 2; ++i)
                        q[2 * x + i] = (uint8_t)(full ? lround((v[1 + i] - 128) * 255 / 224.0 + 128) : v[1 + i]);
                else
                    q[x] = (uint8_t)(full ? lround((v[0] - 16) * 255 / 219.0) : v[0]);
            }
    }
    CVPixelBufferUnlockBaseAddress(b, 0);
}

// ---- Decoding

static NSDictionary *attributes(OSType format)
{
    NSMutableDictionary *d = [@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES} mutableCopy];
    if (format)
        d[(id)kCVPixelBufferPixelFormatTypeKey] = @(format);
    return d;
}
static CVPixelBufferRef newBuffer(OSType format, int w, int h)
{
    CVPixelBufferRef b = NULL;
    CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, format, (__bridge CFDictionaryRef)attributes(format), &b);
    return b;
}

static NSArray *decode(NSArray<NSData *> *clip, int w, int h, OSType format)
{
    NSData *sps = sequence(w, h), *pps = parameters();
    const uint8_t *sets[2] = {sps.bytes, pps.bytes};
    const size_t sizes[2] = {sps.length, pps.length};
    CMVideoFormatDescriptionRef description = NULL;
    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &description);
    VTDecompressionSessionRef session = NULL;
    if (!status)
        status = VTDecompressionSessionCreate(NULL, description,
            (__bridge CFDictionaryRef)@{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO},
            (__bridge CFDictionaryRef)attributes(format), NULL, &session);
    char row[40], request[8];
    snprintf(row, sizeof(row), "decode");
    snprintf(request, sizeof(request), "%s", format ? name(format) : "any");
    if (status) {
        missing(row, request, w, h, [NSString stringWithFormat:@"session status %d", (int)status]);
        return nil;
    }
    CFTypeRef hardware = NULL;
    VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hardware);
    NSMutableArray *frames = [NSMutableArray array];
    __block OSStatus failed = 0;
    for (NSUInteger i = 0; i < clip.count; ++i) @autoreleasepool {
        const uint32_t length = CFSwapInt32HostToBig((uint32_t)clip[i].length);
        NSMutableData *unit = [NSMutableData dataWithBytes:&length length:4];
        [unit appendData:clip[i]];
        CMBlockBufferRef block = NULL;
        CMSampleBufferRef sample = NULL;
        CMBlockBufferCreateWithMemoryBlock(NULL, NULL, unit.length, NULL, NULL, 0, unit.length, kCMBlockBufferAssureMemoryNowFlag, &block);
        CMBlockBufferReplaceDataBytes(unit.bytes, block, 0, unit.length);
        const size_t size = unit.length;
        const CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeMake((int64_t)i, 30), kCMTimeInvalid};
        CMSampleBufferCreateReady(NULL, block, description, 1, 1, &timing, 1, &size, &sample);
        status = VTDecompressionSessionDecodeFrameWithOutputHandler(session, sample, 0, NULL,
            ^(OSStatus s, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime at, CMTime duration) {
                (void)flags, (void)at, (void)duration;
                if (image)
                    [frames addObject:(__bridge id)image];
                else
                    failed = s ?: -1;
            });
        if (status)
            failed = status;
        CFRelease(sample);
        CFRelease(block);
    }
    VTDecompressionSessionWaitForAsynchronousFrames(session);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(description);
    if (frames.count != clip.count || failed) {
        missing(row, request, w, h, [NSString stringWithFormat:@"%lu of %lu frames, status %d", (unsigned long)frames.count, (unsigned long)clip.count, (int)failed]);
        return nil;
    }
    CVPixelBufferRef b = (__bridge CVPixelBufferRef)frames[0];
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(b);
    printf("decoded for %s: %lu frames as %s, %s decoder, surface %s, rows of %zu bytes, first plane at +%zu\n", request, (unsigned long)frames.count,
           name(CVPixelBufferGetPixelFormatType(b)), hardware == kCFBooleanTrue ? "HARDWARE" : "software", surface ? "yes" : "NO",
           surface ? IOSurfaceGetBytesPerRowOfPlane(surface, 0) : 0,
           surface ? (size_t)((char *)IOSurfaceGetBaseAddressOfPlane(surface, 0) - (char *)IOSurfaceGetBaseAddress(surface)) : 0);
    if (hardware == kCFBooleanTrue)
        gBad = 1;
    if (hardware)
        CFRelease(hardware);
    return frames;
}

// ---- Metal

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static id<MTLLibrary> gLibrary;
static CVMetalTextureCacheRef gCache;
typedef struct { uint32_t planes, full; } Mode;

// The frame's planes as textures, through CoreVideo as apps make them.
static NSArray<id<MTLTexture>> *planes(CVPixelBufferRef b, NSMutableArray *keep, NSString **why)
{
    NSMutableArray *out = [NSMutableArray array];
    const size_t count = CVPixelBufferIsPlanar(b) ? 2 : 1;
    for (size_t p = 0; p < count; ++p) {
        CVMetalTextureRef t = NULL;
        const MTLPixelFormat format = count == 1 ? MTLPixelFormatBGRA8Unorm : p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm;
        const CVReturn r = CVMetalTextureCacheCreateTextureFromImage(NULL, gCache, b, NULL, format,
            count == 1 ? CVPixelBufferGetWidth(b) : CVPixelBufferGetWidthOfPlane(b, p),
            count == 1 ? CVPixelBufferGetHeight(b) : CVPixelBufferGetHeightOfPlane(b, p), p, &t);
        id<MTLTexture> texture = t ? CVMetalTextureGetTexture(t) : nil;
        if (!texture) {
            *why = [NSString stringWithFormat:@"plane %zu has no texture, CVReturn %d", p, r];
            if (t)
                CFRelease(t);
            return nil;
        }
        [keep addObject:CFBridgingRelease(t)];
        [out addObject:texture];
    }
    return out;
}
static id<MTLTexture> image(MTLPixelFormat format, int w, int h, MTLTextureUsage usage)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:(NSUInteger)w height:(NSUInteger)h mipmapped:NO];
    d.usage = usage;
    d.storageMode = MTLStorageModePrivate;
    return [gDevice newTextureWithDescriptor:d];
}
static NSString *run(id<MTLCommandBuffer> commands)
{
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted ? nil
        : [NSString stringWithFormat:@"command buffer: %@", commands.error.localizedDescription ?: @"no error text"];
}
static void draw(id<MTLCommandBuffer> commands, NSArray<id<MTLTexture>> *from, Mode mode, id<MTLTexture> to, bool arguments, NSArray<id<MTLTexture>> *declared)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [gLibrary newFunctionWithName:@"probe_vs"];
    d.fragmentFunction = [gLibrary newFunctionWithName:arguments ? @"probe_arguments_fs" : @"probe_fs"];
    d.colorAttachments[0].pixelFormat = to.pixelFormat;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [gDevice newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pipeline)
        printf("  pipeline: %s\n", error.localizedDescription.UTF8String);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = to;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
    if (pipeline) {
        [e setRenderPipelineState:pipeline];
        [e setFragmentBytes:&mode length:sizeof(mode) atIndex:0];
        if (arguments) {
            id<MTLArgumentEncoder> a = [d.fragmentFunction newArgumentEncoderWithBufferIndex:1];
            id<MTLBuffer> table = [gDevice newBufferWithLength:a.encodedLength options:MTLResourceStorageModeShared];
            [a setArgumentBuffer:table offset:0];
            [a setTexture:from[0] atIndex:0];
            [a setTexture:from.lastObject atIndex:1];
            for (id<MTLTexture> t in declared)
                [e useResource:t usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [e setFragmentBuffer:table offset:0 atIndex:1];
        } else {
            [e setFragmentTexture:from[0] atIndex:0];
            [e setFragmentTexture:from.lastObject atIndex:1];
        }
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
}
// Copies a texture into a buffer in the same command buffer.
static id<MTLBuffer> copyOut(id<MTLCommandBuffer> commands, id<MTLTexture> t, NSUInteger texel, NSUInteger *row)
{
    *row = (t.width * texel + 255) & ~(NSUInteger)255;
    id<MTLBuffer> b = [gDevice newBufferWithLength:*row * t.height options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> e = [commands blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1)
              toBuffer:b destinationOffset:0 destinationBytesPerRow:*row destinationBytesPerImage:*row * t.height];
    [e endEncoding];
    return b;
}
static void judgeRGBA(const char *path, const char *format, const uint8_t *p, NSInteger row, int w, int h, int f, bool bgra, double tolerance)
{
    judge(path, format, w, h, RGB, f, 1, false, tolerance, ^(int x, int y, double v[3]) {
        const uint8_t *q = p + y * row + 4 * x;
        v[0] = q[bgra ? 2 : 0], v[1] = q[1], v[2] = q[bgra ? 0 : 2];
    });
}
static void judgePlanes(const char *path, const char *format, const uint8_t *p, NSUInteger row, const uint8_t *c, NSUInteger crow, int w, int h, Kind kind, int f)
{
    judge(path, format, w, h, kind, f, 1, false, 6, ^(int x, int y, double v[3]) {
        const uint8_t *q = c + (NSUInteger)(y / 2) * crow + x / 2 * 2;
        v[0] = p[(NSUInteger)y * row + x], v[1] = q[0], v[2] = q[1];
    });
}

// `red`: the byte of a pixel that holds red.
static void judgeVideo(const char *path, const char *format, const uint8_t *p, NSUInteger row, int w, int h, Kind kind, int f, int red)
{
    judge(path, format, w, h, kind, f, 1, false, 6, ^(int x, int y, double v[3]) {
        const uint8_t *q = p + (NSUInteger)y * row + 4 * x;
        v[0] = q[1], v[1] = q[2 - red], v[2] = q[red];
    });
}

// The ARGUMENTS paths put the planes in an argument buffer. A driver has to be told which textures the shader can reach there:
// by useResource: with the texture itself, with another texture object of the same plane (the same memory, as an app that asks
// the texture cache twice does), or by a residency set.
// The VIDEO paths give both planes to the shader as one texture (format 540: Cr, Y and Cb as red, green and blue): a driver
// without such a texture unit converts the frame.
enum Path { BLIT, GETBYTES, READ, SAMPLE, DRAW, DRAWSURFACE, ARGUMENTS, ARGUMENTSTWIN, ARGUMENTSSET, COPYDRAW, VIDEOREAD, VIDEODRAW, METALPATHS };
static const char *const pathNames[METALPATHS] = {
    "Metal blit plane -> buffer", "Metal getBytes of plane", "Metal kernel read()", "Metal kernel sample()", "Metal draw -> private",
    "Metal draw -> BGRA surface", "Metal draw, argument buffer", "  same, twin texture declared", "  same, in a residency set",
    "Metal copy to private, then draw", "Metal kernel, two-plane format", "Metal draw, two-plane format"};

static void metalPath(enum Path path, CVPixelBufferRef b, int f)
{
    const int w = (int)CVPixelBufferGetWidth(b), h = (int)CVPixelBufferGetHeight(b);
    const OSType t = CVPixelBufferGetPixelFormatType(b);
    const char *format = name(t), *row = pathNames[path];
    NSMutableArray *keep = [NSMutableArray array];
    NSString *why = nil;
    NSArray<id<MTLTexture>> *from = planes(b, keep, &why);
    if (!from) {
        missing(row, format, w, h, why);
        return;
    }
    const Kind video = t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? YUVFULL : YUV;
    if (path >= VIDEOREAD) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)540 width:(NSUInteger)w height:(NSUInteger)h mipmapped:NO];
        id<MTLTexture> both = [gDevice newTextureWithDescriptor:d iosurface:CVPixelBufferGetIOSurface(b) plane:0];
        if (!both) {
            missing(row, format, w, h, @"no texture of format 540");
            return;
        }
        from = @[both];
    }
    const Mode mode = {(uint32_t)from.count, t == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange};
    id<MTLCommandBuffer> commands = [gQueue commandBuffer];
    NSUInteger pitch = 0, chroma = 0;
    if (path == BLIT) {
        id<MTLBuffer> y = copyOut(commands, from[0], from.count == 1 ? 4 : 1, &pitch);
        id<MTLBuffer> c = from.count == 2 ? copyOut(commands, from[1], 2, &chroma) : nil;
        if ((why = run(commands)))
            missing(row, format, w, h, why);
        else if (c)
            judgePlanes(row, format, y.contents, pitch, c.contents, chroma, w, h, video, f);
        else
            judgeRGBA(row, format, y.contents, pitch, w, h, f, true, 6);
        return;
    }
    if (path == GETBYTES) {
        NSMutableData *y = [NSMutableData dataWithLength:(NSUInteger)(w * h * 4)], *c = [NSMutableData dataWithLength:(NSUInteger)(w * h)];
        pitch = (NSUInteger)w * (from.count == 1 ? 4 : 1);
        [from[0] getBytes:y.mutableBytes bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h) mipmapLevel:0];
        if (from.count == 2) {
            [from[1] getBytes:c.mutableBytes bytesPerRow:(NSUInteger)w fromRegion:MTLRegionMake2D(0, 0, from[1].width, from[1].height) mipmapLevel:0];
            judgePlanes(row, format, y.bytes, pitch, c.bytes, (NSUInteger)w, w, h, video, f);
        } else {
            judgeRGBA(row, format, y.bytes, pitch, w, h, f, true, 6);
        }
        return;
    }
    if (path == READ || path == SAMPLE || path == VIDEOREAD) {
        NSError *error = nil;
        id<MTLComputePipelineState> pipeline = [gDevice newComputePipelineStateWithFunction:
            [gLibrary newFunctionWithName:path == SAMPLE ? @"probe_sample" : @"probe_read"] error:&error];
        id<MTLTexture> to = image(MTLPixelFormatRGBA8Unorm, w, h, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        if (!pipeline || !to) {
            missing(row, format, w, h, error.localizedDescription ?: @"no target");
            return;
        }
        id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
        [e setComputePipelineState:pipeline];
        [e setTexture:from[0] atIndex:0];
        [e setTexture:from.lastObject atIndex:1];
        [e setTexture:to atIndex:2];
        [e setBytes:&mode length:sizeof(mode) atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake((NSUInteger)(w + 7) / 8, (NSUInteger)(h + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [e endEncoding];
        id<MTLBuffer> out = copyOut(commands, to, 4, &pitch);
        if ((why = run(commands)))
            missing(row, format, w, h, why);
        else if (path == VIDEOREAD)
            judgeVideo(row, format, out.contents, pitch, w, h, video, f, 0);
        else
            judgeRGBA(row, format, out.contents, pitch, w, h, f, false, 6);
        return;
    }
    if (path == COPYDRAW) {
        NSMutableArray *copies = [NSMutableArray array];
        id<MTLBlitCommandEncoder> e = [commands blitCommandEncoder];
        for (id<MTLTexture> s in from) {
            id<MTLTexture> d = image(s.pixelFormat, (int)s.width, (int)s.height, MTLTextureUsageShaderRead);
            [e copyFromTexture:s sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(s.width, s.height, 1)
                     toTexture:d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [copies addObject:d];
        }
        [e endEncoding];
        from = copies;
    }
    CVPixelBufferRef target = path == DRAWSURFACE ? newBuffer(kCVPixelFormatType_32BGRA, w, h) : NULL;
    id<MTLTexture> to = target ? planes(target, keep, &why)[0] : image(MTLPixelFormatBGRA8Unorm, w, h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    if (!to) {
        missing(row, format, w, h, why ?: @"no target");
        return;
    }
    NSArray<id<MTLTexture>> *declared = path == ARGUMENTS ? from : nil;
    if (path == ARGUMENTSTWIN) {
        NSMutableArray *twins = [NSMutableArray array];
        for (id<MTLTexture> t in from) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:t.width height:t.height mipmapped:NO];
            id<MTLTexture> twin = [gDevice newTextureWithDescriptor:d iosurface:CVPixelBufferGetIOSurface(b) plane:twins.count];
            if (!twin) {
                missing(row, format, w, h, @"no second texture");
                return;
            }
            [twins addObject:twin];
        }
        declared = twins;
    }
    if (path == ARGUMENTSSET) {
        if (@available(macOS 15.0, *)) {
            NSError *error = nil;
            id<MTLResidencySet> set = [gDevice newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
            if (!set) {
                missing(row, format, w, h, error.localizedDescription ?: @"no residency set");
                return;
            }
            for (id<MTLTexture> t in from)
                [set addAllocation:t];
            [set commit];
            [commands useResidencySet:set];
        } else {
            missing(row, format, w, h, @"needs macOS 15");
            return;
        }
    }
    draw(commands, from, mode, to, path >= ARGUMENTS && path <= ARGUMENTSSET, declared);
    id<MTLBuffer> out = target ? nil : copyOut(commands, to, 4, &pitch);
    if ((why = run(commands))) {
        missing(row, format, w, h, why);
    } else if (target) {
        CVPixelBufferLockBaseAddress(target, kCVPixelBufferLock_ReadOnly);
        judgeRGBA(row, format, CVPixelBufferGetBaseAddress(target), CVPixelBufferGetBytesPerRow(target), w, h, f, true, 6);
        CVPixelBufferUnlockBaseAddress(target, kCVPixelBufferLock_ReadOnly);
    } else if (path == VIDEODRAW) {
        judgeVideo(row, format, out.contents, pitch, w, h, video, f, 2);
    } else {
        judgeRGBA(row, format, out.contents, pitch, w, h, f, true, 6);
    }
    if (target)
        CVPixelBufferRelease(target);
}

// ---- The system's own converters

static CVPixelBufferRef transfer(const char *row, CVPixelBufferRef from, OSType format, int scale)
{
    const int w = (int)CVPixelBufferGetWidth(from) / scale, h = (int)CVPixelBufferGetHeight(from) / scale;
    CVPixelBufferRef to = newBuffer(format, w, h);
    VTPixelTransferSessionRef session = NULL;
    OSStatus status = VTPixelTransferSessionCreate(NULL, &session);
    if (!status)
        status = VTPixelTransferSessionTransferImage(session, from, to);
    if (session) {
        VTPixelTransferSessionInvalidate(session);
        CFRelease(session);
    }
    if (status) {
        missing(row, name(format), w, h, [NSString stringWithFormat:@"status %d", (int)status]);
        CVPixelBufferRelease(to);
        return NULL;
    }
    return to;
}
static void transferPath(const char *row, CVPixelBufferRef from, OSType format, int scale, int f)
{
    CVPixelBufferRef to = transfer(row, from, format, scale);
    if (to) {
        judgeBuffer(row, to, f, scale, false, 8);
        CVPixelBufferRelease(to);
    }
}
static void rotatePath(CVPixelBufferRef from, int f)
{
    const char *row = "VTPixelRotationSession 180";
    const int w = (int)CVPixelBufferGetWidth(from), h = (int)CVPixelBufferGetHeight(from);
    CVPixelBufferRef to = newBuffer(CVPixelBufferGetPixelFormatType(from), w, h);
    VTPixelRotationSessionRef session = NULL;
    OSStatus status = VTPixelRotationSessionCreate(NULL, &session);
    if (!status)
        status = VTSessionSetProperty(session, kVTPixelRotationPropertyKey_Rotation, kVTRotation_180);
    if (!status)
        status = VTPixelRotationSessionRotateImage(session, from, to);
    if (session) {
        VTPixelRotationSessionInvalidate(session);
        CFRelease(session);
    }
    if (status)
        missing(row, name(CVPixelBufferGetPixelFormatType(from)), w, h, [NSString stringWithFormat:@"status %d", (int)status]);
    else
        judgeBuffer(row, to, f, 1, true, 8);
    CVPixelBufferRelease(to);
}
static void coreImagePath(CVPixelBufferRef from, int f)
{
    const int w = (int)CVPixelBufferGetWidth(from), h = (int)CVPixelBufferGetHeight(from);
    CIContext *context = [CIContext contextWithMTLDevice:gDevice options:@{kCIContextWorkingColorSpace: [NSNull null]}];
    CVPixelBufferRef to = newBuffer(kCVPixelFormatType_32BGRA, w, h);
    // No colour matching: the YCbCr matrix is the only arithmetic.
    [context render:[CIImage imageWithCVPixelBuffer:from options:@{kCIImageColorSpace: [NSNull null]}] toCVPixelBuffer:to
             bounds:CGRectMake(0, 0, w, h) colorSpace:nil];
    judgeBuffer("CoreImage render -> BGRA surface", to, f, 1, false, 12);
    CVPixelBufferRelease(to);
}
// The frame as a layer's contents, drawn by Core Animation's own renderer into a texture: what a layer-backed preview does,
// without a window. Colours are matched to the target's space, so only a gross difference counts. `queued`: through an
// AVSampleBufferDisplayLayer, which shows the frame a moment after it got it.
static void coreAnimationPath(CVPixelBufferRef from, int f, bool queued)
{
    const char *row = queued ? "AVSampleBufferDisplayLayer" : "CALayer contents (CARenderer)", *format = name(CVPixelBufferGetPixelFormatType(from));
    const int w = (int)CVPixelBufferGetWidth(from), h = (int)CVPixelBufferGetHeight(from);
    id<MTLTexture> to = image(MTLPixelFormatBGRA8Unorm, w, h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceITUR_709);
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:to options:@{kCARendererColorSpace: (__bridge id)space, kCARendererMetalCommandQueue: gQueue}];
    CGColorSpaceRelease(space);
    AVSampleBufferDisplayLayer *video = queued ? [AVSampleBufferDisplayLayer layer] : nil;
    CALayer *layer = video ?: [CALayer layer];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.frame = CGRectMake(0, 0, w, h);
    if (!queued)
        layer.contents = (__bridge id)CVPixelBufferGetIOSurface(from);
    renderer.layer = layer;
    renderer.bounds = layer.frame;
    [CATransaction commit];
    [CATransaction flush];
    if (queued) {
        CMVideoFormatDescriptionRef description = NULL;
        CMSampleBufferRef sample = NULL;
        const CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeZero, kCMTimeInvalid};
        CMVideoFormatDescriptionCreateForImageBuffer(NULL, from, &description);
        CMSampleBufferCreateReadyWithImageBuffer(NULL, from, description, &timing, &sample);
        CFMutableDictionaryRef now = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(sample, true), 0);
        CFDictionarySetValue(now, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
        [video enqueueSampleBuffer:sample];
        CFRelease(sample);
        CFRelease(description);
    }
    NSUInteger pitch = 0;
    id<MTLBuffer> out = nil;
    NSString *why = nil;
    for (int i = 0; i < (queued ? 40 : 1); ++i) {
        if (queued) {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
            [CATransaction flush];
        }
        [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [renderer addUpdateRect:layer.frame];
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> commands = [gQueue commandBuffer];
        out = copyOut(commands, to, 4, &pitch);
        why = run(commands);
        const uint8_t *middle = (const uint8_t *)out.contents + (NSUInteger)(h / 2) * pitch + (NSUInteger)w * 2;
        if (why || middle[0] + middle[1] + middle[2] > 24)
            break;
    }
    if (!why && video.error)
        why = video.error.localizedDescription;
    if (why)
        missing(row, format, w, h, why);
    else
        // CARenderer's y axis points up: the last row is the picture's first.
        judgeRGBA(row, format, (const uint8_t *)out.contents + (h - 1) * pitch, -(NSInteger)pitch, w, h, f, true, 45);
}

// ---- Surfaces made here

// A surface whose rows are `slack` bytes longer than a multiple of 64 and whose planes start `lead` bytes after one, filled
// by the CPU with the pattern. Both are multiples of 16: with less a Mac's own GPU reads another picture.
static CVPixelBufferRef newSurface(OSType format, int w, int h, int slack, int lead, int f)
{
    const int count = format == kCVPixelFormatType_32BGRA ? 1 : 2;
    const int row = (w * (count == 1 ? 4 : 1) + 63) / 64 * 64 + slack, second = lead + (row * h + 63) / 64 * 64 + lead;
    NSMutableDictionary *d = [@{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfacePixelFormat: @(format),
                                (id)kIOSurfaceAllocSize: @(second + (count == 1 ? 0 : row * (h / 2)))} mutableCopy];
    if (count == 1) {
        d[(id)kIOSurfaceBytesPerElement] = @4, d[(id)kIOSurfaceBytesPerRow] = @(row), d[(id)kIOSurfaceOffset] = @(lead);
    } else {
        NSMutableArray *info = [NSMutableArray array];
        for (int p = 0; p < 2; ++p)
            [info addObject:@{(id)kIOSurfacePlaneWidth: @(w >> p), (id)kIOSurfacePlaneHeight: @(h >> p), (id)kIOSurfacePlaneBytesPerElement: @(1 + p),
                              (id)kIOSurfacePlaneBytesPerRow: @(row), (id)kIOSurfacePlaneOffset: @(p ? second : lead), (id)kIOSurfacePlaneSize: @(row * (h >> p))}];
        d[(id)kIOSurfacePlaneInfo] = info;
    }
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)d);
    if (!surface)
        return NULL;
    IOSurfaceSetValue(surface, CFSTR("IOSurfaceYCbCrMatrix"), kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    CVPixelBufferRef b = NULL;
    CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, &b);      // "Metal compatible" refuses such rows; Metal does not
    CFRelease(surface);
    if (b) {
        CVBufferSetAttachment(b, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        fill(b, f);
    }
    return b;
}
static size_t placeOf(IOSurfaceRef s, size_t plane)
{
    return (size_t)((char *)IOSurfaceGetBaseAddressOfPlane(s, plane) - (char *)IOSurfaceGetBaseAddress(s));
}
static void surfacePaths(int w, int h)
{
    static const struct { OSType format; int slack, lead; } layouts[] = {
        {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 16, 16},
        {kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, 32, 48}, {kCVPixelFormatType_32BGRA, 16, 0}};
    static const enum Path paths[] = {BLIT, GETBYTES, READ, SAMPLE, DRAW, DRAWSURFACE, ARGUMENTS, ARGUMENTSTWIN, COPYDRAW, VIDEOREAD, VIDEODRAW};
    for (size_t l = 0; l < sizeof(layouts) / sizeof(*layouts); ++l) {
        const OSType format = layouts[l].format;
        const bool planar = format != kCVPixelFormatType_32BGRA;
        for (int p = 0; p < (int)(sizeof(paths) / sizeof(*paths)) - (planar ? 0 : 2); ++p) @autoreleasepool {
            CVPixelBufferRef b = newSurface(format, w, h, layouts[l].slack, layouts[l].lead, p);
            if (!b) {
                missing("surface made here", name(format), w, h, @"no surface");
                break;
            }
            IOSurfaceRef s = CVPixelBufferGetIOSurface(b);
            if (!p)
                printf("surface made here: %s, rows of %zu bytes, planes at +%zu and +%zu\n", name(format), IOSurfaceGetBytesPerRowOfPlane(s, 0),
                       placeOf(s, 0), planar ? placeOf(s, 1) : 0);
            metalPath(paths[p], b, p);
            CVPixelBufferRelease(b);
        }
    }
}

// ---- Two processes

// The second process: writes the surface it was given each time it is told to, with its CPU or its GPU, and answers when it is
// done ('G': when the GPU's work is scheduled, which is when an app may show the surface).
enum { ROUNDS = 6 };
static int peer(int input, int output)
{
    mach_port_array_t ports = NULL;
    mach_msg_type_number_t count = 0;
    CVPixelBufferRef b[2] = {NULL, NULL};
    if (mach_ports_lookup(mach_task_self(), &ports, &count) || count < 2)
        return 3;
    for (int i = 0; i < 2; ++i) {
        IOSurfaceRef s = IOSurfaceLookupFromMachPort(ports[i]);
        if (!s || CVPixelBufferCreateWithIOSurface(NULL, s, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferMetalCompatibilityKey: @YES}, &b[i]))
            return 3;
    }
    NSMutableArray *keep = [NSMutableArray array];
    NSString *why = nil;
    NSArray<id<MTLTexture>> *from = planes(b[0], keep, &why), *to = planes(b[1], keep, &why);
    if (!from || !to)
        return 3;
    char order[2];      // how, and the picture's number
    while (read(input, order, 2) == 2) @autoreleasepool {
        char answer = 'k';
        if (order[0] == 'c') {
            fill(b[1], order[1]);
        } else {
            id<MTLCommandBuffer> commands = [gQueue commandBuffer];
            draw(commands, from, (Mode){2, 0}, to[0], false, nil);
            [commands commit];
            if (order[0] == 'G')
                [commands waitUntilScheduled];
            else
                [commands waitUntilCompleted];
            if (commands.status == MTLCommandBufferStatusError)
                answer = 'e';
        }
        if (write(output, &answer, 1) != 1)
            break;
    }
    return 0;
}
static void processPaths(int w, int h)
{
    static const struct { char order; const char *row; } ways[] = {
        {'c', "other process, CPU write"}, {'g', "other process, Metal draw"}, {'G', "  same, read once it is scheduled"}};
    CVPixelBufferRef source = newSurface(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, w, h, 0, 0, 0);
    CVPixelBufferRef target = newBuffer(kCVPixelFormatType_32BGRA, w, h);
    mach_port_t ports[2] = {IOSurfaceCreateMachPort(CVPixelBufferGetIOSurface(source)), IOSurfaceCreateMachPort(CVPixelBufferGetIOSurface(target))};
    mach_port_array_t own = NULL;
    mach_msg_type_number_t count = 0;
    int down[2] = {-1, -1}, up[2] = {-1, -1};
    char path[PATH_MAX];
    uint32_t length = sizeof(path);
    pid_t child = 0;
    bool ready = !pipe(down) && !pipe(up) && !_NSGetExecutablePath(path, &length) && !mach_ports_lookup(mach_task_self(), &own, &count) &&
                 !mach_ports_register(mach_task_self(), ports, 2);      // a child inherits these
    if (ready) {
        char *arguments[] = {path, "--peer", NULL};
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_adddup2(&files, down[0], 3);
        posix_spawn_file_actions_adddup2(&files, up[1], 4);
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_addinherit_np(&files, 1);
        posix_spawn_file_actions_addinherit_np(&files, 2);
        ready = !posix_spawn(&child, path, &files, &attributes, arguments, *_NSGetEnviron());
        posix_spawnattr_destroy(&attributes);
        posix_spawn_file_actions_destroy(&files);
        mach_ports_register(mach_task_self(), own, count);
    }
    close(down[0]), close(up[1]);
    NSMutableArray *keep = [NSMutableArray array];
    NSString *why = nil;
    NSArray<id<MTLTexture>> *from = planes(target, keep, &why);
    id<MTLTexture> to = image(MTLPixelFormatBGRA8Unorm, w, h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    for (size_t i = 0; i < sizeof(ways) / sizeof(*ways); ++i)
        for (int round = 0; round < ROUNDS; ++round) @autoreleasepool {
            // The picture before is in every cache of this process: it has read it. A stale read shows it again.
            const int f = (int)i * ROUNDS + round + 1;
            const char order[2] = {ways[i].order, (char)f};
            char answer = 0;
            fill(source, f);
            why = !ready || !from || !to ? why ?: @"no second process"
                : write(down[1], order, 2) != 2 || read(up[0], &answer, 1) != 1 || answer != 'k' ? @"the second process could not write" : nil;
            NSUInteger pitch = 0;
            id<MTLBuffer> out = nil;
            if (!why) {
                id<MTLCommandBuffer> commands = [gQueue commandBuffer];
                draw(commands, from, (Mode){1, 0}, to, false, nil);
                out = copyOut(commands, to, 4, &pitch);
                why = run(commands);
            }
            gOnlyBad = round < ROUNDS - 1;
            if (why)
                missing(ways[i].row, "BGRA", w, h, why);
            else
                judgeRGBA(ways[i].row, "BGRA", out.contents, (NSInteger)pitch, w, h, f, true, 6);
            gOnlyBad = false;
            if (why)
                break;
        }
    close(down[1]), close(up[0]);
    if (child > 0)
        waitpid(child, NULL, 0);
    for (int i = 0; i < 2; ++i)
        mach_port_deallocate(mach_task_self(), ports[i]);
    CVPixelBufferRelease(source);
    CVPixelBufferRelease(target);
}

// ---- Our kernel's counters: the lines that changed (none on a Mac)

static NSArray<NSString *> *counters(const char *key)
{
    size_t size = 0;
    if (sysctlbyname(key, NULL, &size, NULL, 0) || !size)
        return nil;
    NSMutableData *text = [NSMutableData dataWithLength:size + 4096];
    size = text.length - 1;
    if (sysctlbyname(key, text.mutableBytes, &size, NULL, 0))
        return nil;
    return [[NSString stringWithUTF8String:text.bytes] ?: @"" componentsSeparatedByString:@"\n"];
}
static const char *const kernelKeys[] = {"machdep.piano_gpu_refusals", "machdep.piano_gpu_recovery", "machdep.piano_video_direct_state"};

int main(int argc, char **argv)
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        setenv("PIANO_METAL_DIRECT_STATS", "1", 1);   // our driver prints its own counters for this process at exit
        alarm(300);
        NSMutableDictionary *before = [NSMutableDictionary dictionary];
        for (unsigned i = 0; i < sizeof(kernelKeys) / sizeof(*kernelKeys); ++i)
            before[@(kernelKeys[i])] = counters(kernelKeys[i]) ?: @[];
        gDevice = MTLCreateSystemDefaultDevice();
        gQueue = [gDevice newCommandQueue];
        unsigned long length = 0;
        const uint8_t *bytes = getsectiondata(&_mh_execute_header, "__DATA", "__metallib", &length);
        NSError *error = nil;
        gLibrary = [gDevice newLibraryWithData:dispatch_data_create(bytes, length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&error];
        if (!gLibrary || CVMetalTextureCacheCreate(NULL, NULL, gDevice, NULL, &gCache)) {
            printf("swdecode-probe: no device, library or texture cache: %s\n", error.localizedDescription.UTF8String ?: "-");
            return 2;
        }
        if (argc == 2 && !strcmp(argv[1], "--peer"))
            return peer(3, 4);
        printf("swdecode-probe on \"%s\", pid %d, %s\n", gDevice.name.UTF8String, getpid(),
               NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        int sizes[3][2] = {{640, 360}, {1920, 1080}, {1080, 1920}}, count = 3;
        if (argc == 3) {
            sizes[0][0] = atoi(argv[1]), sizes[0][1] = atoi(argv[2]), count = 1;
            if (sizes[0][0] < 64 || sizes[0][1] < 64 || sizes[0][0] > 4096 || sizes[0][1] > 4096 || (sizes[0][0] | sizes[0][1]) & 1) {
                printf("usage: swdecode-probe [WIDTH HEIGHT]\n");
                return 2;
            }
        }
        printf("%-34s %-10s %-9s  %-17s | %-17s | %-11s | %s\n", "path", "format", "size", "mean of channels", "expected", "max", "worst  verdict");
        for (int s = 0; s < count; ++s) {
            const int w = sizes[s][0], h = sizes[s][1];
            NSMutableArray *clip = [NSMutableArray array];
            for (int f = 0; f < FRAMES; ++f)
                [clip addObject:picture(w, h, f)];
            const OSType formats[] = {0, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, kCVPixelFormatType_32BGRA};
            for (int k = 0; k < 4; ++k) @autoreleasepool {
                NSArray *frames = decode(clip, w, h, formats[k]);
                if (!frames)
                    continue;
                int f = 0;
#define NEXT (__bridge CVPixelBufferRef)frames[(NSUInteger)f]
                if (!formats[k]) {      // the decoder's own choice, read by the CPU alone: the decoder is right or it is not
                    judgeBuffer("decoded frame, CPU read", NEXT, f, 1, false, 1);
                    continue;
                }
                for (int p = 0; p < (formats[k] == kCVPixelFormatType_32BGRA ? VIDEOREAD : METALPATHS); ++p, ++f) @autoreleasepool {
                    metalPath((enum Path)p, NEXT, f);
                }
                @autoreleasepool { coreImagePath(NEXT, f), ++f; }
                @autoreleasepool { coreAnimationPath(NEXT, f, false), ++f; }
                @autoreleasepool { coreAnimationPath(NEXT, f, true), ++f; }
                if (formats[k] == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
                    transferPath("VTPixelTransfer 420v -> BGRA", NEXT, kCVPixelFormatType_32BGRA, 1, f), ++f;
                    transferPath("VTPixelTransfer 420v -> BGRA half", NEXT, kCVPixelFormatType_32BGRA, 2, f), ++f;
                    // The app's chain: the converted frame goes to the GPU with no CPU read between.
                    CVPixelBufferRef converted = transfer("VTPixelTransfer, then Metal", NEXT, kCVPixelFormatType_32BGRA, 1);
                    if (converted) {
                        printf("  the next row draws the output of VTPixelTransferSession\n");
                        metalPath(DRAW, converted, f);
                        CVPixelBufferRelease(converted);
                    }
                    ++f;
                } else {
                    rotatePath(NEXT, f), ++f;
                }
                f = FRAMES - 1;         // last: a frame nothing above has touched
                judgeBuffer("decoded frame, CPU read", NEXT, f, 1, false, formats[k] == kCVPixelFormatType_32BGRA ? 6 : 2);
            }
            surfacePaths(w, h);
            @autoreleasepool { processPaths(w, h); }
        }
        for (unsigned i = 0; i < sizeof(kernelKeys) / sizeof(*kernelKeys); ++i) {
            NSArray<NSString *> *old = before[@(kernelKeys[i])], *now = counters(kernelKeys[i]);
            int shown = 0;
            printf("%s: %s\n", kernelKeys[i], now ? "lines that changed" : "not on this system");
            for (NSUInteger n = 0; n < now.count; ++n)
                if (![old containsObject:now[n]] && shown++ < 12)
                    printf("  - %s\n  + %s\n", n < old.count ? old[n].UTF8String : "", now[n].UTF8String);
        }
        printf("swdecode-probe: %s\n", gBad ? "FAIL (see the rows that are not PASS)" : "PASS (every path shows the picture)");
    }
    return gBad;
}
