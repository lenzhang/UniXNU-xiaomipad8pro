/* SPDX-License-Identifier: MIT */
// mtlfrag: the Mesa fragment audit's rows (W-136) as Metal draws with exact expected values, run on the Mac's GPU
// (the oracle) and on the tablet (the Direct driver, installed or redirected into this process only).
// Usage: mtlfrag MODE | mtlfrag --list | mtlfrag --gmem-only
//   blend-add/-sub/-rsub/-min/-max  one blend operation with three factor pairs on RGBA8Unorm: source
//             (.75,.25,.5,.75) over a (.5,.5,.5,.5) clear; Subtract is source - destination          [B3]
//   blendf-sub, blendf-rsub  the same operation on RGBA16Float, One/One, where the sign survives          [B3]
//   unspec    blending on with Metal 26's Unspecialized operation, factors and write mask: they behave
//             as Add, One / Zero and All, so the source is written                                    [B22]
//   unspec-mask  blending off, write mask Unspecialized (behaves as All)                               [B22]
//   mask-rg, mask-unspec, mask-unspec-blend, mask-unspec-red  write mask Red|Green (the control), Unspecialized
//             with blending off and on (Unspecialized operation and factors), Unspecialized|Red; a (.5,.5,.5,.5)
//             clear and a (.25,.75,1,0) draw: the channels written                                    [B22]
//   vs-atomic, fs-atomic  buffer atomics in a vertex function (fetch_or of 1 << vertex_id) and a fragment function
//             (fetch_add per pixel, the returned values kept): want 0x3f, and 256 with every value once
//   clear-FMT one process per render-target format: private and shared storage, each a clear-only pass and
//             a pass that clears and draws the left half with the same colour (1,1,0,0); the bytes of
//             a cleared and a drawn pixel against the format's packing                         [R17, B20, B21]
//   late-depth, late-stencil  a fragment function that marks its pixel in a buffer; the depth (stencil) test
//             fails everywhere: without [[early_fragment_tests]] the function still runs         [D10]
//   pass-depth  the control: the same draw passes the depth test                                       [D10]
//   eft-depth, eft-stencil  the same failing tests with [[early_fragment_tests]]: the function never runs  [D11]
//   discard, eft-discard  depth write of 0.25 (Always) with the right half discarded; with early tests
//             the depth is written before the function runs, so a discard keeps it                 [D11]
//   mrt-hole1, mrt-hole2, mrt-gap  colour attachments with holes ({-,A}, {-,-,A}, {A,-,A}); a function
//             writes green, red, blue to colour 0, 1, 2                                              [B15, B16]
//   layered   a 2-layer array target, renderTargetArrayLength 2, instance i to layer i              [R5, R30]
//   vis-reset, vis-accum  two passes counting samples into one visibility slot, the second Reset or
//             Accumulate (Metal 26 visibilityResultType)                                               [Q6]
//   vis-reset-pre, vis-accum-pre  one pass over slots that already hold values: Counting adds, Boolean ORs
//             (4 | 1 = 5, 5 | 1 = 5), an untouched slot keeps its value                               [Q6]
//   counters  the device's counter sampling points (no draw)                                           [Q7]
//   nan-blend  blend colour NaN with factors that do not use it                                        [B23]
//   nan-bias  depth bias NaN with an Always depth test: the colour is drawn                            [B23]
//   msaa-sidefx  4x MSAA with a resolve, two draws, the first function writes a buffer: the pass draws (and
//             the function runs)                                                                       [R23]
//   view-rgba, view-bgra  a BGRA8 (RGBA8) texture with PixelFormatView usage, cleared to (1,0,0,1) and drawn
//             (0,0,1,1) on its left half through an RGBA8 (BGRA8) view; the texture's own bytes      [R2]
//   msaa-rgb9e5, msaa-rgba16f  4x MSAA cleared to 0, every pixel drawn (.5,.25,1,1) on samples 0 and 1
//             (sample_mask 3), resolved: (.25,.125,.5) everywhere                                     [R19]
// A 16 x 16 target. The shaders are mtlfrag.metallib next to the executable (MTLFRAG_LIBRARY overrides it).
// Output: mtlfrag mode=M ... result=OK|WRONG|ERROR|ANSWER [step=S why="..."]
// Exit status: 0 OK or ANSWER, 1 WRONG, 2 setup or driver error.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kSide = 16, kPixels = kSide * kSide };

typedef struct {
    float size[2];
    float z;
    float pad;
    float color[4];
    float rect[4];
} Params;

static id<MTLDevice> gDevice;
static id<MTLLibrary> gLibrary;
static id<MTLCommandQueue> gQueue;
static const char* gMode;

static void quoted(const char* text)
{
    putchar('"');
    for (const char* c = text; c && *c; ++c)
        putchar(*c == '"' || *c == '\n' || *c == '\r' ? '\'' : *c);
    putchar('"');
}

static int fail(const char* step, NSError* error, const char* detail)
{
    printf("mtlfrag mode=%s result=ERROR step=%s why=", gMode, step);
    quoted(error ? error.localizedDescription.UTF8String : detail);
    putchar('\n');
    return 2;
}

static NSString* libraryPath(void)
{
    const char* forced = getenv("MTLFRAG_LIBRARY");
    if (forced && *forced)
        return @(forced);
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) != 0)
        return nil;
    return [[@(path) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"mtlfrag.metallib"];
}

static id<MTLFunction> function(const char* name)
{
    return name ? [gLibrary newFunctionWithName:@(name)] : nil;
}

static id<MTLTexture> texture(MTLPixelFormat format, MTLStorageMode storage, NSUInteger samples, NSUInteger layers)
{
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:kSide
                                                                                height:kSide
                                                                             mipmapped:NO];
    d.storageMode = storage;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    } else if (layers > 1) {
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = layers;
    }
    return [gDevice newTextureWithDescriptor:d];
}

static Params params(float z, const float color[4], float x0, float y0, float x1, float y1)
{
    Params p = {{kSide, kSide}, z, 0.0f, {color[0], color[1], color[2], color[3]}, {x0, y0, x1, y1}};
    return p;
}

static void drawRect(id<MTLRenderCommandEncoder> e, Params p, NSUInteger instances)
{
    [e setVertexBytes:&p length:sizeof p atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:instances];
}

// Copies slice `slice` of `tex` (bpp bytes per pixel) into a buffer; the caller commits.
static id<MTLBuffer> readback(id<MTLCommandBuffer> cb, id<MTLTexture> tex, NSUInteger slice, NSUInteger bpp)
{
    id<MTLBuffer> out = [gDevice newBufferWithLength:kPixels * bpp options:MTLResourceStorageModeShared];
    memset(out.contents, 0x5a, kPixels * bpp);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:out destinationOffset:0
      destinationBytesPerRow:kSide * bpp destinationBytesPerImage:kPixels * bpp];
    [blit endEncoding];
    return out;
}

static int complete(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        return fail("commit", cb.error, "the command buffer did not complete");
    return 0;
}

static id<MTLRenderPipelineState> pipeline(MTLRenderPipelineDescriptor* d, NSError** error)
{
    return [gDevice newRenderPipelineStateWithDescriptor:d error:error];
}

static MTLRenderPipelineDescriptor* rectPipeline(const char* fs, MTLPixelFormat color)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function("vs_rect");
    d.fragmentFunction = function(fs);
    d.colorAttachments[0].pixelFormat = color;
    return d;
}

static MTLRenderPassDescriptor* colorPass(id<MTLTexture> color, MTLClearColor clear)
{
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = color;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = clear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    return p;
}

static const float kRed[4] = {1.0f, 0.0f, 0.0f, 1.0f};

static int isRed(const unsigned char* px)
{
    return px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255;
}

static unsigned countRed(const unsigned char* bytes, unsigned count)
{
    unsigned red = 0;
    for (unsigned i = 0; i < count; ++i)
        red += (unsigned)isRed(bytes + 4 * i);
    return red;
}

// ---- Blend operations [B3] -------------------------------------------------------------------------------
static float factorValue(MTLBlendFactor f, const float* s, const float* d, int c, int alpha)
{
    switch (f) {
    case MTLBlendFactorZero: return 0.0f;
    case MTLBlendFactorOne: return 1.0f;
    case MTLBlendFactorSourceColor: return s[alpha ? 3 : c];
    case MTLBlendFactorSourceAlpha: return s[3];
    case MTLBlendFactorOneMinusSourceAlpha: return 1.0f - s[3];
    case MTLBlendFactorDestinationColor: return d[alpha ? 3 : c];
    case MTLBlendFactorDestinationAlpha: return d[3];
    default: return NAN;
    }
}

static float blendValue(MTLBlendOperation op, float s, float fs, float d, float fd)
{
    switch (op) {
    case MTLBlendOperationAdd: return s * fs + d * fd;
    case MTLBlendOperationSubtract: return s * fs - d * fd;
    case MTLBlendOperationReverseSubtract: return d * fd - s * fs;
    case MTLBlendOperationMin: return fminf(s, d);
    case MTLBlendOperationMax: return fmaxf(s, d);
    default: return NAN;
    }
}

typedef struct {
    MTLBlendFactor rgbSrc, rgbDst, alphaSrc, alphaDst;
} FactorPair;

static int modeBlend(MTLBlendOperation op, int floatTarget)
{
    static const FactorPair unormPairs[3] = {
        {MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendFactorOne},
        {MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorOne,
         MTLBlendFactorOneMinusSourceAlpha},
        {MTLBlendFactorDestinationColor, MTLBlendFactorSourceColor, MTLBlendFactorDestinationAlpha,
         MTLBlendFactorOne},
    };
    const float unormSrc[4] = {0.75f, 0.25f, 0.5f, 0.75f}, floatSrc[4] = {0.25f, 0.75f, 0.5f, 1.0f};
    const float dst[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    const float* src = floatTarget ? floatSrc : unormSrc;
    const unsigned pairs = floatTarget ? 1 : 3;
    const MTLPixelFormat format = floatTarget ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
    unsigned ok = 0;
    char first[160] = "";
    for (unsigned k = 0; k < pairs; ++k) {
        const FactorPair f = unormPairs[k];
        MTLRenderPipelineDescriptor* d = rectPipeline("fs_color", format);
        MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[0];
        a.blendingEnabled = YES;
        a.rgbBlendOperation = op;
        a.alphaBlendOperation = op;
        a.sourceRGBBlendFactor = f.rgbSrc;
        a.destinationRGBBlendFactor = f.rgbDst;
        a.sourceAlphaBlendFactor = f.alphaSrc;
        a.destinationAlphaBlendFactor = f.alphaDst;
        NSError* error = nil;
        id<MTLRenderPipelineState> state = pipeline(d, &error);
        if (!state)
            return fail("pipeline", error, "no pipeline");
        id<MTLTexture> color = texture(format, MTLStorageModePrivate, 1, 1);
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLRenderCommandEncoder> e =
            [cb renderCommandEncoderWithDescriptor:colorPass(color, MTLClearColorMake(dst[0], dst[1], dst[2], dst[3]))];
        [e setRenderPipelineState:state];
        drawRect(e, params(0.5f, src, 0, 0, kSide, kSide), 1);
        [e endEncoding];
        id<MTLBuffer> out = readback(cb, color, 0, floatTarget ? 8 : 4);
        const int rc = complete(cb);
        if (rc)
            return rc;
        // Pixel (5, 5); every pixel holds the same value.
        float got[4];
        for (int c = 0; c < 4; ++c) {
            if (floatTarget)
                got[c] = (float)((const __fp16*)out.contents)[4 * (5 * kSide + 5) + c];
            else
                got[c] = ((const unsigned char*)out.contents)[4 * (5 * kSide + 5) + c] / 255.0f;
        }
        int good = 1;
        float want[4];
        for (int c = 0; c < 4; ++c) {
            const int alpha = c == 3;
            const float fs = factorValue(alpha ? f.alphaSrc : f.rgbSrc, src, dst, c, alpha);
            const float fd = factorValue(alpha ? f.alphaDst : f.rgbDst, src, dst, c, alpha);
            want[c] = blendValue(op, src[c], fs, dst[c], fd);
            if (!floatTarget)
                want[c] = fminf(fmaxf(want[c], 0.0f), 1.0f);
            if (fabsf(got[c] - want[c]) > (floatTarget ? 0.002f : 3.0f / 255.0f))
                good = 0;
        }
        ok += (unsigned)good;
        if (!good && !first[0])
            snprintf(first, sizeof first, " first=pair%u got=%.3f,%.3f,%.3f,%.3f want=%.3f,%.3f,%.3f,%.3f", k,
                     got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    }
    printf("mtlfrag mode=%s pairs=%u ok=%u result=%s%s\n", gMode, pairs, ok, ok == pairs ? "OK" : "WRONG", first);
    return ok == pairs ? 0 : 1;
}

// ---- Unspecialized blend state [B22] ---------------------------------------------------------------------
static int modeUnspecialized(int maskOnly)
{
    MTLRenderPipelineDescriptor* d = rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm);
    MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[0];
    a.blendingEnabled = !maskOnly;
    if (!maskOnly) {
        a.rgbBlendOperation = (MTLBlendOperation)5;
        a.alphaBlendOperation = (MTLBlendOperation)5;
        a.sourceRGBBlendFactor = (MTLBlendFactor)19;
        a.destinationRGBBlendFactor = (MTLBlendFactor)19;
        a.sourceAlphaBlendFactor = (MTLBlendFactor)19;
        a.destinationAlphaBlendFactor = (MTLBlendFactor)19;
    }
    a.writeMask = (MTLColorWriteMask)0x10;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:colorPass(color, MTLClearColorMake(0, 0, 0, 0))];
    [e setRenderPipelineState:state];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned red = countRed(out.contents, kPixels);
    const unsigned char* px = out.contents;
    printf("mtlfrag mode=%s red=%u want=%u px=%u,%u,%u,%u result=%s\n", gMode, red, kPixels, px[0], px[1], px[2],
           px[3], red == kPixels ? "OK" : "WRONG");
    return red == kPixels ? 0 : 1;
}

// ---- Write mask per channel [B22] -------------------------------------------------------------------------
// Clear (.5,.5,.5,.5), draw (.25,.75,1,0): every channel's byte tells whether it was written (64,191,255,0) or
// kept (128). `want` is the RGBA letters the Mac writes (measured: frag-mac-expected.txt).
static int modeMaskChannels(unsigned mask, int blend, const char* want)
{
    MTLRenderPipelineDescriptor* d = rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm);
    MTLRenderPipelineColorAttachmentDescriptor* a = d.colorAttachments[0];
    a.blendingEnabled = blend != 0;
    if (blend) {
        a.rgbBlendOperation = (MTLBlendOperation)5;
        a.alphaBlendOperation = (MTLBlendOperation)5;
        a.sourceRGBBlendFactor = (MTLBlendFactor)19;
        a.destinationRGBBlendFactor = (MTLBlendFactor)19;
        a.sourceAlphaBlendFactor = (MTLBlendFactor)19;
        a.destinationAlphaBlendFactor = (MTLBlendFactor)19;
    }
    a.writeMask = (MTLColorWriteMask)mask;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:colorPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    static const float kDrawn[4] = {0.25f, 0.75f, 1.0f, 0.0f};
    drawRect(e, params(0.5f, kDrawn, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    static const unsigned char kWritten[4] = {64, 191, 255, 0};
    const unsigned char* bytes = out.contents;
    char letters[5] = "";
    unsigned odd = 0, mixed = 0;
    for (int c = 0, n = 0; c < 4; ++c) {
        unsigned written = 0, kept = 0;
        for (unsigned i = 0; i < kPixels; ++i) {
            const int v = bytes[4 * i + c];
            written += (unsigned)(abs(v - kWritten[c]) <= 1);
            kept += (unsigned)(abs(v - 128) <= 1);
        }
        odd += kPixels - written - kept;
        mixed += (unsigned)(written && kept);
        if (written == kPixels)
            letters[n++] = "RGBA"[c];
    }
    if (!*letters)
        strcpy(letters, "-");
    const int good = !odd && !mixed && !strcmp(letters, want);
    printf("mtlfrag mode=%s mask=0x%x blend=%d written=%s want=%s px=%u,%u,%u,%u odd=%u result=%s\n", gMode, mask,
           blend, letters, want, bytes[0], bytes[1], bytes[2], bytes[3], odd + mixed, good ? "OK" : "WRONG");
    return good ? 0 : 1;
}

// ---- Clears and draws per render-target format [R17, B20, B21] --------------------------------------------
// The colour (1, 1, 0, 0) packed by hand: every value is exact in every format, and R/B, R/A or reversed
// channel orders all change the bytes.
typedef struct {
    const char* name;
    MTLPixelFormat format;
    unsigned bpp;
    const char* fs;
    unsigned char want[16];
    unsigned padMask;    // a 32-bit pixel's bits that carry no channel (BGR10_XR's top two): not compared
} ClearFormat;

#define W32(v) (unsigned char)((v) & 0xff), (unsigned char)(((v) >> 8) & 0xff), \
               (unsigned char)(((v) >> 16) & 0xff), (unsigned char)(((v) >> 24) & 0xff)
#define W16(v) (unsigned char)((v) & 0xff), (unsigned char)(((v) >> 8) & 0xff)
static const ClearFormat kClearFormats[] = {
    {"rgba8", MTLPixelFormatRGBA8Unorm, 4, "fs_color", {0xff, 0xff, 0, 0}, 0},
    {"bgra8", MTLPixelFormatBGRA8Unorm, 4, "fs_color", {0, 0xff, 0xff, 0}, 0},
    {"rgba8srgb", MTLPixelFormatRGBA8Unorm_sRGB, 4, "fs_color", {0xff, 0xff, 0, 0}, 0},
    {"bgra8srgb", MTLPixelFormatBGRA8Unorm_sRGB, 4, "fs_color", {0, 0xff, 0xff, 0}, 0},
    {"rgb10a2", MTLPixelFormatRGB10A2Unorm, 4, "fs_color", {W32(0x000fffffu)}, 0},
    {"bgr10a2", MTLPixelFormatBGR10A2Unorm, 4, "fs_color", {W32(0x3ffffc00u)}, 0},
    {"b5g6r5", MTLPixelFormatB5G6R5Unorm, 2, "fs_color", {W16(0xffe0u)}, 0},
    {"a1bgr5", MTLPixelFormatA1BGR5Unorm, 2, "fs_color", {W16(0xffc0u)}, 0},
    {"abgr4", MTLPixelFormatABGR4Unorm, 2, "fs_color", {W16(0xff00u)}, 0},
    {"bgr5a1", MTLPixelFormatBGR5A1Unorm, 2, "fs_color", {W16(0x7fe0u)}, 0},
    {"rgba16f", MTLPixelFormatRGBA16Float, 8, "fs_color", {W16(0x3c00u), W16(0x3c00u), 0, 0, 0, 0}, 0},
    {"rg11b10f", MTLPixelFormatRG11B10Float, 4, "fs_color", {W32(0x3c0u | (0x3c0u << 11))}, 0},
    {"rgb9e5", MTLPixelFormatRGB9E5Float, 4, "fs_color", {W32(0x100u | (0x100u << 9) | (16u << 27))}, 0},
    {"rgba16u", MTLPixelFormatRGBA16Unorm, 8, "fs_color", {0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0}, 0},
    {"rgba32f", MTLPixelFormatRGBA32Float, 16, "fs_color", {W32(0x3f800000u), W32(0x3f800000u), 0, 0, 0, 0, 0, 0, 0, 0}, 0},
    {"rg8", MTLPixelFormatRG8Unorm, 2, "fs_color", {0xff, 0xff}, 0},
    {"rgba8u", MTLPixelFormatRGBA8Uint, 4, "fs_uint", {1, 1, 0, 0}, 0},
    // Extended range: 10-bit codes, 0 -> 384 and 1 -> 894; BGRA10_XR keeps each in the top of 16 bits.
    {"bgr10xr", MTLPixelFormatBGR10_XR, 4, "fs_color", {W32(384u | (894u << 10) | (894u << 20))}, 0xc0000000u},
    {"bgr10xrsrgb", MTLPixelFormatBGR10_XR_sRGB, 4, "fs_color", {W32(384u | (894u << 10) | (894u << 20))},
     0xc0000000u},
    {"bgra10xr", MTLPixelFormatBGRA10_XR, 8, "fs_color", {W16(384u << 6), W16(894u << 6), W16(894u << 6), W16(384u << 6)}, 0},
    {"bgra10xrsrgb", MTLPixelFormatBGRA10_XR_sRGB, 8, "fs_color",
     {W16(384u << 6), W16(894u << 6), W16(894u << 6), W16(384u << 6)}, 0},
};

static void hex(char* out, const unsigned char* bytes, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
}

static int clearOne(const ClearFormat* f, MTLStorageMode storage, int draw)
{
    const char* storageName = storage == MTLStorageModeShared ? "shared" : "private";
    const char* variant = draw ? "cleardraw" : "clear";
    id<MTLTexture> color = texture(f->format, storage, 1, 1);
    if (!color) {
        printf("mtlfrag mode=%s st=%s v=%s result=ERROR step=texture why=\"no texture\"\n", gMode, storageName, variant);
        return 2;
    }
    id<MTLRenderPipelineState> state = nil;
    if (draw) {
        NSError* error = nil;
        state = pipeline(rectPipeline(f->fs, f->format), &error);
        if (!state) {
            printf("mtlfrag mode=%s st=%s v=%s result=ERROR step=pipeline why=", gMode, storageName, variant);
            quoted(error.localizedDescription.UTF8String);
            putchar('\n');
            return 2;
        }
    }
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:colorPass(color, MTLClearColorMake(1, 1, 0, 0))];
    if (draw) {
        const float c[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        [e setRenderPipelineState:state];
        drawRect(e, params(0.5f, c, 0, 0, kSide / 2, kSide), 1);
    }
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, f->bpp);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        printf("mtlfrag mode=%s st=%s v=%s result=ERROR step=commit why=", gMode, storageName, variant);
        quoted(cb.error ? cb.error.localizedDescription.UTF8String : "the command buffer did not complete");
        putchar('\n');
        return 2;
    }
    unsigned char* bytes = out.contents;
    // Apple's GPU writes BGR10_XR's two unused bits as 0 on a clear and 1 on a draw: drop them.
    if (f->padMask)
        for (unsigned p = 0; p < kPixels; ++p) {
            uint32_t word;
            memcpy(&word, bytes + 4 * p, 4);
            word &= ~f->padMask;
            memcpy(bytes + 4 * p, &word, 4);
        }
    // Every pixel of a half must equal the packed colour; report the cleared (12, 9) and drawn (3, 9) pixels.
    unsigned bad = 0;
    for (unsigned p = 0; p < kPixels; ++p)
        bad += (unsigned)(memcmp(bytes + p * f->bpp, f->want, f->bpp) != 0);
    char cleared[40], drawn[40];
    hex(cleared, bytes + (9 * kSide + 12) * f->bpp, f->bpp);
    hex(drawn, bytes + (9 * kSide + 3) * f->bpp, f->bpp);
    printf("mtlfrag mode=%s st=%s v=%s cleared=%s drawn=%s bad=%u result=%s\n", gMode, storageName, variant, cleared,
           draw ? drawn : "-", bad, bad ? "WRONG" : "OK");
    return bad ? 1 : 0;
}

static int modeClear(const ClearFormat* f)
{
    int worst = 0;
    const MTLStorageMode storages[2] = {MTLStorageModePrivate, MTLStorageModeShared};
    for (int s = 0; s < 2; ++s)
        for (int draw = 0; draw < 2; ++draw) {
            const int rc = clearOne(f, storages[s], draw);
            worst = rc > worst ? rc : worst;
        }
    return worst;
}

// ---- Depth plane: side effects and early fragment tests [D10, D11] ----------------------------------------
// The pixels whose fragment function ran (fs_mark stores 1 at its pixel).
static unsigned marked(id<MTLBuffer> marks)
{
    unsigned count = 0;
    for (unsigned i = 0; i < kPixels; ++i)
        count += ((const unsigned*)marks.contents)[i] != 0;
    return count;
}

// kind: 0 depth fails, 1 depth passes, 2 stencil fails.
static int modeCount(int kind, int early)
{
    const int stencil = kind == 2;
    MTLRenderPipelineDescriptor* d = rectPipeline(early ? "fs_mark_early" : "fs_mark", MTLPixelFormatRGBA8Unorm);
    if (stencil)
        d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
    else
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    MTLDepthStencilDescriptor* ds = [MTLDepthStencilDescriptor new];
    if (stencil) {
        MTLStencilDescriptor* face = [MTLStencilDescriptor new];
        face.stencilCompareFunction = MTLCompareFunctionEqual;
        ds.frontFaceStencil = face;
        ds.backFaceStencil = face;
    } else {
        ds.depthCompareFunction = MTLCompareFunctionGreater;
        ds.depthWriteEnabled = NO;
    }
    id<MTLDepthStencilState> dss = [gDevice newDepthStencilStateWithDescriptor:ds];
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    MTLTextureDescriptor* zd = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:stencil ? MTLPixelFormatStencil8 : MTLPixelFormatDepth32Float
                                     width:kSide height:kSide mipmapped:NO];
    zd.storageMode = MTLStorageModePrivate;
    zd.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> zs = [gDevice newTextureWithDescriptor:zd];
    id<MTLBuffer> counter = [gDevice newBufferWithLength:kPixels * 4 options:MTLResourceStorageModeShared];
    memset(counter.contents, 0, kPixels * 4);
    MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0, 0, 0, 0));
    if (stencil) {
        p.stencilAttachment.texture = zs;
        p.stencilAttachment.loadAction = MTLLoadActionClear;
        p.stencilAttachment.clearStencil = 0;
        p.stencilAttachment.storeAction = MTLStoreActionDontCare;
    } else {
        p.depthAttachment.texture = zs;
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.clearDepth = 0.5;
        p.depthAttachment.storeAction = MTLStoreActionDontCare;
    }
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    [e setDepthStencilState:dss];
    [e setStencilReferenceValue:1];
    [e setFragmentBuffer:counter offset:0 atIndex:0];
    drawRect(e, params(kind == 1 ? 0.75f : 0.25f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned count = marked(counter);
    const unsigned red = countRed(out.contents, kPixels);
    // The pass draws red everywhere and runs the function per pixel; a failing test draws nothing. Whether
    // a failing late test still runs the function is the oracle's answer (the expected file).
    const int ok = kind == 1 ? (red == kPixels && count == kPixels) : red == 0;
    printf("mtlfrag mode=%s marked=%u red=%u result=%s\n", gMode, count, red, ok ? "OK" : "WRONG");
    return ok ? 0 : 1;
}

// Depth 1.0 cleared, the draw writes 0.25 with Always; the right half discards.
static int modeDiscard(int early)
{
    MTLRenderPipelineDescriptor* d = rectPipeline(early ? "fs_discard_early" : "fs_discard", MTLPixelFormatRGBA8Unorm);
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    MTLDepthStencilDescriptor* ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    ds.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [gDevice newDepthStencilStateWithDescriptor:ds];
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    MTLTextureDescriptor* zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:kSide height:kSide mipmapped:NO];
    zd.storageMode = MTLStorageModePrivate;
    zd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> depth = [gDevice newTextureWithDescriptor:zd];
    MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0, 0, 0, 0));
    p.depthAttachment.texture = depth;
    p.depthAttachment.loadAction = MTLLoadActionClear;
    p.depthAttachment.clearDepth = 1.0;
    p.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    [e setDepthStencilState:dss];
    drawRect(e, params(0.25f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> zout = readback(cb, depth, 0, 4);
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    unsigned written = 0, kept = 0, other = 0;
    for (unsigned i = 0; i < kPixels; ++i) {
        const float z = ((const float*)zout.contents)[i];
        if (z == 0.25f)
            ++written;
        else if (z == 1.0f)
            ++kept;
        else
            ++other;
    }
    const unsigned red = countRed(out.contents, kPixels);
    // Colour: the left half is red either way. Depth: the oracle decides (expected file).
    const int ok = red == kPixels / 2 && other == 0;
    printf("mtlfrag mode=%s depth_written=%u depth_kept=%u depth_other=%u red=%u result=%s\n", gMode, written, kept,
           other, red, ok ? "OK" : "WRONG");
    return ok ? 0 : 1;
}

// ---- MRT holes [B15, B16] ---------------------------------------------------------------------------------
static int modeMrt(unsigned present)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function("vs_rect");
    d.fragmentFunction = function("fs_mrt");
    id<MTLTexture> colors[3] = {nil, nil, nil};
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    for (unsigned i = 0; i < 3; ++i) {
        if (!(present & (1u << i)))
            continue;
        d.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
        colors[i] = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
        p.colorAttachments[i].texture = colors[i];
        p.colorAttachments[i].loadAction = MTLLoadActionClear;
        p.colorAttachments[i].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 0.5);
        p.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> outs[3] = {nil, nil, nil};
    for (unsigned i = 0; i < 3; ++i)
        if (colors[i])
            outs[i] = readback(cb, colors[i], 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    static const unsigned char want[3][4] = {{0, 255, 0, 255}, {255, 0, 0, 255}, {0, 0, 255, 255}};
    unsigned bad = 0;
    printf("mtlfrag mode=%s", gMode);
    for (unsigned i = 0; i < 3; ++i) {
        if (!outs[i])
            continue;
        const unsigned char* bytes = outs[i].contents;
        unsigned good = 0;
        for (unsigned px = 0; px < kPixels; ++px)
            good += (unsigned)(memcmp(bytes + 4 * px, want[i], 4) == 0);
        bad += kPixels - good;
        printf(" c%u=%u/%u px=%u,%u,%u,%u", i, good, kPixels, bytes[0], bytes[1], bytes[2], bytes[3]);
    }
    printf(" result=%s\n", bad ? "WRONG" : "OK");
    return bad ? 1 : 0;
}

// ---- Layered rendering [R5] --------------------------------------------------------------------------------
static int modeLayered(void)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function("vs_layer");
    d.fragmentFunction = function("fs_layer");
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 2);
    MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5));
    p.renderTargetArrayLength = 2;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 2);
    [e endEncoding];
    id<MTLBuffer> l0 = readback(cb, color, 0, 4), l1 = readback(cb, color, 1, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    unsigned red0 = 0, blue1 = 0;
    for (unsigned i = 0; i < kPixels; ++i) {
        const unsigned char* a = (const unsigned char*)l0.contents + 4 * i;
        const unsigned char* b = (const unsigned char*)l1.contents + 4 * i;
        red0 += (unsigned)(a[0] == 255 && a[1] == 0 && a[2] == 0 && a[3] == 255);
        blue1 += (unsigned)(b[0] == 0 && b[1] == 0 && b[2] == 255 && b[3] == 255);
    }
    const unsigned char* b = l1.contents;
    const int ok = red0 == kPixels && blue1 == kPixels;
    printf("mtlfrag mode=%s layer0_red=%u layer1_blue=%u layer1_px=%u,%u,%u,%u result=%s\n", gMode, red0, blue1, b[0],
           b[1], b[2], b[3], ok ? "OK" : "WRONG");
    return ok ? 0 : 1;
}

// ---- Visibility results [Q6] -------------------------------------------------------------------------------
static int modeVisibility(int accumulate)
{
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm), &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLBuffer> results = [gDevice newBufferWithLength:64 options:MTLResourceStorageModeShared];
    memset(results.contents, 0xee, 64);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    for (int pass = 0; pass < 2; ++pass) {
        MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0, 0, 0, 0));
        p.visibilityResultBuffer = results;
        if (@available(macOS 26.0, *))
            p.visibilityResultType = pass == 1 && accumulate ? MTLVisibilityResultTypeAccumulate
                                                             : MTLVisibilityResultTypeReset;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
        [e setRenderPipelineState:state];
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
        [e endEncoding];
    }
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned long long value = ((const unsigned long long*)results.contents)[1];
    const unsigned long long want = accumulate ? 2 * kPixels : kPixels;
    printf("mtlfrag mode=%s samples=%llu want=%llu result=%s\n", gMode, value, want, value == want ? "OK" : "WRONG");
    return value == want ? 0 : 1;
}

// Accumulate against values already in the buffer: slots 1..5 hold 1000, 4, 0, 1000, 5 before one pass of the
// given type that counts into slot 1, sets Boolean on slots 2, 3 and 5 and leaves slot 4 alone (slot 0 holds
// 0xeeee... throughout). Prints the slots; `want` is the Mac's answer (frag-mac-expected.txt).
static int modeVisibilityPrefilled(int accumulate, const unsigned long long want[6])
{
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm), &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLBuffer> results = [gDevice newBufferWithLength:64 options:MTLResourceStorageModeShared];
    unsigned long long* slots = results.contents;
    memset(slots, 0xee, 64);
    slots[1] = 1000;
    slots[2] = 4;
    slots[3] = 0;
    slots[4] = 1000;
    slots[5] = 5;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0, 0, 0, 0));
    p.visibilityResultBuffer = results;
    if (@available(macOS 26.0, *))
        p.visibilityResultType = accumulate ? MTLVisibilityResultTypeAccumulate : MTLVisibilityResultTypeReset;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:24];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:40];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    const int rc = complete(cb);
    if (rc)
        return rc;
    int good = 1;
    for (int i = 0; i < 6; ++i)
        good &= slots[i] == want[i];
    printf("mtlfrag mode=%s slots=%llx,%llu,%llu,%llu,%llu,%llu want=%llx,%llu,%llu,%llu,%llu,%llu result=%s\n", gMode,
           slots[0], slots[1], slots[2], slots[3], slots[4], slots[5], want[0], want[1], want[2], want[3], want[4],
           want[5], good ? "OK" : "WRONG");
    return good ? 0 : 1;
}

static int modeCounters(void)
{
    printf("mtlfrag mode=%s stage=%d draw=%d blit=%d dispatch=%d tile=%d result=ANSWER\n", gMode,
           [gDevice supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary],
           [gDevice supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary],
           [gDevice supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary],
           [gDevice supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary],
           [gDevice supportsCounterSampling:MTLCounterSamplingPointAtTileDispatchBoundary]);
    return 0;
}

// ---- Non-finite dynamic state [B23] ---------------------------------------------------------------------
static int modeNan(int bias)
{
    MTLRenderPipelineDescriptor* d = rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm);
    if (bias) {
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    } else {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
    }
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    MTLRenderPassDescriptor* p = colorPass(color, MTLClearColorMake(0, 0, 0, 0));
    id<MTLDepthStencilState> dss = nil;
    if (bias) {
        MTLTextureDescriptor* zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                      width:kSide height:kSide
                                                                                  mipmapped:NO];
        zd.storageMode = MTLStorageModePrivate;
        zd.usage = MTLTextureUsageRenderTarget;
        p.depthAttachment.texture = [gDevice newTextureWithDescriptor:zd];
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.clearDepth = 1.0;
        p.depthAttachment.storeAction = MTLStoreActionDontCare;
        MTLDepthStencilDescriptor* ds = [MTLDepthStencilDescriptor new];
        ds.depthCompareFunction = MTLCompareFunctionAlways;
        ds.depthWriteEnabled = YES;
        dss = [gDevice newDepthStencilStateWithDescriptor:ds];
    }
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    if (bias) {
        [e setDepthStencilState:dss];
        [e setDepthBias:NAN slopeScale:0.0f clamp:0.0f];
    } else {
        [e setBlendColorRed:NAN green:0.0f blue:0.0f alpha:0.0f];
    }
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned red = countRed(out.contents, kPixels);
    printf("mtlfrag mode=%s red=%u want=%u result=%s\n", gMode, red, kPixels, red == kPixels ? "OK" : "WRONG");
    return red == kPixels ? 0 : 1;
}

// ---- MSAA with a side-effect draw [R23] -------------------------------------------------------------------
static int modeMsaaSideEffect(void)
{
    MTLRenderPipelineDescriptor* d = rectPipeline("fs_mark", MTLPixelFormatRGBA8Unorm);
    d.rasterSampleCount = 4;
    NSError* error = nil;
    id<MTLRenderPipelineState> counting = pipeline(d, &error);
    if (!counting)
        return fail("pipeline", error, "no pipeline");
    MTLRenderPipelineDescriptor* plain = rectPipeline("fs_color", MTLPixelFormatRGBA8Unorm);
    plain.rasterSampleCount = 4;
    id<MTLRenderPipelineState> drawing = pipeline(plain, &error);
    if (!drawing)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> msaa = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 4, 1);
    id<MTLTexture> resolve = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLBuffer> counter = [gDevice newBufferWithLength:kPixels * 4 options:MTLResourceStorageModeShared];
    memset(counter.contents, 0, kPixels * 4);
    MTLRenderPassDescriptor* p = colorPass(msaa, MTLClearColorMake(0, 0, 0, 0));
    p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    p.colorAttachments[0].resolveTexture = resolve;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:counting];
    [e setFragmentBuffer:counter offset:0 atIndex:0];
    drawRect(e, params(0.5f, kRed, 0, 0, kSide / 2, kSide), 1);
    [e setRenderPipelineState:drawing];
    drawRect(e, params(0.5f, kRed, kSide / 2, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, resolve, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    // The first draw covers the left half: its function marks those pixels.
    const unsigned count = marked(counter);
    const unsigned red = countRed(out.contents, kPixels);
    const int ok = red == kPixels && count == kPixels / 2;
    printf("mtlfrag mode=%s marked=%u red=%u want=%u result=%s\n", gMode, count, red, kPixels, ok ? "OK" : "WRONG");
    return ok ? 0 : 1;
}

// ---- Mutable-format views [R2] ---------------------------------------------------------------------------
static int viewOne(MTLPixelFormat base, MTLPixelFormat view, MTLStorageMode storage, const unsigned char want[2][4])
{
    const char* storageName = storage == MTLStorageModeShared ? "shared" : "private";
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:base width:kSide height:kSide
                                                                             mipmapped:NO];
    d.storageMode = storage;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> texture = [gDevice newTextureWithDescriptor:d];
    id<MTLTexture> viewTexture = [texture newTextureViewWithPixelFormat:view];
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(rectPipeline("fs_color", view), &error);
    if (!texture || !viewTexture || !state) {
        printf("mtlfrag mode=%s st=%s result=ERROR step=setup why=", gMode, storageName);
        quoted(error ? error.localizedDescription.UTF8String : "no texture or view");
        putchar('\n');
        return 2;
    }
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:colorPass(viewTexture, MTLClearColorMake(1, 0, 0, 1))];
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    [e setRenderPipelineState:state];
    drawRect(e, params(0.5f, blue, 0, 0, kSide / 2, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, texture, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned char* bytes = out.contents;
    unsigned bad = 0;
    for (unsigned y = 0; y < kSide; ++y)
        for (unsigned x = 0; x < kSide; ++x)
            bad += (unsigned)(memcmp(bytes + 4 * (y * kSide + x), want[x < kSide / 2], 4) != 0);
    char cleared[12], drawn[12];
    hex(cleared, bytes + 4 * (9 * kSide + 12), 4);
    hex(drawn, bytes + 4 * (9 * kSide + 3), 4);
    printf("mtlfrag mode=%s st=%s cleared=%s drawn=%s bad=%u result=%s\n", gMode, storageName, cleared, drawn, bad,
           bad ? "WRONG" : "OK");
    return bad ? 1 : 0;
}

static int modeView(int rgbaView)
{
    // The view's channel 0 is the texture's byte 0 for RGBA8, byte 2 for BGRA8. [0] cleared, [1] drawn.
    static const unsigned char rgba[2][4] = {{0xff, 0, 0, 0xff}, {0, 0, 0xff, 0xff}};
    static const unsigned char bgra[2][4] = {{0, 0, 0xff, 0xff}, {0xff, 0, 0, 0xff}};
    int worst = 0;
    const MTLStorageMode storages[2] = {MTLStorageModePrivate, MTLStorageModeShared};
    for (int s = 0; s < 2; ++s) {
        const int rc = rgbaView ? viewOne(MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm, storages[s], rgba)
                                : viewOne(MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, storages[s], bgra);
        worst = rc > worst ? rc : worst;
    }
    return worst;
}

// ---- Multisample resolve of RGB9E5 [R19] -------------------------------------------------------------------
static void rgb9e5(uint32_t word, float out[3])
{
    const int exponent = (int)(word >> 27) - 15 - 9;
    for (int c = 0; c < 3; ++c)
        out[c] = ldexpf((float)((word >> (9 * c)) & 0x1ff), exponent);
}

static int modeMsaaResolve(int shared9e5)
{
    const MTLPixelFormat format = shared9e5 ? MTLPixelFormatRGB9E5Float : MTLPixelFormatRGBA16Float;
    const unsigned bpp = shared9e5 ? 4 : 8;
    MTLRenderPipelineDescriptor* d = rectPipeline("fs_half_samples", format);
    d.rasterSampleCount = 4;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> msaa = texture(format, MTLStorageModePrivate, 4, 1);
    id<MTLTexture> resolve = texture(format, MTLStorageModePrivate, 1, 1);
    MTLRenderPassDescriptor* p = colorPass(msaa, MTLClearColorMake(0, 0, 0, 0));
    p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    p.colorAttachments[0].resolveTexture = resolve;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    const float color[4] = {0.5f, 0.25f, 1.0f, 1.0f};
    [e setRenderPipelineState:state];
    drawRect(e, params(0.5f, color, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, resolve, 0, bpp);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const float want[3] = {0.25f, 0.125f, 0.5f};
    unsigned bad = 0;
    float got[3] = {0, 0, 0};
    for (unsigned i = 0; i < kPixels; ++i) {
        const unsigned char* px = (const unsigned char*)out.contents + i * bpp;
        if (shared9e5) {
            uint32_t word;
            memcpy(&word, px, 4);
            rgb9e5(word, got);
        } else {
            for (int c = 0; c < 3; ++c) {
                __fp16 h;
                memcpy(&h, px + 2 * c, 2);
                got[c] = (float)h;
            }
        }
        for (int c = 0; c < 3; ++c)
            bad += (unsigned)(fabsf(got[c] - want[c]) > 2.0f / 512.0f);
    }
    char pixel[20];
    hex(pixel, (const unsigned char*)out.contents + (9 * kSide + 3) * bpp, bpp);
    printf("mtlfrag mode=%s pixel=%s r=%.4f g=%.4f b=%.4f bad=%u result=%s\n", gMode, pixel, got[0], got[1], got[2],
           bad, bad ? "WRONG" : "OK");
    return bad ? 1 : 0;
}

// ---- Graphics-stage buffer atomics ------------------------------------------------------------------------
// vertex: vs_atomic ORs 1 << vertex_id into a word (want 0x3f for six vertices); fragment: fs_atomic adds 1 per
// pixel and stores the value it saw (want a count of 256 and every value 0..255 once).
static int modeAtomic(int vertexStage)
{
    MTLRenderPipelineDescriptor* d = rectPipeline(vertexStage ? "fs_color" : "fs_atomic", MTLPixelFormatRGBA8Unorm);
    if (vertexStage)
        d.vertexFunction = function("vs_atomic");
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLBuffer> word = [gDevice newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> seen = [gDevice newBufferWithLength:kPixels * 4 options:MTLResourceStorageModeShared];
    memset(word.contents, 0, 16);
    memset(seen.contents, 0xff, kPixels * 4);
    id<MTLTexture> color = texture(MTLPixelFormatRGBA8Unorm, MTLStorageModePrivate, 1, 1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:colorPass(color, MTLClearColorMake(0, 0, 0, 0))];
    [e setRenderPipelineState:state];
    if (vertexStage) {
        [e setVertexBuffer:word offset:0 atIndex:2];
    } else {
        [e setFragmentBuffer:word offset:0 atIndex:0];
        [e setFragmentBuffer:seen offset:0 atIndex:1];
    }
    drawRect(e, params(0.5f, kRed, 0, 0, kSide, kSide), 1);
    [e endEncoding];
    id<MTLBuffer> out = readback(cb, color, 0, 4);
    const int rc = complete(cb);
    if (rc)
        return rc;
    const unsigned red = countRed(out.contents, kPixels);
    const unsigned value = ((const unsigned*)word.contents)[0];
    if (vertexStage) {
        const int good = value == 0x3f && red == kPixels;
        printf("mtlfrag mode=%s bits=0x%x want=0x3f red=%u result=%s\n", gMode, value, red, good ? "OK" : "WRONG");
        return good ? 0 : 1;
    }
    unsigned char once[kPixels] = {0};
    unsigned distinct = 0;
    for (unsigned i = 0; i < kPixels; ++i) {
        const unsigned v = ((const unsigned*)seen.contents)[i];
        if (v < kPixels && !once[v]++)
            ++distinct;
    }
    const int good = value == kPixels && distinct == kPixels && red == kPixels;
    printf("mtlfrag mode=%s count=%u want=%u distinct=%u red=%u result=%s\n", gMode, value, kPixels, distinct, red,
           good ? "OK" : "WRONG");
    return good ? 0 : 1;
}

// ---- Modes -----------------------------------------------------------------------------------------------
typedef struct {
    const char* name;
    int gmemOnly;    // multisample: no SYSMEM override
} Mode;

static const Mode kModes[] = {
    {"blend-add", 0}, {"blend-sub", 0}, {"blend-rsub", 0}, {"blend-min", 0}, {"blend-max", 0},
    {"blendf-sub", 0}, {"blendf-rsub", 0}, {"unspec", 0}, {"unspec-mask", 0},
    {"mask-rg", 0}, {"mask-unspec", 0}, {"mask-unspec-blend", 0}, {"mask-unspec-red", 0}, {"vs-atomic", 0},
    {"fs-atomic", 0},
    {"late-depth", 0}, {"pass-depth", 0}, {"late-stencil", 0}, {"eft-depth", 0}, {"eft-stencil", 0},
    {"discard", 0}, {"eft-discard", 0}, {"mrt-hole1", 0}, {"mrt-hole2", 0}, {"mrt-gap", 0}, {"layered", 0},
    {"vis-reset", 0}, {"vis-accum", 0}, {"vis-reset-pre", 0}, {"vis-accum-pre", 0}, {"counters", 0}, {"nan-blend", 0}, {"nan-bias", 0}, {"msaa-sidefx", 1},
    {"view-rgba", 0}, {"view-bgra", 0}, {"msaa-rgb9e5", 1}, {"msaa-rgba16f", 1},
};

static int run(const char* mode)
{
    if (!strncmp(mode, "clear-", 6)) {
        for (size_t i = 0; i < sizeof kClearFormats / sizeof kClearFormats[0]; ++i)
            if (!strcmp(mode + 6, kClearFormats[i].name))
                return modeClear(&kClearFormats[i]);
        return -1;
    }
    if (!strcmp(mode, "blend-add")) return modeBlend(MTLBlendOperationAdd, 0);
    if (!strcmp(mode, "blend-sub")) return modeBlend(MTLBlendOperationSubtract, 0);
    if (!strcmp(mode, "blend-rsub")) return modeBlend(MTLBlendOperationReverseSubtract, 0);
    if (!strcmp(mode, "blend-min")) return modeBlend(MTLBlendOperationMin, 0);
    if (!strcmp(mode, "blend-max")) return modeBlend(MTLBlendOperationMax, 0);
    if (!strcmp(mode, "blendf-sub")) return modeBlend(MTLBlendOperationSubtract, 1);
    if (!strcmp(mode, "blendf-rsub")) return modeBlend(MTLBlendOperationReverseSubtract, 1);
    if (!strcmp(mode, "unspec")) return modeUnspecialized(0);
    if (!strcmp(mode, "unspec-mask")) return modeUnspecialized(1);
    if (!strcmp(mode, "mask-rg")) return modeMaskChannels(MTLColorWriteMaskRed | MTLColorWriteMaskGreen, 0, "RG");
    if (!strcmp(mode, "mask-unspec")) return modeMaskChannels(0x10, 0, "RGBA");
    if (!strcmp(mode, "mask-unspec-blend")) return modeMaskChannels(0x10, 1, "RGBA");
    if (!strcmp(mode, "mask-unspec-red")) return modeMaskChannels(0x10 | MTLColorWriteMaskRed, 0, "RGBA");
    if (!strcmp(mode, "vs-atomic")) return modeAtomic(1);
    if (!strcmp(mode, "fs-atomic")) return modeAtomic(0);
    if (!strcmp(mode, "late-depth")) return modeCount(0, 0);
    if (!strcmp(mode, "pass-depth")) return modeCount(1, 0);
    if (!strcmp(mode, "late-stencil")) return modeCount(2, 0);
    if (!strcmp(mode, "eft-depth")) return modeCount(0, 1);
    if (!strcmp(mode, "eft-stencil")) return modeCount(2, 1);
    if (!strcmp(mode, "discard")) return modeDiscard(0);
    if (!strcmp(mode, "eft-discard")) return modeDiscard(1);
    if (!strcmp(mode, "mrt-hole1")) return modeMrt(0x2);
    if (!strcmp(mode, "mrt-hole2")) return modeMrt(0x4);
    if (!strcmp(mode, "mrt-gap")) return modeMrt(0x5);
    if (!strcmp(mode, "layered")) return modeLayered();
    if (!strcmp(mode, "vis-reset")) return modeVisibility(0);
    if (!strcmp(mode, "vis-accum")) return modeVisibility(1);
    if (!strcmp(mode, "vis-reset-pre")) {
        static const unsigned long long want[6] = {0xeeeeeeeeeeeeeeeeull, 256, 1, 1, 1000, 1};
        return modeVisibilityPrefilled(0, want);
    }
    if (!strcmp(mode, "vis-accum-pre")) {
        static const unsigned long long want[6] = {0xeeeeeeeeeeeeeeeeull, 1256, 5, 1, 1000, 5};
        return modeVisibilityPrefilled(1, want);
    }
    if (!strcmp(mode, "counters")) return modeCounters();
    if (!strcmp(mode, "nan-blend")) return modeNan(0);
    if (!strcmp(mode, "nan-bias")) return modeNan(1);
    if (!strcmp(mode, "msaa-sidefx")) return modeMsaaSideEffect();
    if (!strcmp(mode, "view-rgba")) return modeView(1);
    if (!strcmp(mode, "view-bgra")) return modeView(0);
    if (!strcmp(mode, "msaa-rgb9e5")) return modeMsaaResolve(1);
    if (!strcmp(mode, "msaa-rgba16f")) return modeMsaaResolve(0);
    return -1;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc == 2 && (!strcmp(argv[1], "--list") || !strcmp(argv[1], "--gmem-only"))) {
            const int gmemOnly = !strcmp(argv[1], "--gmem-only");
            for (size_t i = 0; i < sizeof kModes / sizeof kModes[0]; ++i)
                if (!gmemOnly || kModes[i].gmemOnly)
                    printf("%s\n", kModes[i].name);
            if (!gmemOnly)
                for (size_t i = 0; i < sizeof kClearFormats / sizeof kClearFormats[0]; ++i)
                    printf("clear-%s\n", kClearFormats[i].name);
            return 0;
        }
        if (argc != 2) {
            fprintf(stderr, "usage: mtlfrag MODE | --list | --gmem-only\n");
            return 2;
        }
        gMode = argv[1];
        gDevice = MTLCreateSystemDefaultDevice();
        if (!gDevice)
            return fail("device", nil, "no Metal device");
        fprintf(stderr, "mtlfrag: device %s\n", gDevice.name.UTF8String);
        NSError* error = nil;
        NSString* path = libraryPath();
        gLibrary = path ? [gDevice newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error] : nil;
        if (!gLibrary)
            return fail("library", error, "no shader library");
        gQueue = [gDevice newCommandQueue];
        int rc = -1;
        @try {
            rc = run(gMode);
        } @catch (NSException* e) {
            return fail("exception", nil, e.reason.UTF8String);
        }
        if (rc < 0) {
            fprintf(stderr, "mtlfrag: unknown mode %s\n", gMode);
            return 2;
        }
        return rc;
    }
}
