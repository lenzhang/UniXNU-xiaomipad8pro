/* SPDX-License-Identifier: MIT */
// dm-252: a copy between a buffer and a tiled or UBWC texture moves its texels once, in the queue.
//
// The driver used to run such a copy on the CPU: an upload waited for the buffer's writers, copied the rows into a staging BO
// and queued a 2D copy out of it; a readback waited for the texture's writers in the middle of the command buffer. Rows the 2D
// engine can address (64-byte base and pitch) now go straight between the two memories. Measured at the simulated kernel: the
// jobs, the temporary bytes they declare (a staging copy is in them) and, with the fences held (+hold), whether every job of the
// buffer is submitted before any of them retired. The mock kernel refuses a job whose pins or access rights miss a range it
// touches, so every case also checks the pin list. The texels are compared with a model of the texture.
// DM_DEFAULT_MODES: +hold

namespace dm252Fixture {

unsigned passed, failed;

void check(bool ok, const char* what)
{
    ok ? ++passed : ++failed;
    printf("dm-252 %s: %s\n", ok ? "ok" : "FAIL", what);
}

id<MTLTexture> texture(id<MTLDevice> device, MTLPixelFormat format, unsigned width, unsigned height, bool mipmapped = false,
                       MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:mipmapped];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = usage;
    auto result = [device newTextureWithDescriptor:desc];
    require(result != nil, "dm252 texture");
    return result;
}

id<MTLBuffer> buffer(id<MTLDevice> device, size_t bytes, unsigned seed)
{
    auto result = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    require(result != nil, "dm252 buffer");
    auto* data = static_cast<uint8_t*>(result.contents);
    for (size_t i = 0; i < bytes; ++i)
        data[i] = uint8_t(i * 37 + (i >> 8) * 11 + seed);
    return result;
}

// Where rows lie in a buffer, and the region of a texture they are copied to or from. Sizes are in texels, rows in blocks.
struct Rows {
    size_t offset, pitch, image = 0;
    MTLOrigin origin;
    MTLSize size;
    unsigned level = 0, slice = 0;
    MTLBlitOption options = MTLBlitOptionNone;
};

void upload(id<MTLBlitCommandEncoder> blit, id<MTLBuffer> from, id<MTLTexture> to, const Rows& r)
{
    [blit copyFromBuffer:from sourceOffset:r.offset sourceBytesPerRow:r.pitch sourceBytesPerImage:r.image sourceSize:r.size
               toTexture:to destinationSlice:r.slice destinationLevel:r.level destinationOrigin:r.origin options:r.options];
}

void readback(id<MTLBlitCommandEncoder> blit, id<MTLTexture> from, id<MTLBuffer> to, const Rows& r)
{
    [blit copyFromTexture:from sourceSlice:r.slice sourceLevel:r.level sourceOrigin:r.origin sourceSize:r.size
                 toBuffer:to destinationOffset:r.offset destinationBytesPerRow:r.pitch destinationBytesPerImage:r.image
                  options:r.options];
}

// `rows` rows of `bytes` bytes equal in both buffers, and `to`'s other bytes in [0, its length) still 0xd3.
bool sameRows(id<MTLBuffer> from, const Rows& f, id<MTLBuffer> to, const Rows& t, size_t bytes, size_t rows)
{
    const auto* a = static_cast<const uint8_t*>(from.contents);
    const auto* b = static_cast<const uint8_t*>(to.contents);
    std::vector<uint8_t> expect(to.length, 0xd3);
    for (size_t image = 0; image < f.size.depth; ++image)
        for (size_t y = 0; y < rows; ++y)
            std::memcpy(expect.data() + t.offset + image * t.image + y * t.pitch,
                        a + f.offset + image * f.image + y * f.pitch, bytes);
    return !std::memcmp(expect.data(), b, expect.size());
}

struct Cost { unsigned submits; uint64_t temporary; };

Cost run(id<MTLCommandQueue> queue, void (^encode)(id<MTLCommandBuffer>))
{
    const auto before = readStats();
    auto commands = [queue commandBuffer];
    encode(commands);
    finish(commands);
    const auto after = readStats();
    return {after.submits - before.submits, after.transientBytes - before.transientBytes};
}

Cost blits(id<MTLCommandQueue> queue, void (^encode)(id<MTLBlitCommandEncoder>))
{
    return run(queue, ^(id<MTLCommandBuffer> commands) {
        auto blit = [commands blitCommandEncoder];
        encode(blit);
        [blit endEncoding];
    });
}

// One job whose temporary memory (its command stream) is less than the texels: no staging copy of them.
bool once(const Cost& cost, uint64_t texels)
{
    printf("dm-252 cost: jobs=%u temporary=%llu texels=%llu\n", cost.submits, cost.temporary, texels);
    return cost.submits == 1 && cost.temporary < texels;
}

void copies(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    auto queue = [device newCommandQueue];
    const auto rgba = MTLPixelFormatRGBA8Unorm;
    const auto whole = MTLSizeMake(128, 64, 1);
    const Rows full{0, 512, 512 * 64, MTLOriginMake(0, 0, 0), whole};
    const uint64_t bytes = 512 * 64;

    // 1. The GPU writes the source, the texture takes it, a pass samples the texture, the CPU reads what came back.
    {
        auto first = buffer(device, bytes, 1), source = buffer(device, bytes, 2), back = buffer(device, bytes, 3);
        std::memset(back.contents, 0xd3, bytes);
        auto coded = texture(device, rgba, 128, 64), target = texture(device, rgba, 128, 64);
        require([(id)coded renderSurface:0 slice:0].flags.buffer != nullptr, "dm252 the texture is UBWC");
        const auto capture = symbol<decltype(&piano_phase3_host_capture_ranges)>("piano_phase3_host_capture_ranges");
        const auto violations = symbol<decltype(&piano_phase3_host_violations)>("piano_phase3_host_violations");
        capture(true);
        violations(nullptr, 0, true);
        const auto cost = blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
            [blit copyFromBuffer:first sourceOffset:0 toBuffer:source destinationOffset:0 size:bytes];
            upload(blit, source, coded, full);
        });
        check(once(cost, bytes), "an upload of rows the GPU just wrote is one job without a staging copy");
        run(queue, ^(id<MTLCommandBuffer> commands) {
            encodeRender(device, commands, shaders, target, false, false, true, coded);
            auto blit = [commands blitCommandEncoder];
            readback(blit, coded, back, full);
            [blit endEncoding];
        });
        check(violations(nullptr, 0, false) == 0, "the pass fetched the texels it was submitted with");
        capture(false);
        check(sameRows(first, full, back, full, 512, 64), "the CPU reads the rows the GPU wrote and the texture took");
        std::vector<uint8_t> texels(bytes);
        [coded getBytes:texels.data() bytesPerRow:512 fromRegion:MTLRegionMake2D(0, 0, 128, 64) mipmapLevel:0];
        check(!std::memcmp(texels.data(), first.contents, bytes), "getBytes agrees with the blit");
    }
    // 2. A readback of a coded texture.
    {
        auto source = buffer(device, bytes, 4), back = buffer(device, bytes, 5);
        std::memset(back.contents, 0xd3, bytes);
        auto coded = texture(device, rgba, 128, 64);
        blits(queue, ^(id<MTLBlitCommandEncoder> blit) { upload(blit, source, coded, full); });
        const auto cost = blits(queue, ^(id<MTLBlitCommandEncoder> blit) { readback(blit, coded, back, full); });
        check(once(cost, bytes), "a readback of a coded texture is one job without a staging copy");
        check(sameRows(source, full, back, full, 512, 64), "its rows");
    }
    // 3. Regions that share compression blocks (16x4 texels), from rows that start 32 bytes past an aligned address and leave
    // padding. Everything around them stays.
    {
        auto source = buffer(device, bytes, 6), patch = buffer(device, 3 * 4096, 7), back = buffer(device, bytes, 8);
        auto coded = texture(device, rgba, 128, 64);
        const Rows left{32, 256, 0, MTLOriginMake(5, 2, 0), MTLSizeMake(40, 13, 1)};
        const Rows right{4096 + 32, 256, 0, MTLOriginMake(45, 2, 0), MTLSizeMake(39, 13, 1)};
        const Rows below{8192, 192, 0, MTLOriginMake(5, 15, 0), MTLSizeMake(48, 11, 1)};
        std::vector<uint8_t> model(static_cast<uint8_t*>(source.contents), static_cast<uint8_t*>(source.contents) + bytes);
        for (const auto* r : {&left, &right, &below})
            for (size_t y = 0; y < r->size.height; ++y)
                std::memcpy(model.data() + (r->origin.y + y) * 512 + r->origin.x * 4,
                            static_cast<uint8_t*>(patch.contents) + r->offset + y * r->pitch, r->size.width * 4);
        const auto cost = blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
            upload(blit, source, coded, full);
            upload(blit, patch, coded, left);
            upload(blit, patch, coded, right);
            upload(blit, patch, coded, below);
        });
        check(once(cost, bytes), "uploads into shared compression blocks are one job without staging copies");
        blits(queue, ^(id<MTLBlitCommandEncoder> blit) { readback(blit, coded, back, full); });
        check(!std::memcmp(back.contents, model.data(), bytes), "neighbours in one compression block keep their texels");
        // The same region back, into rows with an offset and padding of their own.
        auto part = buffer(device, 4096, 9);
        std::memset(part.contents, 0xd3, part.length);
        blits(queue, ^(id<MTLBlitCommandEncoder> blit) { readback(blit, coded, part, left); });
        check(sameRows(patch, left, part, left, 160, 13), "a readback leaves the bytes around its rows");
    }
    // 4. Pitches and offsets the 2D engine cannot address, to and from the same texture.
    {
        auto source = buffer(device, 8192, 10), back = buffer(device, 8192, 11);
        std::memset(back.contents, 0xd3, back.length);
        auto coded = texture(device, rgba, 128, 64);
        const Rows odd{3, 103, 0, MTLOriginMake(3, 2, 0), MTLSizeMake(25, 13, 1)};
        const Rows skewed{4096 + 2, 128, 0, MTLOriginMake(40, 2, 0), MTLSizeMake(25, 13, 1)};
        const Rows tight{8192 - (256 * 12 + 100), 256, 0, MTLOriginMake(70, 2, 0), MTLSizeMake(25, 13, 1)};
        for (const auto* r : {&odd, &skewed, &tight}) {
            std::memset(back.contents, 0xd3, back.length);
            blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
                upload(blit, source, coded, *r);
                readback(blit, coded, back, *r);
            });
            check(sameRows(source, *r, back, *r, 100, 13), r == &odd ? "a 103-byte pitch" :
                  r == &skewed ? "rows that start inside a texel's alignment" : "a last row that ends the buffer");
        }
    }
    // 5. The last mips: one texel of a coded texture, one block of a block-compressed one.
    {
        auto source = buffer(device, 4096, 12), back = buffer(device, 4096, 13);
        auto mips = texture(device, rgba, 128, 64, true);
        auto blocks = texture(device, MTLPixelFormatBC7_RGBAUnorm, 68, 36, true, MTLTextureUsageShaderRead);
        for (unsigned level : {5u, 6u, 7u}) {
            const Rows r{64, 64, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(std::max(1, 128 >> level), std::max(1, 64 >> level), 1), level};
            std::memset(back.contents, 0xd3, back.length);
            blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
                upload(blit, source, mips, r);
                readback(blit, mips, back, r);
            });
            check(sameRows(source, r, back, r, r.size.width * 4, r.size.height), "a last mip of a coded texture");
        }
        for (unsigned level : {0u, 1u, 6u}) {
            const unsigned w = std::max(1, 68 >> level), h = std::max(1, 36 >> level);
            const Rows r{16, 320, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), level};
            std::memset(back.contents, 0xd3, back.length);
            blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
                upload(blit, source, blocks, r);
                readback(blit, blocks, back, r);
            });
            check(sameRows(source, r, back, r, (w + 3) / 4 * 16, (h + 3) / 4), "a mip of a block-compressed texture");
        }
    }
    // 6. A heap where a buffer, a texture and a buffer touch.
    {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:128 height:64
                                                                    mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        const auto place = [device heapTextureSizeAndAlignWithDescriptor:desc];
        auto* heapDesc = [MTLHeapDescriptor new];
        heapDesc.type = MTLHeapTypePlacement;
        heapDesc.storageMode = MTLStorageModeShared;
        heapDesc.size = 2 * place.align + place.size + place.align;
        auto heap = [device newHeapWithDescriptor:heapDesc];
        const size_t after = place.align + (place.size + place.align - 1) / place.align * place.align;
        auto before = [heap newBufferWithLength:place.align options:MTLResourceStorageModeShared offset:0];
        auto depth = [heap newTextureWithDescriptor:desc offset:place.align];
        auto next = [heap newBufferWithLength:place.align options:MTLResourceStorageModeShared offset:after];
        require(before && depth && next, "dm252 placement heap");
        printf("dm-252 heap texture: tiled=%d\n", int([(id)depth renderSurface:0 slice:0].tiled));
        auto source = buffer(device, bytes, 14);
        std::memcpy(before.contents, source.contents, before.length);
        std::memset(next.contents, 0xd3, next.length);
        // The rows end with the buffer, and the copy back starts with the other one.
        const size_t rows = 8;
        const Rows in{before.length - rows * 512, 512, 0, MTLOriginMake(0, 56, 0), MTLSizeMake(128, rows, 1)};
        const Rows out{0, 512, 0, MTLOriginMake(0, 56, 0), MTLSizeMake(128, rows, 1)};
        blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
            upload(blit, before, depth, in);
            readback(blit, depth, next, out);
        });
        check(sameRows(before, in, next, out, 512, rows), "copies between neighbours of one heap");
        check(!std::memcmp(before.contents, source.contents, before.length), "the source beside the texture is as it was");
    }
    // 7. The planes of a depth and stencil texture, and slices of a volume.
    {
        auto source = buffer(device, 3 * bytes, 15), back = buffer(device, 3 * bytes, 16);
        auto both = texture(device, MTLPixelFormatDepth32Float_Stencil8, 128, 64);
        Rows depth = full, stencil{bytes, 128, 128 * 64, MTLOriginMake(0, 0, 0), whole};
        depth.options = MTLBlitOptionDepthFromDepthStencil;
        stencil.options = MTLBlitOptionStencilFromDepthStencil;
        for (const auto* r : {&depth, &stencil}) {
            std::memset(back.contents, 0xd3, back.length);
            blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
                upload(blit, source, both, *r);
                readback(blit, both, back, *r);
            });
            check(sameRows(source, *r, back, *r, r->pitch, 64), r == &depth ? "the depth plane" : "the stencil plane");
        }
        auto* desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType3D;
        desc.pixelFormat = MTLPixelFormatRGBA16Float;
        desc.width = 32;
        desc.height = 16;
        desc.depth = 3;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        auto volume = [device newTextureWithDescriptor:desc];
        const Rows slices{128, 256, 256 * 17, MTLOriginMake(0, 0, 0), MTLSizeMake(32, 16, 3)};
        std::memset(back.contents, 0xd3, back.length);
        blits(queue, ^(id<MTLBlitCommandEncoder> blit) {
            upload(blit, source, volume, slices);
            readback(blit, volume, back, slices);
        });
        check(sameRows(source, slices, back, slices, 256, 16), "the slices of a volume");
    }
    // 8. Uploads to one texture with a pass that samples it between them: each lands on its own side of the pass.
    {
        auto one = buffer(device, bytes, 17), two = buffer(device, bytes, 18), back = buffer(device, 2 * bytes, 19);
        auto coded = texture(device, rgba, 128, 64), target = texture(device, rgba, 128, 64);
        Rows second = full;
        second.offset = bytes;
        run(queue, ^(id<MTLCommandBuffer> commands) {
            auto blit = [commands blitCommandEncoder];
            upload(blit, one, coded, full);
            readback(blit, coded, back, full);
            [blit endEncoding];
            encodeRender(device, commands, shaders, target, false, false, true, coded);
            blit = [commands blitCommandEncoder];
            upload(blit, two, coded, full);
            readback(blit, coded, back, second);
            [blit endEncoding];
        });
        const auto* rows = static_cast<const uint8_t*>(back.contents);
        check(!std::memcmp(rows, one.contents, bytes) && !std::memcmp(rows + bytes, two.contents, bytes),
              "copies on both sides of a pass keep the encoders' order");
    }
}

// With every fence held, all jobs of a buffer whose copies are in the queue are submitted. A copy that waits for a retired job
// leaves its own, and what follows it, for after the release.
void held(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    auto queue = [device newCommandQueue];
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    std::shared_ptr<void> releaseOnExit(nullptr, [=](void*) { release(); });
    const size_t bytes = 512 * 64;
    const Rows full{0, 512, bytes, MTLOriginMake(0, 0, 0), MTLSizeMake(128, 64, 1)};
    auto first = buffer(device, bytes, 1), source = buffer(device, bytes, 2), back = buffer(device, bytes, 3);
    auto target = texture(device, MTLPixelFormatRGBA8Unorm, 128, 64), coded = texture(device, MTLPixelFormatRGBA8Unorm, 128, 64);
    auto commands = [queue commandBuffer];
    encodeRender(device, commands, shaders, target, false, false, false);
    auto blit = [commands blitCommandEncoder];
    [blit copyFromBuffer:first sourceOffset:0 toBuffer:source destinationOffset:0 size:bytes];
    upload(blit, source, coded, full);
    readback(blit, coded, back, full);
    [blit endEncoding];
    const auto before = readStats();
    [commands commit];
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const auto during = readStats();
    release();
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted, "dm252 the held buffer completes");
    const auto after = readStats();
    printf("dm-252 held: jobs submitted=%u of %u\n", during.submits - before.submits, after.submits - before.submits);
    check(during.submits > before.submits && during.submits == after.submits,
          "a pass, an upload of GPU-written rows and a readback are all submitted while the fences are held");
    check(!std::memcmp(back.contents, first.contents, bytes), "completion publishes the readback's rows");
}

} // namespace dm252Fixture

static void dm252(id<MTLDevice> device, char** argv)
{
    using namespace dm252Fixture;
    auto shaders = library(device, argv[2]);
    std::string_view(argv[5]).ends_with("+hold") ? held(device, shaders) : copies(device, shaders);
    printf("dm-252: %u checks passed, %u failed\n", passed, failed);
    require(!failed, "dm252 buffer and texture copies");
}
