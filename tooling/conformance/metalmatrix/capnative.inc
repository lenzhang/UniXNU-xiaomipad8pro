// SPDX-License-Identifier: GPL-2.0-or-later
// capnative: the probe rows of the native-capability lane (cap-native-exposures-1223), one family of the metalmatrix probe.
// The cases use mtlmatrix.m's helpers; mtlmatrix.m includes this file after famIOSurface and calls famCapNative() and
// famCapFamily() last in build().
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
//   cap.pvrtc.<n>          Apple1: the eight PVRTC formats (MTL 160-167), pseudo-random blocks at every mip level read back.
//   cap.family.*           Apple1-Apple3: argument tables of 31 textures, 16 samplers, 31 attributes and 60 fragment inputs, 31
//                          threadgroup arguments and 16 KB, constant offsets of 4 bytes, 64-bit integers, depth and stencil
//                          resolve with each filter, the four source-1 blend factors.
//   cap.ycbcr.<code>.*     Apple1-Apple3: the video formats CoreAnimation maps an IOSurface code to (MTL 500-510, 550, 562) and
//                          the split-plane RGB of 540: texture.read, a linear 2x magnification, and a render whose planes the
//                          CPU reads back as codes; kernel: the same surface read by a kernel; copy: both planes of a blit.

#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>

// A device answer that is not in the public MTLDevice protocol: -1 when the device does not implement the selector.
static id<MTLLibrary> capLibrary(NSString *body, NSString **err);
static id<MTLRenderPipelineState> capRender(id<MTLLibrary> lib, NSString *vs, NSString *fs, void (^set)(MTLRenderPipelineDescriptor *), NSString **err);
static id<MTLTexture> capTexture(MTLPixelFormat f, int w, int h, MTLTextureUsage usage, MTLStorageMode mode);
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

// One IOSurface code and the Metal format CoreAnimation gives it on an Apple3 device: up to two planes of `bytes` per element.
typedef struct { const char *name; uint32_t code; NSUInteger format; int planes, sx, sy, bytes0, bytes1, bits, packed; } CapVideoFmt;
static const CapVideoFmt CAP_VIDEO_FMTS[] = {
  {"420v", '420v', 500, 2, 1, 1, 1, 2, 8, 0},  {"420f", '420f', 500, 2, 1, 1, 1, 2, 8, 0},  {"yuvs", 'yuvs', 501, 1, 0, 0, 2, 0, 8, 0},
  {"2vuy", '2vuy', 562, 1, 0, 0, 2, 0, 8, 0},  {"422v", '422v', 502, 2, 1, 0, 1, 2, 8, 0},  {"444f", '444f', 503, 2, 0, 0, 1, 2, 8, 0},
  {"x420", 'x420', 505, 2, 1, 1, 2, 4, 10, 0}, {"xf22", 'xf22', 506, 2, 1, 0, 2, 4, 10, 0}, {"x444", 'x444', 507, 2, 0, 0, 2, 4, 10, 0},
  {"p420", 'p420', 508, 2, 1, 1, 4, 4, 30, 1}, {"p444", 'p444', 510, 2, 0, 0, 4, 4, 30, 1}, {"b3a8", 'b3a8', 550, 2, 0, 0, 4, 1, 30, 0},
  {"split420", '420v', 540, 2, 1, 1, 1, 2, 8, 0},
};
enum { CAP_VIDEO_W = 48, CAP_VIDEO_H = 32 };
static int capVideoElements(const CapVideoFmt *F, int plane) {
  const int w = plane ? CAP_VIDEO_W >> F->sx : CAP_VIDEO_W;
  return F->packed ? (w * (plane ? 2 : 1) + 2) / 3 : w;
}
static int capVideoRows(const CapVideoFmt *F, int plane) { return plane ? CAP_VIDEO_H >> F->sy : CAP_VIDEO_H; }

static IOSurfaceRef capVideoSurface(const CapVideoFmt *F) {
  NSMutableArray *planes = [NSMutableArray array];
  size_t offset = 0;
  for (int p = 0; p < F->planes; p++) {
    const int w = capVideoElements(F, p), h = capVideoRows(F, p), bytes = p ? F->bytes1 : F->bytes0;
    const size_t bpr = IOSurfaceAlignProperty(kIOSurfacePlaneBytesPerRow, (size_t)w * bytes), size = IOSurfaceAlignProperty(kIOSurfacePlaneSize, bpr * h);
    [planes addObject:@{(id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h), (id)kIOSurfacePlaneBytesPerElement: @(bytes),
                        (id)kIOSurfacePlaneBytesPerRow: @(bpr), (id)kIOSurfacePlaneOffset: @(offset), (id)kIOSurfacePlaneSize: @(size)}];
    offset += size;
  }
  NSMutableDictionary *d = [@{(id)kIOSurfaceWidth: @(CAP_VIDEO_W), (id)kIOSurfaceHeight: @(CAP_VIDEO_H), (id)kIOSurfacePixelFormat: @(F->code),
                              (id)kIOSurfaceAllocSize: @(IOSurfaceAlignProperty(kIOSurfaceAllocSize, offset))} mutableCopy];
  if (F->planes > 1) d[(id)kIOSurfacePlaneInfo] = planes;
  else { d[(id)kIOSurfaceBytesPerElement] = @(F->bytes0); d[(id)kIOSurfaceBytesPerRow] = planes[0][(id)kIOSurfacePlaneBytesPerRow]; }
  return IOSurfaceCreate((__bridge CFDictionaryRef)d);
}
// Codes that vary slowly enough for a filter to matter and stay inside the range most conversions do not clamp.
static uint32_t capVideoCode(int x, int y, int c, int bits) {
  const uint32_t top = (1u << bits) - 1, code = (uint32_t)((x * 11 + y * 7 + c * 61) % 128) + 64;
  return bits == 8 ? code : (code * 4 + (uint32_t)(x & 3)) & top;
}
static void capVideoWalk(IOSurfaceRef s, const CapVideoFmt *F, BOOL write) {
  IOSurfaceLock(s, write ? 0 : kIOSurfaceLockReadOnly, NULL);
  for (int p = 0; p < F->planes; p++) {
    uint8_t *base = F->planes > 1 ? IOSurfaceGetBaseAddressOfPlane(s, p) : IOSurfaceGetBaseAddress(s);
    const size_t bpr = F->planes > 1 ? IOSurfaceGetBytesPerRowOfPlane(s, p) : IOSurfaceGetBytesPerRow(s);
    const int bytes = p ? F->bytes1 : F->bytes0;
    const BOOL words = bytes == 4 && F->bits == 30;                     // three ten-bit samples per word
    const int n = capVideoElements(F, p) * (words ? 3 : F->bits == 10 ? bytes / 2 : bytes);
    for (int y = 0; y < capVideoRows(F, p); y++)
      for (int i = 0; i < n; i++) {
        uint8_t *at = base + (size_t)y * bpr;
        const int bits = words || F->bits == 10 ? 10 : 8;
        uint32_t code = capVideoCode(i / (p ? 2 : 1), y, p + (p ? i & 1 : 0), bits), word = 0;
        if (words) {
          memcpy(&word, at + i / 3 * 4, 4);
          if (write) { word = (i % 3 ? word : 0) | code << (i % 3 * 10); memcpy(at + i / 3 * 4, &word, 4); }
          code = word >> (i % 3 * 10) & 1023;
        } else if (bits == 10) {
          uint16_t half = (uint16_t)(code << 6);
          if (write) memcpy(at + i * 2, &half, 2);
          memcpy(&half, at + i * 2, 2);
          code = half >> 6;
        } else {
          if (write) at[i] = (uint8_t)code;
          code = at[i];
        }
        if (!write) {
          const float o[4] = {(float)code, 0, 0, 1};
          [gRaw appendBytes:o length:sizeof o];
          gW++;
        }
      }
  }
  gH = 1;
  IOSurfaceUnlock(s, write ? 0 : kIOSurfaceLockReadOnly, NULL);
}
static id<MTLTexture> capVideoTexture(IOSurfaceRef s, const CapVideoFmt *F) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)F->format width:CAP_VIDEO_W height:CAP_VIDEO_H mipmapped:NO];
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  d.storageMode = MTLStorageModeShared;
  return [D newTextureWithDescriptor:d iosurface:s plane:0];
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
                          (float)[D supportsFamily:MTLGPUFamilyApple2], 1};
    [gRaw appendBytes:row length:sizeof row];
    gW = 1; gH = 1;
    gTol = tolF(0, 0);
    return nil;
  });
  const MTLPixelFormat xr[] = {MTLPixelFormatBGR10_XR, MTLPixelFormatBGRA10_XR, MTLPixelFormatBGR10_XR_sRGB};
  const char *xrn[] = {"bgr10xr", "bgra10xr", "bgr10xrsrgb"};
  // Blending into XR: the source is held to the format's range before the blend, alpha to one (both measured on Apple's GPU).
  for (int fi = 0; fi < 3; fi++) for (int ms = 1; ms <= 4; ms += 3) {
    const MTLPixelFormat pf = xr[fi];
    add([NSString stringWithFormat:@"cap.xr10.%s.blend%s", xrn[fi], ms > 1 ? ".msaa4" : ""], ^NSString * {
      const int W = 8, H = 8;
      id<MTLTexture> rt = tex2d(pf, W, H, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1);
      if (!rt) return @"unsupported: XR10 render target";
      id<MTLTexture> color = rt;
      if (ms > 1) {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = ms;
        md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        if (!(color = [D newTextureWithDescriptor:md])) return @"unsupported: XR10 multisample target";
      }
      NSError *ne = nil;
      id<MTLLibrary> lib = [D newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
          "vertex float4 xr_v(uint i [[vertex_id]]) { return float4(float2((i << 1) & 2, i & 2) * 2 - 1, 0, 1); }\n"
          "fragment float4 xr_f(constant float4 &c [[buffer(0)]]) { return c; }\n" options:nil error:&ne];
      if (!lib) return ne.localizedDescription;
      MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
      pd.vertexFunction = [lib newFunctionWithName:@"xr_v"];
      pd.fragmentFunction = [lib newFunctionWithName:@"xr_f"];
      pd.rasterSampleCount = ms;
      pd.colorAttachments[0].pixelFormat = pf;
      pd.colorAttachments[0].blendingEnabled = YES;
      pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
      pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
      pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
      pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
      id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:pd error:&ne];
      if (!ps) return ne.localizedDescription;
      MTLRenderPassDescriptor *rp = passColor(color, MTLLoadActionClear, MTLClearColorMake(0.25, 0.25, 0.25, 0.25));
      if (ms > 1) { rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; rp.colorAttachments[0].resolveTexture = rt; }
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      // left: 2 and -2 are outside the range; right: alpha 3 is a factor of one
      const float left[4] = {2, -2, 0.5f, 0.5f}, right[4] = {0.75f, -0.5f, 1.1f, 3};
      for (int half = 0; half < 2; half++) {
        [re setScissorRect:(MTLScissorRect){(NSUInteger)(half * W / 2), 0, (NSUInteger)(W / 2), (NSUInteger)H}];
        [re setFragmentBytes:half ? right : left length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      }
      [re endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      TUni tu = {W, H, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      gTol = tolF(2.0f / 510, 0);
      return drawTextured(rt, nil, "fs_tex_read", tu, W, H);
    });
  }
  // Every blend of a pass holds its result to the range too: two sums beyond the maximum and a difference, and the other way round.
  for (int fi = 0; fi < 3; fi++) for (int ms = 1; ms <= 4; ms += 3) {
    const MTLPixelFormat pf = xr[fi];
    add([NSString stringWithFormat:@"cap.xr10.%s.chain%s", xrn[fi], ms > 1 ? ".msaa4" : ""], ^NSString * {
      const int W = 8, H = 8;
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(@"fragment float4 color_fs(constant float4 &c [[buffer(0)]]) { return c; }\n", &e);
      if (!lib) return e;
      id<MTLRenderPipelineState> ps[2];
      for (int minus = 0; minus < 2; minus++) {
        ps[minus] = capRender(lib, @"full_vs", @"color_fs", ^(MTLRenderPipelineDescriptor *d) {
          MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[0];
          d.rasterSampleCount = ms;
          a.pixelFormat = pf; a.blendingEnabled = YES;
          a.sourceRGBBlendFactor = a.destinationRGBBlendFactor = MTLBlendFactorOne;
          a.sourceAlphaBlendFactor = MTLBlendFactorZero; a.destinationAlphaBlendFactor = MTLBlendFactorOne;
          a.rgbBlendOperation = minus ? MTLBlendOperationReverseSubtract : MTLBlendOperationAdd;
        }, &e);
        if (!ps[minus]) return e;
      }
      id<MTLTexture> rt = capTexture(pf, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate), color = rt;
      if (ms > 1) {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = ms;
        md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        color = [D newTextureWithDescriptor:md];
      }
      if (!rt || !color) return @"unsupported: XR10 target";
      MTLRenderPassDescriptor *rp = passColor(color, MTLLoadActionClear, MTLClearColorMake(0.25, 0.25, 0.25, 0.5));
      if (ms > 1) { rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; rp.colorAttachments[0].resolveTexture = rt; }
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      const float amount[4] = {0.9f, 0.7f, 0.3f, 1};
      for (int half = 0; half < 2; half++) {
        [re setScissorRect:(MTLScissorRect){(NSUInteger)(half * W / 2), 0, (NSUInteger)(W / 2), (NSUInteger)H}];
        [re setFragmentBytes:amount length:16 atIndex:0];
        for (int i = 0; i < 3; i++) {
          [re setRenderPipelineState:ps[(i == 2) != half]];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
      }
      [re endEncoding];
      if ((e = finish(cb))) return e;
      TUni tu = {W, H, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      gTol = tolF(2.0f / 510, 0);
      return drawTextured(rt, nil, "fs_tex_read", tu, W, H);
    });
  }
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

  // One plane of a 3D XR texture, rendered over planes a kernel wrote; a kernel reads the volume back.
  for (int fi = 0; fi < 3; fi++) {
    const MTLPixelFormat pf = xr[fi];
    add([NSString stringWithFormat:@"cap.xr10.%s.volume", xrn[fi]], ^NSString * {
      const int W = 8, H = 8, Z = 4;
      MTLTextureDescriptor *td = [MTLTextureDescriptor new];
      td.textureType = MTLTextureType3D; td.pixelFormat = pf; td.width = W; td.height = H; td.depth = Z;
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
      td.storageMode = MTLStorageModePrivate;
      id<MTLTexture> t = [D newTextureWithDescriptor:td];
      if (!t) return @"unsupported: XR10 volume";
      NSError *ne = nil;
      id<MTLLibrary> lib = [D newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
          "vertex float4 xr_v(uint i [[vertex_id]]) { return float4(float2((i << 1) & 2, i & 2) * 2 - 1, 0, 1); }\n"
          "fragment float4 xr_f(float4 p [[position]]) { return float4(1.25 - p.x / 8, p.y / 8 - 0.5, 0.25, 0.5); }\n"
          "kernel void xr_w(texture3d<float, access::write> t [[texture(0)]], uint3 p [[thread_position_in_grid]]) {\n"
          "  t.write(float4(p.x / 8.0, p.y / 8.0, p.z / 4.0, 1), p); }\n"
          "kernel void xr_r(texture3d<float> t [[texture(0)]], device float4 *out [[buffer(0)]], uint3 p [[thread_position_in_grid]]) {\n"
          "  out[(p.z * 8 + p.y) * 8 + p.x] = t.read(p); }\n" options:nil error:&ne];
      if (!lib) return ne.localizedDescription;
      MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
      pd.vertexFunction = [lib newFunctionWithName:@"xr_v"];
      pd.fragmentFunction = [lib newFunctionWithName:@"xr_f"];
      pd.colorAttachments[0].pixelFormat = pf;
      id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:pd error:&ne];
      id<MTLComputePipelineState> pw = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"xr_w"] error:&ne];
      id<MTLComputePipelineState> pr = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"xr_r"] error:&ne];
      if (!ps || !pw || !pr) return ne.localizedDescription ?: @"pipeline";
      const NSUInteger bytes = W * H * Z * 16;
      id<MTLBuffer> out = [D newBufferWithLength:bytes options:MTLResourceStorageModeShared];
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pw];
      [ce setTexture:t atIndex:0];
      [ce dispatchThreadgroups:MTLSizeMake(1, 1, Z) threadsPerThreadgroup:MTLSizeMake(W, H, 1)];
      [ce endEncoding];
      MTLRenderPassDescriptor *rp = passColor(t, MTLLoadActionLoad, MTLClearColorMake(0, 0, 0, 1));
      rp.colorAttachments[0].depthPlane = 2;
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      [re setScissorRect:(MTLScissorRect){2, 2, 4, 4}];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:pr];
      [ce setTexture:t atIndex:0];
      [ce setBuffer:out offset:0 atIndex:0];
      [ce dispatchThreadgroups:MTLSizeMake(1, 1, Z) threadsPerThreadgroup:MTLSizeMake(W, H, 1)];
      [ce endEncoding];
      NSString *e = finish(cb);
      if (e) return e;
      [gRaw appendBytes:out.contents length:bytes];
      gW = W * H; gH = Z;
      gTol = tolF(2.0f / 510, 0);
      return nil;
    });
  }

  // ---- the video formats of Apple1 (500, 501, 562), Apple2 (502-510) and Apple3 (540, 550) over an IOSurface
  for (int fi = 0; fi < (int)(sizeof CAP_VIDEO_FMTS / sizeof CAP_VIDEO_FMTS[0]); fi++) {
    const CapVideoFmt *F = &CAP_VIDEO_FMTS[fi];
    const char *ops[] = {"read", "linear", "render"};
    // Apple's GPU stores 16-bit samples into the packed ten-bit planes (M5 Pro), which nothing can read: no render row.
    for (int op = 0; op < (F->packed ? 2 : 3); op++) {
      add([NSString stringWithFormat:@"cap.ycbcr.%s.%s", F->name, ops[op]], ^NSString * {
        const int W = CAP_VIDEO_W, H = CAP_VIDEO_H;
        IOSurfaceRef s = capVideoSurface(F);
        if (!s) return @"unsupported: IOSurfaceCreate";
        capVideoWalk(s, F, YES);
        id<MTLTexture> t = capVideoTexture(s, F);
        if (!t) { CFRelease(s); return @"unsupported: video texture"; }
        NSString *e = nil;
        if (op < 2) {
          // the subsampled eight-bit chroma of Apple's sampler is rounded to a code: half a code times the largest coefficient
          gTol = tolF(F->bits == 8 ? 0.012f : 0.006f, 0);
          MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
          sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
          const int k = op ? 2 : 1;
          TUni tu = {(float)(W * k), (float)(H * k), 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
          e = drawTextured(t, [D newSamplerStateWithDescriptor:sd], op ? "fs_tex" : "fs_tex_read", tu, W * k, H * k);
        } else {
          PipeDesc pd = pipeDefault((MTLPixelFormat)F->format);
          NSString *err = nil;
          id<MTLRenderPipelineState> ps = mkpipe(&pd, &err);
          if (!ps) { CFRelease(s); return err; }
          Uni u = uni(W, H);
          Vtx v[6];
          quadGrad(v, 8, 8, W - 8, H - 8);              // the border keeps the loaded picture
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionLoad, MTLClearColorMake(0, 0, 0, 1))];
          [re setRenderPipelineState:ps];
          [re setVertexBytes:v length:sizeof v atIndex:0];
          [re setVertexBytes:&u length:sizeof u atIndex:1];
          [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [re endEncoding];
          e = finish(cb);
          gTol = tolF(F->bits == 8 ? 1.0f : 2.0f, 0);     // codes
          if (!e) capVideoWalk(s, F, NO);
        }
        CFRelease(s);
        return e;
      });
    }
  }
  for (int op = 0; op < 2; op++) {
    add([NSString stringWithFormat:@"cap.ycbcr.%s", op ? "copy" : "kernel"], ^NSString * {
      const CapVideoFmt *F = &CAP_VIDEO_FMTS[0];
      IOSurfaceRef s = capVideoSurface(F), o = capVideoSurface(F);
      if (!s || !o) return @"unsupported: IOSurfaceCreate";
      capVideoWalk(s, F, YES);
      id<MTLTexture> t = capVideoTexture(s, F), c = capVideoTexture(o, F);
      if (!t || !c) { CFRelease(s); CFRelease(o); return @"unsupported: video texture"; }
      NSString *e = nil;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      if (op) {
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t toTexture:c];
        [be endEncoding];
        e = finish(cb);
        gTol = tolF(0, 0);
        if (!e) capVideoWalk(o, F, NO);
      } else {
        NSError *ne = nil;
        id<MTLLibrary> lib = [D newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void video_read(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
            "  out[p.y * t.get_width() + p.x] = t.read(p); }\n" options:nil error:&ne];
        id<MTLComputePipelineState> ps = lib ? [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"video_read"] error:&ne] : nil;
        if (!ps) { CFRelease(s); CFRelease(o); return ne.localizedDescription ?: @"pipeline"; }
        const NSUInteger n = CAP_VIDEO_W * CAP_VIDEO_H;
        id<MTLBuffer> out = [D newBufferWithLength:n * 16 options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:ps];
        [ce setTexture:t atIndex:0];
        [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(CAP_VIDEO_W / 8, CAP_VIDEO_H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        e = finish(cb);
        gTol = tolF(0.012f, 0);
        if (!e) readBufferF32(out, n * 4);
      }
      CFRelease(s);
      CFRelease(o);
      return e;
    });
  }

  // ---- PVRTC (Apple1): 32x32 with six levels, uploaded by the CPU in Metal's Morton order
  for (NSUInteger pf = 160; pf < 168; pf++) {
    add([NSString stringWithFormat:@"cap.pvrtc.%lu", (unsigned long)pf], ^NSString * {
      MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)pf width:32 height:32 mipmapped:YES];
      d.storageMode = MTLStorageModeShared;
      id<MTLTexture> t = [D newTextureWithDescriptor:d];
      if (!t) return @"unsupported: PVRTC texture";
      gTol = tolF(0.006f, 0);
      uint32_t state = 0x1234567u + (uint32_t)pf;
      for (int l = 0; l < 6; l++) {
        const int n = 32 >> l, bytes = MAX(1, n / (pf & 2 ? 4 : 8)) * MAX(1, n / 4) * 8;
        uint8_t data[512];
        for (int i = 0; i < bytes; i++) { state = state * 1103515245u + 12345u; data[i] = (uint8_t)(state >> 16); }
        [t replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:l withBytes:data bytesPerRow:0];
      }
      for (int l = 0; l < 6; l++) {
        id<MTLTexture> v = [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D levels:NSMakeRange(l, 1) slices:NSMakeRange(0, 1)];
        TUni tu = {(float)(32 >> l), (float)(32 >> l), 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
        NSString *e = drawTextured(v, nil, "fs_tex_read", tu, 32 >> l, 32 >> l);
        if (e) return e;
      }
      return nil;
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

// ---- the remaining rows of Apple1 to Apple3 in Apple's feature set tables (2026-10-23), one probe each
static NSString *capList(int n, const char *pattern, const char *separator) {
  NSMutableArray *items = [NSMutableArray array];
  for (int i = 0; i < n; i++) [items addObject:[@(pattern) stringByReplacingOccurrencesOfString:@"#" withString:@(i).stringValue]];
  return [items componentsJoinedByString:@(separator)];
}
static id<MTLLibrary> capLibrary(NSString *body, NSString **err) {
  NSError *e = nil;
  id<MTLLibrary> lib = [D newLibraryWithSource:[@"#include <metal_stdlib>\nusing namespace metal;\n"
      "vertex float4 full_vs(uint id [[vertex_id]]) { return float4(float2(id & 1, id >> 1) * 4 - 1, 0.5, 1); }\n" stringByAppendingString:body]
                                     options:nil error:&e];
  if (!lib) *err = e.localizedDescription ?: @"library";
  return lib;
}
static id<MTLComputePipelineState> capPipeline(id<MTLLibrary> lib, NSString *name, NSString **err) {
  NSError *e = nil;
  id<MTLComputePipelineState> ps = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&e];
  if (!ps) *err = e.localizedDescription ?: @"compute pipeline";
  return ps;
}
static id<MTLComputePipelineState> capKernel(NSString *body, NSString *name, NSString **err) {
  id<MTLLibrary> lib = capLibrary(body, err);
  return lib ? capPipeline(lib, name, err) : nil;
}
static id<MTLRenderPipelineState> capRender(id<MTLLibrary> lib, NSString *vs, NSString *fs, void (^set)(MTLRenderPipelineDescriptor *), NSString **err) {
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [lib newFunctionWithName:vs];
  d.fragmentFunction = fs ? [lib newFunctionWithName:fs] : nil;
  d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
  if (set) set(d);
  NSError *e = nil;
  id<MTLRenderPipelineState> ps = [D newRenderPipelineStateWithDescriptor:d error:&e];
  if (!ps) *err = e.localizedDescription ?: @"render pipeline";
  return ps;
}
static id<MTLTexture> capTexture(MTLPixelFormat f, int w, int h, MTLTextureUsage usage, MTLStorageMode mode) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
  d.usage = usage;
  d.storageMode = mode;
  return [D newTextureWithDescriptor:d];
}
// One row per colour format of Apple's pixel-format table: what the Apple2 / Apple3 columns say it can do. F filter, W write,
// C colour target, M 4x MSAA, R resolve, B blend, T texture buffer (read and write). Each capability gives one or more float4 of the row.
typedef struct { MTLPixelFormat f; const char *name, *type, *caps; float tol; } CapColorFmt;
static const CapColorFmt CAP_COLOR_FMTS[] = {
  {MTLPixelFormatA8Unorm, "a8unorm", "float", "FWCMRBT", 0.006f},          {MTLPixelFormatR8Unorm, "r8unorm", "float", "FWCMRBT", 0.006f},
  {MTLPixelFormatR8Unorm_sRGB, "r8srgb", "float", "FWCMRB", 0.01f},        {MTLPixelFormatR8Snorm, "r8snorm", "float", "FWCMRBT", 0.012f},
  {MTLPixelFormatR8Uint, "r8uint", "uint", "WCMT", 0},                     {MTLPixelFormatR8Sint, "r8sint", "int", "WCMT", 0},
  {MTLPixelFormatR16Unorm, "r16unorm", "float", "FWCMRBT", 0.002f},        {MTLPixelFormatR16Snorm, "r16snorm", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatR16Uint, "r16uint", "uint", "WCMT", 0},                   {MTLPixelFormatR16Sint, "r16sint", "int", "WCMT", 0},
  {MTLPixelFormatR16Float, "r16float", "float", "FWCMRBT", 0.002f},        {MTLPixelFormatRG8Unorm, "rg8unorm", "float", "FWCMRBT", 0.006f},
  {MTLPixelFormatRG8Unorm_sRGB, "rg8srgb", "float", "FWCMRB", 0.01f},      {MTLPixelFormatRG8Snorm, "rg8snorm", "float", "FWCMRBT", 0.012f},
  {MTLPixelFormatRG8Uint, "rg8uint", "uint", "WCMT", 0},                   {MTLPixelFormatRG8Sint, "rg8sint", "int", "WCMT", 0},
  {MTLPixelFormatB5G6R5Unorm, "b5g6r5unorm", "float", "FCMRB", 0.034f},    {MTLPixelFormatA1BGR5Unorm, "a1bgr5unorm", "float", "FCMRB", 0.034f},
  {MTLPixelFormatABGR4Unorm, "abgr4unorm", "float", "FCMRB", 0.068f},      {MTLPixelFormatBGR5A1Unorm, "bgr5a1unorm", "float", "FCMRB", 0.034f},
  {MTLPixelFormatR32Uint, "r32uint", "uint", "WCT", 0},                    {MTLPixelFormatR32Sint, "r32sint", "int", "WCT", 0},
  {MTLPixelFormatR32Float, "r32float", "float", "WCMBT", 0.001f},          {MTLPixelFormatRG16Unorm, "rg16unorm", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatRG16Snorm, "rg16snorm", "float", "FWCMRBT", 0.002f},      {MTLPixelFormatRG16Uint, "rg16uint", "uint", "WCMT", 0},
  {MTLPixelFormatRG16Sint, "rg16sint", "int", "WCMT", 0},                  {MTLPixelFormatRG16Float, "rg16float", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatRGBA8Unorm, "rgba8unorm", "float", "FWCMRBT", 0.006f},    {MTLPixelFormatRGBA8Unorm_sRGB, "rgba8srgb", "float", "FWCMRB", 0.01f},
  {MTLPixelFormatRGBA8Snorm, "rgba8snorm", "float", "FWCMRBT", 0.012f},    {MTLPixelFormatRGBA8Uint, "rgba8uint", "uint", "WCMT", 0},
  {MTLPixelFormatRGBA8Sint, "rgba8sint", "int", "WCMT", 0},                {MTLPixelFormatBGRA8Unorm, "bgra8unorm", "float", "FWCMRB", 0.006f},
  {MTLPixelFormatBGRA8Unorm_sRGB, "bgra8srgb", "float", "FWCMRB", 0.01f},  {MTLPixelFormatRGB10A2Unorm, "rgb10a2unorm", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatBGR10A2Unorm, "bgr10a2unorm", "float", "FWCMRB", 0.002f}, {MTLPixelFormatRGB10A2Uint, "rgb10a2uint", "uint", "WCMT", 0},
  {MTLPixelFormatRG11B10Float, "rg11b10float", "float", "FWCMRBT", 0.02f}, {MTLPixelFormatRGB9E5Float, "rgb9e5float", "float", "FWCMRB", 0.02f},
  {MTLPixelFormatRG32Uint, "rg32uint", "uint", "WCT", 0},                  {MTLPixelFormatRG32Sint, "rg32sint", "int", "WCT", 0},
  {MTLPixelFormatRG32Float, "rg32float", "float", "WCBT", 0.001f},         {MTLPixelFormatRGBA16Unorm, "rgba16unorm", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatRGBA16Snorm, "rgba16snorm", "float", "FWCMRBT", 0.002f},  {MTLPixelFormatRGBA16Uint, "rgba16uint", "uint", "WCMT", 0},
  {MTLPixelFormatRGBA16Sint, "rgba16sint", "int", "WCMT", 0},              {MTLPixelFormatRGBA16Float, "rgba16float", "float", "FWCMRBT", 0.002f},
  {MTLPixelFormatRGBA32Uint, "rgba32uint", "uint", "WCT", 0},              {MTLPixelFormatRGBA32Sint, "rgba32sint", "int", "WCT", 0},
  {MTLPixelFormatRGBA32Float, "rgba32float", "float", "WCBT", 0.001f},
};
static id<MTLTexture> capSamples(MTLPixelFormat f, int samples) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:8 height:8 mipmapped:NO];
  if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; }
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  d.storageMode = MTLStorageModePrivate;
  return [D newTextureWithDescriptor:d];
}
static NSString *capColorFormat(const CapColorFmt *F) {
  const BOOL filter = strchr(F->caps, 'F') != NULL, write = strchr(F->caps, 'W') != NULL, msaa = strchr(F->caps, 'M') != NULL,
             resolve = strchr(F->caps, 'R') != NULL, blend = strchr(F->caps, 'B') != NULL, texels = strchr(F->caps, 'T') != NULL;
  const BOOL whole = strcmp(F->type, "float") != 0;
  NSMutableString *body = [NSMutableString stringWithFormat:@"typedef vec<%s, 4> T;\nconstant T a = %s, b = %s;\n"
      "fragment T a_fs() { return a; }\nstruct One { T c [[color(0)]]; uint m [[sample_mask]]; };\nfragment One one_fs() { return {a, 2}; }\nfragment T stripes_fs(float4 p [[position]]) { return int(p.x) & 1 ? b : a; }\n",
      F->type, whole ? "T(3, 70, 7, 1)" : "T(0.25, 0.5, 0.625, 1)", whole ? "T(9, 5, 100, 2)" : "T(0.5, 0.25, 0.125, 0)"];
  if (write) [body appendFormat:@"kernel void write_cs(texture2d<%s, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(p.x & 1 ? a : b, p); }\n", F->type];
  if (texels) [body appendFormat:@"kernel void texels_cs(texture_buffer<%s, access::write> t [[texture(0)]], uint p [[thread_position_in_grid]]) { t.write(p & 1 ? a : b, p); }\n", F->type];
  [body appendFormat:@"kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<%s> c [[texture(0)]]", F->type];
  if (write) [body appendFormat:@", texture2d<%s> w [[texture(1)]]", F->type];
  if (msaa) [body appendFormat:@", texture2d_ms<%s, access::read> m [[texture(2)]]", F->type];
  if (resolve) [body appendFormat:@", texture2d<%s> r [[texture(3)]]", F->type];
  if (blend) [body appendFormat:@", texture2d<%s> l [[texture(4)]]", F->type];
  if (texels) [body appendFormat:@", texture_buffer<%s> x [[texture(5)]]", F->type];
  [body appendString:@") {\n  for (uint i = 0; i < 16; ++i) o[i] = -1;\n  o[0] = float4(c.read(uint2(2, 3))); o[1] = float4(c.read(uint2(5, 3)));\n"];
  if (filter) [body appendString:@"  constexpr sampler s(filter::linear); o[2] = float4(c.sample(s, float2(0.5))); o[3] = float4(c.sample(s, float2(0.40625, 0.5)));\n"];
  if (write) [body appendString:@"  o[4] = float4(w.read(uint2(2, 3))); o[5] = float4(w.read(uint2(7, 7)));\n"];
  if (msaa) [body appendString:@"  for (uint i = 0; i < 4; ++i) o[6 + i] = float4(m.read(uint2(4, 4), i));\n"];
  if (resolve) [body appendString:@"  o[10] = float4(r.read(uint2(4, 4)));\n"];
  if (blend) [body appendString:@"  o[11] = float4(l.read(uint2(4, 4)));\n"];
  if (texels) [body appendString:@"  o[12] = float4(x.read(uint(2))); o[13] = float4(x.read(uint(7)));\n"];
  [body appendString:@"}\n"];
  NSString *e = nil;
  id<MTLLibrary> lib = capLibrary(body, &e);
  if (!lib) return e;
  id<MTLCommandBuffer> cb = [Q commandBuffer];
  const MTLClearColor B = whole ? MTLClearColorMake(9, 5, 100, 2) : MTLClearColorMake(0.5, 0.25, 0.125, 0);
  id<MTLTexture> t[5] = {capSamples(F->f, 1), nil, msaa ? capSamples(F->f, 4) : nil, resolve ? capSamples(F->f, 1) : nil, blend ? capSamples(F->f, 1) : nil};
  // colour target; four samples with one of them drawn, stored and resolved in one pass; source + destination
  for (int pass = 0; pass < 3; pass++) {
    id<MTLTexture> rt = t[pass * 2];
    if (!rt) { if (pass == 0) return @"no texture"; continue; }
    id<MTLRenderPipelineState> ps = capRender(lib, @"full_vs", @[@"stripes_fs", @"one_fs", @"a_fs"][pass], ^(MTLRenderPipelineDescriptor *d) {
      d.colorAttachments[0].pixelFormat = F->f;
      if (pass == 1) d.rasterSampleCount = 4;
      if (pass < 2) return;
      d.colorAttachments[0].blendingEnabled = YES;
      d.colorAttachments[0].destinationRGBBlendFactor = d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    }, &e);
    if (!ps) return e;
    MTLRenderPassDescriptor *rp = passColor(rt, MTLLoadActionClear, B);
    if (pass == 1 && resolve) {
      rp.colorAttachments[0].resolveTexture = t[3];
      rp.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
    }
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
  }
  id<MTLBuffer> out = buf(NULL, 16 * 16), store = buf(NULL, 256);
  if (write) {
    id<MTLComputePipelineState> ps = capPipeline(lib, @"write_cs", &e);
    if (!ps) return e;
    t[1] = capTexture(F->f, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModePrivate);
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:ps];
    [ce setTexture:t[1] atIndex:0];
    [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
  }
  id<MTLTexture> line = nil;
  if (texels) {
    id<MTLComputePipelineState> ps = capPipeline(lib, @"texels_cs", &e);
    if (!ps) return e;
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:F->f width:8 resourceOptions:MTLResourceStorageModeShared
                                                                                     usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
    line = [store newTextureWithDescriptor:d offset:0 bytesPerRow:256];
    if (!line) return @"no texture buffer";
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:ps];
    [ce setTexture:line atIndex:0];
    [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [ce endEncoding];
  }
  id<MTLComputePipelineState> ps = capPipeline(lib, @"read_cs", &e);
  if (!ps) return e;
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:ps];
  [ce setBuffer:out offset:0 atIndex:0];
  for (int i = 0; i < 5; i++) if (t[i]) [ce setTexture:t[i] atIndex:i];
  if (line) [ce setTexture:line atIndex:5];
  [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [ce endEncoding];
  if ((e = finish(cb))) return e;
  gTol = tolF(F->tol, 0);
  readBufferF32(out, 64);
  return nil;
}
// Reads what a pass left in textures: the body gives the arguments and statements that fill o[0..15].
static NSString *capReadback(id<MTLCommandBuffer> cb, id<MTLLibrary> lib, NSArray<id<MTLTexture>> *textures, id<MTLSamplerState> sampler, float tol) {
  NSString *e = nil;
  id<MTLComputePipelineState> ps = capPipeline(lib, @"read_cs", &e);
  if (!ps) return e;
  id<MTLBuffer> out = buf(NULL, 16 * 16);
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:ps];
  [ce setBuffer:out offset:0 atIndex:0];
  for (NSUInteger i = 0; i < textures.count; i++) [ce setTexture:textures[i] atIndex:i];
  if (sampler) [ce setSamplerState:sampler atIndex:0];
  [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
  [ce endEncoding];
  if ((e = finish(cb))) return e;
  gTol = tolF(tol, 0);
  readBufferF32(out, 64);
  return nil;
}
static void famCapFamilyRows(void) {
  // separate depth and stencil attachments, one and four samples; every sample read back, stencil through its views
  static const struct { MTLPixelFormat d, s, view; const char *name; } zs[] = {
    {MTLPixelFormatDepth16Unorm, MTLPixelFormatStencil8, MTLPixelFormatStencil8, "d16.s8"},
    {MTLPixelFormatDepth32Float, MTLPixelFormatStencil8, MTLPixelFormatStencil8, "d32f.s8"},
    {MTLPixelFormatDepth32Float_Stencil8, MTLPixelFormatInvalid, MTLPixelFormatX32_Stencil8, "d32fs8"}};
  for (int zi = 0; zi < 3; zi++) for (int samples = 1; samples <= 4; samples *= 4) {
    const MTLPixelFormat df = zs[zi].d, sf = zs[zi].s ?: zs[zi].d, view = zs[zi].view;
    add([NSString stringWithFormat:@"cap.family.zs.%s.%dx", zs[zi].name, samples], ^NSString * {
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary([NSString stringWithFormat:
          @"struct Z { float d [[depth(any)]]; };\nstruct ZM { float d [[depth(any)]]; uint m [[sample_mask]]; };\n"
          "fragment Z one_fs(float4 p [[position]]) { return {p.x < 4 ? 0.25 : 0.75}; }\nfragment ZM four_fs(float4 p [[position]]) { return {p.x < 4 ? 0.25 : 0.75, 5}; }\n"
          "kernel void read_cs(device float4 *o [[buffer(0)]], %@ d [[texture(0)]], %@ s [[texture(1)]]) {\n"
          "  constexpr sampler linear(filter::linear);\n  for (uint i = 0; i < 4; ++i) {\n    const uint2 a(1, 2), b(6, 5);\n"
          "    o[i] = float4(%@);\n  }\n  o[4] = %@;\n}\n",
          samples > 1 ? @"depth2d_ms<float, access::read>" : @"depth2d<float>", samples > 1 ? @"texture2d_ms<uint, access::read>" : @"texture2d<uint>",
          samples > 1 ? @"d.read(a, i), d.read(b, i), s.read(a, i).x, s.read(b, i).x" : @"d.read(a), d.read(b), s.read(a).x, s.read(b).x",
          // Depth16Unorm is the one depth format with Filter
          samples == 1 && df == MTLPixelFormatDepth16Unorm ? @"float4(d.sample(linear, float2(0.5)))" : @"float4(0)"], &e);
      if (!lib) return e;
      id<MTLTexture> t[2] = {nil, nil};
      for (int i = 0; i < (zs[zi].s ? 2 : 1); i++) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:i ? sf : df width:8 height:8 mipmapped:NO];
        if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; }
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (view == MTLPixelFormatX32_Stencil8 ? MTLTextureUsagePixelFormatView : 0);
        t[i] = [D newTextureWithDescriptor:d];
        if (!t[i]) return @"no depth or stencil texture";
      }
      if (!t[1]) t[1] = t[0];
      id<MTLRenderPipelineState> ps = capRender(lib, @"full_vs", samples > 1 ? @"four_fs" : @"one_fs", ^(MTLRenderPipelineDescriptor *d) {
        d.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
        d.rasterSampleCount = samples; d.depthAttachmentPixelFormat = df; d.stencilAttachmentPixelFormat = sf;
      }, &e);
      if (!ps) return e;
      MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
      dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
      MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
      sd.depthStencilPassOperation = MTLStencilOperationReplace;
      dd.frontFaceStencil = dd.backFaceStencil = sd;
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.depthAttachment.texture = t[0]; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5;
      rp.stencilAttachment.texture = t[1]; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 9;
      // Deferred store actions: named on the encoder, after the draw
      rp.depthAttachment.storeAction = rp.stencilAttachment.storeAction = MTLStoreActionUnknown;
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      [re setDepthStencilState:[D newDepthStencilStateWithDescriptor:dd]];
      [re setStencilReferenceValue:170];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re setDepthStoreAction:MTLStoreActionStore];
      [re setStencilStoreAction:MTLStoreActionStore];
      [re endEncoding];
      id<MTLTexture> stencil = view == sf ? t[1] : [t[1] newTextureViewWithPixelFormat:view];
      if (!stencil) return @"no stencil view";
      return capReadback(cb, lib, @[t[0], stencil], nil, 0.0001f);
    });
  }
  // the two 4:2:2 formats of the table: sampled and filtered, no conversion
  for (int rev = 0; rev < 2; rev++) add(rev ? @"cap.family.fmt.bgrg422" : @"cap.family.fmt.gbgr422", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  for (uint i = 0; i < 8; ++i) o[i] = t.sample(s, float2((i + 0.5) / 8, 0.25)); o[8] = t.sample(s, float2(0.25, 0.5)); }\n", &e);
    if (!lib) return e;
    id<MTLTexture> t = capTexture(rev ? MTLPixelFormatBGRG422 : MTLPixelFormatGBGR422, 8, 2, MTLTextureUsageShaderRead, MTLStorageModeShared);
    if (!t) return @"no texture";
    uint8_t row[2][16];
    // equal chroma along a row: where chroma is sited between texels is left open by the specification
    for (int y = 0; y < 2; y++) for (int x = 0; x < 16; x++) row[y][x] = (x & 1) == rev ? 20 + x * 12 + y * 30 : (x & 2 ? 200 - y * 60 : 40 + y * 60);
    [t replaceRegion:MTLRegionMake2D(0, 0, 8, 2) mipmapLevel:0 withBytes:row bytesPerRow:16];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    return capReadback([Q commandBuffer], lib, @[t], [D newSamplerStateWithDescriptor:sd], 0.006f);
  });
  // LOD clamps, the LOD bias and anisotropy on a chain whose level n is n / 8 (anisotropy: the footprint is 8 x 1 texels)
  add(@"cap.family.sampler", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  for (uint i = 0; i < 6; ++i) o[i] = t.sample(s, float2(0.5), level(i)); o[6] = t.sample(s, float2(0.5), gradient2d(float2(0), float2(0)), min_lod_clamp(3));\n"
        "  constexpr sampler a(filter::linear, mip_filter::linear, max_anisotropy(16));\n"
        "  o[7] = float4(t.sample(a, float2(0.5), gradient2d(float2(8.0 / 64, 0), float2(0, 1.0 / 64))).x < 0.2); }\n", &e);
    if (!lib) return e;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 height:64 mipmapped:YES];
    d.pixelFormat = MTLPixelFormatR16Float; d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [D newTextureWithDescriptor:d];
    const uint16_t half[] = {0x0000, 0x3000, 0x3400, 0x3600, 0x3800, 0x3900, 0x3a00}; // 0, 1/8 .. 6/8
    uint16_t texels[64 * 64];
    for (int l = 0; l < 7; l++) {
      for (int i = 0; i < 64 * 64; i++) texels[i] = half[l];
      [t replaceRegion:MTLRegionMake2D(0, 0, 64 >> l, 64 >> l) mipmapLevel:l withBytes:texels bytesPerRow:128 >> l];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.lodMinClamp = 1.5f; sd.lodMaxClamp = 3.25f;
    return capReadback([Q commandBuffer], lib, @[t], [D newSamplerStateWithDescriptor:sd], 0.002f);
  });
  // min_lod_clamp() in a fragment function (an interpolated coordinate, a bias, a gradient) and in a vertex function: level n is n / 8
  for (int vertex = 0; vertex < 2; vertex++) add(vertex ? @"cap.family.sampler.vertex" : @"cap.family.sampler.fragment", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"struct V { float4 p [[position]]; float2 uv; float lod [[flat]]; };\n"
        "vertex V plain_vs(uint id [[vertex_id]]) { float2 c(id & 1, id >> 1); return {float4(c * 4 - 1, 0.5, 1), c * 2, 0}; }\n"
        "vertex V clamped_vs(uint id [[vertex_id]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  float2 c(id & 1, id >> 1); return {float4(c * 4 - 1, 0.5, 1), c * 2, t.sample(s, float2(0.5), gradient2d(float2(0), float2(0)), min_lod_clamp(3)).x}; }\n"
        "fragment float4 passed_fs(V v [[stage_in]]) { return v.lod; }\n"
        "fragment float4 clamped_fs(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  return float4(t.sample(s, v.uv, min_lod_clamp(2)).x, t.sample(s, v.uv, bias(1), min_lod_clamp(3.5)).x,\n"
        "                t.sample(s, v.uv, gradient2d(float2(0), float2(0)), min_lod_clamp(4)).x, t.sample(s, v.uv).x); }\n"
        "kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> c [[texture(0)]]) { for (uint i = 0; i < 16; ++i) o[i] = c.read(uint2(i % 4, i / 4) * 16 + 8); }\n", &e);
    if (!lib) return e;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:64 height:64 mipmapped:YES];
    d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [D newTextureWithDescriptor:d];
    const uint16_t half[] = {0x0000, 0x3000, 0x3400, 0x3600, 0x3800, 0x3900, 0x3a00}; // 0, 1/8 .. 6/8
    uint16_t texels[64 * 64];
    for (int l = 0; l < 7; l++) {
      for (int i = 0; i < 64 * 64; i++) texels[i] = half[l];
      [t replaceRegion:MTLRegionMake2D(0, 0, 64 >> l, 64 >> l) mipmapLevel:l withBytes:texels bytesPerRow:128 >> l];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    id<MTLSamplerState> sampler = [D newSamplerStateWithDescriptor:sd];
    id<MTLRenderPipelineState> ps = capRender(lib, vertex ? @"clamped_vs" : @"plain_vs", vertex ? @"passed_fs" : @"clamped_fs", nil, &e);
    if (!ps) return e;
    id<MTLTexture> rt = capTexture(MTLPixelFormatRGBA32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
    [re setRenderPipelineState:ps];
    [re setVertexTexture:t atIndex:0]; [re setVertexSamplerState:sampler atIndex:0];
    [re setFragmentTexture:t atIndex:0]; [re setFragmentSamplerState:sampler atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    return capReadback(cb, lib, @[rt], nil, 0.002f);
  });
  // a writable A8 texture over a buffer of Metal's minimum length, which ends at its last texel: a kernel stores two rows, a draw samples
  // all, and the bytes of the buffer (the gaps between the rows included) are read by the CPU
  add(@"cap.family.tight-a8", ^NSString * {
    enum { W = 17, H = 5, PITCH = 64, BYTES = PITCH * (H - 1) + W };
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"kernel void store_cs(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(float4(0, 0, 0, (p.x + 20 * p.y + 1) / 255.0), uint2(p.x, p.y * 4)); }\n"
        "fragment float4 sample_fs(float4 p [[position]], texture2d<float> t [[texture(0)]]) { constexpr sampler s; return t.sample(s, p.xy / float2(17, 5)); }\n"
        "kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> c [[texture(0)]]) { for (uint i = 0; i < 16; ++i) o[i] = c.read(uint2(i * 5 % 17, i % 5)); }\n", &e);
    if (!lib) return e;
    id<MTLComputePipelineState> store = capPipeline(lib, @"store_cs", &e);
    id<MTLRenderPipelineState> ps = store ? capRender(lib, @"full_vs", @"sample_fs", nil, &e) : nil;
    if (!ps) return e;
    id<MTLBuffer> bytes = [D newBufferWithLength:BYTES options:MTLResourceStorageModeShared];
    for (int i = 0; i < BYTES; i++) ((uint8_t *)bytes.contents)[i] = (uint8_t)(i * 7 + 3);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm width:W height:H mipmapped:NO];
    d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> t = [bytes newTextureWithDescriptor:d offset:0 bytesPerRow:PITCH];
    id<MTLTexture> rt = capTexture(MTLPixelFormatRGBA32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
    if (!t || !rt) return @"no texture";
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:store];
    [ce setTexture:t atIndex:0];
    [ce dispatchThreads:MTLSizeMake(W, 2, 1) threadsPerThreadgroup:MTLSizeMake(W, 1, 1)];
    [ce endEncoding];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
    [re setRenderPipelineState:ps];
    [re setFragmentTexture:t atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    if ((e = capReadback(cb, lib, @[rt], nil, 0.003f))) return e;
    id<MTLBuffer> stored = buf(NULL, 4 * 276);
    for (int i = 0; i < 276; i++) ((float *)stored.contents)[i] = i < BYTES ? ((uint8_t *)bytes.contents)[i] / 255.0f : 0;
    readBufferF32(stored, 276);
    return nil;
  });
  // textures that an argument buffer names and only useHeap: declares: two PVRTC images and a one-plane video image
  for (int hi = 0; hi < 3; hi++) {
    const MTLPixelFormat pf = (MTLPixelFormat[]){MTLPixelFormatPVRTC_RGBA_4BPP, MTLPixelFormatPVRTC_RGB_2BPP, (MTLPixelFormat)501}[hi];
    add([NSString stringWithFormat:@"cap.family.heap-argument.%lu", (unsigned long)pf], ^NSString * {
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(@"struct Bag { texture2d<float> t [[id(0)]]; };\n"
          "fragment float4 bag_fs(float4 p [[position]], constant Bag &b [[buffer(0)]]) { return b.t.read(uint2(p.xy)); }\n"
          "kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> c [[texture(0)]]) { for (uint i = 0; i < 16; ++i) o[i] = c.read(uint2(i * 7 % 32, i * 2)); }\n", &e);
      if (!lib) return e;
      id<MTLRenderPipelineState> ps = capRender(lib, @"full_vs", @"bag_fs", nil, &e);
      if (!ps) return e;
      id<MTLTexture> rt = capTexture(MTLPixelFormatRGBA32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
      MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:32 height:32 mipmapped:NO];
      d.usage = MTLTextureUsageShaderRead | (hi == 2 ? MTLTextureUsageRenderTarget : 0);
      d.storageMode = MTLStorageModeShared;
      const MTLSizeAndAlign size = [D heapTextureSizeAndAlignWithDescriptor:d];
      if (!size.size) return @"unsupported: format in a heap";
      MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
      hd.storageMode = MTLStorageModeShared; hd.size = 2 * (size.size + size.align);
      id<MTLHeap> heap = [D newHeapWithDescriptor:hd];
      id<MTLTexture> t = [heap newTextureWithDescriptor:d];
      if (!t || !rt) return @"no heap texture";
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re;
      id<MTLFence> cleared = [D newFence];   // a heap's resources are untracked unless its descriptor says otherwise
      if (hi == 2) {
        re = [cb renderCommandEncoderWithDescriptor:passColor(t, MTLLoadActionClear, MTLClearColorMake(0.25, 0.5, 0.75, 1))];
        [re updateFence:cleared afterStages:MTLRenderStageFragment];
        [re endEncoding];
      } else {
        uint8_t blocks[512];
        uint32_t state = 0x2468ace;
        for (int i = 0; i < 512; i++) { state = state * 1103515245u + 12345u; blocks[i] = (uint8_t)(state >> 16); }
        [t replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:blocks bytesPerRow:0];
      }
      id<MTLFunction> fs = [lib newFunctionWithName:@"bag_fs"];
      id<MTLArgumentEncoder> ae = [fs newArgumentEncoderWithBufferIndex:0];
      id<MTLBuffer> bag = buf(NULL, ae.encodedLength);
      [ae setArgumentBuffer:bag offset:0];
      [ae setTexture:t atIndex:0];
      re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0))];
      if (hi == 2) [re waitForFence:cleared beforeStages:MTLRenderStageFragment];
      [re setRenderPipelineState:ps];
      [re useHeap:heap stages:MTLRenderStageFragment];
      [re setFragmentBuffer:bag offset:0 atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      return capReadback(cb, lib, @[rt], nil, 0.006f);
    });
  }
  // a placement heap: two buffers and a texture at chosen offsets, one of them aliased; a linear texture over a buffer of the heap
  add(@"cap.family.heap", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"constant uint add [[function_constant(0)]];\nkernel void fill_cs(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = (i + add) * 0x01010101u; }\n"
        "kernel void read_cs(device float4 *o [[buffer(0)]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]]) {\n"
        "  for (uint i = 0; i < 4; ++i) { o[i] = a.read(uint2(i, i)); o[4 + i] = b.read(uint2(i, i)); } }\n", &e);
    if (!lib) return e;
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    const uint32_t add3 = 3;
    [values setConstantValue:&add3 type:MTLDataTypeUInt atIndex:0];
    NSError *error = nil;
    id<MTLFunction> f = [lib newFunctionWithName:@"fill_cs" constantValues:values error:&error];
    id<MTLComputePipelineState> fill = f ? [D newComputePipelineStateWithFunction:f error:&error] : nil;
    if (!fill) return error.localizedDescription ?: @"specialized pipeline";
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate; td.usage = MTLTextureUsageShaderRead;
    const MTLSizeAndAlign size = [D heapTextureSizeAndAlignWithDescriptor:td];
    const NSUInteger unit = 65536;
    if (size.align > unit) return @"texture alignment";
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypePlacement; hd.storageMode = MTLStorageModePrivate; hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
    hd.size = 2 * unit + ((size.size + unit - 1) & ~(unit - 1));
    id<MTLHeap> heap = [D newHeapWithDescriptor:hd];
    const MTLResourceOptions options = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked;
    id<MTLBuffer> first = [heap newBufferWithLength:4096 options:options offset:unit], alias = [heap newBufferWithLength:4096 options:options offset:unit];
    id<MTLTexture> t = [heap newTextureWithDescriptor:td offset:2 * unit];
    if (!first || !alias || !t || first.heapOffset != unit || t.heapOffset != 2 * unit) return @"placement heap resources";
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:fill];
    [ce setBuffer:first offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [ce endEncoding];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:alias sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:1024 sourceSize:MTLSizeMake(16, 16, 1) toTexture:t destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [be endEncoding];
    td.width = 16; td.height = 4;
    id<MTLTexture> line = [alias newTextureWithDescriptor:td offset:0 bytesPerRow:MAX(256, [D minimumLinearTextureAlignmentForPixelFormat:td.pixelFormat])];
    if (!line) return @"linear texture";
    return capReadback(cb, lib, @[t, line], nil, 0.003f);
  });
  // a pipeline goes through a binary archive on disk and is made from it alone
  add(@"cap.family.archive", ^NSString * {
    NSString *e = nil;
    NSError *error = nil;
    id<MTLLibrary> lib = capLibrary(@"kernel void read_cs(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { for (uint k = 0; k < 16; ++k) o[k] = float4(k, k * k, i, 1); }\n", &e);
    if (!lib) return e;
    MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
    pd.computeFunction = [lib newFunctionWithName:@"read_cs"];
    NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"mtlmatrix-%d.metalarchive", getpid()]]];
    id<MTLBinaryArchive> archive = [D newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
    if (![archive addComputePipelineFunctionsWithDescriptor:pd error:&error] || ![archive serializeToURL:url error:&error]) return error.localizedDescription ?: @"archive";
    MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
    ad.url = url;
    archive = [D newBinaryArchiveWithDescriptor:ad error:&error];
    [[NSFileManager defaultManager] removeItemAtURL:url error:NULL];
    if (!archive) return error.localizedDescription ?: @"archive from disk";
    pd.binaryArchives = @[archive];
    id<MTLComputePipelineState> ps = [D newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&error];
    if (!ps) return error.localizedDescription ?: @"the archive misses the pipeline";
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    return capReadback(cb, lib, @[], nil, 0);
  });
}
static void famCapFamily(void) {
  famCapFamilyRows();
  for (size_t i = 0; i < sizeof CAP_COLOR_FMTS / sizeof *CAP_COLOR_FMTS; i++) {
    const CapColorFmt *F = &CAP_COLOR_FMTS[i];
    add([NSString stringWithFormat:@"cap.family.fmt.%s", F->name], ^NSString * { return capColorFormat(F); });
  }
  // the argument tables at their limits: row 0 = texture i, row 1 = texture i through sampler i, row 2 = 60 scalar inputs made of
  // attribute i, vertex texture i and i; "array" indexes array<texture2d, 31> and array<sampler, 16> with a buffer's value
  for (int v = 0; v < 2; v++) {
    add(v ? @"cap.family.tables.array" : @"cap.family.tables", ^NSString * {
      NSString *body = [NSString stringWithFormat:
          @"struct In { %@ };\nstruct Out { float4 position [[position]]; %@ };\n"
          "vertex Out limits_vs(In in [[stage_in]], uint id [[vertex_id]], %@) {\n  Out o; o.position = float4(float2(id & 1, id >> 1) * 4 - 1, 0.5, 1);\n"
          "  const float a[31] = {%@}; const float t[31] = {%@};\n%@\n  return o; }\n"
          "fragment float4 limits_fs(Out in [[stage_in]], %@, %@) {\n  const int x = int(in.position.x), y = int(in.position.y);\n"
          "  if (y == 0) { switch (x) { %@ } }\n  if (y == 1) { switch (x) { %@ } }\n  if (y == 2) { switch (x) { %@ } }\n  return float4(-1); }\n"
          "fragment float4 array_fs(float4 p [[position]], array<texture2d<float>, 31> t [[texture(0)]], array<sampler, 16> s [[sampler(0)]],\n"
          "                         constant uint &shift [[buffer(0)]]) {\n  float4 r = 0; const uint x = uint(p.x);\n"
          "  for (uint i = 0; i < 31; ++i) { const uint k = (i + shift) %% 31; const float4 c = p.y < 1 ? t[k].read(uint2(0)) : t[k].sample(s[k %% 16], float2(0.5));\n"
          "    if (k == x) r = c; }\n  return r; }\n",
          capList(31, "float2 a# [[attribute(#)]];", " "), capList(60, "float v#;", " "), capList(31, "texture2d<float> t# [[texture(#)]]", ", "),
          capList(31, "in.a#.x + in.a#.y", ", "), capList(31, "t#.read(uint2(0)).x", ", "), capList(60, "  o.v# = a[# % 31] + t[# % 31] + #;", "\n"),
          capList(31, "texture2d<float> t# [[texture(#)]]", ", "), capList(16, "sampler s# [[sampler(#)]]", ", "),
          capList(31, "case #: return t#.read(uint2(0));", " "), capList(16, "case #: return t#.sample(s#, float2(0.5));", " "),
          capList(60, "case #: return float4(in.v#);", " ")];
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(body, &e);
      if (!lib) return e;
      const int W = 60, H = v ? 2 : 3;
      id<MTLRenderPipelineState> ps = capRender(lib, v ? @"full_vs" : @"limits_vs", v ? @"array_fs" : @"limits_fs", ^(MTLRenderPipelineDescriptor *d) {
        if (v) return;
        MTLVertexDescriptor *a = [MTLVertexDescriptor vertexDescriptor];
        for (int i = 0; i < 31; i++) {
          a.attributes[i].format = MTLVertexFormatFloat2;
          a.attributes[i].offset = 4 * (i % 3);
          a.attributes[i].bufferIndex = i;
          a.layouts[i].stride = 16;
        }
        d.vertexDescriptor = a;
      }, &e);
      if (!ps) return e;
      id<MTLTexture> rt = target(MTLPixelFormatRGBA32Float, W, H);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
      [re setRenderPipelineState:ps];
      for (int i = 0; i < 31; i++) {
        id<MTLTexture> t = capTexture(MTLPixelFormatRGBA32Float, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeShared);
        const float c[4] = {i + 0.25f, 100.0f - i, i * i, 1};
        [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:c bytesPerRow:16];
        [re setFragmentTexture:t atIndex:i];
        if (!v) {
          float data[16];
          for (int k = 0; k < 16; k++) data[k] = 1000 * i + 7 * (k % 4);       // the same for every vertex
          [re setVertexTexture:t atIndex:i];
          [re setVertexBytes:data length:sizeof data atIndex:i];
        }
      }
      for (int i = 0; i < 16; i++) [re setFragmentSamplerState:[D newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:i];
      const uint32_t shift = 5;
      [re setFragmentBytes:&shift length:4 atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      if ((e = finish(cb))) return e;
      gTol = tolF(0.02f, 0);
      return readColor(rt, 0, 0, NO);
    });
  }
  // 31 threadgroup arguments, 512 threads, and the whole 16 KB of threadgroup memory
  add(@"cap.family.threadgroup", ^NSString * {
    NSString *e = nil;
    id<MTLComputePipelineState> ps = capKernel([NSString stringWithFormat:
        @"kernel void tg(device float *out [[buffer(0)]], uint i [[thread_index_in_threadgroup]], %@) {\n"
        "  if (i < 4) { %@ }\n  threadgroup_barrier(mem_flags::mem_threadgroup);\n  float r = 0; %@\n  out[i] = r; }\n",
        capList(31, "threadgroup float *g# [[threadgroup(#)]]", ", "), capList(31, "g#[i] = # * 4 + i;", " "),
        capList(31, "r += g#[(i + #) & 3] * (# + 1);", " ")], @"tg", &e);
    if (!ps) return e;
    if (ps.maxTotalThreadsPerThreadgroup < 512) return @"maxTotalThreadsPerThreadgroup < 512";
    id<MTLBuffer> out = buf(NULL, 1024 * 4);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:ps];
    [ce setBuffer:out offset:0 atIndex:0];
    for (int i = 0; i < 31; i++) [ce setThreadgroupMemoryLength:16 atIndex:i];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(512, 1, 1)];
    id<MTLComputePipelineState> mem = capKernel(@"kernel void tgmem(device float *out [[buffer(0)]], threadgroup float *g [[threadgroup(0)]], uint i [[thread_index_in_threadgroup]]) {\n"
        "  for (uint k = 0; k < 8; ++k) g[i * 8 + k] = i * 8 + k;\n  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "  float r = 0; for (uint k = 0; k < 8; ++k) r += g[(511 - i) * 8 + k];\n  out[512 + i] = r; }\n", @"tgmem", &e);
    if (!mem) { [ce endEncoding]; return e; }
    [ce setComputePipelineState:mem];
    [ce setThreadgroupMemoryLength:16384 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(512, 1, 1)];
    [ce endEncoding];
    if ((e = finish(cb))) return e;
    readBufferF32(out, 1024);
    gTol = tolF(0, 0);
    return nil;
  });
  // constant buffers at every multiple of four bytes, in a kernel and in a fragment function
  add(@"cap.family.constant-offset", ^NSString * {
    NSString *e = nil;
    NSString *params = capList(30, "constant packed_float4 &c# [[buffer(#)]]", ", "), *pick = capList(30, "case #: return c#;", " ");
    id<MTLLibrary> lib = capLibrary([NSString stringWithFormat:
        @"fragment float4 offset_fs(float4 p [[position]], %@) { switch (int(p.x)) { %@ } return 0; }\n"
        "static float4 pick(uint x, %@) { switch (x) { %@ } return 0; }\n"
        "kernel void offset_cs(device float4 *out [[buffer(30)]], uint i [[thread_position_in_grid]], %@) { out[i] = pick(i, %@); }\n",
        params, pick, capList(30, "constant packed_float4 &c#", ", "), pick, params, capList(30, "c#", ", ")], &e);
    if (!lib) return e;
    id<MTLRenderPipelineState> ps = capRender(lib, @"full_vs", @"offset_fs", nil, &e);
    if (!ps) return e;
    NSError *ne = nil;
    id<MTLComputePipelineState> cs = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"offset_cs"] error:&ne];
    if (!cs) return ne.localizedDescription ?: @"compute pipeline";
    float words[64];
    for (int i = 0; i < 64; i++) words[i] = i * 3 + 1;
    id<MTLBuffer> b = buf(words, sizeof words), out = buf(NULL, 30 * 16);
    id<MTLTexture> rt = target(MTLPixelFormatRGBA32Float, 30, 1);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
    [re setRenderPipelineState:ps];
    for (int i = 0; i < 30; i++) [re setFragmentBuffer:b offset:4 * i atIndex:i];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cs];
    for (int i = 0; i < 30; i++) [ce setBuffer:b offset:4 * i atIndex:i];
    [ce setBuffer:out offset:0 atIndex:30];
    [ce dispatchThreadgroups:MTLSizeMake(30, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];
    if ((e = finish(cb))) return e;
    readBufferF32(out, 120);
    gTol = tolF(0, 0);
    return readColor(rt, 0, 0, NO);
  });
  // 64-bit integer math (Apple3), in a kernel and in a fragment function
  for (int v = 0; v < 2; v++) {
    add(v ? @"cap.family.int64.fragment" : @"cap.family.int64.kernel", ^NSString * {
      NSString *e = nil;
      NSString *ops = @"static ulong op(uint k, ulong a, ulong b) {\n  const long s = as_type<long>(a), t = as_type<long>(b);\n  switch (k) {\n"
          "  case 0: return a + b; case 1: return a - b; case 2: return a * b; case 3: return a / (b | 1); case 4: return a % (b | 1);\n"
          "  case 5: return as_type<ulong>(s / (t | 1)); case 6: return as_type<ulong>(s % (t | 1)); case 7: return a << (b & 63); case 8: return a >> (b & 63);\n"
          "  case 9: return as_type<ulong>(s >> (b & 63)); case 10: return a & b; case 11: return a | b; case 12: return a ^ ~b;\n"
          "  case 13: return ulong(a < b) | ulong(s < t) << 1 | ulong(a == b) << 2 | ulong(s >= t) << 3; case 14: return min(a, b); case 15: return as_type<ulong>(max(s, t));\n"
          "  case 16: return ulong(uint(a)) * ulong(uint(b)); case 17: return as_type<ulong>(long(int(a)) * long(int(b)));\n"
          "  case 18: return as_type<uint>(float(a)); case 19: return as_type<uint>(float(s)); case 20: return as_type<ulong>(abs(s)); case 21: return popcount(a);\n"
          "  case 22: return clz(a); default: return as_type<ulong>(uint2(as_type<uint2>(a).y, as_type<uint2>(b).x)); } }\n"
          "static uint2 cell(uint i, constant ulong *v) { return as_type<uint2>(op(i % 24, v[i / 24], v[(i / 24 * 5 + 3) % 8])); }\n"
          "kernel void int64_cs(device uint2 *out [[buffer(1)]], constant ulong *v [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = cell(i, v); }\n"
          "fragment float4 int64_fs(float4 p [[position]], constant ulong *v [[buffer(0)]]) { const uint2 r = cell(uint(p.y) * 24 + uint(p.x), v);\n"
          "  return float4(r.x & 0xffff, r.x >> 16, r.y & 0xffff, r.y >> 16); }\n";
      static const uint64_t values[8] = {0, 1, 0xffffffffull, 0x100000000ull, 0x8000000000000000ull, 0xfffffffffffffff3ull, 0x123456789abcdef1ull, 0x0000000700000005ull};
      gTol = tolF(0, 0);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      if (v) {
        id<MTLLibrary> lib = capLibrary(ops, &e);
        id<MTLRenderPipelineState> ps = lib ? capRender(lib, @"full_vs", @"int64_fs", nil, &e) : nil;
        if (!ps) return e;
        id<MTLTexture> rt = target(MTLPixelFormatRGBA32Float, 24, 8);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
        [re setRenderPipelineState:ps];
        [re setFragmentBytes:values length:sizeof values atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        return finish(cb) ?: readColor(rt, 0, 0, NO);
      }
      id<MTLComputePipelineState> ps = capKernel(ops, @"int64_cs", &e);
      if (!ps) return e;
      id<MTLBuffer> out = buf(NULL, 192 * 8);
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:ps];
      [ce setBytes:values length:sizeof values atIndex:0];
      [ce setBuffer:out offset:0 atIndex:1];
      [ce dispatchThreadgroups:MTLSizeMake(192, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      [ce endEncoding];
      if ((e = finish(cb))) return e;
      readBufferU32(out, 384);
      return nil;
    });
  }
  // extract / insert / reverse bits, SIMD barrier, 16-bit texture coordinates (Apple2)
  add(@"cap.family.functions", ^NSString * {
    NSString *e = nil;
    id<MTLComputePipelineState> ps = capKernel(
        @"kernel void functions(device uint4 *out [[buffer(0)]], texture2d<uint> t [[texture(0)]], texture2d<uint, access::write> w [[texture(1)]],\n"
        "    threadgroup uint *g [[threadgroup(0)]], uint i [[thread_index_in_threadgroup]], ushort2 p [[thread_position_in_grid]]) {\n"
        "  const uint v = i * 0x9e3779b9u;\n  g[i] = v; simdgroup_barrier(mem_flags::mem_threadgroup);\n  const uint own = g[i];\n"
        "  w.write(uint4(t.read(p).x + 1), ushort2(p.y, p.x)); w.fence();\n"
        "  threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_texture);\n"
        "  out[2 * i] = uint4(extract_bits(v, i % 27, 5), insert_bits(v, i, i % 25, 7), reverse_bits(v), own);\n"
        "  out[2 * i + 1] = uint4(as_type<uint>(extract_bits(as_type<int>(v), i % 27, 5)), t.read(ushort2(63 - i, 0) & ushort2(7), ushort(0)).x, ctz(v), popcount(v)); }\n",
        @"functions", &e);
    if (!ps) return e;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [D newTextureWithDescriptor:td], w = [D newTextureWithDescriptor:td];
    uint32_t v[64], got[64];
    for (int i = 0; i < 64; i++) v[i] = i * 1000003u;
    [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:v bytesPerRow:32];
    id<MTLBuffer> out = buf(NULL, 128 * 16);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:ps];
    [ce setBuffer:out offset:0 atIndex:0];
    [ce setTexture:t atIndex:0];
    [ce setTexture:w atIndex:1];
    [ce setThreadgroupMemoryLength:256 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding];
    if ((e = finish(cb))) return e;
    readBufferU32(out, 512);
    [w getBytes:got bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; i++)
      if (got[i % 8 * 8 + i / 8] != v[i] + 1) return @"a write at 16-bit coordinates went to another texel";
    gTol = tolF(0, 0);
    return nil;
  });
  // sample_compare with an explicit level, a bias and gradients over a depth mip chain (Apple2: bias and gradient)
  add(@"cap.family.compare", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(
        @"fragment float4 compare_fs(float4 p [[position]], depth2d<float> d [[texture(0)]], depth2d_array<float> a [[texture(1)]], depthcube<float> c [[texture(2)]], sampler s [[sampler(0)]]) {\n"
        "  const float2 uv = p.xy / 64; const float r = (floor(p.y / 8) + 0.5) / 8; const float b = floor(p.x / 16);\n"
        "  const float3 dir = float3(1, uv.y - 0.5, uv.x - 0.5);\n"
        "  return float4(d.sample_compare(s, uv, r, bias(b)), d.sample_compare(s, uv, r, gradient2d(float2(exp2(b) / 64, 0), float2(0, exp2(b) / 64))),\n"
        "                a.sample_compare(s, uv, 1, r, bias(b)), c.sample_compare(s, dir, r, level(b))); }\n", &e);
    id<MTLRenderPipelineState> ps = lib ? capRender(lib, @"full_vs", @"compare_fs", nil, &e) : nil;
    if (!ps) return e;
    id<MTLTexture> depth[3];
    const MTLTextureType types[] = {MTLTextureType2D, MTLTextureType2DArray, MTLTextureTypeCube};
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    for (int k = 0; k < 3; k++) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
      td.textureType = types[k]; td.mipmapLevelCount = 4; td.arrayLength = k == 1 ? 2 : 1;
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
      depth[k] = [D newTextureWithDescriptor:td];
      for (int s = 0; s < (k == 2 ? 6 : k + 1); s++) for (int l = 0; l < 4; l++) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = depth[k]; rp.depthAttachment.level = l; rp.depthAttachment.slice = s;
        rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = 0.2 + 0.2 * l;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
      }
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
    sd.compareFunction = MTLCompareFunctionLess;
    id<MTLTexture> rt = target(MTLPixelFormatRGBA32Float, 64, 64);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
    [re setRenderPipelineState:ps];
    for (int k = 0; k < 3; k++) [re setFragmentTexture:depth[k] atIndex:k];
    [re setFragmentSamplerState:[D newSamplerStateWithDescriptor:sd] atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    gTol = tolF(0.01f, 0);
    return finish(cb) ?: readColor(rt, 0, 0, NO);
  });
  // ETC2 and EAC (Apple1): sixteen blocks of fixed pseudo-random bits, every texel
  static const struct { MTLPixelFormat f; const char *n; int bytes; } etc[] = {
    {MTLPixelFormatEAC_R11Unorm, "r11", 8}, {MTLPixelFormatEAC_R11Snorm, "r11s", 8}, {MTLPixelFormatEAC_RG11Unorm, "rg11", 16},
    {MTLPixelFormatEAC_RG11Snorm, "rg11s", 16}, {MTLPixelFormatEAC_RGBA8, "rgba8", 16}, {MTLPixelFormatEAC_RGBA8_sRGB, "rgba8srgb", 16},
    {MTLPixelFormatETC2_RGB8, "rgb8", 8}, {MTLPixelFormatETC2_RGB8_sRGB, "rgb8srgb", 8}, {MTLPixelFormatETC2_RGB8A1, "rgb8a1", 8},
    {MTLPixelFormatETC2_RGB8A1_sRGB, "rgb8a1srgb", 8}};
  for (int fi = 0; fi < 10; fi++) {
    const MTLPixelFormat pf = etc[fi].f; const int bytes = etc[fi].bytes;
    add([NSString stringWithFormat:@"cap.family.etc.%s", etc[fi].n], ^NSString * {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:16 height:16 mipmapped:NO];
      td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
      id<MTLTexture> t = [D newTextureWithDescriptor:td];
      if (!t) return @"unsupported: ETC2 / EAC texture";
      uint8_t blocks[256];
      uint32_t x = 0x1234567;
      for (int i = 0; i < 256; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; blocks[i] = (uint8_t)(x >> 11); }
      [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:blocks bytesPerRow:4 * bytes];
      TUni tu = {16, 16, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      NSString *e = drawTextured(t, nil, "fs_tex_read", tu, 16, 16);
      gTol = tolF(0.006f, 0);
      return e;
    });
  }
  // blits of multisample textures (Apple2): the copy resolves to the picture of the original
  add(@"cap.family.msaa-blit", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"fragment float4 slant_fs(float4 p [[position]], uint s [[sample_id]]) { return float4(p.x / 32, p.y / 32, s / 4.0, 1); }\n", &e);
    id<MTLRenderPipelineState> ps = lib ? capRender(lib, @"full_vs", @"slant_fs", ^(MTLRenderPipelineDescriptor *pd) { pd.rasterSampleCount = 4; }, &e) : nil;
    if (!ps) return e;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
    td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> a = [D newTextureWithDescriptor:td], b = [D newTextureWithDescriptor:td], rt = target(MTLPixelFormatRGBA32Float, 32, 32);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(a, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
    [re setRenderPipelineState:ps];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
              toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [be endEncoding];
    MTLRenderPassDescriptor *rp = passColor(b, MTLLoadActionLoad, MTLClearColorMake(0, 0, 0, 1));
    rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    rp.colorAttachments[0].resolveTexture = rt;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    gTol = tolF(0.001f, 0);
    return finish(cb) ?: readColor(rt, 0, 0, NO);
  });
  // barriers inside a compute indirect command buffer (Apple3): each command needs the one before it
  add(@"cap.family.icb-barrier", ^NSString * {
    NSString *e = nil;
    id<MTLLibrary> lib = capLibrary(@"kernel void turn(device uint *v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[64 + i] = v[i]; }\n"
                                     "kernel void back(device uint *v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] = v[64 + ((i + 7) & 63)] * 5 + i; }\n", &e);
    if (!lib) return e;
    id<MTLComputePipelineState> ps[2];
    for (int k = 0; k < 2; k++) {
      MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
      pd.computeFunction = [lib newFunctionWithName:k ? @"back" : @"turn"];
      pd.supportIndirectCommandBuffers = YES;
      NSError *ne = nil;
      if (!(ps[k] = [D newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&ne])) return ne.localizedDescription;
    }
    uint32_t seed[128];
    for (int i = 0; i < 128; i++) seed[i] = i * 77 + 5;
    id<MTLBuffer> b = buf(seed, sizeof seed);
    MTLIndirectCommandBufferDescriptor *id_ = [MTLIndirectCommandBufferDescriptor new];
    id_.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    id_.inheritBuffers = NO; id_.inheritPipelineState = NO; id_.maxKernelBufferBindCount = 1;
    id<MTLIndirectCommandBuffer> icb = [D newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:16 options:0];
    if (!icb) return @"unsupported: indirect command buffer";
    for (int i = 0; i < 16; i++) {
      id<MTLIndirectComputeCommand> c = [icb indirectComputeCommandAtIndex:i];
      [c setComputePipelineState:ps[i & 1]];
      [c setKernelBuffer:b offset:0 atIndex:0];
      if (i) [c setBarrier];
      [c concurrentDispatchThreadgroups:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce useResource:b usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, 16)];
    [ce endEncoding];
    if ((e = finish(cb))) return e;
    readBufferU32(b, 128);
    gTol = tolF(0, 0);
    return nil;
  });
  // indirect command buffers a kernel encodes (Apple3): dispatches, and draws into a picture
  for (int v = 0; v < 2; v++) {
    add(v ? @"cap.family.icb-gpu.render" : @"cap.family.icb-gpu.compute", ^NSString * {
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(
          @"struct Commands { command_buffer cmds [[id(0)]]; };\n"
          "kernel void encode_compute(uint i [[thread_position_in_grid]], device Commands &icb [[buffer(0)]], device uint *o [[buffer(1)]]) {\n"
          "  compute_command c(icb.cmds, i); c.set_kernel_buffer(o + i * 4, 0);\n"
          "  if (i % 3 == 2) c.reset(); else c.concurrent_dispatch_threadgroups(uint3(1 + i % 2, 1, 1), uint3(2, 1, 1)); }\n"
          "kernel void leaf(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i + 100; }\n"
          "kernel void encode_render(uint i [[thread_position_in_grid]], device Commands &icb [[buffer(0)]], device float4 *v [[buffer(1)]], device float4 *c [[buffer(2)]]) {\n"
          "  for (uint k = 0; k < 3; k++) v[3 * i + k] = float4(float2(k & 1, k >> 1) * 0.5 + float2(i & 1, i >> 1) - 1, 0.5, 1);\n"
          "  c[i] = float4(i & 1, (i >> 1) * 0.5, 0.25 * i, 1);\n"
          "  render_command r(icb.cmds, i); r.set_vertex_buffer(v + 3 * i, 0); r.set_fragment_buffer(c + i, 0);\n"
          "  r.draw_primitives(primitive_type::triangle, 0, 3, 1, 0); }\n"
          "vertex float4 icb_vs(device float4 *v [[buffer(0)]], uint i [[vertex_id]]) { return v[i]; }\n"
          "fragment float4 icb_fs(device float4 *c [[buffer(0)]]) { return *c; }\n", &e);
      if (!lib) return e;
      NSError *ne = nil;
      id<MTLFunction> encode = [lib newFunctionWithName:v ? @"encode_render" : @"encode_compute"];
      id<MTLComputePipelineState> ep = [D newComputePipelineStateWithFunction:encode error:&ne], leaf = nil;
      if (!ep) return ne.localizedDescription ?: @"encoding pipeline";
      MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
      desc.commandTypes = v ? MTLIndirectCommandTypeDraw : MTLIndirectCommandTypeConcurrentDispatch;
      desc.inheritBuffers = NO; desc.inheritPipelineState = YES;
      if (v) { desc.maxVertexBufferBindCount = 1; desc.maxFragmentBufferBindCount = 1; } else desc.maxKernelBufferBindCount = 1;
      const int n = v ? 4 : 12;
      id<MTLIndirectCommandBuffer> icb = [D newIndirectCommandBufferWithDescriptor:desc maxCommandCount:n options:MTLResourceStorageModePrivate];
      if (!icb) return @"unsupported: indirect command buffer";
      id<MTLArgumentEncoder> ae = [encode newArgumentEncoderWithBufferIndex:0];
      id<MTLBuffer> args = buf(NULL, ae.encodedLength ?: 8), a = buf(NULL, 1024), c = buf(NULL, 1024);
      [ae setArgumentBuffer:args offset:0];
      [ae setIndirectCommandBuffer:icb atIndex:0];
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
      [be resetCommandsInBuffer:icb withRange:NSMakeRange(0, n)];
      [be endEncoding];
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:ep];
      [ce setBuffer:args offset:0 atIndex:0];
      [ce setBuffer:a offset:0 atIndex:1];
      [ce setBuffer:c offset:0 atIndex:2];
      [ce useResource:icb usage:MTLResourceUsageWrite];
      [ce dispatchThreadgroups:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      [ce endEncoding];
      gTol = tolF(0.001f, 0);
      if (!v) {
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.computeFunction = [lib newFunctionWithName:@"leaf"];
        pd.supportIndirectCommandBuffers = YES;
        if (!(leaf = [D newComputePipelineStateWithDescriptor:pd options:0 reflection:nil error:&ne])) return ne.localizedDescription;
        ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:leaf];
        [ce useResource:a usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, n)];
        [ce endEncoding];
        if ((e = finish(cb))) return e;
        readBufferU32(a, 64);
        return nil;
      }
      id<MTLRenderPipelineState> ps = capRender(lib, @"icb_vs", @"icb_fs", ^(MTLRenderPipelineDescriptor *pd) { pd.supportIndirectCommandBuffers = YES; }, &e);
      if (!ps) return e;
      id<MTLTexture> rt = target(MTLPixelFormatRGBA32Float, 32, 32);
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 1))];
      [re setRenderPipelineState:ps];
      [re useResource:a usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
      [re useResource:c usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
      [re executeCommandsInBuffer:icb withRange:NSMakeRange(0, n)];
      [re endEncoding];
      return finish(cb) ?: readColor(rt, 0, 0, NO);
    });
  }
  // fast resource loading (Apple2) into a private texture, waited for by a GPU command buffer
  add(@"cap.family.mtlio", ^NSString * {
    float texels[64 * 64 * 4];
    for (int i = 0; i < 64 * 64 * 4; i++) texels[i] = (i * 37 % 1021) / 1021.0f;
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"mtlmatrix-io-%d.bin", getpid()]];
    if (![[NSData dataWithBytes:texels length:sizeof texels] writeToFile:path atomically:YES]) return @"no file";
    NSError *ne = nil;
    id<MTLIOFileHandle> h = [D newIOFileHandleWithURL:[NSURL fileURLWithPath:path] error:&ne];
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    id<MTLIOCommandQueue> io = h ? [D newIOCommandQueueWithDescriptor:[MTLIOCommandQueueDescriptor new] error:&ne] : nil;
    if (!io) return ne.localizedDescription ?: @"unsupported: MTLIO";
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:64 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate; td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [D newTextureWithDescriptor:td];
    id<MTLSharedEvent> ev = [D newSharedEvent];
    id<MTLIOCommandBuffer> load = [io commandBuffer];
    [load loadTexture:t slice:0 level:0 size:MTLSizeMake(64, 64, 1) sourceBytesPerRow:1024 sourceBytesPerImage:65536
        destinationOrigin:MTLOriginMake(0, 0, 0) sourceHandle:h sourceHandleOffset:0];
    [load signalEvent:ev value:1];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [load addCompletedHandler:^(id<MTLIOCommandBuffer> c) { dispatch_semaphore_signal(done); }];
    [load commit];
    id<MTLBuffer> out = buf(NULL, sizeof texels);
    id<MTLCommandBuffer> cb = [Q commandBuffer];
    [cb encodeWaitForEvent:ev value:1];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
               toBuffer:out destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:65536];
    [be endEncoding];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) { ev.signaledValue = 1; return @"the I/O command buffer does not complete"; }
    if (load.status != MTLIOStatusComplete) return load.error.localizedDescription ?: @"the load failed";
    NSString *e = finish(cb);
    if (e) return e;
    readBufferF32(out, 64 * 64 * 4);
    gTol = tolF(0, 0);
    return nil;
  });
  // MSAA depth resolve with its three filters (Apple3), stencil resolve: a slanted plane, so the samples of a pixel differ
  for (int v = 0; v < 8; v++) {
    const char *names[] = {"sample0", "min", "max", "memoryless.min", "d16.max", "d32fs8.min", "stencil", "layer"};
    add([NSString stringWithFormat:@"cap.family.resolve.%s", names[v]], ^NSString * {
      const int W = 16, H = 16;
      const MTLPixelFormat pf = v == 4 ? MTLPixelFormatDepth16Unorm : v >= 5 && v < 7 ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
      const BOOL stencil = pf == MTLPixelFormatDepth32Float_Stencil8;
      MTLTextureDescriptor *d = [MTLTextureDescriptor new];
      d.textureType = MTLTextureType2DMultisample;
      d.pixelFormat = pf; d.width = W; d.height = H; d.sampleCount = 4;
      d.usage = MTLTextureUsageRenderTarget;
      d.storageMode = v == 3 && capMemoryless() ? MTLStorageModeMemoryless : MTLStorageModePrivate;
      id<MTLTexture> ms = [D newTextureWithDescriptor:d];
      MTLTextureDescriptor *r = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:W height:H mipmapped:NO];
      r.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      r.storageMode = MTLStorageModePrivate;
      if (v == 7) { r.textureType = MTLTextureType2DArray; r.arrayLength = 3; }
      id<MTLTexture> rt = [D newTextureWithDescriptor:r];
      if (!ms || !rt) return @"unsupported: 4x depth texture";
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(@"vertex float4 slope_vs(uint id [[vertex_id]]) { const float2 p = float2(id & 1, id >> 1) * 4 - 1;\n"
                                       "  return float4(p, 0.5 + 0.21 * p.x + 0.17 * p.y, 1); }\n", &e);
      if (!lib) return e;
      id<MTLRenderPipelineState> ps = capRender(lib, @"slope_vs", nil, ^(MTLRenderPipelineDescriptor *p) {
        p.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
        p.depthAttachmentPixelFormat = pf;
        if (stencil) p.stencilAttachmentPixelFormat = pf;
        p.rasterSampleCount = 4;
      }, &e);
      if (!ps) return e;
      MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
      ds.depthCompareFunction = MTLCompareFunctionLess;           // clear depth 0.6: the plane is behind it in one corner
      ds.depthWriteEnabled = YES;
      if (stencil) ds.backFaceStencil.depthStencilPassOperation = ds.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.depthAttachment.texture = ms;
      rp.depthAttachment.resolveTexture = rt;
      rp.depthAttachment.resolveSlice = v == 7 ? 2 : 0;
      rp.depthAttachment.loadAction = MTLLoadActionClear;
      rp.depthAttachment.clearDepth = 0.6;
      rp.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
      rp.depthAttachment.depthResolveFilter = v == 0 || v == 6 ? MTLMultisampleDepthResolveFilterSample0 : v == 2 || v == 4 ?
          MTLMultisampleDepthResolveFilterMax : MTLMultisampleDepthResolveFilterMin;
      if (stencil) {
        rp.stencilAttachment.texture = ms;
        rp.stencilAttachment.resolveTexture = rt;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 3;
        rp.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
      }
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      [re setDepthStencilState:[D newDepthStencilStateWithDescriptor:ds]];
      [re setStencilReferenceValue:77];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      if ((e = finish(cb))) return e;
      gTol = tolF(v == 6 ? 0 : 0.0001f, 0);
      id<MTLBuffer> out = buf(NULL, W * H * 4);
      const BOOL s8 = v == 6;
      const int bpp = s8 ? 1 : pf == MTLPixelFormatDepth16Unorm ? 2 : 4;
      cb = [Q commandBuffer];
      id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
      [be copyFromTexture:rt sourceSlice:v == 7 ? 2 : 0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:out
          destinationOffset:0 destinationBytesPerRow:W * bpp destinationBytesPerImage:W * H * bpp
                    options:!stencil ? MTLBlitOptionNone : s8 ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil];
      [be endEncoding];
      if ((e = finish(cb))) return e;
      float values[256];
      for (int i = 0; i < W * H; i++)
        values[i] = bpp == 1 ? ((uint8_t *)out.contents)[i] : bpp == 2 ? ((uint16_t *)out.contents)[i] / 65535.0f : ((float *)out.contents)[i];
      readBufferF32(buf(values, sizeof values), W * H);
      return nil;
    });
  }
  // dual-source blending (Apple2): the four source-1 factors
  for (int v = 0; v < 4; v++) {
    const char *names[] = {"color", "one-minus-color", "alpha", "one-minus-alpha"};
    add([NSString stringWithFormat:@"cap.family.dualsource.%s", names[v]], ^NSString * {
      NSString *e = nil;
      id<MTLLibrary> lib = capLibrary(@"struct Two { float4 a [[color(0), index(0)]]; float4 b [[color(0), index(1)]]; };\n"
          "fragment Two two_fs(float4 p [[position]]) { const float x = p.x / 16, y = p.y / 16;\n"
          "  return {float4(x, y, 0.5, 0.75), float4(y, x, 1 - x, 1 - y)}; }\n", &e);
      if (!lib) return e;
      const MTLBlendFactor f[] = {MTLBlendFactorSource1Color, MTLBlendFactorOneMinusSource1Color, MTLBlendFactorSource1Alpha, MTLBlendFactorOneMinusSource1Alpha};
      const MTLBlendFactor rgb = f[v], alpha = f[v | 2];
      id<MTLRenderPipelineState> ps = capRender(lib, @"full_vs", @"two_fs", ^(MTLRenderPipelineDescriptor *d) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
        c.pixelFormat = MTLPixelFormatRGBA16Float;
        c.blendingEnabled = YES;
        c.sourceRGBBlendFactor = MTLBlendFactorOne; c.destinationRGBBlendFactor = rgb;
        c.sourceAlphaBlendFactor = MTLBlendFactorOne; c.destinationAlphaBlendFactor = alpha;
      }, &e);
      if (!ps) return e;
      id<MTLTexture> rt = target(MTLPixelFormatRGBA16Float, 16, 16);
      id<MTLCommandBuffer> cb = [Q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:passColor(rt, MTLLoadActionClear, MTLClearColorMake(0.25, 0.5, 0.75, 1))];
      [re setRenderPipelineState:ps];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      if ((e = finish(cb))) return e;
      gTol = tolF(0.002f, 0);
      return readColor(rt, 0, 0, NO);
    });
  }
}
