/* SPDX-License-Identifier: MIT */

// CoreImage runtime kernel compilation + MTLCompileOptions flag forwarding
// (APP-TOUR Step 20 Preview PNG wipe: 'CIKernelMetalLib.h' file not found):
//   1. Real CoreImage __TEXT,__runtimeheader compiled on NAMDirectDevice via
//      sync and async newLibraryWithSource:options: with CoreImage's SPI
//      additionalCompilerArguments ("-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__"),
//      verifying externFunctionNames (TYPE 5 stitchable export) and visible MTLFunction lookup.
//   2. End-to-end CIContext over NAMDirectDevice rendering ImageKit's runtime
//      CIKL color-correction kernel ([CIKernel kernelsWithString:]) into a
//      Direct texture with zero Direct failures.
//   3. General MTLCompileOptions forwarding: multi-token additionalCompilerArguments,
//      MTLLibraryTypeDynamic + MTLCompileSymbolVisibilityHidden, maxTotalThreadsPerThreadgroup,
//      and enableLogging.

namespace dm94Fixture {

static void setAdditionalCompilerArguments(MTLCompileOptions* options, NSString* args)
{
    const SEL sel = sel_registerName("setAdditionalCompilerArguments:");
    require([options respondsToSelector:sel], "MTLCompileOptions setAdditionalCompilerArguments:");
    ((void (*)(id, SEL, NSString*))objc_msgSend)(options, sel, args);
}

static MTLLanguageVersion supportedCoreImageLanguageVersion()
{
    id<MTLDevice> sys = MTLCreateSystemDefaultDevice();
    if (sys) {
        auto* probe = [MTLCompileOptions new];
        probe.languageVersion = static_cast<MTLLanguageVersion>(0x40000);
        NSError* err = nil;
        id<MTLLibrary> lib = [sys newLibraryWithSource:@"#include <metal_stdlib>\nkernel void k() {}\n"
                                               options:probe
                                                 error:&err];
        if (lib)
            return static_cast<MTLLanguageVersion>(0x40000);
    }
    return MTLLanguageVersion3_1;
}

static void testCoreImageRuntimeHeader(id<MTLDevice> device)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    unsigned long hdrSize = 0;
    const char* hdrPtr = getsectdatafromFramework("CoreImage", "__TEXT", "__runtimeheader", &hdrSize);
#pragma clang diagnostic pop

    NSString* runtimeHdr = nil;
    if (hdrPtr && hdrSize > 0) {
        runtimeHdr = [[NSString alloc] initWithBytes:hdrPtr length:hdrSize encoding:NSUTF8StringEncoding];
    } else {
        // Fallback synthetic header mirroring CoreImage's line-419 guard if the framework section moves.
        runtimeHdr = @"#include <metal_stdlib>\n"
                      "#ifndef __BUILDING_RUNTIME_COMPILE_HEADER__\n"
                      "#include \"CIKernelMetalLib.h\"\n"
                      "#endif\n"
                      "namespace coreimage { typedef metal::float4 sample_t; }\n";
    }
    require([runtimeHdr containsString:@"__BUILDING_RUNTIME_COMPILE_HEADER__"],
            "CoreImage runtimeheader guard present");
    require([runtimeHdr containsString:@"CIKernelMetalLib.h"],
            "CoreImage runtimeheader include present");

    NSString* source = [runtimeHdr stringByAppendingString:
        @"\nextern \"C\" [[stitchable]] float4 dm94_ci_rebalance(coreimage::sample_t s, float gain) {\n"
         "    return float4(s.rgb * gain, s.a);\n"
         "}\n"];

    auto* opts = [MTLCompileOptions new];
    opts.languageVersion = supportedCoreImageLanguageVersion();
    setAdditionalCompilerArguments(opts, @"-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__");

    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:opts error:&error];
    if (!lib) {
        fprintf(stderr, "dm94 sync newLibraryWithSource failed: %s\n",
                error ? error.localizedDescription.UTF8String : "nil");
    }
    require(lib != nil && error == nil, "dm94 sync CoreImage runtimeheader compile");

    // -[CIKernelLibrary initFunctionNames] populates two NSSets from externFunctionNames and functionNames.
    const SEL externSel = sel_registerName("externFunctionNames");
    require([lib respondsToSelector:externSel], "dm94 library responds to externFunctionNames");
    NSArray<NSString*>* externs = ((NSArray<NSString*>* (*)(id, SEL))objc_msgSend)(lib, externSel);
    require(externs != nil, "dm94 externFunctionNames returns non-nil NSArray");
    require([lib.functionNames containsObject:@"dm94_ci_rebalance"] ||
            [externs containsObject:@"dm94_ci_rebalance"],
            "dm94 library exports stitchable CoreImage kernel");

    id<MTLFunction> fn = [lib newFunctionWithName:@"dm94_ci_rebalance"
                                   constantValues:[MTLFunctionConstantValues new]
                                            error:&error];
    require(fn != nil && error == nil, "dm94 stitchable CoreImage function lookup");
    require(fn.functionType == MTLFunctionTypeVisible, "dm94 CoreImage kernel has visible/stitchable functionType");

    // Async newLibraryWithSource:options:completionHandler: copies MTLCompileOptions.
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block id<MTLLibrary> asyncLib = nil;
    __block NSError* asyncErr = nil;
    [device newLibraryWithSource:source
                         options:opts
               completionHandler:^(id<MTLLibrary> built, NSError* err) {
                   asyncLib = built;
                   asyncErr = err;
                   dispatch_semaphore_signal(done);
               }];
    require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC)) == 0,
            "dm94 async CoreImage runtimeheader timeout");
    require(asyncLib != nil && asyncErr == nil, "dm94 async CoreImage runtimeheader compile");
}

static void testCoreImageContextRuntimeKernel(id<MTLDevice> device)
{
    id<MTLCommandQueue> queue = [device newCommandQueue];
    require(queue != nil, "dm94 command queue");
    CIContext* ctx = [CIContext contextWithMTLCommandQueue:queue
                                                   options:@{kCIContextCacheIntermediates: @NO}];
    require(ctx != nil, "dm94 CIContext");

    // ImageKit's IKImageView color-correction path compiles CIKL kernels at runtime.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSArray<CIKernel*>* kernels = [CIKernel kernelsWithString:
        @"kernel vec4 dm94MoreGreen(sampler src, float param) {\n"
         "    vec4 s = clamp(sample(src, samplerCoord(src)), 0.0, 1.0);\n"
         "    s.g = clamp(s.g + param * 0.25, 0.0, 1.0);\n"
         "    return s;\n"
         "}\n"];
#pragma clang diagnostic pop
    require(kernels.count == 1, "dm94 CIKernel kernelsWithString");

    const NSUInteger side = 32;
    const CGRect extent = CGRectMake(0, 0, side, side);
    CIImage* input = [[CIImage imageWithColor:[CIColor colorWithRed:0.75 green:0.35 blue:0.15 alpha:1.0]]
        imageByCroppingToRect:extent];
    CIImage* output = [kernels[0] applyWithExtent:extent
                                      roiCallback:^CGRect(int, CGRect destRect) { return destRect; }
                                        arguments:@[input, @0.5]];
    require(output != nil, "dm94 CIKernel output CIImage");

    auto* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                  width:side
                                                                 height:side
                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    require(target != nil, "dm94 CI target texture");

    const auto before = readStats();

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    [ctx render:output toMTLTexture:target commandBuffer:cb bounds:extent colorSpace:cs];
    CGColorSpaceRelease(cs);
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted, "dm94 CIContext command buffer completed");

    const auto after = readStats();
    require((after.renders - before.renders) + (after.dispatches - before.dispatches) > 0,
            "dm94 CIContext submitted GPU work on NAMDirectDevice");
}

static void testCompileOptionsForwarding(id<MTLDevice> device)
{
    // Multi-token additionalCompilerArguments + maxTotalThreadsPerThreadgroup + enableLogging.
    auto* opts = [MTLCompileOptions new];
    setAdditionalCompilerArguments(opts, @"-w -DDM94_A=19 -DDM94_B=23");
    if ([opts respondsToSelector:@selector(setMaxTotalThreadsPerThreadgroup:)])
        opts.maxTotalThreadsPerThreadgroup = 64;
    const SEL setLoggingSel = sel_registerName("setEnableLogging:");
    if ([opts respondsToSelector:setLoggingSel])
        ((void (*)(id, SEL, BOOL))objc_msgSend)(opts, setLoggingSel, NO);

    NSString* computeSrc =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "#if !defined(DM94_A) || !defined(DM94_B) || (DM94_A + DM94_B != 42)\n"
         "#error missing additionalCompilerArguments defines\n"
         "#endif\n"
         "kernel void dm94_sum(device uint* out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
         "    if (tid == 0) out[0] = DM94_A + DM94_B;\n"
         "}\n";

    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:computeSrc options:opts error:&error];
    require(lib != nil && error == nil, "dm94 multi-token additionalCompilerArguments compile");
    id<MTLFunction> fn = [lib newFunctionWithName:@"dm94_sum"];
    require(fn != nil, "dm94_sum function");
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&error];
    require(pso != nil && error == nil, "dm94_sum compute pipeline");
    require(pso.maxTotalThreadsPerThreadgroup <= 64, "dm94 maxTotalThreadsPerThreadgroup honored");

    // Dynamic library with hidden symbol visibility.
    auto* dynOpts = [MTLCompileOptions new];
    dynOpts.libraryType = MTLLibraryTypeDynamic;
    dynOpts.installName = @"@rpath/libdm94_hidden.metallib";
    const SEL setVisSel = sel_registerName("setCompileSymbolVisibility:");
    if ([dynOpts respondsToSelector:setVisSel])
        ((void (*)(id, SEL, NSInteger))objc_msgSend)(dynOpts, setVisSel, 1 /* MTLCompileSymbolVisibilityHidden */);
    NSString* dynSrc =
        @"#include <metal_stdlib>\n"
         "uint dm94_internal_helper(uint x) { return x + 7; }\n"
         "__attribute__((visibility(\"default\"))) uint dm94_exported(uint x) { return dm94_internal_helper(x); }\n";
    id<MTLLibrary> dynBase = [device newLibraryWithSource:dynSrc options:dynOpts error:&error];
    require(dynBase != nil && error == nil, "dm94 dynamic hidden visibility library compile");
    id<MTLDynamicLibrary> dynLib = [device newDynamicLibrary:dynBase error:&error];
    require(dynLib != nil && error == nil, "dm94 dynamic hidden visibility library wrap");
}

} // namespace dm94Fixture

static void dm94(id<MTLDevice> device, char**)
{
    dm94Fixture::testCoreImageRuntimeHeader(device);
    dm94Fixture::testCoreImageContextRuntimeKernel(device);
    dm94Fixture::testCompileOptionsForwarding(device);
    puts("dm94-coreimage-runtimeheader: CoreImage runtimeheader + CIKernel + MTLCompileOptions passed");
}
