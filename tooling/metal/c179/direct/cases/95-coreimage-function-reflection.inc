/* SPDX-License-Identifier: MIT */

// Core Image compiles every CIKL kernel as a [[stitchable]] function and reads
// -[MTLFunction returnType] / -[MTLFunction arguments] to build the Metal side
// of CIKernelReflection, then consolidates it with its FOSL reflection. Direct
// answered neither, so the Metal side had type 2 and an empty argument vector
// (Photo Booth, Step 74: `CIKernel type reflection is not consistent across
// Metal (2) and FOSL (1) for fishEye kernel`, then SIGSEGV in consolidate).
// This case compiles the same shapes as the Core Image runtime header
// (coreimage::Sampler / Destination structs, plain scalars and vectors, a warp
// kernel) on the real system device and on Direct and requires identical
// reflection: function type, return type, and per argument the name, binding
// type, MSL type, struct type name and members.

namespace dm95Fixture {

// Core Image reads these as SPI; real Metal and Direct both answer them.
id call(id object, const char* selector)
{
    const SEL sel = sel_registerName(selector);
    return [object respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(object, sel) : nil;
}

static NSString* const source = @R"MSL(
#include <metal_stdlib>
using namespace metal;
namespace coreimage {
struct Sampler { texture2d<float, access::sample> t; sampler s; constant float4x4& m; float2 dc; };
struct Destination { float2 c; };
}
[[stitchable]] float4 dm95General(coreimage::Sampler src, float2 center, float factor, coreimage::Destination dest)
{ return float4(center, factor, dest.c.x + src.dc.x); }
[[stitchable]] float4 dm95Color(float4 color, float3 tint, half amount, int mode, uint flags)
{ return color * float4(tint, float(amount) + float(mode) + float(flags)); }
[[stitchable]] float2 dm95Warp(coreimage::Destination dest, float2 offset) { return dest.c + offset; }
)MSL";

std::string describe(id function)
{
    std::string out = "type=" + std::to_string((long)[function functionType]) + ";";
    id returned = call(function, "returnType");
    out += "ret=" + (returned ? std::to_string((long)[(MTLType*)returned dataType]) : std::string("nil")) + ";";
    NSArray* arguments = call(function, "arguments");
    out += "count=" + std::to_string(arguments ? (long)arguments.count : -1L) + ";";
    for (MTLArgument* argument in arguments) {
        MTLType* type = call(argument, "dataTypeDescription");
        out += std::string(argument.name.UTF8String) + ":" + std::to_string((long)argument.type) + ":" +
               std::to_string((long)type.dataType) + ":";
        NSString* typeName = call(type, "typeName");
        out += typeName ? typeName.UTF8String : "-";
        if (type.dataType == MTLDataTypeStruct) {
            for (MTLStructMember* member in [(MTLStructType*)type members])
                out += "{" + std::string(member.name.UTF8String) + "@" + std::to_string((long)member.offset) + "#" +
                       std::to_string((long)member.dataType) + "}";
        }
        out += ";";
    }
    return out;
}

// Core Image builds its CIKernelLibrary on its own default device (the real system device on
// this host) and reads the reflection of what that device compiles. Make that device answer
// with the Direct library compiled from the same source and options, which is what Core Image
// gets on the pad, and let Core Image consolidate it with its FOSL reflection: before the
// fix this stored into the empty Metal argument vector and crashed.
static id<MTLDevice> gDirect;

void coreImageKernels(id<MTLDevice> direct)
{
    gDirect = direct;
    id<MTLDevice> real = MTLCreateSystemDefaultDevice();
    const SEL selector = @selector(newLibraryWithSource:options:error:);
    Method method = class_getInstanceMethod(object_getClass(real), selector);
    const IMP original = method_getImplementation(method);
    __block int compiled = 0;
    method_setImplementation(method, imp_implementationWithBlock(^id(id, NSString* source, MTLCompileOptions* options, NSError** error) {
        ++compiled;
        // The replaced selector is in the `new` family: the caller owns what it returns.
        id<MTLLibrary> library = [gDirect newLibraryWithSource:source options:options error:error];
        return (__bridge id)CFBridgingRetain(library);
    }));
    NSArray* kernels = [CIKernel kernelsWithString:
        @"kernel vec4 dm95FishEye(sampler image, vec2 center, float factor)\n"
         "{ vec2 v = destCoord() - center; return sample(image, samplerTransform(image, center + v * factor)); }\n"
         "kernel vec2 dm95MirrorEdge(vec2 sZ)\n{ return vec2(abs(sZ.x), sZ.y); }\n"];
    method_setImplementation(method, original);
    printf("dm95 coreimage compiled=%d kernels=%lu\n", compiled, (unsigned long)kernels.count);
    require(compiled > 0 && kernels.count == 2, "dm95 Core Image must build both kernels over Direct libraries");
}

} // namespace dm95Fixture

static void dm95(id<MTLDevice> device, char** argv)
{
    (void)argv;
    id<MTLDevice> real = MTLCreateSystemDefaultDevice();
    require(real != nil && ![NSStringFromClass(object_getClass(real)) containsString:@"NAMDirect"],
            "dm95 needs the real system device for the reference reflection");
    auto* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_1;
    NSError* error = nil;
    id<MTLLibrary> reference = [real newLibraryWithSource:dm95Fixture::source options:options error:&error];
    require(reference != nil, error.localizedDescription.UTF8String ?: "dm95 real compile");
    id<MTLLibrary> direct = [device newLibraryWithSource:dm95Fixture::source options:options error:&error];
    require(direct != nil, error.localizedDescription.UTF8String ?: "dm95 Direct compile");
    for (NSString* name in @[@"dm95General", @"dm95Color", @"dm95Warp"]) {
        const auto want = dm95Fixture::describe([reference newFunctionWithName:name]);
        const auto got = dm95Fixture::describe([direct newFunctionWithName:name]);
        printf("dm95 %s\n  real  %s\n  direct %s\n", name.UTF8String, want.c_str(), got.c_str());
        require(want.find("count=-1") == std::string::npos && want == got,
                "dm95 Direct reflection of a Core Image function must equal the real Metal reflection");
    }
    dm95Fixture::coreImageKernels(device);
    puts("dm95 Core Image visible-function reflection passed");
}
