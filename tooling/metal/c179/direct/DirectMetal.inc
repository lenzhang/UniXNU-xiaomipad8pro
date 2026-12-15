/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include "DirectFailureAccounting.hpp"
#include "render/DirectMetalBackend.hpp"
#include "rop/DirectClear.hpp"
#include "NativeAdrenoDirectShared.h"
#include "transport.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace native = piano::a830;
namespace render = native::render;
namespace tex = native::tex;

extern "C" bool piano_air_functions(const void*, size_t, void*,
                                    void (*)(void*, const void*, size_t, uint32_t));

template<typename T, void (*Destroy)(T*)>
using RenderHandle = std::unique_ptr<T, decltype(Destroy)>;
using BufferHandle = std::shared_ptr<piano_render_buffer>;
using PassHandle = RenderHandle<piano_render_encoder, piano_render_encoder_destroy>;
using DrawList = RenderHandle<piano_render_commands, piano_render_commands_destroy>;

static void checkedRender(int status)
{
    if (status != PIANO_RENDER_OK)
        throw std::runtime_error(piano_render_last_error());
}

static NSError* directError(NSString* message, NSString* domain = MTLCommandBufferErrorDomain)
{
    return [NSError errorWithDomain:domain code:1 userInfo:@{NSLocalizedDescriptionKey: message}];
}

static uint32_t u32(NSUInteger value)
{
    if (value > UINT32_MAX)
        throw std::out_of_range("Metal value exceeds the native 32-bit field");
    return uint32_t(value);
}

static uint8_t u8(NSUInteger value)
{
    if (value > UINT8_MAX)
        throw std::out_of_range("Metal value exceeds the native 8-bit field");
    return uint8_t(value);
}

template<typename Result, typename Fn>
static Result makeMetal(NSError** error, NSString* domain, Fn&& fn)
{
    try {
        auto result = fn();
        if (error)
            *error = nil;
        return result;
    } catch (const std::exception& e) {
        if (error)
            *error = directError(@(e.what()), domain);
        return nil;
    }
}

template<typename Result, typename Fn>
static Result makeMetal(NSError** error, NSString* domain,
                        piano::direct::FailureReason reason, const char* context, Fn&& fn)
{
    try {
        auto result = fn();
        if (error)
            *error = nil;
        return result;
    } catch (const std::exception& e) {
        char detail[320];
        if (reason == piano::direct::FailureReason::dispatch_variant_failed) {
            char classified[240];
            piano::direct::classify_variant_failure(e.what(), classified, sizeof(classified));
            if (context && *context)
                std::snprintf(detail, sizeof(detail), "%s %s", context, classified);
            else
                std::snprintf(detail, sizeof(detail), "%s", classified);
        } else if (context && *context) {
            std::snprintf(detail, sizeof(detail), "%s detail=%.180s", context, e.what());
        } else {
            std::snprintf(detail, sizeof(detail), "detail=%.240s", e.what());
        }
        piano::direct::record_failure(reason, detail);
        if (error)
            *error = directError(@(e.what()), domain);
        return nil;
    }
}

static void formatDirectTextureDetail(char* buf, size_t cap, const char* op, MTLTextureDescriptor* desc)
{
    if (!desc) {
        std::snprintf(buf, cap, "op=%s desc=null", op);
        return;
    }
    std::snprintf(buf, cap, "op=%s type=%s format=%lu usage=0x%lx storage=%s",
                  op,
                  piano::direct::texture_type_name(static_cast<uint64_t>(desc.textureType)),
                  (unsigned long)desc.pixelFormat,
                  (unsigned long)desc.usage,
                  piano::direct::storage_mode_name(static_cast<uint64_t>(desc.storageMode)));
}

struct DirectFormat {
    tex::Format texture;
    uint32_t bytes;
    std::optional<native::PixelFormat> compute = {};
};

static DirectFormat directFormat(MTLPixelFormat format)
{
    const auto& info = tex::format_info(tex::Format(u32(format)));
    return {info.format, info.bytes, native::PixelFormat(&info - tex::format_table)};
}

[[maybe_unused]] static void directColorClear(piano_render_attachment& attachment, MTLClearColor color)
{
    const auto words = native::rop::pack_clear(tex::Format(attachment.format),
        {color.red, color.green, color.blue, color.alpha});
    std::copy(words.begin(), words.end(), attachment.clear);
}

@interface NAMDirectObject : NSObject
@property(nonatomic,copy) NSString* label;
@property(nonatomic,strong) id<MTLDevice> device;
- (void)unsupported:(SEL)selector;
@end

static NSMethodSignature* protocolSignature(Protocol* protocol, SEL selector)
{
    for (BOOL required : {YES, NO}) {
        const auto description = protocol_getMethodDescription(protocol, selector, required, YES);
        if (description.types)
            return [NSMethodSignature signatureWithObjCTypes:description.types];
    }
    unsigned count = 0;
    auto protocols = protocol_copyProtocolList(protocol, &count);
    NSMethodSignature* signature = nil;
    for (unsigned i = 0; i < count && !signature; ++i)
        signature = protocolSignature(protocols[i], selector);
    free(protocols);
    return signature;
}

static NSMethodSignature* directProtocolSignature(id object, SEL selector)
{
    for (Class cls = object_getClass(object); cls; cls = class_getSuperclass(cls)) {
        unsigned count = 0;
        auto protocols = class_copyProtocolList(cls, &count);
        NSMethodSignature* signature = nil;
        for (unsigned i = 0; i < count && !signature; ++i)
            signature = protocolSignature(protocols[i], selector);
        free(protocols);
        if (signature)
            return signature;
    }
    return nil;
}

static void forwardUnsupportedDirectInvocation(NSInvocation* invocation)
{
    const char* selector = sel_getName(invocation.selector);
    id target = invocation.target;
    char detail[256];
    std::snprintf(detail, sizeof(detail), "class=%.96s selector=%.110s source=direct_forward",
                  target ? object_getClassName(target) : "?", selector ?: "?");
    piano::direct::record_failure(piano::direct::FailureReason::selector_fallthrough, detail);
    fprintf(stderr, "native-metal direct: unsupported %s\n", selector);
    std::vector<std::byte> zero(invocation.methodSignature.methodReturnLength);
    if (!zero.empty())
        [invocation setReturnValue:zero.data()];
}

static uint64_t traceObjectID()
{
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

@implementation NAMDirectObject {
    uint64_t _traceObjectID;
    uint64_t _protectionOptions;
}
- (instancetype)init
{
    if ((self = [super init]))
        _traceObjectID = traceObjectID();
    return self;
}
- (uint64_t)globalTraceObjectID { return _traceObjectID; }
// Core Animation tags every command buffer with the content-protection class of what it draws
// (MetalContext::start_command_buffer). This GPU has no protected memory; the value is kept and read back.
- (uint64_t)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(uint64_t)options { _protectionOptions = options; }
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
- (void)unsupported:(SEL)selector
{
    const char* name = sel_getName(selector);
    char detail[256];
    std::snprintf(detail, sizeof(detail), "class=%.96s selector=%.110s source=direct_unsupported",
                  object_getClassName(self), name ?: "?");
    piano::direct::record_failure(piano::direct::FailureReason::selector_fallthrough, detail);
    fprintf(stderr, "native-metal direct: unsupported %s\n", name);
}
@end

// One Direct device and connection per process. The scanout and worker queues
// can outlive callers of the Metal device, so the published state lives until exit.
struct DirectDeviceState {
    id<MTLDevice> device;
    std::unique_ptr<render::MetalBackend> backend;
    dispatch_queue_t worker;
    dispatch_queue_t callbacks;
    dispatch_queue_t presentation;
    std::mutex surfaceMutex;
    std::map<std::tuple<uint32_t, uintptr_t, size_t>, std::weak_ptr<piano_render_buffer>> surfaceImports;
    __weak id deviceWrapper;
    id acceleratorService;
    NSString* label;
    io_service_t port = IO_OBJECT_NULL;
    uint64_t registryID = 0;
    std::atomic<BOOL> maximizeCompilation{NO};
    uint64_t traceID = traceObjectID();
    std::atomic<uint64_t> heapViews{0}, heapBindings{0}, metalAllocations{0}, metalImports{0};
    std::atomic<uint64_t> compiledPipelines{0}, bindingRequests{0}, bindingCreations{0};
    std::atomic<uint64_t> commandBuffers{0}, batchedCommandBuffers{0}, computeSubmits{0}, nativeDispatches{0};
    std::atomic<uint64_t> nativeBlits{0};
    std::atomic<unsigned> reportedErrors{0}, pipelineErrors{0};
    NSMutableSet* abandonedResidency;
    bool statsEnabled = false;
    bool lost = false; // Accessed only on worker.
};
static DirectDeviceState* gDirectDeviceState;

@interface NAMDirectDeviceMethods : NSObject <MTLDevice>
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

@interface NAMDirectResource : NAMDirectObject
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic,strong) id<MTLHeap> heap;
@property(nonatomic) NSUInteger heapOffset;
@property(nonatomic,copy) dispatch_block_t releaseHeapReservation;
@end
@implementation NAMDirectResource {
    bool _aliasable;
}
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheMode(self.resourceOptions & 0xf); }
- (MTLStorageMode)storageMode { return MTLStorageMode((self.resourceOptions >> MTLResourceStorageModeShift) & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (BOOL)isAliasable { @synchronized(self) { return _aliasable; } }
- (void)makeAliasable
{
    @synchronized(self) {
        if (_releaseHeapReservation) {
            // Metal makes the caller responsible for synchronizing explicit aliases.
            _releaseHeapReservation();
            _releaseHeapReservation = nil;
            _aliasable = true;
        }
    }
}
- (IOSurfaceRef)_aneIOSurface { return nullptr; }
@end

@class NAMDirectTexture;
@interface NAMDirectBuffer : NAMDirectResource <MTLBuffer> {
@public
    BufferHandle backing;
@private
    std::once_flag _computeOnce;
    native::Buffer _computeBacking;
}
- (native::Buffer)computeBinding;
@property(nonatomic) NSUInteger length;
- (render::BufferView)viewAt:(NSUInteger)offset length:(NSUInteger)length;
@end

@interface NAMDirectTexture : NAMDirectResource <MTLTexture> {
@public
    BufferHandle backing;
    std::optional<tex::TextureLayout> layout;
}
@property(nonatomic,strong) MTLTextureDescriptor* descriptor;
@property(nonatomic,strong) NAMDirectBuffer* buffer;
@property(nonatomic) NSUInteger iosurfacePlane;
@property(nonatomic) IOSurfaceRef iosurface; // Kept alive by the backing's imported owner.
- (piano_render_surface)renderSurface:(NSUInteger)level slice:(NSUInteger)slice;
- (native::Texture2D)computeTexture:(native::Engine&)engine;
- (void)transferRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(void*)bytes
               rowPitch:(NSUInteger)pitch upload:(bool)upload;
@end

// Called after the render encoder has filled both generic attachment records.
[[maybe_unused]] static void directDepthStencilAttachments(piano_render_pass_desc& pass,
                                                           MTLRenderPassDescriptor* descriptor)
{
    auto& depth = pass.depth;
    auto& stencil = pass.stencil;
    const auto d = descriptor.depthAttachment;
    const auto s = descriptor.stencilAttachment;
    const auto z = d.clearDepth;
    const auto ref = s.clearStencil & 255;
    if (depth.format)
        depth.clear[0] = native::rop::depth_clear(tex::Format(depth.format), z, ref);
    if (!stencil.format) {
        if (depth.format == 255) depth.clear_mask = 7;
        return;
    }
    auto* t = (NAMDirectTexture*)s.texture;
    if (stencil.format == 255) {
        if (!depth.format) depth = stencil;
        else if (d.texture != s.texture || d.level != s.level || d.slice != s.slice || d.depthPlane != s.depthPlane)
            throw std::invalid_argument("packed depth and stencil must address the same subresource");
        depth.clear[0] = native::rop::depth_clear(tex::Format::depth24_stencil8, z, ref);
        depth.clear_mask = (d.texture && d.loadAction == MTLLoadActionClear ? 7 : 0) |
                           (s.loadAction == MTLLoadActionClear ? 8 : 0);
        if (depth.clear_mask) depth.load = MTLLoadActionClear;
        else if (s.loadAction == MTLLoadActionLoad) depth.load = MTLLoadActionLoad;
        if (s.storeAction == MTLStoreActionStore) depth.store = MTLStoreActionStore;
        stencil = {};
        return;
    }
    if (stencil.format == 260) {
        const auto plane = t->layout->stencil_plane();
        const auto& mip = plane.mips()[s.level];
        const auto stride = plane.layer_stride(u32(s.level));
        stencil.backing = {{t->backing.get(), t->backing ? mip.offset + stride * (s.slice + s.depthPlane) : 0, 0},
                           stride, mip.row_pitch, true, {}, 0, 0};
    }
    stencil.format = MTLPixelFormatStencil8;
    stencil.clear[0] = ref;
}

static BufferHandle allocateMetal(NSUInteger size)
{
    piano_render_buffer* buffer = nullptr;
    checkedRender(piano_render_buffer_allocate(gDirectDeviceState->backend->render, size, &buffer));
    if (gDirectDeviceState->statsEnabled)
        ++gDirectDeviceState->metalAllocations;
    return {buffer, piano_render_buffer_destroy};
}

static BufferHandle importMetal(void* address, size_t length, uint64_t tag,
                                std::shared_ptr<const void> owner)
{
    struct ImportOwner {
        std::atomic<unsigned> references{1};
        std::shared_ptr<const void> owner;
        void release() { if (--references == 0) delete this; }
    };
    auto* token = new ImportOwner{.owner = std::move(owner)};
    piano_render_buffer* buffer = nullptr;
    const auto status = piano_render_buffer_import(gDirectDeviceState->backend->render, address, length, false, tag,
        token, [](void* p) { ++static_cast<ImportOwner*>(p)->references; },
        [](void* p) { static_cast<ImportOwner*>(p)->release(); }, &buffer);
    token->release();
    checkedRender(status);
    if (gDirectDeviceState->statsEnabled)
        ++gDirectDeviceState->metalImports;
    return {buffer, piano_render_buffer_destroy};
}

static tex::TextureLayout directTextureLayout(MTLTextureDescriptor* desc, uint64_t offset = 0, uint32_t pitch = 0)
{
    if (!desc || (desc.textureType != MTLTextureType2D && desc.textureType != MTLTextureType2DArray &&
                  desc.textureType != MTLTextureType2DMultisample &&
                  desc.textureType != MTLTextureType2DMultisampleArray))
        throw std::invalid_argument("Direct texture must be two dimensional");
    const auto format = directFormat(desc.pixelFormat);
    const auto type = desc.textureType == MTLTextureType2DArray || desc.textureType == MTLTextureType2DMultisampleArray ?
                      tex::TextureType::d2_array : tex::TextureType::d2;
    const auto samples = u32(desc.sampleCount);
    const auto mode = !pitch && (samples > 1 || tex::format_info(format.texture).depth_stencil()) ?
                      tex::LayoutMode::tiled : tex::LayoutMode::linear;
    tex::TextureSpec spec{.format = format.texture, .type = type, .mode = mode, .width = u32(desc.width),
        .height = u32(desc.height), .depth = u32(desc.depth), .layers = u32(desc.arrayLength),
        .mip_levels = u32(desc.mipmapLevelCount), .samples = samples};
    if (pitch)
        spec.linear_import = tex::LinearImport{pitch, offset};
    return tex::TextureLayout::create(spec);
}

static NAMDirectTexture* metalTexture(id<MTLDevice> device, MTLTextureDescriptor* desc,
                                     NAMDirectBuffer* buffer, uint64_t offset, uint32_t pitch,
                                     IOSurfaceRef surface, NSUInteger plane)
{
    auto layout = directTextureLayout(desc, offset, pitch);
    const bool memoryless = desc.storageMode == MTLStorageModeMemoryless;
    auto texture = [NAMDirectTexture new];
    texture.device = device;
    texture.descriptor = [desc copy];
    texture.resourceOptions = desc.resourceOptions;
    texture.buffer = buffer;
    texture.heap = buffer.heap;
    texture.iosurface = surface ? (IOSurfaceRef)CFRetain(surface) : nullptr;
    texture.iosurfacePlane = plane;
    texture->layout = std::move(layout);
    if (buffer) {
        if (memoryless || texture->layout->size_bytes() > buffer.length)
            throw std::invalid_argument("Direct texture exceeds its backing buffer");
        texture->backing = buffer->backing;
    } else if (!memoryless) {
        texture->backing = allocateMetal(texture->layout->size_bytes());
    }
    return texture;
}

static native::Buffer directHeapView(id<MTLHeap> heap, const BufferHandle& view);

@implementation NAMDirectBuffer
- (native::Buffer)computeBinding
{
    // The allocation (including its heap lease or import owner) never changes.
    // Share its borrowed slice, not the per-dispatch range or cache state.
    auto& state = *gDirectDeviceState;
    if (state.statsEnabled)
        state.bindingRequests.fetch_add(1, std::memory_order_relaxed);
    std::call_once(_computeOnce, [&] {
        if (auto heap = self.heap) {
            _computeBacking = directHeapView(heap, backing);
            if (state.statsEnabled)
                state.heapViews.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        _computeBacking = render::unwrap(backing.get()).compute_binding(*state.backend->compute);
        if (state.statsEnabled)
            state.bindingCreations.fetch_add(1, std::memory_order_relaxed);
    });
    return _computeBacking;
}
- (IOSurfaceRef)iosurface { return nullptr; }
- (void*)contents
{
    return self.storageMode == MTLStorageModePrivate ? nullptr :
           piano_render_buffer_contents(backing.get());
}
- (NSUInteger)allocatedSize { return self.length; }
- (uint64_t)gpuAddress { return render::unwrap(backing.get()).gpu_address(); }
- (render::BufferView)viewAt:(NSUInteger)offset length:(NSUInteger)length
{
    if (offset >= self.length || length > self.length - offset)
        throw std::out_of_range("Direct buffer view exceeds its Metal resource");
    return {render::unwrap(backing.get()), offset, length ? length : self.length - offset};
}
- (void)didModifyRange:(NSRange)range { (void)range; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)pitch
{
    char context[192];
    char base[140];
    formatDirectTextureDetail(base, sizeof(base), "buffer_newTexture", desc);
    std::snprintf(context, sizeof(context), "%s offset=%lu pitch=%lu",
                  base, (unsigned long)offset, (unsigned long)pitch);
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain,
                                     piano::direct::FailureReason::creation_texture_refused, context, [&] {
        if (!pitch || offset >= self.length)
            throw std::invalid_argument("invalid Direct linear texture offset or pitch");
        return metalTexture(self.device, desc, self, offset, u32(pitch), nullptr, 0);
    });
}
@end

@implementation NAMDirectTexture
- (IOSurfaceRef)_aneIOSurface { return _iosurface; }
- (BOOL)isAliasable { return _buffer ? _buffer.isAliasable : [super isAliasable]; }
- (void)dealloc { if (_iosurface) CFRelease(_iosurface); }
- (MTLTextureType)textureType { return _descriptor.textureType; }
- (MTLPixelFormat)pixelFormat { return _descriptor.pixelFormat; }
- (NSUInteger)width { return _descriptor.width; }
- (NSUInteger)height { return _descriptor.height; }
- (NSUInteger)depth { return _descriptor.depth; }
- (NSUInteger)sampleCount { return _descriptor.sampleCount; }
- (NSUInteger)arrayLength { return _descriptor.arrayLength; }
- (NSUInteger)mipmapLevelCount { return _descriptor.mipmapLevelCount; }
- (MTLTextureUsage)usage { return _descriptor.usage; }
- (NSUInteger)allocatedSize { return backing ? layout->size_bytes() : 0; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isShareable { return _iosurface != nullptr; }
- (id<MTLResource>)rootResource { return _buffer; }
- (id<MTLTexture>)parentTexture { return nil; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (NSUInteger)bufferOffset { return layout->mips().front().offset; }
- (NSUInteger)bufferBytesPerRow { return layout->mips().front().row_pitch; }
- (piano_render_surface)renderSurface:(NSUInteger)level slice:(NSUInteger)slice
{
    if (level >= layout->mips().size() || slice >= layout->spec().layers)
        throw std::out_of_range("Direct texture subresource");
    const auto& mip = layout->mips()[level];
    const auto stride = layout->layer_stride(u32(level));
    return {{backing.get(), backing ? mip.offset + stride * slice : 0, 0}, stride,
            mip.row_pitch, mip.mode != tex::LayoutMode::linear, {}, 0, 0};
}
- (native::Texture2D)computeTexture:(native::Engine&)engine
{
    const auto format = directFormat(self.pixelFormat);
    if (!format.compute || !backing || self.sampleCount != 1 || self.arrayLength != 1 || self.mipmapLevelCount != 1)
        throw std::invalid_argument("unsupported Direct compute image");
    const auto bo = render::unwrap(backing.get());
    const auto descriptors = tex::pack_texture(*layout, {}, {bo.gpu_address(), bo.size()});
    NativeAdrenoDirectImage image{bo.gpu_address(), bo.size(), u32(self.width), u32(self.height),
                                  u32(self.bufferBytesPerRow), u32(self.pixelFormat),
                                  bool(self.usage == MTLTextureUsageUnknown || self.usage & MTLTextureUsageShaderWrite)};
    std::copy(descriptors.sampled.begin(), descriptors.sampled.end(), image.sampled);
    std::copy(descriptors.storage.begin(), descriptors.storage.end(), image.storage);
    return engine.borrow_texture_2d(*format.compute, image, bo.compute_binding(engine, !image.writable));
}
- (void)transferRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(void*)bytes
               rowPitch:(NSUInteger)pitch upload:(bool)upload
{
    if (!bytes || !backing || self.storageMode == MTLStorageModePrivate || region.origin.z || region.size.depth != 1)
        throw std::invalid_argument("Direct CPU texture I/O requires shared 2D storage");
    const auto surface = [self renderSurface:level slice:slice];
    const auto& mip = layout->mips()[level];
    const auto pixel = directFormat(self.pixelFormat).bytes;
    const auto row = region.size.width * pixel;
    if (surface.tiled || region.origin.x > mip.width || region.size.width > mip.width - region.origin.x ||
        region.origin.y > mip.height || region.size.height > mip.height - region.origin.y || pitch < row ||
        (region.size.height && pitch && region.size.height - 1 > (SIZE_MAX - row) / pitch))
        throw std::out_of_range("Direct CPU texture region is out of bounds");
    auto* gpu = static_cast<std::byte*>(piano_render_buffer_contents(backing.get())) + surface.memory.offset +
                region.origin.y * surface.row_pitch + region.origin.x * pixel;
    auto* cpu = static_cast<std::byte*>(bytes);
    for (NSUInteger y = 0; y < region.size.height; ++y) {
        if (upload) std::memcpy(gpu + y * surface.row_pitch, cpu + y * pitch, row);
        else std::memcpy(cpu + y * pitch, gpu + y * surface.row_pitch, row);
    }
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void*)bytes
          bytesPerRow:(NSUInteger)pitch bytesPerImage:(NSUInteger)image
{
    (void)image;
    try { [self transferRegion:region level:level slice:slice bytes:const_cast<void*>(bytes) rowPitch:pitch upload:true]; }
    catch (const std::exception& e) { fprintf(stderr, "native-metal direct: %s\n", e.what()); }
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void*)bytes bytesPerRow:(NSUInteger)pitch
{
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:pitch bytesPerImage:0];
}
- (void)getBytes:(void*)bytes bytesPerRow:(NSUInteger)pitch bytesPerImage:(NSUInteger)image fromRegion:(MTLRegion)region
      mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
    (void)image;
    try { [self transferRegion:region level:level slice:slice bytes:bytes rowPitch:pitch upload:false]; }
    catch (const std::exception& e) { fprintf(stderr, "native-metal direct: %s\n", e.what()); }
}
- (void)getBytes:(void*)bytes bytesPerRow:(NSUInteger)pitch fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
    [self getBytes:bytes bytesPerRow:pitch bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
@end

@interface NAMDirectFunction : NAMDirectObject <MTLFunction>
@property(nonatomic,strong) NSString* name;
@property(nonatomic,copy) NSString* entryName;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic,strong) NSData* libraryBytes;
@property(nonatomic,strong) NSArray* constants;
@property(nonatomic,strong) NSData* stitchedBitcode;
@end
static NSData* directFunctionBitcode(NAMDirectFunction* function);

@implementation NAMDirectFunction
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSDictionary*)functionConstantsDictionary { return @{}; }
- (dispatch_data_t)bitcodeData
{
    NSData* bytes = nil;
    @synchronized(self) {
        if (!self.stitchedBitcode)
            self.stitchedBitcode = directFunctionBitcode(self);
        bytes = self.stitchedBitcode;
    }
    return bytes.length ? dispatch_data_create(bytes.bytes, bytes.length, nullptr, ^{ (void)bytes; }) : nil;
}
@end

@interface MTLFunctionConstantValues (NAMDirectConstantAccess)
- (NSArray*)newIndexedConstantArray;
- (NSArray*)newNamedConstantArray;
@end

@protocol NAMDirectConstantValue
- (NSUInteger)dataType;
- (void*)data;
- (NSUInteger)index;
- (NSString*)name;
@end

static bool returnType(id object, SEL selector, const char* expected)
{
    auto* signature = [(NSObject*)object methodSignatureForSelector:selector];
    return signature && signature.numberOfArguments == 2 && !std::strcmp(signature.methodReturnType, expected);
}

static size_t constantSize(NSUInteger type)
{
    constexpr std::pair<unsigned, unsigned> types[] = {{3,4}, {16,2}, {29,4}, {33,4}, {37,2}, {41,2},
                                                      {45,1}, {49,1}, {53,1}, {81,8}, {85,8}, {121,2}};
    for (const auto [first, bytes] : types)
        if (type >= first && type - first < 4)
            return (type - first + 1) * bytes;
    return 0;
}

static NSArray* copyConstants(MTLFunctionConstantValues* values)
{
    if (!values)
        return @[];
    auto* snapshot = (MTLFunctionConstantValues*)[values copy];
    if (!returnType(snapshot, @selector(newIndexedConstantArray), @encode(id)) ||
        !returnType(snapshot, @selector(newNamedConstantArray), @encode(id)))
        throw std::invalid_argument("unavailable Metal function constant accessors");
    NSArray* indexed = [snapshot newIndexedConstantArray];
    NSArray* named = [snapshot newNamedConstantArray];
    auto* constants = [NSMutableArray arrayWithCapacity:indexed.count + named.count];
    for (NSArray* group in @[indexed ?: @[], named ?: @[]]) {
        for (id<NAMDirectConstantValue> value in group) {
            const bool byName = group == named;
            if (!returnType(value, @selector(dataType), @encode(NSUInteger)) ||
                !returnType(value, @selector(data), @encode(void*)) ||
                !returnType(value, byName ? @selector(name) : @selector(index), byName ? @encode(id) : @encode(NSUInteger)))
                throw std::invalid_argument("unsupported Metal function constant value ABI");
            const auto bytes = constantSize(value.dataType);
            if (!bytes || !value.data)
                throw std::invalid_argument("unsupported Metal function constant data type");
            id key = byName ? (id)value.name : @(value.index);
            if (!key)
                throw std::invalid_argument("missing Metal function constant name");
            [constants addObject:@[key, @(value.dataType), [NSData dataWithBytes:value.data length:bytes]]];
        }
    }
    return constants;
}

static std::vector<piano_render_constant> renderConstants(NAMDirectFunction* function)
{
    std::vector<piano_render_constant> constants;
    for (NSArray* item in function.constants) {
        id key = item[0];
        NSData* bytes = item[2];
        const bool named = [key isKindOfClass:NSString.class];
        constants.push_back({named ? 0 : u32([key unsignedIntegerValue]), [item[1] unsignedIntValue],
                             bytes.bytes, bytes.length, named ? [(NSString*)key UTF8String] : nullptr});
    }
    return constants;
}

static std::vector<native::FunctionConstant> computeConstants(NAMDirectFunction* function)
{
    std::vector<native::FunctionConstant> constants;
    for (const auto& constant : renderConstants(function))
        constants.push_back({constant.index, constant.metal_data_type,
            {static_cast<const std::byte*>(constant.bytes), constant.length}, constant.name ?: ""});
    return constants;
}

@interface NAMDirectLibrary : NAMDirectObject <MTLLibrary>
@property(nonatomic,strong) NSData* bytes;
@property(nonatomic,strong) NSDictionary<NSString*,NSNumber*>* entries;
@end
@implementation NAMDirectLibrary
- (NSArray<NSString*>*)functionNames { return _entries.allKeys; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (id<MTLFunction>)newFunctionWithName:(NSString*)name
{
    NSNumber* entry = name ? _entries[name] : nil;
    if (!entry)
        return nil;
    auto* fn = [NAMDirectFunction new];
    fn.name = name;
    fn.device = self.device;
    fn.functionType = MTLFunctionType(entry.unsignedIntValue);
    fn.libraryBytes = _bytes;
    return fn;
}
- (id<MTLFunction>)newFunctionWithName:(NSString*)name constantValues:(MTLFunctionConstantValues*)values error:(NSError**)error
{
    char context[128];
    std::snprintf(context, sizeof(context), "op=newFunctionWithConstants entry=%.80s",
                  name ? name.UTF8String : "null");
    return makeMetal<id<MTLFunction>>(error, MTLLibraryErrorDomain,
                                      piano::direct::FailureReason::dispatch_variant_failed, context, [&] {
        auto* function = (NAMDirectFunction*)[self newFunctionWithName:name];
        if (!function)
            throw std::invalid_argument("Metal function was not found");
        function.constants = copyConstants(values);
        return function;
    });
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor*)descriptor error:(NSError**)error
{
    auto* function = (NAMDirectFunction*)[self newFunctionWithName:descriptor.name
                                                  constantValues:descriptor.constantValues error:error];
    if (function && descriptor.specializedName.length) {
        function.entryName = function.name;
        function.name = [descriptor.specializedName copy];
    }
    return function;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor*)descriptor
                completionHandler:(void (^)(id<MTLFunction>, NSError*))handler
{
    if (!handler)
        return;
    auto* snapshot = (MTLFunctionDescriptor*)[descriptor copy];
    dispatch_async(gDirectDeviceState->callbacks, ^{
        NSError* error = nil;
        id<MTLFunction> function = [self newFunctionWithDescriptor:snapshot error:&error];
        handler(function, error);
    });
}
@end

// System metallibs (QuartzCore's default.metallib, 188 MB on macOS 27) are universal files: a big-endian fat header
// (0xcafebabe) over one AIR slice (CPU type 0x01000017, an MTLB library) and one precompiled slice per Apple GPU
// (0x01000013, Mach-O). The AIR slice is the library; anything else is not ours to read. Returns the input when it is
// not a fat file, nil when it is one without an AIR slice or with a header that does not fit the data.
static NSData* airSliceOfMetallib(NSData* bytes)
{
    constexpr uint32_t fatMagic = 0xcafebabe, airCpuType = 0x01000017;
    const auto* base = static_cast<const uint8_t*>(bytes.bytes);
    const size_t length = bytes.length;
    auto be32 = [&](size_t at) {
        return uint32_t(base[at]) << 24 | uint32_t(base[at + 1]) << 16 | uint32_t(base[at + 2]) << 8 | uint32_t(base[at + 3]);
    };
    if (length < 8 || be32(0) != fatMagic)
        return bytes;
    const uint32_t slices = be32(4);
    if (slices == 0 || slices > (length - 8) / 20)
        return nil;
    for (uint32_t i = 0; i < slices; ++i) {
        const size_t entry = 8 + size_t(i) * 20;
        const uint32_t offset = be32(entry + 8), size = be32(entry + 12);
        if (be32(entry) != airCpuType)
            continue;
        if (size < 4 || offset > length || size > length - offset || memcmp(base + offset, "MTLB", 4) != 0)
            return nil;
        return [bytes subdataWithRange:NSMakeRange(offset, size)];
    }
    return nil;
}

static id<MTLLibrary> metalLibrary(id<MTLDevice> device, NSData* bytes, NSError** error)
{
    if (bytes && !(bytes = airSliceOfMetallib(bytes))) {
        if (error) *error = directError(@"Metal library is a universal file without an AIR slice", MTLLibraryErrorDomain);
        return nil;
    }
    auto* entries = [NSMutableDictionary<NSString*,NSNumber*> dictionary];
    if (!piano_air_functions(bytes.bytes, bytes.length, (__bridge void*)entries,
            [](void* context, const void* ptr, size_t length, uint32_t kind) {
                auto* entries = (__bridge NSMutableDictionary*)context;
                auto* name = [[NSString alloc] initWithBytes:ptr length:length encoding:NSUTF8StringEncoding];
                if (name)
                    entries[name] = @(kind);
            })) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_no_air_source,
                                      "op=newLibrary cause=invalid_metallib");
        if (error) *error = directError(@"Invalid Metal library", MTLLibraryErrorDomain);
        return nil;
    }
    auto* library = [NAMDirectLibrary new];
    library.device = device;
    library.bytes = bytes;
    library.entries = entries;
    if (error) *error = nil;
    return library;
}
