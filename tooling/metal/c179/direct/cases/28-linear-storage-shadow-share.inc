/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +stub

// Multiple compute consumers of one real, pitch-repacked IOSurface must share
// the encoder's shadow. The mock models the MSL stores on the decoded images.
namespace dm28Fixture {

using dm27Fixture::Surface;
enum class Mode { tiles, raw };
struct Simulation {
    const Surface* surface = nullptr;
    MTLPixelFormat format = MTLPixelFormatInvalid;
    Mode mode = Mode::tiles;
    std::vector<uint8_t> wanted;
    std::array<uint64_t, 2> addresses{};
    unsigned calls = 0;
    unsigned seen = 0;
};
static Simulation simulation;

const detail::MockDispatch::Image& image(const detail::MockDispatch& dispatch, size_t index,
                                         const Surface& surface)
{
    require(index < dispatch.images.size(), "dm28 decoded dispatch lost an image binding");
    const auto& result = dispatch.images[index];
    const size_t rowBytes = surface.width * surface.bytesPerPixel;
    require(result.width == surface.width && result.height == surface.height &&
            result.row_bytes != surface.pitch &&
            result.bytes.size() >= (surface.height - 1) * result.row_bytes + rowBytes,
            "dm28 binding is not the repacked IOSurface shadow");
    return result;
}

void store(const detail::MockDispatch::Image& image, const Surface& surface, MTLPixelFormat format,
           unsigned x, unsigned y)
{
    auto* pixel = const_cast<std::byte*>(image.bytes.data()) + y * image.row_bytes + x * surface.bytesPerPixel;
    if (format == MTLPixelFormatRGBA8Unorm) {
        const std::array<uint8_t, 4> value{uint8_t(x * 3 + 1), uint8_t(y * 5 + 2),
                                          uint8_t((x + y) * 7 + 3), 255};
        std::memcpy(pixel, value.data(), sizeof(value));
    } else {
        const std::array<_Float16, 4> value{_Float16(x + 0.25), _Float16(y + 0.5),
                                           _Float16(x + y + 0.75), _Float16(1.0)};
        std::memcpy(pixel, value.data(), sizeof(value));
    }
}

void paint(const detail::MockDispatch::Image& image, const Surface& surface, MTLPixelFormat format,
           bool right, bool tiled)
{
    for (unsigned y = 0; y < surface.height; ++y) {
        for (unsigned x = 0; x < surface.width; ++x) {
            if ((x + y) % 2 || (tiled && (x >= surface.width / 2) != right))
                continue;
            store(image, surface, format, x, y);
        }
    }
}

void simulate(const detail::MockDispatch& dispatch)
{
    auto& s = simulation;
    ++s.calls;
    if (s.mode == Mode::tiles) {
        require(dispatch.images.size() == 1 && dispatch.arguments[0].bytes.size() == sizeof(uint32_t),
                "dm28 tile dispatch bindings differ");
        uint32_t right = 0;
        std::memcpy(&right, dispatch.arguments[0].bytes.data(), sizeof(right));
        require(right < 2, "dm28 tile argument is not a half selector");
        const auto& bound = image(dispatch, 0, *s.surface);
        s.addresses[right] = bound.address;
        s.seen |= 1u << right;
        // Partial edge regions retire separately. Painting the logical half is
        // idempotent and models the union of those physical callbacks.
        paint(bound, *s.surface, s.format, right == 1, true);
        return;
    }
    if (dispatch.images.size() == 1) {
        s.seen |= 1;
        paint(image(dispatch, 0, *s.surface), *s.surface, s.format, false, false);
    } else {
        require(dispatch.images.size() == 2, "dm28 reader lost its source or destination");
        s.seen |= 2;
        const auto& source = image(dispatch, 0, *s.surface);
        const auto& destination = image(dispatch, 1, *s.surface);
        const size_t rowBytes = s.surface->width * s.surface->bytesPerPixel;
        for (unsigned y = 0; y < s.surface->height; ++y)
            std::memcpy(const_cast<std::byte*>(destination.bytes.data()) + y * destination.row_bytes,
                        source.bytes.data() + y * source.row_bytes, rowBytes);
    }
}

void finish(id<MTLCommandBuffer> commands)
{
    [commands commit];
    [commands waitUntilCompleted];
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(nullptr);
    require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
            commands.error.localizedDescription.UTF8String ?: "dm28 shared-shadow command failed");
}

void requireRows(const void* bytes, const std::vector<uint8_t>& wanted, const Surface& surface,
                 const char* message)
{
    const auto* rows = static_cast<const uint8_t*>(bytes);
    const size_t rowBytes = surface.width * surface.bytesPerPixel;
    for (unsigned y = 0; y < surface.height; ++y)
        require(!std::memcmp(rows + y * surface.pitch, wanted.data() + y * surface.pitch, rowBytes), message);
}

void tiles(id<MTLDevice> device, id<MTLComputePipelineState> pipeline, Surface& surface,
           MTLPixelFormat format)
{
    auto wanted = dm27Fixture::expected(surface, format);
    simulation = Simulation{&surface, format, Mode::tiles};
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(simulate);
    auto commands = [[device newCommandQueue] commandBuffer];
    @autoreleasepool {
        auto target = dm27Fixture::texture(device, surface, format);
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:target atIndex:0];
        for (uint32_t right = 0; right < 2; ++right) {
            [encoder setBytes:&right length:sizeof(right) atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(surface.width, surface.height, 1)
                threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        [encoder endEncoding];
    }
    const auto before = readStats();
    finish(commands);
    const auto after = readStats();
    require(simulation.seen == 3, "dm28 tile halves did not both execute");
    require(simulation.addresses[0] == simulation.addresses[1],
            "dm28 tile dispatches did not share one shadow");
    require(after.blits == before.blits + 2, "dm28 tiles did not use one copy-in and one copy-out");
    require(surface.readAll() == wanted, "dm28 tile rows or IOSurface padding differ");
}

std::vector<uint8_t> copiedSurface(const Surface& source, const Surface& destination,
                                   const std::vector<uint8_t>& wanted)
{
    auto result = destination.before;
    const size_t rowBytes = source.width * source.bytesPerPixel;
    for (unsigned y = 0; y < source.height; ++y)
        std::memcpy(result.data() + y * destination.pitch, wanted.data() + y * source.pitch, rowBytes);
    return result;
}

void raw(id<MTLDevice> device, id<MTLComputePipelineState> writer, id<MTLComputePipelineState> reader,
         Surface& source, Surface& destination, MTLPixelFormat format, bool secondEncoder, bool blitAfter)
{
    auto wanted = dm27Fixture::expected(source, format);
    auto wantedDestination = copiedSurface(source, destination, wanted);
    simulation = Simulation{&source, format, Mode::raw, wanted};
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(simulate);
    auto commands = [[device newCommandQueue] commandBuffer];
    auto readback = [device newBufferWithLength:source.pitch * source.height options:shared];
    @autoreleasepool {
        auto input = dm27Fixture::texture(device, source, format);
        auto output = dm27Fixture::texture(device, destination, format);
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:writer];
        [encoder setTexture:input atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(source.width, source.height, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        if (secondEncoder) {
            [encoder endEncoding];
            encoder = [commands computeCommandEncoder];
        }
        [encoder setComputePipelineState:reader];
        [encoder setTexture:input atIndex:0];
        [encoder setTexture:output atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(source.width, source.height, 1)
            threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [encoder endEncoding];
        if (blitAfter) {
            auto blit = [commands blitCommandEncoder];
            [blit copyFromTexture:input sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(source.width, source.height, 1) toBuffer:readback
                destinationOffset:0 destinationBytesPerRow:source.pitch
                destinationBytesPerImage:source.pitch * source.height];
            [blit endEncoding];
        }
    }
    finish(commands);
    require(simulation.seen == 3, "dm28 RAW writer or reader did not execute");
    require(destination.readAll() == wantedDestination,
            secondEncoder ? "dm28 second compute encoder read stale source rows"
                          : "dm28 same-encoder reader read stale source rows");
    if (blitAfter)
        requireRows(readback.contents, wanted, source, "dm28 same-buffer blit read stale source rows");
}

void failed(id<MTLDevice> device, id<MTLComputePipelineState> writer, Surface& surface,
            MTLPixelFormat format)
{
    // Commit with another encoder open: none of the encoded compute or its
    // encoder-end publication task may run.
    dm27Fixture::failedCase(device, writer, surface, format);
}

} // namespace dm28Fixture

static void dm28(id<MTLDevice> device, char**)
{
    NSString* source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        static bool selected(uint2 p, uint2 size, uint right) {
            return p.x < size.x && p.y < size.y && ((p.x + p.y) & 1) == 0 &&
                   ((p.x >= size.x / 2) == bool(right));
        }
        kernel void tile_half(texture2d<half, access::write> dst [[texture(0)]],
                              constant uint& right [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
            if (selected(p, uint2(dst.get_width(), dst.get_height()), right))
                dst.write(half4(half(p.x) + 0.25h, half(p.y) + 0.5h,
                                half(p.x + p.y) + 0.75h, 1.0h), p);
        }
        kernel void tile_byte(texture2d<float, access::write> dst [[texture(0)]],
                              constant uint& right [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
            if (selected(p, uint2(dst.get_width(), dst.get_height()), right))
                dst.write(float4(float(p.x * 3 + 1), float(p.y * 5 + 2),
                                 float((p.x + p.y) * 7 + 3), 255.0f) / 255.0f, p);
        }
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
        kernel void copy_half(texture2d<half, access::read> src [[texture(0)]],
                              texture2d<half, access::write> dst [[texture(1)]],
                              uint2 p [[thread_position_in_grid]]) {
            if (p.x < dst.get_width() && p.y < dst.get_height()) dst.write(src.read(p), p);
        }
        kernel void copy_byte(texture2d<float, access::read> src [[texture(0)]],
                              texture2d<float, access::write> dst [[texture(1)]],
                              uint2 p [[thread_position_in_grid]]) {
            if (p.x < dst.get_width() && p.y < dst.get_height()) dst.write(src.read(p), p);
        }
    )msl";
    NSError* error = nil;
    auto library = [device newLibraryWithSource:source options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm28 compile shared-shadow kernels");
    auto pipeline = [&](const char* name) {
        auto result = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@(name)]
                                                            error:&error];
        require(result, error.localizedDescription.UTF8String ?: "dm28 create shared-shadow pipeline");
        return result;
    };
    auto tileHalf = pipeline("tile_half"), tileByte = pipeline("tile_byte");
    auto writeHalf = pipeline("write_half"), writeByte = pipeline("write_byte");
    auto copyHalf = pipeline("copy_half"), copyByte = pipeline("copy_byte");
    {
        auto x = dm27Fixture::makeSurface(MTLPixelFormatRGBA16Float, 72, 64, 576);
        auto y = dm27Fixture::makeSurface(MTLPixelFormatRGBA16Float, 72, 64, 576);
        dm28Fixture::tiles(device, tileHalf, x, MTLPixelFormatRGBA16Float);
        dm28Fixture::raw(device, writeHalf, copyHalf, x, y, MTLPixelFormatRGBA16Float, false, false);
        dm28Fixture::raw(device, writeHalf, copyHalf, x, y, MTLPixelFormatRGBA16Float, true, true);
        dm28Fixture::failed(device, writeHalf, x, MTLPixelFormatRGBA16Float);
    }
    {
        auto x = dm27Fixture::makeSurface(MTLPixelFormatRGBA8Unorm, 20, 12, 96);
        auto y = dm27Fixture::makeSurface(MTLPixelFormatRGBA8Unorm, 20, 12, 96);
        dm28Fixture::tiles(device, tileByte, x, MTLPixelFormatRGBA8Unorm);
        dm28Fixture::raw(device, writeByte, copyByte, x, y, MTLPixelFormatRGBA8Unorm, false, false);
        dm28Fixture::raw(device, writeByte, copyByte, x, y, MTLPixelFormatRGBA8Unorm, true, true);
        dm28Fixture::failed(device, writeByte, x, MTLPixelFormatRGBA8Unorm);
    }
    puts("dm-28-linear-storage-shadow-share: tiles, RAW encoders, blit, RGBA16F/RGBA8 padding and failure passed");
}
