// SPDX-License-Identifier: GPL-2.0-or-later
// capnative: the probe rows of the native-capability lane (cap-native-exposures-1223), one family of the metalmatrix probe.
// The cases use mtlmatrix.m's helpers; mtlmatrix.m includes this file after famIOSurface and calls famCapNative() from build():
//
//   #include "capnative.inc"            (after famIOSurface)
//   famCapNative();                     (last line of build())
//
// Each row is the evidence an answer needs before it may flip to YES; the Apple GPU's readback is the reference. A row whose
// capability the device refuses reports "unsupported" (the tablet's answer today) and must turn "ok" and match the Mac first.
//   cap.vol.<fmt>.*        C10: block-compressed formats in a 3D texture: create, upload, sample (fs_tex_3d), copy back.
//   cap.msaa32.<fmt>.<n>x  C1: RGBA32Float / RG32Float at 2x and 4x: render, resolve, and read the resolved target.
//   cap.memoryless.*       C11: a memoryless MSAA colour and a memoryless depth that stay in tile memory, and a 2048x2048
//                          pass with 52 B of attachments per pixel (the Direct engine keeps it in GMEM: 22x16 bins, measured
//                          by direct-render-memoryless).
//   cap.xr10.*             XR10: what a client gets for the extended-range formats: the device answer, a CAMetalLayer
//                          pixelFormat round trip, and a render + readback of an out-of-range value through BGR10_XR.
//   cap.samplepos.*        WI-F4: programmable sample positions. A quad whose right edge runs through the pixel centres of
//                          column 8 covers exactly the samples left of x = 0.5 in that column, so the resolved column reads
//                          the positions back: the standard ones (2 of 2 / 2 of 4 left: 0.5), custom ones (1.0 at 2x, 0.75
//                          at 4x), and the 4x depth case (the nearer edge quad wins only at its covered samples).
//   cap.featureset.agree   WI-F6: every legacy feature set answers as its family does (1 per set where they agree).
//   cap.cubic.*            WI-F3: the cubic filter (raw value 2) magnifying an impulse texture: 2D RGBA8 and RGBA16Float
//                          (Catmull-Rom on the Mac), R32Float (bilinear on the Mac), a 3D view, and a linear control;
//                          ASTC 4x4 HDR (Catmull-Rom on the Mac, M5 Pro 12-24) with its linear control, and ASTC LDR;
//                          argpair: an RGBA8 and an R32Float argument-buffer image through one cubic sampler in one draw.

#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>

// A device answer that is not in the public MTLDevice protocol: -1 when the device does not implement the selector.
static int capAnswer(const char *selector) {
  SEL sel = sel_registerName(selector);
  if (![(id)D respondsToSelector:sel]) return -1;
  return ((BOOL (*)(id, SEL))objc_msgSend)((id)D, sel) ? 1 : 0;
}
// Memoryless render targets: the device's answer, else Apple2 (every Apple GPU family has them).
static BOOL capMemoryless(void) {
  const int a = capAnswer("supportsMemorylessRenderTargets");
  return a >= 0 ? a == 1 : [D supportsFamily:MTLGPUFamilyApple2];
}

// One 2D-block-compressed format: the block size and bytes the probe needs to build blocks by hand.
typedef struct { MTLPixelFormat f; const char *name; int bw, bh, bytes; BOOL astc; } CapBlockFmt;
static const CapBlockFmt CAP_VOL_FMTS[] = {
  {MTLPixelFormatBC1_RGBA, "bc1", 4, 4, 8, NO},          {MTLPixelFormatBC3_RGBA, "bc3", 4, 4, 16, NO},
  {MTLPixelFormatASTC_4x4_LDR, "astc4x4", 4, 4, 16, YES},
  {MTLPixelFormatASTC_8x8_LDR, "astc8x8", 8, 8, 16, YES},
};

// A block whose decode is the same on every conformant decoder: BC1 with equal endpoints (one colour, no interpolation),
// BC3 with opaque alpha and equal colour endpoints, ASTC void-extent blocks (a constant colour, the ASTC spec's exact case).
static void capSolidBlock(const CapBlockFmt *F, int i, uint8_t *o) {
  const uint8_t r = (uint8_t)((i * 37 + 11) & 0xf8), g = (uint8_t)((i * 59 + 3) & 0xfc), b = (uint8_t)((i * 83 + 29) & 0xf8);
  memset(o, 0, F->bytes);
  if (F->astc) {
    // void-extent LDR block: 0xDFC header, all-ones extents, then RGBA as UNORM16
    const uint64_t head = 0xFFFFFFFFFFFFFDFCull;
    memcpy(o, &head, 8);
    uint16_t c[4] = {(uint16_t)(r * 257), (uint16_t)(g * 257), (uint16_t)(b * 257), 0xFFFF};
    memcpy(o + 8, c, 8);
    return;
  }
  const uint16_t c565 = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
  if (F->f == MTLPixelFormatBC1_RGBA) { memcpy(o, &c565, 2); memcpy(o + 2, &c565, 2); return; }   // indices 0 = colour 0
  o[0] = o[1] = 0xFF;                                      // BC3: alpha endpoints 255, alpha indices 0
  memcpy(o + 8, &c565, 2);
  memcpy(o + 10, &c565, 2);
}

static void famCapNative(void) {
  // ---- C10: compressed volume textures
  for (int fi = 0; fi < (int)(sizeof CAP_VOL_FMTS / sizeof CAP_VOL_FMTS[0]); fi++) {
    const CapBlockFmt *F = &CAP_VOL_FMTS[fi];
    for (int op = 0; op < 2; op++) {
      add([NSString stringWithFormat:@"cap.vol.%s.%s", F->name, op ? "copy" : "sample"], ^NSString * {
        if (!F->astc && !D.supportsBCTextureCompression) return @"unsupported: BC";
        const int W = F->bw * 3 + 1, H = F->bh * 2 + 1, Z = 4, MIPS = 2;
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        d.textureType = MTLTextureType3D;
        d.pixelFormat = F->f;
        d.width = W; d.height = H; d.depth = Z;
        d.mipmapLevelCount = MIPS;
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t = [D newTextureWithDescriptor:d];
        if (!t) return @"unsupported: compressed volume texture";
        NSMutableArray *keep = [NSMutableArray array];
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        for (int m = 0; m < MIPS; m++) {
          const int mw = MAX(1, W >> m), mh = MAX(1, H >> m), md = MAX(1, Z >> m);
          const int cols = (mw + F->bw - 1) / F->bw, rows = (mh + F->bh - 1) / F->bh;
          const NSUInteger bpr = (NSUInteger)cols * F->bytes, bpi = bpr * rows;
          id<MTLBuffer> b = [D newBufferWithLength:bpi * md options:MTLResourceStorageModeShared];
          for (int k = 0; k < cols * rows * md; k++) capSolidBlock(F, k + m * 97, (uint8_t *)b.contents + (size_t)k * F->bytes);
          [keep addObject:b];
          // the region ends at the mip's texel edge (a partial edge block), as Metal requires for buffer-to-texture
          [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:MTLSizeMake(mw, mh, md)
                   toTexture:t destinationSlice:0 destinationLevel:m destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [be endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        if (op == 1) {
          // texture-to-buffer of every block of mip 1 at the block-rounded size, raw bytes
          const int mw = MAX(1, W >> 1), mh = MAX(1, H >> 1), md = MAX(1, Z >> 1);
          const int cols = (mw + F->bw - 1) / F->bw, rows = (mh + F->bh - 1) / F->bh;
          const NSUInteger bpr = (NSUInteger)cols * F->bytes, bpi = bpr * rows;
          id<MTLBuffer> out = [D newBufferWithLength:bpi * md options:MTLResourceStorageModeShared];
          memset(out.contents, 0xA5, out.length);
          cb = [Q commandBuffer];
          be = [cb blitCommandEncoder];
          [be copyFromTexture:t sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(cols * F->bw, rows * F->bh, md) toBuffer:out destinationOffset:0
       destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
          [be endEncoding];
          if ((e = finish(cb))) return e;
          [gRaw appendBytes:out.contents length:out.length];
          gW = (int)(out.length / 4);
          gH = 1;
          return nil;
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
        // one draw per depth plane of mip 0: nearest sampling of solid blocks is exact on every decoder
        for (int z = 0; z < Z; z++) {
          TUni tu = {W, H, 1, 1, 0, 0, 0, (z + 0.5f) / Z, 0, 0, 0, 0};
          if ((e = drawTextured(t, s, "fs_tex_3d", tu, W, H))) return e;
        }
        gTol = tolF(1.5f / 255, 0);
        return nil;
      });
    }
  }

  // ---- C1: 32-bit-per-channel MSAA
  const MTLPixelFormat f32[] = {MTLPixelFormatRGBA32Float, MTLPixelFormatRG32Float};
  const char *f32n[] = {"rgba32float", "rg32float"};
  for (int fi = 0; fi < 2; fi++)
    for (int samples = 2; samples <= 4; samples *= 2) {
      const MTLPixelFormat pf = f32[fi];
      add([NSString stringWithFormat:@"cap.msaa32.%s.%dx", f32n[fi], samples], ^NSString * {
        if (!D.supports32BitMSAA) return @"unsupported: supports32BitMSAA=NO";
        const int W = 16, H = 16;
        id<MTLTexture> ms = tex2d(pf, W, H, samples, MTLTextureUsageRenderTarget, 1);
        id<MTLTexture> rt = target(pf, W, H);
        if (!ms || !rt) return @"unsupported: 32-bit MSAA texture";
        PipeDesc pd = pipeDefault(pf);
        pd.samples = samples;
        NSString *err = nil;
        id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
        if (!ps) return err;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        Uni u = uni(W, H);
        // values outside [0, 1] only survive a float32 resolve (vs_basic takes fract() of green: keep it in range)
        Vtx v[3] = {{1, 1, 3.5f, 0.125f, -2, 1}, {15, 8, 3.5f, 0.125f, -2, 1}, {4, 15, 3.5f, 0.125f, -2, 1}};
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:ps];
        [re setVertexBytes:v length:sizeof v atIndex:0];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        // edge pixels may differ by one sample's worth of the 5.5 range between the clear and the triangle
        gTol = tolF(5.5f / samples + 0.01f, 12);
        return readColor(rt, 0, 0, NO);
      });
    }

  // ---- C11: memoryless render targets
  for (int v = 0; v < 3; v++) {
    const char *vn[] = {"color", "depth", "large-footprint"};
    add([NSString stringWithFormat:@"cap.memoryless.%s", vn[v]], ^NSString * {
      if (!capMemoryless()) return @"unsupported: memoryless render targets answered NO";
      // color: a memoryless 4x MSAA colour resolved into the stored target in the same pass (stays in tile memory);
      // depth: a memoryless depth that decides which of two triangles shows; large-footprint: the depth case at 2048x2048 with
      // three more memoryless RGBA32Float colours (52 B per pixel), a bin shape for which the Direct engine leaves GMEM.
      const int W = v == 2 ? 2048 : 32, H = W;
      MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H
                                                                                mipmapped:NO];
      md.usage = MTLTextureUsageRenderTarget;
      md.storageMode = MTLStorageModeMemoryless;
      id<MTLTexture> rt = target(MTLPixelFormatRGBA8Unorm, W, H);
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
      id<MTLDepthStencilState> ds = nil;
      if (v == 0) {
        md.textureType = MTLTextureType2DMultisample;
        md.sampleCount = 4;
        pd.samples = 4;
        id<MTLTexture> ms = [D newTextureWithDescriptor:md];
        if (!ms) return @"unsupported: memoryless colour";
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
      } else {
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W
                                                                                    height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModeMemoryless;
        id<MTLTexture> depth = [D newTextureWithDescriptor:dd];
        if (!depth) return @"unsupported: memoryless depth";
        rp.depthAttachment.texture = depth;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        pd.depth = MTLPixelFormatDepth32Float;
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        ds = [D newDepthStencilStateWithDescriptor:dsd];
        if (v == 2) {
          md.pixelFormat = MTLPixelFormatRGBA32Float;
          for (int a = 1; a < 4; a++) {
            id<MTLTexture> extra = [D newTextureWithDescriptor:md];
            if (!extra) return @"unsupported: memoryless colour";
            rp.colorAttachments[a].texture = extra;
            rp.colorAttachments[a].loadAction = MTLLoadActionClear;
            rp.colorAttachments[a].storeAction = MTLStoreActionDontCare;
            pd.color[a] = MTLPixelFormatRGBA32Float;
          }
          pd.ncolor = 4;
        }
      }
      rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
      NSString *err = nil;
      id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
      if (!ps) return err;
      const float s = W / 16.0f;
      Vtx red[3] = {{1 * s, 1 * s, 1, 0, 0, 1}, {15 * s, 1 * s, 1, 0, 0, 1}, {1 * s, 15 * s, 1, 0, 0, 1}};
      Vtx blue[3] = {{15 * s, 15 * s, 0, 0, 1, 1}, {1 * s, 15 * s, 0, 0, 1, 1}, {15 * s, 1 * s, 0, 0, 1, 1}};
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      if (ds) [re setDepthStencilState:ds];
      // red nearer first, then blue farther: where they overlap only a working depth buffer keeps red
      Uni u = uni(W, H);
      u.z = 0.25f;
      [re setVertexBytes:red length:sizeof red atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      u.z = 0.75f;
      [re setVertexBytes:blue length:sizeof blue atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      if (v == 2) {
        // 2048x2048 RGBA8 is 16 MiB: keep a hash-sized sample (every 64th row) instead of the whole target
        id<MTLBuffer> b = [D newBufferWithLength:(NSUInteger)W * 4 * (H / 64) options:MTLResourceStorageModeShared];
        cb = [Q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        for (int r = 0; r < H / 64; r++)
          [be copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, r * 64 + 32, 0) sourceSize:MTLSizeMake(W, 1, 1)
                     toBuffer:b destinationOffset:(NSUInteger)r * W * 4 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * 4];
        [be endEncoding];
        if ((e = finish(cb))) return e;
        [gRaw appendBytes:b.contents length:b.length];
        gW = (int)(b.length / 4);
        gH = 1;
        gTol = @"u8:1:0";
        return nil;
      }
      // the colour case's edge pixels resolve partial coverage: one sample's worth
      gTol = v == 0 ? tolF(0.26f, 0) : tolF(0.006f, 0);
      return readColor(rt, 0, 0, NO);
    });
  }

  // ---- WI-F4: programmable sample positions
  {
    const char *names[] = {"2x.default", "2x.custom", "4x.default", "4x.custom", "4x.depth"};
    for (int v = 0; v < 5; v++) {
      add([NSString stringWithFormat:@"cap.samplepos.%s", names[v]], ^NSString * {
        const int samples = v < 2 ? 2 : 4;
        const BOOL custom = v == 1 || v >= 3, depth = v == 4;
        if (custom && !D.programmableSamplePositionsSupported) return @"unsupported: programmable sample positions answered NO";
        if (![D supportsTextureSampleCount:samples]) return @"unsupported: sample count";
        const int W = 16, H = 4;
        id<MTLTexture> ms = tex2d(MTLPixelFormatRGBA8Unorm, W, H, samples, MTLTextureUsageRenderTarget, 1);
        id<MTLTexture> rt = target(MTLPixelFormatRGBA8Unorm, W, H);
        if (!ms || !rt) return @"unsupported: MSAA target";
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        // custom: 2x both left of the centre; 4x three left and one right. y spreads the samples; all on the 1/16 grid.
        const MTLSamplePosition p2[2] = {{0.0625f, 0.25f}, {0.3125f, 0.75f}};
        const MTLSamplePosition p4[4] = {{0.0625f, 0.125f}, {0.1875f, 0.375f}, {0.3125f, 0.625f}, {0.8125f, 0.875f}};
        if (custom) [rp setSamplePositions:samples == 2 ? p2 : p4 count:samples];
        PipeDesc pd = pipeDefault(MTLPixelFormatRGBA8Unorm);
        pd.samples = samples;
        id<MTLDepthStencilState> ds = nil;
        if (depth) {
          id<MTLTexture> z = tex2d(MTLPixelFormatDepth32Float, W, H, samples, MTLTextureUsageRenderTarget, 1);
          if (!z) return @"unsupported: MSAA depth";
          rp.depthAttachment.texture = z;
          rp.depthAttachment.loadAction = MTLLoadActionClear;
          rp.depthAttachment.clearDepth = 1.0;
          rp.depthAttachment.storeAction = MTLStoreActionDontCare;
          pd.depth = MTLPixelFormatDepth32Float;
          MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
          dsd.depthCompareFunction = MTLCompareFunctionLess;
          dsd.depthWriteEnabled = YES;
          ds = [D newDepthStencilStateWithDescriptor:dsd];
        }
        NSString *err = nil;
        id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
        if (!ps) return err;
        // the edge quad: x from 0 to 8.5 (the centres of column 8); red, nearer
        Vtx edge[6], full[6];
        quad(edge, 0, 0, 8.5f, H, 1, 0, 0, 1);
        quad(full, 0, 0, W, H, 0, 0, 1, 1);
        id<MTLCommandBuffer> cb = [Q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:ps];
        if (ds) [re setDepthStencilState:ds];
        Uni u = uni(W, H);
        u.z = 0.25f;
        [re setVertexBytes:edge length:sizeof edge atIndex:0];
        [re setVertexBytes:&u length:sizeof u atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        if (depth) {
          // farther blue over everything: kept only at the samples the edge quad did not cover
          u.z = 0.75f;
          [re setVertexBytes:full length:sizeof full atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
        NSString *e = finish(cb);
        if (e) return e;
        // resolved quarters / halves of 255: one unorm8 step of rounding
        gTol = tolF(0.006f, 0);
        return readColor(rt, 0, 0, NO);
      });
    }
  }

  // ---- XR10: the extended-range formats as a client sees them
  add(@"cap.xr10.answer", ^NSString * {
    // the device answer and a CAMetalLayer's accepted pixelFormat; the readback is the two answers as floats
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = D;
    layer.pixelFormat = MTLPixelFormatBGR10_XR;
    const float row[4] = {(float)capAnswer("supportsExtendedXR10Formats"), (float)(layer.pixelFormat == MTLPixelFormatBGR10_XR),
                          (float)[D supportsFamily:MTLGPUFamilyApple3], 1};
    [gRaw appendBytes:row length:sizeof row];
    gW = 1; gH = 1;
    gTol = tolF(0, 0);
    return nil;
  });
  const MTLPixelFormat xr[] = {MTLPixelFormatBGR10_XR, MTLPixelFormatBGRA10_XR, MTLPixelFormatBGR10_XR_sRGB};
  const char *xrn[] = {"bgr10xr", "bgra10xr", "bgr10xrsrgb"};
  for (int fi = 0; fi < 3; fi++) {
    const MTLPixelFormat pf = xr[fi];
    add([NSString stringWithFormat:@"cap.xr10.%s.render", xrn[fi]], ^NSString * {
      const int W = 8, H = 8;
      id<MTLTexture> rt = tex2d(pf, W, H, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
      if (!rt) return @"unsupported: XR10 render target";
      PipeDesc pd = pipeDefault(pf);
      NSString *err = nil;
      id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
      if (!ps) return err;
      Uni u = uni(W, H);
      Vtx v[6];
      // outside [0, 1] in red and blue: kept by XR, clamped by a plain 10-bit format (vs_basic takes fract() of green)
      quad(v, 0, 0, W, H, 1.25f, 0.5f, -0.25f, 1);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
      [re setRenderPipelineState:ps];
      [re setVertexBytes:v length:sizeof v atIndex:0];
      [re setVertexBytes:&u length:sizeof u atIndex:1];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      // sample it back through fs_tex_read into RGBA32Float (readColor has no XR decode; the sampler is the decoder)
      TUni tu = {W, H, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      gTol = tolF(2.0f / 510, 0);
      return drawTextured(rt, nil, "fs_tex_read", tu, W, H);
    });
  }

  // ---- WI-F3: the cubic filter (MTLSamplerMinMagFilter raw value 2, Core Animation's), magnifying an 8x8 impulse
  // texture 4x. "linear" is the control: a cubic row whose readback equals it was filtered linearly.
  {
    const char *names[] = {"rgba8.2d", "rgba16f.2d", "r32f.2d", "rgba8.3d", "rgba8.linear"};
    const MTLPixelFormat pf[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float,
                                 MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm};
    for (int v = 0; v < 5; v++) {
      const MTLPixelFormat F = pf[v];
      add([NSString stringWithFormat:@"cap.cubic.%s", names[v]], ^NSString * {
        const int N = 8, W = 32, H = 32, Z = v == 3 ? 2 : 1;
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        d.textureType = v == 3 ? MTLTextureType3D : MTLTextureType2D;
        d.pixelFormat = F;
        d.width = N; d.height = N; d.depth = Z;
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [D newTextureWithDescriptor:d];
        if (!t) return @"unsupported: texture";
        // 0.25 everywhere, 1.0 at (3, 3), 0.0 at (5, 4): Catmull-Rom over- and undershoots next to both, linear does not
        float texel[8][8];
        for (int y = 0; y < N; y++)
          for (int x = 0; x < N; x++) texel[y][x] = x == 3 && y == 3 ? 1.0f : x == 5 && y == 4 ? 0.0f : 0.25f;
        for (int z = 0; z < Z; z++) {
          uint8_t bytes[8 * 8 * 8];
          size_t bpp = F == MTLPixelFormatRGBA16Float ? 8 : 4;
          for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
              const float f = z ? 1.0f - texel[y][x] : texel[y][x];
              uint8_t *o = bytes + (y * N + x) * bpp;
              if (F == MTLPixelFormatRGBA16Float) { __fp16 h[4] = {f, f, f, 1}; memcpy(o, h, 8); }
              else if (F == MTLPixelFormatR32Float) memcpy(o, &f, 4);
              else { const uint8_t c = (uint8_t)lrintf(f * 255); o[0] = o[1] = o[2] = c; o[3] = 255; }
            }
          [t replaceRegion:MTLRegionMake3D(0, 0, z, N, N, 1) mipmapLevel:0 slice:0 withBytes:bytes
               bytesPerRow:N * bpp bytesPerImage:N * N * bpp];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = v == 4 ? MTLSamplerMinMagFilterLinear : (MTLSamplerMinMagFilter)2;
        id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
        if (!s) return @"unsupported: cubic sampler";
        TUni tu = {W, H, 1, 1, 0, 0, 0, v == 3 ? 0.25f : 0, 0, 0, 0, 0};
        gTol = tolF(0.01f, 0);
        return drawTextured(t, s, v == 3 ? "fs_tex_3d" : "fs_tex", tu, W, H);
      });
    }
  }

  // ---- WI-F3: the cubic filter on an ASTC HDR texture (its texels decode to half floats). A 16x16 ASTC 4x4 HDR texture of
  // void-extent blocks (one FP16 colour each): 0.25, with 1.0 in block (1, 1) and 0.0 in block (2, 2), magnified 4x;
  // "linear" is the control, as above. An ASTC LDR twin shows the block path itself filters cubically.
  {
    const char *names[] = {"astchdr.2d", "astchdr.linear", "astcldr.2d"};
    for (int v = 0; v < 3; v++) {
      add([NSString stringWithFormat:@"cap.cubic.%s", names[v]], ^NSString * {
        const BOOL hdr = v < 2;
        const int N = 16, W = 64, H = 64;
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        d.textureType = MTLTextureType2D;
        d.pixelFormat = hdr ? MTLPixelFormatASTC_4x4_HDR : MTLPixelFormatASTC_4x4_LDR;
        d.width = N; d.height = N;
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [D newTextureWithDescriptor:d];
        if (!t) return @"unsupported: texture";
        // Void-extent block: bits 0-8 0x1FC, bit 9 HDR, bits 10-11 set, bits 12-63 all ones (no extent), then RGBA16.
        uint64_t blocks[4][4][2];
        for (int y = 0; y < 4; y++)
          for (int x = 0; x < 4; x++) {
            const float f = x == 1 && y == 1 ? 1.0f : x == 2 && y == 2 ? 0.0f : 0.25f;
            uint16_t c[4];
            if (hdr) { __fp16 h[4] = {f, f, f, 1}; memcpy(c, h, 8); }
            else { c[0] = c[1] = c[2] = (uint16_t)lrintf(f * 65535); c[3] = 0xffff; }
            blocks[y][x][0] = hdr ? 0xfffffffffffffffcull : 0xfffffffffffffdfcull;
            memcpy(&blocks[y][x][1], c, 8);
          }
        [t replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:blocks bytesPerRow:4 * 16];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = v == 1 ? MTLSamplerMinMagFilterLinear : (MTLSamplerMinMagFilter)2;
        id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
        if (!s) return @"unsupported: cubic sampler";
        TUni tu = {W, H, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
        gTol = tolF(0.01f, 0);
        return drawTextured(t, s, "fs_tex", tu, W, H);
      });
    }
  }

  // ---- WI-F3 per sampled pair (review 12-24 P1-2): two argument-buffer images, the RGBA8 and the R32Float impulse
  // texture above, through one cubic sampler slot in one draw: the left half samples the RGBA8 one (Catmull-Rom on the
  // Mac), the right half the R32Float one (bilinear on the Mac). Neither may take the other's filter.
  add(@"cap.cubic.argpair", ^NSString * {
    static const char *src =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 p [[position]]; float2 uv; };\n"
        "vertex V pair_vs(uint i [[vertex_id]]) {\n"
        "  float2 q = float2((i << 1) & 2, i & 2); V o; o.p = float4(q * 2 - 1, 0, 1); o.uv = float2(q.x, 1 - q.y); return o; }\n"
        "struct Pair { texture2d<float> color; texture2d<float> values; };\n"
        "fragment float4 pair_fs(V in [[stage_in]], constant Pair& p [[buffer(0)]], sampler s [[sampler(0)]]) {\n"
        "  float2 uv = float2(fract(in.uv.x * 2), in.uv.y);\n"
        "  float4 a = p.color.sample(s, uv), b = p.values.sample(s, uv);\n"
        "  return in.uv.x < 0.5 ? a : float4(b.r, 0, 0, 1); }\n";
    NSError *e = nil;
    id<MTLLibrary> lib = [D newLibraryWithSource:@(src) options:nil error:&e];
    if (!lib) return [NSString stringWithFormat:@"library: %@", e.localizedDescription];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"pair_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"pair_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!ps) return [NSString stringWithFormat:@"pipeline: %@", e.localizedDescription];
    const int N = 8, W = 64, H = 32;
    id<MTLTexture> img[2];
    for (int k = 0; k < 2; k++) {
      MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:k ? MTLPixelFormatR32Float
                                                                                          : MTLPixelFormatRGBA8Unorm
                                                                                   width:N height:N mipmapped:NO];
      d.usage = MTLTextureUsageShaderRead;
      d.storageMode = MTLStorageModeShared;
      img[k] = [D newTextureWithDescriptor:d];
      if (!img[k]) return @"unsupported: texture";
      uint8_t bytes[8 * 8 * 4];
      for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
          const float f = x == 3 && y == 3 ? 1.0f : x == 5 && y == 4 ? 0.0f : 0.25f;
          uint8_t *o = bytes + (y * N + x) * 4;
          if (k) memcpy(o, &f, 4);
          else { const uint8_t c = (uint8_t)lrintf(f * 255); o[0] = o[1] = o[2] = c; o[3] = 255; }
        }
      [img[k] replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:bytes bytesPerRow:N * 4];
    }
    id<MTLBuffer> ab = [D newBufferWithLength:sizeof(MTLResourceID) * 2 options:MTLResourceStorageModeShared];
    const MTLResourceID ids[2] = {img[0].gpuResourceID, img[1].gpuResourceID};
    memcpy(ab.contents, ids, sizeof ids);
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = (MTLSamplerMinMagFilter)2;
    id<MTLSamplerState> s = [D newSamplerStateWithDescriptor:sd];
    if (!s) return @"unsupported: cubic sampler";
    id<MTLTexture> t = target(MTLPixelFormatRGBA32Float, W, H);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
    [re setRenderPipelineState:ps];
    [re setFragmentBuffer:ab offset:0 atIndex:0];
    [re useResource:img[0] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [re useResource:img[1] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [re setFragmentSamplerState:s atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    NSString *err = finish(cb);
    if (err) return err;
    gTol = tolF(0.01f, 0);
    return readColor(t, 0, 0, NO);
  });

  // ---- WI-F6: each legacy feature set agrees with its family (iOS GPUFamilyN -> AppleN, macOS GPUFamily1 -> Mac1,
  // GPUFamily2_v1 -> Mac2): one word per set, 1 where supportsFeatureSet: equals supportsFamily:.
  add(@"cap.featureset.agree", ^NSString * {
    static const uint8_t apple[] = {1, 2, 1, 2, 3, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 5};
    const NSUInteger mac[][2] = {{10000, 1}, {10001, 1}, {10003, 1}, {10004, 1}, {10005, 2}};
    uint32_t agree[22];
    for (int i = 0; i < 17; i++)
      agree[i] = [D supportsFeatureSet:(MTLFeatureSet)i] == [D supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + apple[i] - 1)];
    for (int i = 0; i < 5; i++)
      agree[17 + i] = [D supportsFeatureSet:(MTLFeatureSet)mac[i][0]] ==
                      [D supportsFamily:mac[i][1] == 1 ? MTLGPUFamilyMac1 : MTLGPUFamilyMac2];
    [gRaw appendBytes:agree length:sizeof agree];
    gW = (int)(sizeof agree / 4);
    gH = 1;
    return nil;
  });
}
