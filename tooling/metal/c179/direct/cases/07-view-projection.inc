/* SPDX-License-Identifier: MIT */

namespace dm07Fixture {

std::optional<tex::TextureLayout>& textureLayout(id<MTLTexture> texture)
{
    const auto ivar = class_getInstanceVariable(object_getClass(texture), "layout");
    require(ivar, "find Direct texture layout for the host fixture");
    auto* bytes = static_cast<std::byte*>((__bridge void*)texture);
    return *reinterpret_cast<std::optional<tex::TextureLayout>*>(bytes + ivar_getOffset(ivar));
}

void verifyAttachment(uint64_t sequence, uint64_t base, uint64_t offset, std::optional<uint64_t> flagOffset)
{
    const auto pitch = REG_A6XX_RB_MRT_PITCH(0);
    const auto flagBase = REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0);
    std::array<std::optional<uint32_t>, 5> color;
    std::array<std::optional<uint32_t>, 3> flags;
    for (const auto& record : dm05Fixture::readTrace()) {
        if (record.meta.seq != sequence)
            continue;
        require(record.payload.status == kIOReturnSuccess, "Direct view submission reported an error");
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require(!record.payload.flags && record.data.size() % sizeof(uint32_t) == 0,
                "Direct view IB capture is incomplete");
        std::vector<uint32_t> words(record.data.size() / sizeof(uint32_t));
        std::memcpy(words.data(), record.data.data(), record.data.size());
        for (size_t i = 0; i < words.size();) {
            const auto header = words[i++];
            const bool reg = pkt_is_type4(header);
            require(reg || pkt_is_type7(header), "invalid packet header in Direct view IB");
            const auto count = reg ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - i, "truncated packet in Direct view IB");
            if (reg) {
                for (uint32_t j = 0; j < count; ++j) {
                    const auto address = type4_pkt_offset(header) + j;
                    if (address >= pitch - 1 && address < pitch - 1 + color.size())
                        color[address - (pitch - 1)] = words[i + j];
                    if (address >= flagBase && address < flagBase + flags.size())
                        flags[address - flagBase] = words[i + j];
                }
            }
            i += count;
        }
    }
    const auto present = [](auto value) { return value.has_value(); };
    require(std::ranges::all_of(color, present) && std::ranges::all_of(flags, present),
            "SYSMEM attachment registers are absent from the captured IBs");
    const auto address = uint64_t(*color[4]) << 32 | *color[3];
    require(address >= base && address - base == offset && *color[1] * 64 == 256 &&
            *color[2] * 64 == 5 * 4096, "wrong mip/face attachment address or pitch in PM4");
    const auto flagAddress = uint64_t(*flags[1]) << 32 | *flags[0];
    if (flagOffset) {
        const auto packedPitch = *flags[2];
        require(flagAddress >= base && flagAddress - base == *flagOffset &&
                (packedPitch & 0x7ff) * 64 == 64 && (packedPitch >> 11) * 512 == 3 * 4096 &&
                (*color[0] & (1u << 11)), "wrong UBWC address, pitch or face stride in PM4");
    } else {
        require(!flagAddress && !*flags[2] &&
                !(*color[0] & (1u << 11)), "linear mip inherited the previous mip's UBWC state");
    }
}

void attachments(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    constexpr uint64_t page = 4096;
    constexpr auto format = MTLPixelFormatBGRA8Unorm;
    id<MTLTexture> child;
    __weak id<MTLTexture> weakRoot;
    uint64_t base;
    @autoreleasepool {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                       width:64 height:128 mipmapped:YES];
        desc.textureType = MTLTextureType2DArray;
        desc.mipmapLevelCount = 4;
        desc.arrayLength = 3;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        auto root = [device newTextureWithDescriptor:desc];
        require(root, "allocate storage for the compressed attachment fixture");
        weakRoot = root;
        base = uintptr_t(((void* (*)(id, SEL))objc_msgSend)(root, sel_registerName("virtualAddress")));

        // Install the synthetic producer's geometry before creating any view.
        // The ordinary Metal factory reserves linear storage for color targets.
        const auto compressed = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm,
            .type = tex::TextureType::d2_array, .mode = tex::LayoutMode::ubwc,
            .width = 64, .height = 17, .layers = 3, .mip_levels = 4});
        require(base && root.allocatedSize >= compressed.size_bytes(), "fit UBWC geometry in mock storage");
        textureLayout(root) = compressed;

        auto parent = [root newTextureViewWithPixelFormat:format textureType:MTLTextureType2DArray
                                                  levels:NSMakeRange(1, 3) slices:NSMakeRange(1, 2)];
        child = [parent newTextureViewWithPixelFormat:format textureType:MTLTextureType2D
                                               levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 1)];
        require(child && child.parentTexture == parent, "create nested mip and face attachment views");
    }
    require(weakRoot && child.rootResource == weakRoot && child.parentTexture.parentTexture == weakRoot,
            "attachment view lost its parents");

    // Three compressed mips contribute one flag page each per face. Color
    // slices occupy 2, 1, 1, and 1/4 pages, with each face rounded to 5 pages.
    constexpr uint64_t face2 = (3 * 3 + 2 * 5) * page;
    constexpr uint64_t mip2 = face2 + 3 * page;
    constexpr uint64_t flag2 = (2 * 3 + 2) * page;
    constexpr uint64_t mip3 = face2 + 4 * page;
    const auto surface = [(id)child renderSurface:0 slice:0];
    const auto linear = [(id)child renderSurface:1 slice:0];
    require(child.bufferOffset == mip2 && child.bufferBytesPerRow == 256 &&
            surface.memory.offset == mip2 && surface.memory.length == page && surface.layer_bytes == page &&
            surface.tiled && surface.flags.buffer == surface.memory.buffer && surface.flags.offset == flag2 &&
            surface.flags.length == page && surface.flag_layer_stride == 3 * page && surface.flag_row_pitch == 64,
            "nested attachment must select root face 2 mip 2 and its independent flag plane");
    require(linear.memory.offset == mip3 && linear.memory.length == page / 4 && !linear.tiled &&
            !linear.flags.buffer, "the next mip crosses into linear storage on the same face");

    require(setenv("PIANO_DIRECT_RENDER_MODE", "sysmem", 1) == 0, "select the SYSMEM packet path for the fixture");
    auto pipeline = renderPipeline(device, shaders, format, false, false, false);
    auto queue = [device newCommandQueue];
    const auto before = readStats();
    for (NSUInteger level = 0; level < 2; ++level) {
        auto commands = [queue commandBufferWithUnretainedReferences];
        @autoreleasepool {
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            auto color = pass.colorAttachments[0];
            color.texture = child;
            color.level = level;
            color.loadAction = MTLLoadActionLoad;
            color.storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            require(encoder, "encode load/store with a nested Direct attachment");
            [encoder setRenderPipelineState:pipeline];
            [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                              offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            if (level == 1)
                child = nil;
        }
        finish(commands);
    }
    const auto after = readStats();
    require(after.renders == before.renders + 2 && after.draws == before.draws + 2 && after.legacy == before.legacy,
            "expected two Direct draws for attachment packet inspection");
    verifyAttachment(1, base, mip2, flag2);
    verifyAttachment(2, base, mip3, std::nullopt);
    puts("Decoded nested mip 2 data/flags and mip 3 linear color addresses");
}

void volume(id<MTLDevice> device)
{
    auto desc = [MTLTextureDescriptor new];
    desc.textureType = MTLTextureType3D;
    desc.pixelFormat = MTLPixelFormatRGBA8Unorm;
    desc.width = desc.height = desc.depth = 8;
    desc.mipmapLevelCount = 4;
    desc.storageMode = MTLStorageModeManaged;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> child;
    constexpr uint32_t value = 0xff396ab5;
    const auto region = MTLRegionMake3D(0, 0, 1, 1, 1, 1);
    @autoreleasepool {
        auto root = [device newTextureWithDescriptor:desc];
        auto parent = [root newTextureViewWithPixelFormat:desc.pixelFormat textureType:desc.textureType
                                                  levels:NSMakeRange(1, 2) slices:NSMakeRange(0, 1)];
        child = [parent newTextureViewWithPixelFormat:desc.pixelFormat textureType:desc.textureType
                                               levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        require(parent.arrayLength == 1 && parent.depth == 4 && child && child.arrayLength == 1 && child.depth == 2 &&
                child.storageMode == MTLStorageModeManaged, "managed volume mips preserve a single Metal layer");
        [root replaceRegion:region mipmapLevel:2 slice:0 withBytes:&value bytesPerRow:4 bytesPerImage:4];
    }
    const auto surface = [(id)child renderSurface:0 slice:1];
    constexpr uint64_t mip2 = (8 + 4) * 4096;
    require(child.bufferOffset == mip2 && child.bufferBytesPerRow == 256 &&
            surface.memory.offset == mip2 + 4096 && surface.memory.length == 4096 &&
            surface.layer_stride == 4096, "Z slice uses the minified image stride at absolute mip 2");
    uint32_t observed = 0;
    [child getBytes:&observed bytesPerRow:4 bytesPerImage:4 fromRegion:region mipmapLevel:0 slice:0];
    require(observed == value, "managed volume view reads the selected root Z slice after parent release");
}

void bufferAndStencil(id<MTLDevice> device)
{
    id<MTLTexture> view;
    @autoreleasepool {
        auto buffer = [device newBufferWithLength:4096 options:shared];
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      width:17 height:1 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        auto root = [buffer newTextureWithDescriptor:desc offset:256 bytesPerRow:68];
        view = [root newTextureViewWithPixelFormat:desc.pixelFormat];
    }
    require(view && view.bufferOffset == 256 && view.bufferBytesPerRow == 68,
            "buffer-backed view reports the caller's offset and tight row pitch");
    const auto tight = [(id)view renderSurface:0 slice:0];
    require(tight.memory.offset == 256 && tight.memory.length == 68 && tight.layer_bytes == 68 &&
            tight.row_pitch == 128, "GPU padding does not extend the owned buffer row");

    id<MTLTexture> stencil;
    @autoreleasepool {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                      width:32 height:16 mipmapped:YES];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = 3;
        desc.mipmapLevelCount = 3;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        auto root = [device newTextureWithDescriptor:desc];
        auto parent = [root newTextureViewWithPixelFormat:desc.pixelFormat textureType:MTLTextureType2DArray
                                                  levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 2)];
        stencil = [parent newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8 textureType:MTLTextureType2D
                                                 levels:NSMakeRange(1, 1) slices:NSMakeRange(1, 1)];
    }
    // Each of the three tiled D32 and S8 mips occupies one page. The S8
    // plane follows all three D32 faces, and the view starts at face 2 mip 2.
    constexpr uint64_t stencilOffset = (3 * 3 + 2 * 3 + 2) * 4096;
    require(stencil && stencil.bufferOffset == stencilOffset && stencil.bufferBytesPerRow == 128,
            "X32 stencil view adds the split plane origin once at root face 2 mip 2");
    const auto s8 = [(id)stencil renderSurface:0 slice:0];
    require(s8.memory.offset == stencilOffset && s8.memory.length == 4096 && s8.row_pitch == 128 &&
            s8.layer_stride == 3 * 4096 && !s8.flags.buffer, "split stencil attachment uses the S8 layout");
}

void iosurfacePlane(id<MTLDevice> device)
{
    const auto plane = [](unsigned w, unsigned h, unsigned bytes, unsigned offset) {
        return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w),
                 (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                 (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @128,
                 (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(bytes),
                 (__bridge NSString*)kIOSurfacePlaneOffset: @(offset),
                 (__bridge NSString*)kIOSurfacePlaneSize: @(128 * h)};
    };
    auto props = @{(__bridge NSString*)kIOSurfaceWidth: @32,
                   (__bridge NSString*)kIOSurfaceHeight: @16,
                   (__bridge NSString*)kIOSurfacePixelFormat: @('420v'),
                   (__bridge NSString*)kIOSurfaceAllocSize: @8192,
                   (__bridge NSString*)kIOSurfacePlaneInfo: @[plane(32, 16, 1, 0), plane(16, 8, 2, 4096)]};
    auto io = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(io, "allocate IOSurface with a nonzero plane offset");
    id<MTLTexture> child, luma;
    @autoreleasepool {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                      width:16 height:8 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        auto chroma = [device newTextureWithDescriptor:desc iosurface:io plane:1];
        auto parent = [chroma newTextureViewWithPixelFormat:desc.pixelFormat];
        child = [parent newTextureViewWithPixelFormat:desc.pixelFormat];
        desc.pixelFormat = MTLPixelFormatR8Unorm;
        desc.width = 32;
        desc.height = 16;
        luma = [device newTextureWithDescriptor:desc iosurface:io plane:0];
        CFRelease(io);
    }
    require(child && luma && child.bufferOffset == 4096 && child.bufferBytesPerRow == 128 &&
            child.iosurface == luma.iosurface && child.iosurfacePlane == 1, "nested plane view keeps the one true origin");
    const auto uv = [(id)child renderSurface:0 slice:0];
    const auto y = [(id)luma renderSurface:0 slice:0];
    require(uv.memory.buffer == y.memory.buffer && uv.memory.offset == 4096 && uv.memory.length == 8 * 128 &&
            y.memory.offset == 0 && y.memory.length == 16 * 128 && !uv.flags.buffer,
            "plane aliases share storage and preserve independent byte bounds");
}

void invalidSpans(id<MTLDevice> device)
{
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                  width:64 height:128 mipmapped:NO];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = 2;
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    auto root = [device newTextureWithDescriptor:desc];
    auto view = [root newTextureViewWithPixelFormat:desc.pixelFormat];
    require(root && view, "allocate a root and alias for the invalid span fixtures");

    const auto requireEmpty = [](id<MTLTexture> texture, const char* message) {
        const auto surface = [(id)texture renderSurface:0 slice:0];
        require(!texture.bufferOffset && !texture.bufferBytesPerRow && !surface.memory.buffer &&
                !surface.memory.offset && !surface.memory.length && !surface.row_pitch && !surface.flags.buffer,
                message);
    };
    const auto backingSize = root.allocatedSize;
    auto& layout = textureLayout(root);
    layout.reset();
    requireEmpty(root, "a missing texture layout returns neutral getters and an empty attachment");
    requireEmpty(view, "a missing root layout returns neutral getters and an empty attachment");

    // Keep the alias's color aspect and install a root that requires a depth or stencil selection.
    layout = tex::TextureLayout::create({.format = tex::Format::depth32_stencil8,
        .type = tex::TextureType::d2_array, .mode = tex::LayoutMode::tiled,
        .width = 64, .height = 17, .layers = 2});
    requireEmpty(view, "an invalid aspect returns neutral getters and an empty attachment");

    layout = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm,
        .type = tex::TextureType::d2_array, .mode = tex::LayoutMode::ubwc,
        .width = 64, .height = 17, .layers = 2});
    auto& mip = const_cast<tex::MipLayout&>(layout->mips().front());
    require(mip.flag_slice_bytes && layout->flag_layer_stride() && layout->size_bytes() <= backingSize,
            "fit UBWC data and flags in the fixture backing before moving the flags");
    const auto requireNoFlags = [&](NSUInteger slice) {
        const auto surface = [(id)root renderSurface:0 slice:slice];
        require(surface.memory.buffer && surface.memory.length && surface.tiled && !surface.flags.buffer &&
                !surface.flags.offset && !surface.flags.length && !surface.flag_layer_stride && !surface.flag_row_pitch,
                "an out-of-backing UBWC range leaves the data surface and omits the flags");
    };
    // The first face's flags fit at the end of the span, but those for the second face overrun it.
    mip.flag_offset = layout->size_bytes() - mip.flag_slice_bytes;
    requireNoFlags(0);
    mip.flag_offset = backingSize;
    requireNoFlags(1);
    puts("Invalid view spans returned neutral values and omitted out-of-backing UBWC flags");
}

void layeredBacking(id<MTLDevice> device)
{
    // A 3-layer 2D-array root whose backing is shorter than the installed UBWC
    // layout. The attachment addresses every remaining layer, so the data
    // range must end at the backing end (a DMA bound). With the same layout in
    // a full-size backing the multi-layer length must stay exactly what the
    // layout's own remaining-layer span is.
    const auto compressed = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm,
        .type = tex::TextureType::d2_array, .mode = tex::LayoutMode::ubwc,
        .width = 256, .height = 256, .layers = 3});
    const auto sliceBytes = compressed.mips().front().slice_bytes;
    const auto firstOffset = compressed.mips().front().offset;
    const auto oldLength = 2 * compressed.layer_stride(0) + sliceBytes;
    // UBWC flags sit on their own plane, so the colour layer stride equals one slice.
    // The multi-layer length must exceed a single slice and fit inside the layout.
    require(sliceBytes && compressed.flag_layer_stride() &&
            oldLength > sliceBytes && oldLength <= compressed.size_bytes(),
            "the three-layer UBWC range must exceed one slice and fit its own layout");

    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:256 height:256 mipmapped:NO];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = 3;
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    // Factory linear storage for 256x256x3 is 786432 bytes: shorter than the
    // UBWC layout's data plus flag planes. The 256x320 backing holds it whole.
    constexpr uint64_t shortBacking = 256 * 256 * 4 * 3;
    constexpr uint64_t fullBacking = 256 * 320 * 4 * 3;
    require(compressed.size_bytes() > shortBacking && compressed.size_bytes() <= fullBacking,
            "the UBWC layout must exceed the short backing and fit the full backing");
    auto shortRoot = [device newTextureWithDescriptor:desc];
    desc.height = 320;
    auto fullRoot = [device newTextureWithDescriptor:desc];
    require(shortRoot && fullRoot, "allocate short and full backings for the layered range fixture");
    textureLayout(shortRoot) = compressed;
    textureLayout(fullRoot) = compressed;

    const auto shortSurface = [(id)shortRoot renderSurface:0 slice:0];
    require(shortSurface.tiled && shortSurface.memory.buffer && shortSurface.memory.offset == firstOffset &&
            shortSurface.memory.length == shortBacking - firstOffset && shortSurface.layer_bytes == sliceBytes,
            "the layered range must end at the short backing end");
    const auto fullSurface = [(id)fullRoot renderSurface:0 slice:0];
    require(fullSurface.memory.offset == firstOffset && fullSurface.memory.length == oldLength &&
            fullSurface.layer_bytes == sliceBytes, "a full-size backing must keep the old length exactly");
    puts("Layered attachment ranges clamp to the backing end and keep the full layout length");
}

} // namespace dm07Fixture

static void dm07(id<MTLDevice> device, char** argv)
{
    const auto graphics = library(device, argv[2]);
    require([library(device, argv[3]) newFunctionWithName:@"gb_fluid"] &&
            [library(device, argv[4]) newFunctionWithName:@"generic_private"], "load the pinned compute fixtures");
    dm07Fixture::attachments(device, graphics);
    dm07Fixture::volume(device);
    dm07Fixture::bufferAndStencil(device);
    dm07Fixture::invalidSpans(device);
    dm07Fixture::layeredBacking(device);
    dm07Fixture::iosurfacePlane(device);
}
