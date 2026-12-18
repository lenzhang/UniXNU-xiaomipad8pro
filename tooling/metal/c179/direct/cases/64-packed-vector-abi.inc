// Case dm-64: Packed Metal vector buffer pointee ABI validation (packed_float2, packed_float3,
// packed_half2, packed_short3, packed_uchar4 alongside reference-to-array constant T (&)[N])
// and Freeform / PencilKit uber_vertex + fill_color pipeline & reflection parity.

namespace dm64Fixture {

static NSString* const kPackedVecMsl = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct RefElem {
    float4 weights;
};
typedef RefElem RefArr4[4];

struct VOut {
    float4 position [[position]];
    float2 uv;
    float4 tint;
};

vertex VOut packed_vs(uint vid [[vertex_id]],
                      const device packed_float2* vertices  [[buffer(0)]],
                      const device packed_float2* texCoords [[buffer(1)]],
                      constant packed_float3*     offsets   [[buffer(2)]],
                      constant RefArr4&           palette   [[buffer(3)]])
{
    VOut o;
    float2 xy = float2(vertices[vid]);
    float3 off = float3(offsets[0]);
    o.position = float4(xy + off.xy, off.z, 1.0f);
    o.uv = float2(texCoords[vid]);
    o.tint = palette[vid & 3u].weights;
    return o;
}

fragment float4 packed_fs(VOut in [[stage_in]],
                          const device packed_half2*  uvBias [[buffer(0)]],
                          constant packed_uchar4*     rgba   [[buffer(1)]])
{
    float2 b = float2(uvBias[0]);
    float4 c = float4(uchar4(rgba[0])) / 255.0f;
    return float4(in.uv + b, 0.0f, 1.0f) * in.tint * c;
}

kernel void packed_cs(const device packed_float2* in2   [[buffer(0)]],
                      const device packed_short3* in3   [[buffer(1)]],
                      constant RefArr4&           table [[buffer(2)]],
                      device float4*              out   [[buffer(3)]],
                      uint tid [[thread_position_in_grid]])
{
    float2 a = float2(in2[tid]);
    float3 b = float3(short3(in3[tid]));
    out[tid] = float4(a.x + b.x, a.y + b.y, b.z, 1.0f) + table[tid & 3u].weights;
}
)MSL";

static void runSyntheticPackedVectorParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    const auto statsBefore = readStats();

    NSError* err = nil;
    auto* opts = [MTLCompileOptions new];
    id<MTLLibrary> dLib = [device newLibraryWithSource:kPackedVecMsl options:opts error:&err];
    require(dLib != nil && err == nil, "dm64 direct newLibraryWithSource");
    id<MTLLibrary> aLib = [apple newLibraryWithSource:kPackedVecMsl options:opts error:&err];
    require(aLib != nil && err == nil, "dm64 apple newLibraryWithSource");

    const MTLPipelineOption reflOpts = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;

    // 1. Render pipeline with packed_float2 / packed_float3 / packed_half2 / packed_uchar4 + constant RefElem (&)[4]
    auto buildRender = [](id<MTLLibrary> lib) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm64.packed.render";
        desc.vertexFunction = [lib newFunctionWithName:@"packed_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"packed_fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        return desc;
    };

    MTLRenderPipelineReflection* aRRef = nil;
    id<MTLRenderPipelineState> aRPso =
        [apple newRenderPipelineStateWithDescriptor:buildRender(aLib) options:reflOpts reflection:&aRRef error:&err];
    require(aRPso != nil && err == nil && aRRef != nil, "dm64 apple packed render pipeline");

    MTLRenderPipelineReflection* dRRef = nil;
    id<MTLRenderPipelineState> dRPso =
        [device newRenderPipelineStateWithDescriptor:buildRender(dLib) options:reflOpts reflection:&dRRef error:&err];
    require(dRPso != nil && err == nil && dRRef != nil, "dm64 direct packed render pipeline");
    dm61Fixture::compareRenderReflection("dm64.synthetic.render", dRRef, aRRef);

    // 2. Compute pipeline with packed_float2 / packed_short3 + constant RefElem (&)[4]
    auto buildCompute = [](id<MTLLibrary> lib) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.label = @"dm64.packed.compute";
        desc.computeFunction = [lib newFunctionWithName:@"packed_cs"];
        return desc;
    };

    MTLComputePipelineReflection* aCRef = nil;
    id<MTLComputePipelineState> aCPso =
        [apple newComputePipelineStateWithDescriptor:buildCompute(aLib) options:reflOpts reflection:&aCRef error:&err];
    require(aCPso != nil && err == nil && aCRef != nil, "dm64 apple packed compute pipeline");

    MTLComputePipelineReflection* dCRef = nil;
    id<MTLComputePipelineState> dCPso =
        [device newComputePipelineStateWithDescriptor:buildCompute(dLib) options:reflOpts reflection:&dCRef error:&err];
    require(dCPso != nil && err == nil && dCRef != nil, "dm64 direct packed compute pipeline");
    dm61Fixture::compareComputeReflection("dm64.synthetic.compute", dCRef, aCRef);

    // 3. Library function reflection parity
    if (@available(macOS 26.0, *)) {
        for (NSString* fnName in @[@"packed_vs", @"packed_fs", @"packed_cs"]) {
            MTLFunctionReflection* aFnRef = [aLib reflectionForFunctionWithName:fnName];
            MTLFunctionReflection* dFnRef = [dLib reflectionForFunctionWithName:fnName];
            require(aFnRef != nil && dFnRef != nil, "dm64 packed library reflection non-nil");
            dm61Fixture::compareBindingArrays(std::string("dm64.fnRef.") + fnName.UTF8String,
                                              dFnRef.bindings, nil, aFnRef.bindings, true);
        }
    }

    // 4. Execute a render + compute pass with packed vector buffers on NAMDirectDevice.
    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:16
                                                                      height:16
                                                                   mipmapped:NO];
    texDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [device newTextureWithDescriptor:texDesc];
    require(rt != nil, "dm64 render target");

    const float verts[6] = {-1.0f, -1.0f, 1.0f, -1.0f, 0.0f, 1.0f};
    const float uvs[6] = {0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f};
    const float offs[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float palette[16] = {
        1, 1, 1, 1,  1, 0.5f, 0.5f, 1,  0.5f, 1, 0.5f, 1,  0.5f, 0.5f, 1, 1,
    };
    const uint16_t halfBias[2] = {0x3800, 0x3800};
    const uint8_t rgba[4] = {255, 255, 255, 255};
    const int16_t short3Buf[8] = {1, 2, 3, 4, 5, 6, 0, 0};

    id<MTLBuffer> bVerts = [device newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bUvs = [device newBufferWithBytes:uvs length:sizeof(uvs) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bOffs = [device newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bPal = [device newBufferWithBytes:palette length:sizeof(palette) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bHalf = [device newBufferWithBytes:halfBias length:sizeof(halfBias) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bRgba = [device newBufferWithBytes:rgba length:sizeof(rgba) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bShort3 = [device newBufferWithBytes:short3Buf length:sizeof(short3Buf) options:MTLResourceStorageModeShared];
    id<MTLBuffer> bOut = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];

    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];

    auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
    [renc setRenderPipelineState:dRPso];
    [renc setVertexBuffer:bVerts offset:0 atIndex:0];
    [renc setVertexBuffer:bUvs offset:0 atIndex:1];
    [renc setVertexBuffer:bOffs offset:0 atIndex:2];
    [renc setVertexBuffer:bPal offset:0 atIndex:3];
    [renc setFragmentBuffer:bHalf offset:0 atIndex:0];
    [renc setFragmentBuffer:bRgba offset:0 atIndex:1];
    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [renc endEncoding];

    id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
    [cenc setComputePipelineState:dCPso];
    [cenc setBuffer:bVerts offset:0 atIndex:0];
    [cenc setBuffer:bShort3 offset:0 atIndex:1];
    [cenc setBuffer:bPal offset:0 atIndex:2];
    [cenc setBuffer:bOut offset:0 atIndex:3];
    [cenc dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
    [cenc endEncoding];

    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, "dm64 command buffer completed");
    const auto statsAfter = readStats();
    require(statsAfter.renders >= statsBefore.renders + 1 && statsAfter.dispatches >= statsBefore.dispatches + 1,
            "dm64 rendered and dispatched packed vector pipelines");
}

static void runFreeformAndPencilKitParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    static constexpr const char* kPencilKitPath =
        "/System/iOSSupport/System/Library/Frameworks/PencilKit.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kFreeformPath =
        "/System/Applications/Freeform.app/Contents/Resources/default.metallib";

    const MTLPipelineOption reflOpts = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;

    if (access(kPencilKitPath, R_OK) == 0) {
        id<MTLLibrary> dPk = library(device, kPencilKitPath);
        id<MTLLibrary> aPk = library(apple, kPencilKitPath);
        require(dPk && aPk, "dm64 load PencilKit metallib");

        // Exact pad1 Freeform failure: vs=uber_vertex fs=fill_color label=Pipeline_State
        {
            auto* vsVals = dm61Fixture::zeroRequiredConstantsFromApple([dPk newFunctionWithName:@"uber_vertex"]);
            auto* fsVals = dm61Fixture::zeroRequiredConstantsFromApple([dPk newFunctionWithName:@"fill_color"]);
            auto build = [&](id<MTLLibrary> lib) {
                auto* desc = [MTLRenderPipelineDescriptor new];
                desc.label = @"Pipeline_State";
                desc.vertexFunction = dm61Fixture::makeSpecializedPairFn(lib, @"uber_vertex", vsVals);
                desc.fragmentFunction = dm61Fixture::makeSpecializedPairFn(lib, @"fill_color", fsVals);
                desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                return desc;
            };

            NSError* err = nil;
            MTLRenderPipelineReflection* aRef = nil;
            id<MTLRenderPipelineState> aPso =
                [apple newRenderPipelineStateWithDescriptor:build(aPk) options:reflOpts reflection:&aRef error:&err];
            require(aPso != nil && err == nil && aRef != nil, "dm64 apple uber_vertex + fill_color");

            MTLRenderPipelineReflection* dRef = nil;
            id<MTLRenderPipelineState> dPso =
                [device newRenderPipelineStateWithDescriptor:build(dPk) options:reflOpts reflection:&dRef error:&err];
            require(dPso != nil && err == nil && dRef != nil, "dm64 direct uber_vertex + fill_color");
            dm61Fixture::compareRenderReflection("dm64.pencilkit.uber_vertex_fill_color", dRef, aRef);
        }

        // Sweep PencilKit render pairs and compute kernels!
        struct RenderPair { NSString* vs; NSString* fs; };
        const RenderPair pkPairs[] = {
            {@"uber_vertex", @"uber_fragment"},
            {@"uber_vertex", @"fill_white"},
            {@"uber_vertex", @"blit_fragment"},
            {@"uber_vertex", @"erase_fragment"},
            {@"uber_vertex", @"paper_fragment"},
            {@"uber_vertex", @"alphaToGrayscale"},
            {@"uber_vertex", @"copy_framebuffer_fragment"},
            {@"lines_vertex", @"lines_fragment"},
            {@"paint_vertex", @"paint_fragment"},
            {@"paint_vertex", @"paint_circle_fragment"},
            {@"particle_vertex", @"particle_fragment"},
            {@"sdfPen_vertex", @"sdfPen_fragment"},
            {@"refineVertexShader", @"refineFragmentShader"},
            {@"pencilShadowVertex", @"pencilShadowFragment"},
            {@"shadowBlurVertex", @"shadowBlurFragment"},
            {@"shadowProjectVertex", @"shadowProjectFragment"},
            {@"sixChannelBlend_vertex", @"sixChannelBlend_fragment"},
            {@"sixChannelBlend_vertex", @"sixChannelBlend_copyToCanvas"},
        };
        unsigned pkRenderCompiled = 1; // uber_vertex + fill_color above
        for (const auto& pair : pkPairs) {
            id<MTLFunction> dRawVs = [dPk newFunctionWithName:pair.vs];
            id<MTLFunction> dRawFs = [dPk newFunctionWithName:pair.fs];
            if (!dRawVs || !dRawFs)
                continue;
            auto* vsVals = dm61Fixture::zeroRequiredConstantsFromApple(dRawVs);
            auto* fsVals = dm61Fixture::zeroRequiredConstantsFromApple(dRawFs);
            id<MTLFunction> dVs = dm61Fixture::makeSpecializedPairFn(dPk, pair.vs, vsVals);
            id<MTLFunction> aVs = dm61Fixture::makeSpecializedPairFn(aPk, pair.vs, vsVals);
            id<MTLFunction> dFs = dm61Fixture::makeSpecializedPairFn(dPk, pair.fs, fsVals);
            id<MTLFunction> aFs = dm61Fixture::makeSpecializedPairFn(aPk, pair.fs, fsVals);
            MTLVertexDescriptor* vd = dm61Fixture::vertexDescriptorFromAppleVS(dVs);

            auto build = [&](id<MTLFunction> vs, id<MTLFunction> fs) {
                auto* desc = [MTLRenderPipelineDescriptor new];
                desc.label = [NSString stringWithFormat:@"dm64.pk.%@.%@", pair.vs, pair.fs];
                desc.vertexFunction = vs;
                desc.fragmentFunction = fs;
                desc.vertexDescriptor = vd;
                desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                return desc;
            };

            NSError* aErr = nil;
            MTLRenderPipelineReflection* aRef = nil;
            id<MTLRenderPipelineState> aPso =
                [apple newRenderPipelineStateWithDescriptor:build(aVs, aFs) options:reflOpts reflection:&aRef error:&aErr];
            if (!aPso)
                continue;

            NSError* dErr = nil;
            MTLRenderPipelineReflection* dRef = nil;
            id<MTLRenderPipelineState> dPso =
                [device newRenderPipelineStateWithDescriptor:build(dVs, dFs) options:reflOpts reflection:&dRef error:&dErr];
            if (!dPso || dErr || !dRef) {
                fprintf(stderr, "dm64 direct failed on PencilKit %s+%s: %s\n",
                        pair.vs.UTF8String, pair.fs.UTF8String,
                        dErr ? dErr.localizedDescription.UTF8String : "(nil)");
            }
            require(dPso != nil && dErr == nil && dRef != nil, "dm64 PencilKit render pair compile + reflect");
            dm61Fixture::compareRenderReflection(
                std::string("dm64.pk.") + pair.vs.UTF8String + "_" + pair.fs.UTF8String, dRef, aRef);
            ++pkRenderCompiled;
        }

        unsigned pkComputeCompiled = 0;
        for (NSString* fnName in [aPk.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
            id<MTLFunction> dRaw = [dPk newFunctionWithName:fnName];
            if (!dRaw || dRaw.functionType != MTLFunctionTypeKernel)
                continue;
            auto* vals = dm61Fixture::zeroRequiredConstantsFromApple(dRaw);
            auto* dDesc = [MTLComputePipelineDescriptor new];
            dDesc.computeFunction = dm61Fixture::makeSpecializedPairFn(dPk, fnName, vals);
            auto* aDesc = [MTLComputePipelineDescriptor new];
            aDesc.computeFunction = dm61Fixture::makeSpecializedPairFn(aPk, fnName, vals);

            NSError* aErr = nil;
            MTLComputePipelineReflection* aRef = nil;
            id<MTLComputePipelineState> aPso =
                [apple newComputePipelineStateWithDescriptor:aDesc options:reflOpts reflection:&aRef error:&aErr];
            if (!aPso)
                continue;

            NSError* dErr = nil;
            MTLComputePipelineReflection* dRef = nil;
            id<MTLComputePipelineState> dPso =
                [device newComputePipelineStateWithDescriptor:dDesc options:reflOpts reflection:&dRef error:&dErr];
            require(dPso != nil && dErr == nil && dRef != nil, "dm64 PencilKit compute kernel compile + reflect");
            dm61Fixture::compareComputeReflection(std::string("dm64.pk.cs.") + fnName.UTF8String, dRef, aRef);
            ++pkComputeCompiled;
        }
        printf("dm64 PencilKit %u render + %u compute pipelines compiled & reflected identically\n",
               pkRenderCompiled, pkComputeCompiled);
    }

    if (access(kFreeformPath, R_OK) == 0) {
        id<MTLLibrary> dFf = library(device, kFreeformPath);
        id<MTLLibrary> aFf = library(apple, kFreeformPath);
        require(dFf && aFf, "dm64 load Freeform metallib");

        struct RenderPair { NSString* vs; NSString* fs; };
        const RenderPair ffPairs[] = {
            {@"CRLMetalShaderDefaultTexture_VertexShader", @"CRLMetalShaderDefaultTexture_FragmentShader"},
            {@"CRLMetalShaderDefaultTexture_VertexShader", @"CRLMetalShaderDefaultOpacityTexture_FragmentShader"},
            {@"CRLMetalShaderDefaultTexture_VertexShader", @"CRLMetalShaderDefaultTextureAndColor_FragmentShader"},
            {@"brushStrokeVertexShader", @"brushStrokeFragmentShader"},
        };
        unsigned ffRenderCompiled = 0;
        for (const auto& pair : ffPairs) {
            auto build = [&](id<MTLLibrary> lib) {
                auto* desc = [MTLRenderPipelineDescriptor new];
                desc.label = [NSString stringWithFormat:@"dm64.ff.%@.%@", pair.vs, pair.fs];
                desc.vertexFunction = [lib newFunctionWithName:pair.vs];
                desc.fragmentFunction = [lib newFunctionWithName:pair.fs];
                desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                return desc;
            };
            NSError* err = nil;
            MTLRenderPipelineReflection* aRef = nil;
            id<MTLRenderPipelineState> aPso =
                [apple newRenderPipelineStateWithDescriptor:build(aFf) options:reflOpts reflection:&aRef error:&err];
            require(aPso != nil && err == nil && aRef != nil, "dm64 apple Freeform render pair");

            MTLRenderPipelineReflection* dRef = nil;
            id<MTLRenderPipelineState> dPso =
                [device newRenderPipelineStateWithDescriptor:build(dFf) options:reflOpts reflection:&dRef error:&err];
            require(dPso != nil && err == nil && dRef != nil, "dm64 direct Freeform render pair");
            dm61Fixture::compareRenderReflection(
                std::string("dm64.ff.") + pair.vs.UTF8String + "_" + pair.fs.UTF8String, dRef, aRef);
            ++ffRenderCompiled;
        }

        // Freeform compute kernel: CRLShaderFunctionBilinearResample
        {
            auto* dDesc = [MTLComputePipelineDescriptor new];
            dDesc.computeFunction = [dFf newFunctionWithName:@"CRLShaderFunctionBilinearResample"];
            auto* aDesc = [MTLComputePipelineDescriptor new];
            aDesc.computeFunction = [aFf newFunctionWithName:@"CRLShaderFunctionBilinearResample"];

            NSError* err = nil;
            MTLComputePipelineReflection* aRef = nil;
            id<MTLComputePipelineState> aPso =
                [apple newComputePipelineStateWithDescriptor:aDesc options:reflOpts reflection:&aRef error:&err];
            require(aPso != nil && err == nil && aRef != nil, "dm64 apple CRLShaderFunctionBilinearResample");

            MTLComputePipelineReflection* dRef = nil;
            id<MTLComputePipelineState> dPso =
                [device newComputePipelineStateWithDescriptor:dDesc options:reflOpts reflection:&dRef error:&err];
            require(dPso != nil && err == nil && dRef != nil, "dm64 direct CRLShaderFunctionBilinearResample");
            dm61Fixture::compareComputeReflection("dm64.ff.CRLShaderFunctionBilinearResample", dRef, aRef);
        }
        printf("dm64 Freeform %u render + 1 compute pipelines compiled & reflected identically\n",
               ffRenderCompiled);
    }
}

} // namespace dm64Fixture

static void dm64(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    require(apple != nil, "dm64 system MTLDevice");
    dm64Fixture::runSyntheticPackedVectorParity(device, apple);
    dm64Fixture::runFreeformAndPencilKitParity(device, apple);
    puts("dm64 packed vector ABI & Freeform/PencilKit parity passed");
}
