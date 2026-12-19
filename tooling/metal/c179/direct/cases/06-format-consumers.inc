/* SPDX-License-Identifier: MIT */

// DirectBundleHost includes the numbered cases inside its anonymous namespace.
} // namespace
#include "rop/DirectClear.hpp"
#include "tex/FormatCaps.hpp"
namespace {

namespace dm06Fixture {

struct SampleVector {
    uint32_t metal, sp, rb, swap;
    std::array<uint32_t, 4> selectors;
    bool srgb, r2d;
};

void checkSample(const SampleVector& expected, const tex::Projection& plane)
{
    const auto& caps = tex::requireCaps(plane.physical);
    const auto layout = tex::TextureLayout::create({.format = plane.physical, .width = 17, .height = 9});
    const auto desc = tex::pack_texture(layout, {}, {0x170000000, layout.size_bytes()}).sampled;
    require((desc[3] & 0xff) == expected.sp && ((desc[3] >> 8) & 3) == expected.swap &&
            caps.rb == expected.rb && caps.rbSwap == expected.swap && caps.srgb == expected.srgb,
            "SP/RB format, transfer function and linear swap match the CX2/FDL vector");
    for (unsigned i = 0; i < 4; ++i)
        require(((desc[3] >> (10 + i * 3)) & 7) == expected.selectors[i],
                "SP component selector differs from the CX2/FDL vector");
    require(tex::r2dDestination(plane, 1) == expected.r2d &&
            !tex::r2dDestination(plane, 2) && !tex::r2dDestination(plane, 4),
            "only eligible single-sample planes are R2D destinations");
}

void projections()
{
    // These are descriptor words from the A830 format and selector encodings.
    // The BGRA swap is independent of channel selectors and allocation size.
    constexpr SampleVector samples[] = {
        {1,   0x02, 0x02, 0, {1, 1, 1, 6}, false, true},  // A8
        {81,  0x30, 0x30, 1, {3, 4, 5, 6}, true,  true},  // BGRA sRGB
        {552, 0x60, 0x60, 0, {5, 4, 3, 6}, false, false}, // BGRA XR
        {554, 0x36, 0x37, 1, {3, 4, 5, 6}, false, false}, // BGR XR
        {20,  0x15, 0x15, 0, {3, 4, 5, 6}, false, true},  // R16
    };
    for (const auto& expected : samples) {
        const auto plane = tex::planeProjection(expected.metal, 0, tex::Aspect::all);
        require(plane.has_value(), "resolve a named Metal projection");
        checkSample(expected, *plane);
    }
    const auto xr = tex::planeProjection('&w4a', 0, tex::Aspect::all);
    const auto packedXR = tex::planeProjection('w30r', 0, tex::Aspect::all);
    require(xr && packedXR && xr->physical == tex::Format::bgra10_xr && xr->bits == 10 && xr->lsb == 6 &&
            packedXR->physical == tex::Format::bgr10_xr && packedXR->bits == 10 && !packedXR->lsb,
            "XR surface aliases retain their distinct physical carriers");
    const auto p010 = tex::planeProjection('P010', 0, tex::Aspect::all);
    const auto p012 = tex::planeProjection('P012', 0, tex::Aspect::all);
    const auto chroma = tex::planeProjection('P010', 1, tex::Aspect::all);
    const auto chroma12 = tex::planeProjection('P012', 1, tex::Aspect::all);
    require(p010 && p012 && chroma && chroma12 && p010->physical == tex::Format::r16_unorm &&
            p010->physical == p012->physical && p010->bits == 10 && p010->lsb == 6 &&
            p012->bits == 12 && p012->lsb == 4 && chroma12->physical == chroma->physical &&
            chroma12->bits == 12 && chroma12->lsb == 4 && p010->selection.surfaceCode != p012->selection.surfaceCode,
            "equal-sized R16 and RG16 carriers retain their producer significance");
    require(chroma->selection.plane == 1 && chroma->bits == 10 && chroma->lsb == 6 &&
            chroma->xShift == 1 && chroma->yShift == 1 && chroma->channels == 2 &&
            chroma->numeric == uint8_t(tex::Numeric::Unorm) &&
            std::ranges::equal(chroma->map, std::array{0, 1, 4, 5}),
            "P010 chroma retains subsampling, type and Cb/Cr order");
    const auto p010Geometry = tex::plane_encoding(chroma->selection.surfaceCode, chroma->selection.plane);
    require(p010Geometry.width(17) == 9 && p010Geometry.height(9) == 5 &&
            !tex::planeProjection('P010', 2, tex::Aspect::all) &&
            !tex::planeProjection('P012', 1, tex::Aspect::stencil),
            "chroma uses rounded 9 by 5 extents and rejects invalid plane or aspect");
    checkSample({60, 0x43, 0x43, 0, {3, 4, 5, 6}, false, true}, *chroma);
    const auto imported = [](const tex::Projection& plane) {
        return tex::TextureLayout::create({.format = plane.physical, .width = 9, .height = 5,
            .linear_import = tex::LinearImport{64, 4096, plane.selection.surfaceCode, plane.selection.plane}});
    };
    const auto imported10 = imported(*chroma);
    const auto imported12 = imported(*chroma12);
    require(imported10.logical_end() == 4096 + 4 * 64 + 36 &&
            imported10.logical_end() == imported12.logical_end() &&
            imported10.encoding().lsb == 6 && imported12.encoding().lsb == 4,
            "equal-footprint chroma imports retain the actual surface encoding");
    const auto white = [](const tex::Projection& plane) {
        return rop::pack_unorm(1., plane.bits) << plane.lsb;
    };
    require(white(*chroma) == 0xffc0 && white(*chroma12) == 0xfff0,
            "P010 and P012 chroma have distinct encoded endpoints");

    const auto depth = tex::planeProjection(260, 0, tex::Aspect::depth);
    const auto stencil = tex::planeProjection(260, 1, tex::Aspect::stencil);
    require(depth && stencil && depth->physical == tex::Format::depth32_float && depth->bits == 32 &&
            stencil->physical == tex::Format::stencil8 && stencil->bits == 8 && stencil->lsb == 0 &&
            !tex::planeProjection(260, 0, tex::Aspect::stencil),
            "D32F/S8 selects separate native representations");
    checkSample({253, 0x05, 0x05, 0, {3, 4, 5, 6}, false, false}, *stencil);

    // RB clear words are logical RGBA. The BGRA swap is applied by RB.
    require(rop::pack_clear(tex::Format::a8_unorm, {.25, 1., 0., .5})[0] == 0x80 &&
            rop::pack_clear(tex::Format::bgra8_srgb, {.5, 1., 0., .25})[0] == 0x4000ffbc &&
            rop::pack_clear(tex::Format::r16_unorm, {.25, 0., 0., 0.})[0] == 0x4000,
            "A8, sRGB and R16 clear words match independent quantization vectors");
}

void splitClearPackets()
{
    // SYSMEM clears write the plane address directly. GMEM clears write
    // tile memory, then a STORE identifies the backing for each plane.
    constexpr std::array expectedClear{0x4000ffbcu, 0x3f000000u, 0xa5u};
    constexpr std::array expectedFormat{0x30u, 0x4au, 0x05u};
    std::array<bool, 3> cleared{};
    std::array<uint64_t, 3> clear_targets{};
    std::array<uint64_t, 3> stored{};
    for (const auto& record : dm05Fixture::readTrace()) {
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require(record.data.size() % 4 == 0, "IB capture is word aligned");
        std::vector<uint32_t> words(record.data.size() / 4);
        if (words.empty())
            continue;
        std::memcpy(words.data(), record.data.data(), record.data.size());
        uint32_t clear = 0, operation = 0;
        for (size_t i = 0; i < words.size();) {
            const auto header = words[i++];
            const bool reg = pkt_is_type4(header);
            require(reg || pkt_is_type7(header), "invalid packet header in render IB");
            const auto count = reg ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - i, "truncated packet in render IB");
            if (reg && count) {
                switch (type4_pkt_offset(header)) {
                case REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0: clear = words[i]; break;
                case REG_A6XX_RB_RESOLVE_OPERATION: operation = words[i]; break;
                case REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO: {
                    if (count < 3)
                        break;
                    const auto rb = (words[i] >> 7) & 0xff;
                    const auto swap = (words[i] >> 5) & 3;
                    const auto tile = words[i] & A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO_TILE_MODE__MASK;
                    const uint64_t target = words[i + 1] | (uint64_t(words[i + 2]) << 32);
                    const auto index = std::ranges::find(expectedFormat, rb) - expectedFormat.begin();
                    const auto type = operation & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK;
                    if (type == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_CLEAR)) {
                        require(size_t(index) < cleared.size() && clear == expectedClear[index] &&
                                swap == (index == 0 && tile == TILE6_LINEAR ? 1u : 0u),
                                "RB clear word, format and plane swap");
                        cleared[index] = true;
                        clear_targets[index] = target;
                    } else if (type == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_STORE) &&
                               size_t(index) < stored.size()) {
                        stored[index] = target;
                    }
                    break;
                }
                default: break;
                }
            }
            i += count;
        }
    }
    require(std::ranges::all_of(cleared, [](bool clear) { return clear; }), "all three planes are cleared");
    const auto& destinations = clear_targets[0] ? clear_targets : stored;
    require(destinations[0] && destinations[1] && destinations[2] && destinations[1] != destinations[2],
            "separate D32F/S8 destinations for direct clears or tile stores");
}

} // namespace dm06Fixture

static void dm06(id<MTLDevice> device, char** argv)
{
    dm06Fixture::projections();
    struct Allocation { MTLPixelFormat metal; unsigned rowBytes, rows; MTLTextureUsage usage; };
    constexpr Allocation allocations[] = {
        {MTLPixelFormatBGRA8Unorm, 68, 9, MTLTextureUsageShaderRead},
        {MTLPixelFormatBGRA8Unorm_sRGB, 68, 9, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget},
        {MTLPixelFormatA8Unorm, 17, 9, MTLTextureUsageShaderRead},
        {MTLPixelFormatRGBA16Float, 136, 9, MTLTextureUsageShaderWrite},
        {MTLPixelFormatBGR10_XR, 68, 9, MTLTextureUsageShaderRead},
        {MTLPixelFormatDepth32Float_Stencil8, 68, 9, MTLTextureUsageRenderTarget},
        {MTLPixelFormatASTC_4x4_LDR, 80, 3, MTLTextureUsageShaderRead},
    };
    std::array<id<MTLTexture>, std::size(allocations)> textures{};
    for (size_t i = 0; i < textures.size(); ++i) {
        const auto& test = allocations[i];
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:test.metal width:17 height:9 mipmapped:NO];
        desc.storageMode = test.metal == MTLPixelFormatDepth32Float_Stencil8 ? MTLStorageModePrivate : MTLStorageModeShared;
        desc.usage = test.usage;
        const auto texture = textures[i] = [device newTextureWithDescriptor:desc];
        require(texture && texture.pixelFormat == test.metal && texture.width == 17 && texture.height == 9 &&
                texture.allocatedSize >= test.rowBytes * test.rows,
                "17 by 9 round trip allocates enough complete rows or block rows");
        for (size_t j = 0; j < i; ++j)
            require(texture.pixelFormat != textures[j].pixelFormat, "Metal format round trips are distinct");
    }
    require(textures[5].allocatedSize >= (68 + 17) * 9, "D32F/S8 allocation covers both planes");

    const auto queue = [device newCommandQueue];
    const auto renderShaders = library(device, argv[2]);
    const auto pipeline = renderPipeline(device, renderShaders, textures[1].pixelFormat, true, false, false,
                                         textures[5].pixelFormat);
    const auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = textures[1];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(.5, 1., 0., .25);
    pass.depthAttachment.texture = textures[5];
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = .5;
    pass.stencilAttachment.texture = textures[5];
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.stencilAttachment.clearStencil = 0xa5;
    const auto before = readStats();
    const auto render = [queue commandBuffer];
    const auto encoder = [render renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, render.error.localizedDescription.UTF8String ?: "create split clear pass");
    [encoder setRenderPipelineState:pipeline];
    [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                     offset:0 atIndex:0];
    for (unsigned i = 0; i < 2; ++i)
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    finish(render);
    dm06Fixture::splitClearPackets();

    const auto gb = library(device, argv[3]);
    const auto generic = library(device, argv[4]);
    const auto image = [device newComputePipelineStateWithFunction:[gb newFunctionWithName:@"gb_horizon_half"] error:nil];
    const auto buffer = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:nil];
    const auto bytes = [device newBufferWithLength:256 options:shared];
    require(image && buffer && bytes, "compile GB image and generic compute fixtures");
    const auto compute = [queue commandBuffer];
    const auto dispatch = [compute computeCommandEncoder];
    [dispatch setComputePipelineState:image];
    [dispatch setTexture:textures[1] atIndex:0];
    [dispatch setTexture:textures[3] atIndex:1];
    [dispatch dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [dispatch setComputePipelineState:buffer];
    [dispatch setBuffer:bytes offset:0 atIndex:0];
    [dispatch dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [dispatch endEncoding];
    finish(compute);
    const auto after = readStats();
    require(after.renders > before.renders && after.draws >= before.draws + 2 &&
            after.dispatches == before.dispatches + 2 && after.icdLoads == before.icdLoads,
            "Direct render and both compute launches retired without a Vulkan fallback");
}
