/* SPDX-License-Identifier: MIT */
// Metal 4's compiler on Direct's one compiler: a Metal 4 descriptor becomes the Metal 3 one with the same
// meaning. Three things have no Metal 3 form.
//
//  - A render pipeline does not know the depth and stencil formats of its passes. NAMDirect4RenderPipeline
//    is the pipeline without them, and makes the one a pass needs when the pass sets it.
//  - Colour attachment state may be left open ("unspecialized"). The open fields are remembered, have
//    Metal's defaults until then, and a specialization fills those and no others. A pipeline with an open
//    pixel format cannot draw: a commit that does fails by that name.
//  - Compiler tasks (NAMDirect4CompilerTask).
//
// Archives, pipeline data sets, separately compiled binary functions, mesh, tile and machine learning
// pipelines are refused with an error.

API_AVAILABLE_BEGIN(macos(26.0))

namespace {

static constexpr auto kDirect4OpenMask = MTLColorWriteMask(0x10);   // MTLColorWriteMaskUnspecialized

static id<MTLFunction> direct4Function(id<MTLDevice> device, MTL4FunctionDescriptor* descriptor);

static NSArray<id<MTLFunction>>* direct4Functions(id<MTLDevice> device, NSArray<MTL4FunctionDescriptor*>* descriptors)
{
    if (!descriptors)
        return nil;
    auto* functions = [NSMutableArray<id<MTLFunction>> arrayWithCapacity:descriptors.count];
    for (MTL4FunctionDescriptor* descriptor in descriptors)
        [functions addObject:direct4Function(device, descriptor)];
    return functions;
}

[[noreturn]] static void direct4Throw(NSError* error, const char* fallback)
{
    throw std::invalid_argument(error.localizedDescription.UTF8String ?: fallback);
}

// The function a descriptor names; no descriptor, no function. Throws when it names none.
static id<MTLFunction> direct4Function(id<MTLDevice> device, MTL4FunctionDescriptor* descriptor)
{
    if (!descriptor)
        return nil;
    NSError* error = nil;
    if ([descriptor isKindOfClass:MTL4LibraryFunctionDescriptor.class]) {
        auto* named = (MTL4LibraryFunctionDescriptor*)descriptor;
        if (!named.library || !named.name)
            throw std::invalid_argument("Metal 4 function descriptor without a library or a name");
        id<MTLFunction> function = [named.library newFunctionWithName:named.name];
        if (!function)
            throw std::invalid_argument("Metal 4 function descriptor: the library has no function " + std::string(named.name.UTF8String));
        return function;
    }
    if ([descriptor isKindOfClass:MTL4SpecializedFunctionDescriptor.class]) {
        auto* specialized = (MTL4SpecializedFunctionDescriptor*)descriptor;
        auto* named = (MTL4LibraryFunctionDescriptor*)specialized.functionDescriptor;
        // Without constants or a name for the result there is nothing to specialize: it is the function itself.
        if (named && ![named isKindOfClass:MTL4LibraryFunctionDescriptor.class] && !specialized.constantValues && !specialized.specializedName)
            return direct4Function(device, named);
        if (![named isKindOfClass:MTL4LibraryFunctionDescriptor.class])
            throw std::invalid_argument("Metal 4 specialized function descriptor of something else than a library function");
        auto* request = [MTLFunctionDescriptor functionDescriptor];
        request.name = named.name;
        request.specializedName = specialized.specializedName;
        request.constantValues = specialized.constantValues ?: [MTLFunctionConstantValues new];
        id<MTLFunction> function = named.library && named.name ? [named.library newFunctionWithDescriptor:request error:&error] : nil;
        if (!function)
            direct4Throw(error, "Metal 4 specialized function descriptor names no function");
        return function;
    }
    if ([descriptor isKindOfClass:MTL4StitchedFunctionDescriptor.class]) {
        auto* stitched = (MTL4StitchedFunctionDescriptor*)descriptor;
        if (!stitched.functionGraph)
            throw std::invalid_argument("Metal 4 stitched function descriptor without a graph");
        auto* request = [MTLStitchedLibraryDescriptor new];
        request.functionGraphs = @[stitched.functionGraph];
        request.functions = direct4Functions(device, stitched.functionDescriptors) ?: @[];
        id<MTLLibrary> library = [device newLibraryWithStitchedDescriptor:request error:&error];
        id<MTLFunction> function = [library newFunctionWithName:stitched.functionGraph.functionName];
        if (!function)
            direct4Throw(error, "Metal 4 stitched function has no result");
        return function;
    }
    throw std::invalid_argument("unknown Metal 4 function descriptor");
}

static MTLLinkedFunctions* direct4Links(id<MTLDevice> device, MTL4StaticLinkingDescriptor* descriptor)
{
    if (!descriptor.functionDescriptors.count && !descriptor.privateFunctionDescriptors.count && !descriptor.groups.count)
        return nil;
    auto* links = [MTLLinkedFunctions linkedFunctions];
    links.functions = direct4Functions(device, descriptor.functionDescriptors);
    links.privateFunctions = direct4Functions(device, descriptor.privateFunctionDescriptors);
    if (descriptor.groups.count) {
        auto* groups = [NSMutableDictionary<NSString*, NSArray<id<MTLFunction>>*> new];
        for (NSString* name in descriptor.groups) {
            // The groups name functions of the list above: the same objects.
            auto* group = [NSMutableArray<id<MTLFunction>> new];
            for (MTL4FunctionDescriptor* member in descriptor.groups[name]) {
                const NSUInteger index = [descriptor.functionDescriptors indexOfObject:member];
                [group addObject:index == NSNotFound ? direct4Function(device, member) : links.functions[index]];
            }
            groups[name] = group;
        }
        links.groups = groups;
    }
    return links;
}

static void direct4RefuseBinaryFunctions(MTL4PipelineStageDynamicLinkingDescriptor* stage)
{
    if (stage.binaryLinkedFunctions.count)
        throw std::invalid_argument("Metal 4 binary functions are not supported");
}

static MTLPipelineOption direct4Options(MTL4PipelineOptions* options)
{
    MTLPipelineOption result = MTLPipelineOptionNone;
    if (options.shaderReflection & MTL4ShaderReflectionBindingInfo)
        result |= MTLPipelineOptionBindingInfo;
    if (options.shaderReflection & MTL4ShaderReflectionBufferTypeInfo)
        result |= MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
    return result;
}

// The blend fields of a colour attachment, which both descriptor classes have under the same names.
struct Direct4Blend {
    MTLBlendFactor sourceRGB, destinationRGB, sourceAlpha, destinationAlpha;
    MTLBlendOperation rgb, alpha;
};
static constexpr Direct4Blend kDirect4DefaultBlend{MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendFactorOne,
                                                   MTLBlendFactorZero, MTLBlendOperationAdd, MTLBlendOperationAdd};
static Direct4Blend direct4Blend(MTL4RenderPipelineColorAttachmentDescriptor* a)
{
    return {a.sourceRGBBlendFactor, a.destinationRGBBlendFactor, a.sourceAlphaBlendFactor, a.destinationAlphaBlendFactor,
            a.rgbBlendOperation, a.alphaBlendOperation};
}

// A colour attachment with every open field at the value it has until, or without, a specialization.
static void direct4Color(MTLRenderPipelineColorAttachmentDescriptor* to, MTLPixelFormat format, MTL4BlendState state,
                         Direct4Blend blend, MTLColorWriteMask mask)
{
    const auto closed = [](auto value, auto open, auto standard) { return value == open ? standard : value; };
    constexpr auto& none = kDirect4DefaultBlend;
    to.pixelFormat = closed(format, MTLPixelFormatUnspecialized, MTLPixelFormatInvalid);
    to.blendingEnabled = state == MTL4BlendStateEnabled;
    to.sourceRGBBlendFactor = closed(blend.sourceRGB, MTLBlendFactorUnspecialized, none.sourceRGB);
    to.destinationRGBBlendFactor = closed(blend.destinationRGB, MTLBlendFactorUnspecialized, none.destinationRGB);
    to.sourceAlphaBlendFactor = closed(blend.sourceAlpha, MTLBlendFactorUnspecialized, none.sourceAlpha);
    to.destinationAlphaBlendFactor = closed(blend.destinationAlpha, MTLBlendFactorUnspecialized, none.destinationAlpha);
    to.rgbBlendOperation = closed(blend.rgb, MTLBlendOperationUnspecialized, none.rgb);
    to.alphaBlendOperation = closed(blend.alpha, MTLBlendOperationUnspecialized, none.alpha);
    to.writeMask = mask & kDirect4OpenMask ? MTLColorWriteMaskAll : mask;
}

static bool direct4IsOpen(MTL4RenderPipelineColorAttachmentDescriptor* a)
{
    const auto blend = direct4Blend(a);
    const auto factor = [](MTLBlendFactor f) { return f == MTLBlendFactorUnspecialized; };
    return a.pixelFormat == MTLPixelFormatUnspecialized || a.blendingState == MTL4BlendStateUnspecialized ||
           a.writeMask & kDirect4OpenMask || factor(blend.sourceRGB) || factor(blend.destinationRGB) ||
           factor(blend.sourceAlpha) || factor(blend.destinationAlpha) ||
           blend.rgb == MTLBlendOperationUnspecialized || blend.alpha == MTLBlendOperationUnspecialized;
}

} // namespace

#pragma mark - Render pipelines

@interface NAMDirect4RenderPipeline : NAMDirectRenderPipeline {
@public
    MTL4RenderPipelineDescriptor* _source;     // what the app described
    MTLRenderPipelineDescriptor* _metal3;      // the same, open fields closed; functions already made
    MTLRenderPipelineReflection* _reflected;
    bool _open;            // has unspecialized fields
    bool _formatOpen;      // one of them is a pixel format
    std::mutex _passMutex;
    std::map<std::pair<MTLPixelFormat, MTLPixelFormat>, NAMDirectRenderPipeline*> _passPipelines;
}
@end

@implementation NAMDirect4RenderPipeline
- (id)reflection { return _reflected; }
// The app fills it in for the specialization.
- (MTL4PipelineDescriptor*)newRenderPipelineDescriptorForSpecialization { return [_source copy]; }
// The pipeline for a pass with these formats. Throws.
- (NAMDirectRenderPipeline*)pipelineForDepth:(MTLPixelFormat)depth stencil:(MTLPixelFormat)stencil __attribute__((objc_direct))
{
    if (_formatOpen)
        throw std::invalid_argument("Metal 4 render pipeline with an unspecialized pixel format cannot draw");
    std::lock_guard lock(_passMutex);
    auto& made = _passPipelines[{depth, stencil}];
    if (!made) {
        MTLRenderPipelineDescriptor* descriptor = [_metal3 copy];
        descriptor.depthAttachmentPixelFormat = depth;
        descriptor.stencilAttachmentPixelFormat = stencil;
        NSError* error = nil;
        made = (NAMDirectRenderPipeline*)[self.device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!made)
            direct4Throw(error, "Metal 4 render pipeline does not fit the pass");
    }
    return made;
}
@end

namespace {

static id<MTLRenderPipelineState> direct4PassPipeline(id<MTLRenderPipelineState> pipeline, MTLPixelFormat depth, MTLPixelFormat stencil)
{
    if (![(id)pipeline isKindOfClass:NAMDirect4RenderPipeline.class])
        return pipeline;   // from the device's own methods, for the pass its descriptor states
    if (depth == MTLPixelFormatInvalid && stencil == MTLPixelFormatInvalid && !((NAMDirect4RenderPipeline*)pipeline)->_formatOpen)
        return pipeline;
    return [(NAMDirect4RenderPipeline*)pipeline pipelineForDepth:depth stencil:stencil];
}

// `source` with its Metal 3 form as one pipeline object. Throws.
static NAMDirect4RenderPipeline* direct4MakePipeline(id<MTLDevice> device, MTL4RenderPipelineDescriptor* source,
                                                     MTLRenderPipelineDescriptor* metal3, bool specialized)
{
    MTLRenderPipelineReflection* reflection = nil;
    NSError* error = nil;
    const auto options = direct4Options(source.options);
    auto* built = (NAMDirectRenderPipeline*)[device newRenderPipelineStateWithDescriptor:metal3 options:options
                                                    reflection:options ? &reflection : nullptr error:&error];
    if (!built)
        direct4Throw(error, "Metal 4 render pipeline failed");
    auto* pipeline = [NAMDirect4RenderPipeline new];
    pipeline.device = device;
    pipeline.label = source.label;
    pipeline->pipeline = built->pipeline;
    pipeline->vertexName = built->vertexName;
    pipeline->fragmentName = built->fragmentName;
    pipeline->amplificationMax = built->amplificationMax;
    pipeline->amplificationDescriptor = built->amplificationDescriptor;
    pipeline->recordColors = built->recordColors;
    pipeline->recordDepth = built->recordDepth;
    pipeline->recordStencil = built->recordStencil;
    pipeline->recordSamples = built->recordSamples;
    pipeline->indirectCommands = built->indirectCommands;
    directRenderLinks(pipeline, metal3);
    pipeline->_source = source;
    pipeline->_metal3 = metal3;
    pipeline->_reflected = reflection;
    for (NSUInteger i = 0; !specialized && i < 8; ++i) {
        pipeline->_open |= direct4IsOpen(source.colorAttachments[i]);
        pipeline->_formatOpen |= source.colorAttachments[i].pixelFormat == MTLPixelFormatUnspecialized;
    }
    return pipeline;
}

static MTL4RenderPipelineDescriptor* direct4RenderDescriptor(MTL4PipelineDescriptor* descriptor)
{
    if (![descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class])
        throw std::invalid_argument(descriptor ? "Metal 4 mesh and tile render pipelines are not supported"
                                               : "missing Metal 4 render pipeline descriptor");
    return (MTL4RenderPipelineDescriptor*)descriptor;
}

static id<MTLRenderPipelineState> direct4RenderPipeline(id<MTLDevice> device, MTL4PipelineDescriptor* descriptor,
                                                        MTL4RenderPipelineDynamicLinkingDescriptor* dynamic)
{
    MTL4RenderPipelineDescriptor* source = [direct4RenderDescriptor(descriptor) copy];
    auto* metal3 = [MTLRenderPipelineDescriptor new];
    if (source.label)   // Metal's descriptors take no nil
        metal3.label = source.label;
    metal3.vertexFunction = direct4Function(device, source.vertexFunctionDescriptor);
    metal3.fragmentFunction = direct4Function(device, source.fragmentFunctionDescriptor);
    metal3.vertexDescriptor = source.vertexDescriptor;
    metal3.rasterSampleCount = source.rasterSampleCount ?: 1;
    metal3.alphaToCoverageEnabled = source.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    metal3.alphaToOneEnabled = source.alphaToOneState == MTL4AlphaToOneStateEnabled;
    metal3.rasterizationEnabled = source.rasterizationEnabled;
    metal3.maxVertexAmplificationCount = source.maxVertexAmplificationCount;
    metal3.inputPrimitiveTopology = source.inputPrimitiveTopology;
    metal3.supportIndirectCommandBuffers = source.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    metal3.vertexLinkedFunctions = direct4Links(device, source.vertexStaticLinkingDescriptor);
    metal3.fragmentLinkedFunctions = direct4Links(device, source.fragmentStaticLinkingDescriptor);
    if (dynamic) {
        for (MTL4PipelineStageDynamicLinkingDescriptor* stage in @[dynamic.vertexLinkingDescriptor, dynamic.fragmentLinkingDescriptor])
            direct4RefuseBinaryFunctions(stage);
        metal3.vertexPreloadedLibraries = dynamic.vertexLinkingDescriptor.preloadedLibraries ?: @[];
        metal3.fragmentPreloadedLibraries = dynamic.fragmentLinkingDescriptor.preloadedLibraries ?: @[];
        metal3.maxVertexCallStackDepth = dynamic.vertexLinkingDescriptor.maxCallStackDepth;
        metal3.maxFragmentCallStackDepth = dynamic.fragmentLinkingDescriptor.maxCallStackDepth;
    }
    for (NSUInteger i = 0; i < 8; ++i) {
        MTL4RenderPipelineColorAttachmentDescriptor* color = source.colorAttachments[i];
        direct4Color(metal3.colorAttachments[i], color.pixelFormat, color.blendingState, direct4Blend(color), color.writeMask);
    }
    return direct4MakePipeline(device, source, metal3, false);
}

static id<MTLRenderPipelineState> direct4Specialize(id<MTLDevice> device, MTL4PipelineDescriptor* descriptor,
                                                    id<MTLRenderPipelineState> pipeline)
{
    MTL4RenderPipelineDescriptor* values = direct4RenderDescriptor(descriptor);
    if (![(id)pipeline isKindOfClass:NAMDirect4RenderPipeline.class] || pipeline.device != device)
        throw std::invalid_argument("Metal 4 specialization of a pipeline this device's compiler did not make");
    auto* general = (NAMDirect4RenderPipeline*)pipeline;
    if (!general->_open)
        throw std::invalid_argument("Metal 4 specialization of a pipeline without unspecialized state");
    MTLRenderPipelineDescriptor* metal3 = [general->_metal3 copy];
    if (NSString* label = values.label ?: general.label)
        metal3.label = label;
    for (NSUInteger i = 0; i < 8; ++i) {
        MTL4RenderPipelineColorAttachmentDescriptor* was = general->_source.colorAttachments[i];
        MTL4RenderPipelineColorAttachmentDescriptor* now = values.colorAttachments[i];
        if (!direct4IsOpen(was))
            continue;
        const auto take = [](auto had, auto has, auto open) { return had == open ? has : had; };
        const auto had = direct4Blend(was), has = direct4Blend(now);
        // An open blend state alone leaves the equation open too, where the first descriptor did not touch it: it had no
        // use for one, and this is how Apple's own example defers blending.
        const bool equation = was.blendingState == MTL4BlendStateUnspecialized;
        const auto blend = [&](auto h, auto n, auto open, auto standard) { return h == open || (equation && h == standard) ? n : h; };
        constexpr auto& none = kDirect4DefaultBlend;
        constexpr auto anyFactor = MTLBlendFactorUnspecialized;
        constexpr auto anyOperation = MTLBlendOperationUnspecialized;
        direct4Color(metal3.colorAttachments[i], take(was.pixelFormat, now.pixelFormat, MTLPixelFormatUnspecialized),
            take(was.blendingState, now.blendingState, MTL4BlendStateUnspecialized),
            {blend(had.sourceRGB, has.sourceRGB, anyFactor, none.sourceRGB),
             blend(had.destinationRGB, has.destinationRGB, anyFactor, none.destinationRGB),
             blend(had.sourceAlpha, has.sourceAlpha, anyFactor, none.sourceAlpha),
             blend(had.destinationAlpha, has.destinationAlpha, anyFactor, none.destinationAlpha),
             blend(had.rgb, has.rgb, anyOperation, none.rgb), blend(had.alpha, has.alpha, anyOperation, none.alpha)},
            was.writeMask & kDirect4OpenMask ? now.writeMask : was.writeMask);
    }
    MTL4RenderPipelineDescriptor* source = [general->_source copy];
    if (metal3.label)
        source.label = metal3.label;
    source.options = values.options ?: source.options;
    return direct4MakePipeline(device, source, metal3, true);
}

} // namespace

#pragma mark - Compute pipelines

// The same object with its reflection, which the pipelines of the device's own methods do not keep.
@interface NAMDirect4ComputePipeline : NAMDirectComputePipeline
@end
static char direct4ComputeReflection;
@implementation NAMDirect4ComputePipeline
- (id)reflection { return objc_getAssociatedObject(self, &direct4ComputeReflection); }
@end

namespace {

static id<MTLComputePipelineState> direct4ComputePipeline(id<MTLDevice> device, MTL4ComputePipelineDescriptor* descriptor,
                                                          MTL4PipelineStageDynamicLinkingDescriptor* dynamic)
{
    if (!descriptor)
        throw std::invalid_argument("missing Metal 4 compute pipeline descriptor");
    direct4RefuseBinaryFunctions(dynamic);
    auto* metal3 = [MTLComputePipelineDescriptor new];
    if (descriptor.label)
        metal3.label = descriptor.label;
    metal3.computeFunction = direct4Function(device, descriptor.computeFunctionDescriptor);
    metal3.threadGroupSizeIsMultipleOfThreadExecutionWidth = descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth;
    metal3.maxTotalThreadsPerThreadgroup = descriptor.maxTotalThreadsPerThreadgroup;
    metal3.requiredThreadsPerThreadgroup = descriptor.requiredThreadsPerThreadgroup;
    metal3.supportIndirectCommandBuffers = descriptor.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    if (MTLLinkedFunctions* links = direct4Links(device, descriptor.staticLinkingDescriptor))
        metal3.linkedFunctions = links;
    if (dynamic) {
        metal3.preloadedLibraries = dynamic.preloadedLibraries ?: @[];
        metal3.maxCallStackDepth = dynamic.maxCallStackDepth;
    }
    const auto options = direct4Options(descriptor.options);
    MTLComputePipelineReflection* reflection = nil;
    NSError* error = nil;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:metal3 options:options
                                                       reflection:options ? &reflection : nullptr error:&error];
    if (!pipeline)
        direct4Throw(error, "Metal 4 compute pipeline failed");
    if (reflection && object_getClass(pipeline) == NAMDirectComputePipeline.class) {
        object_setClass(pipeline, NAMDirect4ComputePipeline.class);
        objc_setAssociatedObject(pipeline, &direct4ComputeReflection, reflection, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return pipeline;
}

} // namespace

#pragma mark - Compiler

@interface NAMDirect4CompilerTask : NAMDirectObject <MTL4CompilerTask> {
@public
    dispatch_group_t _group;
    std::atomic<NSInteger> _status;
    std::atomic<pthread_t> _handler;   // the thread that runs the completion handler
}
@property(nonatomic,strong) id<MTL4Compiler> compiler;
@end
@implementation NAMDirect4CompilerTask
- (MTL4CompilerTaskStatus)status { return MTL4CompilerTaskStatus(_status.load()); }
// The work and its completion handler; from inside the handler, the work.
- (void)waitUntilCompleted
{
    if (_handler.load() != pthread_self())
        dispatch_group_wait(_group, DISPATCH_TIME_FOREVER);
}
@end

@interface NAMDirect4Compiler : NAMDirectObject <MTL4Compiler>
@end

namespace {

template <class Result, class Make>
static Result direct4Compile(NSError** error, Make&& make)
{
    NSError* reason = nil;
    Result result = nil;
    try {
        result = make(&reason);
    } catch (const std::exception& failure) {
        reason = directError(@(failure.what()), MTLLibraryErrorDomain);
        piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed, failure.what());
    }
    if (error)
        *error = result ? nil : reason ?: directError(@"Direct compilation failed", MTLLibraryErrorDomain);
    return result;
}

// Runs `make(&error)` on a queue of the system and then the completion handler, once.
template <class Handler, class Make>
static NAMDirect4CompilerTask* direct4Task(NAMDirect4Compiler* compiler, Handler handler, Make make)
{
    auto* task = [NAMDirect4CompilerTask new];
    task.device = compiler.device;
    task.compiler = compiler;
    task->_group = dispatch_group_create();
    task->_status = MTL4CompilerTaskStatusScheduled;
    dispatch_group_async(task->_group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        task->_status = MTL4CompilerTaskStatusCompiling;
        NSError* error = nil;
        auto result = make(&error);
        task->_status = MTL4CompilerTaskStatusFinished;
        task->_handler = pthread_self();
        if (handler)
            handler(result, error);
        task->_handler = pthread_t{};
    });
    return task;
}

} // namespace

@implementation NAMDirect4Compiler
- (id<MTL4PipelineDataSetSerializer>)pipelineDataSetSerializer { return nil; }
- (void)cancel {}   // a task that has started runs to its end

- (id<MTLLibrary>)newLibraryWithDescriptor:(MTL4LibraryDescriptor*)descriptor error:(NSError**)error
{
    return direct4Compile<id<MTLLibrary>>(error, [&](NSError** reason) {
        id<MTLLibrary> library = [self.device newLibraryWithSource:descriptor.source options:descriptor.options error:reason];
        if (descriptor.name)
            library.label = descriptor.name;
        return library;
    });
}
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError**)error
{
    return [self.device newDynamicLibrary:library error:error];
}
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL*)url error:(NSError**)error
{
    return [self.device newDynamicLibraryWithURL:url error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor*)descriptor
         dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor*)dynamic
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options error:(NSError**)error
{
    return direct4Compile<id<MTLComputePipelineState>>(error, [&](NSError**) {
        return direct4ComputePipeline(self.device, descriptor, dynamic);
    });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor*)descriptor
                                                 compilerTaskOptions:(MTL4CompilerTaskOptions*)options error:(NSError**)error
{
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor*)descriptor
         dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor*)dynamic
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options error:(NSError**)error
{
    return direct4Compile<id<MTLRenderPipelineState>>(error, [&](NSError**) {
        return direct4RenderPipeline(self.device, descriptor, dynamic);
    });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor*)descriptor
                                               compilerTaskOptions:(MTL4CompilerTaskOptions*)options error:(NSError**)error
{
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor*)descriptor
                                                                         pipeline:(id<MTLRenderPipelineState>)pipeline error:(NSError**)error
{
    return direct4Compile<id<MTLRenderPipelineState>>(error, [&](NSError**) {
        return direct4Specialize(self.device, descriptor, pipeline);
    });
}
- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor*)descriptor
                                      compilerTaskOptions:(MTL4CompilerTaskOptions*)options error:(NSError**)error
{
    return direct4Refuse(error, @"Metal 4 binary functions are not supported", MTLLibraryErrorDomain);
}
- (id<MTL4MachineLearningPipelineState>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor*)descriptor
                                                                               error:(NSError**)error
{
    return direct4Refuse(error, @"Metal 4 machine learning pipelines are not supported", MTLLibraryErrorDomain);
}

// The same, as tasks. A descriptor is copied first: the caller may change it at once.
- (id<MTL4CompilerTask>)newLibraryWithDescriptor:(MTL4LibraryDescriptor*)descriptor completionHandler:(MTLNewLibraryCompletionHandler)handler
{
    MTL4LibraryDescriptor* request = [descriptor copy];
    return direct4Task(self, handler, ^(NSError** error) { return [self newLibraryWithDescriptor:request error:error]; });
}
- (id<MTL4CompilerTask>)newDynamicLibrary:(id<MTLLibrary>)library completionHandler:(MTLNewDynamicLibraryCompletionHandler)handler
{
    return direct4Task(self, handler, ^(NSError** error) { return [self newDynamicLibrary:library error:error]; });
}
- (id<MTL4CompilerTask>)newDynamicLibraryWithURL:(NSURL*)url completionHandler:(MTLNewDynamicLibraryCompletionHandler)handler
{
    return direct4Task(self, handler, ^(NSError** error) { return [self newDynamicLibraryWithURL:url error:error]; });
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor*)descriptor
         dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor*)dynamic
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
    MTL4ComputePipelineDescriptor* request = [descriptor copy];
    MTL4PipelineStageDynamicLinkingDescriptor* links = [dynamic copy];
    return direct4Task(self, handler, ^(NSError** error) {
        return [self newComputePipelineStateWithDescriptor:request dynamicLinkingDescriptor:links compilerTaskOptions:options error:error];
    });
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor*)descriptor
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options
                                     completionHandler:handler];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor*)descriptor
         dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor*)dynamic
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
    MTL4PipelineDescriptor* request = [descriptor copy];
    MTL4RenderPipelineDynamicLinkingDescriptor* links = [dynamic copy];
    return direct4Task(self, handler, ^(NSError** error) {
        return [self newRenderPipelineStateWithDescriptor:request dynamicLinkingDescriptor:links compilerTaskOptions:options error:error];
    });
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor*)descriptor
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options
                                    completionHandler:handler];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor*)descriptor
              pipeline:(id<MTLRenderPipelineState>)pipeline completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
    MTL4PipelineDescriptor* request = [descriptor copy];
    return direct4Task(self, handler, ^(NSError** error) {
        return [self newRenderPipelineStateBySpecializationWithDescriptor:request pipeline:pipeline error:error];
    });
}
- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor*)descriptor
              compilerTaskOptions:(MTL4CompilerTaskOptions*)options completionHandler:(MTL4NewBinaryFunctionCompletionHandler)handler
{
    return direct4Task(self, handler, ^(NSError** error) {
        return [self newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:options error:error];
    });
}
- (id<MTL4CompilerTask>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor*)descriptor
              completionHandler:(MTL4NewMachineLearningPipelineStateCompletionHandler)handler
{
    return direct4Task(self, handler, ^(NSError** error) {
        return [self newMachineLearningPipelineStateWithDescriptor:descriptor error:error];
    });
}
@end

API_AVAILABLE_END
