/* SPDX-License-Identifier: MIT */
// mtlraster: the Mesa raster audit's rows (W-136) as Metal draws with exact expected pixels, run on the Mac's GPU
// (the oracle) and on the tablet (the Direct driver, installed or redirected into this process only).
// Usage: mtlraster MODE | mtlraster --list | mtlraster --device
//   tri       one triangle over the target (the known positive)
//   lineh     4 horizontal lines at y = 2.1, 6.3, 10.7, 14.9: each lights exactly its pixel row (a 1-pixel line
//             covers the centre 0.4 away; a half-width line does not)                                   [C1]
//   linev     the same as 4 vertical lines at x = 1.1, 5.3, 9.7, 13.9                                    [C1]
//   lmsaa     a horizontal line through the pixel centres of row 8, 4x MSAA, resolved: every sample of the
//             row is covered by a 1-pixel line (half of them by a half-width one)                       [C1]
//   pt4       16 points of [[point_size]] 4, each a 4 x 4 block: the whole target                     [B1]
//   ptcoord   64 points of [[point_size]] 2, each a 2 x 2 block whose top row reads [[point_coord]].y 0.25
//             (red) and bottom row 0.75 (blue): VPC_REPLACE_MODE_CNTL's INVERT clear      [W-136 stream state]
//   nofrag    rasterizationEnabled = NO: a void vertex function writes 2i+1 for 16 vertices, the
//             target stays clear                                                                      [H1, H2]
//   revdepth  viewport znear 1, zfar 0 (reversed); clip z 0.25 lands at window depth 0.75              [E7]
//   fwddepth  viewport znear 0.2, zfar 0.6; clip z 0.5 lands at 0.4 (the control of revdepth)          [E7]
//   vp1       two viewports (left, right half), the vertex function picks viewport 1                   [F3]
//   ampvp     two amplifications, the second mapped to viewport 1 (viewportArrayIndexOffset 1)          [F12]
//   tess      one triangle patch, tessellation factors 1, over the target                              [M1-M3]
//   ratemap   the device's answer to supportsRasterizationRateMapWithLayerCount:1 (no draw)           [L1, L2]
//   farvp     a viewport left of x = -32768: nothing is visible, the command buffer completes          [E10]
// A 16 x 16 RGBA8 target cleared to 0.5 grey; draws are opaque red (ampvp: red and blue). The shaders are
// mtlraster.metallib next to the executable (MTLRASTER_LIBRARY overrides the path).
// Output: mtlraster mode=M ... result=OK|WRONG|ERROR|ANSWER [step=S why="..."]
// Exit status: 0 OK or ANSWER, 1 WRONG, 2 setup or driver error.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kSide = 16, kPixels = kSide * kSide, kWords = 32 };

static const char* const kModes[] = {"tri", "lineh", "linev", "lmsaa", "pt4", "ptcoord", "nofrag", "revdepth",
                                     "fwddepth", "vp1", "ampvp", "tess", "ratemap", "farvp"};

typedef struct {
    float size[2];
    float z;
    float point_size;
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
    printf("mtlraster mode=%s result=ERROR step=%s why=", gMode, step);
    quoted(error ? error.localizedDescription.UTF8String : detail);
    putchar('\n');
    return 2;
}

static NSString* libraryPath(void)
{
    const char* forced = getenv("MTLRASTER_LIBRARY");
    if (forced && *forced)
        return @(forced);
    char path[4096];
    uint32_t size = sizeof path;
    if (_NSGetExecutablePath(path, &size) != 0)
        return nil;
    return [[@(path) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"mtlraster.metallib"];
}

static id<MTLFunction> function(const char* name)
{
    return name ? [gLibrary newFunctionWithName:@(name)] : nil;
}

static id<MTLTexture> target(NSUInteger samples)
{
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:kSide
                                                                                height:kSide
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    }
    return [gDevice newTextureWithDescriptor:d];
}

static MTLRenderPassDescriptor* pass(id<MTLTexture> color, id<MTLTexture> resolve)
{
    MTLRenderPassDescriptor* p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = color;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 0.5);
    p.colorAttachments[0].storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    p.colorAttachments[0].resolveTexture = resolve;
    return p;
}

// Window pixels; the clip transform is in the vertex function.
static id<MTLBuffer> points(const float* xy, unsigned count)
{
    return [gDevice newBufferWithBytes:xy length:count * 2 * sizeof(float) options:MTLResourceStorageModeShared];
}

static unsigned overTarget(float* xy)
{
    const float corners[6] = {-kSide, -kSide, 3.0f * kSide, -kSide, -kSide, 3.0f * kSide};
    memcpy(xy, corners, sizeof corners);
    return 3;
}

// Commits the command buffer, waits, and copies the (resolved) target into out.
static int finish(id<MTLCommandBuffer> cb, id<MTLTexture> read, unsigned char* out)
{
    id<MTLBuffer> pixels = [gDevice newBufferWithLength:kPixels * 4 options:MTLResourceStorageModeShared];
    memset(pixels.contents, 0x7f, kPixels * 4);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:read sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:pixels destinationOffset:0
      destinationBytesPerRow:kSide * 4 destinationBytesPerImage:kPixels * 4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        return fail("commit", cb.error, "the command buffer did not complete");
    memcpy(out, pixels.contents, kPixels * 4);
    return 0;
}

static int isColor(const unsigned char* px, unsigned r, unsigned g, unsigned b, unsigned a)
{
    return px[0] == r && px[1] == g && px[2] == b && px[3] == a;
}

// want: 0 clear, 1 red, 2 blue.
static int judge(const unsigned char* out, const unsigned char* want, const char* extra)
{
    unsigned red = 0, blue = 0, wanted = 0, wrong = 0, first = kPixels;
    for (unsigned p = 0; p < kPixels; ++p) {
        const unsigned char* px = out + 4 * p;
        const int isRed = isColor(px, 255, 0, 0, 255), isBlue = isColor(px, 0, 0, 255, 255);
        const int ok = want[p] == 1 ? isRed : want[p] == 2 ? isBlue : isColor(px, 128, 128, 128, 128);
        red += (unsigned)isRed;
        blue += (unsigned)isBlue;
        wanted += want[p] != 0;
        if (!ok) {
            if (!wrong)
                first = p;
            ++wrong;
        }
    }
    printf("mtlraster mode=%s red=%u blue=%u want=%u wrong=%u", gMode, red, blue, wanted, wrong);
    if (extra)
        printf(" %s", extra);
    printf(" result=%s", wrong ? "WRONG" : "OK");
    if (wrong)
        printf(" first=%u,%u got=%u,%u,%u,%u", first % kSide, first / kSide, out[4 * first], out[4 * first + 1],
               out[4 * first + 2], out[4 * first + 3]);
    putchar('\n');
    return wrong ? 1 : 0;
}

static id<MTLRenderPipelineState> makePipeline(MTLRenderPipelineDescriptor* d, NSError** error)
{
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    return [gDevice newRenderPipelineStateWithDescriptor:d error:error];
}

// One draw of `count` window-pixel vertices with vertex function vs and fragment function fs.
static int drawPixels(const char* vs, const char* fs, MTLPrimitiveType type, const float* xy, unsigned count,
                      NSUInteger samples, MTLViewport viewport, float z, float pointSize, unsigned char* out)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function(vs);
    d.fragmentFunction = function(fs);
    d.rasterSampleCount = samples;
    if (!d.vertexFunction || !d.fragmentFunction)
        return fail("function", nil, "a shader is missing from the library");
    NSError* error = nil;
    id<MTLRenderPipelineState> state = makePipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    id<MTLTexture> color = target(samples);
    id<MTLTexture> resolve = samples > 1 ? target(1) : nil;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(color, resolve)];
    const Params params = {{kSide, kSide}, z, pointSize};
    [e setRenderPipelineState:state];
    [e setViewport:viewport];
    [e setVertexBuffer:points(xy, count) offset:0 atIndex:0];
    [e setVertexBytes:&params length:sizeof params atIndex:1];
    [e drawPrimitives:type vertexStart:0 vertexCount:count];
    [e endEncoding];
    return finish(cb, resolve ? resolve : color, out);
}

static MTLViewport fullViewport(void)
{
    return (MTLViewport){0.0, 0.0, kSide, kSide, 0.0, 1.0};
}

static int modeLines(int vertical)
{
    const float at[4] = {2.1f, 6.3f, 10.7f, 14.9f};
    float xy[16];
    unsigned char want[kPixels] = {0};
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned line = (unsigned)floorf(at[i]);
        // The ends lie outside the target: no end rule takes part.
        const float ends[4] = {-2.0f, at[i], kSide + 2.0f, at[i]};
        for (unsigned k = 0; k < 4; ++k)
            xy[4 * i + k] = vertical ? ends[k ^ 1] : ends[k];
        for (unsigned j = 0; j < kSide; ++j)
            want[vertical ? j * kSide + line : line * kSide + j] = 1;
    }
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_pixels", "fs_color", MTLPrimitiveTypeLine, xy, 8, 1, fullViewport(), 0.5f, 1.0f,
                              out);
    return rc ? rc : judge(out, want, NULL);
}

static int modeLineMsaa(void)
{
    const float xy[4] = {-2.0f, 8.5f, kSide + 2.0f, 8.5f};
    unsigned char want[kPixels] = {0};
    for (unsigned j = 0; j < kSide; ++j)
        want[8 * kSide + j] = 1;
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_pixels", "fs_color", MTLPrimitiveTypeLine, xy, 2, 4, fullViewport(), 0.5f, 1.0f, out);
    if (rc)
        return rc;
    char extra[64];
    const unsigned char* px = out + 4 * (8 * kSide + 5);
    snprintf(extra, sizeof extra, "row8=%u,%u,%u,%u", px[0], px[1], px[2], px[3]);
    return judge(out, want, extra);
}

static int modePoints(void)
{
    float xy[32];
    for (unsigned j = 0; j < 4; ++j)
        for (unsigned i = 0; i < 4; ++i) {
            xy[2 * (4 * j + i)] = 4.0f * i + 2.0f;
            xy[2 * (4 * j + i) + 1] = 4.0f * j + 2.0f;
        }
    unsigned char want[kPixels];
    memset(want, 1, sizeof want);
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_points", "fs_color", MTLPrimitiveTypePoint, xy, 16, 1, fullViewport(), 0.5f, 4.0f,
                              out);
    return rc ? rc : judge(out, want, NULL);
}

// A point's top pixel row lies 0.25 of the point below its top edge, the bottom row 0.75: no row sits on 0.5.
static int modePointCoord(void)
{
    float xy[128];
    for (unsigned j = 0; j < 8; ++j)
        for (unsigned i = 0; i < 8; ++i) {
            xy[2 * (8 * j + i)] = 2.0f * i + 1.0f;
            xy[2 * (8 * j + i) + 1] = 2.0f * j + 1.0f;
        }
    unsigned char want[kPixels];
    for (unsigned p = 0; p < kPixels; ++p)
        want[p] = (p / kSide) % 2 ? 2 : 1;
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_points", "fs_point_coord", MTLPrimitiveTypePoint, xy, 64, 1, fullViewport(), 0.5f,
                              2.0f, out);
    return rc ? rc : judge(out, want, NULL);
}

static int modeTriangle(void)
{
    float xy[6];
    const unsigned count = overTarget(xy);
    unsigned char want[kPixels];
    memset(want, 1, sizeof want);
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_pixels", "fs_color", MTLPrimitiveTypeTriangle, xy, count, 1, fullViewport(), 0.5f,
                              1.0f, out);
    return rc ? rc : judge(out, want, NULL);
}

static int modeDepth(int reversed)
{
    float xy[6];
    const unsigned count = overTarget(xy);
    MTLViewport v = fullViewport();
    v.znear = reversed ? 1.0 : 0.2;
    v.zfar = reversed ? 0.0 : 0.6;
    const float z = reversed ? 0.25f : 0.5f;
    const unsigned expect = reversed ? 191u : 102u;   // 0.75 and 0.4 as unorm8
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_pixels", "fs_depth", MTLPrimitiveTypeTriangle, xy, count, 1, v, z, 1.0f, out);
    if (rc)
        return rc;
    unsigned wrong = 0, first = kPixels;
    for (unsigned p = 0; p < kPixels; ++p) {
        const unsigned char* px = out + 4 * p;
        const int ok = abs((int)px[0] - (int)expect) <= 1 && px[1] == 0 && px[2] == 0 && px[3] == 255;
        if (!ok) {
            if (!wrong)
                first = p;
            ++wrong;
        }
    }
    printf("mtlraster mode=%s depth_red=%u want=%u wrong=%u result=%s", gMode, out[0], expect, wrong,
           wrong ? "WRONG" : "OK");
    if (wrong)
        printf(" first=%u,%u got=%u,%u,%u,%u", first % kSide, first / kSide, out[4 * first], out[4 * first + 1],
               out[4 * first + 2], out[4 * first + 3]);
    putchar('\n');
    return wrong ? 1 : 0;
}

static int modeNoRasterization(void)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function("vs_write");
    d.rasterizationEnabled = NO;
    if (!d.vertexFunction)
        return fail("function", nil, "vs_write is missing from the library");
    NSError* error = nil;
    id<MTLRenderPipelineState> state = makePipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    // The pass ends with a rasterizing draw of a zero-area triangle (no pixels). A library that
    // never writes VPC_RAST_STREAM_CNTL (the installed one, beside a candidate on the same GPU)
    // inherits the register from the last submission: ending on the discarding draw would leave
    // DISCARD set and every later draw of such a process (the window server's) would draw nothing.
    MTLRenderPipelineDescriptor* r = [MTLRenderPipelineDescriptor new];
    r.vertexFunction = function("vs_pixels");
    r.fragmentFunction = function("fs_color");
    if (!r.vertexFunction || !r.fragmentFunction)
        return fail("function", nil, "a shader is missing from the library");
    id<MTLRenderPipelineState> rasterizing = makePipeline(r, &error);
    if (!rasterizing)
        return fail("pipeline", error, "no rasterizing pipeline");
    const float none[6] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    const Params params = {{kSide, kSide}, 0.5f, 1.0f};
    id<MTLBuffer> words = [gDevice newBufferWithLength:kWords * 4 options:MTLResourceStorageModeShared];
    uint32_t* w = (uint32_t*)words.contents;
    for (unsigned i = 0; i < kWords; ++i)
        w[i] = 0xdeadbeefu;
    id<MTLTexture> color = target(1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(color, nil)];
    [e setRenderPipelineState:state];
    [e setVertexBuffer:words offset:0 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
    [e setRenderPipelineState:rasterizing];
    [e setVertexBuffer:points(none, 3) offset:0 atIndex:0];
    [e setVertexBytes:&params length:sizeof params atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    unsigned char out[kPixels * 4];
    const int rc = finish(cb, color, out);
    if (rc)
        return rc;
    unsigned written = 0, untouched = 0, clear = 0;
    for (unsigned i = 0; i < 16; ++i)
        written += w[i] == 2 * i + 1;
    for (unsigned i = 16; i < kWords; ++i)
        untouched += w[i] == 0xdeadbeefu;
    for (unsigned p = 0; p < kPixels; ++p)
        clear += (unsigned)isColor(out + 4 * p, 128, 128, 128, 128);
    const int ok = written == 16 && untouched == 16 && clear == kPixels;
    printf("mtlraster mode=%s written=%u/16 untouched=%u/16 clear=%u/%u result=%s\n", gMode, written, untouched, clear,
           kPixels, ok ? "OK" : "WRONG");
    return ok ? 0 : 1;
}

// Viewport 0 is the left half, viewport 1 the right half; both scissors are the whole target.
static void twoViewports(id<MTLRenderCommandEncoder> e)
{
    const MTLViewport v[2] = {{0.0, 0.0, kSide / 2, kSide, 0.0, 1.0}, {kSide / 2, 0.0, kSide / 2, kSide, 0.0, 1.0}};
    const MTLScissorRect s[2] = {{0, 0, kSide, kSide}, {0, 0, kSide, kSide}};
    [e setViewports:v count:2];
    [e setScissorRects:s count:2];
}

static int modeViewports(int amplified)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function(amplified ? "vs_amplified" : "vs_viewport1");
    d.fragmentFunction = function("fs_viewport");
    if (!d.vertexFunction || !d.fragmentFunction)
        return fail("function", nil, "a shader is missing from the library");
    if (amplified) {
        if (![gDevice supportsVertexAmplificationCount:2])
            return fail("device", nil, "supportsVertexAmplificationCount:2 is NO");
        d.maxVertexAmplificationCount = 2;
    }
    NSError* error = nil;
    id<MTLRenderPipelineState> state = makePipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    float xy[6];
    const unsigned count = overTarget(xy);
    id<MTLTexture> color = target(1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(color, nil)];
    const Params params = {{kSide, kSide}, 0.5f, 1.0f};
    [e setRenderPipelineState:state];
    twoViewports(e);
    if (amplified) {
        const MTLVertexAmplificationViewMapping mappings[2] = {{0, 0}, {1, 0}};
        [e setVertexAmplificationCount:2 viewMappings:mappings];
    }
    [e setVertexBuffer:points(xy, count) offset:0 atIndex:0];
    [e setVertexBytes:&params length:sizeof params atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:count];
    [e endEncoding];
    unsigned char out[kPixels * 4];
    const int rc = finish(cb, color, out);
    if (rc)
        return rc;
    unsigned char want[kPixels];
    for (unsigned p = 0; p < kPixels; ++p)
        want[p] = p % kSide < kSide / 2 ? (amplified ? 1 : 0) : (amplified ? 2 : 1);
    return judge(out, want, NULL);
}

static int modeTessellation(void)
{
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function("vs_patch");
    d.fragmentFunction = function("fs_color");
    if (!d.vertexFunction || !d.fragmentFunction)
        return fail("function", nil, "a shader is missing from the library");
    d.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
    d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
    d.tessellationOutputWindingOrder = MTLWindingClockwise;
    d.maxTessellationFactor = 16;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = makePipeline(d, &error);
    if (!state)
        return fail("pipeline", error, "no pipeline");
    float xy[6];
    overTarget(xy);
    const uint16_t one = 0x3c00;   // half 1.0
    const uint16_t factors[4] = {one, one, one, one};
    id<MTLBuffer> factorBuffer = [gDevice newBufferWithBytes:factors length:sizeof factors
                                                     options:MTLResourceStorageModeShared];
    id<MTLTexture> color = target(1);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(color, nil)];
    const Params params = {{kSide, kSide}, 0.5f, 1.0f};
    [e setRenderPipelineState:state];
    [e setTessellationFactorBuffer:factorBuffer offset:0 instanceStride:0];
    [e setVertexBuffer:points(xy, 3) offset:0 atIndex:0];
    [e setVertexBytes:&params length:sizeof params atIndex:1];
    [e drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1
      baseInstance:0];
    [e endEncoding];
    unsigned char out[kPixels * 4];
    const int rc = finish(cb, color, out);
    if (rc)
        return rc;
    unsigned char want[kPixels];
    memset(want, 1, sizeof want);
    return judge(out, want, NULL);
}

static int modeFarViewport(void)
{
    float xy[6];
    const unsigned count = overTarget(xy);
    // Wholly left of the guardband's -32768: Metal draws nothing visible and completes.
    const MTLViewport v = {-33000.0, 0.0, 16000.0, kSide, 0.0, 1.0};
    unsigned char out[kPixels * 4];
    const int rc = drawPixels("vs_pixels", "fs_color", MTLPrimitiveTypeTriangle, xy, count, 1, v, 0.5f, 1.0f, out);
    if (rc)
        return rc;
    unsigned char want[kPixels] = {0};
    return judge(out, want, "cb=completed");
}

static int known(const char* mode)
{
    for (unsigned i = 0; i < sizeof kModes / sizeof kModes[0]; ++i)
        if (!strcmp(mode, kModes[i]))
            return 1;
    return 0;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--list")) {
            for (unsigned i = 0; i < sizeof kModes / sizeof kModes[0]; ++i)
                printf("%s\n", kModes[i]);
            return 0;
        }
        gMode = argc == 2 ? argv[1] : "?";
        if (argc != 2 || (!known(gMode) && strcmp(gMode, "--device"))) {
            fprintf(stderr, "usage: mtlraster MODE | --list | --device\n");
            return 2;
        }
        gDevice = MTLCreateSystemDefaultDevice();
        if (!gDevice)
            return fail("device", nil, "no Metal device");
        if (!strcmp(gMode, "--device")) {
            printf("mtlraster device=");
            quoted(gDevice.name.UTF8String);
            putchar('\n');
            return 0;
        }
        if (!strcmp(gMode, "ratemap")) {
            printf("mtlraster mode=ratemap supportsRasterizationRateMapWithLayerCount1=%s result=ANSWER\n",
                   [gDevice supportsRasterizationRateMapWithLayerCount:1] ? "YES" : "NO");
            return 0;
        }
        NSError* error = nil;
        NSString* path = libraryPath();
        gLibrary = path ? [gDevice newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error] : nil;
        if (!gLibrary)
            return fail("library", error, "mtlraster.metallib not found");
        gQueue = [gDevice newCommandQueue];
        if (!gQueue)
            return fail("queue", nil, "no command queue");
        if (!strcmp(gMode, "tri"))
            return modeTriangle();
        if (!strcmp(gMode, "lineh") || !strcmp(gMode, "linev"))
            return modeLines(gMode[4] == 'v');
        if (!strcmp(gMode, "lmsaa"))
            return modeLineMsaa();
        if (!strcmp(gMode, "pt4"))
            return modePoints();
        if (!strcmp(gMode, "ptcoord"))
            return modePointCoord();
        if (!strcmp(gMode, "nofrag"))
            return modeNoRasterization();
        if (!strcmp(gMode, "revdepth") || !strcmp(gMode, "fwddepth"))
            return modeDepth(gMode[0] == 'r');
        if (!strcmp(gMode, "vp1") || !strcmp(gMode, "ampvp"))
            return modeViewports(gMode[0] == 'a');
        if (!strcmp(gMode, "tess"))
            return modeTessellation();
        return modeFarViewport();
    }
}
