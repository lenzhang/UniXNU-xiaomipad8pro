/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +stub

// Real IOSurfaces, real pitch-aware Direct imports and real compute encoding.
// The host transport decodes but does not execute shader ISA, so its completion
// hook performs the same alternating-pixel stores on the decoded shadow. The
// pad probe executes the MSL itself; dropping the completion copy-out fails here.
namespace dm27Fixture {

struct Surface {
    IOSurfaceRef ref = nullptr;
    unsigned width = 0, height = 0, bytesPerPixel = 0;
    size_t pitch = 0, allocation = 0;
    std::vector<uint8_t> before;

    ~Surface() { if (ref) CFRelease(ref); }

    std::vector<uint8_t> readAll() const
    {
        require(IOSurfaceLock(ref, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess,
                "dm27 lock IOSurface for CPU readback");
        const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(ref));
        std::vector<uint8_t> result(base, base + allocation);
        require(IOSurfaceUnlock(ref, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess,
                "dm27 unlock IOSurface after CPU readback");
        return result;
    }
};

Surface makeSurface(MTLPixelFormat format, unsigned width, unsigned height, size_t pitch)
{
    Surface result;
    result.width = width;
    result.height = height;
    result.pitch = pitch;
    result.bytesPerPixel = format == MTLPixelFormatRGBA16Float ? 8 : 4;
    const size_t rowBytes = width * result.bytesPerPixel;
    const OSType code = format == MTLPixelFormatRGBA16Float ? 'RGhA' : 'RGBA';
    auto plane = @{(__bridge NSString*)kIOSurfacePlaneWidth: @(width),
                   (__bridge NSString*)kIOSurfacePlaneHeight: @(height),
                   (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(pitch),
                   (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(result.bytesPerPixel),
                   (__bridge NSString*)kIOSurfacePlaneOffset: @0,
                   (__bridge NSString*)kIOSurfacePlaneSize: @(pitch * height)};
    auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @(width),
                        (__bridge NSString*)kIOSurfaceHeight: @(height),
                        (__bridge NSString*)kIOSurfaceBytesPerElement: @(result.bytesPerPixel),
                        (__bridge NSString*)kIOSurfacePixelFormat: @(code),
                        (__bridge NSString*)kIOSurfaceAllocSize: @(pitch * height + 64),
                        (__bridge NSString*)kIOSurfacePlaneInfo: @[plane]};
    result.ref = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    result.allocation = result.ref ? IOSurfaceGetAllocSize(result.ref) : 0;
    require(result.ref && IOSurfaceGetPlaneCount(result.ref) == 1 &&
            IOSurfaceGetBytesPerRowOfPlane(result.ref, 0) == pitch && result.allocation >= pitch * height + 64,
            "dm27 exact-pitch IOSurfaceCreate");
    require(pitch % 16 == 0, "dm27 fixture pitch is not 16-byte aligned");
    require(pitch % (format == MTLPixelFormatRGBA16Float ? 128 : 64) != 0,
            "dm27 fixture pitch does not require repacking");
    require(rowBytes <= pitch, "dm27 fixture row exceeds its pitch");
    require(IOSurfaceLock(result.ref, 0, nullptr) == kIOReturnSuccess, "dm27 lock IOSurface initialization");
    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(result.ref));
    for (size_t i = 0; i < result.allocation; ++i)
        base[i] = uint8_t((i * 37 + 11) ^ 0x5c);
    require(IOSurfaceUnlock(result.ref, 0, nullptr) == kIOReturnSuccess, "dm27 unlock IOSurface initialization");
    result.before = result.readAll();
    return result;
}

void storePixel(std::vector<uint8_t>& bytes, const Surface& surface, MTLPixelFormat format,
                unsigned x, unsigned y)
{
    auto* pixel = bytes.data() + y * surface.pitch + x * surface.bytesPerPixel;
    if (format == MTLPixelFormatRGBA8Unorm) {
        const std::array<uint8_t, 4> value{uint8_t(x * 3 + 1), uint8_t(y * 5 + 2),
                                          uint8_t((x + y) * 7 + 3), 255};
        std::copy(value.begin(), value.end(), pixel);
    } else {
        const std::array<_Float16, 4> value{_Float16(x + 0.25), _Float16(y + 0.5),
                                           _Float16(x + y + 0.75), _Float16(1.0)};
        std::memcpy(pixel, value.data(), sizeof(value));
    }
}

std::vector<uint8_t> expected(const Surface& surface, MTLPixelFormat format)
{
    auto result = surface.before;
    for (unsigned y = 0; y < surface.height; ++y)
        for (unsigned x = 0; x < surface.width; ++x)
            if ((x + y) % 2 == 0)
                storePixel(result, surface, format, x, y);
    return result;
}

struct Simulation {
    const Surface* surface = nullptr;
    std::vector<uint8_t> pixels;
    unsigned calls = 0;
};
static Simulation simulation;

void simulateStores(const detail::MockDispatch& dispatch)
{
    ++simulation.calls;
    const auto& s = *simulation.surface;
    const size_t rowBytes = s.width * s.bytesPerPixel;
    unsigned matched = 0;
    for (const auto& image : dispatch.images) {
        if (image.width != s.width || image.height != s.height || image.row_bytes == s.pitch)
            continue;
        require(image.bytes.size() >= (s.height - 1) * image.row_bytes + rowBytes,
                "dm27 decoded shadow is shorter than its logical rows");
        auto* bytes = const_cast<std::byte*>(image.bytes.data());
        for (unsigned y = 0; y < s.height; ++y)
            std::memcpy(bytes + y * image.row_bytes, simulation.pixels.data() + y * s.pitch, rowBytes);
        ++matched;
    }
    require(matched == 1, "dm27 compute did not bind exactly one repacked shadow");
}

id<MTLTexture> texture(id<MTLDevice> device, const Surface& surface, MTLPixelFormat format)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:surface.width height:surface.height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    auto result = [device newTextureWithDescriptor:desc iosurface:surface.ref plane:0];
    require(result && result.bufferBytesPerRow == surface.pitch, "dm27 import exact-pitch IOSurface");
    return result;
}

void writeCase(id<MTLDevice> device, id<MTLComputePipelineState> pipeline, Surface& surface, MTLPixelFormat format)
{
    auto wanted = expected(surface, format);
    simulation = Simulation{&surface, wanted, 0};
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(simulateStores);
    auto commands = [[device newCommandQueue] commandBuffer];
    @autoreleasepool {
        auto target = texture(device, surface, format);
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:target atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(surface.width, surface.height, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [encoder endEncoding];
    }
    const auto before = readStats();
    __block bool handlerSawRows = false;
    [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
        handlerSawRows = surface.readAll() == wanted;
    }];
    [commands commit];
    [commands waitUntilCompleted];
    callback(nullptr);
    const auto after = readStats();
    require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
            "dm27 writable shadow command failed");
    require(simulation.calls != 0, "dm27 writable shadow did not reach its decoded dispatch");
    require(handlerSawRows, "dm27 completion handler ran before the IOSurface rows were published");
    require(after.blits == before.blits + 2, "dm27 writable import did not issue copy-in plus copy-out");
    require(surface.readAll() == wanted, "dm27 copy-out rows or preserved padding differ from the pattern");
    require(IOSurfaceGetUseCount(surface.ref) == 0, "dm27 completion left the IOSurface in use");
}

void readOnlyCase(id<MTLDevice> device, id<MTLComputePipelineState> pipeline, Surface& surface,
                  MTLPixelFormat format)
{
    auto commands = [[device newCommandQueue] commandBuffer];
    auto target = texture(device, surface, format);
    auto output = [device newBufferWithLength:16 options:shared];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:target atIndex:0];
    [encoder setBuffer:output offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    const auto before = readStats();
    const auto beforePixels = surface.readAll();
    [commands commit];
    [commands waitUntilCompleted];
    const auto after = readStats();
    require(commands.status == MTLCommandBufferStatusCompleted && surface.readAll() == beforePixels &&
            after.blits == before.blits + 1, "dm27 sampling-only binding gained a write-back");
}

void failedCase(id<MTLDevice> device, id<MTLComputePipelineState> pipeline, Surface& surface, MTLPixelFormat format)
{
    auto commands = [[device newCommandQueue] commandBuffer];
    auto target = texture(device, surface, format);
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:target atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(surface.width, surface.height, 1)
        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
    auto stillOpen = [commands blitCommandEncoder];
    (void)stillOpen;
    const auto beforePixels = surface.readAll();
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusError && commands.error &&
            surface.readAll() == beforePixels, "dm27 failed command published its writable shadow");
}

} // namespace dm27Fixture

static void dm27(id<MTLDevice> device, char**)
{
    NSString* source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void write_half(texture2d<half, access::write> dst [[texture(0)]],
                               uint2 p [[thread_position_in_grid]]) {
            if (p.x < dst.get_width() && p.y < dst.get_height() && ((p.x + p.y) & 1) == 0)
                dst.write(half4(half(p.x) + 0.25h, half(p.y) + 0.5h,
                                half(p.x + p.y) + 0.75h, 1.0h), p);
        }
        kernel void write_byte(texture2d<float, access::write> dst [[texture(0)]],
                               uint2 p [[thread_position_in_grid]]) {
            if (p.x < dst.get_width() && p.y < dst.get_height() && ((p.x + p.y) & 1) == 0)
                dst.write(float4(float(p.x * 3 + 1), float(p.y * 5 + 2),
                                 float((p.x + p.y) * 7 + 3), 255.0f) / 255.0f, p);
        }
        kernel void sample_half(texture2d<half, access::read> src [[texture(0)]],
                                device float* out [[buffer(0)]]) {
            out[0] = float(src.read(uint2(0, 0)).x);
        }
    )msl";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm27 compile linear storage kernels");
    auto half = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"write_half"] error:&error];
    auto byte = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"write_byte"] error:&error];
    auto sample = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"sample_half"] error:&error];
    require(half && byte && sample, error.localizedDescription.UTF8String ?: "dm27 create pipelines");
    {
        auto surface = dm27Fixture::makeSurface(MTLPixelFormatRGBA16Float, 72, 64, 576);
        dm27Fixture::writeCase(device, half, surface, MTLPixelFormatRGBA16Float);
        dm27Fixture::readOnlyCase(device, sample, surface, MTLPixelFormatRGBA16Float);
        dm27Fixture::failedCase(device, half, surface, MTLPixelFormatRGBA16Float);
    }
    {
        auto surface = dm27Fixture::makeSurface(MTLPixelFormatRGBA8Unorm, 20, 12, 96);
        dm27Fixture::writeCase(device, byte, surface, MTLPixelFormatRGBA8Unorm);
        dm27Fixture::failedCase(device, byte, surface, MTLPixelFormatRGBA8Unorm);
    }
    puts("dm-27-linear-storage-writeback: RGBA16F 576 and RGBA8 96 pitches, rows, padding, read-only and failure passed");
}
