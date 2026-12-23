/* SPDX-License-Identifier: MIT */
// mtltexvtx: the Mesa texture / vertex audit's rows (W-136) as Metal work with exact expected bytes, run on the
// Mac's GPU (the oracle) and on the tablet (the Direct driver, installed or redirected into this process only).
// Usage: mtltexvtx MODE | mtltexvtx --list | mtltexvtx --all | mtltexvtx --device
//   tri         one red triangle over a 16 x 16 RGBA8 target (the known positive)
//   border0..2  clampToBorderColor with Metal border colour 0 (transparent black), 1 (opaque black),
//               2 (opaque white): the middle 8 x 8 samples a grey texture, the rest is the border         [S12]
//   bordercs    the same sampler (opaque white) in a compute kernel: border, inside, border           [S18]
//   redavg, redmin, redmax
//               one linear sample in the middle of a 2 x 2 texture with reduction weighted average,
//               minimum, maximum (macOS 26 MTLSamplerDescriptor.reductionMode)                       [S14]
//   redmincs, redmaxcs
//               the minimum and maximum sample in a compute kernel                                   [S14]
//   fbf, fbfgmem, fbfsys
//               a 64 x 64 pattern, then [[color(0)]] read back and written with red and green swapped,
//               in the pass mode the driver picks, forced GMEM and forced SYSMEM (PIANO_DIRECT_RENDER_MODE,
//               which only the tablet's Direct driver reads)                                       [T20, T19]
//   fbfmless    the same with a memoryless attachment 0 (GMEM by construction), result in attachment 1 [T20]
//   attr15, attr16, attr20, attr30
//               the position from [[attribute(N)]] (Metal allows 0..30)                                [V20]
//   vtx11       a FloatRG11B10 colour attribute (1.0, 0.5, 0.25) into an RGBA32Float target            [V2]
//   wide        a Float4 position attribute at offset 0 of a stride-8 layout (legal Metal; .xy used)   [V23]
//   vtxoob, instoob
//               a colour attribute (UChar4Normalized, stride 4) fetched past its buffer's end: four columns,
//               the first two in range (red, green), the last two past the end, per vertex (vtxoob) or per
//               instance (instoob). The bytes after the buffer are a second buffer of the same heap holding
//               192 (an unclamped fetch reads them; nothing outside the heap is read). Answers what the two
//               columns past the end get: oob=zero (the fetch reads 0), sentinel, other         [V24]
//   inststraddle  instoob with a UShort4Normalized colour at stride 8 and the third instance's fetch across
//               the end: x, y in the buffer (0x8080: 128), z, w past it (192). Answers what that fetch gets:
//               straddle=zero (0,0,0: the whole fetch is clamped), read (128,128,192: the bytes past the
//               end are read), part (128,128,0), other; oob= is the fourth column, wholly past the end  [V24]
//   restart     an indexed triangle list 0 1 2 0xffff 3 4 5: Metal restarts strips only, so a list draws
//               (0 1 2) and (65535 3 4)                                                              [V29]
//   restartstrip  the same indices as a triangle strip: (0 1 2) and (3 4 5)                       [V29]
//   msview      a 4x MSAA BGRA8 texture cleared red, read through an RGBA8 view: blue                    [T8]
//   cubeview    a six-layer 2D array (one colour per layer) sampled through a cube view          [extra row]
//   copysame    texture copy RGBA8Unorm -> RGBA8Unorm (a shared source, a private shader-read destination)
//               bytes unchanged (Metal's copy requires equal formats)                         [B6, B7, B8]
//   rmw         compute read-modify-write of an R32Uint storage texture, then a neighbour read          [T30]
//   clearu, clearug
//               an RGBA8Uint pass cleared to (1, 2, 3, 4), in the mode the driver picks and forced GMEM [B14]
//   srgbup, rgbaup
//               replaceRegion then getBytes of a 64 x 64 RGBA8Unorm_sRGB / RGBA8Unorm texture         [B10, B5]
//   clear16f    an RGBA16Float pass cleared to (0.1, 1/3, 0.7, 2/3): the four halves, round to nearest  [B24]
//   ms16f       a 4x MSAA RGBA16Float pass, cleared, the left half drawn red, resolved                   [B18]
//   ms9e5       the same in RGB9E5Float                                                               [B17]
// Extra modes, not in --list: uses Metal itself refuses (measured on the M5 Pro 12-23, Metal's own assertion or
// MTL_DEBUG_LAYER=1): view3d (3D -> 2D array view, T24), viewbc1 (BC1 -> RG32Uint view, T22/T23), copybgra,
// copyuint, copysrgb (texture copies between unequal formats, B8), mipbc1 (generateMipmaps on BC1, B22).
// The shaders are mtltexvtx.metallib next to the executable (MTLTEXVTX_LIBRARY overrides the path).
// Output: mtltexvtx mode=M ok=N/T result=OK|WRONG|ERROR|ANSWER [first=x,y got=... want=...] [step=S why="..."]
// Exit status: 0 OK or ANSWER, 1 WRONG, 2 setup or driver error.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <simd/simd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const kModes[] = {"tri", "border0", "border1", "border2", "bordercs", "redavg", "redmin",
    "redmax", "redmincs", "redmaxcs", "fbf", "fbfgmem", "fbfsys", "fbfmless", "attr15", "attr16", "attr20", "attr30", "vtx11", "wide",
    "vtxoob", "instoob", "inststraddle", "restart", "restartstrip", "msview", "cubeview", "copysame", "rmw", "clearu", "clearug", "srgbup", "rgbaup",
    "clear16f", "ms16f", "ms9e5"};
static const char* const kExtraModes[] = {"view3d", "viewbc1", "copybgra", "copyuint", "copysrgb", "mipbc1"};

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
    printf("mtltexvtx mode=%s result=ERROR step=%s why=", gMode, step);
    quoted(error ? error.localizedDescription.UTF8String : detail);
    putchar('\n');
    return 2;
}

static int answer(const char* text)
{
    printf("mtltexvtx mode=%s %s result=ANSWER\n", gMode, text);
    return 0;
}

static NSString* libraryPath(void)
{
    const char* forced = getenv("MTLTEXVTX_LIBRARY");
    if (forced && *forced)
        return @(forced);
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) != 0)
        return nil;
    return [[@(path) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"mtltexvtx.metallib"];
}

static id<MTLFunction> function(const char* name)
{
    return name ? [gLibrary newFunctionWithName:@(name)] : nil;
}

static id<MTLTexture> texture2d(MTLPixelFormat format, NSUInteger width, NSUInteger height, MTLTextureUsage usage,
                                MTLStorageMode storage, NSUInteger samples)
{
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:NO];
    d.storageMode = storage;
    d.usage = usage;
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    }
    return [gDevice newTextureWithDescriptor:d];
}

static id<MTLTexture> target(MTLPixelFormat format, NSUInteger side)
{
    return texture2d(format, side, side, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
                     MTLStorageModePrivate, 1);
}

// Copies (level 0, slice 0 of) texture into out after cb's work, then commits and waits.
static int finish(id<MTLCommandBuffer> cb, id<MTLTexture> texture, NSUInteger bpp, void* out)
{
    const NSUInteger w = texture ? texture.width : 0, h = texture ? texture.height : 0;
    id<MTLBuffer> pixels = nil;
    if (texture) {
        pixels = [gDevice newBufferWithLength:w * h * bpp options:MTLResourceStorageModeShared];
        memset(pixels.contents, 0x7f, w * h * bpp);
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1) toBuffer:pixels destinationOffset:0
       destinationBytesPerRow:w * bpp destinationBytesPerImage:w * h * bpp];
        [blit endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        return fail("commit", cb.error, "the command buffer did not complete");
    if (texture)
        memcpy(out, pixels.contents, w * h * bpp);
    return 0;
}

static void printPixel(const unsigned char* p, NSUInteger bpp)
{
    for (NSUInteger i = 0; i < bpp; ++i)
        printf("%s%u", i ? "," : "", p[i]);
}

// Byte-exact comparison of a w x h image of bpp-byte pixels.
static int judge(const void* gotBytes, const void* wantBytes, NSUInteger bpp, NSUInteger w, NSUInteger h,
                 const char* extra)
{
    const unsigned char* got = gotBytes;
    const unsigned char* want = wantBytes;
    if (getenv("MTLTEXVTX_DUMP")) {
        // One character per pixel to stderr: '=' as expected, 'x' otherwise.
        for (NSUInteger y = 0; y < h; ++y) {
            for (NSUInteger x = 0; x < w; ++x)
                fputc(memcmp(got + (y * w + x) * bpp, want + (y * w + x) * bpp, bpp) ? 'x' : '=', stderr);
            fputc('\n', stderr);
        }
    }
    NSUInteger ok = 0, first = w * h;
    for (NSUInteger p = 0; p < w * h; ++p) {
        if (!memcmp(got + p * bpp, want + p * bpp, bpp))
            ++ok;
        else if (first == w * h)
            first = p;
    }
    printf("mtltexvtx mode=%s ok=%lu/%lu", gMode, (unsigned long)ok, (unsigned long)(w * h));
    if (extra)
        printf(" %s", extra);
    printf(" result=%s", ok == w * h ? "OK" : "WRONG");
    if (ok != w * h) {
        printf(" first=%lu,%lu got=", (unsigned long)(first % w), (unsigned long)(first / w));
        printPixel(got + first * bpp, bpp);
        printf(" want=");
        printPixel(want + first * bpp, bpp);
    }
    putchar('\n');
    return ok == w * h ? 0 : 1;
}

static id<MTLRenderPipelineState> pipeline(const char* vs, const char* fs, const MTLPixelFormat* formats,
                                           unsigned count, NSUInteger samples, MTLVertexDescriptor* vertex,
                                           NSError** error)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function(vs);
    d.fragmentFunction = function(fs);
    if (!d.vertexFunction || (fs && !d.fragmentFunction)) {
        *error = [NSError errorWithDomain:@"mtltexvtx" code:1
                                 userInfo:@{NSLocalizedDescriptionKey : @"a shader is missing from the library"}];
        return nil;
    }
    d.rasterSampleCount = samples;
    d.vertexDescriptor = vertex;
    for (unsigned i = 0; i < count; ++i)
        d.colorAttachments[i].pixelFormat = formats[i];
    return [gDevice newRenderPipelineStateWithDescriptor:d error:error];
}

static MTLRenderPassDescriptor* clearPass(id<MTLTexture> color, MTLClearColor clear)
{
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = color;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = clear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    return p;
}

static void fillRGBA(unsigned char* want, NSUInteger pixels, unsigned r, unsigned g, unsigned b, unsigned a)
{
    for (NSUInteger p = 0; p < pixels; ++p) {
        want[4 * p] = (unsigned char)r;
        want[4 * p + 1] = (unsigned char)g;
        want[4 * p + 2] = (unsigned char)b;
        want[4 * p + 3] = (unsigned char)a;
    }
}

// One full-target draw (tv_full + fs) into a fresh side x side RGBA8 target cleared to grey.
static int drawFull(const char* fs, NSUInteger side, void (^bind)(id<MTLRenderCommandEncoder>), unsigned char* out)
{
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_full", fs, &format, 1, 1, nil, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, side);
    if (!color)
        return fail("texture", nil, "no target");
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    if (bind)
        bind(e);
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    return finish(cb, color, 4, out);
}

static int modeTri(void)
{
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = drawFull("tv_red", 16, nil, out);
    if (rc)
        return rc;
    fillRGBA(want, 256, 255, 0, 0, 255);
    return judge(out, want, 4, 16, 16, NULL);
}

static id<MTLTexture> sharedTexture(MTLPixelFormat format, NSUInteger w, NSUInteger h, const void* bytes,
                                    NSUInteger rowBytes, MTLTextureUsage usage)
{
    id<MTLTexture> t = texture2d(format, w, h, usage, MTLStorageModeShared, 1);
    if (t && bytes)
        [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bytes bytesPerRow:rowBytes];
    return t;
}

static id<MTLTexture> greyTexture(void)
{
    unsigned char texels[4 * 4 * 4];
    fillRGBA(texels, 16, 64, 128, 192, 255);
    return sharedTexture(MTLPixelFormatRGBA8Unorm, 4, 4, texels, 16, MTLTextureUsageShaderRead);
}

static id<MTLSamplerState> borderSampler(MTLSamplerBorderColor border)
{
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    s.minFilter = MTLSamplerMinMagFilterNearest;
    s.magFilter = MTLSamplerMinMagFilterNearest;
    s.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
    s.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
    s.rAddressMode = MTLSamplerAddressModeClampToBorderColor;
    s.borderColor = border;
    return [gDevice newSamplerStateWithDescriptor:s];
}

static int modeBorder(MTLSamplerBorderColor border)
{
    id<MTLTexture> texture = greyTexture();
    id<MTLSamplerState> sampler = borderSampler(border);
    if (!texture || !sampler)
        return fail("resources", nil, "no texture or sampler");
    const simd_float2 size = {16.0f, 16.0f};
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = drawFull("tv_border", 16, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentTexture:texture atIndex:0];
        [e setFragmentSamplerState:sampler atIndex:0];
        [e setFragmentBytes:&size length:sizeof size atIndex:0];
    }, out);
    if (rc)
        return rc;
    const unsigned b = border == MTLSamplerBorderColorOpaqueWhite ? 255 : 0;
    const unsigned a = border == MTLSamplerBorderColorTransparentBlack ? 0 : 255;
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            unsigned char* px = want + 4 * (y * 16 + x);
            if (x >= 4 && x < 12 && y >= 4 && y < 12)
                fillRGBA(px, 1, 64, 128, 192, 255);
            else
                fillRGBA(px, 1, b, b, b, a);
        }
    char extra[32];
    snprintf(extra, sizeof extra, "border=%lu", (unsigned long)border);
    return judge(out, want, 4, 16, 16, extra);
}

static int modeBorderCompute(void)
{
    id<MTLTexture> texture = greyTexture();
    id<MTLSamplerState> sampler = borderSampler(MTLSamplerBorderColorOpaqueWhite);
    id<MTLFunction> kernel = function("tv_border_cs");
    NSError* error = nil;
    id<MTLComputePipelineState> state = kernel ? [gDevice newComputePipelineStateWithFunction:kernel error:&error] : nil;
    if (!texture || !sampler || !state)
        return fail("resources", error, "no texture, sampler or kernel");
    id<MTLBuffer> out = [gDevice newBufferWithLength:3 * 16 options:MTLResourceStorageModeShared];
    memset(out.contents, 0x7f, 3 * 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:state];
    [e setTexture:texture atIndex:0];
    [e setSamplerState:sampler atIndex:0];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    const int rc = finish(cb, nil, 0, NULL);
    if (rc)
        return rc;
    // Float results as unorm bytes of the three samples.
    unsigned char got[3 * 4], want[3 * 4];
    const float* f = out.contents;
    for (unsigned i = 0; i < 12; ++i)
        got[i] = (unsigned char)lrintf(fminf(fmaxf(f[i], 0.0f), 1.0f) * 255.0f);
    fillRGBA(want, 1, 255, 255, 255, 255);
    fillRGBA(want + 4, 1, 64, 128, 192, 255);
    fillRGBA(want + 8, 1, 255, 255, 255, 255);
    return judge(got, want, 4, 3, 1, NULL);
}

static int modeReduce(unsigned reduction)
{
    // R and G take different orders, so a min/max of the wrong channel cannot pass.
    const unsigned char texels[2 * 2 * 4] = {0, 200, 255, 255, 60, 100, 255, 255,
                                             120, 40, 255, 255, 240, 20, 255, 255};
    id<MTLTexture> texture = sharedTexture(MTLPixelFormatRGBA8Unorm, 2, 2, texels, 8, MTLTextureUsageShaderRead);
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    s.minFilter = MTLSamplerMinMagFilterLinear;
    s.magFilter = MTLSamplerMinMagFilterLinear;
    if (@available(macOS 26.0, *))
        s.reductionMode = (MTLSamplerReductionMode)reduction;
    else if (reduction)
        return answer("reductionMode=unavailable");
    id<MTLSamplerState> sampler = [gDevice newSamplerStateWithDescriptor:s];
    if (!texture || !sampler)
        return fail("resources", nil, "no texture or sampler");
    unsigned char out[4 * 4 * 4], want[4 * 4 * 4];
    const int rc = drawFull("tv_reduce", 4, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentTexture:texture atIndex:0];
        [e setFragmentSamplerState:sampler atIndex:0];
    }, out);
    if (rc)
        return rc;
    if (reduction == 1)
        fillRGBA(want, 16, 0, 20, 255, 255);
    else if (reduction == 2)
        fillRGBA(want, 16, 240, 200, 255, 255);
    else
        fillRGBA(want, 16, 105, 90, 255, 255);
    return judge(out, want, 4, 4, 4, NULL);
}

static int modeReduceCompute(unsigned reduction)
{
    const unsigned char texels[2 * 2 * 4] = {0, 200, 255, 255, 60, 100, 255, 255,
                                             120, 40, 255, 255, 240, 20, 255, 255};
    id<MTLTexture> texture = sharedTexture(MTLPixelFormatRGBA8Unorm, 2, 2, texels, 8, MTLTextureUsageShaderRead);
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    s.minFilter = MTLSamplerMinMagFilterLinear;
    s.magFilter = MTLSamplerMinMagFilterLinear;
    if (@available(macOS 26.0, *))
        s.reductionMode = (MTLSamplerReductionMode)reduction;
    else
        return answer("reductionMode=unavailable");
    id<MTLSamplerState> sampler = [gDevice newSamplerStateWithDescriptor:s];
    id<MTLFunction> kernel = function("tv_reduce_cs");
    NSError* error = nil;
    id<MTLComputePipelineState> state = kernel ? [gDevice newComputePipelineStateWithFunction:kernel error:&error] : nil;
    if (!texture || !sampler || !state)
        return fail("resources", error, "no texture, sampler or kernel");
    id<MTLBuffer> out = [gDevice newBufferWithLength:16 options:MTLResourceStorageModeShared];
    memset(out.contents, 0x7f, 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:state];
    [e setTexture:texture atIndex:0];
    [e setSamplerState:sampler atIndex:0];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    const int rc = finish(cb, nil, 0, NULL);
    if (rc)
        return rc;
    unsigned char got[4], want[4];
    const float* f = out.contents;
    for (unsigned i = 0; i < 4; ++i)
        got[i] = (unsigned char)lrintf(fminf(fmaxf(f[i], 0.0f), 1.0f) * 255.0f);
    if (reduction == 1)
        fillRGBA(want, 1, 0, 20, 255, 255);
    else
        fillRGBA(want, 1, 240, 200, 255, 255);
    return judge(got, want, 4, 1, 1, NULL);
}

// T19 / T20. forced: NULL leaves the pass mode to the driver.
static int modeFbf(const char* forced)
{
    if (forced)
        setenv("PIANO_DIRECT_RENDER_MODE", forced, 1);
    enum { kSide = 64 };
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> pattern = pipeline("tv_full", "tv_pattern", &format, 1, 1, nil, &error);
    id<MTLRenderPipelineState> fetch = pattern ? pipeline("tv_full", "tv_fbf", &format, 1, 1, nil, &error) : nil;
    if (!fetch)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, kSide);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0, 0, 0, 1))];
    [e setRenderPipelineState:pattern];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e setRenderPipelineState:fetch];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    static unsigned char out[kSide * kSide * 4], want[kSide * kSide * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    for (unsigned y = 0; y < kSide; ++y)
        for (unsigned x = 0; x < kSide; ++x)
            fillRGBA(want + 4 * (y * kSide + x), 1, y * 4, x * 4, 85, 255);
    return judge(out, want, 4, kSide, kSide, forced ? (strcmp(forced, "gmem") ? "forced=sysmem" : "forced=gmem")
                                                    : "forced=none");
}

static int modeFbfMemoryless(void)
{
    enum { kSide = 64 };
    const MTLPixelFormat formats[2] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm};
    NSError* error = nil;
    id<MTLRenderPipelineState> pattern = pipeline("tv_full", "tv_pattern", formats, 2, 1, nil, &error);
    id<MTLRenderPipelineState> fetch = pattern ? pipeline("tv_full", "tv_fbf2", formats, 2, 1, nil, &error) : nil;
    if (!fetch)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> tile = texture2d(formats[0], kSide, kSide, MTLTextureUsageRenderTarget,
                                    MTLStorageModeMemoryless, 1);
    id<MTLTexture> color = target(formats[1], kSide);
    if (!tile || !color)
        return fail("texture", nil, "no memoryless or stored attachment");
    MTLRenderPassDescriptor* p = clearPass(tile, MTLClearColorMake(0, 0, 0, 1));
    p.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    p.colorAttachments[1].texture = color;
    p.colorAttachments[1].loadAction = MTLLoadActionClear;
    p.colorAttachments[1].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 0.5);
    p.colorAttachments[1].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:pattern];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e setRenderPipelineState:fetch];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    static unsigned char out[kSide * kSide * 4], want[kSide * kSide * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    for (unsigned y = 0; y < kSide; ++y)
        for (unsigned x = 0; x < kSide; ++x)
            fillRGBA(want + 4 * (y * kSide + x), 1, y * 4, x * 4, 85, 255);
    return judge(out, want, 4, kSide, kSide, NULL);
}

static id<MTLBuffer> fullTriangle(void)
{
    const float xy[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
    return [gDevice newBufferWithBytes:xy length:sizeof xy options:MTLResourceStorageModeShared];
}

// V20: the position from [[attribute(index)]], buffer 0, stride 8.
static int modeAttribute(unsigned index)
{
    MTLVertexDescriptor* v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[index].format = MTLVertexFormatFloat2;
    v.attributes[index].offset = 0;
    v.attributes[index].bufferIndex = 0;
    v.layouts[0].stride = 8;
    char vs[16];
    snprintf(vs, sizeof vs, "tv_attr%u", index);
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline(vs, "tv_red", &format, 1, 1, v, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    [e setVertexBuffer:fullTriangle() offset:0 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    fillRGBA(want, 256, 255, 0, 0, 255);
    return judge(out, want, 4, 16, 16, NULL);
}

// V2: FloatRG11B10 (R 11 bits, G 11, B 10; each an unsigned float with a 5-bit exponent of bias 15).
static int modeVertexRG11B10(void)
{
    const uint32_t r = 15u << 6, g = 14u << 6, b = 13u << 5; // 1.0, 0.5, 0.25
    const uint32_t packed = r | (g << 11) | (b << 22);
    const uint32_t colors[3] = {packed, packed, packed};
    MTLVertexDescriptor* v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat2;
    v.attributes[0].bufferIndex = 0;
    v.attributes[1].format = MTLVertexFormatFloatRG11B10;
    v.attributes[1].bufferIndex = 1;
    v.layouts[0].stride = 8;
    v.layouts[1].stride = 4;
    const MTLPixelFormat format = MTLPixelFormatRGBA32Float;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_vcolor", "tv_color", &format, 1, 1, v, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, 4);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0, 0, 0, 0))];
    [e setRenderPipelineState:state];
    [e setVertexBuffer:fullTriangle() offset:0 atIndex:0];
    [e setVertexBytes:colors length:sizeof colors atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    float out[4 * 4 * 4], want[4 * 4 * 4];
    const int rc = finish(cb, color, 16, out);
    if (rc)
        return rc;
    for (unsigned p = 0; p < 16; ++p) {
        want[4 * p] = 1.0f;
        want[4 * p + 1] = 0.5f;
        want[4 * p + 2] = 0.25f;
        want[4 * p + 3] = 1.0f;
    }
    return judge(out, want, 16, 4, 4, NULL);
}

// V23 (extra): a Float4 attribute at offset 0 of a stride-8 layout; .xy is the vertex's own position.
static int modeWide(void)
{
    const float xy[8] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f, 0.0f, 0.0f};
    MTLVertexDescriptor* v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat4;
    v.attributes[0].bufferIndex = 0;
    v.layouts[0].stride = 8;
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_wide", "tv_red", &format, 1, 1, v, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    [e setVertexBytes:xy length:sizeof xy atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    fillRGBA(want, 256, 255, 0, 0, 255);
    return judge(out, want, 4, 16, 16, NULL);
}

// V24: buffer A's last `inRange` vertices of colour, then buffer B of the same heap (192 everywhere) directly after
// A's end. The heap is one allocation: a fetch that is not clamped reads B, never memory outside the heap. Columns 0
// and 1 are in range (red, green), columns 2 and 3 fetch past A's end. With `straddle` (per instance): a
// UShort4Normalized colour at stride 8 whose third instance has x, y in A and z, w in B.
static int modeVertexPastEnd(int perInstance, int straddle)
{
    MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModeShared;
    hd.size = 1u << 20;
    id<MTLHeap> heap = [gDevice newHeapWithDescriptor:hd];
    if (!heap)
        return fail("heap", nil, "no heap");
    const MTLSizeAndAlign sa = [gDevice heapBufferSizeAndAlignWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> a = [heap newBufferWithLength:sa.size options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [heap newBufferWithLength:sa.size options:MTLResourceStorageModeShared];
    if (!a || !b)
        return fail("heap", nil, "no heap buffers");
    if (b.gpuAddress != a.gpuAddress + a.length) {
        char text[160];
        snprintf(text, sizeof text, "heap buffers not adjacent: a=%llx+%lx b=%llx", (unsigned long long)a.gpuAddress,
                 (unsigned long)a.length, (unsigned long long)b.gpuAddress);
        return fail("layout", nil, text);
    }
    memset(b.contents, 192, b.length);
    // Per vertex: column i is two triangles, vertices 6i .. 6i + 5 (flat: each triangle's first vertex).
    // Per instance: one quad of six vertices, instance i draws column i.
    const unsigned perColumn = perInstance ? 1 : 6, inRange = 2 * perColumn, stride = straddle ? 8 : 4;
    const NSUInteger offset = a.length - inRange * stride - (straddle ? 4 : 0);
    unsigned char* colors = (unsigned char*)a.contents + offset;
    for (unsigned v = 0; v < inRange; ++v) {
        const unsigned column = v / perColumn;
        if (straddle) {
            const uint16_t c[4] = {column == 0 ? 0xffff : 0, column == 1 ? 0xffff : 0, 0, 0xffff};
            memcpy(colors + 8 * v, c, sizeof c);
            continue;
        }
        colors[4 * v] = column == 0 ? 255 : 0;
        colors[4 * v + 1] = column == 1 ? 255 : 0;
        colors[4 * v + 2] = 0;
        colors[4 * v + 3] = 255;
    }
    if (straddle) {   // the third instance: x and y are A's last four bytes, z and w B's first four
        const uint16_t half[2] = {0x8080, 0x8080};
        memcpy(colors + 8 * inRange, half, sizeof half);
    }
    float xy[24][2];
    const unsigned quads = perInstance ? 1 : 4;
    for (unsigned q = 0; q < quads; ++q) {
        const float x0 = perInstance ? -1.0f : -1.0f + 0.5f * q, x1 = perInstance ? 1.0f : x0 + 0.5f;
        const float quad[6][2] = {{x0, -1}, {x1, -1}, {x0, 1}, {x1, -1}, {x1, 1}, {x0, 1}};
        memcpy(xy[6 * q], quad, sizeof quad);
    }
    MTLVertexDescriptor* v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat2;
    v.attributes[0].bufferIndex = 0;
    v.attributes[1].format = straddle ? MTLVertexFormatUShort4Normalized : MTLVertexFormatUChar4Normalized;
    v.attributes[1].bufferIndex = 1;
    v.layouts[0].stride = 8;
    v.layouts[1].stride = stride;
    if (perInstance)
        v.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state =
        pipeline(perInstance ? "tv_icolor" : "tv_vcolor", "tv_color", &format, 1, 1, v, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, 8);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    [e setVertexBytes:xy length:6 * quads * sizeof *xy atIndex:0];
    [e setVertexBuffer:a offset:offset atIndex:1];
    if (perInstance)
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
    else
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:24];
    [e endEncoding];
    unsigned char out[8 * 8 * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    // Each column must be one colour; columns 0 and 1 red and green, 2 and 3 what the fetch past the end read.
    char text[256];
    int length = 0, uniform = 1;
    unsigned char seen[4][4];
    for (unsigned c = 0; c < 4; ++c) {
        memcpy(seen[c], out + (4 * 8 + 2 * c) * 4, 4);
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 2 * c; x < 2 * c + 2; ++x)
                uniform &= !memcmp(out + (y * 8 + x) * 4, seen[c], 4);
        length += snprintf(text + length, sizeof text - length, "col%u=%u,%u,%u,%u ", c, seen[c][0], seen[c][1],
                           seen[c][2], seen[c][3]);
    }
    const unsigned char red[4] = {255, 0, 0, 255}, green[4] = {0, 255, 0, 255};
    const unsigned char zero[4] = {0, 0, 0, 255}, sentinel[4] = {192, 192, 192, 255};
    const char* oob;
    if (straddle) {
        const unsigned char read[4] = {128, 128, 192, 255}, part[4] = {128, 128, 0, 255};
        const char* across = !memcmp(seen[2], zero, 4) ? "zero" : !memcmp(seen[2], read, 4) ? "read"
                           : !memcmp(seen[2], part, 4) ? "part" : "other";
        oob = !memcmp(seen[3], zero, 4) ? "zero" : !memcmp(seen[3], sentinel, 4) ? "sentinel" : "other";
        length += snprintf(text + length, sizeof text - length, "straddle=%s ", across);
    } else {
        oob = !memcmp(seen[2], zero, 4) && !memcmp(seen[3], zero, 4) ? "zero"
            : !memcmp(seen[2], sentinel, 4) && !memcmp(seen[3], sentinel, 4) ? "sentinel" : "other";
    }
    snprintf(text + length, sizeof text - length, "uniform=%d oob=%s", uniform, oob);
    if (!uniform || memcmp(seen[0], red, 4) || memcmp(seen[1], green, 4)) {
        printf("mtltexvtx mode=%s %s result=WRONG\n", gMode, text);
        return 1;
    }
    return answer(text);
}

// Whether pixel centre (px, py) in clip space lies inside triangle abc (either winding).
static int insideTriangle(const float* a, const float* b, const float* c, float px, float py)
{
    const float d0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
    const float d1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
    const float d2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
    return (d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0);
}

// V29: indices 0 1 2 0xffff 3 4 5. A Metal triangle list has no restart: 0xffff is vertex 65535, so the
// triangles are (0 1 2) and (65535 3 4) and 5 is left over. A strip restarts: (0 1 2) and (3 4 5).
// Vertex 65535 is (0.5, 3), so a list that restarted like a strip ((3 4 5)) or dropped the triangle with the
// restart index draws a different right half.
static int modeRestart(int strip)
{
    enum { kVertices = 65536 };
    id<MTLBuffer> vb = [gDevice newBufferWithLength:kVertices * 8 options:MTLResourceStorageModeShared];
    float* xy = vb.contents;
    memset(xy, 0, kVertices * 8);
    const float v[6][2] = {{-1, -1}, {0, -1}, {-1, 3}, {0, -1}, {1, -1}, {1, 3}};
    memcpy(xy, v, sizeof v);
    xy[2 * 65535] = 0.5f;
    xy[2 * 65535 + 1] = 3.0f;
    const uint16_t indices[7] = {0, 1, 2, 0xffff, 3, 4, 5};
    MTLVertexDescriptor* d = [MTLVertexDescriptor vertexDescriptor];
    d.attributes[0].format = MTLVertexFormatFloat2;
    d.attributes[0].bufferIndex = 0;
    d.layouts[0].stride = 8;
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_pos", "tv_red", &format, 1, 1, d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLBuffer> ib = [gDevice newBufferWithBytes:indices length:sizeof indices options:MTLResourceStorageModeShared];
    id<MTLTexture> color = target(format, 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    [e setVertexBuffer:vb offset:0 atIndex:0];
    [e drawIndexedPrimitives:strip ? MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeTriangle indexCount:7
                   indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
    [e endEncoding];
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    const float far[2] = {0.5f, 3.0f};
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            const float nx = (x + 0.5f) / 8.0f - 1.0f, ny = 1.0f - (y + 0.5f) / 8.0f;
            const int left = insideTriangle(v[0], v[1], v[2], nx, ny);
            const int right = strip ? insideTriangle(v[3], v[4], v[5], nx, ny)
                                    : insideTriangle(far, v[3], v[4], nx, ny);
            if (left || right)
                fillRGBA(want + 4 * (y * 16 + x), 1, 255, 0, 0, 255);
            else
                fillRGBA(want + 4 * (y * 16 + x), 1, 128, 128, 128, 128);
        }
    return judge(out, want, 4, 16, 16, NULL);
}

// T8: a 4x MSAA BGRA8Unorm texture cleared red; an RGBA8Unorm view reads its bytes as blue.
static int modeMsaaView(void)
{
    id<MTLTexture> ms = texture2d(MTLPixelFormatBGRA8Unorm, 8, 8,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                                      MTLTextureUsagePixelFormatView,
                                  MTLStorageModePrivate, 4);
    id<MTLTexture> view = [ms newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
    if (!ms || !view)
        return fail("texture", nil, "no multisample texture or view");
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(ms, MTLClearColorMake(1, 0, 0, 1))];
    [e endEncoding];
    unsigned char out[8 * 8 * 4], want[8 * 8 * 4];
    const MTLPixelFormat format = MTLPixelFormatRGBA8Unorm;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_full", "tv_msread", &format, 1, 1, nil, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(format, 8);
    e = [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(0.5, 0.5, 0.5, 0.5))];
    [e setRenderPipelineState:state];
    [e setFragmentTexture:view atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    fillRGBA(want, 64, 0, 0, 255, 255);
    return judge(out, want, 4, 8, 8, NULL);
}

static const unsigned char kLayerColors[6][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255},
                                                 {255, 255, 0, 255}, {0, 255, 255, 255}, {255, 0, 255, 255}};

// An array (or 3D) texture whose slice i is kLayerColors[i] everywhere.
static id<MTLTexture> layeredTexture(MTLTextureType type, NSUInteger side, NSUInteger count)
{
    MTLTextureDescriptor* d = [MTLTextureDescriptor new];
    d.textureType = type;
    d.pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.width = side;
    d.height = side;
    d.depth = type == MTLTextureType3D ? count : 1;
    d.arrayLength = type == MTLTextureType3D ? 1 : count;
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [gDevice newTextureWithDescriptor:d];
    unsigned char texels[16 * 16 * 4];
    for (NSUInteger i = 0; t && i < count; ++i) {
        fillRGBA(texels, side * side, kLayerColors[i][0], kLayerColors[i][1], kLayerColors[i][2],
                 kLayerColors[i][3]);
        if (type == MTLTextureType3D)
            [t replaceRegion:MTLRegionMake3D(0, 0, i, side, side, 1) mipmapLevel:0 slice:0 withBytes:texels
                 bytesPerRow:side * 4 bytesPerImage:side * side * 4];
        else
            [t replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0 slice:i withBytes:texels
                 bytesPerRow:side * 4 bytesPerImage:side * side * 4];
    }
    return t;
}

// Extra: a cube view of a six-layer array. Column x / 3 picks face (+X, -X, +Y, -Y, +Z, -Z) = layer.
static int modeCubeView(void)
{
    id<MTLTexture> array = layeredTexture(MTLTextureType2DArray, 4, 6);
    id<MTLTexture> cube = [array newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                   textureType:MTLTextureTypeCube
                                                        levels:NSMakeRange(0, 1)
                                                        slices:NSMakeRange(0, 6)];
    if (!array || !cube)
        return fail("texture", nil, "no array texture or cube view");
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    id<MTLSamplerState> sampler = [gDevice newSamplerStateWithDescriptor:s];
    unsigned char out[18 * 18 * 4];
    const int rc = drawFull("tv_cube", 18, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentTexture:cube atIndex:0];
        [e setFragmentSamplerState:sampler atIndex:0];
    }, out);
    if (rc)
        return rc;
    unsigned char want[18 * 18 * 4];
    for (unsigned y = 0; y < 18; ++y)
        for (unsigned x = 0; x < 18; ++x)
            memcpy(want + 4 * (y * 18 + x), kLayerColors[x / 3], 4);
    return judge(out, want, 4, 18, 18, NULL);
}

// T24 (extra): a 2D array view of a 3D texture; layer 2 is slice 2.
static int modeView3d(void)
{
    id<MTLTexture> volume = layeredTexture(MTLTextureType3D, 4, 4);
    id<MTLTexture> view = [volume newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                    textureType:MTLTextureType2DArray
                                                         levels:NSMakeRange(0, 1)
                                                         slices:NSMakeRange(0, 1)];
    if (!volume || !view)
        return answer("view=nil");
    const uint32_t layer = 2;
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = drawFull("tv_layer", 16, ^(id<MTLRenderCommandEncoder> e) {
        [e setFragmentTexture:view atIndex:0];
        [e setFragmentBytes:&layer length:sizeof layer atIndex:0];
    }, out);
    if (rc)
        return rc;
    fillRGBA(want, 256, kLayerColors[2][0], kLayerColors[2][1], kLayerColors[2][2], kLayerColors[2][3]);
    return judge(out, want, 4, 16, 16, NULL);
}

// T22 / T23 (extra): an RG32Uint view of an 8 x 8 BC1 texture (four 8-byte blocks).
static int modeViewBC1(void)
{
    const uint32_t blocks[8] = {0x11111111, 0x22222222, 0x33333333, 0x44444444,
                                0x55555555, 0x66666666, 0x77777777, 0x88888888};
    id<MTLTexture> bc = texture2d(MTLPixelFormatBC1_RGBA, 8, 8,
                                  MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView,
                                  MTLStorageModeShared, 1);
    if (!bc)
        return answer("bc1=nil");
    [bc replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:blocks bytesPerRow:16];
    id<MTLTexture> view = [bc newTextureViewWithPixelFormat:MTLPixelFormatRG32Uint];
    if (!view)
        return answer("view=nil");
    return answer([NSString stringWithFormat:@"view=%lux%lu", (unsigned long)view.width,
                                             (unsigned long)view.height].UTF8String);
}

// B8: a texture copy between two formats, bytes unchanged.
static int modeCopy(MTLPixelFormat from, MTLPixelFormat to)
{
    unsigned char texels[8 * 8 * 4], out[8 * 8 * 4];
    for (unsigned i = 0; i < sizeof texels; ++i)
        texels[i] = (unsigned char)(i * 7 + 3);
    id<MTLTexture> src = sharedTexture(from, 8, 8, texels, 32, MTLTextureUsageShaderRead);
    id<MTLTexture> dst = texture2d(to, 8, 8, MTLTextureUsageShaderRead, MTLStorageModePrivate, 1);
    if (!src || !dst)
        return fail("texture", nil, "no source or destination");
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(8, 8, 1) toTexture:dst destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    const int rc = finish(cb, dst, 4, out);
    if (rc)
        return rc;
    return judge(out, texels, 4, 8, 8, NULL);
}

// T30: v -> 3v + 1 in place, then each texel's horizontal neighbour into a buffer.
static int modeRmw(void)
{
    uint32_t values[16 * 16];
    for (unsigned i = 0; i < 256; ++i)
        values[i] = 1000u + i;
    id<MTLTexture> t = sharedTexture(MTLPixelFormatR32Uint, 16, 16, values, 64,
                                     MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    NSError* error = nil;
    id<MTLFunction> rmwFn = function("tv_rmw"), gatherFn = function("tv_gather");
    id<MTLComputePipelineState> rmw = rmwFn ? [gDevice newComputePipelineStateWithFunction:rmwFn error:&error] : nil;
    id<MTLComputePipelineState> gather =
        rmw && gatherFn ? [gDevice newComputePipelineStateWithFunction:gatherFn error:&error] : nil;
    if (!t || !gather)
        return fail("resources", error, "no storage texture or kernel");
    if (gDevice.readWriteTextureSupport == MTLReadWriteTextureTierNone)
        return answer("readWriteTextureSupport=none");
    id<MTLBuffer> out = [gDevice newBufferWithLength:sizeof values options:MTLResourceStorageModeShared];
    memset(out.contents, 0x7f, sizeof values);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:rmw];
    [e setTexture:t atIndex:0];
    [e dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e memoryBarrierWithScope:MTLBarrierScopeTextures];
    [e setComputePipelineState:gather];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    const int rc = finish(cb, nil, 0, NULL);
    if (rc)
        return rc;
    uint32_t want[16 * 16];
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x)
            want[y * 16 + x] = values[y * 16 + (x ^ 1u)] * 3u + 1u;
    return judge(out.contents, want, 4, 16, 16, NULL);
}

// B14: an integer target cleared to (1, 2, 3, 4).
static int modeClearUint(const char* forced)
{
    if (forced)
        setenv("PIANO_DIRECT_RENDER_MODE", forced, 1);
    id<MTLTexture> color = target(MTLPixelFormatRGBA8Uint, 16);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(1, 2, 3, 4))];
    [e endEncoding];
    unsigned char out[16 * 16 * 4], want[16 * 16 * 4];
    const int rc = finish(cb, color, 4, out);
    if (rc)
        return rc;
    fillRGBA(want, 256, 1, 2, 3, 4);
    return judge(out, want, 4, 16, 16, forced ? "forced=gmem" : "forced=none");
}

// B10 / B5: replaceRegion then getBytes of a shader-read texture (the Direct driver picks UBWC for it).
static int modeUpload(MTLPixelFormat format)
{
    enum { kSide = 64 };
    static unsigned char texels[kSide * kSide * 4], out[kSide * kSide * 4];
    for (unsigned i = 0; i < sizeof texels; ++i)
        texels[i] = (unsigned char)((i * 37u) ^ (i >> 8));
    id<MTLTexture> t = sharedTexture(format, kSide, kSide, texels, kSide * 4, MTLTextureUsageShaderRead);
    if (!t)
        return fail("texture", nil, "no texture");
    memset(out, 0x7f, sizeof out);
    [t getBytes:out bytesPerRow:kSide * 4 fromRegion:MTLRegionMake2D(0, 0, kSide, kSide) mipmapLevel:0];
    return judge(out, texels, 4, kSide, kSide, NULL);
}

static uint16_t halfBits(float value)
{
    const _Float16 h = (_Float16)value;
    uint16_t bits;
    memcpy(&bits, &h, sizeof bits);
    return bits;
}

// B24: the clear value of an RGBA16Float pass, rounded to nearest (0.7 is 0x399a; truncation gives 0x3999).
static int modeClear16f(void)
{
    id<MTLTexture> color = target(MTLPixelFormatRGBA16Float, 4);
    const double c[4] = {0.1, 1.0 / 3.0, 0.7, 2.0 / 3.0};
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e =
        [cb renderCommandEncoderWithDescriptor:clearPass(color, MTLClearColorMake(c[0], c[1], c[2], c[3]))];
    [e endEncoding];
    uint16_t out[4 * 4 * 4], want[4 * 4 * 4];
    const int rc = finish(cb, color, 8, out);
    if (rc)
        return rc;
    for (unsigned p = 0; p < 16; ++p)
        for (unsigned i = 0; i < 4; ++i)
            want[4 * p + i] = halfBits((float)c[i]);
    char extra[64];
    snprintf(extra, sizeof extra, "halves=%04x,%04x,%04x,%04x", out[0], out[1], out[2], out[3]);
    return judge(out, want, 8, 4, 4, extra);
}

// B18 / B17: a 4x MSAA pass cleared, the left half drawn red (scissor, so no partial coverage), resolved.
static int modeMsaaResolve(MTLPixelFormat format)
{
    enum { kSide = 16 };
    if (![gDevice supportsTextureSampleCount:4])
        return answer("samples4=NO");
    NSError* error = nil;
    id<MTLRenderPipelineState> state = pipeline("tv_full", "tv_red", &format, 1, 4, nil, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> ms = texture2d(format, kSide, kSide, MTLTextureUsageRenderTarget, MTLStorageModePrivate, 4);
    id<MTLTexture> resolved = target(format, kSide);
    if (!ms || !resolved)
        return fail("texture", nil, "no multisample or resolve texture");
    MTLRenderPassDescriptor* p = clearPass(ms, MTLClearColorMake(0.25, 0.5, 0.75, 1.0));
    p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    p.colorAttachments[0].resolveTexture = resolved;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:state];
    [e setScissorRect:(MTLScissorRect){0, 0, kSide / 2, kSide}];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (format == MTLPixelFormatRGBA16Float) {
        uint16_t out[kSide * kSide * 4], want[kSide * kSide * 4];
        const int rc = finish(cb, resolved, 8, out);
        if (rc)
            return rc;
        const float red[4] = {1, 0, 0, 1}, clear[4] = {0.25f, 0.5f, 0.75f, 1};
        for (unsigned y = 0; y < kSide; ++y)
            for (unsigned x = 0; x < kSide; ++x)
                for (unsigned i = 0; i < 4; ++i)
                    want[4 * (y * kSide + x) + i] = halfBits(x < kSide / 2 ? red[i] : clear[i]);
        return judge(out, want, 8, kSide, kSide, NULL);
    }
    uint32_t out[kSide * kSide], want[kSide * kSide];
    const int rc = finish(cb, resolved, 4, out);
    if (rc)
        return rc;
    // RGB9E5: shared exponent 15 + 1 = 16 for 1.0 (mantissa 256); 0.25/0.5/0.75 share exponent 15 (0.75 max).
    const uint32_t redBits = 256u | (16u << 27);
    const uint32_t clearBits = 128u | (256u << 9) | (384u << 18) | (15u << 27);
    for (unsigned y = 0; y < kSide; ++y)
        for (unsigned x = 0; x < kSide; ++x)
            want[y * kSide + x] = x < kSide / 2 ? redBits : clearBits;
    return judge(out, want, 4, kSide, kSide, NULL);
}

// B22 (extra): generateMipmapsForTexture on a BC1 texture; what level 1 holds afterwards.
static int modeMipBC1(void)
{
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                 width:8
                                                                                height:8
                                                                             mipmapped:YES];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [gDevice newTextureWithDescriptor:d];
    if (!t)
        return answer("bc1=nil");
    const uint32_t red[8] = {0xf800f800u, 0, 0xf800f800u, 0, 0xf800f800u, 0, 0xf800f800u, 0};
    const uint32_t mark[2] = {0x12345678u, 0x9abcdef0u};
    [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:red bytesPerRow:16];
    [t replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 withBytes:mark bytesPerRow:8];
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:t];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    uint32_t level1[2] = {0, 0};
    [t getBytes:level1 bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1];
    return answer([NSString stringWithFormat:@"cb=%ld level1=%08x%08x", (long)cb.status, level1[0],
                                             level1[1]].UTF8String);
}

static int run(const char* mode)
{
    gMode = mode;
    if (!strcmp(mode, "tri")) return modeTri();
    if (!strcmp(mode, "border0")) return modeBorder(MTLSamplerBorderColorTransparentBlack);
    if (!strcmp(mode, "border1")) return modeBorder(MTLSamplerBorderColorOpaqueBlack);
    if (!strcmp(mode, "border2")) return modeBorder(MTLSamplerBorderColorOpaqueWhite);
    if (!strcmp(mode, "bordercs")) return modeBorderCompute();
    if (!strcmp(mode, "redavg")) return modeReduce(0);
    if (!strcmp(mode, "redmin")) return modeReduce(1);
    if (!strcmp(mode, "redmax")) return modeReduce(2);
    if (!strcmp(mode, "redmincs")) return modeReduceCompute(1);
    if (!strcmp(mode, "redmaxcs")) return modeReduceCompute(2);
    if (!strcmp(mode, "fbf")) return modeFbf(NULL);
    if (!strcmp(mode, "fbfgmem")) return modeFbf("gmem");
    if (!strcmp(mode, "fbfsys")) return modeFbf("sysmem");
    if (!strcmp(mode, "fbfmless")) return modeFbfMemoryless();
    if (!strcmp(mode, "attr15")) return modeAttribute(15);
    if (!strcmp(mode, "attr16")) return modeAttribute(16);
    if (!strcmp(mode, "attr20")) return modeAttribute(20);
    if (!strcmp(mode, "attr30")) return modeAttribute(30);
    if (!strcmp(mode, "vtx11")) return modeVertexRG11B10();
    if (!strcmp(mode, "vtxoob")) return modeVertexPastEnd(0, 0);
    if (!strcmp(mode, "instoob")) return modeVertexPastEnd(1, 0);
    if (!strcmp(mode, "inststraddle")) return modeVertexPastEnd(1, 1);
    if (!strcmp(mode, "restart")) return modeRestart(0);
    if (!strcmp(mode, "restartstrip")) return modeRestart(1);
    if (!strcmp(mode, "msview")) return modeMsaaView();
    if (!strcmp(mode, "cubeview")) return modeCubeView();
    if (!strcmp(mode, "copysame")) return modeCopy(MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm);
    if (!strcmp(mode, "copysrgb")) return modeCopy(MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB);
    if (!strcmp(mode, "rmw")) return modeRmw();
    if (!strcmp(mode, "clearu")) return modeClearUint(NULL);
    if (!strcmp(mode, "clearug")) return modeClearUint("gmem");
    if (!strcmp(mode, "srgbup")) return modeUpload(MTLPixelFormatRGBA8Unorm_sRGB);
    if (!strcmp(mode, "rgbaup")) return modeUpload(MTLPixelFormatRGBA8Unorm);
    if (!strcmp(mode, "clear16f")) return modeClear16f();
    if (!strcmp(mode, "ms16f")) return modeMsaaResolve(MTLPixelFormatRGBA16Float);
    if (!strcmp(mode, "view3d")) return modeView3d();
    if (!strcmp(mode, "viewbc1")) return modeViewBC1();
    if (!strcmp(mode, "copybgra")) return modeCopy(MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm);
    if (!strcmp(mode, "copyuint")) return modeCopy(MTLPixelFormatRGBA8Uint, MTLPixelFormatR32Uint);
    if (!strcmp(mode, "wide")) return modeWide();
    if (!strcmp(mode, "ms9e5")) return modeMsaaResolve(MTLPixelFormatRGB9E5Float);
    if (!strcmp(mode, "mipbc1")) return modeMipBC1();
    printf("mtltexvtx mode=%s result=ERROR step=mode why=\"unknown mode\"\n", mode);
    return 2;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc != 2) {
            fprintf(stderr, "usage: mtltexvtx MODE | --list | --all | --device\n");
            return 2;
        }
        if (!strcmp(argv[1], "--list")) {
            for (size_t i = 0; i < sizeof kModes / sizeof *kModes; ++i)
                printf("%s\n", kModes[i]);
            return 0;
        }
        gMode = argv[1];
        gDevice = MTLCreateSystemDefaultDevice();
        if (!gDevice)
            return fail("device", nil, "no Metal device");
        if (!strcmp(argv[1], "--device")) {
            printf("mtltexvtx device=\"%s\"\n", gDevice.name.UTF8String);
            return 0;
        }
        NSError* error = nil;
        NSString* path = libraryPath();
        gLibrary = path ? [gDevice newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error] : nil;
        if (!gLibrary)
            return fail("library", error, "no mtltexvtx.metallib");
        gQueue = [gDevice newCommandQueue];
        if (!gQueue)
            return fail("queue", nil, "no command queue");
        if (!strcmp(argv[1], "--all")) {
            int worst = 0;
            for (size_t i = 0; i < sizeof kModes / sizeof *kModes; ++i) {
                const int rc = run(kModes[i]);
                worst = rc > worst ? rc : worst;
            }
            for (size_t i = 0; i < sizeof kExtraModes / sizeof *kExtraModes; ++i) {
                const int rc = run(kExtraModes[i]);
                worst = rc > worst ? rc : worst;
            }
            return worst;
        }
        return run(argv[1]);
    }
}
