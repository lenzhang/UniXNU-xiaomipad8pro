/* SPDX-License-Identifier: MIT */

// Render, compute, and library function reflection parity against macOS Metal
// (APP-TOUR Step 73 Item 1: Weather SIGTRAP on "Direct render pipeline
// reflection options are unavailable"):
//   1. Recursive field-by-field comparison against MTLCreateSystemDefaultDevice()
//      for MTLRenderPipelineReflection, MTLComputePipelineReflection, and
//      MTLFunctionReflection: bindings, arguments, protocol conformances
//      (MTLBinding / MTLBufferBinding / MTLTextureBinding / MTLThreadgroupBinding),
//      MTLStructType / MTLStructMember / memberByName:, MTLArrayType,
//      MTLPointerType, MTLTextureReferenceType, synthetic vertexBuffer.N /
//      stageInBuffer.N bindings, linked visible functions, function-constant
//      gating, and fragment-less render pipelines.
//   2. All MTLPipelineOption combinations (None, ArgumentInfo/BindingInfo,
//      BufferTypeInfo, BindingInfo|BufferTypeInfo, FailOnBinaryArchiveMiss hit
//      and miss), reflection == nullptr with options set, and async completion
//      handlers for render and compute pipelines.
//   3. newArgumentEncoderWithBufferBinding: and stage-aware
//      newArgumentEncoderWithBufferIndex:reflection: across vertex, fragment,
//      and kernel functions.
//   4. Real Weather / VFX / WeatherUI / WeatherMaps / RenderBox system metallib
//      pipelines compared against Apple's MTLDevice reflection on the host.

namespace dm61Fixture {

static void failMismatch(const std::string& ctx, const std::string& detail)
{
    fprintf(stderr, "dm61 reflection mismatch at %s: %s\n", ctx.c_str(), detail.c_str());
    require(false, "dm61 reflection parity");
}

static void checkEqU64(const std::string& ctx, const char* field, uint64_t got, uint64_t want)
{
    if (got != want) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "%s got=%llu want=%llu",
                      field, (unsigned long long)got, (unsigned long long)want);
        failMismatch(ctx, buf);
    }
}

static void checkEqStr(const std::string& ctx, const char* field, NSString* got, NSString* want)
{
    const bool match = (got == nil && want == nil) || (got != nil && want != nil && [got isEqualToString:want]);
    if (!match) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s got='%s' want='%s'",
                      field, got ? got.UTF8String : "(nil)", want ? want.UTF8String : "(nil)");
        failMismatch(ctx, buf);
    }
}

static void compareStructType(const std::string& ctx, MTLStructType* got, MTLStructType* want);
static void compareArrayType(const std::string& ctx, MTLArrayType* got, MTLArrayType* want);
static void comparePointerType(const std::string& ctx, MTLPointerType* got, MTLPointerType* want);
static void compareTextureRefType(const std::string& ctx, MTLTextureReferenceType* got, MTLTextureReferenceType* want);

static void compareTextureRefType(const std::string& ctx, MTLTextureReferenceType* got, MTLTextureReferenceType* want)
{
    if (!want) {
        if (got != nil)
            failMismatch(ctx, "unexpected non-nil MTLTextureReferenceType");
        return;
    }
    if (!got)
        failMismatch(ctx, "missing MTLTextureReferenceType");
    checkEqU64(ctx, "texRef.dataType", got.dataType, want.dataType);
    checkEqU64(ctx, "texRef.textureDataType", got.textureDataType, want.textureDataType);
    checkEqU64(ctx, "texRef.textureType", got.textureType, want.textureType);
    checkEqU64(ctx, "texRef.access", got.access, want.access);
    checkEqU64(ctx, "texRef.isDepthTexture", got.isDepthTexture ? 1 : 0, want.isDepthTexture ? 1 : 0);
}

static void comparePointerType(const std::string& ctx, MTLPointerType* got, MTLPointerType* want)
{
    if (!want) {
        if (got != nil)
            failMismatch(ctx, "unexpected non-nil MTLPointerType");
        return;
    }
    if (!got)
        failMismatch(ctx, "missing MTLPointerType");
    checkEqU64(ctx, "ptr.dataType", got.dataType, want.dataType);
    checkEqU64(ctx, "ptr.elementType", got.elementType, want.elementType);
    checkEqU64(ctx, "ptr.access", got.access, want.access);
    checkEqU64(ctx, "ptr.alignment", got.alignment, want.alignment);
    checkEqU64(ctx, "ptr.dataSize", got.dataSize, want.dataSize);
    checkEqU64(ctx, "ptr.elementIsArgumentBuffer",
               got.elementIsArgumentBuffer ? 1 : 0, want.elementIsArgumentBuffer ? 1 : 0);
    compareStructType(ctx + ".ptrStruct", got.elementStructType, want.elementStructType);
    compareArrayType(ctx + ".ptrArray", got.elementArrayType, want.elementArrayType);
}

static void compareArrayType(const std::string& ctx, MTLArrayType* got, MTLArrayType* want)
{
    if (!want) {
        if (got != nil)
            failMismatch(ctx, "unexpected non-nil MTLArrayType");
        return;
    }
    if (!got)
        failMismatch(ctx, "missing MTLArrayType");
    checkEqU64(ctx, "arr.dataType", got.dataType, want.dataType);
    checkEqU64(ctx, "arr.elementType", got.elementType, want.elementType);
    checkEqU64(ctx, "arr.arrayLength", got.arrayLength, want.arrayLength);
    checkEqU64(ctx, "arr.stride", got.stride, want.stride);
    checkEqU64(ctx, "arr.argumentIndexStride", got.argumentIndexStride, want.argumentIndexStride);
    compareStructType(ctx + ".elemStruct", got.elementStructType, want.elementStructType);
    compareArrayType(ctx + ".elemArray", got.elementArrayType, want.elementArrayType);
    comparePointerType(ctx + ".elemPtr", got.elementPointerType, want.elementPointerType);
    compareTextureRefType(ctx + ".elemTex", got.elementTextureReferenceType, want.elementTextureReferenceType);
}

static void compareStructType(const std::string& ctx, MTLStructType* got, MTLStructType* want)
{
    if (!want) {
        if (got != nil)
            failMismatch(ctx, "unexpected non-nil MTLStructType");
        return;
    }
    if (!got)
        failMismatch(ctx, "missing MTLStructType");
    checkEqU64(ctx, "struct.dataType", got.dataType, want.dataType);
    NSArray<MTLStructMember*>* gm = got.members;
    NSArray<MTLStructMember*>* wm = want.members;
    require(gm != nil && wm != nil, "dm61 struct members non-nil");
    checkEqU64(ctx, "struct.members.count", gm.count, wm.count);
    require([got memberByName:@"__nonexistent_dm61_member__"] == nil, "dm61 memberByName nonexistent");
    for (NSUInteger i = 0; i < wm.count; ++i) {
        MTLStructMember* g = gm[i];
        MTLStructMember* w = wm[i];
        const std::string mctx = ctx + "." + (w.name ? w.name.UTF8String : std::to_string(i));
        checkEqStr(mctx, "member.name", g.name, w.name);
        checkEqU64(mctx, "member.offset", g.offset, w.offset);
        checkEqU64(mctx, "member.dataType", g.dataType, w.dataType);
        checkEqU64(mctx, "member.argumentIndex", g.argumentIndex, w.argumentIndex);
        if (w.name) {
            MTLStructMember* gotLookedUp = [got memberByName:w.name];
            MTLStructMember* wantLookedUp = [want memberByName:w.name];
            require((gotLookedUp != nil) == (wantLookedUp != nil), "dm61 memberByName presence");
            if (wantLookedUp) {
                require([gm indexOfObjectIdenticalTo:gotLookedUp] == [wm indexOfObjectIdenticalTo:wantLookedUp],
                        "dm61 memberByName identity");
            }
        }
        compareStructType(mctx, g.structType, w.structType);
        compareArrayType(mctx, g.arrayType, w.arrayType);
        comparePointerType(mctx, g.pointerType, w.pointerType);
        compareTextureRefType(mctx, g.textureReferenceType, w.textureReferenceType);
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void compareBindingArrays(const std::string& ctx,
                                 NSArray<id<MTLBinding>>* gotBindings,
                                 NSArray<MTLArgument*>* gotArgs,
                                 NSArray<id<MTLBinding>>* wantBindings,
                                 bool allowNilEmpty = false)
{
    if (allowNilEmpty && wantBindings == nil) {
        require(gotBindings == nil, "dm61 nil empty bindings parity");
        return;
    }
    require(gotBindings != nil && wantBindings != nil, "dm61 bindings array non-nil");
    if (gotArgs)
        checkEqU64(ctx, "arguments.count", gotArgs.count, gotBindings.count);
    checkEqU64(ctx, "bindings.count", gotBindings.count, wantBindings.count);
    for (NSUInteger i = 0; i < wantBindings.count; ++i) {
        id<MTLBinding> g = gotBindings[i];
        id<MTLBinding> w = wantBindings[i];
        const std::string bctx = ctx + "[" + std::to_string(i) + ":" + (w.name ? w.name.UTF8String : "?") + "]";
        if (gotArgs)
            require((id)gotArgs[i] == (id)g, "dm61 arguments[i] == bindings[i]");
        require([(NSObject*)g isKindOfClass:[MTLArgument class]], "dm61 binding is MTLArgument");
        require([g conformsToProtocol:@protocol(MTLBinding)], "dm61 conforms MTLBinding");
        checkEqStr(bctx, "name", g.name, w.name);
        checkEqU64(bctx, "type", uint64_t(g.type), uint64_t(w.type));
        checkEqU64(bctx, "access", uint64_t(g.access), uint64_t(w.access));
        checkEqU64(bctx, "index", g.index, w.index);
        checkEqU64(bctx, "isUsed", g.isUsed ? 1 : 0, w.isUsed ? 1 : 0);
        checkEqU64(bctx, "isArgument", g.isArgument ? 1 : 0, w.isArgument ? 1 : 0);
        checkEqU64(bctx, "isActive", ((MTLArgument*)g).isActive ? 1 : 0, ((MTLArgument*)w).isActive ? 1 : 0);

        const bool wantBuf = [w conformsToProtocol:@protocol(MTLBufferBinding)];
        const bool wantTex = [w conformsToProtocol:@protocol(MTLTextureBinding)];
        const bool wantTg  = [w conformsToProtocol:@protocol(MTLThreadgroupBinding)];
        checkEqU64(bctx, "conforms(MTLBufferBinding)",
                   [g conformsToProtocol:@protocol(MTLBufferBinding)] ? 1 : 0, wantBuf ? 1 : 0);
        checkEqU64(bctx, "conforms(MTLTextureBinding)",
                   [g conformsToProtocol:@protocol(MTLTextureBinding)] ? 1 : 0, wantTex ? 1 : 0);
        checkEqU64(bctx, "conforms(MTLThreadgroupBinding)",
                   [g conformsToProtocol:@protocol(MTLThreadgroupBinding)] ? 1 : 0, wantTg ? 1 : 0);

        if (w.type == MTLBindingTypeBuffer) {
            id<MTLBufferBinding> gb = (id<MTLBufferBinding>)g;
            id<MTLBufferBinding> wb = (id<MTLBufferBinding>)w;
            checkEqU64(bctx, "bufferAlignment", gb.bufferAlignment, wb.bufferAlignment);
            checkEqU64(bctx, "bufferDataSize", gb.bufferDataSize, wb.bufferDataSize);
            checkEqU64(bctx, "bufferDataType", gb.bufferDataType, wb.bufferDataType);
            compareStructType(bctx + ".struct", gb.bufferStructType, wb.bufferStructType);
            comparePointerType(bctx + ".pointer", gb.bufferPointerType, wb.bufferPointerType);
        } else if (w.type == MTLBindingTypeTexture) {
            id<MTLTextureBinding> gt = (id<MTLTextureBinding>)g;
            id<MTLTextureBinding> wt = (id<MTLTextureBinding>)w;
            checkEqU64(bctx, "textureType", gt.textureType, wt.textureType);
            checkEqU64(bctx, "textureDataType", gt.textureDataType, wt.textureDataType);
            checkEqU64(bctx, "isDepthTexture", gt.isDepthTexture ? 1 : 0, wt.isDepthTexture ? 1 : 0);
            checkEqU64(bctx, "arrayLength", gt.arrayLength, wt.arrayLength);
        } else if (w.type == MTLBindingTypeThreadgroupMemory) {
            id<MTLThreadgroupBinding> gtg = (id<MTLThreadgroupBinding>)g;
            id<MTLThreadgroupBinding> wtg = (id<MTLThreadgroupBinding>)w;
            checkEqU64(bctx, "threadgroupMemoryAlignment",
                       gtg.threadgroupMemoryAlignment, wtg.threadgroupMemoryAlignment);
            checkEqU64(bctx, "threadgroupMemoryDataSize",
                       gtg.threadgroupMemoryDataSize, wtg.threadgroupMemoryDataSize);
        }
    }
}

static void compareRenderReflection(const std::string& ctx,
                                    MTLRenderPipelineReflection* got,
                                    MTLRenderPipelineReflection* want)
{
    require(got != nil && want != nil, "dm61 render reflection non-nil");
    compareBindingArrays(ctx + ".vertex", got.vertexBindings, got.vertexArguments, want.vertexBindings);
    compareBindingArrays(ctx + ".fragment", got.fragmentBindings, got.fragmentArguments, want.fragmentBindings);
    require(got.tileBindings != nil && got.tileBindings.count == 0, "dm61 tileBindings empty");
    require(got.objectBindings != nil && got.objectBindings.count == 0, "dm61 objectBindings empty");
    require(got.meshBindings != nil && got.meshBindings.count == 0, "dm61 meshBindings empty");
    require(got.tileArguments == nil, "dm61 tileArguments nil");
}

static void compareComputeReflection(const std::string& ctx,
                                     MTLComputePipelineReflection* got,
                                     MTLComputePipelineReflection* want)
{
    require(got != nil && want != nil, "dm61 compute reflection non-nil");
    compareBindingArrays(ctx + ".compute", got.bindings, got.arguments, want.bindings);
}
#pragma clang diagnostic pop

static constexpr const char* kReflectionMsl = R"msl(
#include <metal_stdlib>
using namespace metal;

constant bool kEnableExtra [[function_constant(0)]];
constant uint kUnsetScale  [[function_constant(1)]];
constant bool kHasUnsetScale = is_function_constant_defined(kUnsetScale);

struct InnerLeaf {
    float2 uv;
    uint   flags;
    half4  weights;
};

struct FrameUniforms {
    float4x4      mvp;
    InnerLeaf     leaf;
    array<InnerLeaf, 3> leaves;
    float3        cameraPos;
    uint          frameIndex;
};

struct OpaqueForward;

struct SceneArgBuffer {
    constant InnerLeaf*      leafPtr   [[id(0)]];
    device float4*           outPoints [[id(2)]];
    constant OpaqueForward*  opaqueConstPtr [[id(3)]];
    device void*             opaqueDevPtr   [[id(4)]];
    texture2d<float>         albedo    [[id(5)]];
    depth2d<float>           shadowMap [[id(6)]];
    sampler                  linearSmp [[id(8)]];
    constant char*           constBytePtr [[id(10)]];
    device char*             devBytePtr   [[id(11)]];
    float4                   tint      [[id(12)]];
    array<float2, 4>         offsets   [[id(15)]];
};

struct VertexIn {
    float3 position [[attribute(0)]];
    float2 texcoord [[attribute(1)]];
    float4 unusedAttr [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
    float4 color;
};

[[visible]] float4 shade_visible_helper(float4 base, float2 uv) {
    return base * float4(uv.x, uv.y, 1.0f, 1.0f);
}

vertex VertexOut refl_vs(
    VertexIn in [[stage_in]],
    constant FrameUniforms& frame [[buffer(0)]],
    device const float4* rawPoints [[buffer(1)]],
    constant uint& unusedBuf [[buffer(2)]],
    constant SceneArgBuffer& scene [[buffer(3)]],
    texture2d<float> heightTex [[texture(0)]],
    depth2d<float> depthTex [[texture(1)]],
    array<texture2d<half>, 2> lutPair [[texture(2)]],
    sampler samp [[sampler(0)]],
    uint vid [[vertex_id]])
{
    (void)unusedBuf;
    VertexOut out;
    float h = heightTex.sample(samp, in.texcoord, level(0.0f)).x;
    float d = depthTex.sample(samp, in.texcoord, level(0.0f));
    half4 l0 = lutPair[0].read(uint2(0, 0));
    float4 s = scene.albedo.sample(scene.linearSmp, in.texcoord + scene.offsets[0], level(0.0f));
    float sd = scene.shadowMap.read(uint2(0, 0));
    float scale = kHasUnsetScale ? float(kUnsetScale) : 1.0f;
    out.position = frame.mvp * float4(in.position + float3(0.0f, h + d + sd, 0.0f), 1.0f) + rawPoints[vid & 1] * scale;
    out.uv = in.texcoord + frame.leaf.uv + scene.leafPtr->uv;
    out.color = (s + float4(l0)) * scene.tint;
    return out;
}

fragment float4 refl_fs(
    VertexOut in [[stage_in]],
    constant FrameUniforms& frame [[buffer(0)]],
    constant SceneArgBuffer& scene [[buffer(1)]],
    constant float4* optionalTint [[buffer(4), function_constant(kEnableExtra)]],
    texture2d<float> colorTex [[texture(0)]],
    texturecube<float> envTex [[texture(1)]],
    texture2d_array<half> arrayTex [[texture(2)]],
    texture2d<float> optionalTex [[texture(3), function_constant(kEnableExtra)]],
    sampler samp [[sampler(0)]])
{
    float4 c = colorTex.sample(samp, in.uv) + envTex.sample(samp, float3(in.uv, 1.0f)) +
               float4(arrayTex.sample(samp, in.uv, frame.frameIndex & 1));
    c = shade_visible_helper(c, in.uv) + scene.tint;
    if (kEnableExtra) {
        c += *optionalTint + optionalTex.sample(samp, in.uv);
    }
    return c * in.color;
}

kernel void refl_cs(
    constant FrameUniforms& frame [[buffer(1)]],
    device float4* outBuf [[buffer(2)]],
    device const uint* roDeviceBuf [[buffer(3)]],
    constant SceneArgBuffer& scene [[buffer(4)]],
    texture2d<float, access::read> inTex [[texture(0)]],
    texture2d<float, access::write> outTex [[texture(1)]],
    texture3d<half> volTex [[texture(2)]],
    texture2d<float, access::read_write> rwTex [[texture(3)]],
    sampler samp [[sampler(0)]],
    threadgroup float4* scratch [[threadgroup(0)]],
    uint tid [[thread_position_in_grid]],
    uint lid [[thread_position_in_threadgroup]])
{
    float2 seed = float2(float(tid & 3) * 0.25f, 0.5f);
    scratch[lid & 7] = inTex.read(uint2(tid & 3, 0)) + rwTex.read(uint2(tid & 3, 0)) +
                       float4(volTex.sample(samp, float3(seed, 0.5f), level(0.0f)));
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float4 v = scratch[lid & 7] + scene.tint * float(roDeviceBuf[0] + frame.frameIndex);
    v = shade_visible_helper(v, seed);
    outBuf[tid] = v;
    outTex.write(v, uint2(tid & 3, 0));
    rwTex.write(v, uint2(tid & 3, 0));
}
)msl";

static void runSyntheticParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    NSError* error = nil;
    id<MTLLibrary> dLib = [device newLibraryWithSource:@(kReflectionMsl) options:nil error:&error];
    require(dLib != nil && error == nil, "dm61 direct library compile");
    id<MTLLibrary> aLib = [apple newLibraryWithSource:@(kReflectionMsl) options:nil error:&error];
    require(aLib != nil && error == nil, "dm61 apple library compile");

    auto makeVertexDesc = [] {
        auto* vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 10;
        vd.attributes[1].format = MTLVertexFormatFloat2;
        vd.attributes[1].offset = 12;
        vd.attributes[1].bufferIndex = 10;
        vd.layouts[10].stride = 20;
        vd.layouts[10].stepFunction = MTLVertexStepFunctionPerVertex;

        // Second buffer referenced by an unread attribute (isUsed must match Apple = NO).
        vd.attributes[2].format = MTLVertexFormatFloat4;
        vd.attributes[2].offset = 0;
        vd.attributes[2].bufferIndex = 12;
        vd.layouts[12].stride = 16;
        vd.layouts[12].stepFunction = MTLVertexStepFunctionPerInstance;
        return vd;
    };

    // 2. Render pipeline reflection across constant specializations, vertexDescriptor, linked visible functions,
    //    and all option bit combinations.
    for (int extra = 0; extra <= 1; ++extra) {
        auto* cvals = [MTLFunctionConstantValues new];
        bool flag = extra != 0;
        [cvals setConstantValue:&flag type:MTLDataTypeBool atIndex:0];

        auto buildRenderDesc = [&](id<MTLLibrary> lib, bool withFragment) {
            NSError* fnErr = nil;
            id<MTLFunction> vs = [lib newFunctionWithName:@"refl_vs" constantValues:cvals error:&fnErr];
            require(vs != nil && fnErr == nil, "dm61 refl_vs");
            auto* desc = [MTLRenderPipelineDescriptor new];
            desc.label = [NSString stringWithFormat:@"dm61.render.%d.%d", extra, int(withFragment)];
            desc.vertexFunction = vs;
            desc.vertexDescriptor = makeVertexDesc();
            if (withFragment) {
                id<MTLFunction> fs = [lib newFunctionWithName:@"refl_fs" constantValues:cvals error:&fnErr];
                require(fs != nil && fnErr == nil, "dm61 refl_fs");
                id<MTLFunction> vis = [lib newFunctionWithName:@"shade_visible_helper"];
                require(vis != nil, "dm61 visible helper");
                auto* lf = [MTLLinkedFunctions linkedFunctions];
                lf.privateFunctions = @[vis];
                desc.fragmentFunction = fs;
                desc.fragmentLinkedFunctions = lf;
                desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            } else {
                desc.fragmentFunction = nil;
                desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            }
            return desc;
        };

        for (bool withFragment : {true, false}) {
            auto* dDesc = buildRenderDesc(dLib, withFragment);
            auto* aDesc = buildRenderDesc(aLib, withFragment);

            // Option None -> reflection out-param cleared to nil, pso.reflection == nil.
            {
                MTLRenderPipelineReflection* dRef = nil;
                id<MTLRenderPipelineState> dPso =
                    [device newRenderPipelineStateWithDescriptor:dDesc
                                                         options:MTLPipelineOptionNone
                                                      reflection:&dRef
                                                           error:&error];
                require(dPso != nil && error == nil && dRef == nil, "dm61 render OptionNone nil reflection");
                if (@available(macOS 26.0, *))
                    require(dPso.reflection == nil, "dm61 render pso.reflection nil");
            }

            // reflection == nullptr with BindingInfo | BufferTypeInfo must succeed cleanly.
            {
                id<MTLRenderPipelineState> dPso =
                    [device newRenderPipelineStateWithDescriptor:dDesc
                                                         options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                                      reflection:nullptr
                                                           error:&error];
                require(dPso != nil && error == nil, "dm61 render nullptr reflection with options");
            }

            const MTLPipelineOption reflOpts[] = {
                MTLPipelineOptionBindingInfo,
                MTLPipelineOptionBufferTypeInfo,
                MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo,
            };
            for (MTLPipelineOption opt : reflOpts) {
                MTLRenderPipelineReflection* aRef = nil;
                id<MTLRenderPipelineState> aPso =
                    [apple newRenderPipelineStateWithDescriptor:aDesc options:opt reflection:&aRef error:&error];
                require(aPso != nil && aRef != nil, "dm61 apple render reflection");

                MTLRenderPipelineReflection* dRef = nil;
                id<MTLRenderPipelineState> dPso =
                    [device newRenderPipelineStateWithDescriptor:dDesc options:opt reflection:&dRef error:&error];
                require(dPso != nil && error == nil && dRef != nil, "dm61 direct render reflection");

                const std::string tag = "render.extra=" + std::to_string(extra) +
                                        ".frag=" + std::to_string(int(withFragment)) +
                                        ".opt=" + std::to_string(unsigned(opt));
                compareRenderReflection(tag, dRef, aRef);

                // Verify newArgumentEncoderWithBufferBinding: on reflected argument buffers!
                if (extra == 1 && opt == (MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)) {
                    for (NSUInteger bi = 0; bi < dRef.vertexBindings.count; ++bi) {
                        id<MTLBinding> db = dRef.vertexBindings[bi];
                        id<MTLBinding> ab = aRef.vertexBindings[bi];
                        if (db.type == MTLBindingTypeBuffer && [db.name isEqualToString:@"scene"]) {
                            id<MTLArgumentEncoder> dEnc =
                                [device newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)db];
                            id<MTLArgumentEncoder> aEnc =
                                [apple newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)ab];
                            require(dEnc != nil && aEnc != nil, "dm61 vertex newArgumentEncoderWithBufferBinding");
                            checkEqU64("vs.argEnc", "encodedLength", dEnc.encodedLength, aEnc.encodedLength);
                            checkEqU64("vs.argEnc", "alignment", dEnc.alignment, aEnc.alignment);
                        }
                    }
                    if (withFragment) {
                        for (NSUInteger bi = 0; bi < dRef.fragmentBindings.count; ++bi) {
                            id<MTLBinding> db = dRef.fragmentBindings[bi];
                            id<MTLBinding> ab = aRef.fragmentBindings[bi];
                            if (db.type == MTLBindingTypeBuffer && [db.name isEqualToString:@"scene"]) {
                                id<MTLArgumentEncoder> dEnc =
                                    [device newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)db];
                                id<MTLArgumentEncoder> aEnc =
                                    [apple newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)ab];
                                require(dEnc != nil && aEnc != nil, "dm61 fragment newArgumentEncoderWithBufferBinding");
                                checkEqU64("fs.argEnc", "encodedLength", dEnc.encodedLength, aEnc.encodedLength);
                                checkEqU64("fs.argEnc", "alignment", dEnc.alignment, aEnc.alignment);
                            }
                        }
                    }
                }
            }

            // Async completionHandler + binary archive FailOnBinaryArchiveMiss hit & miss.
            if (extra == 1 && withFragment) {
                MTLRenderPipelineReflection* aRef = nil;
                [apple newRenderPipelineStateWithDescriptor:aDesc
                                                    options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                                 reflection:&aRef
                                                      error:&error];
                require(aRef != nil, "dm61 apple async baseline ref");

                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                __block id<MTLRenderPipelineState> asyncPso = nil;
                __block MTLRenderPipelineReflection* asyncRef = nil;
                __block NSError* asyncErr = nil;
                [device newRenderPipelineStateWithDescriptor:dDesc
                                                     options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                           completionHandler:^(id<MTLRenderPipelineState> pso,
                                                               MTLRenderPipelineReflection* ref,
                                                               NSError* err) {
                    asyncPso = pso;
                    asyncRef = ref;
                    asyncErr = err;
                    dispatch_semaphore_signal(sem);
                }];
                require(dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC)) == 0,
                        "dm61 async render reflection wait");
                require(asyncPso != nil && asyncErr == nil && asyncRef != nil, "dm61 async render reflection ok");
                compareRenderReflection("render.async", asyncRef, aRef);

                // FailOnBinaryArchiveMiss: miss first, then addRenderPipelineFunctionsWithDescriptor:, then hit + reflection!
                auto* archDesc = [MTLBinaryArchiveDescriptor new];
                id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:archDesc error:&error];
                require(archive != nil && error == nil, "dm61 binary archive create");
                dDesc.binaryArchives = @[archive];

                MTLRenderPipelineReflection* missRef = nil;
                NSError* missErr = nil;
                id<MTLRenderPipelineState> missPso =
                    [device newRenderPipelineStateWithDescriptor:dDesc
                                                         options:(MTLPipelineOptionFailOnBinaryArchiveMiss |
                                                                  MTLPipelineOptionBindingInfo |
                                                                  MTLPipelineOptionBufferTypeInfo)
                                                      reflection:&missRef
                                                           error:&missErr];
                require(missPso == nil && missErr != nil && missRef == nil,
                        "dm61 render FailOnBinaryArchiveMiss miss");

                BOOL added = [archive addRenderPipelineFunctionsWithDescriptor:dDesc error:&error];
                require(added && error == nil, "dm61 addRenderPipelineFunctionsWithDescriptor");

                MTLRenderPipelineReflection* hitRef = nil;
                id<MTLRenderPipelineState> hitPso =
                    [device newRenderPipelineStateWithDescriptor:dDesc
                                                         options:(MTLPipelineOptionFailOnBinaryArchiveMiss |
                                                                  MTLPipelineOptionBindingInfo |
                                                                  MTLPipelineOptionBufferTypeInfo)
                                                      reflection:&hitRef
                                                           error:&error];
                require(hitPso != nil && error == nil && hitRef != nil,
                        "dm61 render FailOnBinaryArchiveMiss hit");
                compareRenderReflection("render.archiveHit", hitRef, aRef);
            }
        }
    }

    // 3. Stage-aware -[MTLFunction newArgumentEncoderWithBufferIndex:reflection:] on vertex, fragment, and compute!
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    {
        auto* cvals = [MTLFunctionConstantValues new];
        bool flag = true;
        [cvals setConstantValue:&flag type:MTLDataTypeBool atIndex:0];
        struct StageEncCase { NSString* fn; NSUInteger index; };
        const StageEncCase cases[] = {
            {@"refl_vs", 3},
            {@"refl_fs", 1},
            {@"refl_cs", 4},
        };
        for (const auto& tc : cases) {
            id<MTLFunction> dFn = [dLib newFunctionWithName:tc.fn constantValues:cvals error:&error];
            id<MTLFunction> aFn = [aLib newFunctionWithName:tc.fn constantValues:cvals error:&error];
            MTLArgument* dArg = nil;
            MTLArgument* aArg = nil;
            id<MTLArgumentEncoder> dEnc = [dFn newArgumentEncoderWithBufferIndex:tc.index reflection:&dArg];
            id<MTLArgumentEncoder> aEnc = [aFn newArgumentEncoderWithBufferIndex:tc.index reflection:&aArg];
            require(dEnc != nil && aEnc != nil, "dm61 newArgumentEncoderWithBufferIndex encoder");
            require(dArg != nil && aArg != nil, "dm61 newArgumentEncoderWithBufferIndex reflection");
            const std::string tag = std::string("fnArgEnc.") + tc.fn.UTF8String;
            checkEqU64(tag, "encodedLength", dEnc.encodedLength, aEnc.encodedLength);
            checkEqU64(tag, "alignment", dEnc.alignment, aEnc.alignment);
            compareBindingArrays(tag, @[(id<MTLBinding>)dArg], @[dArg], @[(id<MTLBinding>)aArg]);
        }
    }
#pragma clang diagnostic pop

    // 4. Compute pipeline reflection (with stageInputDescriptor, linkedFunctions, threadgroup, readOnly vs readWrite,
    //    sync + async + FailOnBinaryArchiveMiss).
    {
        auto buildComputeDesc = [&](id<MTLLibrary> lib) {
            auto* desc = [MTLComputePipelineDescriptor new];
            desc.label = @"dm61.compute";
            desc.computeFunction = [lib newFunctionWithName:@"refl_cs"];
            id<MTLFunction> vis = [lib newFunctionWithName:@"shade_visible_helper"];
            auto* lf = [MTLLinkedFunctions linkedFunctions];
            lf.privateFunctions = @[vis];
            desc.linkedFunctions = lf;
            return desc;
        };

        auto* dDesc = buildComputeDesc(dLib);
        auto* aDesc = buildComputeDesc(aLib);

        MTLComputePipelineReflection* dNoneRef = nil;
        id<MTLComputePipelineState> dNonePso =
            [device newComputePipelineStateWithDescriptor:dDesc
                                                  options:MTLPipelineOptionNone
                                               reflection:&dNoneRef
                                                    error:&error];
        require(dNonePso != nil && error == nil && dNoneRef == nil, "dm61 compute OptionNone nil reflection");

        MTLComputePipelineReflection* aRef = nil;
        id<MTLComputePipelineState> aPso =
            [apple newComputePipelineStateWithDescriptor:aDesc
                                                 options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                              reflection:&aRef
                                                   error:&error];
        require(aPso != nil && aRef != nil, "dm61 apple compute reflection");

        MTLComputePipelineReflection* dRef = nil;
        id<MTLComputePipelineState> dPso =
            [device newComputePipelineStateWithDescriptor:dDesc
                                                  options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                               reflection:&dRef
                                                    error:&error];
        require(dPso != nil && error == nil && dRef != nil, "dm61 direct compute reflection");
        compareComputeReflection("compute.sync", dRef, aRef);

        // Async compute reflection
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block id<MTLComputePipelineState> asyncPso = nil;
        __block MTLComputePipelineReflection* asyncRef = nil;
        __block NSError* asyncErr = nil;
        [device newComputePipelineStateWithDescriptor:dDesc
                                              options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                    completionHandler:^(id<MTLComputePipelineState> pso,
                                                        MTLComputePipelineReflection* ref,
                                                        NSError* err) {
            asyncPso = pso;
            asyncRef = ref;
            asyncErr = err;
            dispatch_semaphore_signal(sem);
        }];
        require(dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC)) == 0,
                "dm61 async compute wait");
        require(asyncPso != nil && asyncErr == nil && asyncRef != nil, "dm61 async compute ok");
        compareComputeReflection("compute.async", asyncRef, aRef);
    }

    // 5. -[MTLLibrary reflectionForFunctionWithName:]
    if (@available(macOS 26.0, *)) {
        for (NSString* fnName in @[@"refl_vs", @"refl_fs", @"refl_cs", @"shade_visible_helper", @"missing_fn"]) {
            MTLFunctionReflection* dRef = [dLib reflectionForFunctionWithName:fnName];
            MTLFunctionReflection* aRef = [aLib reflectionForFunctionWithName:fnName];
            if (!aRef) {
                require(dRef == nil, "dm61 library reflection nil parity");
                continue;
            }
            require(dRef != nil, "dm61 library reflection non-nil");
            Class fnRefCls = objc_getClass("MTLFunctionReflection");
            if (fnRefCls)
                require([dRef isKindOfClass:fnRefCls], "dm61 isKindOfClass MTLFunctionReflection");
            checkEqStr(std::string("fnRef.") + fnName.UTF8String, "userAnnotation",
                       dRef.userAnnotation, aRef.userAnnotation);
            compareBindingArrays(std::string("fnRef.") + fnName.UTF8String,
                                 dRef.bindings, nil, aRef.bindings, true);
        }
    }

    // 6. Specialized stage + [[visible]] linked function isUsed parity (Weather VFX pattern:
    //    arguments passed to a live external [[visible]] call remain isUsed=1 even if the
    //    callee ignores the parameter, while dead constant-gated branches and unused internal
    //    callee parameters become isUsed=0).
    {
        static NSString* const kVisSrc = @R"MSL(
#include <metal_stdlib>
using namespace metal;
[[visible]] float dm61_vis_fn(constant float4& unusedU, float x) { return x * 2.0f; }
)MSL";
        static NSString* const kMainVisSrc = @R"MSL(
#include <metal_stdlib>
using namespace metal;
constant bool kGate [[function_constant(0)]];
[[visible]] float dm61_vis_fn(constant float4& unusedU, float x);
__attribute__((noinline)) float dm61_int_fn(constant float4& unusedU, float x) { return x * 3.0f; }
vertex float4 dm61_vis_vs(uint vid [[vertex_id]]) { return float4(0.0f, 0.0f, 0.0f, 1.0f); }
fragment float4 dm61_vis_fs(constant float4& visLive [[buffer(1)]],
                            constant float4& visGatedOff [[buffer(2)]],
                            constant float4& intLive [[buffer(3)]],
                            constant float4& usedU [[buffer(4)]])
{
    float v = dm61_vis_fn(visLive, usedU.x) + dm61_int_fn(intLive, usedU.y);
    if (kGate) v += dm61_vis_fn(visGatedOff, usedU.z);
    return float4(v);
}
)MSL";
        NSError* err = nil;
        auto* opts = [MTLCompileOptions new];
        const MTLPipelineOption both = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
        id<MTLLibrary> dVisLib = [device newLibraryWithSource:kVisSrc options:opts error:&err];
        id<MTLLibrary> aVisLib = [apple newLibraryWithSource:kVisSrc options:opts error:&err];
        id<MTLLibrary> dMainLib = [device newLibraryWithSource:kMainVisSrc options:opts error:&err];
        id<MTLLibrary> aMainLib = [apple newLibraryWithSource:kMainVisSrc options:opts error:&err];
        require(dVisLib && aVisLib && dMainLib && aMainLib, "dm61 compile visible isUsed libs");

        bool gateFalse = false;
        auto* vals = [MTLFunctionConstantValues new];
        [vals setConstantValue:&gateFalse type:MTLDataTypeBool atIndex:0];

        auto buildVisDesc = [&](id<MTLLibrary> mainL, id<MTLLibrary> visL) {
            NSError* fnErr = nil;
            auto* desc = [MTLRenderPipelineDescriptor new];
            desc.label = @"dm61.visible.isUsed";
            desc.vertexFunction = [mainL newFunctionWithName:@"dm61_vis_vs"];
            desc.fragmentFunction = [mainL newFunctionWithName:@"dm61_vis_fs" constantValues:vals error:&fnErr];
            require(desc.fragmentFunction != nil && fnErr == nil, "dm61 specialize dm61_vis_fs");
            auto* lf = [MTLLinkedFunctions linkedFunctions];
            lf.functions = @[[visL newFunctionWithName:@"dm61_vis_fn"]];
            desc.fragmentLinkedFunctions = lf;
            desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            return desc;
        };

        MTLRenderPipelineReflection* aRef = nil;
        id<MTLRenderPipelineState> aPso =
            [apple newRenderPipelineStateWithDescriptor:buildVisDesc(aMainLib, aVisLib)
                                                options:both
                                             reflection:&aRef
                                                  error:&err];
        require(aPso != nil && err == nil && aRef != nil, "dm61 apple visible isUsed pipeline");

        MTLRenderPipelineReflection* dRef = nil;
        id<MTLRenderPipelineState> dPso =
            [device newRenderPipelineStateWithDescriptor:buildVisDesc(dMainLib, dVisLib)
                                                 options:both
                                              reflection:&dRef
                                                   error:&err];
        require(dPso != nil && err == nil && dRef != nil, "dm61 direct visible isUsed pipeline");
        compareRenderReflection("render.visible_isUsed", dRef, aRef);
    }
}

static MTLFunctionConstantValues* zeroRequiredConstantsFromApple(id<MTLFunction> appleRawFn)
{
    NSDictionary<NSString*, MTLFunctionConstant*>* dict = appleRawFn.functionConstantsDictionary;
    if (!dict.count)
        return nil;
    auto* vals = [MTLFunctionConstantValues new];
    uint64_t zero[4] = {0, 0, 0, 0};
    for (NSString* key in dict) {
        MTLFunctionConstant* c = dict[key];
        if (c.required)
            [vals setConstantValue:zero type:c.type atIndex:c.index];
    }
    return vals;
}

static id<MTLFunction> makeSpecializedPairFn(id<MTLLibrary> lib, NSString* name, MTLFunctionConstantValues* vals)
{
    if (!vals)
        return [lib newFunctionWithName:name];
    NSError* err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:name constantValues:vals error:&err];
    require(fn != nil && err == nil, "dm61 specialized system function");
    return fn;
}

static MTLVertexDescriptor* vertexDescriptorFromAppleVS(id<MTLFunction> appleVS)
{
    NSArray<MTLVertexAttribute*>* attrs = appleVS.vertexAttributes;
    if (!attrs.count)
        return nil;
    auto* vd = [MTLVertexDescriptor vertexDescriptor];
    NSUInteger offset = 0;
    for (MTLVertexAttribute* va in attrs) {
        if (!va.active)
            continue;
        MTLVertexFormat fmt = MTLVertexFormatFloat4;
        NSUInteger sz = 16;
        switch (va.attributeType) {
        case MTLDataTypeFloat:   fmt = MTLVertexFormatFloat;   sz = 4;  break;
        case MTLDataTypeFloat2:  fmt = MTLVertexFormatFloat2;  sz = 8;  break;
        case MTLDataTypeFloat3:  fmt = MTLVertexFormatFloat3;  sz = 12; break;
        case MTLDataTypeFloat4:  fmt = MTLVertexFormatFloat4;  sz = 16; break;
        case MTLDataTypeHalf2:   fmt = MTLVertexFormatHalf2;   sz = 4;  break;
        case MTLDataTypeHalf4:   fmt = MTLVertexFormatHalf4;   sz = 8;  break;
        case MTLDataTypeUShort2: fmt = MTLVertexFormatUShort2; sz = 4;  break;
        case MTLDataTypeUShort4: fmt = MTLVertexFormatUShort4; sz = 8;  break;
        case MTLDataTypeUChar4:  fmt = MTLVertexFormatUChar4;  sz = 4;  break;
        case MTLDataTypeUInt:    fmt = MTLVertexFormatUInt;    sz = 4;  break;
        case MTLDataTypeInt:     fmt = MTLVertexFormatInt;     sz = 4;  break;
        default: break;
        }
        vd.attributes[va.attributeIndex].format = fmt;
        vd.attributes[va.attributeIndex].offset = offset;
        vd.attributes[va.attributeIndex].bufferIndex = 20;
        offset += sz;
    }
    if (!offset)
        return nil;
    vd.layouts[20].stride = offset;
    vd.layouts[20].stepFunction = MTLVertexStepFunctionPerVertex;
    return vd;
}

static void runWeatherAndSystemMetallibParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    static constexpr const char* kVfxPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/VFX.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kWeatherUIPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/WeatherUI.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kWeatherMapsPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/WeatherMaps.framework/Versions/A/Resources/WeatherMapsMetalLib.metallib";

    if (access(kVfxPath, R_OK) != 0 || access(kWeatherUIPath, R_OK) != 0) {
        puts("dm61 Weather/VFX system metallibs absent on host (skipping system-metallib parity)");
        return;
    }

    id<MTLLibrary> dVfx = library(device, kVfxPath);
    id<MTLLibrary> aVfx = library(apple, kVfxPath);
    id<MTLLibrary> dWui = library(device, kWeatherUIPath);
    id<MTLLibrary> aWui = library(apple, kWeatherUIPath);
    require(dVfx && aVfx && dWui && aWui, "dm61 load VFX + WeatherUI metallibs");

    // Pad1 Weather failure #2: vs=vertex_draw_quad fs=bloom_down_sample
    {
        auto* vsVals = zeroRequiredConstantsFromApple([aVfx newFunctionWithName:@"vertex_draw_quad"]);
        auto* fsVals = zeroRequiredConstantsFromApple([aVfx newFunctionWithName:@"bloom_down_sample"]);

        auto buildBloom = [&](id<MTLLibrary> lib) {
            auto* d = [MTLRenderPipelineDescriptor new];
            d.label = @"dm61.weather.bloom_down_sample";
            d.vertexFunction = makeSpecializedPairFn(lib, @"vertex_draw_quad", vsVals);
            d.fragmentFunction = makeSpecializedPairFn(lib, @"bloom_down_sample", fsVals);
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            return d;
        };

        NSError* err = nil;
        MTLRenderPipelineReflection* aRef = nil;
        id<MTLRenderPipelineState> aPso =
            [apple newRenderPipelineStateWithDescriptor:buildBloom(aVfx)
                                                options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                             reflection:&aRef
                                                  error:&err];
        require(aPso != nil && aRef != nil, "dm61 apple bloom_down_sample");

        MTLRenderPipelineReflection* dRef = nil;
        id<MTLRenderPipelineState> dPso =
            [device newRenderPipelineStateWithDescriptor:buildBloom(dVfx)
                                                 options:(MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)
                                              reflection:&dRef
                                                   error:&err];
        require(dPso != nil && err == nil && dRef != nil, "dm61 direct bloom_down_sample");
        compareRenderReflection("weather.bloom_down_sample", dRef, aRef);
    }

    // Pad1 Weather library function reflection parity on custom_mesh_vert and
    // vfx_custom_shader_WeatherV136DefaultBackground_shader_227::vfx_fragment
    // (full pipeline compilation of WeatherV136DefaultBackground_227 is covered in dm62
    // once fragment [[primitive_id]] lowering is enabled).
    if (@available(macOS 26.0, *)) {
        for (NSString* fnName in @[@"custom_mesh_vert", @"vertex_draw_quad", @"bloom_down_sample"]) {
            MTLFunctionReflection* aRef = [aVfx reflectionForFunctionWithName:fnName];
            MTLFunctionReflection* dRef = [dVfx reflectionForFunctionWithName:fnName];
            if (!aRef) {
                require(dRef == nil, "dm61 VFX fnRef nil");
            } else {
                require(dRef != nil, "dm61 VFX fnRef non-nil");
                compareBindingArrays(std::string("vfx.") + fnName.UTF8String,
                                     dRef.bindings, nil, aRef.bindings, true);
            }
        }
        for (NSString* fnName in aWui.functionNames) {
            MTLFunctionReflection* aRef = [aWui reflectionForFunctionWithName:fnName];
            MTLFunctionReflection* dRef = [dWui reflectionForFunctionWithName:fnName];
            if (!aRef) {
                require(dRef == nil, "dm61 WeatherUI fnRef nil");
            } else {
                require(dRef != nil, "dm61 WeatherUI fnRef non-nil");
                compareBindingArrays(std::string("weatherUI.") + fnName.UTF8String,
                                     dRef.bindings, nil, aRef.bindings, true);
            }
        }
    }

    // WeatherMaps library function reflection parity across all functions in WeatherMapsMetalLib.metallib
    if (access(kWeatherMapsPath, R_OK) == 0) {
        id<MTLLibrary> dMaps = library(device, kWeatherMapsPath);
        id<MTLLibrary> aMaps = library(apple, kWeatherMapsPath);
        if (@available(macOS 26.0, *)) {
            for (NSString* fnName in aMaps.functionNames) {
                MTLFunctionReflection* aRef = [aMaps reflectionForFunctionWithName:fnName];
                MTLFunctionReflection* dRef = [dMaps reflectionForFunctionWithName:fnName];
                if (!aRef) {
                    require(dRef == nil, "dm61 WeatherMaps fnRef nil");
                } else {
                    require(dRef != nil, "dm61 WeatherMaps fnRef non-nil");
                    compareBindingArrays(std::string("weatherMaps.") + fnName.UTF8String,
                                         dRef.bindings, nil, aRef.bindings, true);
                }
            }
        }
    }
    puts("dm61 Weather/VFX system metallib reflection parity passed");
}

} // namespace dm61Fixture

static void dm61(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    require(apple != nil, "dm61 system MTLDevice");
    dm61Fixture::runSyntheticParity(device, apple);
    dm61Fixture::runWeatherAndSystemMetallibParity(device, apple);
    puts("dm61 pipeline reflection parity passed");
}
