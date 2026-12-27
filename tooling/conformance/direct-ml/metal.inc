// SPDX-License-Identifier: MIT
// Included by native.mm. Inputs come from the case manifest, never from the CPU answer.
@interface NSObject (PianoSurface)
- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface;
@end

static id<MTLFunction> specialized(id<MTLLibrary> library, NSString *name,
                                   NSString *alias, MTLDataType type, const void *value) {
    MTLFunctionDescriptor *desc = [MTLFunctionDescriptor new];
    desc.name = name;
    desc.specializedName = alias;
    desc.constantValues = [MTLFunctionConstantValues new];
    [desc.constantValues setConstantValue:value type:type atIndex:0];
    NSError *error = nil;
    auto f = [library newFunctionWithDescriptor:desc error:&error];
    if (!f) fail(@"compile", error.localizedDescription);
    return f;
}

static id<MTLFunction> stitch(id<MTLLibrary> library) {
    float bias = 3;
    auto a = specialized(library, @"offset", @"add_three", MTLDataTypeFloat, &bias);
    auto b = [library newFunctionWithName:@"twice"];
    auto src = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
    auto sum = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"add_three"
                                                      arguments:@[src] controlDependencies:@[]];
    auto product = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"twice"
                                                          arguments:@[sum] controlDependencies:@[]];
    auto dag = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"joined"
                             nodes:@[sum] outputNode:product attributes:@[]];
    auto desc = [MTLStitchedLibraryDescriptor new];
    desc.functions = @[a, b];
    desc.functionGraphs = @[dag];
    NSError *error = nil;
    auto result = [device newLibraryWithStitchedDescriptor:desc error:&error];
    auto fn = [result newFunctionWithName:@"joined"];
    if (!fn) fail(@"compile", error.localizedDescription);
    return fn;
}

static id<MTLBuffer> fillTextures(id<MTLFunction> fn, id<MTLCommandBuffer> cb, NSMutableArray *held) {
    auto args = [fn newArgumentEncoderWithBufferIndex:0];
    auto ab = buffer(args.encodedLength);
    [args setArgumentBuffer:ab offset:0];
    for (unsigned i=0; i<2; ++i) {
        auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                  width:1 height:1 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        auto tex = [device newTextureWithDescriptor:td];
        if (!tex || !tex.gpuResourceID._impl) fail(@"mismatch", @"missing texture ID");
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto color = pass.colorAttachments[0];
        color.texture = tex;
        color.loadAction = MTLLoadActionClear;
        color.storeAction = MTLStoreActionStore;
        color.clearColor = MTLClearColorMake(!i, i, 0, 1);
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        auto sd = [MTLSamplerDescriptor new];
        sd.supportArgumentBuffers = YES;
        auto sampler = [device newSamplerStateWithDescriptor:sd];
        [args setTexture:tex atIndex:i];
        [args setSamplerState:sampler atIndex:2+i];
        [held addObject:tex];
        [held addObject:sampler];
    }
    return ab;
}

static NSDictionary *metal(NSString *op, NSDictionary *v, NSDictionary *plan) {
    __block int released = 0;
    NSMutableArray *values = [NSMutableArray new];
    @autoreleasepool {
        NSError *error = nil;
        id<MTLLibrary> lib;
        if ([op isEqual:@"surface_url"]) {
            NSURL *url = [NSURL URLWithString:[plan[@"surface"] stringByAddingPercentEncodingWithAllowedCharacters:
                                                NSCharacterSet.URLPathAllowedCharacterSet]];
            if (!url || url.scheme || url.host) fail(@"missing", @"absolute path to surface.metallib");
            lib = [device newLibraryWithURL:url error:&error];
        } else {
            auto options = [MTLCompileOptions new];
            options.mathMode = MTLMathModeSafe;
            options.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
            options.preprocessorMacros = @{[@"TEST_" stringByAppendingString:op]: @1};
            NSString *source = [NSString stringWithContentsOfFile:plan[@"source"]
                                               encoding:NSUTF8StringEncoding error:&error];
            if (!source) fail(@"missing", error.localizedDescription);
            lib = [device newLibraryWithSource:source options:options error:&error];
        }
        if (!lib) fail(@"compile", error.localizedDescription);
        auto desc = [MTLComputePipelineDescriptor new];
        if ([op isEqual:@"constants"]) {
            int shift = 0;
            desc.computeFunction = specialized(lib, @"run", @"tables", MTLDataTypeInt, &shift);
        } else {
            desc.computeFunction = [lib newFunctionWithName:@"run"];
        }
        if ([op isEqual:@"stitch"]) {
            auto links = [MTLLinkedFunctions new];
            links.privateFunctions = @[stitch(lib)];
            desc.linkedFunctions = links;
        }
        if (!desc.computeFunction) fail(@"compile", @"missing kernel");
        auto ps = [device newComputePipelineStateWithDescriptor:desc options:MTLPipelineOptionNone
                                                    reflection:nil error:&error];
        if (!ps) fail(@"compile", error.localizedDescription);

        auto cb = [queue commandBuffer];
        NSUInteger threads=8, count=8;
        uint32_t parameter=0;
        NSMutableArray *held = [NSMutableArray new];
        auto x = floats(v[@"x"]);
        // Keep the no-copy owner through the early-release check even under ARC optimization.
        __attribute__((objc_precise_lifetime)) id<MTLBuffer> src=nil;
        IOSurfaceRef surface = nullptr;
        if ([op isEqual:@"sample"]) {
            src = fillTextures(desc.computeFunction, cb, held);
            threads = 2;
        } else if ([op isEqual:@"surface_url"]) {
            surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@8,
                    (id)kIOSurfaceHeight:@1, (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@64});
            if (!surface || IOSurfaceGetAllocSize(surface)<32) fail(@"error", @"surface creation");
            if (IOSurfaceLock(surface,0,nil)) fail(@"error", @"surface write lock");
            memcpy(IOSurfaceGetBaseAddress(surface), x.data(), 32);
            IOSurfaceUnlock(surface,0,nil);
            src = [(NSObject *)device newBufferWithIOSurface:surface];
            if (!src || src.length!=IOSurfaceGetAllocSize(surface)) fail(@"mismatch", @"surface range");
        } else if ([op isEqual:@"no_copy"]) {
            // Unaligned to a page, naturally aligned for the shader's float load.
            void *allocation = calloc(1,getpagesize());
            if (!allocation) fail(@"error", @"no page");
            void *start = static_cast<float *>(allocation)+1;
            memcpy(start,x.data(),32);
            src = [device newBufferWithBytesNoCopy:start length:32 options:MTLResourceStorageModeShared
                                      deallocator:^(void *p, NSUInteger n) {
                if (p!=start || n!=32) fail(@"mismatch", @"changed no-copy range");
                if (++released==1) free(allocation);
            }];
            if (!src || src.contents!=start || src.length!=32) fail(@"mismatch", @"no-copy range");
        } else if ([op isEqual:@"half_mad"]) {
            std::vector<__fp16> h;
            for (NSString *key in @[@"a", @"b"])
                for (NSNumber *n in v[key]) h.push_back(n.floatValue);
            src = buffer(h.size()*2);
            memcpy(src.contents,h.data(),h.size()*2);
            threads=32; count=64;
        } else if ([op isEqual:@"tile"]) {
            parameter = [v[@"flags"] unsignedIntValue];
            threads=32; count=192;
        } else if ([op isEqual:@"private960"]) {
            threads=count=98304; parameter=240;
        } else if ([op isEqual:@"signed_window"]) {
            for (NSNumber *a in v[@"w"]) x.push_back(a.floatValue);
            threads=12; count=14;
        } else if ([op isEqual:@"narrow6"]) {
            for (NSString *key in @[@"scales", @"biases"])
                for (NSNumber *a in v[key]) x.push_back(a.floatValue);
            auto data = floatsBuffer(x, [v[@"packed"] count]*4);
            auto words = static_cast<uint32_t *>(data.contents)+x.size();
            for (NSNumber *a in v[@"packed"]) *words++ = a.unsignedIntValue;
            src=data; threads=2; count=67;
        } else if ([op isEqual:@"groups"]) {
            threads=[v[@"rows"] unsignedIntValue]; count=threads*2;
            x.push_back(0);
        } else if ([op isEqual:@"complex64"]) {
            x=floats([v[@"a"] arrayByAddingObjectsFromArray:v[@"b"]]);
            threads=2;
        } else if ([op isEqual:@"extrema"]) {threads=32; count=3;}
        else if ([op isEqual:@"subgroups"]) {threads=77; count=154;}
        else if ([op isEqual:@"half3word"]) {threads=2; count=6;}
        else if ([op isEqual:@"precise"]) {threads=1; count=17;}
        else if ([op isEqual:@"constants"]) {threads=count=4;}
        if (!src) src=floatsBuffer(x);
        auto dst = buffer(count*4);
        auto f = static_cast<float *>(dst.contents);
        std::fill_n(f,count,-99.f);
        if ([op isEqual:@"signed_window"]) { f[0]=-97; f[13]=83; }
        auto ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:ps];
        [ce setBuffer:src offset:0 atIndex:0];
        [ce setBuffer:dst offset:0 atIndex:1];
        [ce setBytes:&parameter length:4 atIndex:2];
        if (held.count)
            for (int i: {0,2}) [ce useResource:held[i] usage:MTLResourceUsageRead];
        if ([op isEqual:@"groups"])
            [ce dispatchThreadgroups:MTLSizeMake(threads,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        else [ce dispatchThreads:MTLSizeMake(threads,1,1)
            threadsPerThreadgroup:MTLSizeMake(MIN(threads,64UL),1,1)];
        [ce endEncoding];
        finish(cb);
        if (released) fail(@"mismatch", @"early no-copy deallocation");
        if (surface) {
            if (IOSurfaceLock(surface,kIOSurfaceLockReadOnly,nil)) fail(@"error", @"surface read lock");
            [values addObjectsFromArray:numbers(static_cast<float *>(IOSurfaceGetBaseAddress(surface)),8)];
            IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,nil);
            CFRelease(surface);
        } else if ([op isEqual:@"tile"]) return @{@"out":numbers(f,128), @"lanes":numbers(f+128,64)};
        else if ([op isEqual:@"half_mad"]) return @{@"out":numbers(static_cast<__fp16 *>(dst.contents),64)};
        else if ([op isEqual:@"signed_window"]) return @{@"out":numbers(f+1,12), @"guards":@[@(f[0]),@(f[13])]};
        else if ([op isEqual:@"narrow6"]) return @{@"out":numbers(f,2), @"induction":numbers(f+2,33),
                                                    @"negative":numbers(f+35,32)};
        else if ([op isEqual:@"complex64"]) return @{@"real":numbers(f,4), @"imag":numbers(f+4,4)};
        else if ([op isEqual:@"extrema"]) return @{@"imin":numbers(f,1), @"imax":numbers(f+1,1),
                                                    @"total":numbers(f+2,1)};
        else if ([op isEqual:@"subgroups"]) return @{@"lane":numbers(f,77), @"total":numbers(f+77,77)};
        else [values addObjectsFromArray:numbers(f,count)];
    }
    if ([op isEqual:@"no_copy"]) [values addObject:@(released)];
    return @{@"out":values};
}
