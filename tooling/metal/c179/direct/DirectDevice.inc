/* SPDX-License-Identifier: MIT */

@implementation NAMDirectCommandBuffer (Encoders)
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder
{
    if (!directRayTracing() || ![self beginEncoder])
        return nil;
    auto* encoder = [NAMDirectAccelerationEncoder new];
    encoder.device = self.device;
    encoder.commandBuffer = self;
    return encoder;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor*)descriptor
{
    (void)descriptor;
    return [self accelerationStructureCommandEncoder];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
    return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
    if (![self beginEncoder])
        return nil;
    auto* encoder = [NAMDirectComputeEncoder new];
    encoder.device = self.device;
    encoder.commandBuffer = self;
    encoder.dispatchType = type;
    return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor*)descriptor
{
    return [self computeCommandEncoderWithDispatchType:descriptor.dispatchType];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
    if (![self beginEncoder])
        return nil;
    auto* encoder = [NAMDirectBlitEncoder new];
    encoder.device = self.device;
    encoder.commandBuffer = self;
    return encoder;
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor*)descriptor
{
    if (![self beginEncoder])
        return nil;
    try {
        auto* encoder = [NAMDirectRenderEncoder new];
        encoder->pass = makeRenderPass(self.device, descriptor);
        encoder.device = self.device;
        encoder.commandBuffer = self;
        return encoder;
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
        [self endEncoder:nil];
        return nil;
    }
}
@end

static constexpr NSUInteger heapBufferAlignment = 256;
static constexpr NSUInteger heapTextureAlignment = 4096;

static NSUInteger heapAlign(NSUInteger size, NSUInteger alignment)
{
    if (size > NSUIntegerMax - (alignment - 1))
        throw std::out_of_range("Direct heap alignment overflows");
    return (size + alignment - 1) & ~(alignment - 1);
}

// Placement ranges can overlap deliberately. Walk their union when measuring
// holes, and use the same ordered ranges to place automatic allocations.
struct DirectHeapRanges {
    using Ranges = std::multimap<NSUInteger, NSUInteger>;
    std::mutex mutex;
    Ranges ranges;
    NSUInteger used = 0;

    template<typename Visit>
    void visitFree(NSUInteger size, NSUInteger alignment, Visit visit) const
    {
        NSUInteger end = 0;
        for (const auto& [start, length] : ranges) {
            const auto padding = (NSUInteger(0) - end) & (alignment - 1);
            if (start > end && padding < start - end && visit(end + padding, start - end - padding))
                return;
            end = std::max(end, start + length);
        }
        const auto padding = (NSUInteger(0) - end) & (alignment - 1);
        if (padding < size - end)
            visit(end + padding, size - end - padding);
    }
};

struct DirectHeapLease {
    std::shared_ptr<DirectHeapRanges> owner;
    std::optional<DirectHeapRanges::Ranges::iterator> entry;
    ~DirectHeapLease() { release(); }
    void release()
    {
        if (!owner)
            return;
        std::lock_guard lock(owner->mutex);
        if (entry) {
            owner->used -= (*entry)->second;
            owner->ranges.erase(*entry);
            entry.reset();
        }
    }
};

@interface NAMDirectHeap : NAMDirectObject <MTLHeap> {
@public
    BufferHandle backing;
    std::shared_ptr<DirectHeapRanges> ranges;
    std::once_flag computeOnce;
    native::Buffer computeRoot;
}
@property(nonatomic,strong) MTLHeapDescriptor* descriptor;
@end

static native::Buffer directHeapView(id<MTLHeap> heap, const BufferHandle& view)
{
    auto* h = (NAMDirectHeap*)heap;
    auto& state = *gDirectDeviceState;
    std::call_once(h->computeOnce, [&] {
        h->computeRoot = render::unwrap(h->backing.get()).compute_binding(*state.backend->compute);
        if (state.statsEnabled) {
            ++state.bindingCreations;
            ++state.heapBindings;
        }
    });
    const auto& range = render::unwrap(view.get());
    // Automatic heaps do not expose heapOffset. Use the actual placement
    // and keep this render view (including its lease) until retirement.
    return h->computeRoot.borrowed_view(range.gpu_address() - h->computeRoot.gpu_address(), range.size(), view);
}

static native::Buffer directResidentHeap(id<MTLHeap> heap)
{
    if (![heap isKindOfClass:NAMDirectHeap.class])
        throw std::invalid_argument("foreign Direct argument heap");
    return directHeapView(heap, ((NAMDirectHeap*)heap)->backing);
}

@implementation NAMDirectHeap
- (NSUInteger)size { return _descriptor.size; }
- (MTLHeapType)type { return _descriptor.type; }
- (MTLStorageMode)storageMode { return _descriptor.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _descriptor.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _descriptor.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _descriptor.resourceOptions; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (NSUInteger)usedSize { std::lock_guard lock(ranges->mutex); return ranges->used; }
- (NSUInteger)currentAllocatedSize { return render::unwrap(backing.get()).size(); }
- (NSUInteger)allocatedSize { return self.currentAllocatedSize; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
    if (alignment && !std::has_single_bit(alignment))
        return 0;
    std::lock_guard lock(ranges->mutex);
    NSUInteger available = 0;
    ranges->visitFree(self.size, std::max(NSUInteger(1), alignment), [&](NSUInteger, NSUInteger bytes) {
        available = std::max(available, bytes);
        return false;
    });
    return available;
}
- (BOOL)matchesOptions:(MTLResourceOptions)options
{
    const auto modes = (0xfu << MTLResourceStorageModeShift) |
        (self.storageMode == MTLStorageModePrivate ? 0 : (0xfu << MTLResourceCPUCacheModeShift));
    return (options & modes) == (self.resourceOptions & modes);
}
- (BufferHandle)suballocate:(MTLSizeAndAlign)allocation placement:(std::optional<NSUInteger>)placement
                resource:(NAMDirectResource*)resource
{
    if (!allocation.size || bool(placement) != (self.type == MTLHeapTypePlacement))
        return {};
    auto lease = std::make_shared<DirectHeapLease>();
    const auto extent = self.size;
    {
        std::lock_guard lock(ranges->mutex);
        if (!placement) {
            ranges->visitFree(extent, allocation.align, [&](NSUInteger start, NSUInteger bytes) {
                if (bytes < allocation.size)
                    return false;
                placement = start;
                return true;
            });
        }
        if (!placement || *placement % allocation.align || *placement > extent ||
            allocation.size > extent - *placement || allocation.size > NSUIntegerMax - ranges->used)
            return {};
        lease->entry = ranges->ranges.emplace(*placement, allocation.size);
        ranges->used += allocation.size;
        lease->owner = ranges;
    }
    if (self.type == MTLHeapTypePlacement)
        resource.heapOffset = *placement;
    else
        resource.releaseHeapReservation = ^{ lease->release(); };
    auto buffer = render::unwrap(backing.get()).suballocate(*placement, allocation.size, std::move(lease));
    return {render::wrap(std::move(buffer)), piano_render_buffer_destroy};
}
- (id<MTLBuffer>)bufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
                      placement:(std::optional<NSUInteger>)placement
{
    const uint64_t storage = (options >> MTLResourceStorageModeShift) & 0xf;
    char context[160];
    std::snprintf(context, sizeof(context), "op=heap_newBuffer storage=%s size=%lu",
                  piano::direct::storage_mode_name(storage), (unsigned long)length);
    return makeMetal<id<MTLBuffer>>(nullptr, MTLCommandBufferErrorDomain,
                                    piano::direct::FailureReason::creation_buffer_refused, context, [&]() -> id<MTLBuffer> {
        if (![self matchesOptions:options]) {
            char detail[224];
            std::snprintf(detail, sizeof(detail), "%s cause=options_mismatch", context);
            piano::direct::record_failure(piano::direct::FailureReason::creation_buffer_refused, detail);
            return nil;
        }
        const auto allocation = [self.device heapBufferSizeAndAlignWithLength:length options:options];
        auto* buffer = [NAMDirectBuffer new];
        buffer->backing = [self suballocate:allocation placement:placement resource:buffer];
        if (!buffer->backing) {
            char detail[224];
            std::snprintf(detail, sizeof(detail), "%s cause=suballocate_failed", context);
            piano::direct::record_failure(piano::direct::FailureReason::creation_buffer_refused, detail);
            return nil;
        }
        buffer.device = self.device;
        buffer.resourceOptions = options;
        buffer.heap = self;
        buffer.length = length;
        return buffer;
    });
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    return [self bufferWithLength:length options:options placement:std::nullopt];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
    return [self bufferWithLength:length options:options placement:offset];
}
- (id<MTLTexture>)textureWithDescriptor:(MTLTextureDescriptor*)desc placement:(std::optional<NSUInteger>)placement
{
    char context[192];
    formatDirectTextureDetail(context, sizeof(context), "heap_newTexture", desc);
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain,
                                     piano::direct::FailureReason::creation_texture_refused, context, [&]() -> id<MTLTexture> {
        if (!desc || bool(placement) != (self.type == MTLHeapTypePlacement)) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "%s cause=placement_or_null_desc", context);
            piano::direct::record_failure(piano::direct::FailureReason::creation_texture_refused, detail);
            return nil;
        }
        const bool memoryless = desc.storageMode == MTLStorageModeMemoryless;
        if (memoryless ? bool(placement) : ![self matchesOptions:desc.resourceOptions]) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "%s cause=options_mismatch", context);
            piano::direct::record_failure(piano::direct::FailureReason::creation_texture_refused, detail);
            return nil;
        }
        auto layout = directTextureLayout(desc);
        auto* texture = [NAMDirectTexture new];
        if (!memoryless) {
            const MTLSizeAndAlign allocation{heapAlign(layout.size_bytes(), heapTextureAlignment), heapTextureAlignment};
            texture->backing = [self suballocate:allocation placement:placement resource:texture];
            if (!texture->backing) {
                char detail[256];
                std::snprintf(detail, sizeof(detail), "%s cause=suballocate_failed", context);
                piano::direct::record_failure(piano::direct::FailureReason::creation_texture_refused, detail);
                return nil;
            }
        }
        texture.heap = self;
        texture.device = self.device;
        texture.descriptor = [desc copy];
        texture.resourceOptions = desc.resourceOptions;
        texture->layout = std::move(layout);
        return texture;
    });
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc
{
    return [self textureWithDescriptor:desc placement:std::nullopt];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc offset:(NSUInteger)offset
{
    return [self textureWithDescriptor:desc placement:offset];
}
@end

static bool unsupportedPipelineOptions(MTLPipelineOption options, bool reflection)
{
    return (options & MTLPipelineOptionFailOnBinaryArchiveMiss) ||
           (reflection && (options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)));
}

static void reportAllocationFailure(const char* resource, NSUInteger bytes, NSUInteger options, NSError* error)
{
    if (error && gDirectDeviceState->statsEnabled)
        fprintf(stderr, "native-metal direct: %s allocation %lu bytes (options 0x%lx): %s\n",
                resource, (unsigned long)bytes, (unsigned long)options, error.localizedDescription.UTF8String);
}

@implementation NAMDirectDeviceMethods
- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
    // The singleton owns the accelerator. Do not initialize _MTLDevice's private fields.
    (void)port;
    return self;
}
- (uint64_t)registryID { return gDirectDeviceState->registryID; }
- (uint64_t)globalTraceObjectID { return gDirectDeviceState->traceID; }
- (io_service_t)acceleratorPort { return gDirectDeviceState->port; }
- (BOOL)shouldMaximizeConcurrentCompilation { return gDirectDeviceState->maximizeCompilation.load(); }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)value { gDirectDeviceState->maximizeCompilation.store(value); }
- (void)initLimits {}
- (const void*)limits
{
    // _MTLDevice's accelerator initializer is bypassed for this device.
    static const auto words = [] {
        std::array<uint32_t, 1024> result{};
        result[0x84 / 4] = 16384;
        result[0x88 / 4] = 16384;
        return result;
    }();
    return words.data();
}
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (void)initFeatureQueries {}
- (void)initGPUFamilySupport {}
- (void)initWorkarounds {}
- (void)initLogBufferResidencySet {}
- (BOOL)_registerInterestNotification { return YES; }
- (id)_deviceWrapper
{
    return gDirectDeviceState->deviceWrapper ?: self;
}
- (void)_setDeviceWrapper:(id)wrapper { gDirectDeviceState->deviceWrapper = wrapper; }
- (void)_setAcceleratorService:(id)service
{
    @synchronized(self) {
        gDirectDeviceState->acceleratorService = service;
    }
}
- (NSString*)label
{
    @synchronized(self) { return gDirectDeviceState->label; }
}
- (void)setLabel:(NSString*)label
{
    @synchronized(self) { gDirectDeviceState->label = [label copy]; }
}
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    // The donor's lexical superclass is NSObject, independent of the runtime base.
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}

- (NSString*)name
{
    // Cycles 5.3 admits Apple-named unified-memory devices.
    const char* process = getprogname();
    return process && strcmp(process, "Blender") == 0 ? @"Apple M4 (Piano A830 Direct)" : @"Piano A830 Direct";
}
- (id<MTLDevice>)device { return self; }
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return YES; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
// XR10 can be sampled from client surfaces. Keep SDR presentation on the existing formats.
- (BOOL)supportsExtendedXR10Formats { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return NO; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)supportsRaytracing { return directRayTracing(); }
- (BOOL)supportsRaytracingFromRender { return NO; }
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor*)descriptor
{
    if (directRayTracing()) {
        try {
            const auto sizes = directASSizes(describeDirectBuild(descriptor));
            return {sizes.acceleration_structure_bytes, sizes.build_scratch_bytes, 0};
        } catch (const std::exception& error) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "op=accelStructSizes detail=%.210s", error.what());
            piano::direct::record_failure(piano::direct::FailureReason::creation_accel_struct_refused, detail);
        }
    }
    return {};
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
    if (!directRayTracing() || !size) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "op=newAccelStruct size=%lu cause=%s",
                      (unsigned long)size, !directRayTracing() ? "rt_disabled" : "zero_size");
        piano::direct::record_failure(piano::direct::FailureReason::creation_accel_struct_refused, detail);
        return nil;
    }
    char context[128];
    std::snprintf(context, sizeof(context), "op=newAccelStruct size=%lu", (unsigned long)size);
    return makeMetal<id<MTLAccelerationStructure>>(nullptr, MTLCommandBufferErrorDomain,
                                                   piano::direct::FailureReason::creation_accel_struct_refused, context, [&] {
        auto* result = [NAMDirectAccelerationStructure new];
        result.device = self;
        result.size = size;
        result.resourceOptions = MTLResourceStorageModePrivate;
        result.placement = allocateDirectAS(size);
        if (!result.placement)
            throw std::out_of_range("Direct acceleration structure size overflows");
        return result;
    });
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor*)descriptor
{
    if (!directRayTracing()) {
        piano::direct::record_failure(piano::direct::FailureReason::creation_accel_struct_refused,
                                      "op=newAccelStructWithDescriptor cause=rt_disabled");
        return nil;
    }
    NSUInteger size = 0;
    try {
        size = directASSizes(describeDirectBuild(descriptor)).acceleration_structure_bytes;
    } catch (const std::exception& error) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "op=newAccelStructWithDescriptor detail=%.190s", error.what());
        piano::direct::record_failure(piano::direct::FailureReason::creation_accel_struct_refused, detail);
        return nil;
    }
    return [self newAccelerationStructureWithSize:size];
}
- (BOOL)supportsFunctionPointers { return YES; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
{
    return directHandle(self, nil, 0, function);
}
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor*>*)arguments
{
    return directDescriptorEncoder(self, arguments);
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding
{
    if (![binding isKindOfClass:NAMDirectArgument.class] || binding.type != MTLBindingTypeBuffer)
        return nil;
    return [((NAMDirectArgument*)binding)->sourceFunction newArgumentEncoderWithBufferIndex:binding.index];
}
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTierNone; }
- (NSUInteger)maximumConcurrentCompilationTaskCount { return 1; } // Source compiler requests are serialized.
- (NSUInteger)maxThreadExecutionWidth { return 32; }
- (NSUInteger)maxTotalThreadExecutionWidth { return 32; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
// Limits and features Core Animation's Metal context (and other frameworks) read to pick a render path; the
// CADesktopHost census lists them. Inherited from _MTLDevice, whose feature tables this device never fills, they read
// 0: no colour attachments, no fragment textures, zero alignments. Each answer is what the Direct path executes.
- (NSUInteger)maxColorAttachments { return 8; }
- (NSUInteger)maxFragmentTextures { return 16; }          // DirectRenderEngine.hpp: 16 texture slots per stage
- (NSUInteger)maxFragmentSamplers { return 16; }          // and 16 sampler slots
- (NSUInteger)maxVertexTextures { return 16; }
- (NSUInteger)maxVertexSamplers { return 16; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 64; }   // Gen8 uniform buffer offsets, as Turnip reports them
// One alignment for a linear texture of any format, from a buffer or an IOSurface: the largest
// minimumLinearTextureAlignmentForPixelFormat: answer (16 texels of RGBA32Float), a multiple of every other.
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 256; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 256; }
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 256; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 256; }
// Apple-GPU tile memory, framebuffer fetch and raster order groups are not part of the Direct render path.
- (BOOL)isFramebufferReadSupported { return NO; }
- (BOOL)supportsTileShaders { return NO; }
- (BOOL)supportsRasterOrderGroups { return NO; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
// Memoryless textures get no storage and no pass keeps an attachment in GMEM only; no 12-bit YCbCr formats; no
// client-storage texture without a buffer; no lossy framebuffer compression.
- (BOOL)supportsMemorylessRenderTargets { return NO; }
- (BOOL)supportsYCBCRFormats12 { return NO; }
- (BOOL)supportsYCBCRPackedFormats12 { return NO; }
- (BOOL)supportsBufferlessClientStorageTexture { return NO; }
- (BOOL)supportsLossyCompression { return NO; }
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
    return family == MTLGPUFamilyCommon1 || family == MTLGPUFamilyApple6 ||
           family == MTLGPUFamilyApple7 || family == MTLGPUFamilyMetal3;
}
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }
- (NSUInteger)maxThreadgroupMemoryLength { return gDirectDeviceState->backend->compute->max_threadgroup_memory_length(); }
- (NSUInteger)maxComputeThreadgroupMemory { return self.maxThreadgroupMemoryLength; }
- (NSUInteger)gpuCoreCount { return 8; }
- (NSUInteger)maxBufferLength
{
    return render::unwrap(gDirectDeviceState->backend->render).max_buffer_length();
}
- (uint64_t)recommendedMaxWorkingSetSize
{
    // Metal resources use the lower aperture. Keep a share of unified RAM for other clients.
    static const uint64_t bytes = [self] {
        NativeAdrenoAbiDeviceInfo info{};
        native::IovaWindow upper{};
        uint64_t aperture = self.maxBufferLength;
        if (gDirectDeviceState->backend->transport->query(NativeAdrenoMethodGetDeviceInfo, info) == kIOReturnSuccess &&
            native_adreno_direct_partition(info.va_start, info.va_size, 4096, &upper.base, &upper.bytes))
            aperture = upper.base - info.va_start;
        return std::min<uint64_t>(aperture, NSProcessInfo.processInfo.physicalMemory / 3 * 2);
    }();
    return bytes;
}
// A linear (buffer-backed or IOSurface) texture's offset is 64-byte aligned and its rows 64 bytes or 16 texels,
// whichever is more (the 16x4 GMEM store granule; DirectTextureDescriptors.cpp), except sampled XR planes. Before,
// every format answered 64, and a caller following it got no 8- or 16-byte-texel texture.
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format
{
    if (format == MTLPixelFormatBGR10_XR || format == MTLPixelFormatBGRA10_XR)
        return 64;
    try {
        return std::max<NSUInteger>(64, 16 * NSUInteger(directFormat(format).bytes));
    } catch (const std::exception&) {
        return 64;   // a format Direct cannot create; the texture call itself reports it
    }
}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (id<MTLSharedEvent>)newSharedEvent
{
    auto* event = [NAMDirectSharedEvent new];
    event.device = self;
    return event;
}
- (id<MTLEvent>)newEvent { return [self newSharedEvent]; }
- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options
{
    (void)options;
    return [self newSharedEvent];
}
- (id<MTLCommandQueue>)newCommandQueue
{
    auto* queue = [NAMDirectQueue new];
    queue.device = self;
    return queue;
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
    return count ? [self newCommandQueue] : nil;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    (void)options;
    return length <= self.maxBufferLength ?
        MTLSizeAndAlign{heapAlign(std::max(NSUInteger(1), length), heapBufferAlignment), heapBufferAlignment} :
        MTLSizeAndAlign{};
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor*)descriptor
{
    try {
        if (descriptor.storageMode == MTLStorageModeMemoryless)
            return {};
        const auto layout = directTextureLayout(descriptor);
        return {heapAlign(layout.size_bytes(), heapTextureAlignment), heapTextureAlignment};
    } catch (const std::exception&) {
        return {};
    }
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor*)descriptor
{
    char context[192];
    if (descriptor) {
        std::snprintf(context, sizeof(context), "op=newHeap type=%s(%lu) storage=%s size=%lu",
                      piano::direct::heap_type_name(static_cast<uint64_t>(descriptor.type)),
                      (unsigned long)descriptor.type,
                      piano::direct::storage_mode_name(static_cast<uint64_t>(descriptor.storageMode)),
                      (unsigned long)descriptor.size);
    } else {
        std::snprintf(context, sizeof(context), "op=newHeap desc=null");
    }
    NSError* error = nil;
    auto heap = makeMetal<id<MTLHeap>>(&error, MTLCommandBufferErrorDomain,
                                       piano::direct::FailureReason::creation_heap_refused, context, [&] {
        if (!descriptor || (descriptor.type != MTLHeapTypeAutomatic && descriptor.type != MTLHeapTypePlacement) ||
            (descriptor.storageMode != MTLStorageModeShared && descriptor.storageMode != MTLStorageModePrivate) ||
            !descriptor.size || descriptor.size > self.maxBufferLength)
            throw std::invalid_argument("invalid Direct Metal heap descriptor");
        auto* heap = [NAMDirectHeap new];
        heap.device = self;
        heap.descriptor = [descriptor copy];
        heap.descriptor.size = heapAlign(descriptor.size, heapTextureAlignment);
        heap->ranges = std::make_shared<DirectHeapRanges>();
        heap->backing = allocateMetal(heap.size);
        return heap;
    });
    reportAllocationFailure("heap", descriptor.size, descriptor.resourceOptions, error);
    return heap;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    const uint64_t storage = (options >> MTLResourceStorageModeShift) & 0xf;
    char context[160];
    std::snprintf(context, sizeof(context), "op=newBuffer storage=%s size=%lu",
                  piano::direct::storage_mode_name(storage), (unsigned long)length);
    NSError* error = nil;
    auto buffer = makeMetal<id<MTLBuffer>>(&error, MTLCommandBufferErrorDomain,
                                           piano::direct::FailureReason::creation_buffer_refused, context, [&] {
        if (((options >> MTLResourceStorageModeShift) & 0xf) == MTLStorageModeMemoryless)
            throw std::invalid_argument("Metal buffers cannot be memoryless");
        auto* buffer = [NAMDirectBuffer new];
        buffer.device = self;
        buffer.resourceOptions = options;
        buffer.length = length;
        buffer->backing = allocateMetal(std::max(NSUInteger(1), length));
        return buffer;
    });
    reportAllocationFailure("buffer", length, options, error);
    return buffer;
}
- (id<MTLBuffer>)newBufferWithBytes:(const void*)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
    if (!bytes && length) {
        const uint64_t storage = (options >> MTLResourceStorageModeShift) & 0xf;
        char detail[160];
        std::snprintf(detail, sizeof(detail), "op=newBufferWithBytes storage=%s size=%lu cause=null_bytes",
                      piano::direct::storage_mode_name(storage), (unsigned long)length);
        piano::direct::record_failure(piano::direct::FailureReason::creation_buffer_refused, detail);
        return nil;
    }
    auto* buffer = (NAMDirectBuffer*)[self newBufferWithLength:length options:options];
    if (buffer && length)
        std::memcpy(piano_render_buffer_contents(buffer->backing.get()), bytes, length);
    return buffer;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void*)address length:(NSUInteger)length options:(MTLResourceOptions)options
                           deallocator:(void (^)(void*, NSUInteger))deallocator
{
    const uint64_t storage = (options >> MTLResourceStorageModeShift) & 0xf;
    char context[160];
    std::snprintf(context, sizeof(context), "op=newBufferNoCopy storage=%s size=%lu",
                  piano::direct::storage_mode_name(storage), (unsigned long)length);
    NSError* error = nil;
    auto buffer = makeMetal<id<MTLBuffer>>(&error, MTLCommandBufferErrorDomain,
                                           piano::direct::FailureReason::creation_buffer_refused, context, [&] {
        const auto pointer = reinterpret_cast<uintptr_t>(address);
        if (!pointer || !length || length > UINTPTR_MAX - pointer)
            throw std::invalid_argument("invalid Direct no-copy host range");
        auto* buffer = [NAMDirectBuffer new];
        buffer.device = self;
        buffer.resourceOptions = options;
        buffer.length = length;
        auto transferred = std::make_shared<bool>(false);
        void (^cleanup)(void*, NSUInteger) = [deallocator copy];
        auto owner = std::shared_ptr<const void>(address, [cleanup, length, transferred](const void* ptr) {
            if (*transferred && cleanup)
                cleanup(const_cast<void*>(ptr), length);
        });
        buffer->backing = importMetal(address, length, 0, std::move(owner));
        *transferred = true;
        return buffer;
    });
    reportAllocationFailure("no-copy buffer", length, options, error);
    return buffer;
}
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void*)address length:(NSUInteger)length
                                  descriptor:(MTLTextureDescriptor*)descriptor
                                 deallocator:(void (^)(void*, NSUInteger))deallocator
{
    char base[144];
    formatDirectTextureDetail(base, sizeof(base), "newTextureNoCopy", descriptor);
    char context[192];
    std::snprintf(context, sizeof(context), "%s size=%lu", base, (unsigned long)length);
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain,
                                     piano::direct::FailureReason::creation_texture_refused, context, [&] {
        if (!address || !length || length > UINTPTR_MAX - uintptr_t(address))
            throw std::invalid_argument("invalid Direct no-copy image range");
        // No explicit bytesPerRow in this selector. Use Direct's native
        // single-level linear pitch and validate the full footprint first.
        MTLTextureDescriptor* desc = [descriptor copy];
        desc.storageMode = MTLStorageModeShared;
        const auto pitch = directTextureLayout(desc).mips().front().row_pitch;
        if (directTextureLayout(desc, 0, pitch).size_bytes() > length)
            throw std::invalid_argument("Direct no-copy texture exceeds its byte range");
        auto* buffer = [NAMDirectBuffer new];
        buffer.device = self;
        buffer.resourceOptions = desc.resourceOptions;
        buffer.length = length;
        auto transferred = std::make_shared<bool>(false);
        void (^cleanup)(void*, NSUInteger) = [deallocator copy];
        auto owner = std::shared_ptr<const void>(address, [cleanup, length, transferred](const void* ptr) {
            if (*transferred && cleanup)
                cleanup(const_cast<void*>(ptr), length);
        });
        auto& engine = render::unwrap(gDirectDeviceState->backend->render);
        auto image = engine.import_linear_image({static_cast<std::byte*>(address), length}, std::move(owner));
        buffer->backing = BufferHandle(render::wrap(std::move(image)), piano_render_buffer_destroy);
        auto* texture = metalTexture(self, desc, buffer, 0, pitch, nullptr, 0);
        *transferred = true;
        if (gDirectDeviceState->statsEnabled)
            ++gDirectDeviceState->metalImports;
        return texture;
    });
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)descriptor
{
    char context[160];
    formatDirectTextureDetail(context, sizeof(context), "newTexture", descriptor);
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain,
                                     piano::direct::FailureReason::creation_texture_refused, context, [&] {
        return metalTexture(self, descriptor, nil, 0, 0, nullptr, 0);
    });
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
    char base[144];
    formatDirectTextureDetail(base, sizeof(base), "newTextureIOSurface", desc);
    char context[192];
    std::snprintf(context, sizeof(context), "%s plane=%lu", base, (unsigned long)plane);
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain,
                                     piano::direct::FailureReason::creation_texture_refused, context, [&] {
        if (!desc || !surface)
            throw std::invalid_argument("missing Direct IOSurface texture descriptor");
        const auto planes = IOSurfaceGetPlaneCount(surface);
        if (plane >= std::max(size_t(1), planes))
            throw std::out_of_range("Direct IOSurface plane does not exist");
        const auto allocation = IOSurfaceGetAllocSize(surface);
        auto* address = IOSurfaceGetBaseAddress(surface);
        auto* start = planes ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : address;
        const auto width = planes ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
        const auto height = planes ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
        const auto pitch = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
        const auto offset = uintptr_t(start) - uintptr_t(address);
        if (!address || !start || offset >= allocation || !pitch || desc.width > width || desc.height > height)
            throw std::invalid_argument("Direct IOSurface texture exceeds its plane");
        // Validate the physical row span without depending on a particular
        // fourcc. The same R/RG views serve both full and video range planes.
        const auto footprint = directTextureLayout(desc, offset, u32(pitch));
        if (footprint.size_bytes() > allocation ||
            (planes && footprint.size_bytes() - offset > uint64_t(pitch) * height))
            throw std::invalid_argument("Direct texture storage exceeds its IOSurface plane");
        auto* buffer = [NAMDirectBuffer new];
        buffer.device = self;
        buffer.length = allocation;
        {
            std::lock_guard lock(gDirectDeviceState->surfaceMutex);
            auto key = std::tuple{IOSurfaceGetID(surface), uintptr_t(address), allocation};
            auto& cached = gDirectDeviceState->surfaceImports[key];
            buffer->backing = cached.lock();
            if (!buffer->backing) {
                CFRetain(surface);
                IOSurfaceIncrementUseCount(surface);
                auto owner = std::shared_ptr<const void>(surface, [](const void* ptr) {
                    IOSurfaceDecrementUseCount((IOSurfaceRef)ptr);
                    CFRelease(ptr);
                });
                buffer->backing = importMetal(address, allocation, IOSurfaceGetID(surface), std::move(owner));
                cached = buffer->backing;
                std::erase_if(gDirectDeviceState->surfaceImports, [](const auto& entry) { return entry.second.expired(); });
            }
        }
        return metalTexture(self, desc, buffer, offset, u32(pitch), surface, plane);
    });
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor*)descriptor
{
    if (!descriptor)
        return nil;
    auto* sampler = [NAMDirectSampler new];
    sampler.device = self;
    sampler.label = descriptor.label;
    sampler.descriptor = [descriptor copy];
    return sampler;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor*)descriptor
{
    if (!descriptor || descriptor.frontFaceStencil || descriptor.backFaceStencil)
        return nil;
    auto* state = [NAMDirectDepthStencil new];
    state.device = self;
    state.label = descriptor.label;
    state.descriptor = [descriptor copy];
    return state;
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError**)error
{
    const void* bytes = nullptr;
    size_t length = 0;
    dispatch_data_t mapped = data ? dispatch_data_create_map(data, &bytes, &length) : nil;
    NSData* copy = mapped && length ? [NSData dataWithBytes:bytes length:length] : nil;
    return metalLibrary(self, copy, error);
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL*)url error:(NSError**)error
{
    NSData* bytes = [NSData dataWithContentsOfURL:url options:0 error:error];
    return bytes ? metalLibrary(self, bytes, error) : nil;
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString*)path error:(NSError**)error
{
    return [self newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle*)bundle error:(NSError**)error
{
    NSURL* url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) *error = directError(@"Default Metal library is missing", MTLLibraryErrorDomain);
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary { return [self newDefaultLibraryWithBundle:NSBundle.mainBundle error:nil]; }
- (id<MTLLibrary>)newLibraryWithDAG:(NSString*)dag functions:(NSArray<id<MTLFunction>>*)functions error:(NSError**)error
{
    NSString* failure = nil;
    NSData* library = compileDirectDAG(dag, functions, &failure);
    if (!library.length) {
        char classified[240];
        piano::direct::classify_variant_failure(
            failure ? failure.UTF8String : "Metal stitch compiler returned no library",
            classified, sizeof(classified));
        char detail[300];
        std::snprintf(detail, sizeof(detail), "op=newLibraryWithDAG %s", classified);
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed, detail);
        if (error) *error = directError(failure ?: @"Metal stitch compiler returned no library", MTLLibraryErrorDomain);
        return nil;
    }
    return metalLibrary(self, library, error);
}
- (void)newLibraryWithDAG:(NSString*)dag functions:(NSArray<id<MTLFunction>>*)functions
        completionHandler:(MTLNewLibraryCompletionHandler)handler
{
    NSString* text = [dag copy];
    NSArray<id<MTLFunction>>* inputs = [functions copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError* error = nil;
        id<MTLLibrary> library = [self newLibraryWithDAG:text functions:inputs error:&error];
        if (handler)
            handler(library, error);
    });
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor*)descriptor error:(NSError**)error
{
    NSString* dag = [self respondsToSelector:@selector(newDagStringWithGraphs:)] ?
        [self newDagStringWithGraphs:descriptor.functionGraphs] : nil;
    return [self newLibraryWithDAG:dag functions:descriptor.functions error:error];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options error:(NSError**)error
{
    if (!source || options.libraryType == MTLLibraryTypeDynamic) {
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed,
                                      "op=newLibraryWithSource class=compiler_error feature=dynamic_or_empty_source");
        if (error) *error = directError(@"Direct Metal requires source for an executable library", MTLLibraryErrorDomain);
        return nil;
    }
    NSString* warnings = nil;
    NSString* failure = nil;
    NSData* metallib = compileMetalSource(source, compileArguments(options), &warnings, &failure);
    if (!metallib) {
        char classified[240];
        piano::direct::classify_variant_failure(
            failure ? failure.UTF8String : "Metal source compilation failed",
            classified, sizeof(classified));
        char detail[300];
        std::snprintf(detail, sizeof(detail), "op=newLibraryWithSource %s", classified);
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed, detail);
        if (error) *error = directError(failure ?: @"Metal source compilation failed", MTLLibraryErrorDomain);
        return nil;
    }
    return metalLibrary(self, metallib, error);
}
- (void)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options completionHandler:(MTLNewLibraryCompletionHandler)handler
{
    dispatch_async(gDirectDeviceState->callbacks, ^{
        NSError* error = nil;
        id<MTLLibrary> library = [self newLibraryWithSource:source options:options error:&error];
        handler(library, error);
    });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError**)error
{
    return [self newComputePipelineStateWithFunction:function options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function
         options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection*)reflection error:(NSError**)error
{
    auto* descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function;
    return [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:reflection error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor
         options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection*)reflection error:(NSError**)error
{
    if (reflection) *reflection = nil;
    char context[128];
    NSString* fnName = descriptor.computeFunction.name;
    std::snprintf(context, sizeof(context), "op=newComputePipeline entry=%.64s",
                  fnName ? fnName.UTF8String : "unknown");
    auto result = makeMetal<id<MTLComputePipelineState>>(error, MTLLibraryErrorDomain,
                                                         piano::direct::FailureReason::dispatch_variant_failed, context, [&] {
        auto* function = descriptor.computeFunction;
        verifyObject((NAMDirectObject*)function, [NAMDirectFunction class], self);
        if (!function || function.functionType != MTLFunctionTypeKernel || descriptor.preloadedLibraries.count ||
            (options & MTLPipelineOptionFailOnBinaryArchiveMiss))
            throw std::invalid_argument("unsupported Direct compute pipeline descriptor");
        MTLLinkedFunctions* links = descriptor.linkedFunctions;
        for (NSArray* list in @[links.functions ?: @[], links.privateFunctions ?: @[], links.binaryFunctions ?: @[]]) {
            for (id linked in list)
                verifyObject((NAMDirectObject*)linked, NAMDirectFunction.class, self);
        }
        auto* pipeline = [NAMDirectComputePipeline new];
        pipeline.device = self;
        pipeline.function = (NAMDirectFunction*)function;
        pipeline.linkedFunctions = (NSArray<NAMDirectFunction*>*)links.functions;
        pipeline.privateFunctions = (NSArray<NAMDirectFunction*>*)links.privateFunctions;
        pipeline.binaryFunctions = (NSArray<NAMDirectFunction*>*)links.binaryFunctions;
        pipeline.label = descriptor.label;
        [pipeline queryInfoWithMaxThreads:uint32_t(std::min<NSUInteger>(
            descriptor.maxTotalThreadsPerThreadgroup, UINT32_MAX))];
        if (reflection && (options & (MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo)))
            *reflection = directComputeReflection(pipeline.function);
        // The native compiler specializes the local size on the dispatch.
        return pipeline;
    });
    if (!result && gDirectDeviceState->statsEnabled)
        ++gDirectDeviceState->pipelineErrors;
    return result;
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor options:(MTLPipelineOption)options
         completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
    MTLComputePipelineDescriptor* snapshot = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError* error = nil;
        MTLComputePipelineReflection* reflection = nil;
        auto pipeline = [self newComputePipelineStateWithDescriptor:snapshot options:options reflection:&reflection error:&error];
        handler(pipeline, reflection, error);
    });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor error:(NSError**)error
{
    return [self newRenderPipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor
         options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection*)reflection error:(NSError**)error
{
    if (reflection) *reflection = nil;
    auto result = makeMetal<id<MTLRenderPipelineState>>(error, MTLLibraryErrorDomain,
                                                        piano::direct::FailureReason::dispatch_variant_failed,
                                                        "op=newRenderPipeline", [&] {
        if (unsupportedPipelineOptions(options, reflection != nullptr))
            throw std::invalid_argument("Direct render pipeline reflection or archive options are unavailable");
        auto pipeline = makeRenderPipeline(self, descriptor);
        directRenderLinks(pipeline, descriptor);
        return pipeline;
    });
    if (!result && gDirectDeviceState->statsEnabled)
        ++gDirectDeviceState->pipelineErrors;
    return result;
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
    MTLRenderPipelineDescriptor* snapshot = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError* error = nil;
        auto pipeline = [self newRenderPipelineStateWithDescriptor:snapshot error:&error];
        handler(pipeline, error);
    });
}
@end
