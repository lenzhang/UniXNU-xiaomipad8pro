/* SPDX-License-Identifier: MIT */
// dm-253: sparse resources (DirectSparse.inc, DirectSparseEncoder.inc). The mock runs neither shaders nor the 2D engine, so what a
// texel of a tile without memory reads needs a tablet. What it has is the kernel's page table of each sparse object: which pages
// have memory after each mapping, in what order the work of a command buffer changes them, and which memory it is.
// Before: the device had no sparse resources.

namespace dm253Fixture {

constexpr uint64_t page = 4096;
constexpr NSUInteger tile16 = 16384, tile64 = 65536;

uint64_t addressOf(id object) { return [[object valueForKey:@"gpuAddress"] unsignedLongLongValue]; }

NSInteger tierOf(id<MTLTexture> texture) { return [[(id)texture valueForKey:@"sparseTextureTier"] integerValue]; }

std::vector<uint64_t> pagesOf(id resource)
{
    static const auto ask = symbol<decltype(&piano_phase3_host_sparse_pages)>("piano_phase3_host_sparse_pages");
    std::vector<uint64_t> pages(ask(addressOf(resource), nullptr, 0));
    ask(addressOf(resource), pages.data(), pages.size());
    return pages;
}
size_t mapped(id resource)
{
    const auto pages = pagesOf(resource);
    return pages.size() - size_t(std::ranges::count(pages, 0));
}
// The tiles of `heap` that the resource has, each with all of its pages.
std::set<uint64_t> tilesOf(id resource, id<MTLHeap> heap, NSUInteger bytes)
{
    std::map<uint64_t, std::set<uint64_t>> tiles;
    for (const uint64_t memory : pagesOf(resource)) {
        if (!memory)
            continue;
        const uint64_t at = memory - addressOf(heap);
        require(memory >= addressOf(heap) && at < heap.size, "dm253 a page has memory of its heap");
        require(tiles[at / bytes].insert(at % bytes / page).second, "dm253 two pages of a resource have the same memory");
    }
    std::set<uint64_t> result;
    for (const auto& [tile, pages] : tiles) {
        require(pages.size() == bytes / page, "dm253 a tile gives all its pages");
        result.insert(tile);
    }
    return result;
}

// The words the GPU has in the one tile of a 16 KiB sparse texture, in the order of its memory.
void tileWords(id<MTLTexture> texture, std::vector<uint32_t>& words, bool write)
{
    static const auto move = symbol<decltype(&piano_phase3_host_gpu_bytes)>("piano_phase3_host_gpu_bytes");
    const auto pages = pagesOf(texture);
    for (size_t i = 0; i < pages.size(); ++i)
        if (pages[i])
            require(move(addressOf(texture) + i * page, words.data() + pages[i] % tile16 / 4, page, write), "dm253 the memory of a tile");
}

id<MTLHeap> sparseHeap(id<MTLDevice> device, NSUInteger tiles, MTLSparsePageSize size = MTLSparsePageSize16)
{
    auto* descriptor = [MTLHeapDescriptor new];
    descriptor.type = MTLHeapTypeSparse;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.sparsePageSize = size;
    descriptor.size = tiles * [device sparseTileSizeInBytesForSparsePageSize:size];
    auto heap = [device newHeapWithDescriptor:descriptor];
    require(heap != nil && heap.type == MTLHeapTypeSparse && heap.size == descriptor.size && !heap.usedSize, "dm253 a sparse heap");
    return heap;
}

MTLTextureDescriptor* inTiles(id<MTLDevice> device, NSUInteger across, NSUInteger down, NSUInteger levels = 1,
                              MTLPixelFormat format = MTLPixelFormatR32Uint, MTLSparsePageSize size = MTLSparsePageSize16)
{
    const MTLSize tile = [device sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:format sampleCount:1 sparsePageSize:size];
    require(tile.width && tile.height && tile.depth == 1, "dm253 the size of a tile");
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:across * tile.width height:down * tile.height
                                                                      mipmapped:NO];
    descriptor.mipmapLevelCount = std::min<NSUInteger>(levels, NSUInteger(std::bit_width(std::max(descriptor.width, descriptor.height))));
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return descriptor;
}

id<MTLTexture> sparse(id<MTLHeap> heap, MTLTextureDescriptor* descriptor)
{
    auto texture = [heap newTextureWithDescriptor:descriptor];
    require(texture != nil && texture.isSparse && texture.heap == heap && !texture.allocatedSize && !mapped(texture),
            "dm253 a sparse texture starts without memory");
    return texture;
}

template <class Fn> void change(id<MTLCommandBuffer> commands, Fn&& with)
{
    auto encoder = [commands resourceStateCommandEncoder];
    require(encoder != nil, "dm253 a resource state encoder");
    with(encoder);
    [encoder endEncoding];
}

} // namespace dm253Fixture

static void dm253(id<MTLDevice> device, char**)
{
    using namespace dm253Fixture;
    const auto map = MTLSparseTextureMappingModeMap, unmap = MTLSparseTextureMappingModeUnmap;
    const auto one = [](NSUInteger x, NSUInteger y, NSUInteger width = 1, NSUInteger height = 1) { return MTLRegionMake2D(x, y, width, height); };
    auto queue = [device newCommandQueue];
    const auto submit = [&](auto&& with) {
        auto commands = [queue commandBuffer];
        change(commands, with);
        finish(commands);
    };
    const auto quiet = [failed = dm221Fixture::failures()] { return dm221Fixture::failures() == failed; };

    // --- Sizes.
    for (const char* has : {"supportsSparseTextures", "supportsSparseHeaps", "supportsSparseDepthAttachments", "supportsPlacementSparse"})
        require([[(id)device valueForKey:@(has)] boolValue], has);
    require(device.sparseTileSizeInBytes == tile16, "dm253 the tile of a device");
    const std::pair<MTLSparsePageSize, NSUInteger> sizes[] =
        {{MTLSparsePageSize16, 16384}, {MTLSparsePageSize64, 65536}, {MTLSparsePageSize256, 262144}};
    const std::pair<MTLPixelFormat, NSUInteger> formats[] = {
        {MTLPixelFormatR8Unorm, 1}, {MTLPixelFormatRG8Unorm, 2}, {MTLPixelFormatRGBA8Unorm, 4}, {MTLPixelFormatRGBA16Float, 8},
        {MTLPixelFormatRGBA32Float, 16}, {MTLPixelFormatDepth32Float, 4}};
    for (const auto& [size, bytes] : sizes) {
        require([device sparseTileSizeInBytesForSparsePageSize:size] == bytes, "dm253 the bytes of a tile");
        for (const auto& [format, texel] : formats)
            for (NSUInteger samples : {1, 4}) {
                const MTLSize tile = [device sparseTileSizeWithTextureType:samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D
                                                               pixelFormat:format sampleCount:samples sparsePageSize:size];
                require(tile.width * tile.height * tile.depth * texel * samples == bytes, "dm253 the texels of a tile fill it");
            }
    }
    {
        const MTLSize tile = MTLSizeMake(64, 32, 1);
        const MTLRegion pixels = MTLRegionMake2D(60, 32, 70, 33);
        MTLRegion outward, inward, back;
        [device convertSparsePixelRegions:&pixels toTileRegions:&outward withTileSize:tile
                            alignmentMode:MTLSparseTextureRegionAlignmentModeOutward numRegions:1];
        [device convertSparsePixelRegions:&pixels toTileRegions:&inward withTileSize:tile
                            alignmentMode:MTLSparseTextureRegionAlignmentModeInward numRegions:1];
        [device convertSparseTileRegions:&outward toPixelRegions:&back withTileSize:tile numRegions:1];
        const auto is = [](const MTLRegion& a, const MTLRegion& b) { return !std::memcmp(&a, &b, sizeof(a)); };
        require(is(outward, one(0, 1, 3, 2)) && is(inward, one(1, 1, 1, 1)) && is(back, one(0, 32, 192, 64)), "dm253 regions of tiles");
    }

    // --- Mapped and unmapped, one by one; a mapping again keeps the memory, and a texture that goes away gives it back.
    auto heap = sparseHeap(device, 16);
    @autoreleasepool {
        auto image = sparse(heap, inTiles(device, 5, 4));
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:one(1, 1, 3, 2) mipLevel:0 slice:0];
        });
        const auto before = pagesOf(image);
        require(heap.usedSize == 6 * tile16 && image.allocatedSize == 6 * tile16 && tilesOf(image, heap, tile16).size() == 6 &&
                [heap maxAvailableSizeWithAlignment:4096] == 10 * tile16, "dm253 six tiles have memory");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:one(1, 1, 3, 2) mipLevel:0 slice:0];
        });
        require(pagesOf(image) == before, "dm253 a tile that has memory keeps it");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:unmap region:one(2, 0, 1, 4) mipLevel:0 slice:0];
        });
        const auto after = pagesOf(image);
        size_t kept = 0;
        for (size_t i = 0; i < after.size(); ++i) {
            require(!after[i] || after[i] == before[i], "dm253 the other tiles keep their memory");
            kept += after[i] != 0;
        }
        require(kept == 4 * tile16 / page && heap.usedSize == 4 * tile16, "dm253 four tiles are left");
        const MTLRegion corners[] = {one(0, 0), one(4, 3)};
        const NSUInteger zeros[2] = {};
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMappings:image mode:map regions:corners mipLevels:zeros slices:zeros numRegions:2];
        });
        require(heap.usedSize == 6 * tile16 && tilesOf(image, heap, tile16).size() == 6, "dm253 two corners");
    }
    require(!heap.usedSize, "dm253 the tiles of a texture that went away are free");

    // --- The levels of the tail get their memory together; a view names its own levels and slices.
    @autoreleasepool {
        auto image = sparse(heap, inTiles(device, 3, 2, 16));
        const NSUInteger tail = image.firstMipmapInTail, last = image.mipmapLevelCount - 1;
        require(tierOf(image) == 1 && tail && tail < last && image.tailSizeInBytes &&
                image.tailSizeInBytes % tile16 == 0, "dm253 a tail");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:one(0, 0) mipLevel:last slice:0];
        });
        require(heap.usedSize == image.tailSizeInBytes, "dm253 one level of the tail brings them all");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:unmap region:one(0, 0) mipLevel:tail slice:0];
        });
        require(!heap.usedSize && !mapped(image), "dm253 and takes them all away");

        auto* layers = inTiles(device, 2, 2);
        layers.textureType = MTLTextureType2DArray;
        layers.arrayLength = 3;
        auto whole = sparse(heap, layers);
        auto second = [whole newTextureViewWithPixelFormat:layers.pixelFormat textureType:MTLTextureType2DArray
                                                    levels:NSMakeRange(0, 1) slices:NSMakeRange(1, 2)];
        require(second.isSparse, "dm253 a view of a sparse texture is one");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:second mode:map region:one(1, 0) mipLevel:0 slice:1];
        });
        const auto pages = pagesOf(whole);
        const auto first = size_t(std::ranges::find_if(pages, [](uint64_t at) { return at != 0; }) - pages.begin());
        require(heap.usedSize == tile16 && first >= pages.size() / 3 * 2, "dm253 the tile is in the view's own slice");
    }

    // --- The arguments of an indirect mapping are what the GPU wrote before it in the same command buffer.
    @autoreleasepool {
        auto image = sparse(heap, inTiles(device, 4, 2));
        struct { uint32_t pad[4], count; MTLMapIndirectArguments at[3]; } words{{}, 2, {{1, 0, 0, 1, 1, 1, 0, 0}, {3, 1, 0, 1, 1, 1, 0, 0}, {0, 0, 0, 4, 2, 1, 0, 0}}};
        auto source = [device newBufferWithBytes:&words length:sizeof(words) options:MTLResourceStorageModeShared];
        auto arguments = [device newBufferWithLength:sizeof(words) options:MTLResourceStorageModePrivate];
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:source sourceOffset:0 toBuffer:arguments destinationOffset:0 size:sizeof(words)];
        [blit endEncoding];
        change(commands, [&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map indirectBuffer:arguments indirectBufferOffset:offsetof(decltype(words), count)];
        });
        finish(commands);
        require(tilesOf(image, heap, tile16).size() == 2 && heap.usedSize == 2 * tile16, "dm253 two tiles by the GPU's arguments");
    }

    // --- Moved: even and odd tile columns keep the same byte order.
    @autoreleasepool {
        const auto check = [&](NSUInteger by) {
            auto descriptor = inTiles(device, 4, 1);
            auto from = sparse(heap, descriptor), to = sparse(heap, descriptor);
            submit([&](id<MTLResourceStateCommandEncoder> encoder) {
                [encoder updateTextureMapping:from mode:map region:one(0, 0) mipLevel:0 slice:0];
            });
            const auto tiles = tilesOf(from, heap, tile16);
            require(tiles.size() == 1, "dm253 one tile to move");
            std::vector<uint32_t> words(tile16 / 4);
            for (uint32_t i = 0; i < words.size(); ++i)
                words[i] = i + 1;
            tileWords(from, words, true);
            submit([&](id<MTLResourceStateCommandEncoder> encoder) {
                [encoder moveTextureMappingsFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                             sourceSize:MTLSizeMake(1, 1, 1) toTexture:to destinationSlice:0 destinationLevel:0
                                      destinationOrigin:MTLOriginMake(by, 0, 0)];
            });
            require(!mapped(from) && tilesOf(to, heap, tile16) == tiles && heap.usedSize == tile16, "dm253 a tile's memory moved");
            std::vector<uint32_t> now(words.size());
            tileWords(to, now, false);
            require(now == words, "dm253 a tile keeps its texels at its new place");
        };
        check(2);
        check(1);

        auto from = sparse(heap, inTiles(device, 4, 1)), to = sparse(heap, inTiles(device, 4, 1));
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:from mode:map region:one(0, 0, 3, 1) mipLevel:0 slice:0];
            [encoder updateTextureMapping:to mode:map region:one(1, 0) mipLevel:0 slice:0];
        });
        const auto had = tilesOf(to, heap, tile16);
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder moveTextureMappingsFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                         sourceSize:MTLSizeMake(3, 1, 1) toTexture:to destinationSlice:0 destinationLevel:0
                                  destinationOrigin:MTLOriginMake(0, 0, 0)];
        });
        require(tilesOf(from, heap, tile16).size() == 1 && tilesOf(to, heap, tile16).size() == 3 && heap.usedSize == 4 * tile16 &&
                std::ranges::includes(tilesOf(to, heap, tile16), had), "dm253 a tile with memory keeps its own");
    }

    // --- Kinds: arrays, cubes, volumes, small and large texels, larger pages.
    struct Kind { MTLTextureType type; MTLPixelFormat format; NSUInteger images; MTLSparsePageSize page; };
    const Kind kinds[] = {
        {MTLTextureType2DArray, MTLPixelFormatR32Uint, 5, MTLSparsePageSize16}, {MTLTextureTypeCube, MTLPixelFormatRG32Uint, 6, MTLSparsePageSize16},
        {MTLTextureType3D, MTLPixelFormatR32Uint, 5, MTLSparsePageSize16}, {MTLTextureType2DArray, MTLPixelFormatR8Uint, 2, MTLSparsePageSize64},
        {MTLTextureType2DArray, MTLPixelFormatRGBA32Uint, 2, MTLSparsePageSize64},
        {MTLTextureType2DArray, MTLPixelFormatRG16Uint, 2, MTLSparsePageSize256},
        {MTLTextureType2D, MTLPixelFormatBC7_RGBAUnorm, 1, MTLSparsePageSize16}, {MTLTextureType2D, MTLPixelFormatASTC_4x4_LDR, 1, MTLSparsePageSize16}};
    for (const Kind& kind : kinds) @autoreleasepool {
        const MTLSize tile = [device sparseTileSizeWithTextureType:kind.type pixelFormat:kind.format sampleCount:1 sparsePageSize:kind.page];
        const NSUInteger bytes = [device sparseTileSizeInBytesForSparsePageSize:kind.page];
        const bool volume = kind.type == MTLTextureType3D;
        auto* descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = kind.type;
        descriptor.pixelFormat = kind.format;
        descriptor.width = tile.width * 2;
        descriptor.height = kind.type == MTLTextureTypeCube ? descriptor.width : tile.height * 2;
        descriptor.depth = volume ? kind.images : 1;
        descriptor.arrayLength = kind.type == MTLTextureType2DArray ? kind.images : 1;
        descriptor.usage = MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        auto own = sparseHeap(device, 4, kind.page);
        auto image = sparse(own, descriptor);
        MTLRegion region = one(1, 1);
        region.origin.z = volume ? kind.images - 2 : 0;
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:region mipLevel:0 slice:volume || kind.images < 2 ? 0 : kind.images - 2];
        });
        require(tilesOf(image, own, bytes).size() == 1 && own.usedSize == bytes, "dm253 a tile of each kind");
    }

    // --- Drawn: a pass with sparse colour, depth and samples reaches the GPU, with no compression and every tile drawn to its own address.
    @autoreleasepool {
        auto own = sparseHeap(device, 64);
        auto* color = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:256 height:256 mipmapped:NO];
        color.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        color.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *depth = [color copy], *many = [color copy];
        depth.pixelFormat = MTLPixelFormatDepth32Float;
        many.textureType = MTLTextureType2DMultisample;
        many.sampleCount = 4;
        auto colors = sparse(own, color), depths = sparse(own, depth), samples = sparse(own, many);
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:colors mode:map region:one(1, 0, 1, 2) mipLevel:0 slice:0];
            [encoder updateTextureMapping:depths mode:map region:one(0, 1, 2, 1) mipLevel:0 slice:0];
            [encoder updateTextureMapping:samples mode:map region:one(1, 1, 2, 1) mipLevel:0 slice:0];
        });
        NSError* error = nil;
        auto shaders = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 v(uint i [[vertex_id]]) { return float4(float(i % 2) * 4 - 1, float(i / 2) * 4 - 1, 0.25, 1); }\n"
            "fragment float4 f() { return float4(1, 0, 1, 1); }\n" options:nil error:&error];
        require(shaders != nil, error.localizedDescription.UTF8String ?: "dm253 shaders");
        const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
        const auto draws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
        for (const bool multisampled : {false, true}) {
            auto* pipeline = [MTLRenderPipelineDescriptor new];
            pipeline.vertexFunction = [shaders newFunctionWithName:@"v"];
            pipeline.fragmentFunction = [shaders newFunctionWithName:@"f"];
            pipeline.colorAttachments[0].pixelFormat = color.pixelFormat;
            pipeline.depthAttachmentPixelFormat = multisampled ? MTLPixelFormatInvalid : depth.pixelFormat;
            pipeline.rasterSampleCount = multisampled ? 4 : 1;
            auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
            require(state != nil, error.localizedDescription.UTF8String ?: "dm253 a pipeline");
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = multisampled ? samples : colors;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            if (!multisampled) {
                pass.depthAttachment.texture = depths;
                pass.depthAttachment.loadAction = MTLLoadActionClear;
                pass.depthAttachment.storeAction = MTLStoreActionStore;
            }
            record(true);
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
            finish(commands);
            std::vector<DirectHostKernelDraw> seen(draws(nullptr, 0));
            draws(seen.data(), seen.size());
            record(false);
            require(!seen.empty() && std::ranges::all_of(seen, [&](const auto& draw) {
                        return draw.target == addressOf(pass.colorAttachments[0].texture);
                    }), "dm253 the draws of a pass go to the addresses of the sparse texture");
        }
    }

    // --- Shaders that ask whether a texel has memory, of a kernel and of a fragment function. Their instructions: ir3-residency.
    {
        NSError* error = nil;
        auto shaders = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void ask(texture2d<float> sampled [[texture(0)]], texture2d<float, access::read_write> stored [[texture(1)]],\n"
            "                device uint* out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {\n"
            "    constexpr sampler linear(filter::linear);\n"
            "    out[at.x] = sampled.sparse_read(at).resident() + stored.sparse_read(at).resident() +\n"
            "                sampled.sparse_sample(linear, float2(at) / 64).resident() + sampled.sparse_gather(linear, float2(at) / 64).resident();\n"
            "}\n"
            "vertex float4 v(uint i [[vertex_id]]) { return float4(float(i % 2) * 4 - 1, float(i / 2) * 4 - 1, 0, 1); }\n"
            "fragment float4 f(float4 at [[position]], texture2d<float> image [[texture(0)]], sampler s [[sampler(0)]]) {\n"
            "    const auto texel = image.sparse_sample(s, at.xy / 256);\n"
            "    return texel.resident() ? texel.value() : image.sample(s, at.xy / 256, level(4));\n"
            "}\n" options:nil error:&error];
        require(shaders != nil, error.localizedDescription.UTF8String ?: "dm253 shaders that ask");
        require([device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"ask"] error:&error] != nil,
                error.localizedDescription.UTF8String ?: "dm253 a kernel that asks");
        auto* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [shaders newFunctionWithName:@"v"];
        pipeline.fragmentFunction = [shaders newFunctionWithName:@"f"];
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        require([device newRenderPipelineStateWithDescriptor:pipeline error:&error] != nil,
                error.localizedDescription.UTF8String ?: "dm253 a fragment function that asks");
    }

    // --- A sparse buffer: copies and fills reach the memory that is there, by way of the GPU, which alone has a view.
    if (@available(macOS 26.0, *)) @autoreleasepool {
        auto* descriptor = [MTLHeapDescriptor new];
        descriptor.type = MTLHeapTypePlacement;
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.maxCompatiblePlacementSparsePageSize = MTLSparsePageSize64;
        descriptor.size = 16 * tile64;
        auto memory = [device newHeapWithDescriptor:descriptor];
        require(memory != nil, "dm253 a placement heap");
        const auto sparseBuffer = [&] {
            auto made = [device newBufferWithLength:4 * tile64 options:MTLResourceStorageModePrivate placementSparsePageSize:MTLSparsePageSize64];
            require(made != nil && made.sparseBufferTier == MTLBufferSparseTier1 && !made.contents && !made.allocatedSize && !mapped(made),
                    "dm253 a sparse buffer");
            return made;
        };
        auto first = sparseBuffer(), second = sparseBuffer();
        auto queue4 = [device newMTL4CommandQueue];
        auto event = [device newSharedEvent];
        uint64_t turn = 0;
        const auto settle = [&] {
            [queue4 signalEvent:event value:++turn];
            require([event waitUntilSignaledValue:turn timeoutMS:20000], "dm253 the queue's mappings end");
        };
        // Where each tile of a buffer has its memory: the heap's tile, or -1.
        const auto places = [&](id<MTLBuffer> buffer) {
            const auto pages = pagesOf(buffer);
            std::vector<int> result;
            for (size_t i = 0; i < pages.size(); i += tile64 / page) {
                result.push_back(pages[i] ? int((pages[i] - addressOf(memory)) / tile64) : -1);
                for (size_t k = 0; k < tile64 / page; ++k)
                    require(pages[i + k] == (pages[i] ? pages[i] + k * page : 0), "dm253 the pages of a buffer's tile");
            }
            return result;
        };
        using Places = std::vector<int>;
        const MTL4UpdateSparseBufferMappingOperation some[] = {{map, NSMakeRange(0, 2), 3}, {map, NSMakeRange(3, 1), 0}};
        [queue4 updateBufferMappings:first heap:memory operations:some count:2];
        const MTL4CopySparseBufferMappingOperation copy = {NSMakeRange(0, 3), 1};
        [queue4 copyBufferMappingsFromBuffer:first toBuffer:second operations:&copy count:1];
        settle();
        require(places(first) == Places({3, 4, -1, 0}) && places(second) == Places({-1, 3, 4, -1}) && first.allocatedSize == 3 * tile64,
                "dm253 a buffer's tiles where the program put them, and at a second address");
        const MTL4UpdateSparseBufferMappingOperation less[] = {{unmap, NSMakeRange(1, 3), 0}, {map, NSMakeRange(0, 1), 4}};
        [queue4 updateBufferMappings:first heap:memory operations:less count:2];
        settle();
        require(places(first) == Places({4, -1, -1, -1}) && places(second) == Places({-1, 3, 4, -1}), "dm253 the copy keeps its memory");

        // Within the first tile, which has memory.
        std::vector<uint32_t> words(1024);
        for (uint32_t i = 0; i < words.size(); ++i)
            words[i] = i + 7;
        auto source = [device newBufferWithBytes:words.data() length:4096 options:MTLResourceStorageModeShared];
        auto seen = [device newBufferWithLength:8192 options:MTLResourceStorageModeShared];
        auto commands = [queue commandBuffer];
        auto blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:source sourceOffset:0 toBuffer:first destinationOffset:4096 size:4096];
        [blit fillBuffer:first range:NSMakeRange(8193, 1023) value:0x5a];
        [blit copyFromBuffer:first sourceOffset:4096 toBuffer:seen destinationOffset:0 size:8192];
        [blit endEncoding];
        finish(commands);
        const auto* bytes = static_cast<const uint8_t*>(seen.contents);
        require(!std::memcmp(bytes, words.data(), 4096) && !bytes[4096] &&
                std::all_of(bytes + 4097, bytes + 5120, [](uint8_t byte) { return byte == 0x5a; }) && !bytes[5120],
                "dm253 what is copied and filled is there");

        // A placement copy from an even to an odd tile column must alias all
        // four pages. R32 pages are 64 by 16, and an odd page column would
        // reverse the 1 KiB halves inside each 2 KiB of the alias.
        auto* pair = inTiles(device, 2, 1);
        pair.placementSparsePageSize = MTLSparsePageSize16;
        auto aliases = [device newTextureWithDescriptor:pair];
        require(aliases && (pair.width / 2) % (2 * 64) == 0, "dm253 same swizzle in adjacent R32 tiles");
        const MTL4UpdateSparseTextureMappingOperation left = {map, one(0, 0), 0, 0, 0};
        [queue4 updateTextureMappings:aliases heap:memory operations:&left count:1];
        settle();
        const auto original = pagesOf(aliases);
        const MTL4CopySparseTextureMappingOperation right = {one(0, 0), 0, 0, MTLOriginMake(1, 0, 0), 0, 0};
        [queue4 copyTextureMappingsFromTexture:aliases toTexture:aliases operations:&right count:1];
        settle();
        const auto both = pagesOf(aliases);
        require(mapped(aliases) == 8, "dm253 adjacent aliases");
        for (size_t i = 0; i < original.size(); ++i)
            if (original[i])
                require(both[i] == original[i] && std::ranges::count(both, original[i]) == 2, "dm253 each page is shared");

        // --- Textures of Metal 4, their tail too.
        auto* placed = inTiles(device, 3, 2, 16, MTLPixelFormatR32Uint, MTLSparsePageSize64);
        placed.placementSparsePageSize = MTLSparsePageSize64;
        auto image = [device newTextureWithDescriptor:placed], other = [device newTextureWithDescriptor:placed];
        require(image.isSparse && other.isSparse && !mapped(image), "dm253 a placement sparse texture");
        const NSUInteger tail = image.firstMipmapInTail, tailTiles = image.tailSizeInBytes / tile64;
        require(tail && tailTiles && tailTiles <= 8, "dm253 its tail");
        const MTL4UpdateSparseTextureMappingOperation pieces[] = {{map, one(1, 0, 2, 2), 0, 0, 2}, {map, one(0, 0, tailTiles, 1), tail, 0, 8}};
        [queue4 updateTextureMappings:image heap:memory operations:pieces count:2];
        const MTL4CopySparseTextureMappingOperation copies[] = {{one(1, 0, 2, 1), 0, 0, MTLOriginMake(1, 0, 0), 0, 0}};
        [queue4 copyTextureMappingsFromTexture:image toTexture:other operations:copies count:1];
        settle();
        const auto pages = pagesOf(image);
        std::set<uint64_t> tiles;
        for (const uint64_t at : pages)
            if (at)
                tiles.insert((at - addressOf(memory)) / tile64);
        std::set<uint64_t> wanted{2, 3, 4, 5};
        for (NSUInteger i = 0; i < tailTiles; ++i)
            wanted.insert(8 + i);
        require(tiles == wanted && tilesOf(other, memory, tile64) == std::set<uint64_t>({2, 3}), "dm253 a texture's tiles where the program put them");
        const MTL4UpdateSparseTextureMappingOperation none = {unmap, one(1, 0, 1, 2), 0, 0, 0};
        [queue4 updateTextureMappings:image heap:nil operations:&none count:1];
        settle();
        require(mapped(image) == size_t(std::ranges::count_if(pages, [](uint64_t at) { return at != 0; })) - 2 * tile64 / page,
                "dm253 two tiles less");
    }
    require(quiet(), "dm253 nothing is refused so far");

    // --- Refused: a full heap gives what it has; what is not sparse gets nothing and says so.
    @autoreleasepool {
        auto small = sparseHeap(device, 2);
        auto image = sparse(small, inTiles(device, 4, 1));
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:one(0, 0, 4, 1) mipLevel:0 slice:0];
        });
        require(small.usedSize == small.size && tilesOf(image, small, tile16).size() == 2, "dm253 a full heap gives what it has");
        require([small newBufferWithLength:4096 options:MTLResourceStorageModePrivate] == nil, "dm253 a sparse heap makes no buffer");
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:unmap region:one(3, 0, 2, 1) mipLevel:0 slice:0];
        });
        require(small.usedSize == small.size && !quiet(), "dm253 a region beyond the level changes nothing");
        auto plain = [device newTextureWithDescriptor:inTiles(device, 4, 1)];
        require(plain != nil && !plain.isSparse && !tierOf(plain), "dm253 any other texture is not sparse");
        auto commands = [queue commandBuffer];
        change(commands, [&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:plain mode:map region:one(0, 0) mipLevel:0 slice:0];
        });
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError && commands.error.localizedDescription.length, "dm253 a mapping of no sparse texture");
        auto* planes = inTiles(device, 1, 1);
        planes.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        planes.usage = MTLTextureUsageRenderTarget;
        require([small newTextureWithDescriptor:planes] == nil, "dm253 a format of two planes cannot be sparse");
    }

    // A destroyed texture can leave its address BO waiting on the kernel.
    const auto defer = symbol<decltype(&piano_phase3_host_defer_frees)>("piano_phase3_host_defer_frees");
    auto delayed = sparseHeap(device, 1);
    @autoreleasepool {
        auto image = sparse(delayed, inTiles(device, 1, 1));
        submit([&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:map region:one(0, 0) mipLevel:0 slice:0];
        });
        defer(true);
    }
    require(delayed.usedSize == tile16, "dm253 a deferred free holds the heap tile");
    defer(false);
    require(!delayed.usedSize, "dm253 the progress page released the heap tile");

    // A real transport retry timeout. The only tile remains bound to the
    // first image. A no-op unmap must replay the unsent change exactly once.
    @autoreleasepool {
        const auto busy = symbol<decltype(&piano_phase3_host_busy_binds)>("piano_phase3_host_busy_binds");
        auto pool = sparseHeap(device, 1);
        auto image = sparse(pool, inTiles(device, 1, 1));
        auto other = sparse(pool, inTiles(device, 1, 1));
        const auto update = [&](id<MTLTexture> texture, MTLSparseTextureMappingMode mode) {
            submit([&](id<MTLResourceStateCommandEncoder> encoder) {
                [encoder updateTextureMapping:texture mode:mode region:one(0, 0) mipLevel:0 slice:0];
            });
        };
        update(image, map);
        const auto before = pagesOf(image);
        require(mapped(image) == tile16 / page, "dm253 all pages initially bound");
        busy(true);
        auto commands = [queue commandBuffer];
        change(commands, [&](id<MTLResourceStateCommandEncoder> encoder) {
            [encoder updateTextureMapping:image mode:unmap region:one(0, 0) mipLevel:0 slice:0];
        });
        [commands commit];
        [commands waitUntilCompleted];
        require(busy(false) > 1 && commands.status == MTLCommandBufferStatusError, "dm253 BoBind retries expired");
        require(pagesOf(image) == before && pool.usedSize == tile16, "dm253 failed unbind keeps the original tile reserved");
        update(other, map);
        require(!mapped(other) && pagesOf(image) == before, "dm253 another texture cannot reuse a still-bound tile");
        update(image, unmap);
        require(!mapped(image) && !pool.usedSize, "dm253 retry delivers the pending unbind");
        update(other, map);
        require(pagesOf(other) == before && pool.usedSize == tile16, "dm253 one reuse after acknowledgement");
    }
}
