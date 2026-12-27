/* SPDX-License-Identifier: MIT */
// What Direct's objects answer, against the protocols and the base device of the Metal this runs on. The frontend is
// real; nothing here reaches a GPU.
#import <Foundation/Foundation.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"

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

static Protocol* protocolNamed(std::string name)
{
    if (Protocol* found = objc_getProtocol(name.c_str()))
        return found;
    return name.ends_with("SPI") ? objc_getProtocol(name.substr(0, name.size() - 3).c_str()) : nil;
}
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
    check(!yes("supportsTileShaders") && !yes("supportsImageBlocks") && ![device supportsFamily:MTLGPUFamilyApple4] &&
          ![device supportsFamily:MTLGPUFamilyApple5], "no tile shaders, no Apple4 or Apple5");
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
- (void)encodeSignalEventScheduled:(id)event value:(uint64_t)value;
@end
static NAMDirectCommandBuffer* work()
{
    auto* made = [NAMDirectCommandBuffer new];
    made.device = device;
    return made;
}
static void scheduledSignal()
{
    auto* commands = work();
    auto* event = [NAMDirectSharedEvent new];
    event.device = device;
    [(id)commands encodeSignalEventScheduled:event value:7];
    check(!event.signaledValue, "nothing is signaled before the buffer is scheduled");
    [commands markScheduled];
    dispatch_sync(gDirectDeviceState->callbacks, ^{});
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
        device = [[cls alloc] initWithAcceleratorPort:0];
        state.device = device;
        limits();
        predicates();
        allocated();
        scheduledSignal();
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        std::fflush(nullptr);
        std::_Exit(failures != 0);
    }
}
