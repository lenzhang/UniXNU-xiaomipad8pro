// SPDX-License-Identifier: GPL-2.0-or-later
// Real NativeAdrenoMetal/hostsim probe for capability answers and waived-row creation failures.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
static NSMutableSet<NSString *> *gMissing;
static void missing(const char *cls, const char *selector) {
    NSString *name = [NSString stringWithUTF8String:selector];
    [gMissing addObject:name];
    fprintf(stderr, "MISSING %s %s\n", cls, selector);
}

static id<MTLLibrary> library(id<MTLDevice> device, const char *source, NSError **error) {
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_1;
    return [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:options error:error];
}

static void result(const char *row, id pipeline, NSError *error) {
    NSString *message = error.localizedDescription ?: @"";
    printf("ROW %s pipeline=%s domain=%s error=%s\n", row, pipeline ? "non-nil" : "nil",
           error.domain.UTF8String ?: "", message.UTF8String ?: "");
}

static int selectors(id<MTLDevice> device) {
    const char *names[] = {
        "supportsAtomicFloat", "supportsFP8", "supportsMXU", "supportsPackUnpackSmallInteger",
        "supportsSIMDGroupParallelForwardProgress", "supportsTextureMultifetch", "supportsAtomicWaitNotify",
        "maxFramebufferStorageBits",
    };
    for (const char *name : names) {
        SEL selector = sel_registerName(name);
        BOOL answered = [device respondsToSelector:selector];
        NSUInteger value = !strcmp(name, "maxFramebufferStorageBits")
            ? ((NSUInteger (*)(id, SEL))objc_msgSend)(device, selector)
            : (NSUInteger)((BOOL (*)(id, SEL))objc_msgSend)(device, selector);
        printf("SELECTOR %s answered=%d value=%lu missing=%d\n", name, answered,
               (unsigned long)value, [gMissing containsObject:[NSString stringWithUTF8String:name]]);
    }
    return 0;
}

static int cyclesAdmission(id<MTLDevice> device) {
    NSString *name = device.name;
    const char *display = name.UTF8String ?: "";
    SEL selector = @selector(hasUnifiedMemory);
    Method method = class_getInstanceMethod(object_getClass(device), selector);
    Method frontend = class_getInstanceMethod(objc_getClass("NBDeviceMethods"), selector);
    // Require the frontend IMP. A bridge or inherited answer can mask its absence on the host.
    BOOL explicitAnswer = frontend && method && method_getImplementation(frontend) == method_getImplementation(method);
    BOOL unified = explicitAnswer && device.hasUnifiedMemory;
    BOOL usable = NO;
    if (@available(macOS 13.0, *)) {
        if (!(strstr(display, "Intel") || strstr(display, "AMD")) && strstr(display, "Apple")) {
            usable = unified;
        }
    }
    bool olderArchitecture = strstr(display, "M1") || strstr(display, "M2") || strstr(display, "M3");
    printf("CYCLES process=%s\n", getprogname());
    printf("CYCLES name=%s\n", display);
    printf("CYCLES unified=%d explicit=%d\n", unified, explicitAnswer);
    printf("CYCLES usable=%d older-architecture=%d\n", usable, olderArchitecture);
    return [gMissing containsObject:@"name"] || [gMissing containsObject:@"hasUnifiedMemory"];
}

static int row(id<MTLDevice> device, const char *name) {
    NSError *error = nil;
    id pipeline = nil;
    if (!strcmp(name, "tile")) {
        MTLTileRenderPipelineDescriptor *descriptor = [MTLTileRenderPipelineDescriptor new];
        pipeline = [device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone
                                                         reflection:nil error:&error];
        result(name, pipeline, error);
        return 0;
    }

    const char *source = nullptr;
    const char *function = nullptr;
    if (!strcmp(name, "fragment-imageblock")) {
        source = "#include <metal_stdlib>\n#include <metal_imageblocks>\nusing namespace metal;\n"
                 "struct P { float4 color [[raster_order_group(0)]]; };\n"
                 "fragment float4 waived(P p [[imageblock_data]]) { return p.color; }\n"
                 "vertex float4 vertexMain(uint id [[vertex_id]]) { return float4(0); }\n";
        function = "waived";
    } else if (!strcmp(name, "raster-order-groups")) {
        source = "#include <metal_stdlib>\nusing namespace metal;\n"
                 "fragment void waived(texture2d<float, access::read_write> t "
                 "[[texture(0), raster_order_group(0)]], float4 p [[position]]) "
                 "{ t.write(float4(1), uint2(p.xy)); }\n"
                 "vertex float4 vertexMain(uint id [[vertex_id]]) { return float4(0); }\n";
        function = "waived";
    } else if (!strcmp(name, "mesh")) {
        source = "#include <metal_stdlib>\nusing namespace metal;\n"
                 "struct V { float4 position [[position]]; };\n"
                 "using M = mesh<V, void, 1, 1, topology::triangle>;\n"
                 "[[mesh]] void waived(M m) { m.set_primitive_count(0); "
                 "V v; v.position = float4(0); m.set_vertex(0, v); }\n";
        function = "waived";
    } else if (!strcmp(name, "ray-tracing")) {
        source = "#include <metal_stdlib>\n#include <metal_raytracing>\nusing namespace metal;\n"
                 "kernel void waived(raytracing::instance_acceleration_structure scene [[buffer(0)]], "
                 "device uint *out [[buffer(1)]], uint id [[thread_position_in_grid]]) { "
                 "raytracing::intersector<raytracing::instancing, raytracing::triangle_data> i; "
                 "raytracing::ray r(float3(0), float3(0, 0, 1)); "
                 "auto hit = i.intersect(r, scene); "
                 "out[id] = hit.type == raytracing::intersection_type::none ? 0 : 1; }\n";
        function = "waived";
    } else {
        return 2;
    }

    id<MTLLibrary> lib = library(device, source, &error);
    if (!lib) {
        printf("ROW %s library=nil domain=%s error=%s\n", name, error.domain.UTF8String ?: "",
               error.localizedDescription.UTF8String ?: "");
        return 0;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:function]];
    if (!fn) {
        printf("ROW %s function=nil\n", name);
        return 0;
    }
    error = nil;
    if (!strcmp(name, "mesh")) {
        MTLMeshRenderPipelineDescriptor *descriptor = [MTLMeshRenderPipelineDescriptor new];
        descriptor.meshFunction = fn;
        descriptor.rasterizationEnabled = NO;
        pipeline = [device newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone
                                                         reflection:nil error:&error];
    } else if (!strcmp(name, "ray-tracing")) {
        pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
    } else {
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.fragmentFunction = fn;
        descriptor.vertexFunction = [lib newFunctionWithName:@"vertexMain"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    }
    result(name, pipeline, error);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 5) {
            fprintf(stderr, "usage: capability_truth_host PLUGIN TURNIP CACHE selectors|cycles-admission|ROW\n");
            return 2;
        }
        gMissing = [NSMutableSet new];
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!plugin) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
        Open open = (Open)dlsym(plugin, "native_bridge_metal_open");
        setenv("TU_DARWIN_SERVICE", "AGXAccelerator", 1);
        setenv("METAL2VULKAN_BLOCK_MIB", "16", 0);
        id<MTLDevice> device = open ? open(argv[2], argv[3], 0x4e41, missing) : nil;
        if (!device) { fprintf(stderr, "FAIL device\n"); return 1; }
        if (!strcmp(argv[4], "cycles-admission")) return cyclesAdmission(device);
        return !strcmp(argv[4], "selectors") ? selectors(device) : row(device, argv[4]);
    }
}
