// SPDX-License-Identifier: GPL-2.0-or-later
// mtlmatrix: the Metal-level differential matrix of tooling/conformance (layer f). The same binary runs on the oracle Mac and on
// the tablet; each case renders or computes into a small target and writes its readback in one canonical form (float32 RGBA per
// pixel, or raw bytes for the large RGBA8 targets), and conformance.py compares the two machines' files with the case's
// tolerance. No reference renderer: the Apple GPU is the reference.
//
//   mtlmatrix --list                      "@@LIST id" per case
//   mtlmatrix --run CASEFILE OUTDIR       "@@CASE id" then "@@RESULT id status=ok|unsupported|error ms= w= h= tol= raw= hash= msg="
//   mtlmatrix --info                      device name and the capability answers the cases depend on
// Rasterisation rule kept by every case: triangle edges have slope 0, infinity, 2 or 1/2 through integer pixel corners, so no
// pixel centre lies on an edge and every conformant GPU covers the same pixels; points of size 1 sit on pixel centres, larger
// points on pixel corners; lines get a small pixel allowance (end-point rules differ between GPUs).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <math.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>

typedef NSString * (^CaseFn)(void);  // nil = ok; "unsupported: ..." ; anything else = error text

static id<MTLDevice> D;
static id<MTLCommandQueue> Q;
static id<MTLLibrary> L;
static NSString *gLibError;
static NSMutableArray<NSString *> *gIds;
static NSMutableDictionary<NSString *, CaseFn> *gFns;
static NSMutableData *gRaw;      // canonical readback of the current case
static int gW, gH;               // "pixels" (4 values each) in gRaw
static NSString *gTol;           // kind:channel:pixels
static NSMutableDictionary *gPipes;

static void add(NSString *cid, CaseFn fn) {
  if (gFns[cid]) { fprintf(stderr, "duplicate case %s\n", cid.UTF8String); exit(70); }
  [gIds addObject:cid];
  gFns[cid] = [fn copy];
}

// ---------------------------------------------------------------------------------------------------------------------------
// formats: canonical decode to float RGBA

typedef enum { K_UN8, K_SN8, K_U8, K_S8, K_UN16, K_SN16, K_U16, K_S16, K_F16, K_U32, K_S32, K_F32, K_RGB10A2, K_RGB10A2U, K_RG11B10F,
               K_RGB9E5, K_BGR10A2 } Kind;
typedef struct { MTLPixelFormat f; const char *name; int bpp; Kind k; int nch; int bgr; int isInt; int isSigned; float tol; } Fmt;
static const Fmt FMTS[] = {
  {MTLPixelFormatR8Unorm, "r8unorm", 1, K_UN8, 1, 0, 0, 0, 0.006f},       {MTLPixelFormatR8Snorm, "r8snorm", 1, K_SN8, 1, 0, 0, 1, 0.012f},
  {MTLPixelFormatR8Uint, "r8uint", 1, K_U8, 1, 0, 1, 0, 0},               {MTLPixelFormatR8Sint, "r8sint", 1, K_S8, 1, 0, 1, 1, 0},
  {MTLPixelFormatR16Unorm, "r16unorm", 2, K_UN16, 1, 0, 0, 0, 0.002f},    {MTLPixelFormatR16Snorm, "r16snorm", 2, K_SN16, 1, 0, 0, 1, 0.002f},
  {MTLPixelFormatR16Uint, "r16uint", 2, K_U16, 1, 0, 1, 0, 0},            {MTLPixelFormatR16Sint, "r16sint", 2, K_S16, 1, 0, 1, 1, 0},
  {MTLPixelFormatR16Float, "r16float", 2, K_F16, 1, 0, 0, 1, 0.002f},     {MTLPixelFormatRG8Unorm, "rg8unorm", 2, K_UN8, 2, 0, 0, 0, 0.006f},
  {MTLPixelFormatRG8Snorm, "rg8snorm", 2, K_SN8, 2, 0, 0, 1, 0.012f},     {MTLPixelFormatRG8Uint, "rg8uint", 2, K_U8, 2, 0, 1, 0, 0},
  {MTLPixelFormatRG8Sint, "rg8sint", 2, K_S8, 2, 0, 1, 1, 0},             {MTLPixelFormatR32Uint, "r32uint", 4, K_U32, 1, 0, 1, 0, 0},
  {MTLPixelFormatR32Sint, "r32sint", 4, K_S32, 1, 0, 1, 1, 0},            {MTLPixelFormatR32Float, "r32float", 4, K_F32, 1, 0, 0, 1, 0.0005f},
  {MTLPixelFormatRG16Unorm, "rg16unorm", 4, K_UN16, 2, 0, 0, 0, 0.002f},  {MTLPixelFormatRG16Snorm, "rg16snorm", 4, K_SN16, 2, 0, 0, 1, 0.002f},
  {MTLPixelFormatRG16Uint, "rg16uint", 4, K_U16, 2, 0, 1, 0, 0},          {MTLPixelFormatRG16Sint, "rg16sint", 4, K_S16, 2, 0, 1, 1, 0},
  {MTLPixelFormatRG16Float, "rg16float", 4, K_F16, 2, 0, 0, 1, 0.002f},   {MTLPixelFormatRGBA8Unorm, "rgba8unorm", 4, K_UN8, 4, 0, 0, 0, 0.006f},
  {MTLPixelFormatRGBA8Unorm_sRGB, "rgba8srgb", 4, K_UN8, 4, 0, 0, 0, 0.008f},
  {MTLPixelFormatRGBA8Snorm, "rgba8snorm", 4, K_SN8, 4, 0, 0, 1, 0.012f}, {MTLPixelFormatRGBA8Uint, "rgba8uint", 4, K_U8, 4, 0, 1, 0, 0},
  {MTLPixelFormatRGBA8Sint, "rgba8sint", 4, K_S8, 4, 0, 1, 1, 0},         {MTLPixelFormatBGRA8Unorm, "bgra8unorm", 4, K_UN8, 4, 1, 0, 0, 0.006f},
  {MTLPixelFormatBGRA8Unorm_sRGB, "bgra8srgb", 4, K_UN8, 4, 1, 0, 0, 0.008f},
  {MTLPixelFormatRGB10A2Unorm, "rgb10a2unorm", 4, K_RGB10A2, 4, 0, 0, 0, 0.0025f},
  {MTLPixelFormatRGB10A2Uint, "rgb10a2uint", 4, K_RGB10A2U, 4, 0, 1, 0, 0},
  {MTLPixelFormatRG11B10Float, "rg11b10float", 4, K_RG11B10F, 3, 0, 0, 0, 0.02f},
  {MTLPixelFormatRGB9E5Float, "rgb9e5float", 4, K_RGB9E5, 3, 0, 0, 0, 0.02f},
  {MTLPixelFormatBGR10A2Unorm, "bgr10a2unorm", 4, K_BGR10A2, 4, 0, 0, 0, 0.0025f},
  {MTLPixelFormatRG32Uint, "rg32uint", 8, K_U32, 2, 0, 1, 0, 0},          {MTLPixelFormatRG32Sint, "rg32sint", 8, K_S32, 2, 0, 1, 1, 0},
  {MTLPixelFormatRG32Float, "rg32float", 8, K_F32, 2, 0, 0, 1, 0.0005f},  {MTLPixelFormatRGBA16Unorm, "rgba16unorm", 8, K_UN16, 4, 0, 0, 0, 0.002f},
  {MTLPixelFormatRGBA16Snorm, "rgba16snorm", 8, K_SN16, 4, 0, 0, 1, 0.002f},
  {MTLPixelFormatRGBA16Uint, "rgba16uint", 8, K_U16, 4, 0, 1, 0, 0},      {MTLPixelFormatRGBA16Sint, "rgba16sint", 8, K_S16, 4, 0, 1, 1, 0},
  {MTLPixelFormatRGBA16Float, "rgba16float", 8, K_F16, 4, 0, 0, 1, 0.002f},
  {MTLPixelFormatRGBA32Uint, "rgba32uint", 16, K_U32, 4, 0, 1, 0, 0},     {MTLPixelFormatRGBA32Sint, "rgba32sint", 16, K_S32, 4, 0, 1, 1, 0},
  {MTLPixelFormatRGBA32Float, "rgba32float", 16, K_F32, 4, 0, 0, 1, 0.0005f},
};
static const int NFMTS = sizeof FMTS / sizeof FMTS[0];
static const Fmt *fmtOf(MTLPixelFormat f) {
  for (int i = 0; i < NFMTS; i++) if (FMTS[i].f == f) return &FMTS[i];
  return NULL;
}

static float h2f(uint16_t h) {
  uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
  float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexpf((float)(m | 1024), (int)e - 25);
  return s ? -v : v;
}
static float uf11(uint32_t v, int mbits) {  // unsigned small float (11/10 bit, 5-bit exponent)
  uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1);
  if (e == 0) return ldexpf((float)m, -14 - mbits);
  if (e == 31) return m ? NAN : INFINITY;
  return ldexpf((float)(m | (1u << mbits)), (int)e - 15 - mbits);
}

// decode one pixel at p into rgba
static void decodePx(const Fmt *F, const uint8_t *p, float *o) {
  float c[4] = {0, 0, 0, 1};
  for (int i = 0; i < F->nch && F->k <= K_F32; i++) {
    switch (F->k) {
      case K_UN8: c[i] = p[i] / 255.0f; break;
      case K_SN8: c[i] = fmaxf((int8_t)p[i] / 127.0f, -1.0f); break;
      case K_U8: c[i] = p[i]; break;
      case K_S8: c[i] = (int8_t)p[i]; break;
      case K_UN16: c[i] = ((const uint16_t *)p)[i] / 65535.0f; break;
      case K_SN16: c[i] = fmaxf(((const int16_t *)p)[i] / 32767.0f, -1.0f); break;
      case K_U16: c[i] = ((const uint16_t *)p)[i]; break;
      case K_S16: c[i] = ((const int16_t *)p)[i]; break;
      case K_F16: c[i] = h2f(((const uint16_t *)p)[i]); break;
      case K_U32: c[i] = (float)((const uint32_t *)p)[i]; break;
      case K_S32: c[i] = (float)((const int32_t *)p)[i]; break;
      case K_F32: c[i] = ((const float *)p)[i]; break;
      default: break;
    }
  }
  uint32_t v;
  memcpy(&v, p, 4);
  switch (F->k) {
    case K_RGB10A2: c[0] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[2] = ((v >> 20) & 1023) / 1023.0f; c[3] = (v >> 30) / 3.0f; break;
    case K_BGR10A2: c[2] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[0] = ((v >> 20) & 1023) / 1023.0f; c[3] = (v >> 30) / 3.0f; break;
    case K_RGB10A2U: c[0] = v & 1023; c[1] = (v >> 10) & 1023; c[2] = (v >> 20) & 1023; c[3] = v >> 30; break;
    case K_RG11B10F: c[0] = uf11(v & 2047, 6); c[1] = uf11((v >> 11) & 2047, 6); c[2] = uf11(v >> 22, 5); break;
    case K_RGB9E5: { int e = (int)(v >> 27) - 15 - 9; c[0] = ldexpf((float)(v & 511), e); c[1] = ldexpf((float)((v >> 9) & 511), e); c[2] = ldexpf((float)((v >> 18) & 511), e); break; }
    default: break;
  }
  if (F->bgr) { float t = c[0]; c[0] = c[2]; c[2] = t; }
  memcpy(o, c, sizeof c);
}

// ---------------------------------------------------------------------------------------------------------------------------
// helpers

static NSString *finish(id<MTLCommandBuffer> cb) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted)
    return [NSString stringWithFormat:@"command buffer status %ld: %@", (long)cb.status, cb.error.localizedDescription ?: @"-"];
  return nil;
}

static id<MTLTexture> tex2d(MTLPixelFormat f, int w, int h, int samples, MTLTextureUsage usage, int mips) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.usage = usage;
  d.storageMode = MTLStorageModePrivate;
  if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; }
  if (mips > 1) d.mipmapLevelCount = mips;
  return [D newTextureWithDescriptor:d];
}
static id<MTLTexture> target(MTLPixelFormat f, int w, int h) {
  return tex2d(f, w, h, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
}

// copy a single-sample texture (level, slice, 3D depth plane z) to a shared buffer and append its canonical float RGBA to gRaw
static NSString *readColorZ(id<MTLTexture> t, int level, int slice, int z, BOOL rawBytes) {
  const Fmt *F = fmtOf(t.pixelFormat);
  if (!F) return @"readback of an unknown format";
  int w = (int)MAX(1, t.width >> level), h = (int)MAX(1, t.height >> level);
  NSUInteger bpr = (NSUInteger)w * F->bpp, size = bpr * h;
  id<MTLBuffer> b = [D newBufferWithLength:size options:MTLResourceStorageModeShared];
  memset(b.contents, 0xA5, size);
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
  [be copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, z) sourceSize:MTLSizeMake(w, h, 1)
             toBuffer:b destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:size];
  [be endEncoding];
  NSString *e = finish(cb);
  if (e) return e;
  if (rawBytes) {
    [gRaw appendBytes:b.contents length:size];
    gW += w * h * F->bpp / 4;
    gH = 1;
    return nil;
  }
  const uint8_t *p = b.contents;
  for (int i = 0; i < w * h; i++) {
    float o[4];
    decodePx(F, p + (size_t)i * F->bpp, o);
    [gRaw appendBytes:o length:sizeof o];
  }
  gW += w * h;
  gH = 1;
  return nil;
}

static NSString *readColor(id<MTLTexture> t, int level, int slice, BOOL rawBytes) { return readColorZ(t, level, slice, 0, rawBytes); }

static NSString *readDepthStencil(id<MTLTexture> t, BOOL depth) {
  MTLPixelFormat f = t.pixelFormat;
  int w = (int)t.width, h = (int)t.height;
  int bpp;
  MTLBlitOption opt = MTLBlitOptionNone;
  if (depth) {
    bpp = (f == MTLPixelFormatDepth16Unorm) ? 2 : 4;
    if (f == MTLPixelFormatDepth32Float_Stencil8) opt = MTLBlitOptionDepthFromDepthStencil;
  } else {
    bpp = 1;
    if (f == MTLPixelFormatDepth32Float_Stencil8) opt = MTLBlitOptionStencilFromDepthStencil;
  }
  NSUInteger bpr = (NSUInteger)w * bpp, size = bpr * h;
  id<MTLBuffer> b = [D newBufferWithLength:size options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
  [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:b
      destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:size options:opt];
  [be endEncoding];
  NSString *e = finish(cb);
  if (e) return e;
  const uint8_t *p = b.contents;
  for (int i = 0; i < w * h; i++) {
    float v = depth ? (bpp == 2 ? ((const uint16_t *)p)[i] / 65535.0f : ((const float *)p)[i]) : p[i];
    float o[4] = {v, 0, 0, 1};
    [gRaw appendBytes:o length:sizeof o];
  }
  gW += w * h;
  gH = 1;
  return nil;
}

static void readBufferU32(id<MTLBuffer> b, NSUInteger n) {
  const uint32_t *p = b.contents;
  for (NSUInteger i = 0; i < n; i++) {
    float o[4] = {(float)(p[i] & 0xffff), (float)(p[i] >> 16), 0, 1};
    [gRaw appendBytes:o length:sizeof o];
  }
  gW += (int)n;
  gH = 1;
}
static void readBufferF32(id<MTLBuffer> b, NSUInteger nfloats) {
  const float *p = b.contents;
  for (NSUInteger i = 0; i < nfloats; i += 4) {
    float o[4] = {0, 0, 0, 0};
    for (int k = 0; k < 4 && i + k < nfloats; k++) o[k] = p[i + k];
    [gRaw appendBytes:o length:sizeof o];
  }
  gW += (int)((nfloats + 3) / 4);
  gH = 1;
}

// vertex records: float2 pos, float4 col (24 bytes)
typedef struct { float x, y, r, g, b, a; } Vtx;
typedef struct { float sw, sh, psize, z; float tint[4]; float instx, insty, pad0, pad1; } Uni;

static MTLVertexDescriptor *vdescBasic(void) {
  MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
  v.attributes[0].format = MTLVertexFormatFloat2; v.attributes[0].offset = 0; v.attributes[0].bufferIndex = 0;
  v.attributes[1].format = MTLVertexFormatFloat4; v.attributes[1].offset = 8; v.attributes[1].bufferIndex = 0;
  v.layouts[0].stride = sizeof(Vtx);
  return v;
}

typedef struct {
  const char *vs, *fs;
  MTLPixelFormat color[8];
  int ncolor;
  MTLPixelFormat depth, stencil;
  int samples;
  BOOL blend;
  MTLBlendOperation rgbOp, aOp;
  MTLBlendFactor srcRGB, dstRGB, srcA, dstA;
  MTLColorWriteMask mask;
  BOOL alphaToCoverage;
  MTLPrimitiveTopologyClass topo;
  MTLVertexDescriptor *vd;
  BOOL icb;
} PipeDesc;

static PipeDesc pipeDefault(MTLPixelFormat f) {
  PipeDesc p = {0};
  p.vs = "vs_basic"; p.fs = "fs_color"; p.color[0] = f; p.ncolor = 1; p.samples = 1; p.mask = MTLColorWriteMaskAll;
  p.rgbOp = p.aOp = MTLBlendOperationAdd; p.srcRGB = p.srcA = MTLBlendFactorOne; p.dstRGB = p.dstA = MTLBlendFactorZero;
  p.topo = MTLPrimitiveTopologyClassUnspecified;
  return p;
}

static id<MTLRenderPipelineState> mkpipe(PipeDesc *p, NSString **err) {
  if (!L) { *err = [NSString stringWithFormat:@"library: %@", gLibError]; return nil; }
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [L newFunctionWithName:@(p->vs)];
  d.fragmentFunction = p->fs ? [L newFunctionWithName:@(p->fs)] : nil;
  if (!d.vertexFunction || (p->fs && !d.fragmentFunction)) { *err = @"function missing"; return nil; }
  d.vertexDescriptor = p->vd ?: (strcmp(p->vs, "vs_fetch") ? vdescBasic() : nil);
  for (int i = 0; i < p->ncolor; i++) {
    MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
    c.pixelFormat = p->color[i];
    c.writeMask = p->mask;
    if (p->blend) {
      c.blendingEnabled = YES; c.rgbBlendOperation = p->rgbOp; c.alphaBlendOperation = p->aOp;
      c.sourceRGBBlendFactor = p->srcRGB; c.destinationRGBBlendFactor = p->dstRGB;
      c.sourceAlphaBlendFactor = p->srcA; c.destinationAlphaBlendFactor = p->dstA;
    }
  }
  d.depthAttachmentPixelFormat = p->depth;
  d.stencilAttachmentPixelFormat = p->stencil;
  d.rasterSampleCount = p->samples;
  d.alphaToCoverageEnabled = p->alphaToCoverage;
  d.inputPrimitiveTopology = p->topo;
  d.supportIndirectCommandBuffers = p->icb;
  NSError *e = nil;
  id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:d error:&e];
  if (!ps) *err = [NSString stringWithFormat:@"pipeline: %@", e.localizedDescription ?: @"nil"];
  return ps;
}

static id<MTLComputePipelineState> cpipe(const char *name, NSString **err) {
  if (!L) { *err = [NSString stringWithFormat:@"library: %@", gLibError]; return nil; }
  id<MTLFunction> f = [L newFunctionWithName:@(name)];
  if (!f) { *err = @"function missing"; return nil; }
  NSError *e = nil;
  id<MTLComputePipelineState> ps = [D newComputePipelineStateWithFunction:f error:&e];
  if (!ps) *err = [NSString stringWithFormat:@"compute pipeline: %@", e.localizedDescription ?: @"nil"];
  return ps;
}

static id<MTLBuffer> buf(const void *data, NSUInteger len) {
  id<MTLBuffer> b = [D newBufferWithLength:MAX(len, 16) options:MTLResourceStorageModeShared];
  if (data) memcpy(b.contents, data, len); else memset(b.contents, 0, MAX(len, 16));
  return b;
}

static MTLRenderPassDescriptor *passColor(id<MTLTexture> t, MTLLoadAction load, MTLClearColor cc) {
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = t;
  rp.colorAttachments[0].loadAction = load;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.colorAttachments[0].clearColor = cc;
  return rp;
}

static Uni uni(int w, int h) {
  Uni u;
  memset(&u, 0, sizeof u);
  u.sw = w; u.sh = h; u.psize = 1; u.z = 0.5f;
  u.tint[0] = u.tint[1] = u.tint[2] = u.tint[3] = 1;
  return u;
}

// geometry helpers: axis-aligned quads on integer corners, as two triangles (6 vertices)
static void quad(Vtx *v, float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
  Vtx q[6] = {{x0, y0, r, g, b, a}, {x1, y0, r, g, b, a}, {x0, y1, r, g, b, a}, {x1, y0, r, g, b, a}, {x1, y1, r, g, b, a}, {x0, y1, r, g, b, a}};
  memcpy(v, q, sizeof q);
}
// a quad with a colour gradient (corners differ): interpolation precision is part of the tolerance
static void quadGrad(Vtx *v, float x0, float y0, float x1, float y1) {
  Vtx a = {x0, y0, 0.1f, 0.2f, 0.9f, 1.0f}, b = {x1, y0, 0.9f, 0.3f, 0.1f, 0.8f}, c = {x0, y1, 0.2f, 0.95f, 0.4f, 0.6f},
      d = {x1, y1, 0.7f, 0.6f, 0.5f, 0.4f};
  Vtx q[6] = {a, b, c, b, d, c};
  memcpy(v, q, sizeof q);
}

static NSString *tolF(float ch, int px) { return [NSString stringWithFormat:@"f32:%g:%d", ch, px]; }

// ---------------------------------------------------------------------------------------------------------------------------
// families

static NSString *primName(MTLPrimitiveType p) {
  switch (p) {
    case MTLPrimitiveTypePoint: return @"point";
    case MTLPrimitiveTypeLine: return @"line";
    case MTLPrimitiveTypeLineStrip: return @"linestrip";
    case MTLPrimitiveTypeTriangle: return @"tri";
    case MTLPrimitiveTypeTriangleStrip: return @"tristrip";
  }
  return @"?";
}

// geometry per primitive type in a 32x32 target; returns vertex count
static int primGeometry(MTLPrimitiveType p, float psize, Vtx *v) {
  int n = 0;
  if (p == MTLPrimitiveTypePoint) {
    float off = psize > 1.5f ? 0.0f : 0.5f;   // size-1 points on centres, even sizes on corners
    for (int i = 0; i < 6; i++) v[n++] = (Vtx){4.0f + 4.0f * i + off, 6.0f + 3.0f * (i % 3) + off, 1, 0.25f * (i % 4), 0.5f, 1};
  } else if (p == MTLPrimitiveTypeLine) {
    v[n++] = (Vtx){2, 4.5f, 1, 0, 0, 1};   v[n++] = (Vtx){26, 4.5f, 1, 0, 0, 1};
    v[n++] = (Vtx){6.5f, 8, 0, 1, 0, 1};   v[n++] = (Vtx){6.5f, 28, 0, 1, 0, 1};
    v[n++] = (Vtx){10, 12.5f, 0, 0, 1, 1}; v[n++] = (Vtx){20, 12.5f, 0, 0, 1, 1};
  } else if (p == MTLPrimitiveTypeLineStrip) {
    v[n++] = (Vtx){3, 3.5f, 1, 1, 0, 1}; v[n++] = (Vtx){25, 3.5f, 1, 1, 0, 1}; v[n++] = (Vtx){25, 20.5f, 0, 1, 1, 1};
  } else if (p == MTLPrimitiveTypeTriangle) {
    Vtx t[6] = {{2, 2, 1, 0, 0, 1}, {14, 2, 0, 1, 0, 1}, {2, 26, 0, 0, 1, 1},   // slopes 0, inf, 2
                {16, 4, 1, 1, 0, 1}, {28, 10, 0, 1, 1, 1}, {16, 28, 1, 0, 1, 1}};  // slope 1/2 and -2
    memcpy(v, t, sizeof t);
    n = 6;
  } else {
    Vtx t[5] = {{2, 2, 1, 0, 0, 1}, {2, 14, 0, 1, 0, 1}, {12, 2, 0, 0, 1, 1}, {12, 14, 1, 1, 0, 1}, {22, 2, 0, 1, 1, 1}};
    memcpy(v, t, sizeof t);
    n = 5;
  }
  return n;
}

static void famPrimitives(void) {
  MTLPrimitiveType prims[] = {MTLPrimitiveTypePoint, MTLPrimitiveTypeLine, MTLPrimitiveTypeLineStrip, MTLPrimitiveTypeTriangle,
                              MTLPrimitiveTypeTriangleStrip};
  const char *draws[] = {"direct", "idx16", "idx32", "indirect", "idxindirect"};
  const char *insts[] = {"i1", "i3", "i3b2", "bv3"};
  float psizes[] = {1, 4};
  for (int pi = 0; pi < 5; pi++)
    for (int si = 0; si < (prims[pi] == MTLPrimitiveTypePoint ? 2 : 1); si++)
      for (int di = 0; di < 5; di++)
        for (int ii = 0; ii < 4; ii++) {
          MTLPrimitiveType prim = prims[pi];
          float ps = psizes[si];
          int draw = di, inst = ii;
          if (inst == 3 && draw != 1 && draw != 2 && draw != 4) continue;  // base vertex: indexed draws only
          NSString *cid = [NSString stringWithFormat:@"prim.%@%@.%s.%s", primName(prim), prim == MTLPrimitiveTypePoint ? [NSString stringWithFormat:@"%g", ps] : @"", draws[draw], insts[inst]];
          add(cid, ^NSString * {
            const int W = 32, H = 32;
            if ((inst >= 2) && ![D supportsFamily:MTLGPUFamilyMac2] && ![D supportsFamily:MTLGPUFamilyApple3]) return @"unsupported: base vertex/instance";
            Vtx v[16];
            int n = primGeometry(prim, ps, v);
            int baseVertex = inst == 3 ? 3 : 0;
            Vtx vb[32];
            memset(vb, 0, sizeof vb);
            for (int i = 0; i < baseVertex; i++) vb[i] = (Vtx){-100, -100, 0, 0, 0, 1};  // never addressed
            memcpy(vb + baseVertex, v, sizeof(Vtx) * n);
            id<MTLBuffer> vbuf = buf(vb, sizeof(Vtx) * (n + baseVertex));
            PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
            NSString *err = nil;
            id<MTLRenderPipelineState> ps0 = mkpipe(&pd, &err);
            if (!ps0) return err;
            id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
            Uni u = uni(W, H);
            u.psize = ps;
            int instances = inst == 0 || inst == 3 ? 1 : 3;
            int baseInstance = inst == 2 ? 2 : 0;
            u.instx = 1; u.insty = 1;   // instance i drawn one pixel right and down (instance 0 in place)
            if (instances > 1) { u.tint[3] = 1; }
            id<MTLCommandBuffer> cb = [Q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
            [re setRenderPipelineState:ps0];
            [re setVertexBuffer:vbuf offset:0 atIndex:0];
            [re setVertexBytes:&u length:sizeof u atIndex:1];
            uint16_t i16[16];
            uint32_t i32[16];
            for (int i = 0; i < n; i++) { i16[i] = (uint16_t)(n - 1 - i); i32[i] = (uint32_t)(n - 1 - i); }
            if (prim == MTLPrimitiveTypeLine || prim == MTLPrimitiveTypeTriangle) {  // reversed list keeps the same primitives
              int k = prim == MTLPrimitiveTypeLine ? 2 : 3;
              for (int i = 0; i < n; i++) { int g = i / k, r = i % k; i16[i] = (uint16_t)(g * k + (k - 1 - r)); i32[i] = i16[i]; }
            } else if (prim != MTLPrimitiveTypePoint) {
              for (int i = 0; i < n; i++) { i16[i] = (uint16_t)i; i32[i] = (uint32_t)i; }
            }
            id<MTLBuffer> ib = (draw == 1 || (draw == 4 && 0)) ? buf(i16, sizeof i16) : buf(i32, sizeof i32);
            if (draw == 1) ib = buf(i16, sizeof i16);
            if (draw == 2 || draw == 4) ib = buf(i32, sizeof i32);
            switch (draw) {
              case 0:
                if (baseInstance) [re drawPrimitives:prim vertexStart:0 vertexCount:n instanceCount:instances baseInstance:baseInstance];
                else [re drawPrimitives:prim vertexStart:0 vertexCount:n instanceCount:instances];
                break;
              case 1: case 2:
                [re drawIndexedPrimitives:prim indexCount:n indexType:draw == 1 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:ib
                        indexBufferOffset:0 instanceCount:instances baseVertex:baseVertex baseInstance:baseInstance];
                break;
              case 3: {
                MTLDrawPrimitivesIndirectArguments a = {(uint32_t)n, (uint32_t)instances, 0, (uint32_t)baseInstance};
                id<MTLBuffer> ab = buf(NULL, 64);
                memcpy((uint8_t *)ab.contents + 16, &a, sizeof a);
                [re drawPrimitives:prim indirectBuffer:ab indirectBufferOffset:16];
                break;
              }
              case 4: {
                MTLDrawIndexedPrimitivesIndirectArguments a = {(uint32_t)n, (uint32_t)instances, 0, baseVertex, (uint32_t)baseInstance};
                id<MTLBuffer> ab = buf(&a, sizeof a);
                [re drawIndexedPrimitives:prim indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ab indirectBufferOffset:0];
                break;
              }
            }
            [re endEncoding];
            NSString *e = finish(cb);
            if (e) return e;
            BOOL lines = prim == MTLPrimitiveTypeLine || prim == MTLPrimitiveTypeLineStrip;
            gTol = tolF(0.006f, lines ? 4 * instances : 0);
            return readColor(t, 0, 0, NO);
          });
        }
  // point sizes and point_coord
  float sizes[] = {1, 2, 3, 4, 7, 16, 63};
  for (int i = 0; i < 7; i++) {
    float sz = sizes[i];
    for (int pc = 0; pc < 2; pc++) {
      BOOL coord = pc;
      add([NSString stringWithFormat:@"point.size%g.%@", sz, coord ? @"pointcoord" : @"color"], ^NSString * {
        const int W = 96, H = 96;
        PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
        if (coord) pd.fs = "fs_pointcoord";
        NSString *err = nil;
        id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
        if (!p) return err;
        id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
        BOOL odd = ((int)sz) % 2;
        float off = odd ? 0.5f : 0.0f;
        Vtx v[4] = {{20 + off, 20 + off, 1, 0.5f, 0, 1}, {60 + off, 24 + off, 0, 1, 0.5f, 1}, {30 + off, 70 + off, 0.5f, 0, 1, 1},
                    {(float)W - 0.5f * sz + off - 1, 48 + off, 1, 1, 1, 1}};
        Uni u = uni(W, H);
        u.psize = sz;
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
        [re setRenderPipelineState:p];
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        gTol = tolF(coord ? 0.02f : 0.006f, 0);
        return readColor(t, 0, 0, NO);
      });
    }
  }
  // points through the buffer-fetch vertex path and partially outside the target
  add(@"point.fetch.vertexid", ^NSString * {
    const int W = 32, H = 32;
    PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
    pd.vs = "vs_fetch";
    NSString *err = nil;
    id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
    if (!p) return err;
    float v[6][8] = {{4.5f, 4.5f, 0, 1, 1, 0, 0, 1}, {9.5f, 4.5f, 0, 1, 0, 1, 0, 1}, {14.5f, 20.5f, 0, 1, 0, 0, 1, 1},
                     {20.5f, 9.5f, 0, 1, 1, 1, 0, 1}, {25.5f, 25.5f, 0, 1, 1, 0, 1, 1}, {30.5f, 2.5f, 0, 1, 0, 1, 1, 1}};
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
    Uni u = uni(W, H);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
    [re setRenderPipelineState:p];
    [re setVertexBytes:v length:sizeof v atIndex:0];
    [re setVertexBytes:&u length:sizeof u atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:6];
    [re endEncoding];
    NSString *e = finish(cb);
    if (e) return e;
    gTol = tolF(0.006f, 0);
    return readColor(t, 0, 0, NO);
  });
}

// colour formats: clear, draw (gradient), blend
static void famFormats(void) {
  for (int fi = 0; fi < NFMTS; fi++) {
    const Fmt *F = &FMTS[fi];
    for (int mode = 0; mode < 3; mode++) {
      if (mode == 2 && F->isInt) continue;
      const char *mn[] = {"clear", "draw", "blend"};
      add([NSString stringWithFormat:@"fmt.%s.%s", F->name, mn[mode]], ^NSString * {
        const int W = 16, H = 16;
        id<MTLTexture> t = target(F->f, W, H);
        if (!t) return @"unsupported: texture";
        MTLClearColor cc = F->isInt ? (F->isSigned ? MTLClearColorMake(-3, 7, 12, 1) : MTLClearColorMake(3, 7, 12, 1))
                                    : (F->isSigned ? MTLClearColorMake(-0.5, 0.25, 0.75, 1) : MTLClearColorMake(0.25, 0.5, 0.75, 1));
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, cc)];
        if (mode > 0) {
          PipeDesc pd = pipeDefault(F->f);
          pd.fs = F->isInt ? (F->isSigned ? "fs_int" : "fs_uint") : "fs_color";
          if (mode == 2) {
            pd.blend = YES;
            pd.srcRGB = MTLBlendFactorSourceAlpha; pd.dstRGB = MTLBlendFactorOneMinusSourceAlpha;
            pd.srcA = MTLBlendFactorOne; pd.dstA = MTLBlendFactorOneMinusSourceAlpha;
          }
          NSString *err = nil;
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) { [re endEncoding]; return err; }
          Vtx v[6];
          quadGrad(v, 2, 2, 14, 12);
          Uni u = uni(W, H);
          [re setRenderPipelineState:p];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        gTol = tolF(F->isInt ? 0 : (mode == 2 ? F->tol * 2 : F->tol), 0);
        return readColor(t, 0, 0, NO);
      });
    }
  }
}

static void famBlend(void) {
  MTLBlendFactor facs[] = {MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
                           MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationColor,
                           MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorDestinationAlpha, MTLBlendFactorOneMinusDestinationAlpha,
                           MTLBlendFactorSourceAlphaSaturated, MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
                           MTLBlendFactorBlendAlpha, MTLBlendFactorOneMinusBlendAlpha};
  const char *fn[] = {"zero", "one", "src", "1msrc", "srca", "1msrca", "dst", "1mdst", "dsta", "1mdsta", "srcasat", "const", "1mconst", "consta", "1mconsta"};
  MTLBlendOperation ops[] = {MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract, MTLBlendOperationMin, MTLBlendOperationMax};
  const char *on[] = {"add", "sub", "revsub", "min", "max"};
  MTLPixelFormat fmts[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float};
  for (int f = 0; f < 2; f++)
    for (int o = 0; o < 5; o++)
      for (int s = 0; s < 15; s++)
        for (int d = 0; d < 15; d++) {
          // full factor product with add; a factor sweep (src varies, dst fixed / dst varies, src fixed) with the other ops
          if (o > 0 && !(d == 5 || s == 4)) continue;
          if (o >= 3 && !(s == 1 && d == 1)) continue;  // min/max ignore factors
          MTLPixelFormat pf = fmts[f];
          MTLBlendOperation op = ops[o];
          MTLBlendFactor sf = facs[s], df = facs[d];
          add([NSString stringWithFormat:@"blend.%s.%s.%s.%s", f ? "rgba16f" : "rgba8", on[o], fn[s], fn[d]], ^NSString * {
            const int W = 8, H = 8;
            id<MTLTexture> t = target(pf, W, H);
            PipeDesc pd = pipeDefault(pf);
            pd.blend = YES; pd.rgbOp = pd.aOp = op;
            pd.srcRGB = pd.srcA = sf; pd.dstRGB = pd.dstA = df;
            NSString *err = nil;
            id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
            if (!p) return err;
            Vtx v[6];
            quadGrad(v, 0, 0, 8, 8);
            Uni u = uni(W, H);
            id<MTLCommandBuffer> cb = [Q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0.3, 0.6, 0.2, 0.7))];
            [re setRenderPipelineState:p];
            [re setBlendColorRed:0.2f green:0.4f blue:0.8f alpha:0.5f];
            [re setVertexBytes:v length:sizeof v atIndex:0];
            [re setVertexBytes:&u length:sizeof u atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding];
            NSString *e = finish(cb);
            if (e) return e;
            gTol = tolF(pf == MTLPixelFormatRGBA8Unorm ? 0.008f : 0.003f, 0);
            return readColor(t, 0, 0, NO);
          });
        }
  // write masks and separate alpha
  MTLColorWriteMask masks[] = {MTLColorWriteMaskNone, MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue,
                               MTLColorWriteMaskAlpha, MTLColorWriteMaskRed | MTLColorWriteMaskBlue, MTLColorWriteMaskAll & ~MTLColorWriteMaskAlpha};
  for (int m = 0; m < 7; m++)
    for (int b = 0; b < 2; b++) {
      MTLColorWriteMask mask = masks[m];
      BOOL bl = b;
      add([NSString stringWithFormat:@"blend.mask.%d.%s", (int)mask, bl ? "blend" : "noblend"], ^NSString * {
        id<MTLTexture> t = target(MTLPixelFormatBGRA8Unorm, 8, 8);
        PipeDesc pd = pipeDefault(MTLPixelFormatBGRA8Unorm);
        pd.mask = mask;
        if (bl) { pd.blend = YES; pd.srcRGB = MTLBlendFactorSourceAlpha; pd.dstRGB = MTLBlendFactorOneMinusSourceAlpha; pd.srcA = MTLBlendFactorZero; pd.dstA = MTLBlendFactorOne; }
        NSString *err = nil;
        id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
        if (!p) return err;
        Vtx v[6];
        quadGrad(v, 0, 0, 8, 8);
        Uni u = uni(8, 8);
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0.3, 0.6, 0.2, 0.7))];
        [re setRenderPipelineState:p];
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        gTol = tolF(0.008f, 0);
        return readColor(t, 0, 0, NO);
      });
    }
}

// depth: format x compare x write; two overlapping quads after a 0.5 clear
static MTLCompareFunction CMPS[] = {MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
                                    MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways};
static const char *CMPN[] = {"never", "less", "equal", "lequal", "greater", "notequal", "gequal", "always"};

static void famDepth(void) {
  MTLPixelFormat dfs[] = {MTLPixelFormatDepth16Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatDepth32Float_Stencil8};
  const char *dn[] = {"d16", "d32f", "d32fs8"};
  for (int f = 0; f < 3; f++)
    for (int c = 0; c < 8; c++)
      for (int w = 0; w < 2; w++) {
        MTLPixelFormat df = dfs[f];
        MTLCompareFunction cmp = CMPS[c];
        BOOL write = w;
        add([NSString stringWithFormat:@"depth.%s.%s.%s", dn[f], CMPN[c], write ? "write" : "nowrite"], ^NSString * {
          const int W = 16, H = 16;
          id<MTLTexture> ct = target(MTLPixelFormatRGBA8Unorm, W, H);
          id<MTLTexture> dt = tex2d(df, W, H, 1, MTLTextureUsageRenderTarget, 1);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          pd.depth = df;
          if (df == MTLPixelFormatDepth32Float_Stencil8) pd.stencil = df;
          NSString *err = nil;
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
          dsd.depthCompareFunction = cmp;
          dsd.depthWriteEnabled = write;
          id<MTLDepthStencilState> ds = [D newDepthStencilStateWithDescriptor:dsd];
          MTLRenderPassDescriptor *rp = passColor(ct, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
          rp.depthAttachment.texture = dt;
          rp.depthAttachment.loadAction = MTLLoadActionClear;
          rp.depthAttachment.storeAction = MTLStoreActionStore;
          rp.depthAttachment.clearDepth = 0.5;
          if (df == MTLPixelFormatDepth32Float_Stencil8) {
            rp.stencilAttachment.texture = dt;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
          }
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:p];
          [re setDepthStencilState:ds];
          BOOL d16 = df == MTLPixelFormatDepth16Unorm;   // D16: values exact in 16-bit unorm, so equal compares are defined
          float zs[3] = {d16 ? 16384.0f / 65535.0f : 0.25f, d16 ? 49152.0f / 65535.0f : 0.75f, d16 ? 32768.0f / 65535.0f : 0.5f};
          rp.depthAttachment.clearDepth = d16 ? 32768.0 / 65535.0 : 0.5;
          float cols[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
          float rects[3][4] = {{0, 0, 10, 10}, {5, 5, 16, 16}, {3, 8, 13, 14}};
          for (int k = 0; k < 3; k++) {
            Vtx v[6];
            quad(v, rects[k][0], rects[k][1], rects[k][2], rects[k][3], cols[k][0], cols[k][1], cols[k][2], 1);
            Uni u = uni(W, H);
            u.z = zs[k];
            [re setVertexBytes:v length:sizeof v atIndex:0];
            [re setVertexBytes:&u length:sizeof u atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          }
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          gTol = tolF(df == MTLPixelFormatDepth16Unorm ? 0.0001f : 0.000001f, 0);
          if ((e = readColor(ct, 0, 0, NO))) return e;
          return readDepthStencil(dt, YES);
        });
      }
  // depth bias, clamp, viewport depth range, shader depth output
  const char *ex[] = {"bias", "clamp", "range", "fragdepth", "clipnear"};
  for (int x = 0; x < 5; x++) {
    int which = x;
    add([NSString stringWithFormat:@"depth.extra.%s", ex[x]], ^NSString * {
      const int W = 16, H = 16;
      id<MTLTexture> ct = target(MTLPixelFormatRGBA8Unorm, W, H);
      id<MTLTexture> dt = tex2d(MTLPixelFormatDepth32Float, W, H, 1, MTLTextureUsageRenderTarget, 1);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      pd.depth = MTLPixelFormatDepth32Float;
      if (which == 3) pd.fs = "fs_depthout";
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
      dsd.depthCompareFunction = MTLCompareFunctionAlways;
      dsd.depthWriteEnabled = YES;
      id<MTLDepthStencilState> ds = [D newDepthStencilStateWithDescriptor:dsd];
      MTLRenderPassDescriptor *rp = passColor(ct, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
      rp.depthAttachment.texture = dt;
      rp.depthAttachment.loadAction = MTLLoadActionClear;
      rp.depthAttachment.storeAction = MTLStoreActionStore;
      rp.depthAttachment.clearDepth = 1.0;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:p];
      [re setDepthStencilState:ds];
      Uni u = uni(W, H);
      u.z = which == 1 || which == 4 ? 1.5f : 0.4f;
      if (which == 0) [re setDepthBias:0.125f slopeScale:0 clamp:0];
      if (which == 1) [re setDepthClipMode:MTLDepthClipModeClamp];
      if (which == 2) [re setViewport:(MTLViewport){0, 0, W, H, 0.25, 0.75}];
      if (which == 4) u.z = -0.5f;
      Vtx v[6];
      quadGrad(v, 2, 2, 14, 14);
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      gTol = tolF(0.006f, 0);
      if ((e = readColor(ct, 0, 0, NO))) return e;
      return readDepthStencil(dt, YES);
    });
  }
}

static void famStencil(void) {
  MTLStencilOperation ops[] = {MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace, MTLStencilOperationIncrementClamp,
                               MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap,
                               MTLStencilOperationDecrementWrap};
  const char *on[] = {"keep", "zero", "replace", "incrclamp", "decrclamp", "invert", "incrwrap", "decrwrap"};
  MTLPixelFormat sfs[] = {MTLPixelFormatStencil8, MTLPixelFormatDepth32Float_Stencil8};
  for (int f = 0; f < 2; f++)
    for (int o = 0; o < 8; o++)
      for (int c = 0; c < 8; c++) {
        if (f == 1 && c != 7 && c != 2) continue;
        MTLPixelFormat sf = sfs[f];
        MTLStencilOperation op = ops[o];
        MTLCompareFunction cmp = CMPS[c];
        add([NSString stringWithFormat:@"stencil.%s.%s.%s", f ? "d32fs8" : "s8", on[o], CMPN[c]], ^NSString * {
          const int W = 16, H = 16;
          id<MTLTexture> ct = target(MTLPixelFormatRGBA8Unorm, W, H);
          id<MTLTexture> st = tex2d(sf, W, H, 1, MTLTextureUsageRenderTarget, 1);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          pd.stencil = sf;
          if (sf == MTLPixelFormatDepth32Float_Stencil8) pd.depth = sf;
          NSString *err = nil;
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          MTLStencilDescriptor *s = [MTLStencilDescriptor new];
          s.stencilCompareFunction = cmp;
          s.stencilFailureOperation = MTLStencilOperationKeep;
          s.depthFailureOperation = MTLStencilOperationKeep;
          s.depthStencilPassOperation = op;
          s.readMask = 0xff;
          s.writeMask = 0xff;
          MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
          dsd.frontFaceStencil = s;
          dsd.backFaceStencil = s;
          id<MTLDepthStencilState> ds = [D newDepthStencilStateWithDescriptor:dsd];
          MTLRenderPassDescriptor *rp = passColor(ct, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
          rp.stencilAttachment.texture = st;
          rp.stencilAttachment.loadAction = MTLLoadActionClear;
          rp.stencilAttachment.storeAction = MTLStoreActionStore;
          rp.stencilAttachment.clearStencil = 3;
          if (sf == MTLPixelFormatDepth32Float_Stencil8) {
            rp.depthAttachment.texture = st;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
          }
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:p];
          [re setDepthStencilState:ds];
          uint32_t refs[3] = {3, 5, 1};
          float rects[3][4] = {{0, 0, 10, 10}, {5, 5, 16, 16}, {3, 8, 13, 14}};
          for (int k = 0; k < 3; k++) {
            [re setStencilReferenceValue:refs[k]];
            Vtx v[6];
            quad(v, rects[k][0], rects[k][1], rects[k][2], rects[k][3], k == 0, k == 1, k == 2, 1);
            Uni u = uni(W, H);
            [re setVertexBytes:v length:sizeof v atIndex:0];
            [re setVertexBytes:&u length:sizeof u atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          }
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          gTol = tolF(0.006f, 0);
          if ((e = readColor(ct, 0, 0, NO))) return e;
          return readDepthStencil(st, NO);
        });
      }
  // masks and front/back difference
  for (int m = 0; m < 4; m++) {
    int which = m;
    add([NSString stringWithFormat:@"stencil.extra.%d", which], ^NSString * {
      const int W = 16, H = 16;
      id<MTLTexture> ct = target(MTLPixelFormatRGBA8Unorm, W, H);
      id<MTLTexture> st = tex2d(MTLPixelFormatStencil8, W, H, 1, MTLTextureUsageRenderTarget, 1);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      pd.stencil = MTLPixelFormatStencil8;
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      MTLStencilDescriptor *f = [MTLStencilDescriptor new], *b = [MTLStencilDescriptor new];
      f.stencilCompareFunction = MTLCompareFunctionAlways; f.depthStencilPassOperation = MTLStencilOperationReplace;
      b.stencilCompareFunction = MTLCompareFunctionAlways; b.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
      f.readMask = which == 1 ? 0x0f : 0xff; f.writeMask = which == 2 ? 0xf0 : 0xff;
      b.writeMask = which == 3 ? 0x01 : 0xff;
      MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
      dsd.frontFaceStencil = f;
      dsd.backFaceStencil = b;
      id<MTLDepthStencilState> ds = [D newDepthStencilStateWithDescriptor:dsd];
      MTLRenderPassDescriptor *rp = passColor(ct, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
      rp.stencilAttachment.texture = st;
      rp.stencilAttachment.loadAction = MTLLoadActionClear;
      rp.stencilAttachment.storeAction = MTLStoreActionStore;
      rp.stencilAttachment.clearStencil = 0x5a;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:p];
      [re setDepthStencilState:ds];
      [re setStencilFrontReferenceValue:0xc3 backReferenceValue:0x11];
      Vtx v[12];
      quad(v, 0, 0, 10, 10, 1, 0, 0, 1);
      quad(v + 6, 6, 6, 16, 16, 0, 1, 0, 1);
      Vtx t = v[7]; v[7] = v[8]; v[8] = t; t = v[10]; v[10] = v[11]; v[11] = t;  // second quad wound the other way
      Uni u = uni(W, H);
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      gTol = tolF(0.006f, 0);
      if ((e = readColor(ct, 0, 0, NO))) return e;
      return readDepthStencil(st, NO);
    });
  }
}

// rasteriser state: cull x winding x fill, scissor, viewport, clipping, discard, front facing
static void famRaster(void) {
  MTLCullMode culls[] = {MTLCullModeNone, MTLCullModeFront, MTLCullModeBack};
  const char *cn[] = {"none", "front", "back"};
  for (int c = 0; c < 3; c++)
    for (int w = 0; w < 2; w++)
      for (int f = 0; f < 2; f++) {
        MTLCullMode cull = culls[c];
        MTLWinding wind = w ? MTLWindingCounterClockwise : MTLWindingClockwise;
        MTLTriangleFillMode fill = f ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
        add([NSString stringWithFormat:@"raster.cull.%s.%s.%s", cn[c], w ? "ccw" : "cw", f ? "lines" : "fill"], ^NSString * {
          const int W = 32, H = 32;
          id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          pd.fs = "fs_frontface";
          NSString *err = nil;
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          Vtx v[6] = {{2, 2, 1, 0, 0, 1}, {14, 2, 1, 0, 0, 1}, {2, 26, 1, 0, 0, 1},       // clockwise on screen
                      {16, 4, 0, 1, 0, 1}, {16, 28, 0, 1, 0, 1}, {28, 10, 0, 1, 0, 1}};   // counter-clockwise on screen
          Uni u = uni(W, H);
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
          [re setRenderPipelineState:p];
          [re setCullMode:cull];
          [re setFrontFacingWinding:wind];
          [re setTriangleFillMode:fill];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          gTol = tolF(0.006f, f ? 12 : 0);
          return readColor(t, 0, 0, NO);
        });
      }
  int scis[][4] = {{0, 0, 32, 32}, {4, 6, 10, 12}, {31, 31, 1, 1}, {0, 0, 1, 32}, {8, 0, 16, 32}};
  for (int s = 0; s < 5; s++) {
    int x = scis[s][0], y = scis[s][1], w = scis[s][2], h = scis[s][3];
    add([NSString stringWithFormat:@"raster.scissor.%d_%d_%d_%d", x, y, w, h], ^NSString * {
      const int W = 32, H = 32;
      id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      Vtx v[6];
      quadGrad(v, 0, 0, 32, 32);
      Uni u = uni(W, H);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
      [re setRenderPipelineState:p];
      [re setScissorRect:(MTLScissorRect){(NSUInteger)x, (NSUInteger)y, (NSUInteger)w, (NSUInteger)h}];
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      gTol = tolF(0.006f, 0);
      return readColor(t, 0, 0, NO);
    });
  }
  double vps[][4] = {{0, 0, 32, 32}, {8, 8, 16, 16}, {16, 0, 16, 32}, {0, 16, 32, 16}, {4, 4, 8, 24}};
  for (int s = 0; s < 5; s++) {
    double x = vps[s][0], y = vps[s][1], w = vps[s][2], h = vps[s][3];
    add([NSString stringWithFormat:@"raster.viewport.%g_%g_%g_%g", x, y, w, h], ^NSString * {
      const int W = 32, H = 32;
      id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      Vtx v[6];
      quadGrad(v, 8, 8, 24, 24);  // maps to whole pixels for every viewport listed
      Uni u = uni(W, H);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
      [re setRenderPipelineState:p];
      [re setViewport:(MTLViewport){x, y, w, h, 0, 1}];
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      gTol = tolF(0.01f, 0);
      return readColor(t, 0, 0, NO);
    });
  }
  const char *xs[] = {"clipx", "discard", "bigtri", "manydraws"};
  for (int s = 0; s < 4; s++) {
    int which = s;
    add([NSString stringWithFormat:@"raster.%s", xs[s]], ^NSString * {
      const int W = 32, H = 32;
      id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, W, H);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      if (which == 1) pd.fs = "fs_discard";
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      Uni u = uni(W, H);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
      [re setRenderPipelineState:p];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      if (which == 3) {
        for (int k = 0; k < 64; k++) {  // many small draws in one pass (encoder chunking / state reuse)
          Vtx v[6];
          quad(v, (k % 8) * 4, (k / 8) * 4, (k % 8) * 4 + 3, (k / 8) * 4 + 3, k / 64.0f, 1 - k / 64.0f, (k % 3) / 2.0f, 1);
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
      } else {
        Vtx v[6];
        if (which == 0) { Vtx q[3] = {{-40, 4, 1, 0, 0, 1}, {20, 4, 0, 1, 0, 1}, {20, 124, 0, 0, 1, 1}}; memcpy(v, q, sizeof q); }  // slope 2, clipped
        else if (which == 2) { Vtx q[3] = {{-1000, -1000, 1, 0, 0, 1}, {3000, -1000, 0, 1, 0, 1}, {-1000, 3000, 0, 0, 1, 1}}; memcpy(v, q, sizeof q); }
        else quadGrad(v, 0, 0, 32, 32);
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 + (which == 1 ? 3 : 0)];
      }
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      gTol = tolF(0.01f, 0);
      return readColor(t, 0, 0, NO);
    });
  }
}

// multisample: count x primitive x resolve store, alpha to coverage, sample mask
static void famMsaa(void) {
  int counts[] = {2, 4, 8};
  const char *pr[] = {"tri", "line", "point4"};
  for (int c = 0; c < 3; c++)
    for (int p = 0; p < 3; p++)
      for (int v = 0; v < 4; v++) {
        int samples = counts[c], prim = p, variant = v;   // 0 resolve, 1 store+resolve, 2 alpha to coverage, 3 sample mask
        if ((variant >= 2) && prim != 0) continue;
        const char *vn[] = {"resolve", "storeresolve", "a2c", "samplemask"};
        add([NSString stringWithFormat:@"msaa.%dx.%s.%s", samples, pr[prim], vn[variant]], ^NSString * {
          const int W = 16, H = 16;
          if (![D supportsTextureSampleCount:samples]) return @"unsupported: sample count";
          id<MTLTexture> ms = tex2d(MTLPixelFormatRGBA8Unorm, W, H, samples, MTLTextureUsageRenderTarget, 1);
          id<MTLTexture> rt = target(MTLPixelFormatRGBA8Unorm, W, H);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          pd.samples = samples;
          if (variant == 2) pd.alphaToCoverage = YES;
          if (variant == 3) pd.fs = "fs_samplemask";
          NSString *err = nil;
          id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
          if (!ps) return err;
          MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
          rp.colorAttachments[0].texture = ms;
          rp.colorAttachments[0].resolveTexture = rt;
          rp.colorAttachments[0].loadAction = MTLLoadActionClear;
          rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
          rp.colorAttachments[0].storeAction = variant == 1 ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
          Uni u = uni(W, H);
          Vtx v[8];
          int n;
          MTLPrimitiveType pt;
          if (prim == 0) { Vtx q[3] = {{1, 1, 1, 0.5f, 0, variant == 2 ? 0.5f : 1}, {15, 8, 0, 1, 0, variant == 2 ? 0.5f : 1}, {4, 15, 0, 0, 1, variant == 2 ? 0.5f : 1}}; memcpy(v, q, sizeof q); n = 3; pt = MTLPrimitiveTypeTriangle; }
          else if (prim == 1) { Vtx q[2] = {{1, 2, 1, 1, 0, 1}, {15, 9, 1, 1, 0, 1}}; memcpy(v, q, sizeof q); n = 2; pt = MTLPrimitiveTypeLine; }
          else { Vtx q[2] = {{4, 4, 1, 0, 1, 1}, {10, 12, 0, 1, 1, 1}}; memcpy(v, q, sizeof q); n = 2; pt = MTLPrimitiveTypePoint; u.psize = 4; }
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:ps];
          [re setVertexBytes:v length:sizeof(Vtx) * n atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:pt vertexStart:0 vertexCount:n];
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          // edge pixels may differ by one sample's worth (sample positions); lines also by end points
          gTol = tolF(1.05f / samples + 0.01f, prim == 1 ? 6 : 0);
          return readColor(rt, 0, 0, NO);
        });
      }
}

// load/store sequences, and the tile/bin paths: odd and large targets (raw RGBA8 readback)
static void famLoadStore(void) {
  int sizes[][2] = {{32, 32}, {300, 200}, {1024, 768}, {2048, 64}};
  const char *seqs[] = {"clear", "clear-draw", "load-draw", "3pass", "clear-only-store", "draw-twice-load", "blit-then-load"};
  for (int s = 0; s < 4; s++)
    for (int q = 0; q < 7; q++) {
      int W = sizes[s][0], H = sizes[s][1], seq = q;
      add([NSString stringWithFormat:@"loadstore.%dx%d.%s", W, H, seqs[q]], ^NSString * {
        id<MTLTexture> t = tex2d(MTLPixelFormatRGBA8Unorm, W, H, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
        PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
        NSString *err = nil;
        id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
        if (!p) return err;
        Uni u = uni(W, H);
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        // initial content: a known pattern through a blit from a buffer (so "load" reads defined data)
        NSUInteger bpr = (NSUInteger)W * 4;
        id<MTLBuffer> init = [D newBufferWithLength:bpr * H options:MTLResourceStorageModeShared];
        uint8_t *ip = init.contents;
        for (int y = 0; y < H; y++)
          for (int x = 0; x < W; x++) {
            uint8_t *px = ip + y * bpr + x * 4;
            px[0] = (uint8_t)(x * 3); px[1] = (uint8_t)(y * 5); px[2] = (uint8_t)((x ^ y) & 0xff); px[3] = 255;
          }
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:init sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpr * H sourceSize:MTLSizeMake(W, H, 1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding];
        int passes = seq == 3 ? 3 : (seq == 5 ? 2 : 1);
        for (int k = 0; k < passes; k++) {
          MTLLoadAction la = (seq == 0 || seq == 1 || seq == 4 || (seq == 3 && k == 0)) ? MTLLoadActionClear : MTLLoadActionLoad;
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, la, MTLClearColorMake(0.2, 0.4, 0.6, 1))];
          if (seq != 0 && seq != 4) {
            [re setRenderPipelineState:p];
            Vtx v[6];
            float x0 = (float)(W / 8 * (k + 1)), y0 = (float)(H / 8 * (k + 1));
            quadGrad(v, x0, y0, x0 + W / 2, y0 + H / 2);
            [re setVertexBytes:v length:sizeof v atIndex:0];
            [re setVertexBytes:&u length:sizeof u atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          }
          [re endEncoding];
          if (seq == 6 && k == 0) {
            id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
            [b2 copyFromBuffer:init sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpr * (H / 2) sourceSize:MTLSizeMake(W / 2, H / 2, 1)
                     toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(W / 4, H / 4, 0)];
            [b2 endEncoding];
          }
        }
        NSString *e = finish(cb);
        if (e) return e;
        gTol = @"u8:2:0";
        return readColor(t, 0, 0, YES);
      });
    }
}

static const MTLPixelFormat MRTSETS[4][4] = {{MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, 0, 0},
                              {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float, MTLPixelFormatRG8Unorm},
                              {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatRGBA32Float, MTLPixelFormatR8Unorm},
                              {MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Float}};
static void famMrt(void) {
  for (int s = 0; s < 4; s++)
    for (int b = 0; b < 2; b++) {
      int set = s;
      BOOL blend = b;
      add([NSString stringWithFormat:@"mrt.set%d.%s", s, blend ? "blend" : "plain"], ^NSString * {
        const int W = 16, H = 16;
        int n = 0;
        while (n < 4 && MRTSETS[set][n]) n++;
        PipeDesc pd = pipeDefault(MRTSETS[set][0]);
        pd.fs = "fs_mrt4";
        pd.ncolor = n;
        for (int i = 0; i < n; i++) pd.color[i] = MRTSETS[set][i];
        if (blend) { pd.blend = YES; pd.srcRGB = MTLBlendFactorSourceAlpha; pd.dstRGB = MTLBlendFactorOneMinusSourceAlpha; pd.srcA = MTLBlendFactorOne; pd.dstA = MTLBlendFactorZero; }
        NSString *err = nil;
        id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
        if (!p) return err;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4];
        for (int i = 0; i < n; i++) {
          ts[i] = target(MRTSETS[set][i], W, H);
          rp.colorAttachments[i].texture = ts[i];
          rp.colorAttachments[i].loadAction = MTLLoadActionClear;
          rp.colorAttachments[i].storeAction = MTLStoreActionStore;
          rp.colorAttachments[i].clearColor = MTLClearColorMake(0.1 * i, 0.2, 0.3, 1);
        }
        Vtx v[6];
        quadGrad(v, 2, 2, 14, 14);
        Uni u = uni(W, H);
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:p];
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        gTol = tolF(0.008f, 0);
        for (int i = 0; i < n; i++)
          if ((e = readColor(ts[i], 0, 0, NO))) return e;
        return nil;
      });
    }
}

// vertex formats, strides, offsets, step functions
typedef struct { MTLVertexFormat f; const char *name; int size; int sh; } VF;  // sh: 0 float shader, 1 uint, 2 int
static void famVertexFormats(void) {
  VF vfs[] = {{MTLVertexFormatFloat, "float", 4, 0},           {MTLVertexFormatFloat2, "float2", 8, 0},
              {MTLVertexFormatFloat3, "float3", 12, 0},        {MTLVertexFormatFloat4, "float4", 16, 0},
              {MTLVertexFormatHalf, "half", 2, 0},             {MTLVertexFormatHalf2, "half2", 4, 0},
              {MTLVertexFormatHalf3, "half3", 6, 0},           {MTLVertexFormatHalf4, "half4", 8, 0},
              {MTLVertexFormatUCharNormalized, "ucharn", 1, 0}, {MTLVertexFormatUChar2Normalized, "uchar2n", 2, 0},
              {MTLVertexFormatUChar4Normalized, "uchar4n", 4, 0}, {MTLVertexFormatUChar4Normalized_BGRA, "uchar4n_bgra", 4, 0},
              {MTLVertexFormatCharNormalized, "charn", 1, 0},  {MTLVertexFormatChar4Normalized, "char4n", 4, 0},
              {MTLVertexFormatUShortNormalized, "ushortn", 2, 0}, {MTLVertexFormatUShort2Normalized, "ushort2n", 4, 0},
              {MTLVertexFormatUShort4Normalized, "ushort4n", 8, 0}, {MTLVertexFormatShort2Normalized, "short2n", 4, 0},
              {MTLVertexFormatShort4Normalized, "short4n", 8, 0}, {MTLVertexFormatUInt1010102Normalized, "u1010102n", 4, 0},
              {MTLVertexFormatInt1010102Normalized, "i1010102n", 4, 0}, {MTLVertexFormatFloatRG11B10, "rg11b10f", 4, 0},
              {MTLVertexFormatFloatRGB9E5, "rgb9e5f", 4, 0},
              {MTLVertexFormatUChar, "uchar", 1, 1},           {MTLVertexFormatUChar4, "uchar4", 4, 1},
              {MTLVertexFormatUShort2, "ushort2", 4, 1},       {MTLVertexFormatUInt, "uint", 4, 1},
              {MTLVertexFormatUInt4, "uint4", 16, 1},          {MTLVertexFormatChar4, "char4", 4, 2},
              {MTLVertexFormatShort, "short", 2, 2},           {MTLVertexFormatShort4, "short4", 8, 2},
              {MTLVertexFormatInt2, "int2", 8, 2},             {MTLVertexFormatInt4, "int4", 16, 2}};
  int nvf = sizeof vfs / sizeof vfs[0];
  const char *lay[] = {"packed", "stride64off4", "instance", "instancestep2", "constant"};
  for (int i = 0; i < nvf; i++)
    for (int l = 0; l < 5; l++) {
      if (l >= 1 && i % 3 && l != 2) continue;   // every format packed and per instance; a third of them in the other layouts
      VF vf = vfs[i];
      int layout = l;
      add([NSString stringWithFormat:@"vfmt.%s.%s", vf.name, lay[l]], ^NSString * {
        const int W = 32, H = 8;
        // 8 quads (one per attribute record); attribute data: a deterministic byte pattern, decoded by the GPU per the format
        int stride = layout == 1 ? 64 : ((vf.size + 3) & ~3);
        int off = layout == 1 ? 4 : 0;
        uint8_t abuf[8 * 64 + 64];
        for (int k = 0; k < (int)sizeof abuf; k++) abuf[k] = (uint8_t)((k * 37 + 11) & 0xff);
        if (vf.f == MTLVertexFormatFloat || vf.f == MTLVertexFormatFloat2 || vf.f == MTLVertexFormatFloat3 || vf.f == MTLVertexFormatFloat4) {
          for (int r = 0; r < 8; r++)
            for (int c = 0; c < 4; c++) { float fv = 0.1f * r + 0.2f * c; memcpy(abuf + r * stride + off + c * 4, &fv, 4); }
        }
        if (vf.f == MTLVertexFormatHalf || vf.f == MTLVertexFormatHalf2 || vf.f == MTLVertexFormatHalf3 || vf.f == MTLVertexFormatHalf4) {
          for (int r = 0; r < 8; r++)
            for (int c = 0; c < 4; c++) { __fp16 hv = (__fp16)(0.1f * r + 0.15f * c); memcpy(abuf + r * stride + off + c * 2, &hv, 2); }
        }
        if (vf.f == MTLVertexFormatUInt || vf.f == MTLVertexFormatUInt4 || vf.f == MTLVertexFormatInt2 || vf.f == MTLVertexFormatInt4) {
          for (int r = 0; r < 8; r++)
            for (int c = 0; c < 4; c++) { int32_t iv = (r * 97 + c * 31) % 1000 - (vf.sh == 2 ? 300 : 0); memcpy(abuf + r * stride + off + c * 4, &iv, 4); }
        }
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8;
        vd.attributes[2].format = vf.f; vd.attributes[2].offset = off; vd.attributes[2].bufferIndex = 2;
        vd.layouts[2].stride = stride;
        if (layout == 4) { vd.layouts[2].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[2].stepRate = 0; }
        else if (layout >= 2) { vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = layout == 3 ? 2 : 1; }
        PipeDesc pd = pipeDefault(MTLPixelFormatRGBA32Float);
        pd.vs = vf.sh == 0 ? "vs_attr_f" : vf.sh == 1 ? "vs_attr_u" : "vs_attr_i";
        pd.fs = "fs_flat";
        pd.vd = vd;
        NSString *err = nil;
        id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
        if (!p) return err;
        id<MTLTexture> t = target(MTLPixelFormatRGBA32Float, W, H);
        Uni u = uni(W, H);
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
        [re setRenderPipelineState:p];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re setVertexBytes:abuf length:sizeof abuf atIndex:2];
        if (layout >= 2) {
          // one quad drawn 8 times; instance i moves by setting a per-instance position? positions are per vertex: draw each instance
          // range separately so instance i lands at x = 4 i
          for (int k = 0; k < 8; k++) {
            float pos[6][2] = {{4.0f * k, 0}, {4.0f * k + 4, 0}, {4.0f * k, 8}, {4.0f * k + 4, 0}, {4.0f * k + 4, 8}, {4.0f * k, 8}};
            [re setVertexBytes:pos length:sizeof pos atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:k];
          }
        } else {
          // per-vertex data: 8 flat quads, the provoking (last? first) vertex is the same record for all six vertices of a quad,
          // so each quad's six vertices use six consecutive copies of the same record
          float pos[48][2];
          uint8_t rec[48 * 64 + 64];
          for (int k = 0; k < 8; k++) {
            float q[6][2] = {{4.0f * k, 0}, {4.0f * k + 4, 0}, {4.0f * k, 8}, {4.0f * k + 4, 0}, {4.0f * k + 4, 8}, {4.0f * k, 8}};
            for (int j = 0; j < 6; j++) {
              pos[k * 6 + j][0] = q[j][0]; pos[k * 6 + j][1] = q[j][1];
              memcpy(rec + (k * 6 + j) * stride, abuf + k * stride, stride);
            }
          }
          if (48 * stride > 4096) {
            id<MTLBuffer> rb = buf(rec, 48 * stride);
            [re setVertexBuffer:rb offset:0 atIndex:2];
          } else {
            [re setVertexBytes:rec length:48 * stride atIndex:2];
          }
          id<MTLBuffer> pb = buf(pos, sizeof pos);
          [re setVertexBuffer:pb offset:0 atIndex:0];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:48];
        }
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        gTol = tolF(0.004f, 0);
        return readColor(t, 0, 0, NO);
      });
    }
}

// index buffers: offsets, primitive restart in strips
static void famIndex(void) {
  for (int t = 0; t < 2; t++)
    for (int p = 0; p < 2; p++)
      for (int o = 0; o < 2; o++) {
        BOOL u32 = t, tri = p == 0;
        int offset = o ? (u32 ? 8 : 4) : 0;
        add([NSString stringWithFormat:@"index.%s.%s.restart.off%d", u32 ? "u32" : "u16", tri ? "tristrip" : "linestrip", offset], ^NSString * {
          const int W = 32, H = 32;
          id<MTLTexture> tx = target(MTLPixelFormatRGBA8Unorm, W, H);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          NSString *err = nil;
          id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
          if (!ps) return err;
          Vtx v[8] = {{2, 2, 1, 0, 0, 1}, {2, 12, 0, 1, 0, 1}, {12, 2, 0, 0, 1, 1}, {12, 12, 1, 1, 0, 1},
                      {16, 16, 0, 1, 1, 1}, {16, 30, 1, 0, 1, 1}, {30, 16, 1, 1, 1, 1}, {30, 30, 0.5f, 0.5f, 0.5f, 1}};
          if (!tri) { for (int k = 0; k < 8; k++) { v[k].y += 0.5f; } }
          uint32_t idx[16] = {0, 1, 2, 3, 0xffffffff, 4, 5, 6, 7};
          uint16_t i16[16] = {0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
          uint8_t ib[128];
          memset(ib, 0xcd, sizeof ib);
          if (u32) memcpy(ib + offset, idx, sizeof idx); else memcpy(ib + offset, i16, sizeof i16);
          id<MTLBuffer> ibuf = buf(ib, sizeof ib);
          Uni u = uni(W, H);
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(tx, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
          [re setRenderPipelineState:ps];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawIndexedPrimitives:tri ? MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeLineStrip indexCount:9
                          indexType:u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:offset];
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          gTol = tolF(0.006f, tri ? 0 : 8);
          return readColor(tx, 0, 0, NO);
        });
      }
}

// textures: upload a known 8x8 (mipmapped) image, sample it through the fragment stage
static id<MTLTexture> makeSourceTexture(MTLPixelFormat f, MTLTextureType type, int w, int h, int depthOrLayers, int mips, MTLTextureUsage usage, NSString **err) {
  const Fmt *F = fmtOf(f);
  if (!F) { *err = @"format"; return nil; }
  MTLTextureDescriptor *d = [MTLTextureDescriptor new];
  d.textureType = type;
  d.pixelFormat = f;
  d.width = w; d.height = h;
  d.depth = type == MTLTextureType3D ? depthOrLayers : 1;
  d.arrayLength = (type == MTLTextureType2DArray) ? depthOrLayers : 1;
  d.mipmapLevelCount = mips;
  d.usage = usage;
  d.storageMode = MTLStorageModePrivate;
  id<MTLTexture> t = [D newTextureWithDescriptor:d];
  if (!t) { *err = @"unsupported: texture"; return nil; }
  int faces = type == MTLTextureTypeCube ? 6 : 1;
  int slices = type == MTLTextureType2DArray ? depthOrLayers : faces;
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
  NSMutableArray *keep = [NSMutableArray array];
  for (int m = 0; m < mips; m++) {
    int mw = MAX(1, w >> m), mh = MAX(1, h >> m), md = type == MTLTextureType3D ? MAX(1, depthOrLayers >> m) : 1;
    NSUInteger bpr = (NSUInteger)mw * F->bpp, bpi = bpr * mh;
    for (int s = 0; s < slices; s++) {
      id<MTLBuffer> b = [D newBufferWithLength:bpi * md options:MTLResourceStorageModeShared];
      uint8_t *p = b.contents;
      for (NSUInteger k = 0; k < bpi * md; k++) p[k] = (uint8_t)((k * 29 + m * 53 + s * 71 + 7) & 0xff);
      if (F->k == K_F16) for (NSUInteger k = 0; k < bpi * md / 2; k++) { __fp16 hv = (__fp16)(((k * 7 + m * 3 + s) % 17) / 16.0f); memcpy(p + k * 2, &hv, 2); }
      if (F->k == K_F32) for (NSUInteger k = 0; k < bpi * md / 4; k++) { float fv = ((k * 7 + m * 3 + s) % 17) / 16.0f; memcpy(p + k * 4, &fv, 4); }
      if (F->k == K_RGB9E5 || F->k == K_RG11B10F) for (NSUInteger k = 0; k < bpi * md; k += 4) { uint32_t v = (uint32_t)(0x3c000000u | ((k * 2654435761u) & 0x3fffff)); if (F->k == K_RG11B10F) v = 0x3c0f03c0u ^ (uint32_t)((k * 2246822519u) & 0x003f03f); memcpy(p + k, &v, 4); }
      [keep addObject:b];
      [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:MTLSizeMake(mw, mh, md)
               toTexture:t destinationSlice:s destinationLevel:m destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
  }
  [be endEncoding];
  NSString *e = finish(cb);
  if (e) { *err = e; return nil; }
  return t;
}

typedef struct { float sw, sh, scx, scy, ox, oy, lod, layer, bias, cmpRef, p0, p1; } TUni;

static NSString *drawTextured(id<MTLTexture> src, id<MTLSamplerState> s, const char *fs, TUni tu, int W, int H) {
  PipeDesc pd = pipeDefault(MTLPixelFormatRGBA32Float);
  pd.fs = fs;
  NSString *err = nil;
  id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
  if (!p) return err;
  id<MTLTexture> t = target(MTLPixelFormatRGBA32Float, W, H);
  Vtx v[6];
  quad(v, 0, 0, W, H, 1, 1, 1, 1);
  Uni u = uni(W, H);
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
  [re setRenderPipelineState:p];
  [re setVertexBytes:v length:sizeof v atIndex:0];
  [re setVertexBytes:&u length:sizeof u atIndex:1];
  [re setFragmentTexture:src atIndex:0];
  if (s) [re setFragmentSamplerState:s atIndex:0];
  [re setFragmentBytes:&tu length:sizeof tu atIndex:0];
  [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
  [re endEncoding];
  NSString *e = finish(cb);
  if (e) return e;
  return readColor(t, 0, 0, NO);
}

static void famTextures(void) {
  MTLPixelFormat tf[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatR8Unorm,
                         MTLPixelFormatRG8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR16Float, MTLPixelFormatRGBA32Float,
                         MTLPixelFormatRGB10A2Unorm, MTLPixelFormatRG11B10Float, MTLPixelFormatRGB9E5Float, MTLPixelFormatRGBA8Snorm,
                         MTLPixelFormatRGBA16Unorm, MTLPixelFormatR8Snorm, MTLPixelFormatBGR10A2Unorm};
  int ntf = sizeof tf / sizeof tf[0];
  MTLSamplerAddressMode am[] = {MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
                                MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeMirrorClampToEdge};
  const char *an[] = {"clamp", "repeat", "mirror", "zero", "border", "mirrorclamp"};
  for (int f = 0; f < ntf; f++)
    for (int flt = 0; flt < 2; flt++)
      for (int a = 0; a < 6; a++) {
        if (f > 2 && a > 1) continue;   // all address modes on the first three formats
        MTLPixelFormat pf = tf[f];
        BOOL linear = flt;
        MTLSamplerAddressMode mode = am[a];
        const Fmt *F = fmtOf(pf);
        add([NSString stringWithFormat:@"tex.%s.%s.%s", F->name, linear ? "linear" : "nearest", an[a]], ^NSString * {
          if (pf == MTLPixelFormatRGBA32Float && linear && !D.supports32BitFloatFiltering) return @"unsupported: float32 filtering";
          NSString *err = nil;
          id<MTLTexture> src = makeSourceTexture(pf, MTLTextureType2D, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          if (!src) return err;
          MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
          sd.minFilter = sd.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
          sd.sAddressMode = sd.tAddressMode = mode;
          if (mode == MTLSamplerAddressModeClampToBorderColor) sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
          id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
          if (!s) return @"unsupported: sampler";
          TUni tu = {24, 24, 2.0f, 2.0f, -0.484375f, -0.484375f, 0, 0, 0, 0, 0, 0};   // uv -0.48..1.52 (every address mode); no texel edge hit
          gTol = tolF(linear ? 0.02f : F->tol + 0.001f, 0);
          return drawTextured(src, s, "fs_tex", tu, 24, 24);
        });
      }
  // mipmaps, arrays, cube, 3D, compare, read(), gather, bias
  const char *kinds[] = {"mip.level1", "mip.level2.linear", "mip.bias", "mip.trilinear", "array.layer2", "cube.face3", "cube.face0", "3d.slice", "compare.less",
                         "compare.greater", "read.level0", "read.level1", "readu", "readi", "gather", "depthread"};
  int nk = sizeof kinds / sizeof kinds[0];
  for (int k = 0; k < nk; k++) {
    int kind = k;
    add([NSString stringWithFormat:@"tex.%s", kinds[k]], ^NSString * {
      NSString *err = nil;
      MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
      sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
      TUni tu = {16, 16, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      const char *fs = "fs_tex";
      id<MTLTexture> src = nil;
      gTol = tolF(0.006f, 0);
      switch (kind) {
        case 0: case 1: case 2: case 3:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 16, 16, 1, 5, MTLTextureUsageShaderRead, &err);
          tu.lod = kind == 0 ? 1 : 2;
          if (kind == 1 || kind == 3) { sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; gTol = tolF(0.02f, 0); }
          if (kind == 3) { sd.mipFilter = MTLSamplerMipFilterLinear; tu.lod = 1.5f; }
          if (kind == 2) { fs = "fs_tex_bias"; sd.mipFilter = MTLSamplerMipFilterNearest; tu.bias = 2; }
          break;
        case 4:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2DArray, 8, 8, 4, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_array"; tu.layer = 2;
          break;
        case 5: case 6:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureTypeCube, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_cube"; tu.layer = kind == 5 ? 3 : 0;
          break;
        case 7:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType3D, 8, 8, 4, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_3d"; tu.layer = 0.625f;
          break;
        case 8: case 9: case 15: {
          // a depth texture rendered with a gradient, then compared / read
          id<MTLTexture> dt = tex2d(MTLPixelFormatDepth32Float, 16, 16, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          pd.fs = "fs_depthout"; pd.depth = MTLPixelFormatDepth32Float;
          id<MTLTexture> cdummy = target(MTLPixelFormatRGBA8Unorm, 16, 16);
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          MTLRenderPassDescriptor *rp = passColor(cdummy, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
          rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
          rp.depthAttachment.clearDepth = 1;
          MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
          dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:p];
          [re setDepthStencilState:[D newDepthStencilStateWithDescriptor:dsd]];
          Vtx v[6];
          quadGrad(v, 0, 0, 16, 16);
          Uni u = uni(16, 16);
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [re endEncoding];
          if ((err = finish(cb))) return err;
          src = dt;
          if (kind == 15) { fs = "fs_tex_depthread"; gTol = tolF(0.0001f, 0); break; }
          sd.compareFunction = kind == 8 ? MTLCompareFunctionLess : MTLCompareFunctionGreater;
          tu.cmpRef = 0.5f;
          fs = "fs_tex_cmp";
          gTol = tolF(0.01f, 2);   // texels at the reference may round either way
          break;
        }
        case 10: case 11:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 8, 8, 1, 2, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_read"; tu.lod = kind == 10 ? 0 : 1;
          break;
        case 12:
          src = makeSourceTexture(MTLPixelFormatRGBA8Uint, MTLTextureType2D, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_readu";
          break;
        case 13:
          src = makeSourceTexture(MTLPixelFormatRGBA8Sint, MTLTextureType2D, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_readi";
          break;
        case 14:
          src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          fs = "fs_tex_gather";
          break;
      }
      if (!src) return err;
      id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
      return drawTextured(src, s, fs, tu, 16, 16);
    });
  }
  // texture views: format reinterpretation and swizzles, read through sample / read / compute / render-to-view / blit
  MTLTextureSwizzleChannels sw[] = {MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha),
                                    MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha),
                                    MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne),
                                    MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne, MTLTextureSwizzleGreen)};
  const char *swn[] = {"rgba", "bgra", "rrr1", "0a1g"};
  const char *paths[] = {"sample", "read", "compute", "view-bgra-sample", "view-srgb-sample", "blit-from-view"};
  for (int s = 0; s < 4; s++)
    for (int p = 0; p < 6; p++) {
      if (p >= 3 && s > 0) continue;
      MTLTextureSwizzleChannels swz = sw[s];
      int path = p;
      add([NSString stringWithFormat:@"view.%s.%s", swn[s], paths[p]], ^NSString * {
        NSString *err = nil;
        id<MTLTexture> base = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 8, 8, 1, 1,
                                                MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, &err);
        if (!base) return err;
        id<MTLTexture> view;
        if (path == 3) view = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        else if (path == 4) view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        else if (path == 5) view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        else view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:swz];
        if (!view) return @"unsupported: view";
        gTol = tolF(0.006f, 0);
        if (path == 2) {
          id<MTLComputePipelineState> cp = cpipe("k_texsample", &err);
          if (!cp) return err;
          MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
          id<MTLBuffer> out = buf(NULL, 8 * 8 * 16);
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setTexture:view atIndex:0];
          [ce setSamplerState:[D newSamplerStateWithDescriptor:sd] atIndex:0];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferF32(out, 8 * 8 * 4);
          return nil;
        }
        if (path == 5) {
          id<MTLTexture> dst = target(MTLPixelFormatRGBA8Unorm, 8, 8);
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be copyFromTexture:view toTexture:dst];
          [be endEncoding];
          if ((err = finish(cb))) return err;
          return readColor(dst, 0, 0, NO);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        TUni tu = {16, 16, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
        return drawTextured(view, [D newSamplerStateWithDescriptor:sd], path == 1 ? "fs_tex_read" : "fs_tex", tu, 16, 16);
      });
    }
  // render into a view (format and swizzle-free), then read the base
  add(@"view.render-to-bgra-view", ^NSString * {
    id<MTLTexture> base = tex2d(MTLPixelFormatRGBA8Unorm, 16, 16, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1);
    id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    PipeDesc pd = pipeDefault(MTLPixelFormatBGRA8Unorm);
    NSString *err = nil;
    id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
    if (!p) return err;
    Vtx v[6];
    quadGrad(v, 2, 2, 14, 14);
    Uni u = uni(16, 16);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(view, MTLLoadActionClear, MTLClearColorMake(0.1, 0.5, 0.9, 1))];
    [re setRenderPipelineState:p];
    [re setVertexBytes:v length:sizeof v atIndex:0];
    [re setVertexBytes:&u length:sizeof u atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [re endEncoding];
    if ((err = finish(cb))) return err;
    gTol = tolF(0.006f, 0);
    return readColor(base, 0, 0, NO);
  });
}

static void famCompute(void) {
  int tgs[] = {1, 32, 64, 128, 256, 1024};
  int grids[] = {1, 100, 1000, 4097};
  for (int t = 0; t < 6; t++)
    for (int g = 0; g < 4; g++)
      for (int m = 0; m < 2; m++) {
        int tg = tgs[t], n = grids[g];
        BOOL nonuniform = m;
        add([NSString stringWithFormat:@"compute.index.tg%d.n%d.%s", tg, n, nonuniform ? "threads" : "groups"], ^NSString * {
          NSString *err = nil;
          id<MTLComputePipelineState> cp = cpipe("k_index", &err);
          if (!cp) return err;
          if ((NSUInteger)tg > cp.maxTotalThreadsPerThreadgroup) return @"unsupported: threadgroup size";
          if (nonuniform && ![D supportsFamily:MTLGPUFamilyApple4] && ![D supportsFamily:MTLGPUFamilyMac2]) return @"unsupported: nonuniform";
          int groups = (n + tg - 1) / tg;
          id<MTLBuffer> out = buf(NULL, (NSUInteger)groups * tg * 4 + 64);
          memset(out.contents, 0xff, out.length);
          uint32_t nn = (uint32_t)n;
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setBytes:&nn length:4 atIndex:1];
          if (nonuniform) [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
          else [ce dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0, 0);
          readBufferU32(out, (NSUInteger)groups * tg + 4);
          return nil;
        });
      }
  const char *ks[] = {"index2d", "atomic", "tgreduce64", "tgreduce256", "simd", "texwrite", "texwrite-uint", "texread", "bytes4", "bytes4096",
                      "offset", "math", "argbuf", "indirect", "multi-encoder", "rgba16f-texwrite"};
  int nks = sizeof ks / sizeof ks[0];
  for (int k = 0; k < nks; k++) {
    int kind = k;
    add([NSString stringWithFormat:@"compute.%s", ks[k]], ^NSString * {
      NSString *err = nil;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      gTol = tolF(0, 0);
      switch (kind) {
        case 0: {
          id<MTLComputePipelineState> cp = cpipe("k_index2d", &err);
          if (!cp) return err;
          id<MTLBuffer> out = buf(NULL, 37 * 19 * 4);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce dispatchThreads:MTLSizeMake(37, 19, 1) threadsPerThreadgroup:MTLSizeMake(8, 4, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 37 * 19);
          return nil;
        }
        case 1: {
          id<MTLComputePipelineState> cp = cpipe("k_atomic", &err);
          if (!cp) return err;
          uint32_t init[20] = {0};
          init[17] = 0xffffffff;
          id<MTLBuffer> c = buf(init, sizeof init);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:c offset:0 atIndex:0];
          [ce dispatchThreadgroups:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(c, 20);
          return nil;
        }
        case 2: case 3: {
          int tg = kind == 2 ? 64 : 256;
          id<MTLComputePipelineState> cp = cpipe("k_tgreduce", &err);
          if (!cp) return err;
          id<MTLBuffer> out = buf(NULL, 16 * 4);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setThreadgroupMemoryLength:tg * 4 atIndex:0];
          [ce dispatchThreadgroups:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 16);
          return nil;
        }
        case 4: {
          id<MTLComputePipelineState> cp = cpipe("k_simd", &err);
          if (!cp) return err;
          id<MTLBuffer> out = buf(NULL, 1024 * 4);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 1024);
          return nil;
        }
        case 5: case 6: case 15: {
          MTLPixelFormat pf = kind == 6 ? MTLPixelFormatRGBA32Uint : kind == 15 ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
          id<MTLComputePipelineState> cp = cpipe(kind == 6 ? "k_texwriteu" : "k_texwrite", &err);
          if (!cp) return err;
          id<MTLTexture> t = tex2d(pf, 33, 17, 1, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setTexture:t atIndex:0];
          [ce dispatchThreads:MTLSizeMake(33, 17, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.006f, 0);
          return readColor(t, 0, 0, NO);
        }
        case 7: {
          id<MTLComputePipelineState> cp = cpipe("k_texread", &err);
          if (!cp) return err;
          id<MTLTexture> src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 8, 8, 1, 1, MTLTextureUsageShaderRead, &err);
          if (!src) return err;
          id<MTLBuffer> out = buf(NULL, 64 * 16);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setTexture:src atIndex:0];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.006f, 0);
          readBufferF32(out, 64 * 4);
          return nil;
        }
        case 8: case 9: {
          uint32_t n = kind == 8 ? 1 : 1024;
          id<MTLComputePipelineState> cp = cpipe("k_bytes", &err);
          if (!cp) return err;
          uint32_t in[1024];
          for (uint32_t i = 0; i < n; i++) in[i] = i * 7 + 3;
          id<MTLBuffer> out = buf(NULL, n * 4);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setBytes:in length:n * 4 atIndex:1];
          [ce setBytes:&n length:4 atIndex:2];
          [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN(n, 64), 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, n);
          return nil;
        }
        case 10: {
          id<MTLComputePipelineState> cp = cpipe("k_offset", &err);
          if (!cp) return err;
          uint32_t in[512];
          for (int i = 0; i < 512; i++) in[i] = (uint32_t)i;
          id<MTLBuffer> ib = buf(in, sizeof in), out = buf(NULL, 4096);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:256 atIndex:0];
          [ce setBuffer:ib offset:12 atIndex:1];
          [ce dispatchThreads:MTLSizeMake(100, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          [ce setBufferOffset:1024 atIndex:0];
          [ce setBufferOffset:400 atIndex:1];
          [ce dispatchThreads:MTLSizeMake(50, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 1024);
          return nil;
        }
        case 11: {
          id<MTLComputePipelineState> cp = cpipe("k_math", &err);
          if (!cp) return err;
          id<MTLBuffer> out = buf(NULL, 64 * 8 * 4);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.002f, 0);   // fast-math transcendental precision differs between GPUs
          readBufferF32(out, 64 * 8);
          return nil;
        }
        case 12: {
          id<MTLFunction> fn = [L newFunctionWithName:@"k_argbuf"];
          id<MTLComputePipelineState> cp = cpipe("k_argbuf", &err);
          if (!cp || !fn) return err ?: @"function missing";
          id<MTLArgumentEncoder> ae = [fn newArgumentEncoderWithBufferIndex:0];
          if (!ae) return @"argument encoder nil";
          id<MTLBuffer> ab = buf(NULL, ae.encodedLength);
          uint32_t in[64];
          for (int i = 0; i < 64; i++) in[i] = (uint32_t)(i * 5);
          id<MTLBuffer> ib = buf(in, sizeof in), out = buf(NULL, 256);
          id<MTLTexture> tex = makeSourceTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 4, 1, 1, 1, MTLTextureUsageShaderRead, &err);
          if (!tex) return err;
          [ae setArgumentBuffer:ab offset:0];
          [ae setBuffer:out offset:0 atIndex:0];
          [ae setBuffer:ib offset:0 atIndex:1];
          [ae setTexture:tex atIndex:2];
          *(uint32_t *)[ae constantDataAtIndex:3] = 60;
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:ab offset:0 atIndex:0];
          [ce useResource:out usage:MTLResourceUsageWrite];
          [ce useResource:ib usage:MTLResourceUsageRead];
          [ce useResource:tex usage:MTLResourceUsageRead];
          [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 64);
          return nil;
        }
        case 13: {
          id<MTLComputePipelineState> cp = cpipe("k_index", &err);
          if (!cp) return err;
          uint32_t args[3] = {5, 1, 1}, nn = 300;
          id<MTLBuffer> ab = buf(NULL, 64), out = buf(NULL, 5 * 64 * 4);
          memcpy((uint8_t *)ab.contents + 16, args, sizeof args);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:cp];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setBytes:&nn length:4 atIndex:1];
          [ce dispatchThreadgroupsWithIndirectBuffer:ab indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 5 * 64);
          return nil;
        }
        case 14: {
          // dependent passes: compute writes, blit copies, compute reads the copy (hazard tracking between encoders)
          id<MTLComputePipelineState> c1 = cpipe("k_index", &err), c2 = c1 ? cpipe("k_offset", &err) : nil;
          if (!c2) return err;
          uint32_t nn = 256;
          id<MTLBuffer> a = [D newBufferWithLength:1024 options:MTLResourceStorageModePrivate];
          id<MTLBuffer> b = [D newBufferWithLength:1024 options:MTLResourceStorageModePrivate];
          id<MTLBuffer> out = buf(NULL, 1024);
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:c1];
          [ce setBuffer:a offset:0 atIndex:0];
          [ce setBytes:&nn length:4 atIndex:1];
          [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:1024];
          [be endEncoding];
          ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:c2];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setBuffer:b offset:0 atIndex:1];
          [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(out, 256);
          return nil;
        }
      }
      return @"unknown kind";
    });
  }
}

static void famBlit(void) {
  const char *ks[] = {"copybuffer.aligned", "copybuffer.offsets", "fillbuffer", "fillbuffer.partial", "buf2tex.padded", "tex2buf.region",
                      "tex2tex.full", "tex2tex.region", "tex2tex.mip", "tex2tex.slice", "mipmaps.rgba8", "mipmaps.rgba16f", "mipmaps.srgb",
                      "replace-getbytes", "copy-compressed-bc1", "copy-astc", "fill-texture-clear", "shared-texture"};
  int nk = sizeof ks / sizeof ks[0];
  for (int k = 0; k < nk; k++) {
    int kind = k;
    add([NSString stringWithFormat:@"blit.%s", ks[k]], ^NSString * {
      NSString *err = nil;
      gTol = tolF(0, 0);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      uint32_t pat[1024];
      for (int i = 0; i < 1024; i++) pat[i] = (uint32_t)(i * 2654435761u);
      switch (kind) {
        case 0: case 1: {
          id<MTLBuffer> a = buf(pat, sizeof pat), b = buf(NULL, sizeof pat);
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          if (kind == 0) [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:sizeof pat];
          else { [be copyFromBuffer:a sourceOffset:4 toBuffer:b destinationOffset:100 size:1000]; [be copyFromBuffer:a sourceOffset:2048 toBuffer:b destinationOffset:3000 size:12]; }
          [be endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(b, 1024);
          return nil;
        }
        case 2: case 3: {
          id<MTLBuffer> b = buf(pat, sizeof pat);
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be fillBuffer:b range:kind == 2 ? NSMakeRange(0, sizeof pat) : NSMakeRange(12, 1000) value:0x5c];
          if (kind == 3) [be fillBuffer:b range:NSMakeRange(2000, 4) value:0xa1];
          [be endEncoding];
          if ((err = finish(cb))) return err;
          readBufferU32(b, 1024);
          return nil;
        }
        case 4: case 5: {
          id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 13, 9);
          id<MTLBuffer> src = buf(NULL, 256 * 9);
          for (int i = 0; i < 256 * 9; i++) ((uint8_t *)src.contents)[i] = (uint8_t)(i * 13 + 1);
          id<MTLBuffer> dst = buf(NULL, 64 * 16);
          memset(dst.contents, 0x33, 64 * 16);
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:256 * 9 sourceSize:MTLSizeMake(13, 9, 1)
                   toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
          if (kind == 5)
            [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 2, 0) sourceSize:MTLSizeMake(5, 4, 1)
                       toBuffer:dst destinationOffset:64 destinationBytesPerRow:64 destinationBytesPerImage:64 * 4];
          [be endEncoding];
          if ((err = finish(cb))) return err;
          if (kind == 5) { readBufferU32(dst, 64 * 4); return nil; }
          gTol = tolF(0, 0);
          return readColor(t, 0, 0, NO);
        }
        case 6: case 7: case 8: case 9: {
          id<MTLTexture> src = makeSourceTexture(MTLPixelFormatRGBA8Unorm, kind == 9 ? MTLTextureType2DArray : MTLTextureType2D, 16, 16,
                                                 kind == 9 ? 3 : 1, kind == 8 ? 3 : 1, MTLTextureUsageShaderRead, &err);
          if (!src) return err;
          MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:kind == 8];
          d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
          d.storageMode = MTLStorageModePrivate;
          id<MTLTexture> dst = [D newTextureWithDescriptor:d];
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          if (kind == 6) [be copyFromTexture:src toTexture:dst];
          else if (kind == 7) {
            [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 3, 0) sourceSize:MTLSizeMake(7, 5, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(9, 10, 0)];
          } else if (kind == 8) {
            [be copyFromTexture:src sourceSlice:0 sourceLevel:2 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(2, 2, 0)];
          } else {
            [be copyFromTexture:src sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
          }
          [be endEncoding];
          if ((err = finish(cb))) return err;
          if (kind == 8) return readColor(dst, 1, 0, NO);
          return readColor(dst, 0, 0, NO);
        }
        case 10: case 11: case 12: {
          MTLPixelFormat pf = kind == 10 ? MTLPixelFormatRGBA8Unorm : kind == 11 ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm_sRGB;
          id<MTLTexture> t = makeSourceTexture(pf, MTLTextureType2D, 32, 16, 1, 6, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, &err);
          if (!t) return err;
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be generateMipmapsForTexture:t];
          [be endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.012f, 0);   // box filters round differently
          for (int m = 1; m < 6; m++) if ((err = readColor(t, m, 0, NO))) return err;
          return nil;
        }
        case 13: {
          MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
          d.storageMode = MTLStorageModeShared;
          d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
          id<MTLTexture> t = [D newTextureWithDescriptor:d];
          if (!t) return @"unsupported: shared texture";
          [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pat bytesPerRow:64];
          uint32_t back[256];
          memset(back, 0, sizeof back);
          [t getBytes:back bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
          id<MTLBuffer> b = buf(back, sizeof back);
          readBufferU32(b, 256);
          return nil;
        }
        case 14: case 15: {
          MTLPixelFormat pf = kind == 14 ? MTLPixelFormatBC1_RGBA : MTLPixelFormatASTC_4x4_LDR;
          if (kind == 14 && !D.supportsBCTextureCompression) return @"unsupported: BC";
          if (kind == 15 && ![D supportsFamily:MTLGPUFamilyApple2]) return @"unsupported: ASTC";
          MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:16 height:16 mipmapped:NO];
          d.storageMode = MTLStorageModePrivate;
          d.usage = MTLTextureUsageShaderRead;
          id<MTLTexture> t = [D newTextureWithDescriptor:d];
          if (!t) return @"unsupported: texture";
          int bpb = kind == 14 ? 8 : 16;
          id<MTLBuffer> src = buf(NULL, 16 * bpb);
          uint8_t *sp = src.contents;
          for (int i = 0; i < 16 * bpb; i++) sp[i] = (uint8_t)(i * 31 + 5);
          if (kind == 15) for (int blk = 0; blk < 16; blk++) {  // void-extent ASTC blocks: a constant colour per block, well defined
            uint8_t *b = sp + blk * 16;
            uint8_t ve[8] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
            memcpy(b, ve, 8);
            uint16_t c[4] = {(uint16_t)(blk * 4000), (uint16_t)(65535 - blk * 3000), 0x8000, 0xffff};
            memcpy(b + 8, c, 8);
          }
          id<MTLTexture> out = target(MTLPixelFormatRGBA8Unorm, 16, 16);
          id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
          [be copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:4 * bpb sourceBytesPerImage:16 * bpb sourceSize:MTLSizeMake(16, 16, 1)
                   toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
          [be endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.02f, 0);
          // decode through sampling (nearest) into RGBA8
          TUni tu = {16, 16, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
          (void)out;
          return drawTextured(t, [D newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], "fs_tex", tu, 16, 16);
        }
        case 16: {
          id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
          MTLRenderPassDescriptor *rp = passColor(t, MTLLoadActionClear, MTLClearColorMake(0.25, 0.5, 0.75, 1.0));
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re endEncoding];
          if ((err = finish(cb))) return err;
          gTol = tolF(0.006f, 0);
          return readColor(t, 0, 0, NO);
        }
        case 17: {
          // a shared-storage render target (CPU reads the pixels directly after the GPU wrote them)
          MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
          d.storageMode = MTLStorageModeShared;
          d.usage = MTLTextureUsageRenderTarget;
          id<MTLTexture> t = [D newTextureWithDescriptor:d];
          if (!t) return @"unsupported: shared render target";
          PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          Vtx v[6];
          quadGrad(v, 1, 1, 15, 15);
          Uni u = uni(16, 16);
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
          [re setRenderPipelineState:p];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [re endEncoding];
          if ((err = finish(cb))) return err;
          uint8_t px[16 * 16 * 4];
          [t getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
          for (int i = 0; i < 256; i++) { float o[4] = {px[i * 4] / 255.0f, px[i * 4 + 1] / 255.0f, px[i * 4 + 2] / 255.0f, px[i * 4 + 3] / 255.0f}; [gRaw appendBytes:o length:16]; }
          gW += 256; gH = 1;
          gTol = tolF(0.006f, 0);
          return nil;
        }
      }
      return @"unknown kind";
    });
  }
}

static void famQueries(void) {
  for (int m = 0; m < 2; m++) {
    BOOL counting = m;
    add([NSString stringWithFormat:@"query.occlusion.%s", counting ? "counting" : "boolean"], ^NSString * {
      if (counting && ![D supportsFamily:MTLGPUFamilyMac2] && ![D supportsFamily:MTLGPUFamilyApple3]) return @"unsupported: counting";
      id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
      id<MTLBuffer> vis = buf(NULL, 64);
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      NSString *err = nil;
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) return err;
      MTLRenderPassDescriptor *rp = passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1));
      rp.visibilityResultBuffer = vis;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:p];
      Uni u = uni(16, 16);
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      float rects[3][4] = {{0, 0, 4, 4}, {2, 2, 12, 7}, {20, 20, 30, 30}};
      for (int k = 0; k < 3; k++) {
        Vtx v[6];
        quad(v, rects[k][0], rects[k][1], rects[k][2], rects[k][3], 1, 1, 1, 1);
        [re setVisibilityResultMode:counting ? MTLVisibilityResultModeCounting : MTLVisibilityResultModeBoolean offset:k * 8];
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      }
      [re setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
      [re endEncoding];
      if ((err = finish(cb))) return err;
      const uint64_t *r = vis.contents;
      for (int k = 0; k < 3; k++) {
        float o[4] = {(float)(counting ? r[k] : (r[k] != 0)), 0, 0, 1};
        [gRaw appendBytes:o length:16];
      }
      gW += 3; gH = 1;
      gTol = tolF(0, 0);
      return nil;
    });
  }
  add(@"sync.sharedevent.chain", ^NSString * {
    // command buffer B waits on an event A signals; B reads what A wrote
    NSString *err = nil;
    id<MTLComputePipelineState> c1 = cpipe("k_index", &err), c2 = c1 ? cpipe("k_offset", &err) : nil;
    if (!c2) return err;
    id<MTLSharedEvent> ev = [D newSharedEvent];
    id<MTLBuffer> a = buf(NULL, 1024), out = buf(NULL, 1024);
    uint32_t nn = 256;
    id<MTLCommandBuffer> cbB = [Q commandBuffer];
    [cbB encodeWaitForEvent:ev value:1];
    id<MTLComputeCommandEncoder> ce = [cbB computeCommandEncoder];
    [ce setComputePipelineState:c2];
    [ce setBuffer:out offset:0 atIndex:0];
    [ce setBuffer:a offset:0 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    id<MTLCommandQueue> q2 = [D newCommandQueue];
    id<MTLCommandBuffer> cbA = [q2 commandBuffer];
    ce = [cbA computeCommandEncoder];
    [ce setComputePipelineState:c1];
    [ce setBuffer:a offset:0 atIndex:0];
    [ce setBytes:&nn length:4 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    [cbA encodeSignalEvent:ev value:1];
    [cbB commit];
    usleep(20000);
    [cbA commit];
    [cbA waitUntilCompleted];
    [cbB waitUntilCompleted];
    if (cbA.status != MTLCommandBufferStatusCompleted || cbB.status != MTLCommandBufferStatusCompleted)
      return [NSString stringWithFormat:@"status %ld/%ld", (long)cbA.status, (long)cbB.status];
    readBufferU32(out, 256);
    gTol = tolF(0, 0);
    return nil;
  });
  add(@"sync.cpu-signal", ^NSString * {
    NSString *err = nil;
    id<MTLComputePipelineState> c1 = cpipe("k_index", &err);
    if (!c1) return err;
    id<MTLSharedEvent> ev = [D newSharedEvent];
    id<MTLBuffer> out = buf(NULL, 1024);
    uint32_t nn = 256;
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    [cb encodeWaitForEvent:ev value:7];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:c1];
    [ce setBuffer:out offset:0 atIndex:0];
    [ce setBytes:&nn length:4 atIndex:1];
    [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    [cb commit];
    usleep(30000);
    ev.signaledValue = 7;
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return @"status";
    readBufferU32(out, 256);
    gTol = tolF(0, 0);
    return nil;
  });
}

static void famIcb(void) {
  add(@"icb.render.draws", ^NSString * {
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = MTLIndirectCommandTypeDraw;
    d.inheritPipelineState = YES;
    d.inheritBuffers = NO;
    d.maxVertexBufferBindCount = 2;
    d.maxFragmentBufferBindCount = 0;
    id<MTLIndirectCommandBuffer> icb = [D newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:0];
    if (!icb) return @"unsupported: ICB";
    PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
    pd.icb = YES;
    NSString *err = nil;
    id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
    if (!p) return err;
    Uni u = uni(16, 16);
    id<MTLBuffer> ub = buf(&u, sizeof u);
    id<MTLBuffer> vbs[4];
    for (int k = 0; k < 4; k++) {
      Vtx v[6];
      quad(v, k * 4, k * 3, k * 4 + 4, k * 3 + 5, k == 0, k == 1, k == 2, 1);
      vbs[k] = buf(v, sizeof v);
      id<MTLIndirectRenderCommand> c = [icb indirectRenderCommandAtIndex:k];
      [c setVertexBuffer:vbs[k] offset:0 atIndex:0];
      [c setVertexBuffer:ub offset:0 atIndex:1];
      [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];
    }
    id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 16, 16);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
    [re setRenderPipelineState:p];
    for (int k = 0; k < 4; k++) [re useResource:vbs[k] usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
    [re useResource:ub usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
    [re executeCommandsInBuffer:icb withRange:NSMakeRange(0, 4)];
    [re endEncoding];
    if ((err = finish(cb))) return err;
    gTol = tolF(0.006f, 0);
    return readColor(t, 0, 0, NO);
  });
  add(@"icb.compute.dispatch", ^NSString * {
    NSString *err = nil;
    id<MTLFunction> fn = [L newFunctionWithName:@"k_index"];
    MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
    cpd.computeFunction = fn;
    cpd.supportIndirectCommandBuffers = YES;
    NSError *ne = nil;
    id<MTLComputePipelineState> cp = [D newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&ne];
    if (!cp) return [NSString stringWithFormat:@"compute pipeline: %@", ne.localizedDescription];
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
    d.inheritPipelineState = NO;
    d.inheritBuffers = NO;
    d.maxKernelBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> icb = [D newIndirectCommandBufferWithDescriptor:d maxCommandCount:2 options:0];
    if (!icb) return @"unsupported: compute ICB";
    id<MTLBuffer> out = buf(NULL, 4096);
    uint32_t nn = 512;
    id<MTLBuffer> nb = buf(&nn, 4);
    for (int k = 0; k < 2; k++) {
      id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:k];
      [c setComputePipelineState:cp];
      [c setKernelBuffer:out offset:k * 2048 atIndex:0];
      [c setKernelBuffer:nb offset:0 atIndex:1];
      [c concurrentDispatchThreads:MTLSizeMake(256 + k * 100, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce useResource:out usage:MTLResourceUsageWrite];
    [ce useResource:nb usage:MTLResourceUsageRead];
    [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
    [ce endEncoding];
    if ((err = finish(cb))) return err;
    readBufferU32(out, 1024);
    gTol = tolF(0, 0);
    return nil;
  });
}

// ---------------------------------------------------------------------------------------------------------------------------

// ---- attach: render into ONE subresource (mip level, array slice, cube face, 3D depth plane) of a texture whose every
// subresource holds a known pattern, then read back EVERY subresource. A write that lands on the wrong level, slice or plane,
// or with the wrong pitch (the attachment address class the host bundle checks only as PM4 fields), shows anywhere in the file.
static void famAttach(void) {
  MTLPixelFormat af[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float, MTLPixelFormatRGB10A2Unorm};
  MTLTextureType tt[] = {MTLTextureType2D, MTLTextureType2DArray, MTLTextureTypeCube, MTLTextureType3D};
  const char *tn[] = {"2d", "array", "cube", "3d"};
  // (level, slice or plane) render targets per type
  static const int T2D[][2] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}};
  static const int TARR[][2] = {{0, 0}, {0, 3}, {1, 2}, {2, 1}};
  static const int TCUBE[][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {0, 4}, {0, 5}, {1, 3}, {2, 5}};
  static const int T3D[][2] = {{0, 0}, {0, 5}, {1, 3}, {2, 1}};
  for (int f = 0; f < 4; f++)
    for (int ty = 0; ty < 4; ty++) {
      const int (*tg)[2] = ty == 0 ? T2D : ty == 1 ? TARR : ty == 2 ? TCUBE : T3D;
      int ntg = ty == 2 ? 8 : 4;
      for (int i = 0; i < ntg; i++) {
        MTLPixelFormat pf = af[f];
        MTLTextureType type = tt[ty];
        int level = tg[i][0], sl = tg[i][1];
        const Fmt *F = fmtOf(pf);
        add([NSString stringWithFormat:@"attach.%s.%s.l%d.s%d", F->name, tn[ty], level, sl], ^NSString * {
          int W = type == MTLTextureType3D ? 16 : 32, layers = type == MTLTextureType2DArray ? 4 : type == MTLTextureType3D ? 8 : 1;
          int mips = 4;
          NSString *err = nil;
          id<MTLTexture> t = makeSourceTexture(pf, type, W, W, layers, mips, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, &err);
          if (!t) return err;
          PipeDesc pd = pipeDefault(pf);
          id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
          if (!p) return err;
          int w = MAX(1, W >> level);
          MTLRenderPassDescriptor *rp = passColor(t, MTLLoadActionLoad, MTLClearColorMake(0, 0, 0, 0));
          rp.colorAttachments[0].level = level;
          if (type == MTLTextureType3D) rp.colorAttachments[0].depthPlane = sl; else rp.colorAttachments[0].slice = sl;
          Vtx v[6];
          quadGrad(v, w / 4, w / 4, w - w / 4, w - w / 4);
          Uni u = uni(w, w);
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
          [re setRenderPipelineState:p];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [re endEncoding];
          NSString *e = finish(cb);
          if (e) return e;
          gTol = tolF(F->tol + 0.004f, 0);
          int slices = type == MTLTextureTypeCube ? 6 : type == MTLTextureType2DArray ? layers : 1;
          for (int m = 0; m < mips; m++) {
            int planes = type == MTLTextureType3D ? MAX(1, layers >> m) : 1;
            for (int s2 = 0; s2 < slices; s2++)
              for (int z = 0; z < planes; z++)
                if ((e = readColorZ(t, m, s2, z, NO))) return e;
          }
          return nil;
        });
      }
    }
}

// ---- iosurf: textures over IOSurfaces (what Core Animation, video and the window server share): one-plane BGRA (aligned and
// odd width), RGBA half float, and the two planes of a 420v (luma R8, chroma RG8 at half size). Each is rendered by the GPU and
// read back both by a blit and by the CPU through the surface's own row pitch, or filled by the CPU and sampled by the GPU.
static IOSurfaceRef mkSurface(int w, int h, uint32_t fourcc, int bpe, BOOL biplanar) {
  NSMutableDictionary *d = [NSMutableDictionary dictionary];
  d[(id)kIOSurfaceWidth] = @(w);
  d[(id)kIOSurfaceHeight] = @(h);
  d[(id)kIOSurfacePixelFormat] = @(fourcc);
  if (!biplanar) {
    size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)w * bpe);
    d[(id)kIOSurfaceBytesPerElement] = @(bpe);
    d[(id)kIOSurfaceBytesPerRow] = @(bpr);
    d[(id)kIOSurfaceAllocSize] = @(IOSurfaceAlignProperty(kIOSurfaceAllocSize, bpr * h));
  } else {
    size_t bpr0 = IOSurfaceAlignProperty(kIOSurfacePlaneBytesPerRow, (size_t)w), bpr1 = IOSurfaceAlignProperty(kIOSurfacePlaneBytesPerRow, (size_t)w);
    size_t sz0 = IOSurfaceAlignProperty(kIOSurfacePlaneSize, bpr0 * h), sz1 = IOSurfaceAlignProperty(kIOSurfacePlaneSize, bpr1 * (h / 2));
    d[(id)kIOSurfacePlaneInfo] = @[
      @{(id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h), (id)kIOSurfacePlaneBytesPerElement: @1,
        (id)kIOSurfacePlaneBytesPerRow: @(bpr0), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(sz0)},
      @{(id)kIOSurfacePlaneWidth: @(w / 2), (id)kIOSurfacePlaneHeight: @(h / 2), (id)kIOSurfacePlaneBytesPerElement: @2,
        (id)kIOSurfacePlaneBytesPerRow: @(bpr1), (id)kIOSurfacePlaneOffset: @(sz0), (id)kIOSurfacePlaneSize: @(sz1)}];
    d[(id)kIOSurfaceAllocSize] = @(IOSurfaceAlignProperty(kIOSurfaceAllocSize, sz0 + sz1));
  }
  return IOSurfaceCreate((__bridge CFDictionaryRef)d);
}

static id<MTLTexture> surfTex(IOSurfaceRef s, int plane, MTLPixelFormat f) {
  int w = (int)IOSurfaceGetWidthOfPlane(s, plane), h = (int)IOSurfaceGetHeightOfPlane(s, plane);
  if (!IOSurfaceGetPlaneCount(s)) { w = (int)IOSurfaceGetWidth(s); h = (int)IOSurfaceGetHeight(s); }
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  d.storageMode = MTLStorageModeShared;
  return [D newTextureWithDescriptor:d iosurface:s plane:plane];
}

// CPU view of a plane: rows of w pixels at the surface's own pitch, decoded like the GPU readback
static void readSurfaceCPU(IOSurfaceRef s, int plane, const Fmt *F) {
  BOOL planar = IOSurfaceGetPlaneCount(s) > 0;
  int w = (int)(planar ? IOSurfaceGetWidthOfPlane(s, plane) : IOSurfaceGetWidth(s));
  int h = (int)(planar ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s));
  size_t bpr = planar ? IOSurfaceGetBytesPerRowOfPlane(s, plane) : IOSurfaceGetBytesPerRow(s);
  IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
  const uint8_t *base = planar ? IOSurfaceGetBaseAddressOfPlane(s, plane) : IOSurfaceGetBaseAddress(s);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      float o[4];
      decodePx(F, base + (size_t)y * bpr + (size_t)x * F->bpp, o);
      [gRaw appendBytes:o length:sizeof o];
    }
  IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
  gW += w * h;
  gH = 1;
}

static void fillSurfaceCPU(IOSurfaceRef s, int plane, int bpp, int seed) {
  BOOL planar = IOSurfaceGetPlaneCount(s) > 0;
  int w = (int)(planar ? IOSurfaceGetWidthOfPlane(s, plane) : IOSurfaceGetWidth(s));
  int h = (int)(planar ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s));
  size_t bpr = planar ? IOSurfaceGetBytesPerRowOfPlane(s, plane) : IOSurfaceGetBytesPerRow(s);
  IOSurfaceLock(s, 0, NULL);
  uint8_t *base = planar ? IOSurfaceGetBaseAddressOfPlane(s, plane) : IOSurfaceGetBaseAddress(s);
  for (int y = 0; y < h; y++)
    for (size_t k = 0; k < (size_t)w * bpp; k++) base[(size_t)y * bpr + k] = (uint8_t)((k * 29 + y * 53 + seed * 71 + 7) & 0xff);
  IOSurfaceUnlock(s, 0, NULL);
}

static void famIOSurface(void) {
  typedef struct { const char *name; uint32_t fourcc; MTLPixelFormat f; int bpe; int w, h; } SurfKind;
  static const SurfKind K[] = {{"bgra", 'BGRA', MTLPixelFormatBGRA8Unorm, 4, 64, 48}, {"bgra.odd", 'BGRA', MTLPixelFormatBGRA8Unorm, 4, 37, 21},
                               {"rgbahalf", 'RGhA', MTLPixelFormatRGBA16Float, 8, 40, 24}};
  for (int k = 0; k < 3; k++) {
    SurfKind sk = K[k];
    add([NSString stringWithFormat:@"iosurf.%s.render", sk.name], ^NSString * {
      IOSurfaceRef s = mkSurface(sk.w, sk.h, sk.fourcc, sk.bpe, NO);
      if (!s) return @"unsupported: IOSurfaceCreate";
      id<MTLTexture> t = surfTex(s, 0, sk.f);
      if (!t) { CFRelease(s); return @"texture over the IOSurface failed"; }
      NSString *err = nil;
      PipeDesc pd = pipeDefault(sk.f);
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) { CFRelease(s); return err; }
      int x1 = sk.w & ~1, y1 = sk.h & ~1;   // quad on even corners inside the odd-sized surface
      Vtx v[6];
      quadGrad(v, 2, 2, x1 - 2, y1 - 2);
      Uni u = uni(sk.w, sk.h);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0.25, 0.5, 0.75, 1))];
      [re setRenderPipelineState:p];
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      NSString *e = finish(cb);
      if (!e) e = readColor(t, 0, 0, NO);
      if (!e) readSurfaceCPU(s, 0, fmtOf(sk.f));
      gTol = tolF(fmtOf(sk.f)->tol + 0.004f, 0);
      CFRelease(s);
      return e;
    });
    add([NSString stringWithFormat:@"iosurf.%s.sample", sk.name], ^NSString * {
      IOSurfaceRef s = mkSurface(sk.w, sk.h, sk.fourcc, sk.bpe, NO);
      if (!s) return @"unsupported: IOSurfaceCreate";
      if (sk.f == MTLPixelFormatRGBA16Float) {   // finite halves only
        IOSurfaceLock(s, 0, NULL);
        uint8_t *b = IOSurfaceGetBaseAddress(s);
        size_t bpr = IOSurfaceGetBytesPerRow(s);
        for (int y = 0; y < sk.h; y++)
          for (int x = 0; x < sk.w * 4; x++) { __fp16 hv = (__fp16)(((x * 7 + y * 3) % 17) / 16.0f); memcpy(b + y * bpr + x * 2, &hv, 2); }
        IOSurfaceUnlock(s, 0, NULL);
      } else {
        fillSurfaceCPU(s, 0, sk.bpe, k);
      }
      id<MTLTexture> t = surfTex(s, 0, sk.f);
      if (!t) { CFRelease(s); return @"texture over the IOSurface failed"; }
      MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
      sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
      TUni tu = {(float)sk.w, (float)sk.h, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};   // one target pixel per texel, centres on centres
      gTol = tolF(fmtOf(sk.f)->tol + 0.001f, 0);
      NSString *e = drawTextured(t, [D newSamplerStateWithDescriptor:sd], "fs_tex", tu, sk.w, sk.h);
      CFRelease(s);
      return e;
    });
  }
  // the two planes of a 420v surface: luma R8 (w x h), chroma RG8 (w/2 x h/2), one allocation with the planes' own pitches
  add(@"iosurf.420v.render", ^NSString * {
    IOSurfaceRef s = mkSurface(64, 32, '420v', 1, YES);
    if (!s) return @"unsupported: IOSurfaceCreate 420v";
    NSString *err = nil, *e = nil;
    for (int pl = 0; pl < 2 && !e; pl++) {
      MTLPixelFormat f = pl ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm;
      id<MTLTexture> t = surfTex(s, pl, f);
      if (!t) { e = @"texture over the IOSurface plane failed"; break; }
      PipeDesc pd = pipeDefault(f);
      id<MTLRenderPipelineState> p = mkpipe(&pd, &err);
      if (!p) { e = err; break; }
      int w = (int)t.width, h = (int)t.height;
      Vtx v[6];
      quadGrad(v, 2, 2, w - 2, h - 2);
      Uni u = uni(w, h);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0.25, 0.5, 0, 1))];
      [re setRenderPipelineState:p];
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      if ((e = finish(cb))) break;
      if ((e = readColor(t, 0, 0, NO))) break;
      readSurfaceCPU(s, pl, fmtOf(f));
    }
    gTol = tolF(0.01f, 0);
    CFRelease(s);
    return e;
  });
  add(@"iosurf.420v.sample", ^NSString * {
    IOSurfaceRef s = mkSurface(64, 32, '420v', 1, YES);
    if (!s) return @"unsupported: IOSurfaceCreate 420v";
    fillSurfaceCPU(s, 0, 1, 1);
    fillSurfaceCPU(s, 1, 2, 2);
    NSString *e = nil;
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
    id<MTLSamplerState> smp = [D newSamplerStateWithDescriptor:sd];
    for (int pl = 0; pl < 2 && !e; pl++) {
      id<MTLTexture> t = surfTex(s, pl, pl ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm);
      if (!t) { e = @"texture over the IOSurface plane failed"; break; }
      TUni tu = {(float)t.width, (float)t.height, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      e = drawTextured(t, smp, "fs_tex", tu, (int)t.width, (int)t.height);
    }
    gTol = tolF(0.007f, 0);
    CFRelease(s);
    return e;
  });
}

#include "capnative.inc"

static uint64_t fnv(const void *p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  const uint8_t *b = p;
  for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
  return h;
}

static void build(void) {
  gIds = [NSMutableArray array];
  gFns = [NSMutableDictionary dictionary];
  famPrimitives();
  famFormats();
  famBlend();
  famDepth();
  famStencil();
  famRaster();
  famMsaa();
  famLoadStore();
  famMrt();
  famVertexFormats();
  famIndex();
  famTextures();
  famCompute();
  famBlit();
  famQueries();
  famIcb();
  famAttach();
  famIOSurface();
  famCapNative();
  famCapFamily();
}

static void openDevice(NSString *dir) {
  D = MTLCreateSystemDefaultDevice();
  if (!D) { printf("@@FATAL no Metal device\n"); exit(3); }
  Q = [D newCommandQueue];
  NSString *src = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:@"shaders.metal"] encoding:NSUTF8StringEncoding error:nil];
  if (!src) { printf("@@FATAL shaders.metal not found next to the program\n"); exit(3); }
  NSError *e = nil;
  MTLCompileOptions *o = [MTLCompileOptions new];
  L = [D newLibraryWithSource:src options:o error:&e];
  if (!L) gLibError = e.localizedDescription ?: @"nil";
  fprintf(stderr, "mtlmatrix: device \"%s\" library %s\n", D.name.UTF8String, L ? "ok" : gLibError.UTF8String);
}

int main(int argc, char **argv) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    NSString *exe = [[NSString stringWithUTF8String:argv[0]] stringByResolvingSymlinksInPath];
    NSString *dir = [exe stringByDeletingLastPathComponent];
    build();
    if (argc >= 2 && !strcmp(argv[1], "--list")) {
      for (NSString *i in gIds) printf("@@LIST %s\n", i.UTF8String);
      return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "--info")) {
      openDevice(dir);
      printf("name=%s lowPower=%d headless=%d unified=%d bc=%d f32filter=%d baseVertexInstance=%d argbufTier=%ld maxTG=%lu\n",
             D.name.UTF8String, D.lowPower, D.headless, D.hasUnifiedMemory, D.supportsBCTextureCompression, D.supports32BitFloatFiltering,
             [D supportsFamily:MTLGPUFamilyMac2] || [D supportsFamily:MTLGPUFamilyApple3], (long)D.argumentBuffersSupport, (unsigned long)D.maxThreadsPerThreadgroup.width);
      MTLGPUFamily fams[] = {MTLGPUFamilyApple2, MTLGPUFamilyApple4, MTLGPUFamilyApple6, MTLGPUFamilyApple7, MTLGPUFamilyApple8,
                             MTLGPUFamilyApple9, MTLGPUFamilyMac2, MTLGPUFamilyCommon3, MTLGPUFamilyMetal3};
      const char *fn[] = {"Apple2", "Apple4", "Apple6", "Apple7", "Apple8", "Apple9", "Mac2", "Common3", "Metal3"};
      for (int i = 0; i < 9; i++) printf("family %s=%d\n", fn[i], [D supportsFamily:fams[i]]);
      for (int s = 1; s <= 8; s *= 2) printf("samplecount %d=%d\n", s, [D supportsTextureSampleCount:s]);
      return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "--run")) {
      openDevice(dir);
      NSString *list = [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil];
      NSString *out = @(argv[3]);
      [[NSFileManager defaultManager] createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:nil];
      int n = 0;
      for (NSString *line in [list componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString *cid = [line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (!cid.length) continue;
        printf("@@CASE %s\n", cid.UTF8String);
        CaseFn fn = gFns[cid];
        if (!fn) { printf("@@RESULT %s status=error ms=0 msg=unknown-case\n", cid.UTF8String); continue; }
        @autoreleasepool {
          gRaw = [NSMutableData data];
          gW = gH = 0;
          gTol = @"f32:0:0";
          uint64_t t0 = mach_absolute_time();
          NSString *msg = nil;
          @try {
            msg = fn();
          } @catch (NSException *ex) {
            msg = [NSString stringWithFormat:@"exception %@: %@", ex.name, ex.reason];
          }
          mach_timebase_info_data_t tb;
          mach_timebase_info(&tb);
          double ms = (mach_absolute_time() - t0) * (double)tb.numer / tb.denom / 1e6;
          NSString *status = !msg ? @"ok" : [msg hasPrefix:@"unsupported"] ? @"unsupported" : @"error";
          NSString *raw = [NSString stringWithFormat:@"c%05d.raw", n++];
          if (!msg && gRaw.length) [gRaw writeToFile:[out stringByAppendingPathComponent:raw] atomically:NO];
          NSString *m = [[msg ?: @"" stringByReplacingOccurrencesOfString:@"\n" withString:@" "] stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
          printf("@@RESULT %s status=%s ms=%.1f w=%d h=%d tol=%s raw=%s hash=%016llx msg=%s\n", cid.UTF8String, status.UTF8String, ms, gW,
                 gH ? gH : 1, gTol.UTF8String, (!msg && gRaw.length) ? raw.UTF8String : "", (unsigned long long)fnv(gRaw.bytes, gRaw.length),
                 m.UTF8String);
        }
      }
      return 0;
    }
    fprintf(stderr, "usage: mtlmatrix --list | --info | --run CASEFILE OUTDIR\n");
    return 64;
  }
}
