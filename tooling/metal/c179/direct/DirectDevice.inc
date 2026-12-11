/* SPDX-License-Identifier: MIT */

@implementation NAMDirectCommandBuffer (Encoders)
- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
    if (![self beginEncoder])
        return nil;
    auto* encoder = [NAMDirectComputeEncoder new];
    encoder.device = self.device;
    encoder.commandBuffer = self;
    return encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
    if (type != MTLDispatchTypeSerial) {
        [self fail:@"Direct compute requires serial dispatch"];
        return nil;
    }
    return [self computeCommandEncoder];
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

@interface NAMDirectHeap : NAMDirectObject <MTLHeap> {
@public
    BufferHandle backing;
}
@property(nonatomic,strong) MTLHeapDescriptor* descriptor;
@end

@implementation NAMDirectHeap
- (NSUInteger)size { return _descriptor.size; }
- (MTLHeapType)type { return _descriptor.type; }
- (MTLStorageMode)storageMode { return _descriptor.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _descriptor.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return _descriptor.resourceOptions; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { return alignment ? self.size : 0; }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
    if (offset % 4096 || offset > self.size || length > self.size - offset ||
        ((options >> MTLResourceStorageModeShift) & 0xf) != self.storageMode)
        return nil;
    auto* buffer = [NAMDirectBuffer new];
    buffer.device = self.device;
    buffer.resourceOptions = options;
    buffer.heap = self;
    buffer.length = length;
    buffer->backing = backing;
    buffer->viewOffset = offset;
    return buffer;
}
@end

static bool unsupportedPipelineOptions(MTLPipelineOption options, bool reflection)
{
    return (options & MTLPipelineOptionFailOnBinaryArchiveMiss) ||
           (reflection && (options & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo)));
}

@implementation NAMDirectDeviceMethods
- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
    // The singleton owns the accelerator. Do not initialize _MTLDevice's private fields.
    (void)port;
    return self;
}
- (uint64_t)registryID { return gDirectDeviceState->registryID; }
- (io_service_t)acceleratorPort { return gDirectDeviceState->port; }
- (BOOL)shouldMaximizeConcurrentCompilation { return gDirectDeviceState->maximizeCompilation.load(); }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)value { gDirectDeviceState->maximizeCompilation.store(value); }
- (void)initLimits {}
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
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier1; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTierNone; }
- (NSUInteger)maximumConcurrentCompilationTaskCount { return 1; } // Source compiler requests are serialized.
- (NSUInteger)maxThreadExecutionWidth { return 32; }
- (NSUInteger)maxTotalThreadExecutionWidth { return 32; }
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
    // The Direct frontend only advertises the base common profile.
    return family == MTLGPUFamilyCommon1;
}
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxBufferLength { return UINT64_C(1) << NativeAdrenoAbiMaxBoBytesShift; }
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
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (id<MTLSharedEvent>)newSharedEvent
{
    auto* event = [NAMDirectSharedEvent new];
    event.device = self;
    return event;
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
    return length <= self.maxBufferLength ? MTLSizeAndAlign{(length + 4095) & ~NSUInteger(4095), 4096} : MTLSizeAndAlign{};
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor*)descriptor
{
    return makeMetal<id<MTLHeap>>(nullptr, MTLCommandBufferErrorDomain, [&] {
        if (!descriptor || descriptor.type != MTLHeapTypePlacement || descriptor.storageMode == MTLStorageModeMemoryless)
            throw std::invalid_argument("Direct Metal supports placement buffer heaps");
        auto* heap = [NAMDirectHeap new];
        heap.device = self;
        heap.descriptor = [descriptor copy];
        heap->backing = allocateMetal(descriptor.size);
        return heap;
    });
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    return makeMetal<id<MTLBuffer>>(nullptr, MTLCommandBufferErrorDomain, [&] {
        if (((options >> MTLResourceStorageModeShift) & 0xf) == MTLStorageModeMemoryless)
            throw std::invalid_argument("Metal buffers cannot be memoryless");
        auto* buffer = [NAMDirectBuffer new];
        buffer.device = self;
        buffer.resourceOptions = options;
        buffer.length = length;
        buffer->backing = allocateMetal(std::max(NSUInteger(1), length));
        return buffer;
    });
}
- (id<MTLBuffer>)newBufferWithBytes:(const void*)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
    if (!bytes && length)
        return nil;
    auto* buffer = (NAMDirectBuffer*)[self newBufferWithLength:length options:options];
    if (buffer && length)
        std::memcpy(piano_render_buffer_contents(buffer->backing.get()), bytes, length);
    return buffer;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void*)address length:(NSUInteger)length options:(MTLResourceOptions)options
                           deallocator:(void (^)(void*, NSUInteger))deallocator
{
    return makeMetal<id<MTLBuffer>>(nullptr, MTLCommandBufferErrorDomain, [&] {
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
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)descriptor
{
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain, [&] {
        return metalTexture(self, descriptor, nil, 0, 0, nullptr, 0);
    });
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor*)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
    return makeMetal<id<MTLTexture>>(nullptr, MTLCommandBufferErrorDomain, [&] {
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
- (id<MTLLibrary>)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options error:(NSError**)error
{
    if (!source || options.libraryType == MTLLibraryTypeDynamic) {
        if (error) *error = directError(@"Direct Metal requires source for an executable library", MTLLibraryErrorDomain);
        return nil;
    }
    NSString* warnings = nil;
    NSString* failure = nil;
    NSData* metallib = compileMetalSource(source, compileArguments(options), &warnings, &failure);
    if (!metallib) {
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
    return makeMetal<id<MTLComputePipelineState>>(error, MTLLibraryErrorDomain, [&] {
        auto* function = descriptor.computeFunction;
        verifyObject((NAMDirectObject*)function, [NAMDirectFunction class], self);
        if (!function || function.functionType != MTLFunctionTypeKernel || descriptor.preloadedLibraries.count ||
            unsupportedPipelineOptions(options, reflection != nullptr))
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
        pipeline.maxTotalThreadsPerThreadgroup = descriptor.maxTotalThreadsPerThreadgroup ?
            std::min(descriptor.maxTotalThreadsPerThreadgroup, [self maxThreadsPerThreadgroup].width) :
            [self maxThreadsPerThreadgroup].width;
        // The native compiler specializes the local size on the dispatch.
        return pipeline;
    });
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
    return makeMetal<id<MTLRenderPipelineState>>(error, MTLLibraryErrorDomain, [&] {
        if (unsupportedPipelineOptions(options, reflection != nullptr))
            throw std::invalid_argument("Direct render pipeline reflection or archive options are unavailable");
        return makeRenderPipeline(self, descriptor);
    });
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
