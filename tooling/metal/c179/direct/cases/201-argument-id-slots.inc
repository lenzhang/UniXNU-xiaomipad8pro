/* SPDX-License-Identifier: MIT */
// dm-201: an argument buffer outlives the objects its IDs name. An ID carries the table row the shader reads
// (HandleTable.hpp), so the row of a texture that is gone goes to the next object, and the old ID, still in the
// buffer or copied there by the GPU, must read the neutral image, not the new texture. Zero and an ID nobody was
// given read it too. The table grows with the live IDs, and every live ID keeps finding its own texture.
// No ID takes a slot that is a multiple of 64 (row zero would make its table longer than 64 rows), and a
// sampler's slot does not depend on the textures alive: its table is in every draw that uses samplers.

static void dm201(id<MTLDevice> device, char**)
{
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"msl(
        #include <metal_stdlib>
        using namespace metal;
        struct Images { array<texture2d<uint>, 48> t [[id(0)]]; };
        kernel void readImages(constant Images& a [[buffer(0)]], device uint* out [[buffer(1)]],
                               uint i [[thread_position_in_grid]]) {
            out[i] = a.t[i].read(uint2(0)).x;
        }
    )msl" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm201 compile the kernel");
    auto pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"readImages"] error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm201 create the pipeline");
    constexpr size_t count = 48;
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                    width:8 height:8 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    const auto texture = [&](uint32_t value) {
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        require(result != nil, "dm201 texture");
        std::array<uint32_t, 64> texels;
        texels.fill(value);
        [result replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:texels.data() bytesPerRow:32];
        return result;
    };
    auto queue = [device newCommandQueue];
    auto data = [device newBufferWithLength:count * 8 options:MTLResourceStorageModeShared];
    auto source = [device newBufferWithLength:count * 8 options:MTLResourceStorageModeShared];
    auto output = [device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared];
    require(queue && data && source && output, "dm201 buffers");
    auto* ids = static_cast<uint64_t*>(source.contents);
    auto* read = static_cast<uint32_t*>(output.contents);

    // The shader's lookup over the memory the dispatch bound: one row, and its element if the ID is its own.
    static size_t rowCount;
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(+[](const detail::MockDispatch& d) {
        const auto rows = d.lookups[0];
        rowCount = rows.size() / 4;
        require(rowCount && !(rowCount & (rowCount - 1)), "dm201 the table has a power of two of rows");
        size_t elements = 1;
        for (size_t i = 0; i < rowCount; ++i)
            elements += rows[4 * i + 2] != 0;
        // An element has one descriptor per image class the shader names; the texture's own is the 8x8 one.
        const size_t stride = d.images.size() / elements;
        for (size_t i = 0; i < count; ++i) {
            uint64_t id;
            std::memcpy(&id, d.arguments[0].bytes.data() + 8 * i, sizeof(id));
            const auto row = rows.subspan(4 * (uint32_t(id) & (rowCount - 1)), 4);
            const uint32_t element = (row[0] | uint64_t(row[1]) << 32) == id ? row[2] : 0;
            uint32_t texel = 0;
            if (element) {
                const auto image = std::ranges::find_if(d.images, [&](const auto& one) {
                    return one.slot / stride == element && one.width == 8;
                });
                require(image != d.images.end(), "dm201 the element is a resident image");
                std::memcpy(&texel, image->bytes.data(), 4);
            }
            std::memcpy(d.arguments[1].bytes.data() + 4 * i, &texel, 4);
        }
    });
    auto* resident = [NSMutableArray<id<MTLTexture>> array];
    const auto run = [&] {
        auto commands = [queue commandBuffer];
        // The IDs reach the argument buffer on the GPU: nothing on the CPU can fix them up.
        auto blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:source sourceOffset:0 toBuffer:data destinationOffset:0 size:count * 8];
        [blit endEncoding];
        auto compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:pipeline];
        [compute setBuffer:data offset:0 atIndex:0];
        [compute setBuffer:output offset:0 atIndex:1];
        for (id<MTLTexture> one in resident)
            [compute useResource:one usage:MTLResourceUsageRead];
        [compute dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [compute endEncoding];
        finish(commands);
    };

    uint64_t stale = 0;
    @autoreleasepool {
        id<MTLTexture> gone = texture(0x11);
        id<MTLTexture> kept = texture(0x22);
        stale = ids[0] = gone.gpuResourceID._impl;
        ids[1] = kept.gpuResourceID._impl;
        ids[2] = 0;
        ids[3] = 0x7000000000000001ull;
        [resident addObject:gone];
        [resident addObject:kept];
        run();
        require(read[0] == 0x11 && read[1] == 0x22 && !read[2] && !read[3], "dm201 live, zero and unknown IDs");
        [resident removeObject:gone];
    }
    // Command buffers and their encoders let go of the texture.
    id<MTLTexture> next = nil;
    for (unsigned i = 0; i < 100 && !next; ++i) {
        @autoreleasepool {
            id<MTLTexture> one = texture(0x33);
            if (uint32_t(one.gpuResourceID._impl) == uint32_t(stale))
                next = one;
        }
        if (!next)
            usleep(10000);
    }
    require(next && next.gpuResourceID._impl != stale, "dm201 the next texture takes the row, not the ID");
    ids[2] = next.gpuResourceID._impl;
    [resident addObject:next];
    run();
    require(!read[0] && read[1] == 0x22 && read[2] == 0x33, "dm201 an ID that outlives its texture reads zero");

    const size_t before = rowCount;
    for (size_t i = 4; i < count; ++i) {
        [resident addObject:texture(uint32_t(0x100 + i))];
        ids[i] = resident.lastObject.gpuResourceID._impl;
    }
    run();
    callback(nullptr);
    require(rowCount > before && rowCount >= count, "dm201 the table grows");
    require(!read[0] && read[1] == 0x22 && read[2] == 0x33 && !read[3], "dm201 the first IDs over the grown table");
    for (size_t i = 4; i < count; ++i)
        require(read[i] == 0x100 + i, "dm201 every live ID reads its own texture");
    auto* many = [NSMutableArray<id<MTLTexture>> array];
    uint32_t highest = 0;
    for (size_t i = 0; i < 160; ++i) {
        [many addObject:texture(1)];
        const auto slot = uint32_t(many.lastObject.gpuResourceID._impl);
        require(slot % 64, "dm201 no texture has a slot that is a multiple of 64");
        highest = std::max(highest, slot);
    }
    auto* state = [MTLSamplerDescriptor new];
    state.supportArgumentBuffers = YES;
    const auto sampler = [device newSamplerStateWithDescriptor:state].gpuResourceID._impl;
    require(highest > 160 && uint32_t(sampler) && uint32_t(sampler) < 32, "dm201 samplers have slots of their own");
    printf("dm-201: rows %zu then %zu; stale 0x%llx, its row's next 0x%llx\n", before, rowCount,
           (unsigned long long)stale, (unsigned long long)next.gpuResourceID._impl);
}
