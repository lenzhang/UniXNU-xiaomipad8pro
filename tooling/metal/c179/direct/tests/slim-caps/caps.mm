/* SPDX-License-Identifier: MIT */
// What Direct's objects answer, against the protocols and the base device of the Metal this runs on. The frontend is
// real; nothing here reaches a GPU.
//
// The contract follows tests/metal/driver_contract.py of the reference A830 driver: a method a protocol requires is
// implemented, inherited, reported to the caller (an NSError, or a failed command buffer), or named in `silent` below
// with what makes its zero harmless. A method that is none of these fails by its name.
#import <Foundation/Foundation.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"
#include <dlfcn.h>

static decltype(&directMetalResidencyStats) residencyStats;
extern "C" void piano_render_set_metal_residency_stats(decltype(residencyStats) fn) { residencyStats = fn; }
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

// The backend as far as an answer or an allocation needs it.
constexpr uint64_t hostBufferLength = 0x1'8000'1000;
static uint64_t hostAllocated;
extern "C" int piano_render_buffer_allocate(piano_render_engine*, size_t bytes, piano_render_buffer** out)
{
    hostAllocated += bytes;
    *out = reinterpret_cast<piano_render_buffer*>(new size_t(bytes));
    return PIANO_RENDER_OK;
}
extern "C" void piano_render_buffer_destroy(piano_render_buffer* buffer)
{
    auto* bytes = reinterpret_cast<size_t*>(buffer);
    hostAllocated -= *bytes;
    delete bytes;
}

size_t render::DirectRenderEngine::max_buffer_length() const { return hostBufferLength; }
uint32_t native::Engine::max_threadgroup_memory_length() const { return 32768; }
render::DirectRenderEngine& render::unwrap(piano_render_engine*)
{
    alignas(DirectRenderEngine) static std::byte nothing[sizeof(DirectRenderEngine)];   // The two methods read none of it.
    return reinterpret_cast<DirectRenderEngine&>(nothing);
}

static unsigned checks, failures;
static void check(bool ok, const char* format, ...) __attribute__((format(printf, 2, 3)));
static void check(bool ok, const char* format, ...)
{
    ++checks;
    if (ok)
        return;
    ++failures;
    va_list arguments;
    va_start(arguments, format);
    std::fputs("FAIL ", stderr);
    std::vfprintf(stderr, format, arguments);
    std::fputc('\n', stderr);
    va_end(arguments);
}
static id device;

// ---- the contract

using Methods = std::map<std::string, std::string>;
static void collect(Protocol* protocol, bool required, Methods& out)
{
    if (!protocol || protocol_isEqual(protocol, @protocol(NSObject)))
        return;
    unsigned count = 0;
    auto* methods = protocol_copyMethodDescriptionList(protocol, required, YES, &count);
    for (unsigned i = 0; i < count; ++i)
        out[sel_getName(methods[i].name)] = methods[i].types ?: "";
    free(methods);
    auto* parents = protocol_copyProtocolList(protocol, &count);
    for (unsigned i = 0; i < count; ++i)
        collect(parents[i], required, out);
    free(parents);
}

struct Object {
    const char* type;
    const char* protocol;
};
static constexpr Object objects[] = {
    {"NAMDirectDevice", "MTLDeviceSPI"}, {"NAMDirectQueue", "MTLCommandQueueSPI"},
    {"NAMDirectCommandBuffer", "MTLCommandBufferSPI"}, {"NAMDirectRenderEncoder", "MTLRenderCommandEncoderSPI"},
    {"NAMDirectComputeEncoder", "MTLComputeCommandEncoderSPI"}, {"NAMDirectBlitEncoder", "MTLBlitCommandEncoderSPI"},
    {"NAMDirectAccelerationEncoder", "MTLAccelerationStructureCommandEncoderSPI"}, {"NAMDirectBuffer", "MTLBufferSPI"},
    {"NAMDirectTexture", "MTLTextureSPI"}, {"NAMDirectHeap", "MTLHeapSPI"}, {"NAMDirectSampler", "MTLSamplerStateSPI"},
    {"NAMDirectDepthStencil", "MTLDepthStencilStateSPI"}, {"NAMDirectRenderPipeline", "MTLRenderPipelineStateSPI"},
    {"NAMDirectComputePipeline", "MTLComputePipelineStateSPI"}, {"NAMDirectArgumentEncoder", "MTLArgumentEncoderSPI"},
    {"NAMDirectSharedEvent", "MTLSharedEventSPI"}, {"NAMDirectFence", "MTLFenceSPI"},
    {"NAMDirectResidencySet", "MTLResidencySetSPI"}, {"NAMDirectBinaryArchive", "MTLBinaryArchiveSPI"},
    {"NAMDirectLibrary", "MTLLibrarySPI"}, {"NAMDirectDynamicLibrary", "MTLDynamicLibrarySPI"},
    {"NAMDirectFunction", "MTLFunctionSPI"}, {"NAMDirectFunctionHandle", "MTLFunctionHandleSPI"},
    {"NAMDirectIndirectCommandBuffer", "MTLIndirectCommandBufferSPI"},
    {"NAMDirectIndirectRenderCommand", "MTLIndirectRenderCommand"},
    {"NAMDirectIndirectComputeCommand", "MTLIndirectComputeCommand"},
    {"NAMDirectAccelerationStructure", "MTLAccelerationStructureSPI"},
    {"NAMDirectVisibleTable", "MTLVisibleFunctionTableSPI"},
    {"NAMDirectIntersectionTable", "MTLIntersectionFunctionTableSPI"},
    {"NAMDirectSamples", "MTLCounterSampleBuffer"}, {"NAMDirectEncoderInfo", "MTLCommandBufferEncoderInfo"},
    {"NAMDirect4Queue", "MTL4CommandQueueSPI"}, {"NAMDirect4Allocator", "MTL4CommandAllocatorSPI"},
    {"NAMDirect4CommandBuffer", "MTL4CommandBufferSPI"}, {"NAMDirect4RenderEncoder", "MTL4RenderCommandEncoderSPI"},
    {"NAMDirect4ComputeEncoder", "MTL4ComputeCommandEncoderSPI"}, {"NAMDirect4ArgumentTable", "MTL4ArgumentTableSPI"},
    {"NAMDirectCounterHeap", "MTL4CounterHeap"}, {"NAMDirect4Compiler", "MTL4CompilerSPI"},
    {"NAMDirect4CompilerTask", "MTL4CompilerTask"}, {"NAMDirect4Feedback", "MTL4CommitFeedback"},
    {"NAMDirectTensor", "MTLTensor"},
};

// The rest, by what makes the zero they return harmless. An entry that begins with "gap" is one that is not: what it does
// is missing, and only the log (missing process= class= selector=) says so. A name ending in * is a prefix.
struct Silent {
    const char* type;
    const char* why;
    const char* selectors;
};
static constexpr const char* tools = "for Apple's GPU tools, which are told there is nothing";
static constexpr const char* noStage = "no object or mesh pipeline is created, a tile one takes no such argument, and their draws fail by name";
static constexpr Silent silent[] = {
    {"NAMDirectCommandBuffer", "no deadline, dashboard or shared indirection table exists here",
     "deadlineProfile encodeDashboard* setSharedIndirectionTable: sharedIndirectionTable"},
    {"NAMDirectRenderEncoder", noStage, "setTileVisible* setTileIntersection* setTileAcceleration* setObject* setMesh* setThreadgroupMemoryLength:offset:atIndex:"},
    {"NAMDirectRenderEncoder", "supportsRaytracingFromRender is NO",
     "setVertexAccelerationStructure:atBufferIndex: setFragmentAccelerationStructure:atBufferIndex:"},
    {"NAMDirectRenderEncoder", tools, "setToolsDispatchBufferSPI:atIndex:stages:"},
    {"NAMDirectComputeEncoder", tools, "setToolsDispatchBufferSPI:atIndex: newKernelDebugInfo"},
    {"NAMDirectComputeEncoder", "how an Apple GPU spreads threadgroups over its cores", "setThreadgroupDistributionMode*"},
    {"NAMDirectComputeEncoder", "no kernel with stage-in attributes is created",
     "setStageInRegionWithIndirectBuffer:indirectBufferOffset:"},
    {"NAMDirectBuffer", "nil: the caller makes a texture of its own", "newTiledTextureWithDescriptor:offset:bytesPerRow:"},
    {"NAMDirectTexture", tools, "compressionMetadata"},
    {"NAMDirectHeap", "supportsHeapAccelerationStructureAllocation is NO", "newAccelerationStructure*"},
    {"NAMDirectDepthStencil", "it has no index in a table of Apple's", "resourceIndex"},
    {"NAMDirectFunctionHandle", "it has no index in a table of Apple's", "resourceIndex"},
    {"NAMDirectAccelerationStructure", "it has no buffer and no index in a table of Apple's",
     "accelerationStructureUniqueIdentifier buffer bufferOffset resourceIndex"},
    {"NAMDirectRenderPipeline", "mesh shaders are not emulated (requiresMeshShaderEmulation is NO)",
     "emulation* setEmulation* setUsesMeshShaderEmulation: usesMeshShaderEmulation"},
    {"NAMDirectRenderPipeline", noStage,
     "meshFunctionHandle* objectFunctionHandle* tileFunctionHandle* newVisibleFunctionTableFromMesh* "
     "newVisibleFunctionTableFromObject* newVisibleFunctionTableFromTile* newTileIntersection*"},
    {"NAMDirectRenderPipeline", tools,
     "vertexDebug* fragmentDebug* meshDebug* objectDebug* tileDebug* vertexGlobal* fragmentGlobal* meshGlobal* objectGlobal* "
     "tileGlobal* getVertexShaderTelemetryID getFragmentShaderTelemetryID newVertexShaderDebugInfo newFragmentShaderDebugInfo "
     "pipelineBinaries shaderValidationState textureWriteRoundingMode"},
    {"NAMDirectRenderPipeline", "nil: the pipeline has no function of that description",
     "functionHandleWithBinaryFunction:stage: functionHandleWithName:stage: functionReflectionWithFunctionDescriptor:stage: "
     "reflectionForFunctionDescriptor: newRenderPipelineDescriptorForSpecialization"},
    {"NAMDirectComputePipeline", tools,
     "debugInstrumentationData getComputeKernelTelemetryID globalConstants* pipelineBinaries shaderValidationState "
     "textureWriteRoundingMode recommendedPersistentThreadgroupsPerGridForThreadsPerThreadgroup:"},
    {"NAMDirectComputePipeline", "nil: the pipeline has no function of that description",
     "functionHandleWithBinaryFunction: functionHandleWithName: functionReflectionWithFunctionDescriptor:"},
    {"NAMDirectArgumentEncoder", tools, "layout"},
    {"NAMDirectArgumentEncoder", "gap: depth-stencil states in argument buffers",
     "setDepthStencilState:atIndex: setDepthStencilStates:withRange:"},
    {"NAMDirectBinaryArchive", "a pipeline found in no archive is compiled",
     "archiveFunctionIds enumerateArchives* keys pipelineCollection store*"},
    {"NAMDirectLibrary", tools, "bitcodeData libraryIdentifier"},
    {"NAMDirectDynamicLibrary", tools,
     "binaryData debugInstrumentationData exported* globalConstants* imported* libraryPath libraryUUID reflectionData "
     "relocations setDebugInstrumentationData: setRelocations: shaderValidationEnabled"},
    {"NAMDirectFunction", tools,
     "bindings debugInstrumentationData filePath imported* lineNumber newFunctionWithPluginData:bitcodeType: relocations "
     "renderTargetArrayIndexType setRelocations: unpackedFilePath"},
    {"NAMDirectFunction", "nil: a pipeline's reflection is what this driver makes", "reflectionWithOptions:*"},
    {"NAMDirectIndirectRenderCommand", "an indirect command buffer for patches or meshes is not created",
     "drawPatches:* drawIndexedPatches:* drawMesh* setMeshBuffer:offset:atIndex: setObject*"},
    {"NAMDirectVisibleTable", "gap: buffers and tables bound inside a function table",
     "bufferAddressAtIndex: gpuAddress setBuffer* setValue:* setVisibleFunctionTable*"},
    {"NAMDirectIntersectionTable", "gap: buffers and tables bound inside a function table",
     "bufferAddressAtIndex: setBuffer* setVisibleFunctionTable*"},
    {"NAMDirectIntersectionTable", "supportsRayTracingCurves is NO", "setOpaqueCurve*"},
    {"NAMDirect4RenderEncoder", tools, "commandBatchId* filterCounterRange* setToolsDispatchBufferSPI:*"},
    {"NAMDirect4ComputeEncoder", tools, "commandBatchId* filterCounterRange* setToolsDispatchBufferSPI:*"},
};

static Protocol* protocolNamed(std::string name)
{
    if (Protocol* found = objc_getProtocol(name.c_str()))
        return found;
    return name.ends_with("SPI") ? objc_getProtocol(name.substr(0, name.size() - 3).c_str()) : nil;
}
static const Silent* silence(const char* type, std::string_view selector)
{
    for (const auto& entry : silent) {
        if (std::strcmp(entry.type, type))
            continue;
        std::istringstream names(entry.selectors);
        for (std::string name; names >> name;)
            if (name.back() == '*' ? selector.starts_with(std::string_view(name).substr(0, name.size() - 1)) : selector == name)
                return &entry;
    }
    return nullptr;
}
// The selectors of a protocol that an object of TYPE loses without a word.
static std::vector<std::string> lost(const char* type, Protocol* protocol, unsigned (&counts)[6])
{
    std::vector<std::string> out;
    Class cls = objc_getClass(type);
    Methods required;
    collect(protocol, true, required);
    for (const auto& [name, types] : required) {
        SEL selector = sel_registerName(name.c_str());
        if (Method method = class_getInstanceMethod(cls, selector)) {
            const bool base = method_getImplementation(method) == IMP(piano_direct_missing_selector_trampoline);
            ++counts[base ? 1 : 0];
        } else if (name.ends_with("error:") || (class_getInstanceMethod(cls, @selector(fail:)) &&
                                                (directLosesWork(selector) || directEncoderWritesResources(selector)))) {
            ++counts[2];
        } else if (const auto* entry = silence(type, name)) {
            ++counts[std::string_view(entry->why).starts_with("gap") ? 5 : 3];
        } else {
            ++counts[4];
            out.push_back(name);
        }
    }
    return out;
}
static void contract()
{
    unsigned total[6]{};
    for (const auto& [type, name] : objects) {
        Protocol* protocol = protocolNamed(name);
        check(objc_getClass(type) && protocol, "%s and %s exist", type, name);
        unsigned counts[6]{};
        const auto names = lost(type, protocol, counts);
        for (unsigned i = 0; i < 6; ++i)
            total[i] += counts[i];
        std::string list;
        for (const auto& one : names)
            list += "\n    " + one;
        check(names.empty(), "%s loses %zu methods silently:%s", type, names.size(), list.c_str());
    }
    std::printf("contract: %u implemented, %u of the base device, %u reported, %u harmless, %u gaps, %u silent\n",
                total[0], total[1], total[2], total[3], total[5], total[4]);
    // An entry above that names an implemented method would hide its loss later.
    for (const auto& [type, why, selectors] : silent) {
        std::istringstream names(selectors);
        for (std::string name; names >> name;)
            check(name.back() == '*' || !class_getInstanceMethod(objc_getClass(type), sel_registerName(name.c_str())),
                  "%s implements %s, which the silent list still has", type, name.c_str());
    }
}

// The checker finds a method nobody wrote, and a call to one is counted and returns zeros.
@protocol PianoFixture
- (NSUInteger)pianoFixtureUnimplemented:(NSUInteger)value;
@end
static void fixture()
{
    unsigned counts[6]{};
    const auto names = lost("NAMDirectQueue", @protocol(PianoFixture), counts);
    check(names == std::vector<std::string>{"pianoFixtureUnimplemented:"}, "an unimplemented method is reported by name");
    auto* object = [NAMDirectObject new];
    auto* call = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:"Q@:Q"]];
    call.target = object;
    call.selector = @selector(pianoFixtureUnimplemented:);
    const auto before = directMissingSelectorCount.load();
    [object forwardInvocation:call];
    NSUInteger result = 1;
    [call getReturnValue:&result];
    check(!result && directMissingSelectorCount.load() == before + 1, "a call to it is counted and returns zero");
}

// ---- the device: limits, predicates and families

static uint64_t answer(id target, IMP method, SEL selector, char type)
{
    if (type == 'f')
        return std::bit_cast<uint32_t>(reinterpret_cast<float (*)(id, SEL)>(method)(target, selector));
    return reinterpret_cast<uint64_t (*)(id, SEL)>(method)(target, selector);
}
// _MTLDevice's own getters read the table -limits returns. Metal's descriptor checks read it too.
static void limits()
{
    static constexpr const char* names[] = {
        "linearTextureArrayAlignmentBytes", "linearTextureArrayAlignmentSlice", "maxTileBuffers", "maxTileTextures",
        "maxTileSamplers", "maxTileInlineDataSize", "maxColorAttachments", "maxVertexAttributes", "maxVertexBuffers",
        "maxVertexTextures", "maxVertexSamplers", "maxVertexInlineDataSize", "maxInterpolants", "maxFragmentBuffers",
        "maxFragmentTextures", "maxFragmentSamplers", "maxFragmentInlineDataSize", "maxComputeBuffers", "maxComputeTextures",
        "maxComputeSamplers", "maxComputeInlineDataSize", "maxTotalComputeThreadsPerThreadgroup", "maxComputeThreadgroupMemory",
        "maxLineWidth", "maxPointSize", "maxVisibilityQueryOffset", "minConstantBufferAlignmentBytes",
        "minBufferNoCopyAlignmentBytes", "maxTextureWidth1D", "maxTextureWidth2D", "maxTextureHeight2D", "maxTextureWidth3D",
        "maxTextureHeight3D", "maxTextureDepth3D", "maxTextureDimensionCube", "maxTextureLayers", "linearTextureAlignmentBytes",
        "iosurfaceTextureAlignmentBytes", "iosurfaceReadOnlyTextureAlignmentBytes", "deviceLinearTextureAlignmentBytes",
        "deviceLinearReadOnlyTextureAlignmentBytes", "maxFunctionConstantIndices", "maxComputeThreadgroupMemoryAlignmentBytes",
        "maxInterpolatedComponents", "maxTessellationFactor", "maxViewportCount",
        "maxCustomSamplePositions", "maxVertexAmplificationFactor", "maxVertexAmplificationCount", "maxTextureBufferWidth",
        "maxComputeAttributes", "maxIOCommandsInFlight", "maxConstantBufferArguments", "maxBufferLength",
    };
    Class cls = object_getClass(device);
    for (const char* name : names) {
        SEL selector = sel_registerName(name);
        Method base = class_getInstanceMethod(directDeviceBase, selector);
        if (!base)   // of a later Metal
            continue;
        char type[8];
        method_getReturnType(base, type, sizeof(type));
        const auto expected = answer(device, class_getMethodImplementation(cls, selector), selector, *type);
        const auto table = answer(device, method_getImplementation(base), selector, *type);
        check(expected == table, "%s: the device answers %llu, its limits %llu", name, expected, table);
    }
    // Those the device has no method for.
    const auto word = [](const char* name) {
        return (unsigned long long)((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName(name));
    };
    check(word("maxFramebufferStorageBits") == 8 * 128, "eight attachments of 128 bits: %llu", word("maxFramebufferStorageBits"));
    check(word("maxComputeLocalMemorySizes") == native::buffer_slots, "threadgroup memory indices: %llu", word("maxComputeLocalMemorySizes"));
    for (const char* name : {"maxIndirectBuffers", "maxIndirectTextures", "maxFenceInstances"})
        check(word(name) >= 32768, "%s is %llu", name, word(name));
    for (const char* name : {"maxArgumentBufferSamplerCount", "maxIndirectSamplers", "maxIndirectSamplersPerDevice"})
        check(word(name) == 2048, "%s is %llu", name, word(name));
    check(word("halfFPConfig") == 0xe && word("singleFPConfig") == 0x54, "floating point: %llx %llx",
          word("halfFPConfig"), word("singleFPConfig"));
}
static bool yes(const char* name) { return ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName(name)); }
static void predicates()
{
    // A predicate nobody declares is one nobody asks: a misspelling leaves the base's NO in its place.
    Methods declared;
    Protocol* protocol = protocolNamed("MTLDeviceSPI");
    collect(protocol, true, declared);
    collect(protocol, false, declared);
    unsigned count = 0;
    Method* own = class_copyMethodList(NAMDirectDeviceMethods.class, &count);
    for (unsigned i = 0; i < count; ++i) {
        const std::string name = sel_getName(method_getName(own[i]));
        char type[8];
        method_getReturnType(own[i], type, sizeof(type));
        if (*type == 'B' && (name.starts_with("supports") || name.starts_with("is") || name.starts_with("are")))
            check(declared.contains(name) || class_getInstanceMethod(directDeviceBase, sel_registerName(name.c_str())),
                  "%s is a predicate of no protocol", name.c_str());
    }
    free(own);
    check(yes("supportsFloat16InfNanFiltering"), "half textures filter infinities");
    check(yes("supportsDynamicAttributeStride") &&
          class_getInstanceMethod(NAMDirectRenderEncoder.class, @selector(setVertexBuffer:offset:attributeStride:atIndex:)),
          "dynamic strides: the predicate and the encoder agree");
    check(!yes("supportsTileShaders") && !yes("supportsImageBlocks") && ![device supportsFamily:MTLGPUFamilyApple1] &&
          ![device supportsFamily:MTLGPUFamilyApple4] && ![device supportsFamily:MTLGPUFamilyApple5],
          "no tile shaders or imageblocks, no Apple1, Apple4 or Apple5");
    check([device supportsFamily:MTLGPUFamilyMetal4] == yes("supportsMTL4CommandQueue"), "Metal 4 and its queue");
    static constexpr uint8_t family[] = {1, 2, 1, 2, 3, 1, 2, 3, 1, 2, 3, 4, 1, 2, 3, 4, 5};
    for (unsigned i = 0; i < std::size(family); ++i)
        check([device supportsFeatureSet:MTLFeatureSet(i)] == [device supportsFamily:MTLGPUFamily(1000 + family[i])],
              "feature set %u and Apple%u differ", i, family[i]);
    for (unsigned i : {0, 1, 3, 4, 5})
        check([device supportsFeatureSet:MTLFeatureSet(10000 + i)] ==
              [device supportsFamily:i == 5 ? MTLGPUFamilyMac2 : MTLGPUFamilyMac1], "feature set %u and its Mac family differ", 10000 + i);
}
static void allocated()
{
    const auto before = [device currentAllocatedSize];
    check(before == hostAllocated, "currentAllocatedSize %lu of %llu", before, hostAllocated);
    auto one = allocateMetal(4096);
    auto two = allocateMetal(65536);
    const auto submission = two;   // what a command buffer in flight holds
    check([device currentAllocatedSize] == before + 69632 && [device currentAllocatedSize] == hostAllocated, "two allocations");
    one.reset();
    two.reset();
    check([device currentAllocatedSize] == before + 65536, "one is still in use");
}

// ---- what a caller is told

@interface NSObject (MissingMethods)
- (id)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray*)functions error:(NSError**)error;
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(id)descriptor error:(NSError**)error;
- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region color:(MTLClearColor)color;
- (void)encodeStartIf:(id)buffer offset:(NSUInteger)offset comparison:(NSUInteger)comparison referenceValue:(uint32_t)value;
- (void)encodeConditionalAbortEvent:(id)event;
- (id)resourceStateCommandEncoder;
- (id)debugCommandEncoder;
- (void)setToolsDispatchBufferSPI:(NSUInteger)buffer atIndex:(NSUInteger)index;
- (void)setPointSize:(float)size;
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value;
- (void)insertSplit;
- (void)optimizeContentsForTexture:(id)texture readAccessPattern:(NSInteger)pattern readAccessor:(NSInteger)accessor;
- (void)encodeSignalEventScheduled:(id)event value:(uint64_t)value;
- (void)reflectionWithOptions:(NSUInteger)options completionHandler:(void (^)(id, NSError*))handler;
@end
static NAMDirectCommandBuffer* work()
{
    auto* made = [NAMDirectCommandBuffer new];
    made.device = device;
    return made;
}
template <class Encoder>
static Encoder* encoder(Class cls, NAMDirectCommandBuffer* commands)
{
    Encoder* made = [cls new];
    made.device = device;
    made.commandBuffer = commands;
    return made;
}
static void reasons()
{
    NSError* error = nil;
    id pipeline = [NAMDirectComputePipeline new], archive = [NAMDirectBinaryArchive new];
    check(![pipeline newComputePipelineStateWithAdditionalBinaryFunctions:@[] error:&error] &&
          [error.localizedDescription containsString:@"newComputePipelineStateWithAdditionalBinaryFunctions:error:"],
          "a pipeline that is not made has a reason: %s", error.description.UTF8String);
    check(![pipeline newComputePipelineStateWithAdditionalBinaryFunctions:@[] error:nullptr], "nobody asks for the reason");
    error = nil;
    check(![archive addTileRenderPipelineFunctionsWithDescriptor:nil error:&error] && error, "nor is an archive entry");
    __block unsigned called = 0;
    [(id)[NAMDirectFunction new] reflectionWithOptions:0 completionHandler:^(id reflection, NSError* reason) {
        called += !reflection && reason;
    }];
    check(called == 1, "the completion handler runs once, not %u times", called);

    // A command that is lost fails its command buffer, by its name.
    const auto fails = [](const char* name, auto&& send) {
        auto* commands = work();
        send(commands);
        check(commands.error && [commands.error.localizedDescription containsString:@(name)], "%s: %s", name,
              commands.error.localizedDescription.UTF8String ?: "no error");
    };
    fails("fillTexture:", [](auto* commands) {
        [(id)encoder<NAMDirectBlitEncoder>(NAMDirectBlitEncoder.class, commands)
            fillTexture:nil level:0 slice:0 region:MTLRegionMake2D(0, 0, 1, 1) color:MTLClearColorMake(1, 0, 0, 1)];
    });
    fails("encodeStartIf:", [](auto* commands) {
        [(id)encoder<NAMDirectComputeEncoder>(NAMDirectComputeEncoder.class, commands)
            encodeStartIf:nil offset:0 comparison:0 referenceValue:1];
    });
    fails("encodeConditionalAbortEvent:", [](auto* commands) { [(id)commands encodeConditionalAbortEvent:nil]; });
    fails("resourceStateCommandEncoder", [](auto* commands) { [(id)commands resourceStateCommandEncoder]; });
    fails("depth bounds", [](auto* commands) {
        [encoder<NAMDirectRenderEncoder>(NAMDirectRenderEncoder.class, commands) setDepthTestMinBound:.25f maxBound:1];
    });
    fails("vertex amplification", [](auto* commands) {
        [(id)encoder<NAMDirectRenderEncoder>(NAMDirectRenderEncoder.class, commands) setVertexAmplificationMode:0 value:2];
    });
    // State, hints and tools leave it alone.
    auto* commands = work();
    id render = encoder<NAMDirectRenderEncoder>(NAMDirectRenderEncoder.class, commands);
    id blit = encoder<NAMDirectBlitEncoder>(NAMDirectBlitEncoder.class, commands);
    id compute = encoder<NAMDirectComputeEncoder>(NAMDirectComputeEncoder.class, commands);
    const auto missing = directMissingSelectorCount.load();
    [render setDepthTestMinBound:0 maxBound:1];
    [render setVertexAmplificationMode:0 value:1];
    [render insertSplit];
    [blit optimizeContentsForTexture:nil readAccessPattern:0 readAccessor:0];
    [compute setStageInRegion:MTLRegionMake1D(0, 1)];
    check(directMissingSelectorCount.load() == missing, "hints are implemented");
    [render setPointSize:2];
    [compute setToolsDispatchBufferSPI:0 atIndex:0];
    [(id)commands debugCommandEncoder];
    check(!commands.error, "state and tools fail nothing: %s", commands.error.description.UTF8String);
}
static void scheduledSignal()
{
    auto* commands = work();
    auto* queue = [NAMDirectQueue new];     // it tells the scheduled handlers
    commands.queue = queue;
    auto* event = [NAMDirectSharedEvent new];
    event.device = device;
    [(id)commands encodeSignalEventScheduled:event value:7];
    check(!event.signaledValue, "nothing is signaled before the buffer is scheduled");
    [commands markScheduled];
    dispatch_sync([queue scheduledQueue], ^{});
    check(event.signaledValue == 7, "scheduled, the event reads %llu", event.signaledValue);
    check(commands.status == MTLCommandBufferStatusScheduled && !commands.error, "and the buffer has not completed");
}

int main()
{
    @autoreleasepool {
        directrecord::gGate = directrecord::kOff;
        gDirectDeviceState = new DirectDeviceState;
        auto& state = *gDirectDeviceState;
        state.worker = dispatch_queue_create("caps.worker", DISPATCH_QUEUE_SERIAL);
        state.callbacks = dispatch_queue_create("caps.callbacks", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
        piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        // Its constructor opens a GPU. Nothing below asks for more than the two sizes above.
        state.backend.reset(static_cast<render::MetalBackend*>(std::calloc(1, sizeof(render::MetalBackend))));
        const Class cls = directDeviceClass();
        contract();
        fixture();
        device = [[cls alloc] initWithAcceleratorPort:0];
        state.device = device;
        limits();
        predicates();
        allocated();
        reasons();
        scheduledSignal();
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        std::fflush(nullptr);
        std::_Exit(failures != 0);
    }
}
