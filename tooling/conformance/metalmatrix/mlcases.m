// SPDX-License-Identifier: GPL-2.0-or-later
// mlcases: the pictures of memoryless render targets, each pixel against the value computed here.
//   xcrun clang -O2 -fobjc-arc -arch arm64 -mmacosx-version-min=27.0 -framework Foundation -framework Metal mlcases.m -o mlcases
//   ./mlcases [ROW ...]     one line per row, exit 1 when a row is wrong; run each row in a process of its own on a tablet
// Rows: msaa.resolve, msaa.array, depth, stencil, d32s8.4x, fetch.rgba16f, fetch.r32f, fetch.layers, fetch.heap, fetch.clear (cleared, never written by a draw), fetch.many
// (602 draws, copy and use in turn, CoreGraphics' canvas shape), fetch.screen (3048x2032, the composite pass), unused, twice,
// refused.sample, refused.blit (the command buffer fails, as on Apple's driver). fetch.550 to fetch.555: the extended-range
// formats, which RenderBox and Core Animation use, holding values below 0 and above 1; msaa.552 to msaa.555: resolved into a texture
// of the format and read back from it (Apple's driver has no multisample 550 or 551).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <simd/simd.h>
static id<MTLDevice> D; static id<MTLCommandQueue> Q; static id<MTLLibrary> L;
static NSString *const SRC = @"#include <metal_stdlib>\nusing namespace metal;\n"
 "struct U { float4 color; float2 lo, hi; float z; };\n"
 "struct V { float4 p [[position]]; float4 c [[flat]]; uint l [[render_target_array_index]]; };\n"
 "struct V1 { float4 p [[position]]; float4 c [[flat]]; };\n"
 "static float4 at(uint v, constant U& u) { return float4(mix(u.lo, u.hi, float2(v & 1, v >> 1)), u.z, 1); }\n"
 "vertex V1 vs(uint v [[vertex_id]], constant U& u [[buffer(0)]]) { return {at(v, u), u.color}; }\n"
 // layer l gets the colour rotated by l components
 "vertex V vsl(uint v [[vertex_id]], uint i [[instance_id]], constant U& u [[buffer(0)]]) {\n"
 "  float4 c = u.color; for (uint k = 0; k < i; ++k) c = float4(c.gbr, 1); return {at(v, u), c, i}; }\n"
 "struct F { float4 c [[flat]]; };\n"
 "fragment float4 fill(F in [[stage_in]]) { return in.c; }\n"
 "struct C { float4 c [[color(1)]]; }; struct P { float4 a [[color(0)]]; float4 b [[color(1)]]; };\n"
 // copy: colour 0 * 0.5 + 0.25 into colour 1; use: that undone, the components rotated by one, so every pair of draws shows
 "fragment C copy(float4 a [[color(0)]]) { return {a * 0.5f + 0.25f}; }\n"
 "fragment float4 use(P in) { return float4((in.b.gbr - 0.25f) * 2, 1); }\n"
 // the same pair through -0.4 to 1.1, inside the extended range (-0.75 to 1.25) and outside 0 to 1
 "fragment C copyx(float4 a [[color(0)]]) { return {float4(a.rgb * 1.5f - 0.4f, a.a)}; }\n"
 "fragment float4 usex(P in) { return float4((in.b.gbr + 0.4f) / 1.5f, 1); }\n"
 "fragment float4 fillx(F in [[stage_in]]) { return float4(in.c.rgb * 1.5f - 0.4f, 1); }\n"
 "fragment float4 showx(float4 p [[position]], texture2d<float> t [[texture(0)]]) { return float4((t.read(uint2(p.xy)).rgb + 0.4f) / 1.5f, 1); }\n"
 "struct C1 { float c [[color(1)]]; }; struct P1 { float4 a [[color(0)]]; float b [[color(1)]]; };\n"
 "fragment C1 copy1(float4 a [[color(0)]]) { return {a.r * 0.5f + 0.25f}; }\n"
 "fragment float4 use1(P1 in) { return float4(in.b, in.a.g, in.a.b, 1); }\n"
 "fragment float4 sample(texture2d<float> t [[texture(0)]], F in [[stage_in]]) { return t.read(uint2(1, 1)); }\n";
typedef struct { simd_float4 color; simd_float2 lo, hi; float z; } U;
static const MTLPixelFormat B = MTLPixelFormatRGBA8Unorm;

static id<MTLTexture> tex(MTLPixelFormat f, int w, int h, int samples, int layers, MTLStorageMode m, id<MTLHeap> heap) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.sampleCount = samples; d.arrayLength = layers; d.storageMode = m;
  d.textureType = samples > 1 ? (layers > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample)
                              : (layers > 1 ? MTLTextureType2DArray : MTLTextureType2D);
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  return heap ? [heap newTextureWithDescriptor:d] : [D newTextureWithDescriptor:d];
}
static id<MTLRenderPipelineState> pipeline(MTLRenderPassDescriptor *p, NSString *vs, NSString *fs, NSString **why) {
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; NSError *e = nil;
  d.vertexFunction = [L newFunctionWithName:vs]; d.fragmentFunction = [L newFunctionWithName:fs];
  d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
  for (int i = 0; i < 8; ++i) if (p.colorAttachments[i].texture) {
    d.colorAttachments[i].pixelFormat = p.colorAttachments[i].texture.pixelFormat; d.rasterSampleCount = p.colorAttachments[i].texture.sampleCount; }
  if (p.depthAttachment.texture) d.depthAttachmentPixelFormat = p.depthAttachment.texture.pixelFormat;
  if (p.stencilAttachment.texture) d.stencilAttachmentPixelFormat = p.stencilAttachment.texture.pixelFormat;
  id<MTLRenderPipelineState> s = [D newRenderPipelineStateWithDescriptor:d error:&e];
  if (!s) *why = [NSString stringWithFormat:@"pipeline %@: %@", fs, e.localizedDescription];
  return s;
}
static void put(MTLRenderPassAttachmentDescriptor *a, id<MTLTexture> t, MTLStoreAction s) { a.texture = t; a.loadAction = MTLLoadActionClear; a.storeAction = s; }
static MTLRenderPassDescriptor *passInto(id<MTLTexture> out) {
  MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
  put(p.colorAttachments[0], out, MTLStoreActionStore); p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1); return p;
}
static id<MTLDepthStencilState> dss(MTLCompareFunction z, BOOL write, MTLCompareFunction s, MTLStencilOperation op) {
  MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new]; d.depthCompareFunction = z; d.depthWriteEnabled = write;
  MTLStencilDescriptor *f = [MTLStencilDescriptor new]; f.stencilCompareFunction = s; f.depthStencilPassOperation = op;
  d.frontFaceStencil = d.backFaceStencil = f; return [D newDepthStencilStateWithDescriptor:d];
}
static const simd_float4 RED = {1, 0.2, 0.4, 1}, BLUE = {0, 0.6, 1, 1};
static U full(simd_float4 c, float z) { return (U){c, {-1, -1}, {1, 1}, z}; }
static U left(simd_float4 c, float z) { return (U){c, {-1, -1}, {0, 1}, z}; }

// One draw: a fragment function, its rectangle, its depth-stencil state and reference.
typedef struct { __unsafe_unretained NSString *fs; U u; __unsafe_unretained id<MTLDepthStencilState> ds; int ref; } Draw;
static NSString *run(MTLRenderPassDescriptor *p, const Draw *draws, int n, int layers, id<MTLTexture> bound) {
  NSString *why = nil; NSMutableDictionary *made = [NSMutableDictionary dictionary]; NSString *vs = layers > 1 ? @"vsl" : @"vs";
  for (int i = 0; i < n; ++i) if (!made[draws[i].fs]) { id s = pipeline(p, vs, draws[i].fs, &why); if (!s) return why; made[draws[i].fs] = s; }
  if (layers > 1) p.renderTargetArrayLength = layers;
  id<MTLCommandBuffer> c = [Q commandBuffer]; id<MTLRenderCommandEncoder> r = [c renderCommandEncoderWithDescriptor:p];
  if (!r) return @"no render encoder";
  for (int i = 0; i < n; ++i) {
    [r setRenderPipelineState:made[draws[i].fs]]; [r setVertexBytes:&draws[i].u length:sizeof(U) atIndex:0];
    if (draws[i].ds) { [r setDepthStencilState:draws[i].ds]; [r setStencilReferenceValue:draws[i].ref]; }
    if (bound) [r setFragmentTexture:bound atIndex:0];
    [r drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:layers];
  }
  [r endEncoding]; [c commit]; [c waitUntilCompleted];
  return c.status == MTLCommandBufferStatusCompleted ? nil : [NSString stringWithFormat:@"command buffer: %@", c.error.localizedDescription];
}
// Every pixel of a layer: `l` in the left half, `r` in the right, one step of 8 bits allowed.
static NSString *check(id<MTLTexture> t, int layer, simd_float4 l, simd_float4 r) {
  const int w = (int)t.width, h = (int)t.height; id<MTLBuffer> b = [D newBufferWithLength:(NSUInteger)w * h * 4 options:0];
  id<MTLCommandBuffer> c = [Q commandBuffer]; id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
  [e copyFromTexture:t sourceSlice:layer sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
            toBuffer:b destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:(NSUInteger)w * h * 4];
  [e endEncoding]; [c commit]; [c waitUntilCompleted]; if (c.error) return c.error.localizedDescription;
  const uint8_t *q = b.contents; int wrong = 0; NSString *first = nil;
  for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) { const simd_float4 want = x < w / 2 ? l : r; const uint8_t *g = q + ((size_t)y * w + x) * 4;
    for (int k = 0; k < 4; ++k) if (fabsf(g[k] - want[k] * 255) > 1.01f) { if (!wrong++) first = [NSString stringWithFormat:
      @"layer %d (%d,%d) got %02x%02x%02x%02x want %.0f,%.0f,%.0f", layer, x, y, g[0], g[1], g[2], g[3], want[0] * 255, want[1] * 255, want[2] * 255]; break; } }
  return wrong ? [NSString stringWithFormat:@"%d pixels wrong, first %@", wrong, first] : nil;
}
static simd_float4 rot(simd_float4 c, int n) { while (n-- > 0) c = (simd_float4){c.y, c.z, c.x, 1}; return c; }

static NSString *row(NSString *name) {
  const MTLStorageMode ML = MTLStorageModeMemoryless, PR = MTLStorageModePrivate; const int N = 64; NSString *why = nil;
  id<MTLDepthStencilState> nearer = dss(MTLCompareFunctionLess, YES, MTLCompareFunctionAlways, MTLStencilOperationKeep),
    mark = dss(MTLCompareFunctionAlways, NO, MTLCompareFunctionAlways, MTLStencilOperationReplace),
    marked = dss(MTLCompareFunctionAlways, NO, MTLCompareFunctionEqual, MTLStencilOperationKeep);
#define MEMORYLESS(v, ...) id<MTLTexture> v = tex(__VA_ARGS__); if (!v) return @"no memoryless texture"; \
  if (v.storageMode != ML || v.allocatedSize) return @"the memoryless texture has storage"
  const int xr = [name hasPrefix:@"fetch.55"] || [name hasPrefix:@"msaa.55"] ? [name.pathExtension intValue] : 0;
  if (xr && [name hasPrefix:@"msaa."]) {
    id<MTLTexture> mid = tex((MTLPixelFormat)xr, N, N, 1, 1, PR, nil), out = tex(B, N, N, 1, 1, PR, nil); if (!mid) return @"no texture";
    MEMORYLESS(ms, (MTLPixelFormat)xr, N, N, 4, 1, ML, nil); MTLRenderPassDescriptor *p = passInto(ms);
    p.colorAttachments[0].resolveTexture = mid; p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    const Draw d[] = {{@"fillx", full(BLUE, 0)}, {@"fillx", left(RED, 0)}}, show[] = {{@"showx", full(RED, 0)}};
    if ((why = run(p, d, 2, 1, nil)) || (why = run(passInto(out), show, 1, 1, mid))) return why;
    return check(out, 0, RED, BLUE);
  }
  if ([name hasPrefix:@"msaa."]) { // red over blue's left half, four samples, resolved
    const int layers = [name isEqual:@"msaa.array"] ? 3 : 1; id<MTLTexture> out = tex(B, N, N, 1, layers, PR, nil);
    MEMORYLESS(ms, B, N, N, 4, layers, ML, nil); MTLRenderPassDescriptor *p = passInto(ms);
    p.colorAttachments[0].resolveTexture = out; p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    const Draw d[] = {{@"fill", full(BLUE, 0)}, {@"fill", left(RED, 0)}};
    if ((why = run(p, d, 2, layers, nil))) return why;
    for (int l = 0; l < layers && !why; ++l) why = check(out, l, rot(RED, l), rot(BLUE, l));
    return why;
  }
  if ([name isEqual:@"depth"] || [name isEqual:@"twice"]) { // the nearer left half stays in front of a later full draw
    id<MTLTexture> out = tex(B, N, N, 1, 1, PR, nil); MEMORYLESS(z, MTLPixelFormatDepth32Float, N, N, 1, 1, ML, nil);
    MTLRenderPassDescriptor *p = passInto(out); put(p.depthAttachment, z, MTLStoreActionDontCare); p.depthAttachment.clearDepth = 1;
    const Draw d[] = {{@"fill", left(RED, 0.25), nearer}, {@"fill", full(BLUE, 0.75), nearer}};
    for (int i = [name isEqual:@"twice"] ? 2 : 1; i > 0 && !why; --i) if (!(why = run(p, d, 2, 1, nil))) why = check(out, 0, RED, BLUE);
    return why;
  }
  if ([name isEqual:@"stencil"] || [name isEqual:@"d32s8.4x"]) { // blue only where the stencil was not marked
    const BOOL packed = [name isEqual:@"d32s8.4x"]; const int s = packed ? 4 : 1; id<MTLTexture> out = tex(B, N, N, 1, 1, PR, nil), ms = nil;
    MEMORYLESS(st, packed ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatStencil8, N, N, s, 1, ML, nil);
    MTLRenderPassDescriptor *p = passInto(out); put(p.stencilAttachment, st, MTLStoreActionDontCare);
    if (packed) { MEMORYLESS(c, B, N, N, 4, 1, ML, nil); ms = c; p.colorAttachments[0].texture = ms; p.colorAttachments[0].resolveTexture = out;
      p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; put(p.depthAttachment, st, MTLStoreActionDontCare); }
    const Draw d[] = {{@"fill", left(RED, 0), mark, 7}, {@"fill", full(BLUE, 0), marked, 0}};
    return (why = run(p, d, 2, 1, nil)) ? why : check(out, 0, RED, BLUE);
  }
  if ([name hasPrefix:@"fetch."] || [name isEqual:@"unused"]) {
    const BOOL one = [name isEqual:@"fetch.r32f"], screen = [name isEqual:@"fetch.screen"], many = [name isEqual:@"fetch.many"];
    const int layers = [name isEqual:@"fetch.layers"] ? 3 : 1, w = screen ? 3048 : N, h = screen ? 2032 : N;
    id<MTLHeap> heap = nil;
    if ([name isEqual:@"fetch.heap"]) { MTLHeapDescriptor *hd = [MTLHeapDescriptor new]; hd.size = 1 << 20; hd.storageMode = PR; heap = [D newHeapWithDescriptor:hd]; if (!heap) return @"no heap"; }
    id<MTLTexture> out = tex(B, w, h, 1, layers, PR, nil), z = nil;
    MEMORYLESS(m, xr ? (MTLPixelFormat)xr : one ? MTLPixelFormatR32Float : MTLPixelFormatRGBA16Float, w, h, 1, layers, ML, heap); if (heap.usedSize) return @"heap bytes used";
    MTLRenderPassDescriptor *p = passInto(out); put(p.colorAttachments[1], m, MTLStoreActionDontCare); p.colorAttachments[1].loadAction = MTLLoadActionDontCare;
    if (layers > 1) { MEMORYLESS(d, MTLPixelFormatDepth32Float, w, h, 1, layers, ML, nil); z = d; put(p.depthAttachment, z, MTLStoreActionDontCare); }
    if ([name isEqual:@"fetch.clear"]) { // the copy's clear value stands for RED * 0.5 + 0.25
      p.colorAttachments[1].loadAction = MTLLoadActionClear; p.colorAttachments[1].clearColor = MTLClearColorMake(RED.x * 0.5 + 0.25, RED.y * 0.5 + 0.25, RED.z * 0.5 + 0.25, 1);
      const Draw d[] = {{@"fill", full(BLUE, 0)}, {@"use", left(BLUE, 0)}};
      return (why = run(p, d, 2, 1, nil)) ? why : check(out, 0, rot(RED, 1), BLUE); }
    if ([name isEqual:@"unused"]) { const Draw d[] = {{@"fill", full(BLUE, 0)}, {@"fill", left(RED, 0)}};
      return (why = run(p, d, 2, 1, nil)) ? why : check(out, 0, RED, BLUE); }
    NSString *cp = xr ? @"copyx" : one ? @"copy1" : @"copy", *us = xr ? @"usex" : one ? @"use1" : @"use";
    // the whole target copied, only its left half replaced
    Draw d[603] = {{@"fill", full(RED, 0)}}; int n = 1; simd_float4 l = RED;
    for (int i = 0; i < (many ? 301 : 1); ++i) { d[n++] = (Draw){cp, full(RED, 0)}; d[n++] = (Draw){us, left(RED, 0)};
      l = one ? (simd_float4){l.x * 0.5f + 0.25f, l.y, l.z, 1} : rot(l, 1); }
    if ((why = run(p, d, n, layers, nil))) return why;
    for (int k = 0; k < layers && !why; ++k) why = check(out, k, layers > 1 ? rot(RED, k + 1) : l, rot(RED, k));
    return why;
  }
  if ([name hasPrefix:@"refused."]) {
    id<MTLTexture> out = tex(B, N, N, 1, 1, PR, nil); MEMORYLESS(m, B, N, N, 1, 1, ML, nil); BOOL failed;
    if ([name isEqual:@"refused.sample"]) { const Draw d[] = {{@"sample", full(RED, 0)}}; failed = run(passInto(out), d, 1, 1, m) != nil; }
    else { id<MTLCommandBuffer> c = [Q commandBuffer]; id<MTLBlitCommandEncoder> e = [c blitCommandEncoder]; [e copyFromTexture:out toTexture:m];
      [e endEncoding]; [c commit]; [c waitUntilCompleted]; failed = c.status == MTLCommandBufferStatusError; }
    if (!failed) return @"the command buffer completed";
    const Draw d[] = {{@"fill", full(BLUE, 0)}}; return (why = run(passInto(out), d, 1, 1, nil)) ? why : check(out, 0, BLUE, BLUE); // the queue goes on
  }
  return @"no such row";
}
int main(int argc, char **argv) { @autoreleasepool {
  D = MTLCreateSystemDefaultDevice(); Q = [D newCommandQueue]; NSError *e = nil; L = [D newLibraryWithSource:SRC options:nil error:&e];
  if (!L) { printf("mlcases status=error msg=%s\n", e.localizedDescription.UTF8String); return 2; }
  SEL sel = sel_registerName("supportsMemorylessRenderTargets");
  printf("device %s supportsMemorylessRenderTargets=%s\n", D.name.UTF8String,
         [(id)D respondsToSelector:sel] ? [[(id)D valueForKey:@"supportsMemorylessRenderTargets"] boolValue] ? "YES" : "NO" : "-");
  NSArray *rows = [@"unused depth twice stencil msaa.resolve msaa.array d32s8.4x fetch.rgba16f fetch.r32f fetch.layers fetch.heap fetch.clear fetch.many "
                    "fetch.screen fetch.550 fetch.551 fetch.552 fetch.553 fetch.554 fetch.555 msaa.552 msaa.553 msaa.554 msaa.555 "
                    "refused.sample refused.blit" componentsSeparatedByString:@" "];
  if (argc > 1) { NSMutableArray *a = [NSMutableArray array]; for (int i = 1; i < argc; ++i) [a addObject:@(argv[i])]; rows = a; }
  int bad = 0;
  for (NSString *n in rows) @autoreleasepool { NSString *why = row(n); bad += why != nil;
    printf("ml.%s status=%s%s%s\n", n.UTF8String, why ? "error" : "ok", why ? " msg=" : "", why ? why.UTF8String : ""); fflush(stdout); }
  return bad != 0; } }
