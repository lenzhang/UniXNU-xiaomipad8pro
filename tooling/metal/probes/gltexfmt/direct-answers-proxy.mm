/* SPDX-License-Identifier: MIT */
// direct-answers-proxy: a host-only interposer for gltexfmt. Apple's OpenGL renderer
// (AppleMetalOpenGLRenderer) asks MTLCopyAllDevices for its device; callers inside that image get a proxy
// of this Mac's real GPU that answers the capability queries the way the tablet's Direct device does
// (tooling/metal/c179/direct/DirectDevice.inc) and forwards everything else, so the renderer's decisions
// run on the Direct answers while the GPU work runs on the real device.
//   GLTEXFMT_FAMILIES = trunk  : Common1, Mac2, Apple6, Apple7, Metal3 (DirectDevice.inc before this change)
//                     = direct : the answer of the Direct device built from this tree (see below)
//                     = real   : forward supportsFamily: to the real GPU
//   GLTEXFMT_ANSWERS  = direct (default) : the other capability answers of DirectDevice.inc
//                     = real              : forward them too (only the family answer differs)
//   GLTEXFMT_TRACE=1  : print each forwarded selector once (to see what the renderer asks)
//   GLTEXFMT_REFLECT=1: print the real device's reflection of each render pipeline the renderer builds (the
//                       texture and sampler arguments per stage and the GL plugin return data), the answers
//                       the renderer's processReflection maps to GL texture units
// Build: build-gltexfmt.sh. Never shipped; the tablet runs gltexfmt against the real Direct device.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <mach-o/dyld.h>
#import <mach-o/loader.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mutex>
#include <set>
#include <string>

#ifndef GLTEXFMT_DIRECT_FAMILIES
#error "build-gltexfmt.sh passes the Direct family set of this tree"
#endif

static int familiesMode() // 0 trunk, 1 direct (this tree), 2 real
{
    const char* mode = getenv("GLTEXFMT_FAMILIES");
    if (!mode || !strcmp(mode, "direct")) return 1;
    if (!strcmp(mode, "trunk")) return 0;
    return 2;
}
static bool directAnswers()
{
    const char* mode = getenv("GLTEXFMT_ANSWERS");
    return !mode || strcmp(mode, "real");
}

@interface GLTexDirectAnswers : NSProxy {
@public
    id<MTLDevice> real;
}
@end

static NSString* pluginReturn(MTLRenderPipelineReflection* reflection, SEL selector)
{
    if (![reflection respondsToSelector:selector])
        return @"(no selector)";
    NSData* data = ((NSData * (*)(id, SEL)) objc_msgSend)(reflection, selector);
    if (!data)
        return @"nil";
    id plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
    NSString* text = plist ? [plist description] : [NSString stringWithFormat:@"(%zu bytes, not a plist)", data.length];
    return [[text componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]
        componentsJoinedByString:@""];
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void printArguments(const char* stage, NSArray<MTLArgument*>* arguments)
{
    for (MTLArgument* a in arguments) {
        if (a.type == MTLArgumentTypeTexture)
            fprintf(stderr, "gltexfmt-reflect: %s texture name=%s index=%lu active=%d textureDataType=%lu depth=%d\n",
                    stage, a.name.UTF8String, (unsigned long)a.index, a.isActive, (unsigned long)a.textureDataType,
                    a.isDepthTexture);
        else if (a.type == MTLArgumentTypeSampler)
            fprintf(stderr, "gltexfmt-reflect: %s sampler name=%s index=%lu active=%d\n", stage, a.name.UTF8String,
                    (unsigned long)a.index, a.isActive);
        else if (a.type == MTLArgumentTypeBuffer)
            fprintf(stderr, "gltexfmt-reflect: %s buffer name=%s index=%lu active=%d dataType=%lu\n", stage,
                    a.name.UTF8String, (unsigned long)a.index, a.isActive, (unsigned long)a.bufferDataType);
    }
}
#pragma clang diagnostic pop

@implementation GLTexDirectAnswers
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection*)reflection
                                                             error:(NSError**)error
{
    id<MTLRenderPipelineState> state = [real newRenderPipelineStateWithDescriptor:descriptor
                                                                          options:options
                                                                       reflection:reflection
                                                                            error:error];
    if (getenv("GLTEXFMT_REFLECT") && reflection && *reflection) {
        MTLRenderPipelineReflection* r = *reflection;
        fprintf(stderr, "gltexfmt-reflect: pipeline vertex=%s fragment=%s\n", descriptor.vertexFunction.name.UTF8String,
                descriptor.fragmentFunction.name.UTF8String);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        printArguments("vertex", r.vertexArguments);
        printArguments("fragment", r.fragmentArguments);
#pragma clang diagnostic pop
        fprintf(stderr, "gltexfmt-reflect: vertexPluginReturnData=%s\n",
                pluginReturn(r, NSSelectorFromString(@"vertexPluginReturnData")).UTF8String);
        fprintf(stderr, "gltexfmt-reflect: fragmentPluginReturnData=%s\n",
                pluginReturn(r, NSSelectorFromString(@"fragmentPluginReturnData")).UTF8String);
    }
    return state;
}
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
    switch (familiesMode()) {
    case 0:
        return family == MTLGPUFamilyCommon1 || family == MTLGPUFamilyMac2 || family == MTLGPUFamilyApple6 ||
               family == MTLGPUFamilyApple7 || family == MTLGPUFamilyMetal3;
    case 1: {
        static const MTLGPUFamily set[] = {GLTEXFMT_DIRECT_FAMILIES};
        for (MTLGPUFamily f : set)
            if (f == family)
                return YES;
        return NO;
    }
    default:
        return [real supportsFamily:family];
    }
}
- (id)forwardingTargetForSelector:(SEL)selector
{
    if (getenv("GLTEXFMT_TRACE")) {
        static std::mutex lock;
        static std::set<std::string> seen;
        std::lock_guard guard(lock);
        if (seen.insert(sel_getName(selector)).second)
            fprintf(stderr, "gltexfmt-proxy: forwarded %s\n", sel_getName(selector));
    }
    return real;
}
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [(NSObject*)real methodSignatureForSelector:selector];
}
- (void)forwardInvocation:(NSInvocation*)invocation { [invocation invokeWithTarget:real]; }
- (BOOL)respondsToSelector:(SEL)selector
{
    return class_respondsToSelector(object_getClass(self), selector) || [real respondsToSelector:selector];
}
@end

// The Direct device's other answers (DirectDevice.inc), installed on the proxy class unless GLTEXFMT_ANSWERS=real.
#define ANSWER_BOOL(sel, value) \
    class_addMethod(cls, @selector(sel), imp_implementationWithBlock(^BOOL(id) { return value; }), "c@:")
#define ANSWER_UINT(sel, value) \
    class_addMethod(cls, @selector(sel), imp_implementationWithBlock(^NSUInteger(id) { return value; }), "Q@:")
static void installDirectAnswers()
{
    Class cls = GLTexDirectAnswers.class;
    ANSWER_BOOL(supports32bpcMSAATextures, NO);
    ANSWER_BOOL(supports32BitMSAA, NO);
    ANSWER_BOOL(supportsTexture2DMultisampleArray, YES);
    ANSWER_BOOL(supportsBlackOrWhiteSamplerBorderColors, YES);
    ANSWER_BOOL(supportsCustomBorderColor, NO);
    ANSWER_BOOL(supportsSamplerAddressModeClampToHalfBorder, NO);
    ANSWER_BOOL(supportsMirrorClampToEdgeSamplerMode, YES);
    ANSWER_BOOL(supportsQueryTextureLOD, NO);
    ANSWER_BOOL(supportsForceSeamsOnCubemaps, NO);
    ANSWER_BOOL(supportsUnalignedVertexFetch, YES);
    ANSWER_BOOL(supports32BitFloatFiltering, YES);
    ANSWER_BOOL(supportsBCTextureCompression, YES);
    ANSWER_BOOL(supportsASTCTextureCompression, YES);
    ANSWER_BOOL(supportsASTCHDRTextureCompression, YES);
    ANSWER_BOOL(isDepth24Stencil8PixelFormatSupported, NO);
    ANSWER_BOOL(depth24Stencil8PixelFormatSupported, NO);
    ANSWER_UINT(maxTextureWidth2D, 16384);
    ANSWER_UINT(maxTextureHeight2D, 16384);
    ANSWER_UINT(maxTextureWidth3D, 2048);
    ANSWER_UINT(maxTextureHeight3D, 2048);
    ANSWER_UINT(maxTextureDepth3D, 2048);
    ANSWER_UINT(maxTextureLayers, 2048);
    ANSWER_UINT(iosurfaceReadOnlyTextureAlignmentBytes, 16);
    class_addMethod(cls, @selector(supportsTextureSampleCount:),
                    imp_implementationWithBlock(^BOOL(id, NSUInteger n) { return n == 1 || n == 2 || n == 4; }), "c@:Q");
    class_addMethod(cls, @selector(supportsPrimitiveType:),
                    imp_implementationWithBlock(^BOOL(id, NSUInteger t) { return t <= MTLPrimitiveTypeTriangleStrip; }),
                    "c@:Q");
}

static bool callerInRenderer(const void* caller)
{
    const auto address = reinterpret_cast<uintptr_t>(caller);
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char* name = _dyld_get_image_name(i);
        if (!name || !strstr(name, "AppleMetalOpenGLRenderer"))
            continue;
        const auto* header = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
        const auto* command = reinterpret_cast<const uint8_t*>(header + 1);
        uintptr_t slide = 0;
        for (uint32_t c = 0; c < header->ncmds; ++c, command += reinterpret_cast<const load_command*>(command)->cmdsize) {
            const auto* segment = reinterpret_cast<const segment_command_64*>(command);
            if (segment->cmd != LC_SEGMENT_64)
                continue;
            if (!strcmp(segment->segname, "__TEXT"))
                slide = reinterpret_cast<uintptr_t>(header) - segment->vmaddr;
            if (address >= slide + segment->vmaddr && address < slide + segment->vmaddr + segment->vmsize)
                return true;
        }
    }
    return false;
}

// A Copy function: the caller owns the array (ARC must return it +1).
static NSArray<id<MTLDevice>>* proxyCopyAllDevices() NS_RETURNS_RETAINED;
static NSArray<id<MTLDevice>>* proxyCopyAllDevices()
{
    NSArray<id<MTLDevice>>* devices = MTLCopyAllDevices();
    if (!callerInRenderer(__builtin_return_address(0)) || !devices.count)
        return devices;
    static GLTexDirectAnswers* proxy;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (directAnswers())
            installDirectAnswers();
        proxy = [GLTexDirectAnswers alloc];
        proxy->real = MTLCreateSystemDefaultDevice();
        fprintf(stderr, "gltexfmt-proxy: renderer gets %s with %s families, %s answers\n", proxy->real.name.UTF8String,
                familiesMode() == 0 ? "trunk" : familiesMode() == 1 ? "this tree's Direct" : "real",
                directAnswers() ? "Direct" : "real");
    });
    NSMutableArray* answer = [NSMutableArray arrayWithObject:proxy];
    for (id<MTLDevice> device : devices)
        if (device.registryID != proxy->real.registryID)
            [answer addObject:device];
    return [answer copy];
}

#define INTERPOSE(replacement, system) \
    __attribute__((used, section("__DATA,__interpose"))) static const void* const bind_##system[] = { \
        reinterpret_cast<const void*>(&replacement), reinterpret_cast<const void*>(&system)}
INTERPOSE(proxyCopyAllDevices, MTLCopyAllDevices);
