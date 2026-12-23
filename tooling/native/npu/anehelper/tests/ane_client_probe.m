// SPDX-License-Identifier: BSD-2-Clause-Patent
// ane_client_probe: drive the system's neural-engine client directly (compile, load, describe, evaluate), with no
// Core ML or Vision in between. On a Mac it gives the reference answers (what the daemon reports about a program and
// the engine's outputs); on the tablet it is the live test driver for the load and request paths.
// usage: ane_client_probe MODEL [OUTDIR [input0.f32 ...]]
//   MODEL    a compiled model folder or an .espresso.net file
//   OUTDIR   evaluate twice and write each output as raw float32 [C,H,W]; inputs are raw float32 [C,H,W] in the
//            daemon's symbol order (missing ones are zero). Without OUTDIR only the description is printed.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
static IOSurfaceRef surf(size_t bytes) {
  return IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(bytes), (id)kIOSurfaceHeight: @1, (id)kIOSurfaceBytesPerElement: @1,
    (id)kIOSurfaceBytesPerRow: @(bytes), (id)kIOSurfaceAllocSize: @(bytes), (id)kIOSurfacePixelFormat: @0});
}
int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc < 2) { fprintf(stderr, "usage: ane_client_probe MODEL [OUTDIR [input.f32 ...]]\n"); return 2; }
    dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
    Class Model = NSClassFromString(@"_ANEModel"), Client = NSClassFromString(@"_ANEClient"), Req = NSClassFromString(@"_ANERequest"), Obj = NSClassFromString(@"_ANEIOSurfaceObject");
    id model = ((id (*)(id, SEL, id, id))objc_msgSend)(Model, NSSelectorFromString(@"modelAtURL:key:"), [NSURL fileURLWithPath:@(argv[1])], @"{\"isegment\":0,\"inputs\":{},\"outputs\":{}}");
    id client = ((id (*)(id, SEL))objc_msgSend)(Client, NSSelectorFromString(@"sharedConnection"));
    NSError *err = nil; NSDictionary *opts = @{};
    BOOL ok = ((BOOL (*)(id, SEL, id, id, unsigned, NSError **))objc_msgSend)(client, NSSelectorFromString(@"compileModel:options:qos:error:"), model, opts, 21, &err);
    if (ok) ok = ((BOOL (*)(id, SEL, id, id, unsigned, NSError **))objc_msgSend)(client, NSSelectorFromString(@"loadModel:options:qos:error:"), model, opts, 21, &err);
    printf("compile+load ok=%d err=%s\n", ok, err ? err.description.UTF8String : "-"); if (!ok) return 1;
    printf("programHandle=%s intermediateBufferHandle=%s queueDepth=%s\n", [[[model valueForKey:@"programHandle"] description] UTF8String],
           [[[model valueForKey:@"intermediateBufferHandle"] description] UTF8String], [[[model valueForKey:@"queueDepth"] description] UTF8String]);
    printf("description=%s\n", [[[model valueForKey:@"modelAttributes"][@"ANEFModelDescription"] description] UTF8String]);
    NSDictionary *net = [[model valueForKey:@"modelAttributes"][@"NetworkStatusList"] firstObject];
    NSArray *ins = net[@"LiveInputList"], *outs = net[@"LiveOutputList"];
    NSMutableArray *io[2] = {[NSMutableArray array], [NSMutableArray array]}, *idx[2] = {[NSMutableArray array], [NSMutableArray array]};
    NSMutableArray *surfs = [NSMutableArray array];
    for (int side = 0; side < 2; side++) { NSArray *list = side ? outs : ins;
      for (NSUInteger i = 0; i < list.count; i++) { NSDictionary *t = list[i];
        printf("%s %lu %s\n", side ? "output" : "input", (unsigned long)i, [[[t description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
        if (argc < 3) continue;
        size_t bytes = [t[@"BatchStride"] unsignedLongValue]; IOSurfaceRef s = surf(bytes);
        size_t C = [t[@"Channels"] unsignedLongValue], H = [t[@"Height"] unsignedLongValue], W = [t[@"Width"] unsignedLongValue], row = [t[@"RowStride"] unsignedLongValue], plane = [t[@"PlaneStride"] unsignedLongValue];
        if (![t[@"Type"] isEqual:@"Float16"] || [t[@"Interleave"] intValue] != 1) { fprintf(stderr, "tensor %s: type/interleave not handled\n", [t[@"Name"] UTF8String]); return 1; }
        IOSurfaceLock(s, 0, NULL); memset(IOSurfaceGetBaseAddress(s), 0, IOSurfaceGetAllocSize(s));
        if (!side && 3 + (int)i < argc) { NSData *d = [NSData dataWithContentsOfFile:@(argv[3 + i])];
          if (d.length != C * H * W * 4) { fprintf(stderr, "input %lu: need %zu floats\n", (unsigned long)i, C * H * W); return 1; }
          const float *f = d.bytes; unsigned char *b = IOSurfaceGetBaseAddress(s);
          for (size_t c = 0; c < C; c++) for (size_t y = 0; y < H; y++) for (size_t x = 0; x < W; x++) { _Float16 v = (_Float16)f[(c * H + y) * W + x]; memcpy(b + c * plane + y * row + x * 2, &v, 2); } }
        IOSurfaceUnlock(s, 0, NULL);
        printf("%s %lu %s [%zu,%zu,%zu] row %zu plane %zu bytes %zu surface id 0x%x\n", side ? "output" : "input", (unsigned long)i, [t[@"Name"] UTF8String], C, H, W, row, plane, bytes, IOSurfaceGetID(s));
        [io[side] addObject:((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(Obj, NSSelectorFromString(@"objectWithIOSurface:"), s)]; [idx[side] addObject:@(i)]; [surfs addObject:(__bridge id)s]; } }
    if (argc < 3) { ((BOOL (*)(id, SEL, id, id, unsigned, NSError **))objc_msgSend)(client, NSSelectorFromString(@"unloadModel:options:qos:error:"), model, opts, 21, &err); return 0; }
    id req = ((id (*)(id, SEL, id, id, id, id, id))objc_msgSend)(Req, NSSelectorFromString(@"requestWithInputs:inputIndices:outputs:outputIndices:procedureIndex:"), io[0], idx[0], io[1], idx[1], @0);
    for (int rep = 0; rep < 2; rep++) { CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent(); err = nil;
      ok = ((BOOL (*)(id, SEL, id, id, id, unsigned, NSError **))objc_msgSend)(client, NSSelectorFromString(@"evaluateWithModel:options:request:qos:error:"), model, opts, req, 21, &err);
      printf("evaluate %d ok=%d ms=%.2f err=%s\n", rep, ok, (CFAbsoluteTimeGetCurrent() - t0) * 1e3, err ? err.description.UTF8String : "-"); if (!ok) return 1; }
    for (NSUInteger i = 0; i < outs.count; i++) { NSDictionary *t = outs[i]; IOSurfaceRef s = (__bridge IOSurfaceRef)surfs[ins.count + i];
      size_t C = [t[@"Channels"] unsignedLongValue], H = [t[@"Height"] unsignedLongValue], W = [t[@"Width"] unsignedLongValue], row = [t[@"RowStride"] unsignedLongValue], plane = [t[@"PlaneStride"] unsignedLongValue];
      NSMutableData *d = [NSMutableData dataWithLength:C * H * W * 4]; float *f = d.mutableBytes;
      IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL); const unsigned char *b = IOSurfaceGetBaseAddress(s);
      for (size_t c = 0; c < C; c++) for (size_t y = 0; y < H; y++) for (size_t x = 0; x < W; x++) { _Float16 v; memcpy(&v, b + c * plane + y * row + x * 2, 2); f[(c * H + y) * W + x] = (float)v; }
      IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
      NSString *safe = [[t[@"Name"] stringByReplacingOccurrencesOfString:@"/" withString:@"_"] stringByReplacingOccurrencesOfString:@"@output" withString:@""];
      [d writeToFile:[NSString stringWithFormat:@"%s/%@.c%zu_h%zu_w%zu.f32", argv[2], safe, C, H, W] atomically:YES]; }
    ((BOOL (*)(id, SEL, id, id, unsigned, NSError **))objc_msgSend)(client, NSSelectorFromString(@"unloadModel:options:qos:error:"), model, opts, 21, &err);
  }
  return 0;
}
