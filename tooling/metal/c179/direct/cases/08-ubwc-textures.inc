/* SPDX-License-Identifier: MIT */

static void dm08(id<MTLDevice> device, char** argv)
{
    auto descriptor = [](MTLPixelFormat format, MTLTextureUsage usage, NSUInteger width = 32, bool mipmapped = false) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                     width:width height:32 mipmapped:mipmapped];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        return desc;
    };
    std::array<unsigned, 3> modes{};
    auto count = [&](id<MTLTexture> texture, tex::LayoutMode expected) {
        require(texture, "allocate UBWC policy fixture");
        const auto plane = [(id)texture renderSurface:0 slice:0];
        const auto mode = plane.flags.buffer ? tex::LayoutMode::ubwc :
                          plane.tiled ? tex::LayoutMode::tiled : tex::LayoutMode::linear;
        require(mode == expected, "unexpected texture layout choice");
        ++modes[unsigned(mode)];
        return texture;
    };
    using enum tex::LayoutMode;
    const auto rgba = MTLPixelFormatRGBA8Unorm;
    auto colorDesc = descriptor(rgba, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    auto target = count([device newTextureWithDescriptor:colorDesc], ubwc);
    auto bgraDesc = descriptor(MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead);
    auto bgra = count([device newTextureWithDescriptor:bgraDesc], ubwc);
    auto mipped = count([device newTextureWithDescriptor:descriptor(rgba, MTLTextureUsageShaderRead, 32, true)], ubwc);
    auto storageDesc = descriptor(MTLPixelFormatRGBA8Uint, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    storageDesc.storageMode = MTLStorageModePrivate;
    auto storage = count([device newTextureWithDescriptor:storageDesc], ubwc);
    count([device newTextureWithDescriptor:descriptor(rgba, MTLTextureUsageShaderRead, 15)], linear);
    count([device newTextureWithDescriptor:descriptor(MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead)], linear);
    count([device newTextureWithDescriptor:descriptor(MTLPixelFormatDepth32Float, MTLTextureUsageRenderTarget)], tiled);
    auto mutableDesc = descriptor(rgba, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
    auto mutableTexture = count([device newTextureWithDescriptor:mutableDesc], linear);
    auto incompatible = [mutableTexture newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
    requireTextureViewSurface(incompatible, mutableTexture, 0, 0);
    auto compatible = [bgra newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    requireTextureViewSurface(compatible, bgra, 0, 0);
    require([(id)compatible renderSurface:0 slice:0].flags.buffer == [(id)bgra renderSurface:0 slice:0].flags.buffer,
            "sRGB view shares the parent's UBWC flags");
    MTLTextureDescriptor* optOut = [colorDesc copy];
    optOut.allowGPUOptimizedContents = NO;
    count([device newTextureWithDescriptor:optOut], linear);
    auto buffer = [device newBufferWithLength:32 * 256 options:shared];
    count([buffer newTextureWithDescriptor:bgraDesc offset:0 bytesPerRow:256], linear);
    const auto placement = [device heapTextureSizeAndAlignWithDescriptor:colorDesc];
    auto hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModeShared;
    hd.type = MTLHeapTypePlacement;
    hd.size = placement.size + placement.align;
    auto heap = [device newHeapWithDescriptor:hd];
    auto placed = count([heap newTextureWithDescriptor:colorDesc offset:placement.align], linear);
    require(placed.heap == heap && placed.heapOffset == placement.align, "heap texture retains the selected placement");
    require(modes == std::array{6u, 1u, 4u}, "representative UBWC, tiled and linear counts");
    printf("UBWC layout census: ubwc=%u tiled=%u linear=%u\n", modes[unsigned(ubwc)], modes[unsigned(tiled)],
           modes[unsigned(linear)]);

    // Exercise a subregion spanning UBWC blocks, with a non-native row pitch.
    constexpr size_t pitch = 103, rows = 13, bytes = 25 * 4;
    const auto region = MTLRegionMake2D(3, 2, 25, rows);
    std::array<uint8_t, pitch * rows> pixels, result;
    pixels.fill(0xd3);
    result.fill(0xd3);
    for (size_t y = 0; y < rows; ++y)
        for (size_t x = 0; x < bytes; ++x)
            pixels[y * pitch + x] = uint8_t(y * 19 + x * 47);
    [bgra replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:pitch];
    [compatible getBytes:result.data() bytesPerRow:pitch fromRegion:region mipmapLevel:0];
    require(result == pixels, "Shared UBWC CPU round trip preserves pixels and row padding");
    MTLTextureDescriptor* managedDesc = [colorDesc copy];
    managedDesc.storageMode = MTLStorageModeManaged;
    auto managed = [device newTextureWithDescriptor:managedDesc];
    require(managed && [(id)managed renderSurface:0 slice:0].flags.buffer, "Managed texture uses UBWC");
    for (id<MTLTexture> texture : @[managed, placed]) {
        result.fill(0xd3);
        [texture replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:pitch];
        [texture getBytes:result.data() bytesPerRow:pitch fromRegion:region mipmapLevel:0];
        require(result == pixels, "Managed UBWC and heap fallback preserve pixels and padding");
    }

    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto blit = [commands blitCommandEncoder];
    const auto origin = region.origin;
    const auto extent = region.size;
    auto upload = [device newBufferWithBytes:pixels.data() length:pixels.size() options:shared];
    auto readback = [device newBufferWithLength:pixels.size() + 3 options:shared];
    std::memset(readback.contents, 0xd3, readback.length);
    [blit copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pixels.size()
              sourceSize:extent toTexture:target destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:extent
                toTexture:mipped destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
    [blit copyFromTexture:mipped sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:extent
                 toBuffer:readback destinationOffset:3 destinationBytesPerRow:pitch destinationBytesPerImage:pixels.size()];
    [blit endEncoding];
    finish(commands);
    require(!std::memcmp(static_cast<uint8_t*>(readback.contents) + 3, pixels.data(), pixels.size()),
            "buffer, UBWC texture and UBWC mip copies preserve exact bytes");

    auto shaders = library(device, argv[2]);
    commands = [queue commandBuffer];
    encodeRender(device, commands, shaders, target, false, false, false);
    encodeRender(device, commands, shaders, placed, false, false, true, target);
    finish(commands);
    require(readStats().draws >= 2 && (readStats().fragmentDescriptor[4] & A8XX_TEX_MEMOBJ_4_FLAG),
            "draw to UBWC and bind the flagged surface for fragment sampling");

    // The mock callback models the output of the synthetic storage shader.
    auto completion = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    completion(+[](const detail::MockDispatch& dispatch) {
        require(dispatch.images.size() == 1 && dispatch.images[0].flag_address,
                "compute write descriptor carries the UBWC flag plane");
        const auto data = dispatch.images[0].bytes;
        constexpr std::array<uint8_t, 4> pixel{9, 23, 47, 111};
        for (size_t i = 0; i < data.size(); i += pixel.size())
            std::memcpy(const_cast<std::byte*>(data.data()) + i, pixel.data(), pixel.size());
    });
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"ubwc_test_write"] error:nil];
    require(pipeline, "create UBWC storage writer");
    commands = [queue commandBuffer];
    auto compute = [commands computeCommandEncoder];
    [compute setComputePipelineState:pipeline];
    [compute setTexture:storage atIndex:0];
    [compute dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [compute endEncoding];
    blit = [commands blitCommandEncoder];
    [blit copyFromTexture:storage sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:extent
                 toBuffer:readback destinationOffset:3 destinationBytesPerRow:pitch destinationBytesPerImage:pixels.size()];
    [blit endEncoding];
    finish(commands);
    completion(nullptr);
    for (size_t y = 0; y < rows; ++y) {
        constexpr std::array<uint8_t, 4> pixel{9, 23, 47, 111};
        for (size_t x = 0; x < bytes; x += pixel.size())
            require(!std::memcmp(static_cast<uint8_t*>(readback.contents) + 3 + y * pitch + x, pixel.data(), pixel.size()),
                    "storage image readback matches the modeled compute write");
    }

    // The host models a uniform mip chain and checks the flagged-to-linear transition.
    completion(+[](const detail::MockDispatch& dispatch) {
        require(dispatch.images.size() == 2, "generateMipmaps binds two image views");
        const auto [output, input] = std::minmax(dispatch.images[0], dispatch.images[1],
            [](const auto& a, const auto& b) { return a.width < b.width; });
        require(input.width == output.width * 2 && !!input.flag_address == (input.width >= 16) &&
                !!output.flag_address == (output.width >= 16), "mip dispatch selects the expected flag planes");
        require(input.bytes.front() == std::byte{41}, "mip dispatch sees the previous level");
        std::memset(const_cast<std::byte*>(output.bytes.data()), 41, output.bytes.size());
    });
    std::array<uint8_t, 32 * 32 * 4> uniform;
    uniform.fill(41);
    [mipped replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:uniform.data() bytesPerRow:128];
    commands = [queue commandBuffer];
    blit = [commands blitCommandEncoder];
    [blit generateMipmapsForTexture:mipped];
    [blit endEncoding];
    finish(commands);
    completion(nullptr);
    for (NSUInteger level = 1; level < mipped.mipmapLevelCount; ++level) {
        const auto side = 32u >> level;
        std::vector<uint8_t> mip(side * side * 4);
        [mipped getBytes:mip.data() bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side)
            mipmapLevel:level];
        require(std::ranges::all_of(mip, [](uint8_t component) { return component == 41; }), "exact mip readback");
    }
}
