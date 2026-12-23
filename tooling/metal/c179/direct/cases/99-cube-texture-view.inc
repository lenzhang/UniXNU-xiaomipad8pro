/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub

// dm-99: views of cubemaps (Desk View on Step 74, `189-smoke-desk-view`):
//   `direct-failure reason=creation_texture_refused op=newTextureView type=cube format=115
//    width=128 height=128 layers=6 mips=1 parent_type=cube parent_mips=5 parent_layers=1
//    levels=1+1 slices=0+6 detail=invalid Direct texture view type, range or storage`.
// A cube's six faces are its slices. Before the fix every view of a cube parent was refused:
// the view path knew only 1D, 2D and 3D parents, and a cube's Metal arrayLength (1) was taken
// for its slice count, so slices 0+6 was out of range as well.
//   1. Desk View's exact request answers what the system device answers
//   2. the view reaches its parent's own mip and face bytes, both ways
//   3. the Metal view table for cube and cube-array parents agrees with the system device
//   4. what Metal refuses (a range that is not whole cubes, another dimension, an array that
//      is not a cube) is refused here too
//   6. six layers of a 2D array view as a cube and twelve as a cube array (W-136: the Mac's
//      validation takes them; the front end refused `type=cube parent_type=2d_array` on pad1),
//      and such a cube view samples as a cube at its own layers
//   5. a cube view, a face-array view and a single-face view bind for sampling and as a
//      render attachment

namespace dm99Fixture {

id<MTLTexture> cube(id<MTLDevice> device, MTLTextureType type, NSUInteger cubes, MTLPixelFormat format,
                   MTLStorageMode storage, bool renderTarget)
{
    auto* desc = [MTLTextureDescriptor new];
    desc.textureType = type;
    desc.pixelFormat = format;
    desc.width = 128;
    desc.height = 128;
    desc.depth = 1;
    desc.mipmapLevelCount = 5;
    desc.arrayLength = cubes;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView |
                  (renderTarget ? MTLTextureUsageRenderTarget : 0);
    desc.storageMode = storage;
    return [device newTextureWithDescriptor:desc];
}

struct Shape {
    MTLTextureType type;
    NSUInteger width, height, depth, layers, mips, level, slice;
    MTLPixelFormat format;
};

Shape shape(id<MTLTexture> view)
{
    return {view.textureType, view.width, view.height, view.depth, view.arrayLength, view.mipmapLevelCount,
            view.parentRelativeLevel, view.parentRelativeSlice, view.pixelFormat};
}

bool same(Shape a, Shape b)
{
    return a.type == b.type && a.width == b.width && a.height == b.height && a.depth == b.depth &&
           a.layers == b.layers && a.mips == b.mips && a.level == b.level && a.slice == b.slice &&
           a.format == b.format;
}

void describe(Shape s, char* out, size_t cap)
{
    std::snprintf(out, cap, "type=%lu %lux%lu depth=%lu layers=%lu mips=%lu rel=%lu+%lu format=%lu",
                  (unsigned long)s.type, (unsigned long)s.width, (unsigned long)s.height,
                  (unsigned long)s.depth, (unsigned long)s.layers, (unsigned long)s.mips,
                  (unsigned long)s.level, (unsigned long)s.slice, (unsigned long)s.format);
}

struct Row {
    MTLTextureType parent;
    NSUInteger cubes;
    MTLTextureType view;
    NSRange slices;
    // What the system device (Apple M5 Pro, macOS 27.2.1) answers. An invalid row is an
    // assertion there, so it is checked here only.
    bool valid;
    Shape want;
};

constexpr Shape face1{MTLTextureType2D, 64, 64, 1, 1, 1, 1, 0, MTLPixelFormatBGRA8Unorm};
constexpr Row table[] = {
    {MTLTextureTypeCube, 1, MTLTextureTypeCube, {0, 6}, true, {MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCube, 1, MTLTextureTypeCubeArray, {0, 6}, true, {MTLTextureTypeCubeArray, 64, 64, 1, 1, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCube, 1, MTLTextureType2DArray, {0, 6}, true, {MTLTextureType2DArray, 64, 64, 1, 6, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCube, 1, MTLTextureType2DArray, {2, 3}, true, {MTLTextureType2DArray, 64, 64, 1, 3, 1, 1, 2, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCube, 1, MTLTextureType2D, {0, 1}, true, face1},
    {MTLTextureTypeCube, 1, MTLTextureType2D, {5, 1}, true, {MTLTextureType2D, 64, 64, 1, 1, 1, 1, 5, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCube, {6, 6}, true, {MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 6, MTLPixelFormatBGRA8Unorm}},
    // Metal starts a cube view on any face; only its length counts cubes.
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCube, {3, 6}, true, {MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 3, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCubeArray, {6, 6}, true, {MTLTextureTypeCubeArray, 64, 64, 1, 1, 1, 1, 6, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCubeArray, {0, 12}, true, {MTLTextureTypeCubeArray, 64, 64, 1, 2, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureType2DArray, {0, 12}, true, {MTLTextureType2DArray, 64, 64, 1, 12, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureType2DArray, {7, 5}, true, {MTLTextureType2DArray, 64, 64, 1, 5, 1, 1, 7, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureTypeCubeArray, 2, MTLTextureType2D, {11, 1}, true, {MTLTextureType2D, 64, 64, 1, 1, 1, 1, 11, MTLPixelFormatBGRA8Unorm}},
    // "newSliceRange.length(5) must be a multiple of (6)"
    {MTLTextureTypeCube, 1, MTLTextureTypeCube, {0, 5}, false, {}},
    // "(newSliceRange.location + newSliceRange.length)(7) must be <= (6)"
    {MTLTextureTypeCube, 1, MTLTextureTypeCube, {1, 6}, false, {}},
    {MTLTextureTypeCube, 1, MTLTextureTypeCubeArray, {0, 12}, false, {}},
    // "newSliceRange.length(3) must be a multiple of (6)"
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCubeArray, {6, 3}, false, {}},
    {MTLTextureTypeCubeArray, 2, MTLTextureTypeCube, {9, 6}, false, {}},
    {MTLTextureTypeCube, 1, MTLTextureType2D, {0, 2}, false, {}},
    // "source texture textureType (MTLTextureTypeCube) not compatible with texture view textureType"
    {MTLTextureTypeCube, 1, MTLTextureType3D, {0, 1}, false, {}},
    {MTLTextureTypeCube, 1, MTLTextureType1D, {0, 1}, false, {}},
    {MTLTextureTypeCube, 1, MTLTextureType1DArray, {0, 1}, false, {}},
    // A one-layer 2D array holds no cube: "(6) must be <= (1)".
    {MTLTextureType2DArray, 1, MTLTextureTypeCube, {0, 6}, false, {}},
    {MTLTextureType2DArray, 1, MTLTextureTypeCubeArray, {0, 6}, false, {}},
    // 6. A 2D array parent's `cubes` is its layer count: six layers are a cube, twelve a cube array, from
    // any layer (W-136).
    {MTLTextureType2DArray, 6, MTLTextureTypeCube, {0, 6}, true, {MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 0, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureType2DArray, 14, MTLTextureTypeCube, {3, 6}, true, {MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 3, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureType2DArray, 14, MTLTextureTypeCubeArray, {1, 12}, true, {MTLTextureTypeCubeArray, 64, 64, 1, 2, 1, 1, 1, MTLPixelFormatBGRA8Unorm}},
    {MTLTextureType2DArray, 6, MTLTextureTypeCube, {0, 5}, false, {}},
    {MTLTextureType2DArray, 14, MTLTextureTypeCubeArray, {0, 9}, false, {}},
    {MTLTextureType2DArray, 6, MTLTextureTypeCube, {1, 6}, false, {}},
    {MTLTextureType2D, 1, MTLTextureTypeCube, {0, 6}, false, {}},
};

} // namespace dm99Fixture

static void dm99(id<MTLDevice> device, char** argv)
{
    using namespace dm99Fixture;
    constexpr MTLPixelFormat bgra = MTLPixelFormatBGRA8Unorm;
    id<MTLDevice> real = MTLCreateSystemDefaultDevice();
    __block NSUInteger compared = 0;

    // 1. Desk View's request: cube 128x128 BGRA8Unorm, 5 levels, managed; view cube level 1, six faces.
    {
        auto parent = cube(device, MTLTextureTypeCube, 1, bgra, MTLStorageModeManaged, false);
        require(parent != nil, "dm99 create Desk View's cubemap");
        require(parent.arrayLength == 1 && parent.mipmapLevelCount == 5 && parent.width == 128,
                "dm99 cubemap reports one cube and five levels");
        auto view = [parent newTextureViewWithPixelFormat:bgra textureType:MTLTextureTypeCube
                                                 levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 6)];
        require(view != nil, "dm99 Desk View's cube view of level 1 was refused");
        const Shape want{MTLTextureTypeCube, 64, 64, 1, 1, 1, 1, 0, bgra};
        char got[160], expected[160];
        describe(shape(view), got, sizeof(got));
        describe(want, expected, sizeof(expected));
        require(same(shape(view), want), ("dm99 cube view shape: got " + std::string(got) + " want " + expected).c_str());
        require(view.parentTexture == parent && view.rootResource == parent,
                "dm99 cube view keeps its parent and root");
        if (real) {
            auto theirs = cube(real, MTLTextureTypeCube, 1, bgra, MTLStorageModeManaged, false);
            auto answer = [theirs newTextureViewWithPixelFormat:bgra textureType:MTLTextureTypeCube
                                                       levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 6)];
            require(answer != nil && same(shape(view), shape(answer)),
                    "dm99 cube view does not match the system device");
            ++compared;
        }

        // 2. The view addresses the parent's own level 1 face bytes, both ways.
        std::vector<uint32_t> seeds(6);
        for (NSUInteger face = 0; face < 6; ++face) {
            seeds[face] = 0xff000000u | uint32_t(face + 1) << 16 | 0x5170u;
            [parent replaceRegion:MTLRegionMake2D(17, 9, 1, 1) mipmapLevel:1 slice:face withBytes:&seeds[face]
                      bytesPerRow:sizeof(uint32_t) bytesPerImage:sizeof(uint32_t)];
        }
        for (NSUInteger face = 0; face < 6; ++face) {
            uint32_t pixel = 0;
            [view getBytes:&pixel bytesPerRow:sizeof(pixel) bytesPerImage:sizeof(pixel)
                  fromRegion:MTLRegionMake2D(17, 9, 1, 1) mipmapLevel:0 slice:face];
            require(pixel == seeds[face], "dm99 cube view reads its face from parent level 1");
            const auto alias = [(id)view renderSurface:0 slice:face];
            const auto origin = [(id)parent renderSurface:1 slice:face];
            require(alias.memory.buffer == origin.memory.buffer && alias.memory.offset == origin.memory.offset &&
                    alias.row_pitch == origin.row_pitch && alias.layer_stride == origin.layer_stride,
                    "dm99 cube view face uses the parent's level 1 allocation, offset and pitch");
        }
        uint32_t written = 0xff405060u, read = 0;
        [view replaceRegion:MTLRegionMake2D(2, 3, 1, 1) mipmapLevel:0 slice:4 withBytes:&written
                bytesPerRow:sizeof(written) bytesPerImage:sizeof(written)];
        [parent getBytes:&read bytesPerRow:sizeof(read) bytesPerImage:sizeof(read)
              fromRegion:MTLRegionMake2D(2, 3, 1, 1) mipmapLevel:1 slice:4];
        require(read == written, "dm99 cube view write lands in parent level 1 face 4");
        [parent getBytes:&read bytesPerRow:sizeof(read) bytesPerImage:sizeof(read)
              fromRegion:MTLRegionMake2D(2, 3, 1, 1) mipmapLevel:1 slice:3];
        require(read != written, "dm99 cube view write leaves the neighbouring face alone");
        require(view.bufferOffset == [(id)parent renderSurface:1 slice:0].memory.offset &&
                view.bufferBytesPerRow == [(id)parent renderSurface:1 slice:0].row_pitch,
                "dm99 cube view reports its parent's offset and pitch");

        // The sampled descriptor keeps the cube class, level 1 and all six faces.
        const auto sampled = [(id)view sampledDescriptor];
        require(sampled.type == uint32_t(tex::TextureType::cube) + 1 && !sampled.view_type && sampled.base_mip == 1 &&
                sampled.mip_count == 1 && sampled.base_layer == 0 && sampled.layer_count == 6 &&
                sampled.width == 128 && sampled.height == 128 && sampled.levels == 5,
                "dm99 cube view samples the root cubemap at level 1, six faces");

        // 5. The cube view binds as a fragment texture; a single-face view is a colour attachment.
        id<MTLLibrary> graphics = library(device, argv[2]);
        auto face = [parent newTextureViewWithPixelFormat:bgra textureType:MTLTextureType2D
                                                  levels:NSMakeRange(1, 1) slices:NSMakeRange(5, 1)];
        require(face != nil && face.width == 64 && face.height == 64 && face.arrayLength == 1 &&
                face.parentRelativeSlice == 5, "dm99 single-face view of level 1");
        auto pipeline = renderPipeline(device, graphics, bgra, false, false, false);
        auto commands = [[device newCommandQueue] commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = face;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, commands.error.localizedDescription.UTF8String ?: "dm99 begin a pass on a cube face view");
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:view atIndex:0];
        [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                          offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
        require(commands.status == MTLCommandBufferStatusCompleted && commands.error == nil,
                commands.error.localizedDescription.UTF8String ?: "dm99 draw sampling a cube view into a face view");
        const auto faceSampled = [(id)face sampledDescriptor];
        require(faceSampled.type == uint32_t(tex::TextureType::cube) + 1 &&
                faceSampled.view_type == uint32_t(tex::TextureType::d2_array) + 1 && faceSampled.base_layer == 5 &&
                faceSampled.layer_count == 1 && faceSampled.base_mip == 1,
                "dm99 a face view samples with (u, v, layer): the array class at its own face");
    }

    // The format-only view of a cube keeps all levels and faces.
    {
        auto parent = cube(device, MTLTextureTypeCube, 1, bgra, MTLStorageModeShared, false);
        auto view = [parent newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        const Shape want{MTLTextureTypeCube, 128, 128, 1, 1, 5, 0, 0, MTLPixelFormatRGBA8Unorm};
        char got[160], expected[160];
        describe(shape(view), got, sizeof(got));
        describe(want, expected, sizeof(expected));
        require(view != nil && same(shape(view), want),
                ("dm99 format-only cube view: got " + std::string(got) + " want " + expected).c_str());
        if (real) {
            auto theirs = cube(real, MTLTextureTypeCube, 1, bgra, MTLStorageModeShared, false);
            auto answer = [theirs newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            require(answer != nil && same(shape(view), shape(answer)),
                    "dm99 format-only cube view does not match the system device");
            ++compared;
        }
    }

    // 3 + 4. The view table.
    for (const auto& row : table) {
        auto parent = cube(device, row.parent, row.cubes, bgra, MTLStorageModeShared, false);
        require(parent != nil, "dm99 create a table parent");
        auto view = [parent newTextureViewWithPixelFormat:bgra textureType:row.view levels:NSMakeRange(1, 1)
                                                 slices:row.slices];
        char request[96];
        std::snprintf(request, sizeof(request), "dm99 type %lu(%lu cubes) -> type %lu slices %lu+%lu",
                      (unsigned long)row.parent, (unsigned long)row.cubes, (unsigned long)row.view,
                      (unsigned long)row.slices.location, (unsigned long)row.slices.length);
        if (!row.valid) {
            require(view == nil, request);
            continue;
        }
        char got[160], expected[160];
        describe(shape(view), got, sizeof(got));
        describe(row.want, expected, sizeof(expected));
        require(view != nil, (std::string(request) + " was refused").c_str());
        require(same(shape(view), row.want), (std::string(request) + ": got " + got + " want " + expected).c_str());
        if (!real)
            continue;
        auto theirs = cube(real, row.parent, row.cubes, bgra, MTLStorageModeShared, false);
        auto answer = [theirs newTextureViewWithPixelFormat:bgra textureType:row.view levels:NSMakeRange(1, 1)
                                                     slices:row.slices];
        char theirsText[160];
        describe(shape(answer), theirsText, sizeof(theirsText));
        require(answer != nil && same(shape(view), shape(answer)),
                (std::string(request) + ": got " + got + " system device " + theirsText).c_str());
        ++compared;
    }
    // 6. A 2D array's cube view samples the cube class at its own layers and level.
    {
        auto parent = cube(device, MTLTextureType2DArray, 14, bgra, MTLStorageModeShared, false);
        auto view = [parent newTextureViewWithPixelFormat:bgra textureType:MTLTextureTypeCube
                                                 levels:NSMakeRange(1, 1) slices:NSMakeRange(3, 6)];
        require(view != nil, "dm99 a cube view of a 2D array's layers 3..8 was refused");
        const auto sampled = [(id)view sampledDescriptor];
        require(sampled.type == uint32_t(tex::TextureType::d2_array) + 1 &&
                sampled.view_type == uint32_t(tex::TextureType::cube) + 1 && sampled.base_mip == 1 &&
                sampled.mip_count == 1 && sampled.base_layer == 3 && sampled.layer_count == 6,
                "dm99 a 2D array's cube view samples as a cube at layers 3..8, level 1");
    }
    printf("dm99 cubemap views passed (%lu shapes compared with the system device)\n",
           (unsigned long)compared);
}
