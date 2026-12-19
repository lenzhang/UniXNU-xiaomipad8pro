/* SPDX-License-Identifier: MIT */

// Core Animation's compute backdrop capture on the Direct device. With Apple4 answered YES (Step 3.6.76's
// monotonic Apple ladder; NO again since Step 3.6.77, so Core Animation no longer sends this kernel) CARenderer
// moves the backdrop blur from fragment shaders to compute kernels. Its
// backdrop_capture_compute_tile_lph samples a read-only source at texture 0 and writes a
// `texture2d<half, access::read_write>` destination at texture 1 under an imageblock of 32 x 32 cells. The
// destination is the blur's temporary, which Core Animation creates with `ShaderRead | RenderTarget |
// BlockWritesOnly` (usage 0x10005, private storage); the source is the desktop content, an IOSurface texture of
// `ShaderRead | RenderTarget`. Apple's Metal writes a BlockWritesOnly texture from a shader as one of ShaderWrite.
// Before Direct knew the bit it bound that destination read-only and the engine refused every backdrop command
// buffer Core Animation committed (the CA desktop host test's base and surf scenarios: 8 failed command buffers
// each). The engine's guard itself stays: a destination without either write bit is still refused.
namespace dm101Fixture {

constexpr MTLTextureUsage kBlockWritesOnly = MTLTextureUsage(0x10000);
constexpr NSUInteger kSide = 64, kTile = 32;

struct Surface {
    IOSurfaceRef ref = nullptr;
    size_t pitch = 0, allocation = 0;

    ~Surface() { if (ref) CFRelease(ref); }
};

// The desktop's content: one BGRA plane of the pitch Core Animation's window surfaces have (256-aligned rows).
Surface makeSurface()
{
    Surface result;
    result.pitch = 256;
    result.allocation = result.pitch * kSide + 64;
    auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @(kSide),
                        (__bridge NSString*)kIOSurfaceHeight: @(kSide),
                        (__bridge NSString*)kIOSurfaceBytesPerElement: @(4),
                        (__bridge NSString*)kIOSurfacePixelFormat: @(OSType('BGRA')),
                        (__bridge NSString*)kIOSurfaceAllocSize: @(result.allocation)};
    result.ref = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(result.ref && IOSurfaceGetPixelFormat(result.ref) == OSType('BGRA') &&
            IOSurfaceGetBytesPerRowOfPlane(result.ref, 0) == result.pitch,
            "dm101 BGRA IOSurfaceCreate");
    return result;
}

id<MTLTexture> source(id<MTLDevice> device, const Surface& surface)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:kSide height:kSide mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    auto result = [device newTextureWithDescriptor:desc iosurface:surface.ref plane:0];
    require(result != nil, "dm101 import the desktop content");
    return result;
}

id<MTLTexture> temporary(id<MTLDevice> device, MTLTextureUsage usage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:kSide height:kSide mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = usage;
    auto result = [device newTextureWithDescriptor:desc];
    require(result != nil && result.usage == usage, "dm101 create the blur's temporary");
    return result;
}

uint64_t address(id<MTLTexture> texture)
{
    return ((uint64_t (*)(id, SEL))objc_msgSend)(texture, sel_registerName("gpuAddress"));
}

id<MTLComputePipelineState> pipeline(id<MTLDevice> device)
{
    NSError* error = nil;
    // The shape of backdrop_capture_compute_tile_lph (its metallib entry): an explicit-layout imageblock it no
    // longer reads, a sampled source, a read_write destination, a sampler, and the two threadgroup positions.
    auto* library = [device newLibraryWithSource:@R"msl(
        #include <metal_stdlib>
        using namespace metal;
        struct BackdropTileData { half4 color; };
        kernel void backdrop_capture_tile(imageblock<BackdropTileData, imageblock_layout_explicit> block,
                                          texture2d<half, access::sample> src [[texture(0)]],
                                          texture2d<half, access::read_write> dst [[texture(1)]],
                                          sampler s [[sampler(0)]],
                                          ushort2 tid [[thread_position_in_threadgroup]],
                                          ushort2 tg [[threadgroup_position_in_grid]]) {
            ushort2 p = (tg << 5) + tid;
            if (p.x < dst.get_width() && p.y < dst.get_height())
                dst.write(src.sample(s, (float2(p) + 0.5f) / float2(dst.get_width(), dst.get_height()))
                          + dst.read(p) * 0.0h, p);
        }
    )msl" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm101 compile the backdrop capture");
    auto result = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"backdrop_capture_tile"]
                                                       error:&error];
    require(result != nil, error.localizedDescription.UTF8String ?: "dm101 make the backdrop capture pipeline");
    return result;
}

// What the host transport decoded: the dispatch's two images, by GPU address.
struct Seen {
    uint64_t source = 0, destination = 0;
    unsigned dispatches = 0;
};
Seen seen;

void record(const detail::MockDispatch& dispatch)
{
    ++seen.dispatches;
    require(dispatch.images.size() == 2, "dm101 the capture did not bind exactly its source and destination");
    bool foundSource = false, foundDestination = false;
    for (const auto& image : dispatch.images) {
        foundSource |= image.address == seen.source && image.width == kSide && image.height == kSide;
        foundDestination |= image.address == seen.destination && image.width == kSide && image.height == kSide;
    }
    require(foundSource && foundDestination, "dm101 the capture's images are not the textures Core Animation binds");
}

// One capture the way Core Animation encodes it. Returns the command buffer's error, nil when it completed.
NSString* capture(id<MTLDevice> device, id<MTLComputePipelineState> state, id<MTLTexture> src, id<MTLTexture> dst)
{
    seen = {address(src), address(dst), 0};
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(record);
    auto* sampler = [MTLSamplerDescriptor new];
    sampler.minFilter = MTLSamplerMinMagFilterLinear;
    sampler.magFilter = MTLSamplerMinMagFilterLinear;
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setTexture:src atIndex:0];
    [encoder setTexture:dst atIndex:1];
    [encoder setSamplerState:[device newSamplerStateWithDescriptor:sampler] atIndex:0];
    [encoder setComputePipelineState:state];
    [encoder setImageblockWidth:kTile height:kTile];
    [encoder dispatchThreads:MTLSizeMake(kSide, kSide, 1) threadsPerThreadgroup:MTLSizeMake(kTile, kTile, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    callback(nullptr);
    return commands.error.localizedDescription;
}

} // namespace dm101Fixture

static void dm101(id<MTLDevice> device, char**)
{
    auto state = dm101Fixture::pipeline(device);
    auto surface = dm101Fixture::makeSurface();
    auto src = dm101Fixture::source(device, surface);
    const auto blur = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    {
        // The temporary as Core Animation creates it for the compute path.
        auto dst = dm101Fixture::temporary(device, blur | dm101Fixture::kBlockWritesOnly);
        const auto error = dm101Fixture::capture(device, state, src, dst);
        require(error == nil, error.UTF8String ?: "dm101 the backdrop capture failed");
        require(dm101Fixture::seen.dispatches == 1, "dm101 the backdrop capture did not reach its dispatch");
    }
    {
        // A view keeps the temporary's usage, so it is a capture destination too.
        auto view = [dm101Fixture::temporary(device, blur | dm101Fixture::kBlockWritesOnly)
            newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        const auto error = dm101Fixture::capture(device, state, src, view);
        require(error == nil, error.UTF8String ?: "dm101 the capture into a view of the temporary failed");
    }
    {
        // The engine's memory-safety guard: a temporary that declares no write usage is bound read-only and refused.
        auto dst = dm101Fixture::temporary(device, blur);
        const auto error = dm101Fixture::capture(device, state, src, dst);
        require(error != nil && [error containsString:@"read-only binding"],
                "dm101 a destination without a write usage was written from compute");
        require(dm101Fixture::seen.dispatches == 0, "dm101 a refused capture reached its dispatch");
    }
    puts("dm-101-ca-backdrop-capture: BlockWritesOnly temporary and its view written, no-write-usage destination refused");
}
