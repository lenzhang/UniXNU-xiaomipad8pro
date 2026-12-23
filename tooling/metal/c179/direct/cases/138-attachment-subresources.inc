/* SPDX-License-Identifier: MIT */

// Conformance M03 (matrix G005-G008 attach.*.cube.* and attach.*.3d.*, 40 rows; Dawn TextureZeroInitTest
// RenderPass3DTextureDepthSlice*, 12): a render pass attachment names a cube face as its slice (0..5, or 6 * N - 1
// in a cube array) and a 3D texture's Z plane as its depthPlane. Metal's arrayLength counts cubes, so the old
// check refused faces 1-5, and it refused every depthPlane. The attachment layer is now checked against the
// texture's own layout (directAttachmentSlice): faces of a cube, depth planes of that 3D mip, slices of an array
// view; a layered pass must fit in the layers that follow. Each accepted pass clears and draws into its
// subresource; each refused one names a layer, plane or layer count the texture does not have.

namespace dm138Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 dm138_vs(uint vid [[vertex_id]])
{
    constexpr float2 pos[3] = {float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f)};
    return float4(pos[vid], 0.0f, 1.0f);
}

fragment float4 dm138_fs()
{
    return float4(0.25f, 0.5f, 0.75f, 1.0f);
}
)metal";

} // namespace dm138Fixture

static void dm138(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(dm138Fixture::kMsl) options:nil error:&error];
    require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm138 library");
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"dm138_vs"];
    desc.fragmentFunction = [lib newFunctionWithName:@"dm138_fs"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(state != nil, error ? error.localizedDescription.UTF8String : "dm138 pipeline");
    desc.rasterSampleCount = 4;
    id<MTLRenderPipelineState> msaaState = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(msaaState != nil, error ? error.localizedDescription.UTF8String : "dm138 4x pipeline");

    auto make = [&](MTLTextureType type, NSUInteger width, NSUInteger depth, NSUInteger arrayLength,
                    NSUInteger mips, NSUInteger samples) {
        auto* t = [MTLTextureDescriptor new];
        t.textureType = type;
        t.pixelFormat = MTLPixelFormatRGBA8Unorm;
        t.width = width;
        t.height = width;
        t.depth = depth;
        t.arrayLength = arrayLength;
        t.mipmapLevelCount = mips;
        t.sampleCount = samples;
        t.storageMode = MTLStorageModePrivate;
        t.usage = MTLTextureUsageRenderTarget | (samples == 1 ? MTLTextureUsageShaderRead : 0);
        id<MTLTexture> texture = [device newTextureWithDescriptor:t];
        require(texture != nil, "dm138 texture");
        return texture;
    };
    id<MTLTexture> cube = make(MTLTextureTypeCube, 32, 1, 1, 4, 1);
    id<MTLTexture> cubeArray = make(MTLTextureTypeCubeArray, 16, 1, 2, 1, 1);
    id<MTLTexture> volume = make(MTLTextureType3D, 16, 8, 1, 4, 1);
    id<MTLTexture> array = make(MTLTextureType2DArray, 16, 1, 4, 1, 1);
    id<MTLTexture> msaa = make(MTLTextureType2DMultisample, 16, 1, 1, 1, 4);
    id<MTLTexture> msaa8 = make(MTLTextureType2DMultisample, 8, 1, 1, 1, 4);   // the size of the volume's level 1
    // A view of faces 2..5 of the cube's level 1, as six-faced slices of a 2D array.
    id<MTLTexture> faces = [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                   textureType:MTLTextureType2DArray
                                                        levels:NSMakeRange(1, 1)
                                                        slices:NSMakeRange(2, 4)];
    require(faces != nil && faces.arrayLength == 4, "dm138 face view");
    require(cube.arrayLength == 1 && cubeArray.arrayLength == 2, "dm138 Metal counts cubes");

    id<MTLCommandQueue> queue = [device newCommandQueue];
    struct Attachment {
        const char* name;
        id<MTLTexture> texture;
        NSUInteger level, slice, plane, layers;
        id<MTLTexture> resolve;
        NSUInteger resolveLevel, resolveSlice, resolvePlane;
    };
    // Returns the command buffer's error text, empty when the pass ran.
    auto pass = [&](const Attachment& a) -> std::string {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* d = [MTLRenderPassDescriptor renderPassDescriptor];
        auto* color = d.colorAttachments[0];
        color.texture = a.texture;
        color.level = a.level;
        color.slice = a.slice;
        color.depthPlane = a.plane;
        color.loadAction = MTLLoadActionClear;
        color.clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
        color.storeAction = a.resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        if (a.resolve) {
            color.resolveTexture = a.resolve;
            color.resolveLevel = a.resolveLevel;
            color.resolveSlice = a.resolveSlice;
            color.resolveDepthPlane = a.resolvePlane;
        }
        if (a.layers > 1)
            d.renderTargetArrayLength = a.layers;
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:d];
        if (encoder) {
            [encoder setRenderPipelineState:a.resolve ? msaaState : state];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusCompleted && encoder)
            return {};
        return cb.error ? cb.error.localizedDescription.UTF8String : std::string("no encoder");
    };
    const Attachment accepted[] = {
        {"cube face 1", cube, 0, 1, 0, 1, nil, 0, 0, 0},
        {"cube face 5 at level 2", cube, 2, 5, 0, 1, nil, 0, 0, 0},
        {"cube faces 3..5 layered", cube, 1, 3, 0, 3, nil, 0, 0, 0},
        {"cube array face 9 (second cube, face 3)", cubeArray, 0, 9, 0, 1, nil, 0, 0, 0},
        {"3D plane 5", volume, 0, 0, 5, 1, nil, 0, 0, 0},
        {"3D plane 1 at level 2 (depth 2)", volume, 2, 0, 1, 1, nil, 0, 0, 0},
        {"3D planes 4..7 layered", volume, 0, 0, 4, 4, nil, 0, 0, 0},
        {"array slice 3", array, 0, 3, 0, 1, nil, 0, 0, 0},
        {"face view slice 3 (cube face 5, level 1)", faces, 0, 3, 0, 1, nil, 0, 0, 0},
        {"4x resolve into cube face 4", msaa, 0, 0, 0, 1, cube, 1, 4, 0},
        {"4x resolve into 3D plane 3 at level 1 (depth 4)", msaa8, 0, 0, 0, 1, volume, 1, 0, 3},
    };
    for (const auto& a : accepted) {
        const auto failure = pass(a);
        printf("dm138 %s: %s\n", a.name, failure.empty() ? "ran" : failure.c_str());
        require(failure.empty(), (std::string("dm138 accepted: ") + a.name).c_str());
    }
    const Attachment refused[] = {
        {"cube face 6", cube, 0, 6, 0, 1, nil, 0, 0, 0},
        {"cube faces 5..6 layered", cube, 0, 5, 0, 2, nil, 0, 0, 0},
        {"cube array face 12", cubeArray, 0, 12, 0, 1, nil, 0, 0, 0},
        {"3D plane 8", volume, 0, 0, 8, 1, nil, 0, 0, 0},
        {"3D plane 2 at level 2 (depth 2)", volume, 2, 0, 2, 1, nil, 0, 0, 0},
        {"3D planes 6..8 layered", volume, 0, 0, 6, 3, nil, 0, 0, 0},
        {"level 4 of 4", cube, 4, 0, 0, 1, nil, 0, 0, 0},
        {"face view slice 4 of 4", faces, 0, 4, 0, 1, nil, 0, 0, 0},
        {"resolve into 3D plane 4 at level 1 (depth 4)", msaa8, 0, 0, 0, 1, volume, 1, 0, 4},
        {"resolve into cube face 6", msaa, 0, 0, 0, 1, cube, 0, 6, 0},
    };
    for (const auto& a : refused) {
        const auto failure = pass(a);
        printf("dm138 %s: %s\n", a.name, failure.empty() ? "ran" : failure.c_str());
        require(failure.find("invalid attachment") != std::string::npos,
                (std::string("dm138 refused past the layout: ") + a.name).c_str());
    }
    // A clean pass after the refusals: a failed pass leaves the queue usable.
    require(pass(accepted[0]).empty(), "dm138 a pass after the refusals");
    puts("dm138 attachment subresources passed");
}
