// Case dm-63: MTLFunction reflection metadata parity (patchType, patchControlPointCount,
// vertexAttributes, stageInputAttributes, functionConstantsDictionary) across unspecialized,
// specialized, post-tessellation, stage-in kernel, and Weather/VFX/WeatherMaps functions.

namespace dm63Fixture {

static NSString* const kFnPropsMsl = @R"MSL(
#include <metal_stdlib>
using namespace metal;

constant bool kHasUv      [[function_constant(0)]];
constant bool kReadExtra  [[function_constant(1)]];
constant int  kOptBias    [[function_constant(2)]];
constant bool kHasOptBias = is_function_constant_defined(kOptBias);

struct VIn {
    float3 pos   [[attribute(0)]];
    float2 uv    [[attribute(2), function_constant(kHasUv)]];
    float4 extra [[attribute(4)]];
    uint   dead  [[attribute(7)]];
};

vertex float4 props_vs(VIn in [[stage_in]])
{
    float u = kHasUv ? (in.uv.x + in.uv.y) : 0.0f;
    float e = kReadExtra ? in.extra.w : 0.0f;
    float b = kHasOptBias ? float(kOptBias) : 1.0f;
    return float4(in.pos, u + e + b);
}

vertex float4 props_vs_plain(uint vid [[vertex_id]])
{
    return float4(float(vid), 0.0f, 0.0f, 1.0f);
}

fragment float4 props_fs(float4 pos [[position]])
{
    float b = kHasOptBias ? float(kOptBias) : 0.0f;
    return float4(pos.xy, b, 1.0f);
}

struct KIn {
    float2 xy  [[attribute(1)]];
    uint   tag [[attribute(3), function_constant(kHasUv)]];
};

kernel void props_cs_stage_in(KIn in [[stage_in]],
                              device float4* out [[buffer(5)]],
                              uint tid [[thread_position_in_grid]])
{
    float t = kHasUv ? float(in.tag) : 0.0f;
    out[tid] = float4(in.xy, t, 1.0f);
}

struct CpQuad {
    float3 cpPos [[attribute(0)]];
    float2 cpUv  [[attribute(1)]];
};

struct PatchQuadIn {
    patch_control_point<CpQuad> cps;
    float4 patchColor [[attribute(4)]];
};

[[patch(quad, 4)]]
vertex float4 props_tess_quad4(PatchQuadIn pin [[stage_in]],
                               float2 uv [[position_in_patch]])
{
    float3 p = pin.cps[0].cpPos * uv.x + pin.cps[1].cpPos * uv.y;
    return float4(p, 1.0f) + pin.patchColor;
}

[[patch(triangle, 3)]]
vertex float4 props_tess_tri3(PatchQuadIn pin [[stage_in]],
                              float3 bary [[position_in_patch]])
{
    return float4(pin.cps[0].cpPos * bary.x, 1.0f);
}

[[patch(quad)]]
vertex float4 props_tess_quad_any(float2 uv [[position_in_patch]])
{
    return float4(uv, 0.0f, 1.0f);
}

[[visible]]
float props_visible(float x)
{
    return x + (kHasOptBias ? float(kOptBias) : 0.0f);
}
)MSL";

static void compareVertexAttributes(const std::string& scope,
                                    NSArray<MTLVertexAttribute*>* got,
                                    NSArray<MTLVertexAttribute*>* want)
{
    if (!want) {
        if (got != nil) {
            fprintf(stderr, "dm63 mismatch at %s.vertexAttributes: got count=%lu want nil\n",
                    scope.c_str(), (unsigned long)got.count);
        }
        require(got == nil, "dm63 vertexAttributes nil parity");
        return;
    }
    require(got != nil, "dm63 vertexAttributes non-nil parity");
    dm61Fixture::checkEqU64(scope, "vertexAttributes.count", got.count, want.count);
    for (NSUInteger i = 0; i < want.count; ++i) {
        MTLVertexAttribute* g = got[i];
        MTLVertexAttribute* w = want[i];
        require([g isKindOfClass:MTLVertexAttribute.class], "dm63 isKindOfClass MTLVertexAttribute");
        const std::string sub = scope + ".va[" + std::to_string(i) + "]";
        dm61Fixture::checkEqStr(sub, "name", g.name, w.name);
        dm61Fixture::checkEqU64(sub, "attributeIndex", g.attributeIndex, w.attributeIndex);
        dm61Fixture::checkEqU64(sub, "attributeType", g.attributeType, w.attributeType);
        dm61Fixture::checkEqU64(sub, "isActive", g.isActive ? 1 : 0, w.isActive ? 1 : 0);
        dm61Fixture::checkEqU64(sub, "isPatchData", g.isPatchData ? 1 : 0, w.isPatchData ? 1 : 0);
        dm61Fixture::checkEqU64(sub, "isPatchControlPointData",
                                g.isPatchControlPointData ? 1 : 0, w.isPatchControlPointData ? 1 : 0);
    }
}

static void compareStageInputAttributes(const std::string& scope,
                                        NSArray<MTLAttribute*>* got,
                                        NSArray<MTLAttribute*>* want)
{
    if (!want) {
        if (got != nil) {
            fprintf(stderr, "dm63 mismatch at %s.stageInputAttributes: got count=%lu want nil\n",
                    scope.c_str(), (unsigned long)got.count);
        }
        require(got == nil, "dm63 stageInputAttributes nil parity");
        return;
    }
    require(got != nil, "dm63 stageInputAttributes non-nil parity");
    dm61Fixture::checkEqU64(scope, "stageInputAttributes.count", got.count, want.count);
    for (NSUInteger i = 0; i < want.count; ++i) {
        MTLAttribute* g = got[i];
        MTLAttribute* w = want[i];
        require([g isKindOfClass:MTLAttribute.class], "dm63 isKindOfClass MTLAttribute");
        const std::string sub = scope + ".sia[" + std::to_string(i) + "]";
        dm61Fixture::checkEqStr(sub, "name", g.name, w.name);
        dm61Fixture::checkEqU64(sub, "attributeIndex", g.attributeIndex, w.attributeIndex);
        dm61Fixture::checkEqU64(sub, "attributeType", g.attributeType, w.attributeType);
        dm61Fixture::checkEqU64(sub, "isActive", g.isActive ? 1 : 0, w.isActive ? 1 : 0);
        dm61Fixture::checkEqU64(sub, "isPatchData", g.isPatchData ? 1 : 0, w.isPatchData ? 1 : 0);
        dm61Fixture::checkEqU64(sub, "isPatchControlPointData",
                                g.isPatchControlPointData ? 1 : 0, w.isPatchControlPointData ? 1 : 0);
    }
}

static void compareConstantsDict(const std::string& scope,
                                 NSDictionary<NSString*, MTLFunctionConstant*>* got,
                                 NSDictionary<NSString*, MTLFunctionConstant*>* want)
{
    if (!want) {
        require(got == nil, "dm63 functionConstantsDictionary nil parity");
        return;
    }
    require(got != nil, "dm63 functionConstantsDictionary non-nil parity");
    dm61Fixture::checkEqU64(scope, "functionConstantsDictionary.count", got.count, want.count);
    for (NSString* key in [want.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        MTLFunctionConstant* w = want[key];
        MTLFunctionConstant* g = got[key];
        require(g != nil, "dm63 functionConstantsDictionary key present");
        require([g isKindOfClass:MTLFunctionConstant.class], "dm63 isKindOfClass MTLFunctionConstant");
        const std::string sub = scope + ".fc[" + key.UTF8String + "]";
        dm61Fixture::checkEqStr(sub, "name", g.name, w.name);
        dm61Fixture::checkEqU64(sub, "type", g.type, w.type);
        dm61Fixture::checkEqU64(sub, "index", g.index, w.index);
        dm61Fixture::checkEqU64(sub, "required", g.required ? 1 : 0, w.required ? 1 : 0);
    }
}

static void compareFunctionProperties(const std::string& scope, id<MTLFunction> got, id<MTLFunction> want)
{
    require(got != nil && want != nil, "dm63 both functions non-nil");
    dm61Fixture::checkEqStr(scope, "name", got.name, want.name);
    dm61Fixture::checkEqU64(scope, "functionType", got.functionType, want.functionType);
    dm61Fixture::checkEqU64(scope, "patchType", got.patchType, want.patchType);
    if (got.patchControlPointCount != want.patchControlPointCount) {
        fprintf(stderr, "dm63 mismatch at %s.patchControlPointCount: got=%ld want=%ld\n",
                scope.c_str(), (long)got.patchControlPointCount, (long)want.patchControlPointCount);
        require(false, "dm63 patchControlPointCount parity");
    }
    compareVertexAttributes(scope, got.vertexAttributes, want.vertexAttributes);
    compareStageInputAttributes(scope, got.stageInputAttributes, want.stageInputAttributes);
    compareConstantsDict(scope, got.functionConstantsDictionary, want.functionConstantsDictionary);
}

static void runSyntheticPropertiesParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    NSError* err = nil;
    auto* opts = [MTLCompileOptions new];
    id<MTLLibrary> dLib = [device newLibraryWithSource:kFnPropsMsl options:opts error:&err];
    require(dLib != nil && err == nil, "dm63 direct newLibraryWithSource");
    id<MTLLibrary> aLib = [apple newLibraryWithSource:kFnPropsMsl options:opts error:&err];
    require(aLib != nil && err == nil, "dm63 apple newLibraryWithSource");

    for (NSString* fnName in @[@"props_vs", @"props_vs_plain", @"props_fs", @"props_cs_stage_in",
                               @"props_tess_quad4", @"props_tess_tri3", @"props_tess_quad_any",
                               @"props_visible"]) {
        id<MTLFunction> dFn = [dLib newFunctionWithName:fnName];
        id<MTLFunction> aFn = [aLib newFunctionWithName:fnName];
        compareFunctionProperties(std::string("dm63.raw.") + fnName.UTF8String, dFn, aFn);
    }

    // Specialized combinations on props_vs and props_cs_stage_in.
    for (int hasUv = 0; hasUv <= 1; ++hasUv) {
        for (int readExtra = 0; readExtra <= 1; ++readExtra) {
            bool bUv = hasUv != 0;
            bool bExtra = readExtra != 0;
            auto* cv = [MTLFunctionConstantValues new];
            [cv setConstantValue:&bUv type:MTLDataTypeBool atIndex:0];
            [cv setConstantValue:&bExtra type:MTLDataTypeBool atIndex:1];

            id<MTLFunction> dVs = [dLib newFunctionWithName:@"props_vs" constantValues:cv error:&err];
            require(dVs != nil && err == nil, "dm63 direct specialized props_vs");
            id<MTLFunction> aVs = [aLib newFunctionWithName:@"props_vs" constantValues:cv error:&err];
            require(aVs != nil && err == nil, "dm63 apple specialized props_vs");
            compareFunctionProperties("dm63.spec.props_vs." + std::to_string(hasUv) + "." + std::to_string(readExtra),
                                      dVs, aVs);

            auto* cvCs = [MTLFunctionConstantValues new];
            [cvCs setConstantValue:&bUv type:MTLDataTypeBool atIndex:0];
            id<MTLFunction> dCs = [dLib newFunctionWithName:@"props_cs_stage_in" constantValues:cvCs error:&err];
            require(dCs != nil && err == nil, "dm63 direct specialized props_cs_stage_in");
            id<MTLFunction> aCs = [aLib newFunctionWithName:@"props_cs_stage_in" constantValues:cvCs error:&err];
            require(aCs != nil && err == nil, "dm63 apple specialized props_cs_stage_in");
            compareFunctionProperties("dm63.spec.props_cs." + std::to_string(hasUv), dCs, aCs);
        }
    }

    // Specialized function with specializedName via MTLFunctionDescriptor.
    {
        bool t = true;
        auto* cv = [MTLFunctionConstantValues new];
        [cv setConstantValue:&t type:MTLDataTypeBool atIndex:0];
        [cv setConstantValue:&t type:MTLDataTypeBool atIndex:1];
        auto* fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = @"props_vs";
        fd.specializedName = @"props_vs_specialized_alias";
        fd.constantValues = cv;
        id<MTLFunction> dAlias = [dLib newFunctionWithDescriptor:fd error:&err];
        require(dAlias != nil && err == nil, "dm63 direct specializedName");
        id<MTLFunction> aAlias = [aLib newFunctionWithDescriptor:fd error:&err];
        require(aAlias != nil && err == nil, "dm63 apple specializedName");
        compareFunctionProperties("dm63.spec.alias", dAlias, aAlias);
    }
}

static void runWeatherSystemFunctionPropertiesParity(id<MTLDevice> device, id<MTLDevice> apple)
{
    static constexpr const char* kVfxPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/VFX.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kWeatherUIPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/WeatherUI.framework/Versions/A/Resources/default.metallib";
    static constexpr const char* kWeatherMapsPath =
        "/System/iOSSupport/System/Library/PrivateFrameworks/WeatherMaps.framework/Versions/A/Resources/WeatherMapsMetalLib.metallib";

    if (access(kVfxPath, R_OK) == 0) {
        id<MTLLibrary> dVfx = library(device, kVfxPath);
        id<MTLLibrary> aVfx = library(apple, kVfxPath);
        for (NSString* fnName in @[@"custom_mesh_vert", @"vertex_draw_quad", @"bloom_down_sample"]) {
            compareFunctionProperties(std::string("dm63.vfx.") + fnName.UTF8String,
                                      [dVfx newFunctionWithName:fnName],
                                      [aVfx newFunctionWithName:fnName]);
        }
        // Now verify custom_mesh_vert specialized using DIRECT's OWN functionConstantsDictionary
        // (zero reliance on Apple device to discover constants or build the vertex descriptor!).
        id<MTLFunction> dRawVs = [dVfx newFunctionWithName:@"custom_mesh_vert"];
        require(dRawVs.functionConstantsDictionary.count == 16,
                "dm63 Direct discovers all 16 custom_mesh_vert function constants");
        auto* vsVals = dm62Fixture::customMeshVertConstants(dRawVs);
        NSError* err = nil;
        id<MTLFunction> dSpecVs = [dVfx newFunctionWithName:@"custom_mesh_vert" constantValues:vsVals error:&err];
        require(dSpecVs != nil && err == nil, "dm63 Direct specializes custom_mesh_vert from own constants");
        id<MTLFunction> aSpecVs = [aVfx newFunctionWithName:@"custom_mesh_vert" constantValues:vsVals error:&err];
        compareFunctionProperties("dm63.vfx.custom_mesh_vert.specialized", dSpecVs, aSpecVs);
        require(dSpecVs.vertexAttributes.count == 8, "dm63 Direct specialized custom_mesh_vert exposes 8 vertexAttributes");
    }

    for (const char* path : {kWeatherUIPath, kWeatherMapsPath}) {
        if (access(path, R_OK) != 0)
            continue;
        id<MTLLibrary> dLib = library(device, path);
        id<MTLLibrary> aLib = library(apple, path);
        for (NSString* fnName in [aLib.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
            compareFunctionProperties(std::string("dm63.sys.") + fnName.UTF8String,
                                      [dLib newFunctionWithName:fnName],
                                      [aLib newFunctionWithName:fnName]);
        }
    }
    puts("dm63 Weather/VFX/WeatherMaps function properties parity passed");
}

} // namespace dm63Fixture

static void dm63(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    require(apple != nil, "dm63 system MTLDevice");
    dm63Fixture::runSyntheticPropertiesParity(device, apple);
    dm63Fixture::runWeatherSystemFunctionPropertiesParity(device, apple);
    puts("dm63 MTLFunction properties parity passed");
}
