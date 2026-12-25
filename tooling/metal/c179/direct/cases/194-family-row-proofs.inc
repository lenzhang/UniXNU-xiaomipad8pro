/* SPDX-License-Identifier: MIT */
// dm-194: rows of Apple's feature table for Apple2 and Apple3 that no other case calls: fast resource loading (MTLIO)
// into a buffer and a texture, MetalFX spatial scaling, CPU-visible depth and stencil textures, and blits of
// multisample textures. The shader rows of the same table are the probes cap.family.*.

#include <dlfcn.h>

namespace dm194Fixture {

template <typename Fn>
bool step(const char* name, Fn&& body)
{
    NSString* why = nil;
    @try {
        why = body();
    } @catch (NSException* exception) {
        why = [NSString stringWithFormat:@"%@: %@", exception.name, exception.reason];
    }
    printf("dm194 %-28s %s\n", name, why ? why.UTF8String : "ok");
    return !why;
}

NSString* run(id<MTLCommandQueue> queue, void (^record)(id<MTLCommandBuffer>))
{
    auto commands = [queue commandBuffer];
    record(commands);
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted ? nil : (commands.error.localizedDescription ?: @"did not complete");
}

} // namespace dm194Fixture

static void dm194(id<MTLDevice> device, char**)
{
    using namespace dm194Fixture;
    auto queue = [device newCommandQueue];
    bool good = true;

    good &= step("MTLIO buffer and texture", [&]() -> NSString* {
        NSMutableData* bytes = [NSMutableData dataWithLength:65536];
        for (size_t i = 0; i < bytes.length; ++i)
            static_cast<uint8_t*>(bytes.mutableBytes)[i] = uint8_t(i * 7 + (i >> 8));
        NSString* path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"dm194-%d.bin", getpid()]];
        if (![bytes writeToFile:path atomically:YES])
            return @"no file";
        NSError* error = nil;
        auto handle = [device newIOFileHandleWithURL:[NSURL fileURLWithPath:path] error:&error];
        [NSFileManager.defaultManager removeItemAtPath:path error:nil];
        if (!handle)
            return error.localizedDescription ?: @"no file handle";
        auto* desc = [MTLIOCommandQueueDescriptor new];
        auto io = [device newIOCommandQueueWithDescriptor:desc error:&error];
        if (!io)
            return error.localizedDescription ?: @"no I/O queue";
        auto buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        spec.storageMode = MTLStorageModeShared;
        auto texture = [device newTextureWithDescriptor:spec];
        auto event = [device newSharedEvent];
        for (int part = 0; part < 4; ++part) {
            auto commands = [io commandBuffer];
            if (part == 1)
                [commands loadBuffer:buffer offset:256 size:2048 sourceHandle:handle sourceHandleOffset:1000];
            if (part == 2)
                [commands loadTexture:texture slice:0 level:0 size:MTLSizeMake(64, 64, 1) sourceBytesPerRow:256
                    sourceBytesPerImage:16384 destinationOrigin:MTLOriginMake(0, 0, 0) sourceHandle:handle sourceHandleOffset:4096];
            if (part == 3)
                [commands signalEvent:event value:5];
            auto done = dispatch_semaphore_create(0);
            [commands addCompletedHandler:^(id<MTLIOCommandBuffer>) { dispatch_semaphore_signal(done); }];
            [commands commit];
            const char* names[] = {"an empty command buffer", "a buffer load", "a texture load", "an event signal"};
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
                return [NSString stringWithFormat:@"%s does not complete (status %ld)", names[part], long(commands.status)];
            if (commands.status != MTLIOStatusComplete)
                return commands.error.localizedDescription ?: [NSString stringWithFormat:@"%s failed", names[part]];
        }
        if (std::memcmp(static_cast<char*>(buffer.contents) + 256, static_cast<const char*>(bytes.bytes) + 1000, 2048))
            return @"wrong buffer bytes";
        std::vector<uint8_t> texels(16384);
        [texture getBytes:texels.data() bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
        if (std::memcmp(texels.data(), static_cast<const char*>(bytes.bytes) + 4096, texels.size()))
            return @"wrong texels";
        return event.signaledValue == 5 ? nil : @"the event was not signaled";
    });

    good &= step("MetalFX spatial", [&]() -> NSString* {
        if (!dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_NOW))
            return @"no MetalFX";
        Class cls = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
        const bool supported = ((BOOL (*)(id, SEL, id))objc_msgSend)(cls, sel_registerName("supportsDevice:"), device);
        printf("dm194 MetalFX spatial supportsDevice=%d\n", supported);
        if (!supported)
            return @"MTLFXSpatialScalerDescriptor supportsDevice: NO";
        id desc = [cls new];
        for (NSString* key in @[@"colorTextureFormat", @"outputTextureFormat"])
            [desc setValue:@(MTLPixelFormatRGBA8Unorm) forKey:key];
        [desc setValue:@64 forKey:@"inputWidth"];
        [desc setValue:@64 forKey:@"inputHeight"];
        [desc setValue:@128 forKey:@"outputWidth"];
        [desc setValue:@128 forKey:@"outputHeight"];
        id scaler = ((id (*)(id, SEL, id))objc_msgSend)(desc, sel_registerName("newSpatialScalerWithDevice:"), device);
        if (!scaler)
            return @"no spatial scaler";
        const auto texture = [&](NSUInteger size, NSString* usage) {
            auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:size height:size mipmapped:NO];
            spec.usage = [[scaler valueForKey:usage] unsignedIntegerValue];
            spec.storageMode = MTLStorageModePrivate;
            return [device newTextureWithDescriptor:spec];
        };
        [scaler setValue:texture(64, @"colorTextureUsage") forKey:@"colorTexture"];
        [scaler setValue:texture(128, @"outputTextureUsage") forKey:@"outputTexture"];
        return run(queue, ^(id<MTLCommandBuffer> commands) {
            ((void (*)(id, SEL, id))objc_msgSend)(scaler, sel_registerName("encodeToCommandBuffer:"), commands);
        });
    });

    for (const auto [format, bytes] : {std::pair{MTLPixelFormatDepth32Float, 4u}, std::pair{MTLPixelFormatDepth16Unorm, 2u},
                                       std::pair{MTLPixelFormatStencil8, 1u}}) {
        const bool stencil = format == MTLPixelFormatStencil8;
        const std::string name = "shared depth-stencil " + std::to_string(format);
        good &= step(name.c_str(), [&]() -> NSString* {
            auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:32 height:32 mipmapped:NO];
            spec.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            spec.storageMode = MTLStorageModeShared;
            auto texture = [device newTextureWithDescriptor:spec];
            if (!texture || texture.storageMode != MTLStorageModeShared)
                return @"no shared texture";
            std::vector<uint8_t> in(32 * 32 * bytes), out(in.size());
            for (size_t i = 0; i < in.size(); ++i)
                in[i] = uint8_t(bytes == 4 ? (i % 4 == 3 ? 0x3e : i) : i * 3);
            const auto all = MTLRegionMake2D(0, 0, 32, 32);
            [texture replaceRegion:all mipmapLevel:0 withBytes:in.data() bytesPerRow:32 * bytes];
            [texture getBytes:out.data() bytesPerRow:32 * bytes fromRegion:all mipmapLevel:0];
            if (in != out)
                return @"the CPU reads other bytes than it wrote";
            return run(queue, ^(id<MTLCommandBuffer> commands) {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                if (stencil) {
                    pass.stencilAttachment.texture = texture;
                    pass.stencilAttachment.loadAction = MTLLoadActionLoad;
                    pass.stencilAttachment.storeAction = MTLStoreActionStore;
                } else {
                    pass.depthAttachment.texture = texture;
                    pass.depthAttachment.loadAction = MTLLoadActionLoad;
                    pass.depthAttachment.storeAction = MTLStoreActionStore;
                }
                [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
            });
        });
    }

    for (const auto format : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float}) {
        const std::string name = "multisample blit " + std::to_string(format);
        good &= step(name.c_str(), [&]() -> NSString* {
            auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:32 height:32 mipmapped:NO];
            spec.textureType = MTLTextureType2DMultisample;
            spec.sampleCount = 4;
            spec.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            spec.storageMode = MTLStorageModePrivate;
            auto from = [device newTextureWithDescriptor:spec], to = [device newTextureWithDescriptor:spec];
            if (!from || !to)
                return @"no multisample texture";
            return run(queue, ^(id<MTLCommandBuffer> commands) {
                auto blit = [commands blitCommandEncoder];
                [blit copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                            toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit copyFromTexture:from toTexture:to];
                [blit endEncoding];
            });
        });
    }
    require(good, "dm194 a row of the Apple2 / Apple3 table does not work");
    // min_lod_clamp() of a sample call; the translator refused the function. Values: cap.family.sampler.
    NSError* clampError = nil;
    id<MTLLibrary> clampLibrary = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        kernel void clamped(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float4* o [[buffer(0)]]) {
            o[0] = t.sample(s, float2(0.5), gradient2d(float2(0), float2(0)), min_lod_clamp(3)); })" options:nil error:&clampError];
    require(clampLibrary && [device newComputePipelineStateWithFunction:[clampLibrary newFunctionWithName:@"clamped"] error:&clampError],
            clampError ? clampError.localizedDescription.UTF8String : "dm194 min_lod_clamp");
    // The same argument in a vertex and in a fragment function, in each form that takes it.
    id<MTLLibrary> clampDraws = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        struct V { float4 p [[position]]; float3 c; };
        vertex V gradient_v(uint i [[vertex_id]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
            V o; o.p = float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); o.c = t.sample(s, float2(0.5), gradient2d(float2(0), float2(0)), min_lod_clamp(3)).xyz; return o; }
        vertex V plain_v(uint i [[vertex_id]]) { V o; o.p = float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); o.c = o.p.xyx; return o; }
        fragment float4 passed(V v [[stage_in]]) { return float4(v.c, 1); }
        fragment float4 implicit(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c.xy, min_lod_clamp(v.c.z)); }
        fragment float4 biased(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c.xy, bias(1), min_lod_clamp(2.5), int2(1, 2)); }
        fragment float4 gradient(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c.xy, gradient2d(v.c.xy, v.c.yz), min_lod_clamp(2)); }
        fragment float4 layered(V v [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c.xy, 1, min_lod_clamp(2)); }
        fragment float4 cubed(V v [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c, min_lod_clamp(2)); }
        fragment float4 volume(V v [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.c, min_lod_clamp(2)); }
        fragment float4 compared(V v [[stage_in]], depth2d<float> t [[texture(0)]]) { constexpr sampler c(compare_func::less); return t.sample_compare(c, v.c.xy, v.c.z, min_lod_clamp(2)); })"
                                                 options:nil error:&clampError];
    require(clampDraws, clampError ? clampError.localizedDescription.UTF8String : "dm194 min_lod_clamp draws");
    for (NSString* name in @[@"gradient_v", @"implicit", @"biased", @"gradient", @"layered", @"cubed", @"volume", @"compared"]) {
        const bool vertex = [name isEqualToString:@"gradient_v"];
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [clampDraws newFunctionWithName:vertex ? name : @"plain_v"];
        desc.fragmentFunction = [clampDraws newFunctionWithName:vertex ? @"passed" : name];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        require([device newRenderPipelineStateWithDescriptor:desc error:&clampError],
                [NSString stringWithFormat:@"dm194 min_lod_clamp in %@: %@", name, clampError.localizedDescription].UTF8String);
    }
    std::puts("dm-194: fast resource loading, spatial scaling, shared depth-stencil and multisample blits");
}
