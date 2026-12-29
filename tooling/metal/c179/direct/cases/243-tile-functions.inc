/* SPDX-License-Identifier: MIT */
// dm-243: a tile function in the middle of a render pass (DirectTile.inc). The host runs no shader: the completion callback
// does on the CPU what the kernel does to the attachment copies the dispatch binds, so the attachments' bytes show the copies
// in and out, their order with the dispatches, and the slice and level they address. The callback also checks the dispatch: one
// threadgroup per tile of the render area. The shader's own arithmetic is the translator's (its engine_tile tests).

namespace dm243Fixture {

constexpr NSUInteger kWidth = 40, kHeight = 24, kTile = 16;

struct Seen {
    unsigned dispatches = 0, images = 0, width = 0, height = 0, row = 0;
    piano::a830::Size local{}, groups{};
    uint32_t key = 0;
};
Seen seen;

// invert: every byte of a texel but alpha. A second attachment gets the first one's texel plus the buffer's word.
void run(const detail::MockDispatch& dispatch)
{
    ++seen.dispatches;
    seen.images = unsigned(dispatch.images.size());
    seen.local = dispatch.local;
    seen.groups = dispatch.groups;
    require(!dispatch.images.empty(), "dm243 a tile dispatch binds its attachment copies");
    const auto& image = dispatch.images[0];
    seen.width = image.width;
    seen.height = image.height;
    for (uint32_t y = 0; y < image.height; ++y)
        for (uint32_t x = 0; x < image.width; ++x) {
            auto* texel = const_cast<std::byte*>(image.bytes.data()) + y * image.row_bytes + x * 4;
            for (unsigned c = 0; c < 3; ++c)
                texel[c] = ~texel[c];
        }
}

NSString* const kSource = @R"msl(
    #include <metal_stdlib>
    using namespace metal;
    struct Pixel { half4 color [[color(0)]]; };
    kernel void invert_tile(imageblock<Pixel, imageblock_layout_implicit> block, constant float &one [[buffer(0)]],
                            ushort2 at [[thread_position_in_threadgroup]]) {
        Pixel p = block.read(at);
        p.color.rgb = half(one) - p.color.rgb;
        block.write(p, at);
    }
    struct Own { half4 color; };
    kernel void own_tile(imageblock<Own, imageblock_layout_explicit> block, ushort2 at [[thread_position_in_threadgroup]]) {
        block.data(at)->color += 1.0h;
    }
    kernel void memory_tile(imageblock<Pixel, imageblock_layout_implicit> block, threadgroup float *kept [[threadgroup(0)]],
                            ushort2 at [[thread_position_in_threadgroup]]) {
        Pixel p = block.read(at);
        kept[at.x] += p.color.r;
        p.color.g = half(kept[at.x]);
        block.write(p, at);
    }
)msl";

id<MTLTexture> target(id<MTLDevice> device, MTLPixelFormat format, MTLStorageMode storage, NSUInteger slices = 1, NSUInteger levels = 1,
                      NSUInteger samples = 1)
{
    auto* desc = [MTLTextureDescriptor new];
    desc.textureType = samples > 1 ? MTLTextureType2DMultisample : slices > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    desc.pixelFormat = format;
    desc.width = kWidth * (levels > 1 ? 2 : 1);
    desc.height = kHeight * (levels > 1 ? 2 : 1);
    desc.arrayLength = slices;
    desc.mipmapLevelCount = levels;
    desc.sampleCount = samples;
    desc.storageMode = storage;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto result = [device newTextureWithDescriptor:desc];
    require(result != nil, "dm243 render target");
    return result;
}

std::vector<uint32_t> pattern()
{
    std::vector<uint32_t> result(kWidth * kHeight);
    for (size_t i = 0; i < result.size(); ++i)
        result[i] = uint32_t(i * 0x01030507u) ^ 0x5a000000u;
    return result;
}

} // namespace dm243Fixture

static void dm243(id<MTLDevice> device, char** argv)
{
    using namespace dm243Fixture;
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:kSource options:nil error:&error];
    require(shaders != nil, error.localizedDescription.UTF8String ?: "dm243 compile the tile functions");
    const auto pipeline = [&](NSString* name, MTLPixelFormat format, NSUInteger samples = 1) {
        auto* desc = [MTLTileRenderPipelineDescriptor new];
        desc.tileFunction = [shaders newFunctionWithName:name];
        desc.colorAttachments[0].pixelFormat = format;
        desc.rasterSampleCount = samples;
        error = nil;
        return [device newRenderPipelineStateWithTileDescriptor:desc options:MTLPipelineOptionNone reflection:nil error:&error];
    };
    auto invert = pipeline(@"invert_tile", MTLPixelFormatBGRA8Unorm);
    require(invert != nil, error.localizedDescription.UTF8String ?: "dm243 tile pipeline");
    require(invert.maxTotalThreadsPerThreadgroup >= kTile * kTile && invert.imageblockSampleLength == 4 &&
            [invert imageblockMemoryLengthForDimensions:MTLSizeMake(kTile, kTile, 1)] == 4 * kTile * kTile &&
            !invert.threadgroupSizeMatchesTileSize, "dm243 the state's tile answers");

    auto graphics = library(device, argv[2]);
    auto* drawing = [MTLRenderPipelineDescriptor new];
    drawing.vertexFunction = [graphics newFunctionWithName:@"xr_vs"];
    drawing.fragmentFunction = [graphics newFunctionWithName:@"xr_fs"];
    drawing.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto draws = [device newRenderPipelineStateWithDescriptor:drawing error:&error];
    require(draws != nil, "dm243 render pipeline");
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto sampled = target(device, MTLPixelFormatRGBA8Unorm, MTLStorageModeShared);

    auto queue = [device newCommandQueue];
    const auto passOf = [&](id<MTLTexture> texture, NSUInteger slice = 0, NSUInteger level = 0) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].slice = slice;
        pass.colorAttachments[0].level = level;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.tileWidth = kTile;
        pass.tileHeight = kTile;
        return pass;
    };
    auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    // `times` tile dispatches, each between two draws.
    const auto render = [&](MTLRenderPassDescriptor* pass, id<MTLRenderPipelineState> tile, unsigned times) {
        seen = {};
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder && encoder.tileWidth == kTile && encoder.tileHeight == kTile, "dm243 the encoder's tile size");
        const auto draw = [&] {
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        [encoder setRenderPipelineState:draws];
        [encoder setFragmentTexture:sampled atIndex:3];
        [encoder setFragmentSamplerState:sampler atIndex:1];
        draw();
        const float one = 1;
        [encoder setTileBytes:&one length:sizeof(one) atIndex:0];
        [encoder setRenderPipelineState:tile];
        for (unsigned i = 0; i < times; ++i) {
            [encoder dispatchThreadsPerTile:MTLSizeMake(kTile, kTile, 1)];
            draw();   // with the render state from before the tile function
        }
        [encoder endEncoding];
        observe(run);
        [commands commit];
        [commands waitUntilCompleted];
        observe(nullptr);
        return commands.error.localizedDescription;
    };
    const auto original = pattern();
    const auto region = MTLRegionMake2D(0, 0, kWidth, kHeight);
    const auto check = [&](id<MTLTexture> texture, NSUInteger slice, NSUInteger level, bool inverted, const char* what) {
        std::vector<uint32_t> got(original.size());
        [texture getBytes:got.data() bytesPerRow:kWidth * 4 bytesPerImage:0 fromRegion:region mipmapLevel:level slice:slice];
        for (size_t i = 0; i < got.size(); ++i)
            require(got[i] == (inverted ? original[i] ^ 0x00ffffffu : original[i]), what);
    };
    const auto fill = [&](id<MTLTexture> texture, NSUInteger slice, NSUInteger level) {
        [texture replaceRegion:region mipmapLevel:level slice:slice withBytes:original.data() bytesPerRow:kWidth * 4 bytesPerImage:0];
    };

    auto plain = target(device, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared);
    fill(plain, 0, 0);
    require(!render(passOf(plain), invert, 0), "dm243 the queue's first job, which also prepares the texture");
    const auto before = readStats();
    auto* failure = render(passOf(plain), invert, 1);
    const auto after = readStats();
    require(!failure, failure.UTF8String ?: "dm243 tile dispatch");
    require(seen.dispatches == 1 && seen.images == 1 && seen.width == kWidth && seen.height == kHeight, "dm243 the attachment's copy");
    require(seen.local == piano::a830::Size{kTile, kTile, 1} && seen.groups == piano::a830::Size{3, 2, 1}, "dm243 one threadgroup per tile");
    require(after.renders - before.renders == 2, "dm243 the pass goes on after the tile dispatch");
    require(after.submits - before.submits == 1 && after.joinedComputes - before.joinedComputes >= 1 &&
            after.compute == before.compute, "dm243 one kernel job");
    check(plain, 0, 0, true, "dm243 the tile function's pixels reach the attachment");
    require(!render(passOf(plain), invert, 2) && seen.dispatches == 2, "dm243 two tile dispatches");
    check(plain, 0, 0, true, "dm243 the second dispatch works on what the first one wrote");

    auto layered = target(device, MTLPixelFormatBGRA8Unorm, MTLStorageModeShared, 3, 2);
    for (NSUInteger slice = 0; slice < 3; ++slice)
        fill(layered, slice, 1);
    require(!render(passOf(layered, 2, 1), invert, 1), "dm243 a slice and level");
    check(layered, 2, 1, true, "dm243 the pass's own slice and level");
    check(layered, 1, 1, false, "dm243 another slice");

    // What is not implemented fails by name and leaves the attachment alone.
    const auto refuses = [&](NSString* message, NSString* word) {
        require(message && [message containsString:word], message.UTF8String ?: word.UTF8String);
        require(!seen.dispatches, "dm243 a refused dispatch ran");
    };
    fill(plain, 0, 0);
    refuses(render(passOf(plain), pipeline(@"invert_tile", MTLPixelFormatRGBA8Unorm), 1), @"another color format");
    check(plain, 0, 0, false, "dm243 a refused dispatch wrote");
    refuses(render(passOf(target(device, MTLPixelFormatBGRA8Unorm, MTLStorageModeMemoryless)), invert, 1), @"memoryless");
    const auto unavailable = [&](NSString* name, NSString* word) {
        require(!pipeline(name, MTLPixelFormatBGRA8Unorm) && [error.localizedDescription containsString:word],
                error.localizedDescription.UTF8String ?: name.UTF8String);
    };
    unavailable(@"own_tile", @"explicit imageblock");
    unavailable(@"memory_tile", @"threadgroup memory");
    require(!pipeline(@"invert_tile", MTLPixelFormatBGRA8Unorm, 4) && [error.localizedDescription containsString:@"multisampled"],
            "dm243 a multisampled tile pipeline");
    puts("dm-243-tile-functions: tiles, copies, slices, one job, refusals by name");
}
