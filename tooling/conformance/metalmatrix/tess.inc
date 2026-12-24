// SPDX-License-Identifier: GPL-2.0-or-later
// tess: tessellation (feat-tessellation-1224), one family of the metalmatrix probe. It uses mtlmatrix.m's helpers and
// loads tess.metallib from the program's directory (xcrun metal -std=metal3.0 tess.metal -o tess.metallib). mtlmatrix.m
// includes it after famIOSurface and calls famTess() from build():
//
//   #include "tess.inc"
//   famTess();
//
// The Apple GPU's readback is the reference (tess-reference.txt). What makes the images comparable between two tessellators:
// a colour that is linear in the domain point does not show how the patch is cut into triangles; the grid cases count how
// often a pixel is covered and must read 1 everywhere, whatever the levels (nearly, where the levels are broken); the mark
// cases list the domain points themselves.
//   tess.{tri,quad}.<mode>        one patch with uneven edge factors in every partition mode: the domain point as a colour
//   tess.mark.{tri,quad}.<mode>.* the set of domain points, for whole and for broken factors, clamped and scaled
//   tess.disc.<mode>              the outline of a disc: each edge's own subdivision
//   tess.grid.{tri,quad}.<mode>   8 x 8 cells with one random factor per shared edge, displaced: no crack, no overlap
//   tess.cull                     edge factors 0, negative, NaN and infinite; inside factors 0 and negative
//   tess.step.<function>          the factor step functions with an instance stride, instances and a base instance
//   tess.start, .patchindex, .indexed16, .indexed32, .indexedpatchindex   the direct draws and their offsets
//   tess.indirect, .indirectindexed   the same images through MTLDrawPatchIndirectArguments
//   tess.ids                      [[patch_id]], [[instance_id]], [[base_instance]]
//   tess.primitiveid              the fragment function's [[primitive_id]] behind a patch index buffer
//   tess.winding.*                front faces and culling for both output windings and both front-facing windings
//   tess.msaa, tess.depth, tess.amplify
//   tess.compute                  the factors come from a compute encoder of the same command buffer
//   tess.anim                     120 frames of 1024 patches with moving levels up to 64, a command buffer each: the last
//                                 frame's coverage, and the frames that completed. It stops at the first frame that fails or
//                                 takes longer than 0.5 s, long before a GPU hang limit, and says which one.

static id<MTLLibrary> tessLibrary(NSString **err) {
  static id<MTLLibrary> lib;
  if (lib) return lib;
  NSString *exe = [NSProcessInfo.processInfo.arguments[0] stringByResolvingSymlinksInPath];
  NSError *e = nil;
  lib = [D newLibraryWithURL:[NSURL fileURLWithPath:[exe.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"tess.metallib"]] error:&e];
  if (!lib) *err = [NSString stringWithFormat:@"tess.metallib: %@", e.localizedDescription];
  return lib;
}

typedef struct { float w, h, bend; uint32_t patches; } TessUni;
typedef struct { float x, y, col[4]; } TessPoint;           // 24 bytes
typedef struct { uint16_t edge[3], inside; } TessTriF;
typedef struct { uint16_t edge[4], inside[2]; } TessQuadF;
static const char *TESS_MODES[] = {"pow2", "integer", "fractodd", "fracteven"};
static const char *TESS_STEPS[] = {"constant", "perpatch", "perinstance", "perpatchandinstance"};
static const MTLTessellationPartitionMode TESS_MODE_ENUM[] = {MTLTessellationPartitionModePow2, MTLTessellationPartitionModeInteger,
  MTLTessellationPartitionModeFractionalOdd, MTLTessellationPartitionModeFractionalEven};

static uint16_t f2h(float f) {   // exact for the factors used here; NaN and infinity as such
  if (isnan(f)) return 0x7e00;
  __fp16 h = (__fp16)f;
  uint16_t u;
  memcpy(&u, &h, 2);
  return u;
}

typedef struct {
  const char *vs, *fs;
  int mode, step, max, samples;
  BOOL scale, blend, depth, ccw, indexed32, indexed;
  int amplify;
  MTLPixelFormat format;
} TessPipe;
static TessPipe tessPipe(const char *vs) {
  TessPipe p = {.vs = vs, .fs = "tess_fs", .max = 64, .samples = 1, .step = 1, .amplify = 1, .format = MTLPixelFormatRGBA16Float};
  return p;
}
static id<MTLRenderPipelineState> tessMake(const TessPipe *p, NSString **err) {
  id<MTLLibrary> lib = tessLibrary(err);
  if (!lib) return nil;
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [lib newFunctionWithName:@(p->vs)];
  d.fragmentFunction = [lib newFunctionWithName:@(p->fs)];
  if (!d.vertexFunction || !d.fragmentFunction) { *err = @"function missing"; return nil; }
  if (!strstr(p->vs, "_mark")) {
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat2;
    v.attributes[1].format = MTLVertexFormatFloat4; v.attributes[1].offset = 8;
    v.attributes[2].format = MTLVertexFormatFloat4; v.attributes[2].bufferIndex = 1;
    v.attributes[3].format = MTLVertexFormatFloat2; v.attributes[3].bufferIndex = 2;
    v.layouts[0].stride = sizeof(TessPoint); v.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    v.layouts[1].stride = 16; v.layouts[1].stepFunction = MTLVertexStepFunctionPerPatch;
    v.layouts[2].stride = 8; v.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
    d.vertexDescriptor = v;
  }
  d.maxTessellationFactor = p->max;
  d.tessellationPartitionMode = TESS_MODE_ENUM[p->mode];
  d.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)p->step;
  d.tessellationFactorScaleEnabled = p->scale;
  d.tessellationOutputWindingOrder = p->ccw ? MTLWindingCounterClockwise : MTLWindingClockwise;
  d.tessellationControlPointIndexType = !p->indexed ? MTLTessellationControlPointIndexTypeNone
    : p->indexed32 ? MTLTessellationControlPointIndexTypeUInt32 : MTLTessellationControlPointIndexTypeUInt16;
  d.rasterSampleCount = p->samples;
  if (p->depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
  if (p->amplify > 1) d.maxVertexAmplificationCount = p->amplify;
  MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
  c.pixelFormat = p->format;
  if (p->blend) {
    c.blendingEnabled = YES;
    c.sourceRGBBlendFactor = c.destinationRGBBlendFactor = c.sourceAlphaBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOne;
  }
  NSError *e = nil;
  id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:d error:&e];
  if (!ps) *err = [NSString stringWithFormat:@"pipeline: %@", e.localizedDescription ?: @"nil"];
  return ps;
}

// The bindings of one draw case. `draw` gets the encoder with everything bound but the factors.
typedef void (^TessDraw)(id<MTLRenderCommandEncoder>);
static NSString *tessRender(const TessPipe *p, int W, int H, float bendPx, int perRow, id<MTLBuffer> points, id<MTLBuffer> tints,
                            id<MTLBuffer> shifts, void (^before)(id<MTLCommandBuffer>), TessDraw draw, id<MTLTexture> *out) {
  NSString *err = nil;
  id<MTLRenderPipelineState> ps = tessMake(p, &err);
  if (!ps) return err;
  id<MTLTexture> rt = target(p->format, W, H);
  id<MTLTexture> ms = p->samples > 1 ? tex2d(p->format, W, H, p->samples, MTLTextureUsageRenderTarget, 1) : nil;
  MTLRenderPassDescriptor *rp = passColor(ms ?: rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0));
  if (ms) {
    rp.colorAttachments[0].resolveTexture = rt;
    rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
  }
  if (p->depth) {
    rp.depthAttachment.texture = tex2d(MTLPixelFormatDepth32Float, W, H, p->samples, MTLTextureUsageRenderTarget, 1);
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.clearDepth = 1;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
  }
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  if (before) before(cb);
  id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
  [en setRenderPipelineState:ps];
  if (p->depth) {
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    [en setDepthStencilState:[D newDepthStencilStateWithDescriptor:dd]];
  }
  const float ones[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, zeros[32] = {0};
  const TessUni u = {W, H, bendPx, (uint32_t)perRow};
  if (points) [en setVertexBuffer:points offset:0 atIndex:0];
  [en setVertexBuffer:tints ?: buf(ones, sizeof ones) offset:0 atIndex:1];
  [en setVertexBuffer:shifts ?: buf(zeros, sizeof zeros) offset:0 atIndex:2];
  [en setVertexBytes:&u length:sizeof u atIndex:4];
  draw(en);
  [en endEncoding];
  NSString *e = finish(cb);
  if (out) *out = rt;
  return e ?: readColor(rt, 0, 0, NO);
}

static TessPoint tp(float x, float y, float r) { TessPoint p = {x, y, {r, 0, 0, 1}}; return p; }

// The set of domain points of one patch (tess_*_mark), as a bitmap in readBufferU32 form.
static NSString *tessMark(BOOL quads, int mode, int max, float scale, const float *f) {
  TessPipe p = tessPipe(quads ? "tess_quad_mark" : "tess_tri_mark");
  p.fs = "tess_fs_one"; p.mode = mode; p.max = max; p.scale = scale != 1;
  uint16_t h[6];
  for (int i = 0; i < (quads ? 6 : 4); i++) h[i] = f2h(f[i]);
  id<MTLBuffer> factors = buf(h, sizeof h), marks = buf(NULL, 241 * 241 * 4);
  gRaw.length = 0;
  NSString *e = tessRender(&p, 16, 16, 0, 0, nil, nil, nil, nil, ^(id<MTLRenderCommandEncoder> en) {
    [en setVertexBuffer:marks offset:0 atIndex:5];
    [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
    if (scale != 1) [en setTessellationFactorScale:scale];
    [en drawPatches:quads ? 4 : 3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
  }, NULL);
  if (e) return e;
  gRaw.length = 0;                       // the picture is not the result
  gW = 0;
  uint32_t bits[241 * 8] = {0};          // one bit a point, eight words a row
  for (int y = 0; y < 241; y++) for (int x = 0; x < 241; x++)
    if (((const uint32_t *)marks.contents)[y * 241 + x]) bits[y * 8 + x / 32] |= 1u << (x & 31);
  readBufferU32(buf(bits, sizeof bits), 241 * 8);
  return nil;
}

// A grid of n x n cells of one factor per shared edge. `shape` 0: a quad patch per cell, 1: two triangle patches.
static float tessEdge(int x, int y, int vertical, float high) { return 1 + (x * 7919 + y * 104729 + vertical * 31) % 97 * (high - 1) / 96.0f; }
static void tessGrid(int n, float size, BOOL quads, float high, id<MTLBuffer> *points, id<MTLBuffer> *factors) {
  const float s = size / n;
  NSMutableData *pd = [NSMutableData data], *fd = [NSMutableData data];
  for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
    const TessPoint a = tp(x * s, y * s, 1), b = tp((x + 1) * s, y * s, 1), c = tp((x + 1) * s, (y + 1) * s, 1), d = tp(x * s, (y + 1) * s, 1);
    const uint16_t left = f2h(tessEdge(x, y, 1, high)), top = f2h(tessEdge(x, y, 0, high)), right = f2h(tessEdge(x + 1, y, 1, high)),
                   low = f2h(tessEdge(x, y + 1, 0, high)), diagonal = f2h(tessEdge(x, y, 7, high));
    const uint16_t in0 = f2h(1 + (x * 5 + y) % (int)high), in1 = f2h(1 + (x + y * 3) % (int)high);
    if (quads) {
      const TessPoint q[4] = {a, b, c, d};
      const TessQuadF f = {{left, top, right, low}, {in0, in1}};
      [pd appendBytes:q length:sizeof q];
      [fd appendBytes:&f length:sizeof f];
    } else {     // edge i lies opposite control point i
      const TessPoint t[6] = {a, b, c, a, c, d};
      const TessTriF f[2] = {{{right, diagonal, top}, in0}, {{low, left, diagonal}, in1}};
      [pd appendBytes:t length:sizeof t];
      [fd appendBytes:f length:sizeof f];
    }
  }
  *points = buf(pd.bytes, pd.length);
  *factors = buf(fd.bytes, fd.length);
}

// The device's own answer (SPI of _MTLDevice); a device without the selector is an Apple GPU, which has tessellation from Apple3 on.
static BOOL tessSupported(void) {
  SEL sel = sel_registerName("supportsTessellation");
  return ![(id)D respondsToSelector:sel] || ((BOOL (*)(id, SEL))objc_msgSend)((id)D, sel);
}
static void tessAdd(NSString *name, CaseFn fn) {
  add([@"tess." stringByAppendingString:name], ^NSString * { return tessSupported() ? fn() : @"unsupported: tessellation answered NO"; });
}
#define TESS_DRAW(en, points, first, count, instances, base) \
  [en drawPatches:points patchStart:first patchCount:count patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:instances baseInstance:base]

// Eight quad patches in a row, 8 x 16 pixels each; the factor record of patch i or instance k is recognisable by what it culls.
static id<MTLBuffer> tessRow(int n) {
  NSMutableData *pd = [NSMutableData data];
  for (int i = 0; i < n; i++) {
    const TessPoint q[4] = {tp(i * 8, 0, i), tp(i * 8 + 8, 0, i), tp(i * 8 + 8, 8, i), tp(i * 8, 8, i)};
    [pd appendBytes:q length:sizeof q];
  }
  return buf(pd.bytes, pd.length);
}
static id<MTLBuffer> tessQuadFactors(const float *level, int n) {   // one level per record; 0 culls
  NSMutableData *fd = [NSMutableData data];
  for (int i = 0; i < n; i++) {
    const uint16_t l = f2h(level[i]);
    const TessQuadF f = {{l, l, l, l}, {l, l}};
    [fd appendBytes:&f length:sizeof f];
  }
  return buf(fd.bytes, fd.length);
}

static void famTess(void) {
  for (int mode = 0; mode < 4; mode++) {
    const char *m = TESS_MODES[mode];
    // ---- one patch, uneven edges: slopes 0, infinity and 1/2 through pixel corners, so coverage is exact
    for (int quads = 0; quads < 2; quads++) {
      tessAdd([NSString stringWithFormat:@"%s.%s", quads ? "quad" : "tri", m], ^NSString * {
        TessPipe p = tessPipe(quads ? "tess_quad" : "tess_tri");
        p.mode = mode;
        const TessPoint q[4] = {tp(0, 0, 0), tp(64, 0, 0), tp(64, 32, 0), tp(0, 32, 0)};
        const TessPoint t[3] = {tp(0, 0, 0), tp(64, 32, 0), tp(0, 32, 0)};
        const TessQuadF qf = {{f2h(3), f2h(5.5f), f2h(7), f2h(2)}, {f2h(4), f2h(6.25f)}};
        const TessTriF tf = {{f2h(3), f2h(5.5f), f2h(7)}, f2h(4)};
        id<MTLBuffer> points = quads ? buf(q, sizeof q) : buf(t, sizeof t), factors = quads ? buf(&qf, sizeof qf) : buf(&tf, sizeof tf);
        gTol = tolF(0.004f, 0);
        return tessRender(&p, 64, 32, 0, 0, points, nil, nil, nil, ^(id<MTLRenderCommandEncoder> en) {
          [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
          TESS_DRAW(en, quads ? 4 : 3, 0, 1, 1, 0);
        }, NULL);
      });
      // ---- the domain points: whole levels, broken levels, above the limit, scaled
      static const struct { const char *name; float f[6]; int max; float scale; } marks[] = {
        {"whole", {2, 4, 6, 8, 4, 6}, 64, 1}, {"odd", {1, 3, 5, 15, 3, 5}, 64, 1}, {"one", {1, 1, 1, 1, 1, 1}, 64, 1},
        {"inner", {1, 1, 1, 6, 1, 6}, 64, 1}, {"broken", {2.5f, 3.25f, 4.75f, 5.5f, 3.5f, 6.5f}, 64, 1},
        {"below", {0.25f, 0.5f, 0.75f, 0.5f, 0.25f, 0}, 64, 1}, {"max", {12, 40, 64, 20, 30, 64}, 16, 1},
        {"scaled", {4, 8, 12, 16, 8, 12}, 64, 0.5f}, {"scaledmax", {4, 8, 12, 16, 8, 12}, 16, 4},
      };
      for (int k = 0; k < (int)(sizeof marks / sizeof marks[0]); k++)
        tessAdd([NSString stringWithFormat:@"mark.%s.%s.%s", quads ? "quad" : "tri", m, marks[k].name], ^NSString * {
          gTol = tolF(0, mode >= 2 ? 12 : 0);               // a broken level's points round to the 1/240 grid
          return tessMark(quads, mode, marks[k].max, marks[k].scale, marks[k].f);
        });
      // ---- cracks: additive coverage of a displaced grid is 1 in every pixel
      tessAdd([NSString stringWithFormat:@"grid.%s.%s", quads ? "quad" : "tri", m], ^NSString * {
        TessPipe p = tessPipe(quads ? "tess_quad" : "tess_tri");
        p.mode = mode; p.blend = YES; p.fs = "tess_fs_one";
        id<MTLBuffer> points, factors;
        tessGrid(8, 256, quads, 24, &points, &factors);
        // The two patches of an edge get a broken level's points with a different last bit, and the rounding of bend() can then
        // part them: the M5 Pro itself leaves 6 and 70 such pixels (fractodd). Whole levels allow none.
        const int allowed = mode >= 2 ? 128 : 0;
        gTol = tolF(0, 2 * allowed);
        NSString *e = tessRender(&p, 256, 256, 6, 8, points, buf(NULL, 128 * 16), nil, nil, ^(id<MTLRenderCommandEncoder> en) {
          [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
          TESS_DRAW(en, quads ? 4 : 3, 0, quads ? 64 : 128, 1, 0);
        }, NULL);
        if (e) return e;
        const float *v = gRaw.bytes;
        int wrong = 0;
        for (int i = 0; i < 256 * 256; i++) wrong += v[4 * i] != 1;
        return wrong > allowed ? [NSString stringWithFormat:@"%d pixels not covered exactly once", wrong] : nil;
      });
    }
    // ---- a disc: the chords of the outline are the edges' levels
    tessAdd([NSString stringWithFormat:@"disc.%s", m], ^NSString * {
      TessPipe p = tessPipe("tess_disc");
      p.mode = mode;
      const TessPoint q[4] = {tp(32, 32, 0), tp(32, 32, 0), tp(32, 32, 0), tp(32, 32, 0)};
      const TessQuadF f = {{f2h(1), f2h(2.5f), f2h(4), f2h(7)}, {f2h(8), f2h(8)}};
      id<MTLBuffer> points = buf(q, sizeof q), factors = buf(&f, sizeof f);
      gTol = tolF(0.004f, 24);                              // chords have any slope: a centre on an edge may go either way
      return tessRender(&p, 64, 64, 0, 0, points, nil, nil, nil, ^(id<MTLRenderCommandEncoder> en) {
        [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        TESS_DRAW(en, 4, 0, 1, 1, 0);
      }, NULL);
    });
  }

  // ---- factors that cull, and those that do not
  tessAdd(@"cull", ^NSString * {
    TessPipe p = tessPipe("tess_quad");
    p.mode = 1;
    enum { N = 12 };
    TessQuadF f[N];
    for (int i = 0; i < N; i++) f[i] = (TessQuadF){{f2h(2), f2h(2), f2h(2), f2h(2)}, {f2h(2), f2h(2)}};
    for (int i = 0; i < 4; i++) f[1 + i].edge[i] = f2h(0);   // each edge at 0
    f[5].edge[2] = f2h(-3);
    f[6].edge[0] = f2h(NAN);
    f[7].edge[1] = f2h(INFINITY);
    f[8].inside[0] = f2h(0);
    f[9].inside[1] = f2h(-2);
    f[10].inside[0] = f2h(NAN);
    f[11].edge[3] = 1;                                      // the smallest half
    id<MTLBuffer> factors = buf(f, sizeof f), points = tessRow(N);
    gTol = tolF(0.004f, 0);
    return tessRender(&p, N * 8, 8, 0, 0, points, buf(NULL, 0), nil, nil, ^(id<MTLRenderCommandEncoder> en) {
      float white[4 * N];
      for (int i = 0; i < 4 * N; i++) white[i] = 1;
      [en setVertexBytes:white length:sizeof white atIndex:1];
      [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
      TESS_DRAW(en, 4, 0, N, 1, 0);
    }, NULL);
  });
  // ---- step functions: 4 patches x 3 instances from patch 1 and instance 2, one row per instance
  for (int step = 0; step < 4; step++)
    for (int scaled = 0; scaled < 2; scaled++)
      tessAdd([NSString stringWithFormat:@"step.%s%s", TESS_STEPS[step], scaled ? ".scaled" : ""], ^NSString * {
        TessPipe p = tessPipe("tess_tri_ids");
        p.mode = 1; p.step = step; p.scale = scaled;
        // 48 records after two that are skipped; every third (and the fifth) culls. 8 records between instances: another record
        // for an instance index with and without the base instance.
        TessTriF f[50];
        for (int i = 0; i < 50; i++) {
          const uint16_t l = f2h(i % 3 == 1 || i == 7 ? 0 : 1 + i % 5);
          f[i] = (TessTriF){{l, l, l}, l};
        }
        NSMutableData *pd = [NSMutableData data];
        for (int i = 0; i < 5; i++) {
          const TessPoint t[3] = {tp(i * 16, 0, i), tp(i * 16 + 16, 0, i), tp(i * 16, 8, i)};
          [pd appendBytes:t length:sizeof t];
        }
        float shift[5][2] = {{0, 100}, {0, 100}, {0, 0}, {0, 8}, {0, 16}};
        id<MTLBuffer> factors = buf(f, sizeof f), points = buf(pd.bytes, pd.length), shifts = buf(shift, sizeof shift);
        gTol = tolF(0.004f, 0);
        return tessRender(&p, 80, 24, 0, 0, points, buf(NULL, 80), shifts, nil, ^(id<MTLRenderCommandEncoder> en) {
          [en setTessellationFactorBuffer:factors offset:2 * sizeof(TessTriF) instanceStride:step >= 2 ? 8 * sizeof(TessTriF) : 0];
          if (scaled) [en setTessellationFactorScale:1.5f];
          TESS_DRAW(en, 3, 1, 4, 3, 2);
        }, NULL);
      });

  // ---- the draws: eight cells; the level of record i decides nothing but culling, so the picture names the record
  for (int kind = 0; kind < 9; kind++) {
    static const char *names[] = {"start", "patchindex", "indexed16", "indexed32", "indexedpatchindex", "indirect", "indirectindexed", "ids", "primitiveid"};
    tessAdd(@(names[kind]), ^NSString * {
      const BOOL indexed = kind == 2 || kind == 3 || kind == 4 || kind == 6, patchIndex = kind == 1 || kind == 4 || kind == 6 || kind == 8;
      TessPipe p = tessPipe(kind == 7 ? "tess_tri_ids" : "tess_quad");
      if (kind == 8) p.fs = "tess_fs_primitive";
      p.mode = 1; p.indexed = indexed; p.indexed32 = kind == 3 || kind == 6;
      const float levels[10] = {1, 0, 2, 3, 0, 4, 5, 6, 0, 2};
      id<MTLBuffer> factors = kind == 7 ? buf(NULL, 0) : tessQuadFactors(levels, 10), points = tessRow(10);
      if (kind == 7) {
        TessTriF f[10];
        for (int i = 0; i < 10; i++) f[i] = (TessTriF){{f2h(2), f2h(2), f2h(2)}, f2h(3)};
        factors = buf(f, sizeof f);
      }
      float tint[10][4];
      for (int i = 0; i < 10; i++) { tint[i][0] = 1; tint[i][1] = 0.5f; tint[i][2] = i / 10.0f; tint[i][3] = 1; }
      uint32_t patches[12] = {9, 9, 2, 7, 5, 3, 0, 6, 8, 1, 4, 9};   // factors stay at the draw position: 7, 5, 0 and 6 are left
      uint16_t i16[44];
      uint32_t i32[44];
      for (int i = 0; i < 40; i++) i32[i + 1] = i16[i + 1] = (uint16_t)((9 - i / 4) * 4 + (i + 1) % 4);   // the cells from the right, turned
      i32[0] = i16[0] = 0;
      id<MTLBuffer> pi = buf(patches, sizeof patches), ci = p.indexed32 ? buf(i32, sizeof i32) : buf(i16, sizeof i16);
      const NSUInteger co = p.indexed32 ? 4 : 2;
      const MTLDrawPatchIndirectArguments args[2] = {{0, 0, 0, 0}, {6, 1, 1, 0}};
      id<MTLBuffer> ab = buf(args, sizeof args);
      float shift[3][2] = {{0, 0}, {0, 8}, {0, 16}};
      gTol = tolF(0.004f, 0);
      return tessRender(&p, 80, 24, 0, 0, points, buf(tint, sizeof tint), buf(shift, sizeof shift), nil, ^(id<MTLRenderCommandEncoder> en) {
        [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        id<MTLBuffer> pib = patchIndex ? pi : nil;
        const NSUInteger pio = patchIndex ? 4 : 0;
        if (kind == 5)
          [en drawPatches:4 patchIndexBuffer:nil patchIndexBufferOffset:0 indirectBuffer:ab indirectBufferOffset:sizeof args[0]];
        else if (kind == 6)
          [en drawIndexedPatches:4 patchIndexBuffer:pib patchIndexBufferOffset:pio controlPointIndexBuffer:ci
            controlPointIndexBufferOffset:co indirectBuffer:ab indirectBufferOffset:sizeof args[0]];
        else if (kind == 7)
          [en drawPatches:3 patchStart:1 patchCount:7 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:2 baseInstance:1];
        else if (indexed)
          [en drawIndexedPatches:4 patchStart:1 patchCount:6 patchIndexBuffer:pib patchIndexBufferOffset:pio
            controlPointIndexBuffer:ci controlPointIndexBufferOffset:co instanceCount:1 baseInstance:0];
        else
          [en drawPatches:4 patchStart:1 patchCount:6 patchIndexBuffer:pib patchIndexBufferOffset:pio instanceCount:1 baseInstance:0];
      }, NULL);
    });
  }

  // ---- winding: the face the fragment function sees, and what culling leaves
  for (int quads = 0; quads < 2; quads++) for (int ccw = 0; ccw < 2; ccw++) for (int cull = 0; cull < 3; cull++)
    tessAdd([NSString stringWithFormat:@"winding.%s.%s.%s", quads ? "quad" : "tri", ccw ? "ccw" : "cw", cull == 0 ? "face" : cull == 1 ? "back" : "ccwfront"],
        ^NSString * {
      TessPipe p = tessPipe(quads ? "tess_quad" : "tess_tri");
      p.fs = "tess_fs_face"; p.ccw = ccw; p.mode = 1;
      const TessPoint q[4] = {tp(0, 0, 0), tp(32, 0, 0), tp(32, 16, 0), tp(0, 16, 0)}, t[3] = {tp(0, 0, 0), tp(32, 0, 0), tp(0, 16, 0)};
      const uint16_t three[6] = {f2h(3), f2h(3), f2h(3), f2h(3), f2h(3), f2h(3)};
      id<MTLBuffer> points = quads ? buf(q, sizeof q) : buf(t, sizeof t), factors = buf(three, sizeof three);
      gTol = tolF(0.004f, 0);
      return tessRender(&p, 32, 16, 0, 0, points, nil, nil, nil, ^(id<MTLRenderCommandEncoder> en) {
        if (cull) [en setCullMode:MTLCullModeBack];
        if (cull == 2) [en setFrontFacingWinding:MTLWindingCounterClockwise];
        [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        TESS_DRAW(en, quads ? 4 : 3, 0, 1, 1, 0);
      }, NULL);
    });

  // ---- with 4x MSAA, a depth buffer, two amplifications, and factors from a compute encoder
  for (int kind = 0; kind < 4; kind++) {
    static const char *names[] = {"msaa", "depth", "amplify", "compute"};
    tessAdd(@(names[kind]), ^NSString * {
      if (kind == 2 && ![D supportsVertexAmplificationCount:2]) return @"unsupported: vertex amplification";
      TessPipe p = tessPipe(kind == 2 ? "tess_amplified" : "tess_quad");
      p.mode = 3;
      p.samples = kind == 0 ? 4 : 1;
      p.depth = kind == 1;
      p.amplify = kind == 2 ? 2 : 1;
      id<MTLBuffer> points = tessRow(4), factors;
      const float levels[4] = {2, 7.5f, 4, 11};
      factors = tessQuadFactors(levels, 4);
      NSMutableData *w = [NSMutableData data];
      for (int i = 0; i < 16; i++) { const float one = 1; [w appendBytes:&one length:4]; }
      void (^before)(id<MTLCommandBuffer>) = nil;
      NSString *err = nil;
      if (kind == 3) {
        factors = [D newBufferWithLength:4 * sizeof(TessQuadF) options:MTLResourceStorageModePrivate];
        id<MTLLibrary> lib = tessLibrary(&err);
        id<MTLComputePipelineState> cs = lib ? [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tess_factors"] error:nil] : nil;
        if (!cs) return err ?: @"factor kernel";
        id<MTLBuffer> written = factors;
        before = ^(id<MTLCommandBuffer> cb) {
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          const struct { uint32_t gx, gy; float phase, high; } level = {4, 1, 0.5f, 9};
          [ce setComputePipelineState:cs];
          [ce setBuffer:written offset:0 atIndex:0];
          [ce setBytes:&level length:sizeof level atIndex:1];
          [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
          [ce endEncoding];
        };
      }
      gTol = tolF(kind == 0 ? 0.006f : 0.004f, 0);
      return tessRender(&p, 48, 8, 0, 0, points, buf(w.bytes, w.length), nil, before, ^(id<MTLRenderCommandEncoder> en) {
        [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        if (kind == 2) {
          const MTLVertexAmplificationViewMapping views[2] = {{0, 0}, {0, 0}};
          [en setVertexAmplificationCount:2 viewMappings:views];
        }
        TESS_DRAW(en, 4, 0, 4, 1, 0);
      }, NULL);
    });
  }

  // ---- 120 frames, 1024 patches, every level moving
  tessAdd(@"anim", ^NSString * {
    enum { FRAMES = 120, GRID = 32, SIZE = 512 };
    NSString *err = nil;
    TessPipe p = tessPipe("tess_quad");
    p.mode = 2; p.blend = YES; p.fs = "tess_fs_one";
    id<MTLRenderPipelineState> ps = tessMake(&p, &err);
    id<MTLLibrary> lib = tessLibrary(&err);
    id<MTLComputePipelineState> cs = lib ? [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tess_factors"] error:nil] : nil;
    if (!ps || !cs) return err ?: @"factor kernel";
    id<MTLBuffer> points, unused, factors = [D newBufferWithLength:GRID * GRID * sizeof(TessQuadF) options:MTLResourceStorageModePrivate];
    tessGrid(GRID, SIZE, YES, 2, &points, &unused);
    id<MTLBuffer> white = [D newBufferWithLength:GRID * GRID * 16 options:MTLResourceStorageModeShared], none = buf(NULL, 16);
    id<MTLTexture> rt = target(MTLPixelFormatRGBA16Float, SIZE, SIZE);
    double slowest = 0;
    for (int frame = 0; frame < FRAMES; frame++) @autoreleasepool {
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      const struct { uint32_t gx, gy; float phase, high; } level = {GRID, GRID, frame * 0.1f, 1 + 63 * (frame + 1) / (float)FRAMES};
      [ce setComputePipelineState:cs];
      [ce setBuffer:factors offset:0 atIndex:0];
      [ce setBytes:&level length:sizeof level atIndex:1];
      [ce dispatchThreads:MTLSizeMake(GRID * GRID, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
      [ce endEncoding];
      const TessUni u = {SIZE, SIZE, 6 * sinf(frame * 0.07f), GRID};
      id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
      [en setRenderPipelineState:ps];
      [en setVertexBuffer:points offset:0 atIndex:0];
      [en setVertexBuffer:white offset:0 atIndex:1];
      [en setVertexBuffer:none offset:0 atIndex:2];
      [en setVertexBytes:&u length:sizeof u atIndex:4];
      [en setTessellationFactorBuffer:factors offset:0 instanceStride:0];
      TESS_DRAW(en, 4, 0, GRID * GRID, 1, 0);
      [en endEncoding];
      NSString *e = finish(cb);
      if (e) return [NSString stringWithFormat:@"frame %d of %d: %@", frame, FRAMES, e];
      const double s = cb.GPUEndTime - cb.GPUStartTime;
      slowest = MAX(slowest, s);
      if (s > 0.5) return [NSString stringWithFormat:@"frame %d of %d took %.0f ms", frame, FRAMES, s * 1000];
    }
    fprintf(stderr, "tess.anim: slowest frame %.2f ms\n", slowest * 1000);
    gTol = tolF(0, 1024);                                   // 0.4 % of the pixels: see tess.grid
    NSString *e = readColor(rt, 0, 0, NO);
    if (e) return e;
    const float *v = gRaw.bytes;
    int wrong = 0;
    for (int i = 0; i < SIZE * SIZE; i++) wrong += v[4 * i] != 1;
    return wrong > 512 ? [NSString stringWithFormat:@"last frame: %d pixels not covered exactly once", wrong] : nil;
  });
}
