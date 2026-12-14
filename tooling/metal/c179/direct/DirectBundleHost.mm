/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>

#include "DirectBundleHost.hpp"
#include "transport.hpp"
#include "NativeGOPWire.h"
#include "gb71_fixture.hpp"
#include "present/DirectScanoutPlanner.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdexcept>
#include <sys/mman.h>
#include <thread>
#include <vector>

using namespace piano::a830;

@interface NSObject (NAMHostPrincipal)
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void*)bytes length:(NSUInteger)length
                                  descriptor:(MTLTextureDescriptor*)descriptor
                                 deallocator:(void (^)(void*, NSUInteger))deallocator;
- (id)initWithAcceleratorPort:(unsigned)port;
- (void)initLimits;
- (void)initFeatureQueries;
- (void)initGPUFamilySupport;
- (void)initWorkarounds;
- (void)initLogBufferResidencySet;
- (BOOL)_registerInterestNotification;
- (BOOL)supportsExtendedXR10Formats;
- (id)_deviceWrapper;
- (void)_setDeviceWrapper:(id)wrapper;
- (unsigned)acceleratorPort;
- (uint64_t)globalTraceObjectID;
- (IOSurfaceRef)_aneIOSurface;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (NSUInteger)getGPUPriority;
- (NSUInteger)maxTextureWidth2D;
- (NSUInteger)maxTextureHeight2D;
@end

namespace {
decltype(&piano_phase3_host_stats) hostStats;
decltype(&piano_phase3_host_offer) offer;
constexpr auto shared = MTLResourceStorageModeShared;

DirectHostStats readStats()
{
    DirectHostStats result;
    hostStats(&result);
    return result;
}

bool icdMapped()
{
    for (uint32_t image = 0; image < _dyld_image_count(); ++image) {
        const auto* path = _dyld_get_image_name(image);
        if (path && std::string_view(path).ends_with("libvulkan_freedreno.dylib"))
            return true;
    }
    return false;
}

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void registrationCase(id<MTLDevice> device)
{
    Class base = objc_getClass("_MTLDevice");
    Class cls = object_getClass(device);
    require(base && [device isKindOfClass:base], "Direct device must inherit the real Metal _MTLDevice");
    require(class_getInstanceSize(cls) == class_getInstanceSize(base), "Direct device adds instance storage");
    unsigned count = 0;
    auto* ivars = class_copyIvarList(cls, &count);
    free(ivars);
    require(count == 0, "Direct device declares Objective-C ivars");
    Protocol* spi = objc_getProtocol("MTLDeviceSPI");
    require([device conformsToProtocol:@protocol(MTLDevice)] && spi && [device conformsToProtocol:spi],
            "Direct device did not declare both Metal device protocols");
    id object = device;
    [object initLimits];
    [object initFeatureQueries];
    [object initGPUFamilySupport];
    [object initWorkarounds];
    [object initLogBufferResidencySet];
    require([object _registerInterestNotification], "Direct registration did not acknowledge interest notification");
    require(device.registryID == hostService + 1 && [object acceleratorPort] == hostService,
            "Direct registration changed the accelerator identity");
    require([object _deviceWrapper] == object, "Direct registration did not provide a default wrapper");
    @autoreleasepool {
        NSObject* wrapper = [NSObject new];
        [object _setDeviceWrapper:wrapper];
        require([object _deviceWrapper] == wrapper, "Direct registration did not return the Metal wrapper");
    }
    require([object _deviceWrapper] == object, "Direct registration retained the weak Metal wrapper");
    printf("Real _MTLDevice registration selectors passed, base and Direct instance size both %zu bytes\n",
           class_getInstanceSize(base));
}

void drawableCase(id<MTLDevice> device)
{
    require([(id)device maxTextureWidth2D] == 16384 && [(id)device maxTextureHeight2D] == 16384,
            "Direct device did not report its 2D texture limits");
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(2048, 1280);
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    require(drawable != nil && drawable.texture.width == 2048 && drawable.texture.height == 1280,
            "QuartzCore did not allocate a 2048x1280 Direct drawable");
    puts("CAMetalLayer nil_drawable=0, texture=2048x1280, device limit=16384x16384");
}

void largeBufferCase(id<MTLDevice> device)
{
    constexpr size_t length = 573734912;
    require(device.maxBufferLength == (UINT64_C(1) << 30), "Direct did not expose the queried 1 GiB limit");
    void* memory = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(memory != MAP_FAILED, "map Feature Matching's no-copy range");
    __block bool released = false;
    @autoreleasepool {
        id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:memory length:length
            options:shared deallocator:^(void* pointer, NSUInteger bytes) {
                munmap(pointer, bytes);
                released = true;
            }];
        if (!buffer)
            munmap(memory, length);
        require(buffer && buffer.length == length && buffer.contents == memory,
                "Direct rejected Feature Matching's no-copy range");
    }
    require(released, "Direct did not release the imported range");
    printf("Imported and released %zu no-copy bytes from the queried 1 GiB limit\n", length);
}

template<class Fn> Fn symbol(const char* name)
{
    auto address = dlsym(RTLD_DEFAULT, name);
    require(address != nullptr, name);
    return reinterpret_cast<Fn>(address);
}

void finish(id<MTLCommandBuffer> commands)
{
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted,
            commands.error.localizedDescription.UTF8String ?: "command buffer did not complete");
}

id<MTLLibrary> library(id<MTLDevice> device, const char* path)
{
    NSError* error = nil;
    auto result = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    require(result != nil, error.localizedDescription.UTF8String ?: "load metallib");
    return result;
}

// Execute the singleton builder passes on Apple Metal with the decoded Direct
// buffers. The mock validates the resulting A830 tree when the trace is submitted.
static id<MTLCommandQueue> referenceQueue;
static std::array<id<MTLComputePipelineState>, 5> referencePasses;
static unsigned passIndex;
static uint64_t expectedRoot;
static void completeBvh(const detail::MockDispatch& dispatch)
{
    @autoreleasepool {
        if (passIndex == referencePasses.size()) {
            require(dispatch.acceleration_structures[7] == expectedRoot, "missing Direct TLAS root");
            ++passIndex;
            return;
        }
        require(passIndex < referencePasses.size() && dispatch.local[0] == 64 &&
                dispatch.groups[0] == 1, "unexpected singleton builder dispatch");
        auto command = [referenceQueue commandBuffer];
        auto encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:referencePasses[passIndex++]];
        std::array<id<MTLBuffer>, 6> buffers{};
        for (unsigned i = 0; i < buffers.size(); ++i) {
            const auto bytes = dispatch.arguments[i].bytes;
            if (bytes.empty())
                continue;
            buffers[i] = [referenceQueue.device newBufferWithBytes:bytes.data() length:bytes.size() options:shared];
            require(buffers[i], "Apple BVH reference allocation");
            [encoder setBuffer:buffers[i] offset:0 atIndex:i];
        }
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [encoder endEncoding];
        finish(command);
        for (unsigned i : {0u, 1u}) {
            const auto bytes = dispatch.arguments[i].bytes;
            if (!bytes.empty())
                std::memcpy(bytes.data(), buffers[i].contents, bytes.size());
        }
    }
}

void rayTracingCase(id<MTLDevice> device, NSString* bundle, NSString* fixtures, bool fuse)
{
    require(device.supportsRaytracing == fuse && !device.supportsRaytracingFromRender, "Direct RT capability");
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands accelerationStructureCommandEncoder];
    if (!fuse) {
        require(!encoder && ![device newAccelerationStructureWithSize:256], "RT exposed without fuse");
        finish(commands);
        return;
    }
    require(encoder, "missing acceleration encoder");
    auto apple = MTLCreateSystemDefaultDevice();
    referenceQueue = [apple newCommandQueue];
    auto kernels = library(apple, [bundle stringByAppendingPathComponent:@"Contents/Resources/gpu_bvh.metallib"].fileSystemRepresentation);
    NSArray* names = @[@"bvh_encode_geometry", @"bvh_header", @"bvh_instance_bounds", @"bvh_encode_instances", @"bvh_header"];
    for (unsigned i = 0; i < referencePasses.size(); ++i) {
        auto fn = [kernels newFunctionWithName:names[i]];
        referencePasses[i] = [apple newComputePipelineStateWithFunction:fn error:nil];
        require(referencePasses[i], "Apple BVH reference pipeline");
    }
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(completeBvh);
    const float vertices[] = {0,0,0, 1,0,0, 0,1,0};
    auto tri = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    tri.vertexBuffer = [device newBufferWithBytes:vertices length:sizeof(vertices) options:shared];
    tri.vertexStride = 12;
    tri.triangleCount = 1;
    tri.opaque = YES;
    auto mesh = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    mesh.geometryDescriptors = @[tri];
    auto blas = [device newAccelerationStructureWithDescriptor:mesh];
    require(blas && blas.size == 256, "Direct BLAS size");
    // Exercise Direct's implicit scratch extension to the nonnull SDK method.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnonnull"
    [encoder buildAccelerationStructure:blas descriptor:mesh scratchBuffer:nil scratchBufferOffset:0];
#pragma clang diagnostic pop
    MTLAccelerationStructureInstanceDescriptor instance{};
    for (unsigned i = 0; i < 3; ++i)
        instance.transformationMatrix.columns[i].elements[i] = 1;
    instance.mask = 255;
    auto scene = [MTLInstanceAccelerationStructureDescriptor descriptor];
    scene.instancedAccelerationStructures = @[blas];
    scene.instanceDescriptorBuffer = [device newBufferWithBytes:&instance length:sizeof(instance) options:shared];
    scene.instanceCount = 1;
    auto sizes = [device accelerationStructureSizesWithDescriptor:scene];
    // Force separate BLAS and TLAS heaps so the mock needs both residency IBs.
    auto tlas = [device newAccelerationStructureWithSize:16 * 1024 * 1024];
    auto scratch = [device newBufferWithLength:sizes.buildScratchBufferSize + 256 options:shared];
    require(tlas && sizes.accelerationStructureSize == 512 && scratch, "Direct TLAS storage");
    expectedRoot = tlas.gpuResourceID._impl;
    [encoder buildAccelerationStructure:tlas descriptor:scene scratchBuffer:scratch scratchBufferOffset:256];
    [encoder endEncoding];
    auto shaders = library(device, [fixtures stringByAppendingPathComponent:@"intersector.metallib"].fileSystemRepresentation);
    auto fn = [shaders newFunctionWithName:@"trace_instanced"];
    NSError* error = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "Direct ray query pipeline");
    auto encodeRay = [&](id<MTLCommandBuffer> work) {
        auto trace = [work computeCommandEncoder];
        [trace setComputePipelineState:pipeline];
        [trace setBuffer:[device newBufferWithLength:36 * 64 options:shared] offset:0 atIndex:0];
        [trace setBuffer:[device newBufferWithLength:40 * 64 options:shared] offset:0 atIndex:1];
        [trace setAccelerationStructure:tlas atBufferIndex:7];
        [trace dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [trace endEncoding];
    };
    encodeRay(commands);
    finish(commands);
    callback(nullptr);
    auto stats = readStats();
    require(passIndex == 6 && stats.compute == 3 && stats.retired == 3, "Direct build and trace order");
    // A new encoded build cannot use the old valid header as proof of
    // completion. Leave it uncommitted and try to trace from another queue.
    auto pending = [[device newCommandQueue] commandBuffer];
    auto rebuild = [pending accelerationStructureCommandEncoder];
    [rebuild buildAccelerationStructure:tlas descriptor:scene scratchBuffer:scratch scratchBufferOffset:256];
    [rebuild endEncoding];
    require(!pending.error, "record a pending Direct TLAS rebuild");
    auto early = [[device newCommandQueue] commandBuffer];
    encodeRay(early);
    [early commit];
    [early waitUntilCompleted];
    require(early.status == MTLCommandBufferStatusError && readStats().compute == stats.compute,
            "trace consumed a TLAS before its rebuild fence");
    puts("Apple-executed Direct BLAS/TLAS, validated root at slot 7, three retired fences, pending rebuild protected");
}

struct PixelSurface {
    PixelSurface(unsigned w, unsigned h, bool half)
        : PixelSurface(w, h, half ? present::kFourccRgba16f : present::kFourccBgra8, half ? 8 : 4) {}
    PixelSurface(unsigned w, unsigned h, uint32_t code, unsigned pixel)
    {
        NSDictionary* properties = @{
            (__bridge NSString*)kIOSurfaceWidth: @(w),
            (__bridge NSString*)kIOSurfaceHeight: @(h),
            (__bridge NSString*)kIOSurfacePixelFormat: @(code),
            (__bridge NSString*)kIOSurfaceBytesPerElement: @(pixel),
            (__bridge NSString*)kIOSurfaceBytesPerRow: @((w * pixel + 63) & ~63u),
        };
        surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetBaseAddress(surface), "allocate IOSurface");
    }
    ~PixelSurface() { CFRelease(surface); }
    PixelSurface(const PixelSurface&) = delete;
    IOSurfaceRef surface = nullptr;
};

struct Vertex { float xyzw[4], uv[2]; };
const std::array vertices{
    Vertex{{-.8f,-.8f,.2f,1}, {0,0}},
    Vertex{{ .8f,-.8f,.2f,1}, {1,0}},
    Vertex{{ .8f, .8f,.2f,1}, {1,1}},
};
const std::array<uint16_t, 3> indices{0, 1, 2};

id<MTLRenderPipelineState> renderPipeline(id<MTLDevice> device, id<MTLLibrary> shaders,
                                         MTLPixelFormat format, bool mesh, bool msaa, bool textured)
{
    auto* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [shaders newFunctionWithName:textured ? @"quad_vs" : @"mesh_vs"];
    descriptor.fragmentFunction = [shaders newFunctionWithName:msaa ? @"msaa_fs" :
        format == MTLPixelFormatRGBA16Float ? @"hdr_fs" : textured ? @"textured_fs" : @"flat_fs"];
    descriptor.rasterSampleCount = msaa ? 4 : 1;
    descriptor.depthAttachmentPixelFormat = mesh ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid;
    descriptor.colorAttachments[0].pixelFormat = format;
    if (textured) {
        auto* color = descriptor.colorAttachments[0];
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    auto* vertex = [MTLVertexDescriptor new];
    vertex.attributes[0].format = MTLVertexFormatFloat4;
    vertex.attributes[3].format = MTLVertexFormatFloat2;
    vertex.attributes[3].offset = 16;
    vertex.layouts[0].stride = sizeof(Vertex);
    descriptor.vertexDescriptor = vertex;
    NSError* error = nil;
    auto result = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    require(result != nil, error.localizedDescription.UTF8String ?: "create graphics pipeline");
    return result;
}

void encodeRender(id<MTLDevice> device, id<MTLCommandBuffer> commands, id<MTLLibrary> shaders,
                  id<MTLTexture> target, bool mesh, bool msaa, bool textured, id<MTLTexture> source = nil)
{
    auto pipeline = renderPipeline(device, shaders, target.pixelFormat, mesh, msaa, textured);
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto* color = pass.colorAttachments[0];
    color.texture = target;
    color.loadAction = MTLLoadActionClear;
    color.storeAction = MTLStoreActionStore;
    color.clearColor = MTLClearColorMake(.2, .4, .6, 1);
    if (msaa) {
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:target.pixelFormat
                                    width:target.width height:target.height mipmapped:NO];
        descriptor.textureType = MTLTextureType2DMultisample;
        descriptor.sampleCount = 4;
        descriptor.storageMode = MTLStorageModeMemoryless;
        descriptor.usage = MTLTextureUsageRenderTarget;
        color.texture = [device newTextureWithDescriptor:descriptor];
        require(color.texture != nil, "allocate 4x color texture");
        color.resolveTexture = target;
        color.storeAction = MTLStoreActionMultisampleResolve;
    }
    if (mesh) {
        auto* depth = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                              width:target.width height:target.height mipmapped:NO];
        depth.storageMode = MTLStorageModePrivate;
        depth.usage = MTLTextureUsageRenderTarget;
        pass.depthAttachment.texture = [device newTextureWithDescriptor:depth];
        require(pass.depthAttachment.texture != nil, "allocate depth attachment");
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = 1;
    }
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, commands.error.localizedDescription.UTF8String ?: "create render encoder");
    [encoder setRenderPipelineState:pipeline];
    [encoder setViewport:MTLViewport{0, 0, double(target.width), double(target.height), 0, 1}];
    [encoder setScissorRect:MTLScissorRect{0, 0, target.width, target.height}];
    [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared] offset:0 atIndex:0];
    if (textured) {
        const std::array<float, 4> offset{}, tint{.2f, .5f, .8f, .5f};
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentBytes:tint.data() length:sizeof(tint) atIndex:4];
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        auto texture = source ?: [device newTextureWithDescriptor:d];
        auto* s = [MTLSamplerDescriptor new];
        s.minFilter = MTLSamplerMinMagFilterLinear;
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentSamplerState:[device newSamplerStateWithDescriptor:s] atIndex:0];
    }
    if (mesh) {
        auto* descriptor = [MTLDepthStencilDescriptor new];
        descriptor.depthCompareFunction = MTLCompareFunctionLess;
        descriptor.depthWriteEnabled = YES;
        [encoder setDepthStencilState:[device newDepthStencilStateWithDescriptor:descriptor]];
        [encoder setCullMode:MTLCullModeBack];
        id<MTLBuffer> indexBuffer = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                            indexBuffer:indexBuffer indexBufferOffset:0 instanceCount:4];
    } else {
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
}

id<MTLTexture> makeTarget(id<MTLDevice> device, const PixelSurface& surface)
{
    const bool half = IOSurfaceGetPixelFormat(surface.surface) == present::kFourccRgba16f;
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:half ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm
                             width:IOSurfaceGetWidth(surface.surface) height:IOSurfaceGetHeight(surface.surface) mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;
    auto target = [device newTextureWithDescriptor:descriptor iosurface:surface.surface plane:0];
    require(target && target.iosurface == surface.surface, "import and retain the IOSurface Metal view");
    return target;
}
} // namespace

@interface NAMTestDrawable : NSObject <MTLDrawable>
@property(nonatomic,strong) id<MTLTexture> texture;
@property(nonatomic) uint32_t format;
@end
@implementation NAMTestDrawable
- (void)present
{
    const auto surface = self.texture.iosurface;
    offer(IOSurfaceGetBaseAddress(surface), IOSurfaceGetAllocSize(surface),
          IOSurfaceGetBytesPerRow(surface), self.format);
}
- (void)presentAtTime:(CFTimeInterval)time { (void)time; [self present]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { (void)duration; [self present]; }
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 1; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)handler { (void)handler; }
@end

namespace {
void planeCase(id<MTLDevice> device)
{
    for (const bool wide : {false, true}) {
        const unsigned element = wide ? 2 : 1;
        const auto plane = [](unsigned w, unsigned h, unsigned bytes, unsigned offset) {
            return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w),
                     (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                     (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @128,
                     (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(bytes),
                     (__bridge NSString*)kIOSurfacePlaneOffset: @(offset),
                     (__bridge NSString*)kIOSurfacePlaneSize: @(128 * h)};
        };
        auto properties = @{(__bridge NSString*)kIOSurfaceWidth: @64,
                            (__bridge NSString*)kIOSurfaceHeight: @34,
                            (__bridge NSString*)kIOSurfacePixelFormat: @(wide ? 'x420' : '420v'),
                            (__bridge NSString*)kIOSurfaceAllocSize: @16384,
                            (__bridge NSString*)kIOSurfacePlaneInfo:
                                @[plane(64, 34, element, 0), plane(32, 17, 2 * element, 8192)]};
        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        require(surface && IOSurfaceGetPlaneCount(surface) == 2, "allocate two-plane IOSurface");
        id<MTLTexture> views[2];
        for (unsigned i = 0; i < 2; ++i) {
            const auto format = wide ? (i ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm)
                                     : (i ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm);
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                 width:64 >> i height:34 >> i mipmapped:NO];
            desc.storageMode = MTLStorageModeShared;
            desc.usage = MTLTextureUsageShaderRead;
            auto t = views[i] = [device newTextureWithDescriptor:desc iosurface:surface plane:i];
            require(t && t.iosurface == surface && t.iosurfacePlane == i &&
                    t.bufferOffset == i * 8192 && t.bufferBytesPerRow == 128, "preserve plane geometry");
            const uint32_t pixel = 0xffc08040;
            const auto bytes = element << i;
            [t replaceRegion:MTLRegionMake2D(t.width - 1, t.height - 1, 1, 1) mipmapLevel:0
                   withBytes:&pixel bytesPerRow:bytes];
            auto* last = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, i)) +
                         128 * (t.height - 1) + bytes * (t.width - 1);
            require(!memcmp(last, &pixel, bytes), "plane view aliases the last texel");
        }
        require(views[0].buffer.gpuAddress == views[1].buffer.gpuAddress, "share one IOSurface mapping");
        CFRelease(surface);
    }
    finish([[device newCommandQueue] commandBuffer]);
}

void xrCase(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    require(![(id)device supportsExtendedXR10Formats], "XR10 sampling must keep SDR device capabilities");
    PixelSurface output(64, 32, false);
    auto target = makeTarget(device, output);
    auto queue = [device newCommandQueue];
    auto kernel = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"xr_compute"] error:nil];
    auto outputBuffer = [device newBufferWithLength:16 options:shared];
    require(kernel && outputBuffer, "create XR10 compute pipeline and result buffer");
    for (const auto format : {MTLPixelFormatBGR10_XR, MTLPixelFormatBGRA10_XR}) {
        const bool packed = format == MTLPixelFormatBGR10_XR;
        const unsigned bytes = packed ? 4 : 8;
        const std::array codes{0, packed ? 'w30r' : 'w40a', packed ? '&w3r' : '&w4a'};
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:17 height:5 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        for (auto code : codes) {
            id<MTLTexture> input;
            if (code) {
                PixelSurface source(17, 5, code, bytes);
                input = [device newTextureWithDescriptor:desc iosurface:source.surface plane:0];
                require(input && input.iosurface == source.surface && !input.iosurfacePlane &&
                        input.bufferBytesPerRow == IOSurfaceGetBytesPerRow(source.surface),
                        "retain sampled XR10 IOSurface and exact plane pitch");
            } else {
                input = [device newTextureWithDescriptor:desc];
            }
            require(input && input.pixelFormat == format, "create sampled XR10 texture");
            const uint64_t pixel = packed ? 0xc81dfe00u : 0x9fc02040df808000ull;
            uint64_t result = 0;
            const auto region = MTLRegionMake2D(16, 4, 1, 1);
            [input replaceRegion:region mipmapLevel:0 withBytes:&pixel bytesPerRow:bytes];
            [input getBytes:&result bytesPerRow:bytes fromRegion:region mipmapLevel:0];
            require(result == pixel, "XR10 raw bytes survive shared texture transfer");
            if (code) {
                auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(input.iosurface));
                require(!std::memcmp(base + input.bufferBytesPerRow * 4 + 16 * bytes, &pixel, bytes),
                        "Direct XR10 texture aliases the client IOSurface");
            }
            auto command = [queue commandBuffer];
            encodeRender(device, command, shaders, target, false, false, true, input);
            auto encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:kernel];
            [encoder setTexture:input atIndex:0];
            [encoder setBuffer:outputBuffer offset:0 atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
            finish(command);
        }
    }
    const auto stats = readStats();
    require(stats.draws == 6 && stats.dispatches == 6 && !stats.blits, "XR10 draws and dispatches without blits");
    puts("XR10 SDR capability off, two owned textures and four IOSurface aliases sampled");
}

void renderCase(id<MTLDevice> device, id<MTLLibrary> shaders, std::string_view scenario)
{
    const bool hdr = scenario == "hdr";
    const bool mesh = scenario == "mesh";
    const bool msaa = scenario == "msaa";
    const bool scanout = !mesh;
    const bool textured = !hdr && !mesh && !msaa;
    PixelSurface image(mesh ? 1600 : scanoutWidth, mesh ? 900 : scanoutHeight, hdr);
    auto target = makeTarget(device, image);
    constexpr std::array<uint16_t,4> half{0x3c00,0x3800,0x3400,0x3c00};
    constexpr uint32_t bgra = 0x00123456;
    std::memcpy(IOSurfaceGetBaseAddress(image.surface), hdr ? (const void*)half.data() : &bgra, hdr ? sizeof(half) : sizeof(bgra));
    auto commands = [[device newCommandQueue] commandBuffer];
    encodeRender(device, commands, shaders, target, mesh, msaa, textured);
    if (scanout) {
        auto* drawable = [NAMTestDrawable new];
        drawable.texture = target;
        drawable.format = hdr ? NGP_RGBA16F_LINEAR : NGP_BGRX8888;
        [commands presentDrawable:drawable];
    }
    finish(commands);
    if (scanout) {
        for (int wait = 0; wait != 400 && !readStats().swaps; ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto stats = readStats();
    require(stats.renders >= 1 && stats.draws >= 1 && stats.importedWrites >= 1, "native graphics did not retire an imported color write");
    if (mesh)
        require(stats.tiles > 1 && stats.binDraws >= 1, "indexed depth pass did not produce multi-tile GMEM and binning");
    if (msaa)
        require(stats.resolves >= 1, "4x pass did not emit hardware resolve to the IOSurface");
    if (scanout) {
        const uint32_t expected = hdr ? 0xffff0000u | (uint32_t(native_half::code(0x3800, false)) << 8) |
                                                native_half::code(0x3400, false) : 0xff123456u;
        require(stats.swaps == 1 && stats.scanoutSuccess == 1 && stats.pixel == expected &&
                (stats.order & 0xffu) == 0x31, "scanout did not retire after the render fence or match its reference");
    }
    printf("%.*s graphics=%u draws=%u bin=%u tiles=%u resolves=%u swaps=%u\n", int(scenario.size()), scenario.data(),
           stats.renders, stats.draws, stats.binDraws, stats.tiles, stats.resolves, stats.swaps);
}

MTLPixelFormat imageFormat(PixelFormat format)
{
    switch (format) {
    case PixelFormat::r16_float: return MTLPixelFormatR16Float;
    case PixelFormat::r16_uint: return MTLPixelFormatR16Uint;
    case PixelFormat::rg16_float: return MTLPixelFormatRG16Float;
    case PixelFormat::rgba8_uint: return MTLPixelFormatRGBA8Uint;
    case PixelFormat::r32_float: return MTLPixelFormatR32Float;
    case PixelFormat::r32_uint: return MTLPixelFormatR32Uint;
    default: throw std::invalid_argument("unmapped fixture image");
    }
}

void mixedCase(id<MTLDevice> device, id<MTLLibrary> shaders, id<MTLLibrary> computeShaders)
{
    constexpr const char* names[] = {"background-blur", "fluid-simulation", "photo-filter", "face-tracking",
        "horizon-detection", "super-resolution", "video-filter", "raw", "feature-matching", "particle-physics", "path-tracer"};
    auto queue = [device newCommandQueue];
    for (const char* shape : names) {
        const auto fixture = gb71::make_fixture(shape);
        NSMutableArray<id<MTLBuffer>>* buffers = [NSMutableArray array];
        id<MTLHeap> heap = nil;
        if (fixture.heap) {
            auto* heapDescriptor = [MTLHeapDescriptor new];
            heapDescriptor.type = MTLHeapTypePlacement;
            heapDescriptor.storageMode = MTLStorageModeShared;
            heapDescriptor.size = 16384 * fixture.buffers.size();
            heap = [device newHeapWithDescriptor:heapDescriptor];
            require(heap != nil, "create placement heap");
        }
        for (const auto& spec : fixture.buffers) {
            id<MTLBuffer> buffer = spec.alias ? buffers[*spec.alias] : heap ?
                [heap newBufferWithLength:spec.size() options:shared offset:buffers.count * 16384] :
                [device newBufferWithLength:spec.size() options:shared];
            require(buffer != nil, "allocate compute input");
            if (!spec.initial.empty())
                std::memcpy(buffer.contents, spec.initial.data(), spec.initial.size());
            [buffers addObject:buffer];
        }
        NSMutableArray<id<MTLTexture>>* images = [NSMutableArray array];
        for (const auto& spec : fixture.images) {
            auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:imageFormat(spec.format)
                                            width:spec.width height:spec.height mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            auto texture = [device newTextureWithDescriptor:d];
            require(texture != nil, "allocate compute texture");
            if (!spec.initial.empty())
                [texture replaceRegion:MTLRegionMake2D(0, 0, spec.width, spec.height) mipmapLevel:0
                             withBytes:spec.initial.data() bytesPerRow:spec.row_bytes()];
            [images addObject:texture];
        }
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        for (const auto& step : fixture.steps) {
            NSString* entry = @(step.entry);
            NSError* error = nil;
            id<MTLFunction> function = nil;
            if (step.constants.empty()) {
                function = [computeShaders newFunctionWithName:entry];
            } else {
                auto* constants = [MTLFunctionConstantValues new];
                for (const auto& value : step.constants) {
                    if (value.name.empty()) {
                        [constants setConstantValue:value.bytes.data() type:MTLDataType(value.metal_data_type) atIndex:value.index];
                    } else {
                        NSString* name = [[NSString alloc] initWithBytes:value.name.data() length:value.name.size()
                                                               encoding:NSUTF8StringEncoding];
                        [constants setConstantValue:value.bytes.data() type:MTLDataType(value.metal_data_type) withName:name];
                    }
                }
                function = [computeShaders newFunctionWithName:entry constantValues:constants error:&error];
            }
            require(function != nil, error.localizedDescription.UTF8String ?: step.entry);
            auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
            require(pipeline && pipeline.threadExecutionWidth == 32, error.localizedDescription.UTF8String ?: "build compute pipeline");
            [compute setComputePipelineState:pipeline];
            for (unsigned i = 0; i < step.buffers.size(); ++i)
                [compute setBuffer:step.buffers[i] >= 0 ? buffers[step.buffers[i]] : nil offset:0 atIndex:i];
            for (unsigned i = 0; i < step.textures.size(); ++i)
                [compute setTexture:images[step.textures[i]] atIndex:i];
            for (auto amount : step.shared)
                [compute setThreadgroupMemoryLength:amount.length atIndex:amount.index];
            [compute dispatchThreadgroups:MTLSizeMake(step.groups[0],step.groups[1],step.groups[2])
                    threadsPerThreadgroup:MTLSizeMake(step.local[0],step.local[1],step.local[2])];
        }
        [compute endEncoding];

        std::array<uint32_t,64> pixels;
        pixels.fill(0xabababab);
        auto a = [device newBufferWithLength:sizeof(pixels) options:shared];
        auto b = [device newBufferWithLength:sizeof(pixels) options:shared];
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        auto texture = [device newTextureWithDescriptor:d];
        auto texture2 = [device newTextureWithDescriptor:d];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit fillBuffer:a range:NSMakeRange(0, sizeof(pixels)) value:0xab];
        [blit copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:sizeof(pixels)];
        [blit copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:sizeof(pixels) sourceSize:MTLSizeMake(8,8,1)
                     toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit copyFromTexture:texture toTexture:texture2];
        [blit fillBuffer:b range:NSMakeRange(0, sizeof(pixels)) value:0];
        [blit copyFromTexture:texture2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                      toBuffer:b destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:sizeof(pixels)];
        [blit endEncoding];
        PixelSurface image(64,32,false);
        encodeRender(device, commands, shaders, makeTarget(device, image), false, false, false);

        const auto before = readStats();
        try { finish(commands); }
        catch (const std::exception& e) { throw std::runtime_error(std::string(shape) + ": " + e.what()); }
        const auto after = readStats();
        require(after.compute == before.compute + 1 && after.dispatches == before.dispatches + fixture.steps.size() &&
                after.inlineBlits == before.inlineBlits + 6 && after.blits == before.blits &&
                after.renders == before.renders + 1 && (after.order & UINT64_C(0xff)) == UINT64_C(0x13),
                "mixed Metal encoder order did not match one compute/blit submit followed by render");
        require(!std::memcmp(b.contents, pixels.data(), sizeof(pixels)), "GPU blit packet reference did not preserve its bytes");
        printf("GB7.1 %s: %zu Direct dispatches and six blits in one submit, followed by render\n",
               shape, fixture.steps.size());
    }
    printf("GB7.1 11/11 mixed Metal command buffers; zero Vulkan loads and submissions\n");
}

void heapCase(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    auto* desc = [MTLHeapDescriptor new];
    desc.storageMode = MTLStorageModeShared;
    desc.size = 8192;
    auto heap = [device newHeapWithDescriptor:desc];
    require(heap && heap.type == MTLHeapTypeAutomatic && heap.size == 8192 &&
            heap.currentAllocatedSize == heap.size && heap.usedSize == 0, "automatic heap capacity");
    auto bufferSize = [device heapBufferSizeAndAlignWithLength:257 options:shared];
    require(bufferSize.size == 512 && bufferSize.align == 256, "heap buffer alignment");
    auto* image = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
    image.storageMode = MTLStorageModeShared;
    image.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    auto textureSize = [device heapTextureSizeAndAlignWithDescriptor:image];
    require(textureSize.align == 4096 && textureSize.size == 4096, "heap texture alignment");
    // Sanitizer instrumentation can inhibit ARC's autoreleased-return-value
    // optimization. Leave only our strong reference before testing reclamation.
    id<MTLBuffer> first;
    @autoreleasepool {
        first = [heap newBufferWithLength:257 options:shared];
    }
    auto second = [heap newBufferWithLength:256 options:shared];
    auto texture = [heap newTextureWithDescriptor:image];
    require(first && second && texture && texture.heap == heap && first.heap == heap &&
            second.gpuAddress == first.gpuAddress + 512, "automatic allocations overlap or are misaligned");
    require(heap.usedSize == 4864 && [heap maxAvailableSizeWithAlignment:4096] == 0 &&
            [heap maxAvailableSizeWithAlignment:256] == 3328 && [heap maxAvailableSizeWithAlignment:3] == 0,
            "automatic heap fragmentation");
    require(![heap newBufferWithLength:256 options:shared offset:0], "automatic heap accepted explicit offset");
    const auto recycled = first.gpuAddress;
    first = nil;
    auto reuse = [heap newBufferWithLength:255 options:shared];
    require(reuse && reuse.gpuAddress == recycled && heap.usedSize == 4608, "released hole was not reused");
    [reuse makeAliasable];
    require(reuse.isAliasable && heap.usedSize == 4352, "explicit aliasing did not release the reservation");
    auto alias = [heap newBufferWithLength:256 options:shared];
    require(alias.gpuAddress == recycled, "explicit alias did not reuse the reservation");

    desc.type = MTLHeapTypePlacement;
    auto placed = [device newHeapWithDescriptor:desc];
    auto at = [placed newBufferWithLength:256 options:shared offset:256];
    auto overlay = [placed newBufferWithLength:16 options:shared offset:256];
    auto tex = [placed newTextureWithDescriptor:image offset:4096];
    require(at && overlay && tex && at.heapOffset == 256 && tex.heapOffset == 4096 && at.gpuAddress == overlay.gpuAddress,
            "placement and overlapping offsets were not honored");
    require(![placed newBufferWithLength:256 options:shared offset:128] &&
            ![placed newBufferWithLength:1 options:shared offset:NSUIntegerMax] &&
            ![placed newBufferWithLength:257 options:shared offset:7936] &&
            ![placed newBufferWithLength:16 options:MTLResourceStorageModePrivate offset:0] &&
            ![placed newTextureWithDescriptor:image offset:256] && ![placed newTextureWithDescriptor:image],
            "placement heap accepted an invalid resource range or mode");
    std::array<uint32_t, 64> pixels{}, result{};
    pixels.fill(0x097ef23c);
    [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:32];
    [tex getBytes:result.data() bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    require(result == pixels, "placement texture CPU I/O used the wrong range");

    // GPU work retains a reservation even after the app releases the Metal object.
    desc.type = MTLHeapTypeAutomatic;
    desc.size = 4096;
    auto pendingHeap = [device newHeapWithDescriptor:desc];
    auto commands = [[device newCommandQueue] commandBuffer];
    @autoreleasepool {
        auto pending = [pendingHeap newBufferWithLength:4096 options:shared];
        auto function = [shaders newFunctionWithName:@"generic_private"];
        auto pipeline = [device newComputePipelineStateWithFunction:function error:nil];
        auto enc = [commands computeCommandEncoder];
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:pending offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [enc endEncoding];
    }
    require(![pendingHeap newBufferWithLength:4 options:shared], "command buffer released a recorded heap range early");
    finish(commands);
    require(pendingHeap.usedSize == 0 && [pendingHeap newBufferWithLength:4096 options:shared],
            "command completion did not release the heap range");

    const size_t page = size_t(getpagesize());
    auto* pages = mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "allocate host pages for no-copy subrange");
    auto* address = static_cast<std::byte*>(pages) + 64;
    const size_t length = page + 8;
    __block bool released = false;
    @autoreleasepool {
        auto imported = [device newBufferWithBytesNoCopy:address length:length options:shared
            deallocator:^(void* data, NSUInteger size) { released = data == address && size == length; }];
        require(imported && imported.contents == address && imported.length == length,
                "no-copy buffer did not preserve the caller's page subrange");
        auto work = [[device newCommandQueue] commandBuffer];
        auto encoder = [work blitCommandEncoder];
        [encoder fillBuffer:imported range:NSMakeRange(4, 4) value:0x71];
        [encoder endEncoding];
        finish(work);
        require(address[3] == std::byte{} && address[4] == std::byte{0x71} && address[8] == std::byte{},
                "imported buffer blit crossed its range");
    }
    require(released, "no-copy deallocator did not receive the original range");
    @autoreleasepool {
        auto odd = [device newBufferWithBytesNoCopy:address + 3 length:257 options:shared deallocator:nil];
        require(odd && odd.contents == address + 3 && odd.length == 257 &&
                (odd.gpuAddress & 4095) == 67, "byte-aligned no-copy buffer");
        auto function = [shaders newFunctionWithName:@"generic_private"];
        auto pipeline = [device newComputePipelineStateWithFunction:function error:nil];
        auto command = [[device newCommandQueue] commandBuffer];
        auto compute = [command computeCommandEncoder];
        [compute setComputePipelineState:pipeline];
        [compute setBuffer:odd offset:0 atIndex:0];
        [compute dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [compute endEncoding];
        finish(command);
    }
    @autoreleasepool {
        auto backing = [device newBufferWithBytesNoCopy:address length:1089 options:shared deallocator:nil];
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:16 height:4 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        auto texture = [backing newTextureWithDescriptor:desc offset:64 bytesPerRow:256];
        require(texture && texture.bufferOffset == 64 && texture.buffer == backing,
                "no-copy linear texture with sub-page head and tail");
        require(![backing newTextureWithDescriptor:desc offset:128 bytesPerRow:256],
                "no-copy texture exposed page padding");
        uint32_t pixel = 0x77331122;
        [texture replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&pixel bytesPerRow:4];
        require(!std::memcmp(address + 64, &pixel, sizeof(pixel)), "texture aliases caller storage");
    }
    released = false;
    @autoreleasepool {
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:16 height:4 mipmapped:NO];
        auto* start = address + 3;
        constexpr size_t extent = 1025;
        start[-1] = start[extent] = std::byte{0x73};
        auto texture = [(id)device newTextureWithBytesNoCopy:start length:extent descriptor:desc
            deallocator:^(void* ptr, NSUInteger n) { released = ptr == start && n == extent; }];
        require(texture && texture.buffer.contents == start && texture.bufferBytesPerRow == 256,
                "private no-copy image range and pitch");
        auto work = [[device newCommandQueue] commandBuffer];
        auto blit = [work blitCommandEncoder];
        auto data = [device newBufferWithLength:1024 options:shared];
        std::memset(data.contents, 0x53, 1024);
        [blit copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:1024
            sourceSize:MTLSizeMake(16,4,1) toTexture:texture destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        finish(work);
        require(start[0] == std::byte{0x53} && start[831] == std::byte{0x53} &&
                start[-1] == std::byte{0x73} && start[extent] == std::byte{0x73}, "unaligned image blit guards");
    }
    require(released, "no-copy texture keeps caller and deallocator alive until retirement");
    munmap(pages, page * 2);
    puts("Automatic and placement buffers and textures, aliasing, bounds and GPU lease lifetime passed");
}

void pipelinedCase(id<MTLDevice> device, id<MTLLibrary> shaders, std::string_view scenario)
{
    const bool timeout = scenario == "pipeline-timeout";
    const bool busy = scenario == "pipeline-busy";
    auto queue = [device newCommandQueue];
    auto function = [shaders newFunctionWithName:@"generic_private"];
    auto pipeline = [device newComputePipelineStateWithFunction:function error:nil];
    auto releases = std::make_shared<std::atomic<unsigned>>(0);
    auto first = [queue commandBuffer];
    auto second = [queue commandBuffer];
    __block unsigned order = 0;
    auto append = [&](id<MTLCommandBuffer> cb, id<MTLBuffer> buffer) {
        auto encoder = [cb computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding];
    };
    @autoreleasepool {
        for (id<MTLCommandBuffer> cb in @[first, second]) {
            void* pages = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            require(pages != MAP_FAILED, "pipeline import allocation");
            auto buffer = [device newBufferWithBytesNoCopy:pages length:16384 options:shared
                deallocator:^(void* address, NSUInteger length) {
                    ++*releases;
                    munmap(address, length);
                }];
            require(buffer != nil, "pipeline import");
            append(cb, buffer);
        }
    }
    [first addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 1; }];
    [second addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 2; }];
    const auto before = readStats();
    [first enqueue];
    [second commit];
    require(readStats().compute == before.compute, "crossed an enqueue hole");
    [first commit];
    if (!timeout && !busy) {
        auto wait = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
        auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
        const bool held = wait();
        const auto snapshot = readStats();
        const bool live = first.status == MTLCommandBufferStatusScheduled &&
            second.status == MTLCommandBufferStatusScheduled && releases->load() == 0;
        release();
        require(held && live && snapshot.compute == before.compute + 2 && snapshot.retired == before.retired,
                "two queued commands must stay live behind the held tail fence");
    }
    [second waitUntilCompleted];
    [first waitUntilCompleted];
    const auto after = readStats();
    const auto expected = timeout ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    require(first.status == expected && second.status == expected && order == 12 &&
            after.compute == before.compute + 2 && after.waits == before.waits + (busy ? 2 : 1) &&
            after.busy == before.busy + busy && after.retired == before.retired + (timeout ? 0 : 2) &&
            releases->load() == (timeout ? 0 : 2), "paired completion, timeout retention or Busy retry");
    if (timeout) {
        auto next = [queue commandBuffer];
        [next commit];
        [next waitUntilCompleted];
        require(next.status == MTLCommandBufferStatusError, "timeout did not latch connection loss");
        puts("Both timed-out imports retained and connection loss latched");
        return;
    }
    auto chunks = [queue commandBuffer];
    for (unsigned i = 0; i < 33; ++i)
        append(chunks, [device newBufferWithLength:256 options:shared]);
    finish(chunks);
    const auto done = readStats();
    require(done.compute == after.compute + 3 && done.retired == after.retired + 3 &&
            done.waits == after.waits + (busy ? 3 : 2) && done.dispatches == after.dispatches + 33 &&
            done.dependencyBarriers == after.dependencyBarriers + 30,
            "merged independent encoders lost a clean/invalidate or exceeded the chunk limit");
    puts("Paired queue order, import lifetime, 33 encoders, 30 GPU barriers and three bounded submits passed");

    auto buffer = [device newBufferWithLength:256 options:shared];
    for (unsigned count : {16u, 320u, 321u}) {
        auto command = [queue commandBuffer];
        auto encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        for (unsigned i = 0; i < count; ++i)
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding];
        const auto start = readStats();
        finish(command);
        const auto end = readStats();
        const unsigned chunks = (count + 319) / 320;
        require(end.compute == start.compute + chunks && end.retired == start.retired + chunks &&
                end.dispatches == start.dispatches + count && end.waits == start.waits + (busy ? chunks : 1) &&
                end.dependencyBarriers == start.dependencyBarriers + count - chunks,
                "single encoder lost a dependency, submit or tail wait");
    }
}

void windowCase(id<MTLDevice> device, id<MTLLibrary> shaders, std::string_view scenario)
{
    const bool busy = scenario.ends_with("-busy");
    const bool timeout = scenario.ends_with("-timeout");
    const bool split = scenario == "window-joined-split-timeout";
    const bool joined = scenario.starts_with("window-joined");
    const unsigned submits = split ? 3 : joined ? 1 : 4;
    auto queue = [device newCommandQueue];
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"generic_private"]
                                                          error:nil];
    auto encode = [&](id<MTLCommandBuffer> cb, unsigned launches) {
        // Independent buffers still require a barrier between joined commands.
        auto buffer = [device newBufferWithLength:256 options:shared];
        auto encoder = [cb computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        for (unsigned i = 0; i < launches; ++i)
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding];
    };
    const auto before = readStats();
    __block unsigned order = 0;
    id<MTLCommandBuffer> commands[4];
    for (unsigned i = 0; i < 4; ++i) {
        commands[i] = [queue commandBuffer];
        encode(commands[i], split && i == 0 ? 65 : 1);
        [commands[i] addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + i + 1; }];
        [commands[i] enqueue];
    }
    for (unsigned i = 4; i; --i)
        [commands[i - 1] commit];
    if (!busy && !timeout) {
        const bool held = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence")();
        const auto snapshot = readStats();
        bool scheduled = true;
        for (auto command : commands)
            scheduled &= command.status == MTLCommandBufferStatusScheduled;
        symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence")();
        require(held && scheduled && snapshot.compute == before.compute + submits && snapshot.retired == before.retired,
                "four commands must remain scheduled behind the held fence");
    }
    for (auto command : commands) {
        [command waitUntilCompleted];
        require(command.status == (timeout ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted),
                "four-slot command status");
    }
    const auto after = readStats();
    require(order == 1234 && after.compute == before.compute + submits &&
            after.waits == before.waits + (busy ? submits : 1) &&
            after.retired == before.retired + (timeout ? 0 : submits) &&
            after.dependencyBarriers == before.dependencyBarriers + (joined && !timeout ? 3 : 0),
            "four-slot retirement order or command boundary lost");
    if (timeout)
        return;

    if (joined) {
        // Five chunks retire 3 + 2. Two follower IBs fit the tail, with
        // three commands sharing the first and a fourth in the second.
        id<MTLCommandBuffer> graph[5];
        order = 0;
        for (unsigned i = 0; i < 5; ++i) {
            graph[i] = [queue commandBuffer];
            encode(graph[i], i == 0 ? 257 : i == 4 ? 32 : 12);
            [graph[i] addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + i + 1; }];
            [graph[i] enqueue];
        }
        for (unsigned i = 5; i; --i)
            [graph[i - 1] commit];
        [graph[4] waitUntilCompleted];
        auto grouped = readStats();
        require(order == 12345 && grouped.compute == after.compute + 7 &&
                grouped.retired == after.retired + 7 && grouped.waits == after.waits + (busy ? 7 : 2) &&
                grouped.dispatches == after.dispatches + 325 &&
                grouped.dependencyBarriers == after.dependencyBarriers + 318,
                "split leader failed to share its last wait with queued followers");

        // Reject the middle grid during PM4 preparation, before the doorbell.
        // Valid neighbors must each run exactly once and complete in order.
        auto first = [queue commandBuffer], invalid = [queue commandBuffer], last = [queue commandBuffer];
        encode(first, 65);
        [first enqueue];
        auto encoder = [invalid computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:[device newBufferWithLength:256 options:shared] offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(UINT32_MAX,1,1) threadsPerThreadgroup:MTLSizeMake(2,1,1)];
        [encoder endEncoding];
        require(!invalid.error, "invalid grid must reach submit validation");
        encode(last, 1);
        auto neighbor = [queue commandBuffer];
        encode(neighbor, 1);
        [neighbor commit];
        [invalid commit];
        [last commit];
        [first commit];
        [last waitUntilCompleted];
        auto retried = readStats();
        require(first.status == MTLCommandBufferStatusCompleted && invalid.status == MTLCommandBufferStatusError &&
                neighbor.status == MTLCommandBufferStatusCompleted && last.status == MTLCommandBufferStatusCompleted &&
                retried.dispatches == grouped.dispatches + 67 && retried.compute == grouped.compute + 4 &&
                retried.retired == grouped.retired + 4,
                "pre-submit rejection failed a neighbor or duplicated execution");
        return;
    }

    // Eight IBs. Retire 3 + 3 + 2, or one at a time under backpressure.
    auto chunks = [queue commandBuffer];
    encode(chunks, 449);
    finish(chunks);
    const auto done = readStats();
    require(done.compute == after.compute + 8 && done.retired == after.retired + 8 &&
            done.waits == after.waits + (busy ? 8 : 3) && done.dispatches == after.dispatches + 449 &&
            done.dependencyBarriers == after.dependencyBarriers + 441, "sliding prefix or WAW barrier lost");
}

uint32_t expectedChainAcc(uint32_t seed, uint32_t steps)
{
    uint32_t acc = seed;
    for (uint32_t i = 0; i < steps; ++i)
        acc = acc * 1664525u + (i ^ 0x9e3779b9u) + 1013904223u;
    return acc;
}

uint64_t fnv1aHost(const uint8_t* bytes, size_t count)
{
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < count; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(0x100000001b3);
    return hash;
}

std::vector<DirectHostFenceEvent> readFenceEvents()
{
    auto fn = symbol<decltype(&piano_phase3_host_events)>("piano_phase3_host_events");
    const size_t n = fn(nullptr, 0);
    std::vector<DirectHostFenceEvent> out(n);
    if (n)
        fn(out.data(), n);
    return out;
}

void depthPrefixCase(id<MTLDevice> device, id<MTLLibrary> shaders, std::string_view scenario)
{
    const bool depth1 = scenario == "depth1-drain";
    const bool depth2 = scenario == "depth2-prefix";
    const bool depth2Timeout = scenario == "depth2-prefix-timeout";
    const bool depth4Default = scenario == "depth4-default-stream";
    auto queue = [device newCommandQueue];
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"gb_fluid"] error:nil];
    require(pipeline != nil, "create gb_fluid pipeline for depth prefix test");
    auto recordStream = symbol<decltype(&piano_phase3_host_record_stream)>("piano_phase3_host_record_stream");
    auto setCompletion = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");

    constexpr unsigned chunkSize = 64;
    if (depth2Timeout) {
        auto releases = std::make_shared<std::atomic<unsigned>>(0);
        auto cb = [queue commandBuffer];
        @autoreleasepool {
            void* pages = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            require(pages != MAP_FAILED, "allocate depth-2 timeout import");
            auto imported = [device newBufferWithBytesNoCopy:pages length:16384 options:shared
                deallocator:^(void* ptr, NSUInteger len) {
                    ++*releases;
                    munmap(ptr, len);
                }];
            auto dst = [device newBufferWithLength:512 options:shared];
            require(imported && dst, "depth-2 timeout buffers");
            auto encoder = [cb computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:imported offset:0 atIndex:0];
            [encoder setBuffer:dst offset:0 atIndex:1];
            for (unsigned i = 0; i < 3 * chunkSize; ++i)
                [encoder dispatchThreadgroups:MTLSizeMake(i + 1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [encoder endEncoding];
        }
        const auto before = readStats();
        recordStream(true);
        [cb commit];
        [cb waitUntilCompleted];
        const auto events = readFenceEvents();
        recordStream(false);
        const auto after = readStats();
        require(cb.status == MTLCommandBufferStatusError, "depth-2 prefix timeout did not fail command buffer");
        require(cb.error && [cb.error.localizedDescription containsString:@"Direct compute prefix timed out"],
                "depth-2 prefix timeout did not report prefix wait timeout");
        require(events.size() == 3 && !events[0].isWait && !events[1].isWait &&
                events[2].isWait && events[2].timedOut &&
                events[2].fence == events[0].fence && events[2].tailFence == events[1].fence &&
                events[2].fence != events[2].tailFence &&
                events[2].inFlightBefore == 2 && events[2].inFlightAfter == 2 && events[2].retired == 0,
                "depth-2 prefix timeout did not wait on previous fence before IB3");
        require(after.compute == before.compute + 2 && after.waits == before.waits + 1 &&
                after.retired == before.retired && after.peakInFlight == 2 && releases->load() == 0,
                "depth-2 prefix timeout submitted IB3 or released unretired import");
        auto follow = [queue commandBuffer];
        auto enc = [follow computeCommandEncoder];
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:[device newBufferWithLength:512 options:shared] offset:0 atIndex:0];
        [enc setBuffer:[device newBufferWithLength:512 options:shared] offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [follow commit];
        [follow waitUntilCompleted];
        require(follow.status == MTLCommandBufferStatusError && readStats().compute == after.compute,
                "depth-2 prefix timeout did not latch connection loss");
        puts("Depth-2 prefix wait timed out on previous fence, retained import and latched connection loss");
        return;
    }

    static std::vector<unsigned> gChainExec;
    static bool gChainCheckDep = false;
    auto installChain = [&](unsigned steps, bool checkDep) {
        gChainExec.assign(steps, 0);
        gChainCheckDep = checkDep;
        setCompletion(+[](const detail::MockDispatch& dispatch) {
            require(dispatch.groups[0] >= 1, "missing dependent step id");
            const uint32_t step = dispatch.groups[0] - 1;
            require(step < gChainExec.size(), "dependent step id out of range");
            require(gChainExec[step] == 0, "dependent dispatch executed more than once");
            ++gChainExec[step];
            require(dispatch.arguments[0].bytes.size() >= 8 && dispatch.arguments[1].bytes.size() >= 8,
                    "dependent chain buffer too small");
            uint32_t inWords[2]{};
            std::memcpy(inWords, dispatch.arguments[0].bytes.data(), sizeof(inWords));
            require(inWords[1] == step, "dependent dispatch ran out of FIFO order");
            uint32_t outWords[2]{
                inWords[0] * 1664525u + (step ^ 0x9e3779b9u) + 1013904223u,
                step + 1,
            };
            std::memcpy(dispatch.arguments[1].bytes.data(), outWords, sizeof(outWords));
            if (gChainCheckDep && (step % chunkSize) != 0)
                require(dispatch.dependency_barrier && !dispatch.pipelined,
                        "dependent serial chain lost dependency barrier");
        });
    };

    auto initPair = [&](id<MTLBuffer> bufA, id<MTLBuffer> bufB, uint32_t seed) {
        std::memset(bufA.contents, 0, bufA.length);
        std::memset(bufB.contents, 0, bufB.length);
        auto* words = static_cast<uint32_t*>(bufA.contents);
        words[0] = seed;
        words[1] = 0;
    };

    auto encodeRange = [&](id<MTLComputeCommandEncoder> enc, id<MTLBuffer> bufA, id<MTLBuffer> bufB,
                           unsigned firstStep, unsigned count) {
        [enc setComputePipelineState:pipeline];
        for (unsigned i = 0; i < count; ++i) {
            const unsigned step = firstStep + i;
            id<MTLBuffer> src = (step % 2 == 0) ? bufA : bufB;
            id<MTLBuffer> dst = (step % 2 == 0) ? bufB : bufA;
            [enc setBuffer:src offset:0 atIndex:0];
            [enc setBuffer:dst offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(step + 1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        }
    };

    auto checkChainOutput = [&](id<MTLBuffer> finalBuf, uint32_t seed, unsigned steps, const char* msg) {
        for (unsigned i = 0; i < steps; ++i)
            require(gChainExec[i] == 1, "dependent step did not execute exactly once");
        uint32_t words[2]{};
        std::memcpy(words, finalBuf.contents, sizeof(words));
        require(words[0] == expectedChainAcc(seed, steps) && words[1] == steps, msg);
    };

    auto bufA = [device newBufferWithLength:512 options:shared];
    auto bufB = [device newBufferWithLength:512 options:shared];
    auto mirror = [device newBufferWithLength:512 options:shared];
    require(bufA && bufB && mirror, "allocate depth prefix test buffers");

    if (depth4Default) {
        recordStream(true);
        // Part 1: 8 IBs (512 dependent dispatches) at default depth 4 -> waits on f3, f6, f8.
        constexpr uint32_t seed1 = 0x13572468u;
        constexpr unsigned steps1 = 8 * chunkSize;
        initPair(bufA, bufB, seed1);
        installChain(steps1, true);
        auto cb1 = [queue commandBuffer];
        auto enc1 = [cb1 computeCommandEncoder];
        encodeRange(enc1, bufA, bufB, 0, steps1);
        [enc1 endEncoding];
        finish(cb1);
        setCompletion(nullptr);
        checkChainOutput(bufA, seed1, steps1, "depth-4 default 8-IB chain output mismatch");

        const auto ev1 = readFenceEvents();
        require(ev1.size() == 11, "depth-4 default 8-IB expected 8 submits and 3 waits");
        for (size_t i : {0u, 1u, 2u, 3u, 5u, 6u, 7u, 9u})
            require(!ev1[i].isWait && ev1[i].ibBytes > 0, "expected submit with captured PM4 IB");
        require(ev1[4].isWait && ev1[4].fence == ev1[2].fence && ev1[4].tailFence == ev1[3].fence &&
                ev1[4].inFlightBefore == 4 && ev1[4].retired == 3 && ev1[4].inFlightAfter == 1,
                "depth-4 default first prefix wait did not retire f1..f3");
        require(ev1[8].isWait && ev1[8].fence == ev1[6].fence && ev1[8].tailFence == ev1[7].fence &&
                ev1[8].inFlightBefore == 4 && ev1[8].retired == 3 && ev1[8].inFlightAfter == 1,
                "depth-4 default second prefix wait did not retire f4..f6");
        require(ev1[10].isWait && ev1[10].fence == ev1[9].fence && ev1[10].tailFence == ev1[9].fence &&
                ev1[10].inFlightBefore == 2 && ev1[10].retired == 2 && ev1[10].inFlightAfter == 0,
                "depth-4 default final drain did not retire f7..f8");

        // Part 2: 4 IBs (256 dependent dispatches) + 3 ordered inline blits -> 1 final drain wait.
        constexpr uint32_t seed2 = 0x24681357u;
        constexpr unsigned steps2 = 4 * chunkSize;
        initPair(bufA, bufB, seed2);
        std::memset(mirror.contents, 0, mirror.length);
        installChain(steps2, true);
        auto cb2 = [queue commandBuffer];
        for (unsigned c = 0; c < 4; ++c) {
            auto enc = [cb2 computeCommandEncoder];
            encodeRange(enc, bufA, bufB, c * chunkSize, chunkSize);
            [enc endEncoding];
            if (c < 3) {
                auto blit = [cb2 blitCommandEncoder];
                [blit copyFromBuffer:bufA sourceOffset:0 toBuffer:mirror destinationOffset:c * 16 size:16];
                [blit endEncoding];
            }
        }
        finish(cb2);
        setCompletion(nullptr);
        checkChainOutput(bufA, seed2, steps2, "depth-4 default 4-IB compute+blit output mismatch");
        for (unsigned c = 0; c < 3; ++c) {
            uint32_t snap[2]{};
            std::memcpy(snap, static_cast<const uint8_t*>(mirror.contents) + c * 16, sizeof(snap));
            require(snap[0] == expectedChainAcc(seed2, (c + 1) * chunkSize) && snap[1] == (c + 1) * chunkSize,
                    "depth-4 default inline blit snapshot mismatch");
        }

        const auto allEvents = readFenceEvents();
        require(allEvents.size() == 16, "depth-4 default expected 12 submits and 4 waits total");
        require(allEvents[15].isWait && allEvents[15].fence == allEvents[14].fence &&
                allEvents[15].tailFence == allEvents[14].fence && allEvents[15].inFlightBefore == 4 &&
                allEvents[15].retired == 4 && allEvents[15].inFlightAfter == 0,
                "depth-4 default 4-IB compute+blit did not retire in one tail drain");

        auto readStream = symbol<decltype(&piano_phase3_host_command_stream)>("piano_phase3_host_command_stream");
        const size_t streamLen = readStream(nullptr, 0);
        require(streamLen > 0, "depth-4 default captured empty command stream");
        std::vector<uint8_t> stream(streamLen);
        readStream(stream.data(), streamLen);
        recordStream(false);
        if (const char* outPath = std::getenv("PIANO_PHASE3_HOST_STREAM_OUT"); outPath && *outPath) {
            FILE* f = std::fopen(outPath, "wb");
            require(f != nullptr, "open PIANO_PHASE3_HOST_STREAM_OUT");
            const size_t written = std::fwrite(stream.data(), 1, stream.size(), f);
            std::fclose(f);
            require(written == stream.size(), "write PIANO_PHASE3_HOST_STREAM_OUT");
        }
        const auto stats = readStats();
        require(stats.compute == 12 && stats.retired == 12 && stats.waits == 4 &&
                stats.peakInFlight == 4 && stats.busy == 0 && stats.dispatches == 768 && stats.inlineBlits == 3,
                "depth-4 default host stats mismatch");
        printf("depth4-stream bytes=%zu fnv1a=%016llx submits=%u waits=%u peak_in_flight=%u\n",
               stream.size(), (unsigned long long)fnv1aHost(stream.data(), stream.size()),
               stats.compute, stats.waits, stats.peakInFlight);
        return;
    }

    require(depth1 || depth2, "unexpected depth prefix scenario");
    // Part 1: 5-IB dependent serial chain (320 dispatches).
    constexpr uint32_t seed1 = 0x13572468u;
    constexpr unsigned steps1 = 5 * chunkSize;
    initPair(bufA, bufB, seed1);
    installChain(steps1, true);
    recordStream(true);
    {
        auto cb = [queue commandBuffer];
        auto enc = [cb computeCommandEncoder];
        encodeRange(enc, bufA, bufB, 0, steps1);
        [enc endEncoding];
        finish(cb);
    }
    setCompletion(nullptr);
    const auto ev1 = readFenceEvents();
    checkChainOutput(bufA, seed1, steps1, "5-IB dependent chain output mismatch");
    if (depth2) {
        // 5 submits + 3 prefix waits (f1, f2, f3) + 1 final drain (f5) = 9 events.
        require(ev1.size() == 9, "depth-2 5-IB expected 5 submits and 4 waits");
        for (size_t i : {0u, 1u, 3u, 5u, 7u})
            require(!ev1[i].isWait && ev1[i].inFlightAfter <= 2, "depth-2 exceeded 2 IBs in flight");
        // Gate wait #1 before IB3: wait(f1), tail is f2, leaves f2 queued.
        require(ev1[2].isWait && ev1[2].fence == ev1[0].fence && ev1[2].tailFence == ev1[1].fence &&
                ev1[2].fence != ev1[2].tailFence && ev1[2].inFlightBefore == 2 &&
                ev1[2].retired == 1 && ev1[2].inFlightAfter == 1,
                "depth-2 gate #1 did not wait on previous fence");
        // Gate wait #2 before IB4: wait(f2), tail is f3, leaves f3 queued.
        require(ev1[4].isWait && ev1[4].fence == ev1[1].fence && ev1[4].tailFence == ev1[3].fence &&
                ev1[4].fence != ev1[4].tailFence && ev1[4].inFlightBefore == 2 &&
                ev1[4].retired == 1 && ev1[4].inFlightAfter == 1,
                "depth-2 gate #2 did not wait on previous fence");
        // Gate wait #3 before IB5: wait(f3), tail is f4, leaves f4 queued.
        require(ev1[6].isWait && ev1[6].fence == ev1[3].fence && ev1[6].tailFence == ev1[5].fence &&
                ev1[6].fence != ev1[6].tailFence && ev1[6].inFlightBefore == 2 &&
                ev1[6].retired == 1 && ev1[6].inFlightAfter == 1,
                "depth-2 gate #3 did not wait on previous fence");
        // Final drain: wait(f5), retires f4 and f5.
        require(ev1[8].isWait && ev1[8].fence == ev1[7].fence && ev1[8].tailFence == ev1[7].fence &&
                ev1[8].inFlightBefore == 2 && ev1[8].retired == 2 && ev1[8].inFlightAfter == 0,
                "depth-2 5-IB final drain did not retire remaining 2 IBs");
    } else {
        // Depth 1: 5 submits + 5 full drains = 10 events, alternating S, W.
        require(ev1.size() == 10, "depth-1 5-IB expected 5 submits and 5 drains");
        for (unsigned k = 0; k < 5; ++k) {
            const auto& sub = ev1[2 * k];
            const auto& wt = ev1[2 * k + 1];
            require(!sub.isWait && sub.inFlightBefore == 0 && sub.inFlightAfter == 1,
                    "depth-1 submit exceeded 1 IB in flight");
            require(wt.isWait && wt.fence == sub.fence && wt.tailFence == sub.fence &&
                    wt.inFlightBefore == 1 && wt.retired == 1 && wt.inFlightAfter == 0,
                    "depth-1 wait did not drain the single queued IB");
        }
    }
    uint32_t res1[2]{};
    std::memcpy(res1, bufA.contents, sizeof(res1));

    // Part 2: 4-IB dependent compute + 3 inline blits (256 dispatches, 3 blits).
    constexpr uint32_t seed2 = 0x24681357u;
    constexpr unsigned steps2 = 4 * chunkSize;
    initPair(bufA, bufB, seed2);
    std::memset(mirror.contents, 0, mirror.length);
    installChain(steps2, true);
    recordStream(true);
    {
        auto cb = [queue commandBuffer];
        for (unsigned c = 0; c < 4; ++c) {
            auto enc = [cb computeCommandEncoder];
            encodeRange(enc, bufA, bufB, c * chunkSize, chunkSize);
            [enc endEncoding];
            if (c < 3) {
                auto blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:bufA sourceOffset:0 toBuffer:mirror destinationOffset:c * 16 size:16];
                [blit endEncoding];
            }
        }
        finish(cb);
    }
    setCompletion(nullptr);
    const auto ev2 = readFenceEvents();
    checkChainOutput(bufA, seed2, steps2, "4-IB compute+blit chain output mismatch");
    uint32_t snaps[6]{};
    for (unsigned c = 0; c < 3; ++c) {
        std::memcpy(&snaps[2 * c], static_cast<const uint8_t*>(mirror.contents) + c * 16, 8);
        require(snaps[2 * c] == expectedChainAcc(seed2, (c + 1) * chunkSize) &&
                snaps[2 * c + 1] == (c + 1) * chunkSize, "inline blit snapshot mismatch");
    }
    if (depth2) {
        require(ev2.size() == 7, "depth-2 4-IB compute+blit expected 4 submits and 3 waits");
        require(ev2[2].isWait && ev2[2].fence == ev2[0].fence && ev2[2].tailFence == ev2[1].fence &&
                ev2[2].inFlightAfter == 1 && ev2[2].retired == 1, "depth-2 blit gate #1 did not prefix-retire");
        require(ev2[4].isWait && ev2[4].fence == ev2[1].fence && ev2[4].tailFence == ev2[3].fence &&
                ev2[4].inFlightAfter == 1 && ev2[4].retired == 1, "depth-2 blit gate #2 did not prefix-retire");
        require(ev2[6].isWait && ev2[6].fence == ev2[5].fence && ev2[6].tailFence == ev2[5].fence &&
                ev2[6].inFlightAfter == 0 && ev2[6].retired == 2, "depth-2 blit final drain mismatch");
    } else {
        require(ev2.size() == 8, "depth-1 4-IB compute+blit expected 4 submits and 4 drains");
    }
    uint32_t res2[2]{};
    std::memcpy(res2, bufA.contents, sizeof(res2));

    // Part 3: Pre-submit validation rejection on IB3 right after prefix wait,
    // followed by a valid 3-IB dependent chain executing every IB exactly once.
    constexpr uint32_t seed3 = 0x55aa33ccu;
    initPair(bufA, bufB, seed3);
    std::memset(mirror.contents, 0, mirror.length);
    installChain(2 * chunkSize, true);
    recordStream(true);
    {
        auto bad = [queue commandBuffer];
        auto enc0 = [bad computeCommandEncoder];
        encodeRange(enc0, bufA, bufB, 0, chunkSize);
        [enc0 endEncoding];
        auto blit = [bad blitCommandEncoder];
        [blit copyFromBuffer:bufA sourceOffset:0 toBuffer:mirror destinationOffset:0 size:16];
        [blit endEncoding];
        auto enc1 = [bad computeCommandEncoder];
        encodeRange(enc1, bufA, bufB, chunkSize, chunkSize);
        [enc1 endEncoding];
        auto encBad = [bad computeCommandEncoder];
        [encBad setComputePipelineState:pipeline];
        [encBad setBuffer:bufA offset:0 atIndex:0];
        [encBad setBuffer:bufB offset:0 atIndex:1];
        [encBad dispatchThreadgroups:MTLSizeMake(UINT32_MAX, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encBad endEncoding];
        require(!bad.error, "invalid grid on chunk 3 must reach submit validation");
        [bad commit];
        [bad waitUntilCompleted];
        require(bad.status == MTLCommandBufferStatusError, "chunk-3 validation failure did not fail CB");
    }
    setCompletion(nullptr);
    const auto ev3a = readFenceEvents();
    checkChainOutput(bufA, seed3, 2 * chunkSize, "accepted prefix before chunk-3 failure lost work");
    uint32_t badSnap[2]{};
    std::memcpy(badSnap, mirror.contents, sizeof(badSnap));
    require(badSnap[0] == expectedChainAcc(seed3, chunkSize) && badSnap[1] == chunkSize,
            "inline blit before chunk-3 failure mismatch");
    if (depth2) {
        // IB1 submit, IB2 submit, prefix wait(f1), then chunk-3 throw drains f2.
        require(ev3a.size() == 4 && !ev3a[0].isWait && !ev3a[1].isWait &&
                ev3a[2].isWait && ev3a[2].fence == ev3a[0].fence && ev3a[2].tailFence == ev3a[1].fence &&
                ev3a[2].inFlightAfter == 1 &&
                ev3a[3].isWait && ev3a[3].fence == ev3a[1].fence && ev3a[3].tailFence == ev3a[1].fence &&
                ev3a[3].inFlightAfter == 0,
                "depth-2 chunk-3 validation throw did not prefix-retire then drain tail");
    } else {
        require(ev3a.size() == 4 && ev3a[1].isWait && ev3a[1].inFlightAfter == 0 &&
                ev3a[3].isWait && ev3a[3].inFlightAfter == 0, "depth-1 chunk-3 drains mismatch");
    }

    constexpr uint32_t seed4 = 0x77119933u;
    constexpr unsigned steps4 = 3 * chunkSize;
    initPair(bufA, bufB, seed4);
    installChain(steps4, true);
    recordStream(true);
    {
        auto good = [queue commandBuffer];
        auto enc = [good computeCommandEncoder];
        encodeRange(enc, bufA, bufB, 0, steps4);
        [enc endEncoding];
        finish(good);
    }
    setCompletion(nullptr);
    const auto ev3b = readFenceEvents();
    checkChainOutput(bufA, seed4, steps4, "recovery 3-IB chain after chunk-3 rejection mismatch");
    if (depth2) {
        require(ev3b.size() == 5 && ev3b[2].isWait && ev3b[2].fence == ev3b[0].fence &&
                ev3b[2].tailFence == ev3b[1].fence && ev3b[2].inFlightAfter == 1 &&
                ev3b[4].isWait && ev3b[4].fence == ev3b[3].fence && ev3b[4].inFlightAfter == 0,
                "depth-2 recovery 3-IB chain did not prefix-retire and drain");
    } else {
        require(ev3b.size() == 6, "depth-1 recovery 3-IB chain expected 3 submits and 3 drains");
    }
    uint32_t res4[2]{};
    std::memcpy(res4, bufA.contents, sizeof(res4));

    // Part 4: Queued single-IB followers with a rejected middle CB execute valid neighbors once in FIFO order.
    constexpr uint32_t seed5 = 0xdeadbeefu;
    initPair(bufA, bufB, seed5);
    installChain(2, false);
    recordStream(false);
    __block unsigned cbOrder = 0;
    auto cbFirst = [queue commandBuffer];
    auto cbBad = [queue commandBuffer];
    auto cbLast = [queue commandBuffer];
    {
        auto enc = [cbFirst computeCommandEncoder];
        encodeRange(enc, bufA, bufB, 0, 1);
        [enc endEncoding];
    }
    {
        auto enc = [cbBad computeCommandEncoder];
        [enc setComputePipelineState:pipeline];
        [enc setBuffer:bufA offset:0 atIndex:0];
        [enc setBuffer:bufB offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(UINT32_MAX, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        require(!cbBad.error, "invalid follower grid must reach submit validation");
    }
    {
        auto enc = [cbLast computeCommandEncoder];
        encodeRange(enc, bufA, bufB, 1, 1);
        [enc endEncoding];
    }
    [cbFirst addCompletedHandler:^(id<MTLCommandBuffer>) { cbOrder = cbOrder * 10 + 1; }];
    [cbBad addCompletedHandler:^(id<MTLCommandBuffer>) { cbOrder = cbOrder * 10 + 2; }];
    [cbLast addCompletedHandler:^(id<MTLCommandBuffer>) { cbOrder = cbOrder * 10 + 3; }];
    [cbFirst enqueue];
    [cbBad enqueue];
    [cbLast commit];
    [cbBad commit];
    [cbFirst commit];
    [cbLast waitUntilCompleted];
    [cbBad waitUntilCompleted];
    [cbFirst waitUntilCompleted];
    setCompletion(nullptr);
    require(cbFirst.status == MTLCommandBufferStatusCompleted && cbBad.status == MTLCommandBufferStatusError &&
            cbLast.status == MTLCommandBufferStatusCompleted && cbOrder == 123,
            "queued follower validation rejection broke FIFO order or neighbor status");
    checkChainOutput(bufA, seed5, 2, "valid neighbors around rejected follower did not execute once");
    uint32_t res5[2]{};
    std::memcpy(res5, bufA.contents, sizeof(res5));

    const auto stats = readStats();
    require(stats.compute == 16 && stats.retired == 16 && stats.dispatches == 898 &&
            stats.inlineBlits == 4 && stats.busy == 0 &&
            stats.peakInFlight == (depth2 ? 2u : 1u) && stats.waits == (depth2 ? 13u : 16u),
            "depth prefix/drain aggregate host stats mismatch");
    printf("depth-chain-result p1=%08x:%u p2=%08x:%u snaps=%08x,%08x,%08x p3=%08x:%u p4=%08x:%u\n",
           res1[0], res1[1], res2[0], res2[1], snaps[0], snaps[2], snaps[4],
           res4[0], res4[1], res5[0], res5[1]);
}

void heapOffsetCase(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    auto desc = [MTLHeapDescriptor new];
    desc.storageMode = MTLStorageModeShared;
    desc.type = MTLHeapTypePlacement;
    desc.size = 8192;
    auto heap = [device newHeapWithDescriptor:desc];
    auto view = [&](NSUInteger offset, NSUInteger bytes) {
        return [heap newBufferWithLength:bytes options:shared offset:offset];
    };
    auto src = view(0, 640), dst = view(768, 512), overlay = view(768, 1024);
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:[device newComputePipelineStateWithFunction:
        [shaders newFunctionWithName:@"gb_fluid"] error:nil]];
    auto launch = [&](id<MTLBuffer> output) {
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    };
    [encoder setBuffer:src offset:128 atIndex:0];
    launch(dst);
    [encoder setBuffer:overlay offset:512 atIndex:0];
    launch(view(2048, 512)); // exactly adjacent to the first write
    [encoder setBufferOffset:508 atIndex:0];
    launch(view(2560, 512)); // RAW on the last four bytes of that write
    [encoder setBuffer:view(3072, 640) offset:128 atIndex:0];
    launch(view(3584, 512)); // same-launch alias must disable ISAM
    [encoder endEncoding];

    static std::vector<std::array<uint64_t, 3>> decoded;
    decoded.clear();
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(+[](const detail::MockDispatch& d) {
        decoded.push_back({d.ibos.empty() ? 0 : d.ibos.front()[0],
                           d.ibos.empty() ? 0 : d.ibos.front()[1],
                           d.dependency_barrier ? 2u : unsigned(d.pipelined)});
    });
    finish(commands);
    callback(nullptr);
    const decltype(decoded) expected{{src.gpuAddress + 128, 512, 0}, {overlay.gpuAddress + 512, 512, 1},
                                     {overlay.gpuAddress + 508, 516, 2}, {0, 0, 1}};
    require(decoded == expected, "heap offsets lost an exact ISAM range, fallback or dependency");
}

void hazardCase(id<MTLDevice> device, id<MTLLibrary> shaders, MTLDispatchType type)
{
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto fluid = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"gb_fluid"] error:nil];
    auto image = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"gb_horizon_half"] error:nil];
    auto desc = [MTLHeapDescriptor new];
    desc.storageMode = MTLStorageModeShared;
    desc.type = MTLHeapTypePlacement;
    desc.size = 16384;
    auto heap = [device newHeapWithDescriptor:desc];
    auto view = [&](NSUInteger offset) { return [heap newBufferWithLength:512 options:shared offset:offset]; };
    auto a = view(0), b = view(512), c = view(1024), d = view(1536), e = view(2048);
    auto alias = view(768); // overlaps the last 256 B of b
    auto encoder = [commands computeCommandEncoderWithDispatchType:type];
    auto launch = [&](id<MTLBuffer> src, id<MTLBuffer> dst) {
        [encoder setComputePipelineState:fluid];
        [encoder setBuffer:src offset:0 atIndex:0];
        [encoder setBuffer:dst offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    };
    launch(a, b);
    launch(a, d);                 // shared reader, independent writes
    [encoder endEncoding];
    encoder = [commands computeCommandEncoderWithDispatchType:type];
    launch(a, e);                 // same proof across a pass
    launch(alias, view(2560));    // nonadjacent RAW against b alone
    launch(a, view(2560));        // WAW through a different object
    launch(c, a);                 // WAR
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    launch(d, b);                 // explicit, otherwise independent
    const id<MTLResource> resources[] = {d};
    [encoder memoryBarrierWithResources:resources count:1];
    launch(d, e);                 // explicit between two readers
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    [encoder endEncoding];
    encoder = [commands computeCommandEncoderWithDispatchType:type];
    launch(c, a);                 // trailing barrier of the previous pass

    auto texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
        width:8 height:8 mipmapped:NO];
    texture.storageMode = MTLStorageModeShared;
    texture.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    auto source = [heap newTextureWithDescriptor:texture offset:4096];
    auto dest = [heap newTextureWithDescriptor:texture offset:8192];
    [encoder setComputePipelineState:image];
    [encoder setTexture:source atIndex:0];
    [encoder setTexture:dest atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    launch(view(8192), e);        // texture write -> buffer read through the heap
    launch(d, view(8192));        // WAR
    [encoder useHeap:heap];
    launch(a, c);                 // indirect resources are opaque
    [encoder endEncoding];

    // Distinct mappings can refer to overlapping host pages.
    const size_t page = size_t(getpagesize());
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "hazard import allocation");
    auto owner = std::shared_ptr<void>(pages, [page](void* ptr) { munmap(ptr, page); });
    void (^release)(void*, NSUInteger) = ^(void*, NSUInteger) { (void)owner; };
    auto first = [device newBufferWithBytesNoCopy:pages length:page options:shared deallocator:release];
    auto second = [device newBufferWithBytesNoCopy:pages length:page options:shared deallocator:release];
    require(first && second && first.gpuAddress != second.gpuAddress, "distinct IOVAs for the same pages");
    encoder = [commands computeCommandEncoderWithDispatchType:type];
    launch(a, first);
    launch(c, d);
    launch(second, e);            // nonadjacent RAW across two imports
    [encoder endEncoding];

    // Inspect the independently decoded PM4 in execution order.
    static std::string events;
    events.clear();
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(+[](const detail::MockDispatch& dispatch) {
        events += dispatch.dependency_barrier ? 'D' : dispatch.pipelined ? 'P' : 'S';
    });
    finish(commands);
    callback(nullptr);
    // S starts an IB, P has no waits and D has the full dependency sequence.
    require(events == "SPP" "DDD" "DDD" "PDD" "D" "DPD", ("unexpected Direct hazard sequence: " + events).c_str());
}

void batchedCase(id<MTLDevice> device, id<MTLLibrary> shaders)
{
    require([device supportsFamily:MTLGPUFamilyApple6] && [device supportsFamily:MTLGPUFamilyApple7] &&
            [device supportsFamily:MTLGPUFamilyMetal3] && !device.supportsRaytracing &&
            device.hasUnifiedMemory && device.recommendedMaxWorkingSetSize, "Direct capability answers");
    auto queue = [device newCommandQueue];
    require([(id)queue setGPUPriority:4] && [(id)queue getGPUPriority] == 4, "Direct queue priority SPI");
    auto commands = [queue commandBuffer];
    const uint64_t trace = [(id)commands globalTraceObjectID];
    require(trace && trace == [(id)commands globalTraceObjectID], "Direct trace ID was not stable");
    auto buffer = [device newBufferWithLength:256 options:shared];
    require(![(id)buffer _aneIOSurface], "a normal buffer claimed an ANE surface");
    auto function = [shaders newFunctionWithName:@"generic_private"];
    auto pipeline = [device newComputePipelineStateWithFunction:function error:nil];
    auto* descriptor = [MTLComputePassDescriptor computePassDescriptor];
    descriptor.dispatchType = MTLDispatchTypeConcurrent;
    const auto before = readStats();
    constexpr unsigned passes = 64;
    for (unsigned i = 0; i < passes; ++i) {
        const auto type = i % 2 ? MTLDispatchTypeSerial : MTLDispatchTypeConcurrent;
        auto encoder = i == 0 ? [commands computeCommandEncoderWithDescriptor:descriptor] :
                                [commands computeCommandEncoderWithDispatchType:type];
        require(encoder && encoder.dispatchType == type && [(id)encoder globalTraceObjectID] != trace,
                "compute encoder did not preserve its dispatch type or trace identity");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        if (i == 0) {
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
            [encoder dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            const id<MTLResource> resources[] = {buffer};
            [encoder memoryBarrierWithResources:resources count:1];
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        }
        [encoder endEncoding];
    }
    const auto encoded = readStats();
    require(encoded.compute == before.compute && encoded.retired == before.retired,
            "encoding submitted or waited for GPU work");
    __block unsigned order = 0;
    [commands addScheduledHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 1; }];
    [commands addScheduledHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 2; }];
    [commands addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 3; }];
    [commands addCompletedHandler:^(id<MTLCommandBuffer>) { order = order * 10 + 4; }];
    auto waitForFence = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    [commands commit];
    [commands waitUntilScheduled];
    const bool waiting = waitForFence();
    const auto held = readStats();
    releaseFence();
    [commands waitUntilCompleted];
    const auto after = readStats();
    require(waiting && held.compute == before.compute + 1 && held.retired == before.retired &&
            commands.status == MTLCommandBufferStatusCompleted && order == 1234 &&
            after.compute == before.compute + passes + 2 && after.retired == before.retired + passes + 2 &&
            after.dispatches == before.dispatches + passes + 2 && after.waitTimeoutNs == 30 * NSEC_PER_SEC,
            "compute pass or explicit barrier did not retire an ordered fence");
    puts("64 compute encoders and two explicit barriers retired 66 fences with one fence initially in flight");

    auto chunked = [queue commandBuffer];
    constexpr unsigned dispatches = 300;
    constexpr unsigned boundary = 256, maxDispatches = 16;
    for (const auto count : {boundary, dispatches - boundary}) {
        if (count != boundary) {
            auto blit = [chunked blitCommandEncoder];
            [blit fillBuffer:buffer range:NSMakeRange(0, 16) value:0x4a];
            [blit endEncoding];
        }
        auto encoder = [chunked computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        for (unsigned i = 0; i < count; ++i)
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding];
    }
    finish(chunked);
    const auto retired = readStats();
    constexpr unsigned chunks = (dispatches + maxDispatches - 1) / maxDispatches;
    require(retired.compute == after.compute + chunks && retired.retired == after.retired + chunks &&
            retired.dispatches == after.dispatches + dispatches && retired.inlineBlits == after.inlineBlits + 1 &&
            retired.dispatchesAtLastInlineBlit == after.dispatches + boundary &&
            *static_cast<uint8_t*>(buffer.contents) == 0x4a,
            "capacity split did not preserve the blit and retire every chunk");
    puts("300 dispatches and an ordered inline blit retired 19 bounded submits in 19 waits");

    auto retained = [queue commandBuffer];
    auto retiredEvent = [device newSharedEvent];
    auto resumeEvent = [device newSharedEvent];
    auto releases = std::make_shared<std::atomic<unsigned>>(0);
    @autoreleasepool {
        void* pages = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        require(pages != MAP_FAILED, "allocate a buffer for the compute lifetime check");
        auto imported = [device newBufferWithBytesNoCopy:pages length:16384 options:shared
                                             deallocator:^(void* address, NSUInteger length) {
            ++*releases;
            munmap(address, length);
        }];
        require(imported != nil, "import a buffer for the compute lifetime check");
        auto encoder = [retained computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:imported offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [encoder endEncoding];
    }
    [retained encodeSignalEvent:retiredEvent value:1];
    [retained encodeWaitForEvent:resumeEvent value:1];
    [retained commit];
    const bool retiredBeforeResume = [retiredEvent waitUntilSignaledValue:1 timeoutMS:5000];
    const bool keptBuffer = releases->load() == 0;
    resumeEvent.signaledValue = 1;
    [retained waitUntilCompleted];
    require(retiredBeforeResume && keptBuffer && retained.status == MTLCommandBufferStatusCompleted &&
            releases->load() == 1, "compute retirement released a buffer before its command buffer completed");

    id<MTLEvent> event = [device newEvent];
    auto wait = [queue commandBuffer];
    [wait encodeWaitForEvent:event value:4];
    [wait commit];
    [wait waitUntilScheduled];
    auto follower = [queue commandBuffer];
    [follower commit];
    auto signal = [[device newCommandQueue] commandBuffer];
    [signal encodeSignalEvent:event value:4];
    require(wait.status == MTLCommandBufferStatusScheduled && follower.status == MTLCommandBufferStatusCommitted,
            "a waiting command buffer did not hold its queue in order");
    finish(signal);
    [wait waitUntilCompleted];
    [follower waitUntilCompleted];
    require(wait.status == MTLCommandBufferStatusCompleted && follower.status == MTLCommandBufferStatusCompleted,
            "a second queue could not release the waiting command queue");
    puts("A Direct Metal event released a blocked queue from a second queue");
}

void scratchCase(id<MTLDevice> device, bool isolate)
{
    NSString* source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void spill(device uint* a, uint i [[thread_position_in_grid]]) {
            uint table[512];
            for (uint j = 0; j < 512; ++j)
                table[j] = a[(i + j) & 511] ^ j;
            a[512 + i] = table[a[i] & 511];
        }
    )msl";
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:source options:nil error:&error];
    require(shaders, error.localizedDescription.UTF8String ?: "compile private memory kernel");
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"spill"] error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "compile private memory pipeline");
    auto commands = [[device newCommandQueue] commandBuffer];
    auto buffer = [device newBufferWithLength:4096 options:shared];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:buffer offset:0 atIndex:0];
    for (unsigned i = 0; i < 3; ++i)
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    [encoder endEncoding];
    finish(commands);
    const auto stats = readStats();
    require(stats.compute == 3 && stats.waits == (isolate ? 3u : 2u) && stats.scratchDispatches == 3 &&
            stats.scratchChanges == 1 && stats.scratchAddress, "scratch was not reused across ordered IBs");
}

void vectorTriadCase(id<MTLDevice> device)
{
    NSString* source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void triad(device const float* a, device const float* b, device float* c,
                          constant float& scale, uint i [[thread_position_in_grid]]) {
            c[i] = a[i] + scale * b[i];
        }
    )msl";
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:source options:nil error:&error];
    require(shaders, error.localizedDescription.UTF8String ?: "compile source triad");
    MTLComputePipelineReflection* reflection = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"triad"]
        options:MTLPipelineOptionBindingInfo reflection:&reflection error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "prepare source triad");
    // Both legacy arguments and modern bindings are part of this ABI test.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    require(reflection.bindings.count == 4 && reflection.arguments.count == 4 &&
            reflection.arguments[2].index == 2 && reflection.arguments[2].isActive,
            "source triad did not reflect its four active Metal buffer bindings");
#pragma clang diagnostic pop
    auto* desc = [MTLHeapDescriptor new];
    desc.storageMode = MTLStorageModeShared;
    desc.size = 4096;
    auto heap = [device newHeapWithDescriptor:desc];
    auto a = [heap newBufferWithLength:512 options:shared];
    auto b = [heap newBufferWithLength:512 options:shared];
    auto c = [heap newBufferWithLength:512 options:shared];
    auto commands = [[device newCommandQueue] commandBuffer];
    auto enc = [commands computeCommandEncoder];
    const float scale = 3.0;
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:a offset:0 atIndex:0];
    [enc setBuffer:b offset:0 atIndex:1];
    [enc setBuffer:c offset:0 atIndex:2];
    [enc setBytes:&scale length:sizeof(scale) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
    [enc setBuffer:a offset:0 atIndex:2];
    [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(128,1,1)];
    [enc endEncoding];
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    static std::atomic<unsigned> cachedBeforeAlias = 0, cachedAfterAlias = 0;
    callback(+[](const detail::MockDispatch& work) {
        if (work.local[0] == 64)
            cachedBeforeAlias = unsigned(work.ibos.size());
        else if (work.local[0] == 128)
            cachedAfterAlias = unsigned(work.ibos.size());
    });
    auto before = readStats();
    finish(commands);
    callback(nullptr);
    auto after = readStats();
    require(after.compute == before.compute + 1 && after.dispatches == before.dispatches + 2 &&
            after.cachedReadDispatches == before.cachedReadDispatches + 2 &&
            cachedBeforeAlias == 3 && cachedAfterAlias == 2,
            "triad must keep B and scale cached when only A aliases the output");
    puts("Runtime MSL triad retained three then two ISAM descriptors across an output alias");
}

void mpsConvolutionCase(id<MTLDevice> device)
{
    auto* graph = [MPSGraph new];
    auto* input = [graph placeholderWithShape:@[@1,@16,@16,@4] dataType:MPSDataTypeFloat32 name:@"input"];
    auto* weights = [graph placeholderWithShape:@[@8,@4,@3,@3] dataType:MPSDataTypeFloat32 name:@"weights"];
    auto* convolution = [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1
        dilationRateInY:1 groups:1 paddingStyle:MPSGraphPaddingStyleTF_SAME
        dataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutOIHW];
    auto* output = [graph convolution2DWithSourceTensor:input weightsTensor:weights descriptor:convolution name:@"convolution"];
    auto inputBuffer = [device newBufferWithLength:1 * 16 * 16 * 4 * sizeof(float) options:shared];
    auto weightsBuffer = [device newBufferWithLength:8 * 4 * 3 * 3 * sizeof(float) options:shared];
    auto* inputData = [[MPSGraphTensorData alloc] initWithMTLBuffer:inputBuffer shape:input.shape dataType:MPSDataTypeFloat32];
    auto* weightsData = [[MPSGraphTensorData alloc] initWithMTLBuffer:weightsBuffer shape:weights.shape dataType:MPSDataTypeFloat32];
    const auto before = readStats();
    auto* result = [graph runWithMTLCommandQueue:[device newCommandQueue]
        feeds:@{input:inputData, weights:weightsData} targetTensors:@[output] targetOperations:nil];
    const auto after = readStats();
    require([result[output].shape isEqualToArray:@[@1,@16,@16,@8]] &&
            after.dispatches > before.dispatches && after.retired > before.retired,
            "MPSGraph convolution did not retire native work");
    // This small tile fits in registers. The spill kernel checks scratch reuse separately.
    require(after.scratchDispatches == before.scratchDispatches,
            "MPSGraph convolution spilled its bounded tile");
    printf("MPSGraph convolution: %u native dispatches, %u with scratch, %u compute submits\n",
           after.dispatches - before.dispatches, after.scratchDispatches - before.scratchDispatches,
           after.compute - before.compute);
}

void mpsMatrixCase(id<MTLDevice> device)
{
    // Both products use 36 output tiles on the M5 host. The wider product
    // also exercises the larger private accumulator in the NNA14 family.
    constexpr int rows = 2304, inner = 32;
    for (int columns : {32, 64}) {
        auto* graph = [MPSGraph new];
        auto* a = [graph placeholderWithShape:@[@(rows),@(inner)] dataType:MPSDataTypeFloat32 name:@"a"];
        auto* b = [graph placeholderWithShape:@[@(inner),@(columns)] dataType:MPSDataTypeFloat32 name:@"b"];
        auto* product = [graph matrixMultiplicationWithPrimaryTensor:a secondaryTensor:b name:nil];
        auto left = [device newBufferWithLength:rows * inner * sizeof(float) options:shared];
        auto right = [device newBufferWithLength:inner * columns * sizeof(float) options:shared];
        auto* x = [[MPSGraphTensorData alloc] initWithMTLBuffer:left shape:a.shape dataType:MPSDataTypeFloat32];
        auto* y = [[MPSGraphTensorData alloc] initWithMTLBuffer:right shape:b.shape dataType:MPSDataTypeFloat32];
        const auto before = readStats();
        auto* result = [graph runWithMTLCommandQueue:[device newCommandQueue]
            feeds:@{a:x, b:y} targetTensors:@[product] targetOperations:nil];
        const auto after = readStats();
        require([result[product].shape isEqualToArray:@[@(rows),@(columns)]] &&
                after.dispatches > before.dispatches && after.retired > before.retired,
                "MPSGraph matrix product did not retire native work");
        require(after.scratchDispatches == before.scratchDispatches,
                "MPSGraph matrix product spilled its bounded tile");
    }
    puts("MPSGraph 32- and 64-column matrix products retired without scratch");
}

// Dyadic inputs keep every product and partial sum exactly representable.
// The mock checks native encoding and retirement. Only Apple executes the graph.
void checkGraph(id<MTLDevice> device, MPSGraph* graph, MPSGraphTensor* a, MPSGraphTensor* b,
                MPSGraphTensor* output, MPSShape* shape, const std::vector<float>& left,
                const std::vector<float>& right, const std::vector<float>& expected)
{
    auto feed = [&](MPSGraphTensor* tensor, const std::vector<float>& values) {
        auto buffer = [device newBufferWithBytes:values.data() length:values.size() * sizeof(float) options:shared];
        require(buffer != nil, "MPSGraph input allocation");
        return [[MPSGraphTensorData alloc] initWithMTLBuffer:buffer shape:tensor.shape dataType:MPSDataTypeFloat32];
    };
    auto* x = feed(a, left);
    auto* y = feed(b, right);
    const auto before = hostStats ? readStats() : DirectHostStats{};
    auto* result = [graph runWithMTLCommandQueue:[device newCommandQueue]
        feeds:@{a:x, b:y} targetTensors:@[output] targetOperations:nil];
    require([result[output].shape isEqualToArray:shape], "wrong MPSGraph output shape");
    if (hostStats) {
        const auto after = readStats();
        require(after.dispatches > before.dispatches && after.retired > before.retired,
                "MPSGraph work did not retire");
        require(after.scratchDispatches == before.scratchDispatches, "MPSGraph private tile spilled");
        printf("Direct graph %s: %u dispatches, %u scratch\n", [shape componentsJoinedByString:@"x"].UTF8String,
               after.dispatches - before.dispatches, after.scratchDispatches - before.scratchDispatches);
    } else {
        size_t count = 1;
        for (NSNumber* extent in shape)
            count *= extent.unsignedIntegerValue;
        require(count == expected.size() && result[output].dataType == MPSDataTypeFloat32,
                "MPSGraph reference extent or element type");
        std::vector<float> actual(count);
        [result[output].mpsndarray readBytes:actual.data() strideBytes:nil];
        require(actual == expected, "Apple MPSGraph differs from exact CPU reference");
        printf("%s matched all %zu outputs at 0 ULP\n", device.name.UTF8String, actual.size());
    }
}

std::vector<float> graphInput(size_t count, unsigned seed)
{
    std::vector<float> values(count);
    for (float& value : values) {
        seed = seed * 1664525u + 1013904223u;
        value = (int(seed >> 28) - 8) / 16.0f;
    }
    return values;
}

void mpsEdgeCase(id<MTLDevice> device, int rows, int inner, int columns)
{
    auto* graph = [MPSGraph new];
    auto* a = [graph placeholderWithShape:@[@(rows),@(inner)] dataType:MPSDataTypeFloat32 name:@"a"];
    auto* b = [graph placeholderWithShape:@[@(inner),@(columns)] dataType:MPSDataTypeFloat32 name:@"b"];
    auto* output = [graph matrixMultiplicationWithPrimaryTensor:a secondaryTensor:b name:nil];
    auto left = graphInput(rows * inner, 1);
    auto right = graphInput(inner * columns, 2);
    std::vector<float> expected(rows * columns);
    for (int i = 0; i < rows; ++i)
        for (int k = 0; k < inner; ++k)
            for (int j = 0; j < columns; ++j)
                expected[i * columns + j] += left[i * inner + k] * right[k * columns + j];
    checkGraph(device, graph, a, b, output, @[@(rows),@(columns)], left, right, expected);
}

void mpsDepthwiseCase(id<MTLDevice> device, int height, int width, int channels)
{
    auto* graph = [MPSGraph new];
    auto* image = [graph placeholderWithShape:@[@1,@(height),@(width),@(channels)]
                                     dataType:MPSDataTypeFloat32 name:@"image"];
    auto* weights = [graph placeholderWithShape:@[@1,@(channels),@3,@3] dataType:MPSDataTypeFloat32 name:@"filter"];
    auto* desc = [MPSGraphDepthwiseConvolution2DOpDescriptor
        descriptorWithDataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutOIHW];
    desc.paddingStyle = MPSGraphPaddingStyleTF_SAME;
    auto* output = [graph depthwiseConvolution2DWithSourceTensor:image weightsTensor:weights descriptor:desc name:nil];
    auto input = graphInput(height * width * channels, 3);
    auto filter = graphInput(channels * 9, 4);
    std::vector<float> expected(input.size());
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            for (int ky = 0; ky < 3; ++ky)
                for (int kx = 0; kx < 3; ++kx) {
                    const int row = y + ky - 1, col = x + kx - 1;
                    if (row < 0 || row >= height || col < 0 || col >= width)
                        continue;
                    for (int c = 0; c < channels; ++c)
                        expected[(y * width + x) * channels + c] +=
                            input[(row * width + col) * channels + c] * filter[c * 9 + ky * 3 + kx];
                }
    checkGraph(device, graph, image, weights, output, image.shape, input, filter, expected);
}

void mpsTileCase(id<MTLDevice> device, std::string_view scenario)
{
    if (scenario == "mps-edge") {
        mpsEdgeCase(device, 2305, 33, 65);
        mpsEdgeCase(device, 575, 31, 47);
        mpsEdgeCase(device, 2305, 32, 64);
    } else if (scenario == "mps-depthwise") {
        mpsDepthwiseCase(device, 144, 176, 32);
        mpsDepthwiseCase(device, 33, 35, 16);
    } else {
        throw std::invalid_argument("unknown MPSGraph tile fixture");
    }
}

void mpsSuperResolutionCase(id<MTLDevice> device)
{
    auto* graph = [MPSGraph new];
    auto* input = [graph placeholderWithShape:@[@1,@192,@192,@32] dataType:MPSDataTypeFloat32 name:@"input"];
    auto* weights = [graph placeholderWithShape:@[@32,@32,@3,@3] dataType:MPSDataTypeFloat32 name:@"weights"];
    auto* convolution = [MPSGraphConvolution2DOpDescriptor descriptorWithStrideInX:1 strideInY:1 dilationRateInX:1
        dilationRateInY:1 groups:1 paddingStyle:MPSGraphPaddingStyleTF_SAME
        dataLayout:MPSGraphTensorNamedDataLayoutNHWC weightsLayout:MPSGraphTensorNamedDataLayoutOIHW];
    auto* features = [graph convolution2DWithSourceTensor:input weightsTensor:weights descriptor:convolution name:nil];
    auto* activated = [graph reLUWithTensor:features name:nil];
    auto* output = [graph resizeTensor:activated size:@[@384,@384] mode:MPSGraphResizeBilinear centerResult:YES
                         alignCorners:NO layout:MPSGraphTensorNamedDataLayoutNHWC name:nil];
    auto inputBuffer = [device newBufferWithLength:192 * 192 * 32 * sizeof(float) options:shared];
    auto weightsBuffer = [device newBufferWithLength:32 * 32 * 3 * 3 * sizeof(float) options:shared];
    auto* inputData = [[MPSGraphTensorData alloc] initWithMTLBuffer:inputBuffer shape:input.shape dataType:MPSDataTypeFloat32];
    auto* weightsData = [[MPSGraphTensorData alloc] initWithMTLBuffer:weightsBuffer shape:weights.shape dataType:MPSDataTypeFloat32];
    const auto before = readStats();
    auto* result = [graph runWithMTLCommandQueue:[device newCommandQueue]
        feeds:@{input:inputData, weights:weightsData} targetTensors:@[output] targetOperations:nil];
    const auto after = readStats();
    require([result[output].shape isEqualToArray:@[@1,@384,@384,@32]] &&
            after.dispatches > before.dispatches && after.retired > before.retired,
            "MPSGraph convolution and 2x resize did not retire");
    printf("MPSGraph super resolution retired %u dispatches, %u with scratch, %u dependency barriers\n",
           after.dispatches - before.dispatches, after.scratchDispatches - before.scratchDispatches,
           after.dependencyBarriers - before.dependencyBarriers);
}

void rejectedCase(id<MTLDevice> device, bool timeout)
{
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    if (!timeout) {
        auto* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        descriptor.visibilityResultBuffer = [device newBufferWithLength:4096 options:shared];
        require([commands renderCommandEncoderWithDescriptor:descriptor] == nil, "unsupported render feature was accepted");
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError && readStats().retired == 0, "unsupported Direct pass was submitted");
        auto fresh = [queue commandBuffer];
        finish(fresh);
        puts("Unsupported pass failed before submit and left the queue usable");
        return;
    }
    __block std::atomic<unsigned>* releases = new std::atomic<unsigned>(0);
    @autoreleasepool {
        void* pages = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        require(pages != MAP_FAILED, "allocate imported test pages");
        id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:pages length:16384 options:shared
                                                 deallocator:^(void* address, NSUInteger length) {
            ++*releases;
            munmap(address, length);
        }];
        require(buffer != nil, "import lifetime fixture");
        auto blit = [commands blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(0, 16) value:0xff];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError, "timed-out command did not fail");
        commands = nil;
    }
    require(releases->load() == 0 && readStats().blits == 1 && readStats().retired == 0,
            "an unretired blit released its Metal owner");
    auto next = [queue commandBuffer];
    [next commit];
    [next waitUntilCompleted];
    require(next.status == MTLCommandBufferStatusError, "timed-out phase3 session accepted more work");
    puts("Timed-out blit retained its imported Metal owner and invalidated the session");
}

void enqueueCase(id<MTLDevice> device)
{
    auto buffer = [device newBufferWithLength:16 options:shared];
    auto queue = [device newCommandQueue];
    auto first = [queue commandBuffer];
    auto second = [queue commandBuffer];
    auto fill = [&](id<MTLCommandBuffer> command, uint8_t byte) {
        id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
        [encoder fillBuffer:buffer range:NSMakeRange(0, 16) value:byte];
        [encoder endEncoding];
    };
    fill(first, 0x26);
    fill(second, 0xc8);
    [first enqueue];
    [second commit];
    finish(first);
    [second waitUntilCompleted];
    require(second.status == MTLCommandBufferStatusCompleted &&
            static_cast<uint8_t*>(buffer.contents)[0] == 0xc8 && readStats().retired == 2,
            "command buffers retired out of their explicit enqueue order");
    puts("Explicit queue order survived reverse commits");
}

void computeFixture(id<MTLDevice> device, id<MTLLibrary> shaders, NSString* entry, NSUInteger threads)
{
    NSError* error = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:entry] error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "create compute fixture pipeline");
    auto buffer = [device newBufferWithLength:16 options:shared];
    auto command = [[device newCommandQueue] commandBuffer];
    auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:buffer offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(threads,1,1)];
    [encoder endEncoding];
    finish(command);
    require(readStats().dispatches == 1, "compute fixture did not retire one dispatch");
}

// Model repeated buffer-only traversal dispatches. Check both binding identity
// and changing ranges. Report encoding cost separately from fence retirement.
void bindingReuseCase(id<MTLDevice> device, bool useHeap)
{
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "kernel void gather(device const uint* a [[buffer(0)]], device const uint* b [[buffer(1)]],"
        " device const uint* c [[buffer(2)]], device const uint* d [[buffer(3)]],"
        " device uint* dst [[buffer(4)]], uint i [[thread_position_in_grid]])"
        " { dst[i] = a[i] + b[i] + c[i] + d[i]; }" options:nil error:&error];
    require(shaders, error.localizedDescription.UTF8String ?: "compile gather shader");
    auto pipeline = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:@"gather"] error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "create gather pipeline");
    auto queue = [device newCommandQueue];
    const auto before = readStats();
    id<MTLHeap> heap = nil;
    if (useHeap) {
        auto desc = [MTLHeapDescriptor new];
        desc.storageMode = MTLStorageModeShared;
        desc.size = 4096;
        heap = [device newHeapWithDescriptor:desc];
        require(heap, "gather heap");
    }
    std::array<id<MTLBuffer>, 5> buffers;
    for (unsigned i = 0; i < buffers.size(); ++i) {
        buffers[i] = heap ? [heap newBufferWithLength:512 options:shared]
                          : [device newBufferWithLength:512 options:shared];
        require(buffers[i], "gather buffer");
        auto* words = static_cast<unsigned*>(buffers[i].contents);
        words[0] = 2 * i;
        words[64] = 2 * i + 1;
    }
    const auto allocated = readStats();
    require(allocated.boImports == before.boImports &&
            allocated.boMaps - before.boMaps == (useHeap ? 1 : buffers.size()), "gather backing maps");
    static unsigned seen;
    auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    callback(+[](const detail::MockDispatch& work) {
        unsigned offset = seen++ % 2;
        for (unsigned i = 0; i < 5; ++i) {
            const auto bytes = work.arguments[i].bytes;
            require(bytes.size() == 512 - 256 * offset, "cached binding extent");
            unsigned word;
            std::memcpy(&word, bytes.data(), sizeof(word));
            require(word == 2 * i + offset, "cached binding address");
        }
    });
    constexpr unsigned count = 1024;
    DirectHostStats warm;
    std::array<uint64_t, 11> elapsed;
    for (unsigned iteration = 0; iteration <= elapsed.size(); ++iteration) {
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            auto encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            for (unsigned slot = 0; slot < buffers.size(); ++slot)
                [encoder setBuffer:buffers[slot] offset:0 atIndex:slot];
            const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            for (unsigned i = 0; i < count; ++i) {
                for (unsigned slot = 0; slot < buffers.size(); ++slot)
                    [encoder setBufferOffset:(i % 2) * 256 atIndex:slot];
                [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            }
            if (iteration)
                elapsed[iteration - 1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            [encoder endEncoding];
            finish(commands);
        }
        if (!iteration)
            warm = readStats();
    }
    callback(nullptr);
    const auto done = readStats();
    require(done.boMaps == warm.boMaps && done.boImports == before.boImports, "gather remapped live buffers");
    require(seen == (elapsed.size() + 1) * count, "missing gather dispatch");
    std::sort(elapsed.begin(), elapsed.end());
    printf("Five buffers, %u dispatches, median host encoding %.1f ns/dispatch\n",
           seen, double(elapsed[elapsed.size() / 2]) / count);
}

void sourceCase(id<MTLDevice> device)
{
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "kernel void testSource(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = i; }"
        options:nil error:&error];
    require(shaders != nil, error.localizedDescription.UTF8String ?: "compile Metal source");
    computeFixture(device, shaders, @"testSource", 4);
    puts("Metal source compiled to AIR and retired through Direct compute");
}

void subgroupBudgetCase(id<MTLDevice> device)
{
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "kernel void subgroupBudget(device uint* out [[buffer(0)]], threadgroup uint* scratch [[threadgroup(0)]],"
        "    uint lane [[thread_index_in_threadgroup]], uint2 pos [[thread_position_in_grid]]) {"
        "    scratch[lane] = pos.x + pos.y;"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);"
        "    out[pos.y * 32 + pos.x] = simd_shuffle(scratch[lane], ushort(0));"
        "}" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "compile subgroup fixture");
    auto descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = [library newFunctionWithName:@"subgroupBudget"];
    descriptor.maxTotalThreadsPerThreadgroup = 256;
    auto pipeline = [device newComputePipelineStateWithDescriptor:descriptor options:0 reflection:nil error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "create subgroup pipeline");
    const auto staticBytes = pipeline.staticThreadgroupMemoryLength;
    const auto memoryLimit = device.maxThreadgroupMemoryLength;
    require(pipeline.maxTotalThreadsPerThreadgroup == 256 && staticBytes > 0 && staticBytes < memoryLimit,
            "compiler did not report the capped pipeline's subgroup emulation memory");

    auto output = [device newBufferWithLength:256 * sizeof(uint32_t) options:shared];
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:output offset:0 atIndex:0];
    [encoder setThreadgroupMemoryLength:memoryLimit atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
    [encoder setThreadgroupMemoryLength:(memoryLimit - staticBytes) & ~NSUInteger(15) atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(31, 8, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
    [encoder endEncoding];
    const auto before = readStats();
    finish(command);
    require(readStats().dispatches == before.dispatches + 2, "full and partial subgroup dispatches did not retire");
    printf("Subgroup pipeline reports %zu static bytes and a 256-thread cap. Full and partial groups retired.\n",
           size_t(staticBytes));
}

void linkedCase(id<MTLDevice> device)
{
    NSError* error = nil;
    auto entry = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "[[visible]] uint transform(uint x);\n"
        "kernel void linked_entry(device uint* out [[buffer(0)]], uint lane [[thread_position_in_grid]]) {"
        " out[lane] = transform(lane); }" options:nil error:&error];
    require(entry != nil, error.localizedDescription.UTF8String ?: "compile the linked entry");
    auto library = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "constant uint addend [[function_constant(0)]];\n"
        "[[visible]] uint add(uint x) { return x + addend; }" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "compile the visible function");
    auto* functionDescriptor = [MTLFunctionDescriptor functionDescriptor];
    functionDescriptor.name = @"add";
    functionDescriptor.specializedName = @"transform";
    functionDescriptor.constantValues = [MTLFunctionConstantValues new];
    uint32_t value = 7;
    [functionDescriptor.constantValues setConstantValue:&value type:MTLDataTypeUInt atIndex:0];
    auto function = [library newFunctionWithDescriptor:functionDescriptor error:&error];
    require(function && function.functionType == MTLFunctionTypeVisible,
            error.localizedDescription.UTF8String ?: "make the specialized visible function");
    for (BOOL privateLink : {NO, YES}) {
        auto* descriptor = [MTLComputePipelineDescriptor new];
        descriptor.computeFunction = [entry newFunctionWithName:@"linked_entry"];
        descriptor.linkedFunctions = [MTLLinkedFunctions linkedFunctions];
        if (privateLink)
            descriptor.linkedFunctions.privateFunctions = @[function];
        else
            descriptor.linkedFunctions.functions = @[function];
        auto pipeline = [device newComputePipelineStateWithDescriptor:descriptor options:0 reflection:nil error:&error];
        require(pipeline != nil, error.localizedDescription.UTF8String ?: "create linked compute pipeline");
        auto output = [device newBufferWithLength:16 options:shared];
        auto command = [[device newCommandQueue] commandBuffer];
        auto encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:output offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [encoder endEncoding];
        finish(command);
    }
    require(readStats().dispatches == 2, "Direct did not submit both linked pipeline variants");
    puts("Direct compiled and dispatched public and private links to specialized AIR in separate libraries");
}

void icbShareableCase(id<MTLDevice> device, const char* genericLibrary)
{
    auto shaders = library(device, genericLibrary);
    auto* descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = [shaders newFunctionWithName:@"generic_private"];
    descriptor.supportIndirectCommandBuffers = YES;
    NSError* error = nil;
    auto pipeline = [device newComputePipelineStateWithDescriptor:descriptor options:0 reflection:nil error:&error];
    require(pipeline && pipeline.supportIndirectCommandBuffers,
            error.localizedDescription.UTF8String ?: "create the ICB compute pipeline");
    const auto page = size_t(getpagesize());
    void* pages = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "allocate the shareable buffer pages");
    const auto options = MTLResourceOptions(0x100000 | (MTLStorageModeShared << MTLResourceStorageModeShift));
    auto buffer = [device newBufferWithBytesNoCopy:pages length:page options:options
        deallocator:^(void* pointer, NSUInteger length) { munmap(pointer, length); }];
    if (!buffer)
        munmap(pages, page);
    require(buffer && buffer.contents == pages && buffer.device == device, "shareable no-copy buffer import");

    auto* commands = [MTLIndirectCommandBufferDescriptor new];
    commands.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    commands.maxKernelBufferBindCount = 1;
    auto bufferCommands = [device newIndirectCommandBufferWithDescriptor:commands maxCommandCount:1 options:0];
    require(bufferCommands && [bufferCommands isKindOfClass:NSClassFromString(@"NBIndirectCommandBuffer")],
            "create the installed frontend ICB");
    auto indirect = [bufferCommands indirectComputeCommandAtIndex:0];
    require(indirect != nil, "get the ICB compute command");
    [indirect setComputePipelineState:pipeline];
    [indirect setKernelBuffer:buffer offset:0 atIndex:0];
    [indirect concurrentDispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    auto command = [[device newCommandQueue] commandBuffer];
    auto compute = [command computeCommandEncoder];
    [compute useResource:buffer usage:MTLResourceUsageWrite];
    [compute executeCommandsInBuffer:bufferCommands withRange:NSMakeRange(0,1)];
    [compute endEncoding];
    finish(command);
    require(readStats().legacy > 0, "ICB compute did not submit through Turnip");
    puts("Hybrid imported a bit-20 no-copy buffer and submitted an AS8 ICB compute pipeline through Turnip");
}

// Alternate four different descriptors with equal padded requirements. Two images fit
// in the object recycler. The next one needs a spare block after the first eviction.
void compositorSpareCase(id<MTLDevice> device, std::string_view scenario)
{
    const bool client = scenario == "spare-client";
    const bool limited = scenario == "spare-limited";
    auto setting = [](const char* key) -> std::string_view {
        const char* value = getenv(key);
        return value ? value : "";
    };
    require(setting("TU_DARWIN_BO_CACHE_MB") == (client ? "16" : "8") &&
            setting("TU_DARWIN_BO_CACHE_SMALL_MB") == (client ? "8" : "16"),
            "Turnip BO budgets changed");
    const auto reserve = setting("METAL2VULKAN_IMAGE_SPARE_MIB");
    if (client) {
        require(reserve.empty(), "compositor image reserve leaked to an app");
        return;
    }
    constexpr uint64_t pixels = 3200 * 2136;
    constexpr uint64_t bytes = pixels * 8;
    const auto initial = readStats().boAllocatedBytes;
    uint64_t warm = 0;
    for (NSUInteger i = 0; i < 14; ++i) {
        if (i == 6)
            warm = readStats().boAllocatedBytes;
        @autoreleasepool {
            const NSUInteger width = 3200 - i % 4;
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                width:width height:2136 mipmapped:NO];
            desc.storageMode = MTLStorageModeMemoryless;
            desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> image = [device newTextureWithDescriptor:desc];
            require(image && image.width == width && image.height == 2136 &&
                    image.storageMode == MTLStorageModeMemoryless && image.pixelFormat == desc.pixelFormat,
                    "invalid secondary composite target");
        }
    }
    const auto hot = readStats().boAllocatedBytes - warm;
    printf("Compositor BO bytes: warmup %llu, next eight targets %llu\n", warm - initial, hot);
    require(warm - initial >= 2 * bytes, "no cold target allocation observed");
    require(limited ? hot >= 7 * bytes : hot < bytes, "unexpected hot target allocation");
    require(reserve == (limited ? "52" : "53"), "wrong compositor spare bound or ignored override");
}

void cyclesCase(id<MTLDevice> device, bool hybrid, std::string_view process)
{
    const bool blender = process == "Blender";
    NSString* expected = hybrid ? @"Adreno (TM) 830" : @"Piano A830 Direct";
    if (blender)
        expected = hybrid ? @"Apple M4 (Adreno (TM) 830)" : @"Apple M4 (Piano A830 Direct)";
    NSString* name = device.name;
    require([name isEqualToString:expected], "unexpected device name for client process");
    const char* utf8 = name.UTF8String;
    const bool admitted = strstr(utf8, "Apple") && !strstr(utf8, "Intel") && !strstr(utf8, "AMD") && device.hasUnifiedMemory;
    require(admitted == blender, "Cycles Metal admission differs from the expected process scope");
    printf("%s sees %s\n", getprogname(), utf8);
    if (!blender)
        return;

    require(device.registryID == hostService + 1, "Cycles registry ID query failed");
    require([device respondsToSelector:@selector(supportsRaytracing)] && !device.supportsRaytracing,
            "Cycles unexpectedly has MetalRT on the non-RT route");
    require([device respondsToSelector:@selector(setShouldMaximizeConcurrentCompilation:)],
            "Cycles concurrent compilation setter is missing");
    device.shouldMaximizeConcurrentCompilation = YES;
    require(device.shouldMaximizeConcurrentCompilation &&
            [device respondsToSelector:@selector(maximumConcurrentCompilationTaskCount)],
            "Cycles concurrent compilation properties are missing");
    if (!hybrid)
        require(device.maximumConcurrentCompilationTaskCount == 1, "Direct source compiler limit should be one");
    require(device.recommendedMaxWorkingSetSize >= 256 * 1024 * 1024 && device.maxBufferLength > 0 &&
            device.maxThreadgroupMemoryLength > 0, "Cycles memory limits are missing");
    require([device respondsToSelector:@selector(argumentBuffersSupport)] &&
            device.argumentBuffersSupport <= MTLArgumentBuffersTier2, "invalid argument-buffer tier");
    require([device respondsToSelector:@selector(readWriteTextureSupport)] &&
            device.readWriteTextureSupport <= MTLReadWriteTextureTier2, "invalid read-write texture tier");
    require([device supportsFamily:MTLGPUFamilyCommon1] && ![device supportsFamily:MTLGPUFamilyApple9],
            "Cycles unexpectedly changed GPU family answers");
    puts("Cycles device selectors answered after admission");
}

void cyclesSubmission(id<MTLDevice> device, const char* genericLibrary, bool hybrid)
{
    auto* descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = [library(device, genericLibrary) newFunctionWithName:@"generic_private"];
    auto compiled = dispatch_semaphore_create(0);
    __block id<MTLComputePipelineState> pipeline;
    __block NSError* error;
    [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone
        completionHandler:^(id<MTLComputePipelineState> result, MTLComputePipelineReflection*, NSError* failure) {
            pipeline = result;
            error = failure;
            dispatch_semaphore_signal(compiled);
        }];
    constexpr auto timeout = 5 * NSEC_PER_SEC;
    require(dispatch_semaphore_wait(compiled, dispatch_time(DISPATCH_TIME_NOW, timeout)) == 0,
            "Cycles pipeline completion was not called");
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "Cycles asynchronous pipeline failed");

    id<MTLSharedEvent> event = [device newSharedEvent];
    require(event != nil && event.signaledValue == 0 && ![event waitUntilSignaledValue:1 timeoutMS:0],
            "Cycles shared event could not be initialized");
    auto notified = dispatch_semaphore_create(0);
    auto queue = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.host-event", DISPATCH_QUEUE_SERIAL);
    auto* listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:queue];
    __block bool completed = false;
    __block unsigned submissions = 0;
    [event notifyListener:listener atValue:1 block:^(id<MTLSharedEvent> reached, uint64_t value) {
        const auto stats = readStats();
        submissions = hybrid ? stats.legacy : stats.retired;
        completed = reached == event && value >= 1;
        dispatch_semaphore_signal(notified);
    }];

    auto buffer = [device newBufferWithLength:16 options:shared];
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:buffer offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [encoder endEncoding];
    [commands encodeSignalEvent:event value:1];
    [commands commit];
    require(dispatch_semaphore_wait(notified, dispatch_time(DISPATCH_TIME_NOW, timeout)) == 0,
            "Cycles shared event did not notify its listener");
    require(completed && submissions > 0, "Cycles shared event notified before the dispatch");
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted && [event waitUntilSignaledValue:1 timeoutMS:0],
            "Cycles command did not retire with the shared event signaled");
    puts("Cycles asynchronous pipeline dispatched and notified its shared-event listener");
}
} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            if (argc == 3 && std::string_view(argv[1]) == "--apple-graph") {
                auto apple = MTLCreateSystemDefaultDevice();
                require(apple != nil, "need Apple Metal for the MPSGraph reference");
                mpsTileCase(apple, argv[2]);
                return 0;
            }
            require(argc == 6, "usage: direct-bundle-host BUNDLE RENDER-METALLIB COMPUTE-METALLIB GENERIC-METALLIB CASE");
            const std::string_view scenario = argv[5];
            const bool scanout = scenario == "bgra" || scenario == "hdr" || scenario == "msaa";
            constexpr std::string_view cyclesPrefix = "cycles-";
            const bool cycles = scenario.starts_with(cyclesPrefix);
            const bool spare = scenario == "spare-native" || scenario == "spare-limited" || scenario == "spare-client";
            const bool hybrid = [NSFileManager.defaultManager fileExistsAtPath:
                [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/libvulkan_freedreno.dylib"]];
            // hybrid-default: rows 2/3 ship the Direct device for every program but WindowServer.
            const bool legacy = scenario == "hybrid-master" ||
                                scenario == "hybrid-render-disabled" ||
                                scenario == "icb-shareable" || (cycles && hybrid) || spare;
            if (spare) {
                require(hybrid, "the compositor spare test requires the installed hybrid");
                setprogname(scenario == "spare-client" ? "PianoGpuBench" : "WindowServer");
            }
            if (cycles)
                setprogname(argv[5] + cyclesPrefix.size());
            auto setup = symbol<decltype(&piano_phase3_host_setup)>("piano_phase3_host_setup");
            hostStats = symbol<decltype(&piano_phase3_host_stats)>("piano_phase3_host_stats");
            offer = symbol<decltype(&piano_phase3_host_offer)>("piano_phase3_host_offer");
            setup(scenario == "rt-fuse" ? DirectHostMode::no_rt : scanout ? DirectHostMode::scanout : legacy ? DirectHostMode::legacy :
                  scenario == "timeout" || scenario.ends_with("-timeout") ? DirectHostMode::timeout :
                  scenario == "pipeline-busy" || scenario == "window-busy" || scenario == "window-joined-busy" ?
                      DirectHostMode::single_slot :
                  scenario == "depth2-prefix" ? DirectHostMode::two_slot :
                  scenario == "batched" || scenario == "pipeline" || scenario == "window" ||
                  scenario == "window-joined" ? DirectHostMode::hold_fence : DirectHostMode::native);
            NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
            auto* plugin = dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW);
            require(plugin != nullptr, plugin ? "" : dlerror());
            Class principal = NSClassFromString(@"NativeAdrenoMetalDevice");
            require(principal != Nil, "bundle principal class");
            id<MTLDevice> device = [[principal alloc] initWithAcceleratorPort:hostService];
            if (scenario == "master") {
                require(!device && !readStats().openAttempts && !readStats().icdLoads, "pure master switch opened a driver");
                puts("Pure master switch performed zero accelerator opens and zero ICD loads");
                return 0;
            }
            require(device != nil, "open c179 bundle over fake PianoA830");
            if (spare)
                compositorSpareCase(device, scenario);
            if (cycles)
                cyclesCase(device, hybrid, scenario.substr(cyclesPrefix.size()));
            if (scenario == "cycles-Blender")
                cyclesSubmission(device, argv[4], hybrid);
            if (scenario == "icb-shareable")
                icbShareableCase(device, argv[4]);
            if (legacy) {
                const auto stats = readStats();
                require(![device.name isEqualToString:@"Piano A830 Direct"] && stats.opens == stats.closes + 1 && icdMapped(),
                        "hybrid master switch did not select the legacy device");
                puts("Hybrid legacy device opened with a single live accelerator connection");
                return 0;
            }
            require((cycles || [device.name isEqualToString:@"Piano A830 Direct"]) && device.registryID == hostService + 1,
                    "bundle did not expose the native Metal device");
            auto second = symbol<decltype(&piano_phase3_host_second_open_refused)>("piano_phase3_host_second_open_refused");
            require(second() && readStats().openAttempts == 1, "second native GPU open reached IOKit");
            if (cycles) {
                finish([[device newCommandQueue] commandBuffer]);
            } else if (scenario == "rt" || scenario == "rt-fuse") {
                rayTracingCase(device, @(argv[1]), [@(argv[3]) stringByDeletingLastPathComponent], scenario == "rt");
            } else if (scenario == "real-mtldevice") {
                registrationCase(device);
                finish([[device newCommandQueue] commandBuffer]);
            } else if (scenario == "video-planes") {
                planeCase(device);
            } else if (scenario == "xr10") {
                xrCase(device, library(device, argv[2]));
            } else if (scenario == "drawable") {
                drawableCase(device);
            } else if (scenario == "large-buffer") {
                largeBufferCase(device);
            } else if (scenario == "pure-default" || scenario == "hybrid-default") {
                finish([[device newCommandQueue] commandBuffer]);
                puts(scenario == "pure-default" ? "Pure Direct opened without opt-in environment variables"
                                                : "Hybrid opened the Direct device without opt-in environment variables");
            } else if (scenario == "source") {
                sourceCase(device);
            } else if (scenario == "subgroup-budget") {
                subgroupBudgetCase(device);
            } else if (scenario == "heaps") {
                heapCase(device, library(device, argv[4]));
            } else if (scenario == "binding-reuse" || scenario == "binding-heap") {
                bindingReuseCase(device, scenario == "binding-heap");
            } else if (scenario == "hazard-offset") {
                heapOffsetCase(device, library(device, argv[3]));
            } else if (scenario == "hazard-serial" || scenario == "hazard-concurrent") {
                hazardCase(device, library(device, argv[3]),
                           scenario == "hazard-serial" ? MTLDispatchTypeSerial : MTLDispatchTypeConcurrent);
            } else if (scenario.starts_with("window")) {
                windowCase(device, library(device, argv[4]), scenario);
            } else if (scenario == "depth2-prefix" || scenario == "depth1-drain" ||
                       scenario == "depth2-prefix-timeout" || scenario == "depth4-default-stream") {
                depthPrefixCase(device, library(device, argv[3]), scenario);
            } else if (scenario.starts_with("pipeline")) {
                pipelinedCase(device, library(device, argv[4]), scenario);
            } else if (scenario == "batched") {
                batchedCase(device, library(device, argv[4]));
            } else if (scenario == "scratch" || scenario == "isolate") {
                scratchCase(device, scenario == "isolate");
            } else if (scenario == "vector-triad-source") {
                vectorTriadCase(device);
            } else if (scenario == "mps-convolution") {
                mpsConvolutionCase(device);
            } else if (scenario == "mps-edge" || scenario == "mps-depthwise") {
                mpsTileCase(device, scenario);
            } else if (scenario == "mps-matrix") {
                mpsMatrixCase(device);
            } else if (scenario == "mps-super-resolution") {
                mpsSuperResolutionCase(device);
            } else if (scenario == "linked") {
                linkedCase(device);
            } else if (scenario == "generic-private") {
                computeFixture(device, library(device, argv[4]), @"generic_private", 1);
                puts("AIR address space 8 private-pointer dispatch retired through Direct compute");
            } else if (scenario == "enqueue") {
                enqueueCase(device);
            } else if (scenario == "unsupported" || scenario == "timeout") {
                rejectedCase(device, scenario == "timeout");
            } else {
                auto shaders = library(device, argv[2]);
                if (scenario == "mixed" || scenario == "hybrid-single-switch")
                    mixedCase(device, shaders, library(device, argv[3]));
                else
                    renderCase(device, shaders, scenario);
            }
            const auto stats = readStats();
            require(stats.opens == 1 && stats.closes == 0 && stats.icdLoads == 0 && stats.legacy == 0,
                    "Direct run opened another connection, loaded the ICD, or submitted Vulkan work");
            require(!icdMapped(), "Vulkan ICD mapped");
            printf("One 0x4147 open; zero Vulkan loads and submissions\n");
            return 0;
        } catch (const std::exception& error) {
            fprintf(stderr, "FAIL %s\n", error.what());
            return 1;
        }
    }
}
