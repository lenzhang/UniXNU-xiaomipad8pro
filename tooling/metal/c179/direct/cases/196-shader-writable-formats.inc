/* SPDX-License-Identifier: MIT */
// dm-196: shaders write A8Unorm and the sRGB formats (feature set tables, Apple2: "Write"). The front end bound them
// read-only, so a kernel that writes one failed its command buffer. Values: probe rows cap.family.fmt.*.

// A tight A8 plane that shaders may read and write (Metal's minimum: 4 rows of 64 bytes and 17 bytes). The mock runs no
// shaders; at each dispatch and draw this model takes the texture unit's span of every bound image, whole rows, and
// holds it against the Metal buffer. At a dispatch it also clears the buffer, so the rows found there afterwards are
// those the copies carried to the companion image and back.
namespace dm196Fixture {
constexpr NSUInteger pitch = 64, rows = 5, width = 17, minimum = pitch * (rows - 1) + width;
uint64_t address = 0;
std::byte* contents = nullptr;
unsigned images = 0, past = 0;
void span(uint64_t base, uint64_t bytes)
{
    ++images;
    past += base < address + minimum && base + bytes > address;
}
void complete(const detail::MockDispatch& dispatch)
{
    if (dispatch.blit)
        return;
    for (const auto& image : dispatch.images)
        span(image.address, uint64_t(image.row_bytes) * image.height);
    if (contents)
        std::memset(contents, 0, minimum);
}
std::byte pattern(NSUInteger i) { return std::byte(i % pitch < width ? 1 + i % 251 : 0xee); }
} // namespace dm196Fixture

static void dm196(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@R"(#include <metal_stdlib>
        using namespace metal;
        kernel void fill(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(float4(0.25, 0.5, 0.75, 1), p); }
        vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 4 - 1, 0, 1); }
        fragment void store(float4 p [[position]], texture2d<float, access::write> t [[texture(0)]]) { t.write(float4(p.xyxy), uint2(p.xy)); })"
                                              options:nil error:&error];
    require(lib != nil, error ? error.localizedDescription.UTF8String : "dm196 library");
    auto compute = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&error];
    auto* pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [lib newFunctionWithName:@"full"];
    pipeline.fragmentFunction = [lib newFunctionWithName:@"store"];
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto render = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    require(compute && render, error ? error.localizedDescription.UTF8String : "dm196 pipelines");
    auto queue = [device newCommandQueue];
    const auto texture = [&](MTLPixelFormat format, MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:17 height:5 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        return [device newTextureWithDescriptor:desc];
    };
    auto target = texture(MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget);
    const auto write = [&](id<MTLTexture> destination, bool draw) {
        auto commands = [queue commandBuffer];
        if (draw) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:render];
            [encoder setFragmentTexture:destination atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        } else {
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:compute];
            [encoder setTexture:destination atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(17, 5, 1) threadsPerThreadgroup:MTLSizeMake(17, 5, 1)];
            [encoder endEncoding];
        }
        [commands commit];
        [commands waitUntilCompleted];
        return commands;
    };
    for (const auto format : {MTLPixelFormatA8Unorm, MTLPixelFormatR8Unorm_sRGB, MTLPixelFormatRG8Unorm_sRGB,
                              MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm_sRGB})
        for (const bool draw : {false, true}) {
            auto commands = write(texture(format, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite), draw);
            require(commands.status == MTLCommandBufferStatusCompleted,
                    commands.error ? commands.error.localizedDescription.UTF8String : "dm196 shader write");
        }
    {
        using namespace dm196Fixture;
        id<MTLLibrary> readers = [device newLibraryWithSource:@R"(#include <metal_stdlib>
            using namespace metal;
            struct Bag { texture2d<float> t [[id(0)]]; };
            struct WriteBag { texture2d<float, access::write> t [[id(0)]]; };
            kernel void both(texture2d<float> r [[texture(0)]], texture2d<float, access::write> w [[texture(1)]], uint2 p [[thread_position_in_grid]]) { w.write(1 - r.read(p), p); }
            kernel void bag(constant WriteBag& b [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { b.t.write(float4(1), p); }
            fragment float4 sampled(float4 p [[position]], texture2d<float> t [[texture(0)]]) { constexpr sampler s; return t.sample(s, p.xy / 32); }
            fragment float4 bagged(float4 p [[position]], constant Bag& b [[buffer(0)]]) { constexpr sampler s; return b.t.sample(s, p.xy / 32); })"
                                                     options:nil error:&error];
        require(readers != nil, error ? error.localizedDescription.UTF8String : "dm196 readers");
        const auto kernel = [&](NSString* name) {
            auto state = [device newComputePipelineStateWithFunction:[readers newFunctionWithName:name] error:&error];
            require(state != nil, error ? error.localizedDescription.UTF8String : "dm196 kernel");
            return state;
        };
        const auto drawing = [&](NSString* name) {
            pipeline.fragmentFunction = [readers newFunctionWithName:name];
            auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
            require(state != nil, error ? error.localizedDescription.UTF8String : "dm196 draw");
            return state;
        };
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm width:width height:rows mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
        auto small = [device newBufferWithLength:minimum - 1 options:MTLResourceStorageModeShared];
        require(![small newTextureWithDescriptor:desc offset:0 bytesPerRow:pitch], "dm196 one byte less than Metal's minimum has no texture");
        auto buffer = [device newBufferWithLength:minimum options:MTLResourceStorageModeShared];
        auto plane = [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:pitch];
        auto view = [plane newTextureViewWithPixelFormat:MTLPixelFormatA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                  slices:NSMakeRange(0, 1) swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleAlpha,
                                                  MTLTextureSwizzleAlpha, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne)];
        require(plane && view, "dm196 Metal's minimum has a texture");
        auto arguments = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
        const auto handle = plane.gpuResourceID;
        std::memcpy(arguments.contents, &handle, sizeof(handle));
        address = buffer.gpuAddress;
        contents = static_cast<std::byte*>(buffer.contents);
        const auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
        const auto recordKernel = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
        const auto kernelDraws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
        callback(complete);
        enum { fills, reads, bags, stores, samples, views, bagged };
        for (const int use : {fills, reads, bags, stores, samples, views, bagged}) {
            for (NSUInteger i = 0; i < minimum; ++i)
                contents[i] = pattern(i);
            images = past = 0;
            recordKernel(true);
            auto commands = [queue commandBuffer];
            if (use <= bags) {
                auto encoder = [commands computeCommandEncoder];
                [encoder setComputePipelineState:use == fills ? compute : kernel(use == reads ? @"both" : @"bag")];
                if (use == bags) {
                    [encoder setBuffer:arguments offset:0 atIndex:0];
                    [encoder useResource:plane usage:MTLResourceUsageWrite];
                } else {
                    [encoder setTexture:use == reads ? view : plane atIndex:0];
                    [encoder setTexture:plane atIndex:1];
                }
                [encoder dispatchThreads:MTLSizeMake(width, rows, 1) threadsPerThreadgroup:MTLSizeMake(width, rows, 1)];
                [encoder endEncoding];
            } else {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                [encoder setRenderPipelineState:use == stores ? render : drawing(use == bagged ? @"bagged" : @"sampled")];
                if (use == bagged) {
                    [encoder setFragmentBuffer:arguments offset:0 atIndex:0];
                    [encoder useResource:plane usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
                } else {
                    [encoder setFragmentTexture:use == views ? view : plane atIndex:0];
                }
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
            }
            [commands commit];
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusCompleted,
                    commands.error ? commands.error.localizedDescription.UTF8String : "dm196 tight plane");
            std::vector<DirectHostKernelDraw> draws(16);
            draws.resize(std::min(draws.size(), kernelDraws(draws.data(), draws.size())));
            recordKernel(false);
            for (const auto& draw : draws)
                for (unsigned i = 0; i < draw.sampledCount; ++i)
                    span(draw.sampled[i], pitch * rows);
            const std::string name = "dm196 use " + std::to_string(use);
            require(images && !past, (name + ": the texture unit's rows of a tight plane end past its buffer").c_str());
            for (NSUInteger i = 0; i < minimum; ++i) {
                // The dispatch cleared the buffer: the rows came back from the companion, the gaps between them did not.
                const auto expected = use <= bags && i % pitch >= width ? std::byte{} : pattern(i);
                require(contents[i] == expected, (name + ": byte " + std::to_string(i) + " of the plane").c_str());
            }
        }
        callback(nullptr);
        contents = nullptr;
    }
    auto readable = texture(MTLPixelFormatRGBA8Unorm_sRGB, MTLTextureUsageShaderRead);
    require(write(readable, false).status == MTLCommandBufferStatusError, "dm196 a texture without ShaderWrite stays read-only");
    std::puts("dm-196: shaders write A8Unorm and the sRGB formats");
}
