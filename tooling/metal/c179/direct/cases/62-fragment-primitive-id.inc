// Case dm-62: Fragment [[primitive_id]] hardware varying linkage on A830 and
// Weather custom_mesh_vert + WeatherV136DefaultBackground_shader_227 pipeline parity.

namespace dm62Fixture {

static NSString* const kPrimIdMsl = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VIn {
    float2 pos [[attribute(0)]];
    uint   tag [[attribute(1)]];
};

struct VOut {
    float4 position [[position]];
    float2 uv;
    uint   tag [[flat]];
};

struct Params {
    float4 scaleBias;
    uint   baseOffset;
};

vertex VOut primid_vs(VIn vin [[stage_in]],
                      constant Params& params [[buffer(0)]])
{
    VOut o;
    o.position = float4(vin.pos * params.scaleBias.xy + params.scaleBias.zw, 0.0, 1.0);
    o.uv = vin.pos * 0.5 + 0.5;
    o.tag = vin.tag + params.baseOffset;
    return o;
}

fragment float4 primid_fs(VOut in [[stage_in]],
                          uint pid [[primitive_id]],
                          constant Params& params [[buffer(0)]],
                          device uint* primOut [[buffer(1)]])
{
    primOut[pid & 3u] = pid + 1u;
    float p = float(pid + in.tag + params.baseOffset) * 0.125f;
    return float4(in.uv.x, in.uv.y, p, 1.0f);
}
)MSL";

static void runSyntheticPrimId(id<MTLDevice> device, id<MTLDevice> apple)
{
    const auto statsBefore = readStats();

    NSError* err = nil;
    auto* opts = [MTLCompileOptions new];
    id<MTLLibrary> dLib = [device newLibraryWithSource:kPrimIdMsl options:opts error:&err];
    require(dLib != nil && err == nil, "dm62 direct newLibraryWithSource");
    id<MTLLibrary> aLib = [apple newLibraryWithSource:kPrimIdMsl options:opts error:&err];
    require(aLib != nil && err == nil, "dm62 apple newLibraryWithSource");

    auto buildDesc = [](id<MTLLibrary> lib) {
        auto* vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 4;
        vd.attributes[1].format = MTLVertexFormatUInt;
        vd.attributes[1].offset = 8;
        vd.attributes[1].bufferIndex = 4;
        vd.layouts[4].stride = 16;
        vd.layouts[4].stepFunction = MTLVertexStepFunctionPerVertex;

        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"dm62.primid.render";
        desc.vertexFunction = [lib newFunctionWithName:@"primid_vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"primid_fs"];
        desc.vertexDescriptor = vd;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        return desc;
    };

    const MTLPipelineOption reflOpts = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
    MTLRenderPipelineReflection* aRef = nil;
    id<MTLRenderPipelineState> aPso =
        [apple newRenderPipelineStateWithDescriptor:buildDesc(aLib) options:reflOpts reflection:&aRef error:&err];
    require(aPso != nil && err == nil && aRef != nil, "dm62 apple primid pipeline");

    MTLRenderPipelineReflection* dRef = nil;
    id<MTLRenderPipelineState> dPso =
        [device newRenderPipelineStateWithDescriptor:buildDesc(dLib) options:reflOpts reflection:&dRef error:&err];
    require(dPso != nil && err == nil && dRef != nil, "dm62 direct primid pipeline");
    dm61Fixture::compareRenderReflection("dm62.synthetic", dRef, aRef);

    // Encode both non-indexed and indexed triangle draws reading [[primitive_id]] in FS.
    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:32
                                                                      height:32
                                                                   mipmapped:NO];
    texDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> colorTex = [device newTextureWithDescriptor:texDesc];
    require(colorTex != nil, "dm62 render target texture");

    struct Vertex { float x, y; uint32_t tag, pad; };
    const Vertex verts[9] = {
        {-0.9f, -0.9f, 1, 0}, {-0.3f, -0.9f, 1, 0}, {-0.6f, -0.3f, 1, 0},
        {-0.2f, -0.9f, 2, 0}, { 0.4f, -0.9f, 2, 0}, { 0.1f, -0.3f, 2, 0},
        { 0.3f,  0.1f, 3, 0}, { 0.9f,  0.1f, 3, 0}, { 0.6f,  0.8f, 3, 0},
    };
    const uint16_t indices[6] = {0, 1, 2, 3, 4, 5};
    struct Params { float sx, sy, bx, by; uint32_t baseOffset, p0, p1, p2; };
    const Params params = {1.0f, 1.0f, 0.0f, 0.0f, 7u, 0, 0, 0};

    id<MTLBuffer> vbuf = [device newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [device newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
    id<MTLBuffer> pbuf = [device newBufferWithBytes:&params length:sizeof(params) options:MTLResourceStorageModeShared];
    id<MTLBuffer> obuf = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    require(vbuf && ibuf && pbuf && obuf, "dm62 draw buffers");

    auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = colorTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    require(enc != nil, "dm62 render encoder");
    [enc setRenderPipelineState:dPso];
    [enc setVertexBuffer:pbuf offset:0 atIndex:0];
    [enc setVertexBuffer:vbuf offset:0 atIndex:4];
    [enc setFragmentBuffer:pbuf offset:0 atIndex:0];
    [enc setFragmentBuffer:obuf offset:0 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:9];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                    indexCount:6
                     indexType:MTLIndexTypeUInt16
                   indexBuffer:ibuf
             indexBufferOffset:0];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil, "dm62 command buffer completed");
    const auto statsAfter = readStats();
    require(statsAfter.renders >= statsBefore.renders + 1 && statsAfter.draws >= statsBefore.draws + 2,
            "dm62 rendered non-indexed and indexed primitive_id draws");
}

static MTLLinkedFunctions* linkedVisibleApiFunctions(id<MTLLibrary> vfxLib, id<MTLLibrary> appleVfxLib)
{
    auto* fns = [NSMutableArray<id<MTLFunction>> array];
    for (NSString* fnName in [appleVfxLib.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
        if (![fnName hasPrefix:@"vfx::api"])
            continue;
        id<MTLFunction> aRaw = [appleVfxLib newFunctionWithName:fnName];
        if (!aRaw || aRaw.functionType != MTLFunctionTypeVisible)
            continue;
        auto* vals = dm61Fixture::zeroRequiredConstantsFromApple(aRaw);
        id<MTLFunction> fn = dm61Fixture::makeSpecializedPairFn(vfxLib, fnName, vals);
        if (fn)
            [fns addObject:fn];
    }
    auto* linked = [MTLLinkedFunctions linkedFunctions];
    linked.functions = fns;
    return linked;
}

static MTLFunctionConstantValues* customMeshVertConstants(id<MTLFunction> appleRawVs)
{
    auto* vals = [MTLFunctionConstantValues new];
    bool f = false, t = true;
    for (NSString* key in appleRawVs.functionConstantsDictionary) {
        MTLFunctionConstant* c = appleRawVs.functionConstantsDictionary[key];
        if (!c.required)
            continue;
        const bool on = [key hasPrefix:@"has_vertex_"] || [key isEqualToString:@"enable_per_vertex_color"];
        [vals setConstantValue:(on ? &t : &f) type:c.type atIndex:c.index];
    }
    return vals;
}

static void runWeatherPrimitiveIdPipelines(id<MTLDevice> device, id<MTLDevice> apple)
{
    static constexpr const char* kVfxPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/VFX.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kWeatherUIPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/WeatherUI.framework/Versions/A/Resources/default.metallib";

    if (access(kVfxPath, R_OK) != 0 || access(kWeatherUIPath, R_OK) != 0) {
        puts("dm62 Weather/VFX system metallibs absent on host (skipping Weather pipeline parity)");
        return;
    }

    id<MTLLibrary> dVfx = library(device, kVfxPath);
    id<MTLLibrary> aVfx = library(apple, kVfxPath);
    id<MTLLibrary> dWui = library(device, kWeatherUIPath);
    id<MTLLibrary> aWui = library(apple, kWeatherUIPath);
    require(dVfx && aVfx && dWui && aWui, "dm62 load VFX + WeatherUI metallibs");

    auto* vsVals = customMeshVertConstants([aVfx newFunctionWithName:@"custom_mesh_vert"]);
    id<MTLFunction> aVs = dm61Fixture::makeSpecializedPairFn(aVfx, @"custom_mesh_vert", vsVals);
    id<MTLFunction> dVs = dm61Fixture::makeSpecializedPairFn(dVfx, @"custom_mesh_vert", vsVals);
    require(aVs && dVs, "dm62 specialize custom_mesh_vert");

    MTLVertexDescriptor* vd = dm61Fixture::vertexDescriptorFromAppleVS(aVs);
    require(vd != nil, "dm62 custom_mesh_vert vertex descriptor");

    MTLLinkedFunctions* aLinked = linkedVisibleApiFunctions(aVfx, aVfx);
    MTLLinkedFunctions* dLinked = linkedVisibleApiFunctions(dVfx, aVfx);

    NSString* const kPad1WeatherFs = @"vfx_custom_shader_WeatherV136DefaultBackground_shader_227::vfx_fragment";
    const MTLPipelineOption reflOpts = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;

    unsigned compiledCount = 0;
    bool sawPad1WeatherFs = false;

    for (NSString* fnName in [aWui.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
        if (![fnName hasSuffix:@"::vfx_fragment"])
            continue;
        auto* fsVals = dm61Fixture::zeroRequiredConstantsFromApple([aWui newFunctionWithName:fnName]);
        id<MTLFunction> aFs = dm61Fixture::makeSpecializedPairFn(aWui, fnName, fsVals);
        id<MTLFunction> dFs = dm61Fixture::makeSpecializedPairFn(dWui, fnName, fsVals);
        if (!aFs || aFs.functionType != MTLFunctionTypeFragment)
            continue;

        auto build = [&](id<MTLFunction> vs, id<MTLFunction> fs, MTLLinkedFunctions* linked) {
            auto* desc = [MTLRenderPipelineDescriptor new];
            desc.label = [NSString stringWithFormat:@"dm62.%@", fnName];
            desc.vertexFunction = vs;
            desc.fragmentFunction = fs;
            desc.fragmentLinkedFunctions = linked;
            desc.vertexDescriptor = vd;
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            return desc;
        };

        NSError* aErr = nil;
        MTLRenderPipelineReflection* aRef = nil;
        id<MTLRenderPipelineState> aPso =
            [apple newRenderPipelineStateWithDescriptor:build(aVs, aFs, aLinked)
                                                options:reflOpts
                                             reflection:&aRef
                                                  error:&aErr];
        if (!aPso) {
            // Only shaders compatible with custom_mesh_vert + RGBA16Float are tested here;
            // the pad1 crash shader MUST compile on Apple Metal.
            require(![fnName isEqualToString:kPad1WeatherFs], "dm62 apple must compile WeatherV136DefaultBackground_227");
            continue;
        }

        NSError* dErr = nil;
        MTLRenderPipelineReflection* dRef = nil;
        id<MTLRenderPipelineState> dPso =
            [device newRenderPipelineStateWithDescriptor:build(dVs, dFs, dLinked)
                                                 options:reflOpts
                                              reflection:&dRef
                                                   error:&dErr];
        if (!dPso || dErr || !dRef) {
            fprintf(stderr, "dm62 direct failed on %s: %s\n",
                    fnName.UTF8String, dErr ? dErr.localizedDescription.UTF8String : "(nil error)");
        }
        require(dPso != nil && dErr == nil && dRef != nil, "dm62 direct WeatherUI vfx_fragment compile + reflect");
        dm61Fixture::compareRenderReflection(std::string("dm62.") + fnName.UTF8String, dRef, aRef);

        if ([fnName isEqualToString:kPad1WeatherFs])
            sawPad1WeatherFs = true;
        ++compiledCount;
    }

    require(sawPad1WeatherFs, "dm62 compiled WeatherV136DefaultBackground_shader_227::vfx_fragment");
    printf("dm62 Weather VFX custom_mesh_vert + %u WeatherUI vfx_fragment pipelines compiled & reflected identically\n",
           compiledCount);
}

} // namespace dm62Fixture

static void dm62(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    require(apple != nil, "dm62 system MTLDevice");
    dm62Fixture::runSyntheticPrimId(device, apple);
    dm62Fixture::runWeatherPrimitiveIdPipelines(device, apple);
    puts("dm62 fragment primitive_id parity passed");
}
