/* SPDX-License-Identifier: MIT */
// The real frontend and AIR reader without an engine. Metal's own device answers the same libraries, and its
// reflection says what a shader may read and write. Usage: reflection ARGUMENTS LINKED TONE PRELOADED [cost [METALLIB ...]]
#include "../slim-share/fixture.mm"
#include <malloc/malloc.h>
#include <mach/mach_time.h>

// ---- what the frontend asks of the engine when it makes a pipeline

namespace piano::a830 {
static void archived(const DirectShaderArchiveAccess& archive)
{
    if (archive.contains && !archive.contains(DirectShaderKey{}))
        throw std::runtime_error("Direct binary archive miss");
    if (archive.recorded)
        *archive.recorded = DirectShaderKey{};
}
ComputePipelineInfo Engine::linked_air_info(std::span<const std::byte>, std::string_view, std::span<const FunctionConstant>,
    std::span<const LinkedAirFunction>, uint32_t, const DirectShaderArchiveAccess& archive, const DirectShaderKeySeedSlot*) const
{
    archived(archive);
    return {0, 1024, 32};
}
// A render pipeline is only its name here. Both its stages take textures from argument buffers.
int render::create_linked_pipeline(piano_render_engine*, const piano_render_pipeline_desc*, piano_render_pipeline** out,
    std::span<const LinkedAirFunction>, std::span<const LinkedAirFunction>, std::optional<uint32_t>, const DirectShaderArchiveAccess& archive)
{
    archived(archive);
    static char pipeline;
    *out = reinterpret_cast<piano_render_pipeline*>(&pipeline);
    return PIANO_RENDER_OK;
}
bool render::looks_up_textures(const piano_render_pipeline*, unsigned) { return true; }
} // namespace piano::a830
extern "C" void piano_render_pipeline_defaults(piano_render_pipeline_desc* desc) { *desc = {}; }
extern "C" void piano_render_pipeline_destroy(piano_render_pipeline*) {}

// ---- counting: every answer of the AIR reader arrives as one JSON text

static unsigned parses;
static bool absent;   // the AIR reader has no reflection to give
static size_t parsedBytes, allocations;
static uint64_t parsedTicks;
static bool allocating;
extern "C" void (*malloc_logger)(uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t);
static pthread_t counted;
static void countAllocation(uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t)
{
    if (allocating && (type & 2) && pthread_equal(counted, pthread_self()))
        ++allocations;
}
static void countParses()
{
    Method method = class_getClassMethod(NSJSONSerialization.class, @selector(JSONObjectWithData:options:error:));
    auto original = reinterpret_cast<id (*)(id, SEL, NSData*, NSJSONReadingOptions, NSError**)>(method_getImplementation(method));
    method_setImplementation(method, imp_implementationWithBlock(^id(id self, NSData* data, NSJSONReadingOptions options, NSError** error) {
        ++parses;
        parsedBytes += data.length;
        if (absent)
            return nil;
        const uint64_t start = mach_absolute_time();
        id result = original(self, @selector(JSONObjectWithData:options:error:), data, options, error);
        parsedTicks += mach_absolute_time() - start;
        return result;
    }));
}
static unsigned types;   // public descriptions of what a buffer holds
static id countNew(Class self, SEL) NS_RETURNS_RETAINED;
static id countNew(Class self, SEL)
{
    ++types;
    return [[self alloc] init];
}
static void countTypes()
{
    for (Class type : {NAMDirectStructType.class, NAMDirectPointerType.class})
        class_addMethod(object_getClass(type), @selector(new), reinterpret_cast<IMP>(countNew), "@@:");
}
static unsigned parsesOf(auto work)
{
    const unsigned before = parses;
    @autoreleasepool { work(); }
    return parses - before;
}

static unsigned checks, failures;
static bool check(bool ok, const std::string& what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
    return ok;
}

// ---- a binding, with all that Metal says about it

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static std::string text(MTLStructType*);
static std::string text(MTLTextureReferenceType* t)
{
    return t ? " texture(" + std::to_string(t.textureDataType) + "," + std::to_string(t.textureType) + "," +
               std::to_string(t.access) + "," + std::to_string(t.isDepthTexture) + ")" : "";
}
static std::string text(MTLArrayType* t);
static std::string text(MTLPointerType* t)
{
    return t ? " pointer(" + std::to_string(t.elementType) + "," + std::to_string(t.access) + "," + std::to_string(t.alignment) + "," +
               std::to_string(t.dataSize) + "," + std::to_string(t.elementIsArgumentBuffer) + text(t.elementStructType) +
               text(t.elementArrayType) + ")" : "";
}
static std::string text(MTLArrayType* t)
{
    return t ? " array(" + std::to_string(t.elementType) + "," + std::to_string(t.arrayLength) + "," + std::to_string(t.stride) + "," +
               std::to_string(t.argumentIndexStride) + text(t.elementStructType) + text(t.elementArrayType) +
               text(t.elementPointerType) + text(t.elementTextureReferenceType) + ")" : "";
}
static std::string text(MTLStructType* t)
{
    if (!t)
        return "";
    std::string out = " struct{";
    for (MTLStructMember* m in t.members)
        out += std::string(m.name.UTF8String) + "@" + std::to_string(m.offset) + ":" + std::to_string(m.dataType) + "#" +
               std::to_string(m.argumentIndex) + text(m.structType) + text(m.arrayType) + text(m.pointerType) +
               text(m.textureReferenceType) + ([t memberByName:m.name] == m ? ";" : " NOT BY NAME;");
    return out + "}";
}
static std::string text(id<MTLBinding> b)
{
    std::string out = std::string(b.name.UTF8String) + " type " + std::to_string(b.type) + " access " + std::to_string(b.access) +
        " at " + std::to_string(b.index) + (b.isUsed ? " used" : "") + (b.isArgument ? " argument" : "");
    if (b.type == MTLBindingTypeBuffer) {
        id<MTLBufferBinding> buffer = (id)b;
        out += " " + std::to_string(buffer.bufferAlignment) + "/" + std::to_string(buffer.bufferDataSize) + ":" +
               std::to_string(buffer.bufferDataType) + text(buffer.bufferStructType) + text(buffer.bufferPointerType);
    } else if (b.type == MTLBindingTypeTexture) {
        id<MTLTextureBinding> texture = (id)b;
        out += " " + std::to_string(texture.textureType) + ":" + std::to_string(texture.textureDataType) + "x" +
               std::to_string(texture.arrayLength) + (texture.isDepthTexture ? " depth" : "");
    } else if (b.type == MTLBindingTypeThreadgroupMemory) {
        id<MTLThreadgroupBinding> memory = (id)b;
        out += " " + std::to_string(memory.threadgroupMemoryAlignment) + "/" + std::to_string(memory.threadgroupMemoryDataSize);
    }
    return out;
}
static std::string text(NSArray* bindings)
{
    std::string out = bindings ? "" : "nil";
    for (id<MTLBinding> b in bindings)
        out += text(b) + "\n";
    return out;
}
static void same(const std::string& what, NSArray* got, NSArray* want)
{
    if (!check(text(got) == text(want), what))
        std::printf("  Direct\n%s\n  Metal\n%s\n", text(got).c_str(), text(want).c_str());
}

// ---- both devices

static id<MTLDevice> ours, apple;
struct Pair {
    id<MTLLibrary> ours, apple;
};
static Pair linkable;   // linked.metal
static id<MTLDynamicLibrary> toneOurs, toneApple;   // dynamic.metal
static Pair load(NSData* bytes)
{
    NSError* error = nil;
    dispatch_data_t data = dispatch_data_create(bytes.bytes, bytes.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    Pair pair{[ours newLibraryWithData:data error:&error], [apple newLibraryWithData:data error:&error]};
    if (!pair.ours || !pair.apple) {
        std::fprintf(stderr, "a library does not load: %s\n", error.description.UTF8String ?: "");
        std::exit(2);
    }
    return pair;
}
static MTLFunctionConstantValues* gates(int color, int write)
{
    auto* values = [MTLFunctionConstantValues new];
    const bool c = color > 0, w = write > 0;
    if (color >= 0)
        [values setConstantValue:&c type:MTLDataTypeBool atIndex:0];
    if (write >= 0)
        [values setConstantValue:&w type:MTLDataTypeBool withName:@"gateWrite"];
    return values;
}
static id<MTLFunction> function(id<MTLLibrary> library, NSString* name, int color, int write)
{
    NSError* error = nil;
    id<MTLFunction> result = color < 0 && write < 0 ? [library newFunctionWithName:name]
        : [library newFunctionWithName:name constantValues:gates(color, write) error:&error];
    if (!result) {
        std::fprintf(stderr, "no function %s: %s\n", name.UTF8String, error.description.UTF8String ?: "");
        std::exit(2);
    }
    return result;
}

struct Kernel {
    NSString* name;
    int color = -1, write = -1;
    NSArray<NSString*>* linked = nil;
    bool preloaded = false;
};
static MTLComputePipelineDescriptor* descriptor(id<MTLLibrary> library, const Kernel& kernel)
{
    auto* result = [MTLComputePipelineDescriptor new];
    result.computeFunction = function(library, kernel.name, kernel.color, kernel.write);
    if (kernel.linked) {
        auto* functions = [NSMutableArray array];
        for (NSString* name in kernel.linked)
            [functions addObject:[library newFunctionWithName:name] ?:
                [(library.device == ours ? linkable.ours : linkable.apple) newFunctionWithName:name]];
        auto* links = [MTLLinkedFunctions linkedFunctions];
        links.functions = functions;
        result.linkedFunctions = links;
    }
    if (kernel.preloaded)
        result.preloadedLibraries = @[library.device == ours ? toneOurs : toneApple];
    return result;
}
static std::string label(const Kernel& k)
{
    return std::string(k.name.UTF8String) + "(" + std::to_string(k.color) + "," + std::to_string(k.write) + ")";
}
static constexpr MTLPipelineOption everything = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;

struct Made {
    NAMDirectComputePipeline* pipeline;
    MTLComputePipelineReflection* reflection;
};
static Made make(MTLComputePipelineDescriptor* descriptor, MTLPipelineOption options = everything)
{
    NSError* error = nil;
    MTLComputePipelineReflection* reflection = nil;
    id made = [ours newComputePipelineStateWithDescriptor:descriptor options:options reflection:&reflection error:&error];
    check(made && !error, std::string("a pipeline: ") + (error.localizedDescription.UTF8String ?: "none"));
    return {made, reflection};
}

// Metal's reflection decides which slots a kernel only reads. A slot nobody names is not read-only.
struct Access {
    std::array<bool, native::buffer_slots> buffers{};
    std::array<bool, native::texture_slots> textures{};
    bool operator==(const Access&) const = default;
};
static Access readOnly(NSArray<id<MTLBinding>>* bindings)
{
    Access read, written;
    for (id<MTLBinding> b in bindings) {
        Access& to = b.access == MTLBindingAccessReadOnly ? read : written;
        const NSUInteger count = b.type == MTLBindingTypeTexture ? std::max<NSUInteger>([(id<MTLTextureBinding>)b arrayLength], 1) : 1;
        for (NSUInteger i = b.index; i < b.index + count; ++i) {
            if (b.type == MTLBindingTypeBuffer && i < to.buffers.size())
                to.buffers[i] = true;
            else if (b.type == MTLBindingTypeTexture && i < to.textures.size())
                to.textures[i] = true;
        }
    }
    for (size_t i = 0; i < read.buffers.size(); ++i)
        read.buffers[i] = read.buffers[i] && !written.buffers[i];
    for (size_t i = 0; i < read.textures.size(); ++i)
        read.textures[i] = read.textures[i] && !written.textures[i];
    return read;
}

// The textures Metal's reflection finds in the argument buffers a stage uses, as (buffer, offset).
using Places = std::set<std::pair<uint32_t, uint64_t>>;
static void places(Places& out, uint32_t buffer, uint64_t offset, MTLTextureReferenceType* texture, MTLStructType* record, MTLArrayType* array)
{
    if (texture)
        out.emplace(buffer, offset);
    for (MTLStructMember* m in record.members)
        places(out, buffer, offset + m.offset, m.textureReferenceType, m.structType, m.arrayType);
    for (NSUInteger i = 0; i < array.arrayLength; ++i)
        places(out, buffer, offset + i * array.stride, array.elementTextureReferenceType, array.elementStructType, array.elementArrayType);
}
static Places places(NSArray<id<MTLBinding>>* bindings)
{
    Places out;
    for (id<MTLBinding> b in bindings)
        if (b.type == MTLBindingTypeBuffer && b.isUsed)
            places(out, uint32_t(b.index), 0, nil, [(id<MTLBufferBinding>)b bufferStructType], nil);
    return out;
}
static Places places(const DirectArgumentHandles& handles)
{
    Places out;
    for (const auto& place : handles.places)
        out.emplace(place.buffer, place.offset);
    return out;
}

static const Kernel kernels[] = {
    {@"array_of_textures"}, {@"overlapping"}, {@"two_constants", 0, 0}, {@"two_constants", 0, 1}, {@"two_constants", 1, 0},
    {@"two_constants", 1, 1}, {@"nested"}, {@"linked", 0, -1, @[@"shade"]}, {@"linked", 1, -1, @[@"shade"]},
    {@"tabled", 0, -1, @[@"half_of"]}, {@"tabled", 1, -1, @[@"half_of"]},
};

static void compute(const Pair& library, std::span<const Kernel> kernels)
{
    for (const Kernel& kernel : kernels) {
        const std::string name = label(kernel);
        NSError* error = nil;
        MTLComputePipelineReflection* want = nil;
        if (![apple newComputePipelineStateWithDescriptor:descriptor(library.apple, kernel) options:everything reflection:&want error:&error]) {
            std::fprintf(stderr, "Metal refuses %s: %s\n", name.c_str(), error.description.UTF8String);
            std::exit(2);
        }
        auto* wanted = descriptor(library.ours, kernel);
        const Made made = make(wanted);
        same(name + " public reflection", made.reflection.bindings, want.bindings);
        const Access read = readOnly(want.bindings);
        check(made.pipeline->readOnlyBuffers == read.buffers, name + " buffers the kernel only reads");
        check(made.pipeline->readOnlyTextures == read.textures, name + " textures the kernel only reads");
        const Places inBuffers = places(*[made.pipeline argumentHandles]), all = places(want.bindings);
        if (!check(inBuffers == all, name + " textures in argument buffers")) {
            for (const auto& [set, who] : {std::pair(&inBuffers, "Direct"), std::pair(&all, "Metal")}) {
                std::printf("  %s:", who);
                for (const auto& [buffer, offset] : *set)
                    std::printf(" %u+%llu", buffer, offset);
                std::printf("\n");
            }
        }
        // Without an ask for reflection the access is the same, and nothing public is answered.
        const Made plain = make(wanted, MTLPipelineOptionNone);
        check(!plain.reflection && plain.pipeline->readOnlyBuffers == read.buffers && plain.pipeline->readOnlyTextures == read.textures,
              name + " the same access without reflection");
    }
}

static void once(const Pair& library, std::span<const Kernel> kernels)
{
    for (const Kernel& kernel : kernels) {
        auto* wanted = descriptor(library.ours, kernel);
        const unsigned count = parsesOf([&] { [make(wanted).pipeline argumentHandles]; });
        check(count == 1, label(kernel) + " one parse for its pipeline, reflection and argument buffers, not " + std::to_string(count));
        types = 0;
        make(wanted, MTLPipelineOptionNone);
        check(!types, label(kernel) + " no public types without reflection, not " + std::to_string(types));
    }
}

// An archive hit answers the same as a compilation, and a pipeline outlives the reflection it has none of.
static void archived(const Pair& library)
{
    auto* wanted = descriptor(library.ours, {@"nested"});
    NSError* error = nil;
    id<MTLBinaryArchive> archive = [ours newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
    const auto strict = MTLPipelineOption(everything | MTLPipelineOptionFailOnBinaryArchiveMiss);
    wanted.binaryArchives = @[archive];
    MTLComputePipelineReflection* reflection = nil;
    check(![ours newComputePipelineStateWithDescriptor:wanted options:strict reflection:&reflection error:&error] && !reflection,
          "an archive miss gives neither");
    check([archive addComputePipelineFunctionsWithDescriptor:wanted error:&error], "the archive takes the kernel");
    const Made hit = make(wanted, strict), compiled = make(wanted);
    same("an archive hit's reflection", hit.reflection.bindings, compiled.reflection.bindings);
    check(hit.pipeline && hit.pipeline->readOnlyBuffers == compiled.pipeline->readOnlyBuffers, "an archive hit's access");

    absent = true;
    const Made without = make(wanted);
    absent = false;
    check(without.pipeline && !without.reflection, "no reflection leaves the pipeline");
    check(without.pipeline->readOnlyBuffers == Access{}.buffers && without.pipeline->readOnlyTextures == Access{}.textures,
          "no reflection leaves every slot a possible write");
    check([without.pipeline argumentHandles]->incomplete, "no reflection leaves the argument buffers uninspected");
}

// The descriptor and the constants are the caller's to change once the pipeline is made.
static void snapshots(const Pair& library)
{
    auto* wanted = descriptor(library.ours, {@"linked", 1, -1, @[@"shade"]});
    const Made made = make(wanted);
    const std::string before = text(descriptor(library.ours, {@"linked", 1, -1, @[@"shade"]}) ? made.reflection.bindings : nil);
    auto* second = descriptor(library.ours, {@"overlapping"});
    const Made late = make(second);
    wanted.computeFunction = second.computeFunction = [library.ours newFunctionWithName:@"nested"];
    wanted.linkedFunctions = nil;
    check(text(made.reflection.bindings) == before, "a changed descriptor changes no reflection");
    check(text(late.reflection.bindings).find("reads") != std::string::npos, "reflection first read after the change is the old one");
    check(places(*[made.pipeline argumentHandles]).size() == 2, "a changed descriptor changes no argument buffer");
    auto* first = [made.reflection.bindings objectAtIndex:1];
    check(made.reflection.bindings[1] == first && [(id<MTLBufferBinding>)first bufferStructType] == [(id<MTLBufferBinding>)first bufferStructType],
          "a binding and its type are the same object each time");
}

static void drawn(const Pair& library)
{
    for (int color = 0; color < 2; ++color) {
        const std::string name = "draw(" + std::to_string(color) + ")";
        auto descriptor = [&](id<MTLLibrary> from) {
            auto* result = [MTLRenderPipelineDescriptor new];
            result.vertexFunction = function(from, @"draw_v", color, -1);
            result.fragmentFunction = function(from, @"draw_f", color, -1);
            result.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            for (const auto [slot, format, offset] : {std::tuple(0, MTLVertexFormatFloat3, 0), std::tuple(2, MTLVertexFormatFloat2, 12),
                                                      std::tuple(4, MTLVertexFormatFloat4, 20)}) {
                result.vertexDescriptor.attributes[slot].format = format;
                result.vertexDescriptor.attributes[slot].offset = offset;
                result.vertexDescriptor.attributes[slot].bufferIndex = 9;
            }
            result.vertexDescriptor.layouts[9].stride = 36;
            return result;
        };
        MTLRenderPipelineReflection *got = nil, *want = nil;
        NSError* error = nil;
        check([apple newRenderPipelineStateWithDescriptor:descriptor(library.apple) options:everything reflection:&want error:&error], name + " Metal");
        NAMDirectRenderPipeline* pipeline = nil;
        const unsigned count = parsesOf([&] {
            pipeline = [ours newRenderPipelineStateWithDescriptor:descriptor(library.ours) options:everything reflection:&got error:&error];
        });
        if (!check(pipeline, name + " pipeline: " + (error.localizedDescription.UTF8String ?: "")))
            continue;
        same(name + " vertex", got.vertexBindings, want.vertexBindings);
        same(name + " fragment", got.fragmentBindings, want.fragmentBindings);
        check(places(*pipeline->argumentHandles[1]) == places(want.fragmentBindings), name + " textures in argument buffers");
        check(count == 1, name + " one parse for its reflection and argument buffers, not " + std::to_string(count));
    }
}

static std::string text(MTLType* type)
{
    std::string out = std::to_string(type.dataType);
    if ([type isKindOfClass:MTLStructType.class])
        out += text((MTLStructType*)type);
    if ([type isKindOfClass:MTLPointerType.class])
        out += text((MTLPointerType*)type);
    if ([type isKindOfClass:MTLTextureReferenceType.class])
        out += text((MTLTextureReferenceType*)type);
    return out;
}
// What a function says of itself, without a pipeline.
static void functions(const Pair& library)
{
    auto describe = [](id<MTLFunction> f) {
        std::string out = std::to_string(f.functionType) + " patch " + std::to_string(f.patchType) + "/" + std::to_string(f.patchControlPointCount);
        for (NSString* key in [f.functionConstantsDictionary.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            MTLFunctionConstant* c = f.functionConstantsDictionary[key];
            out += "\nconstant " + std::string(c.name.UTF8String) + " " + std::to_string(c.type) + " " + std::to_string(c.index) + " " + std::to_string(c.required);
        }
        for (NSArray* list in @[f.vertexAttributes ?: @[], f.stageInputAttributes ?: @[]])
            for (MTLAttribute* a in list)
                out += "\nattribute " + std::string(a.name.UTF8String) + " " + std::to_string(a.attributeIndex) + " " + std::to_string(a.attributeType) +
                    " " + std::to_string(a.isActive) + std::to_string(a.isPatchData) + std::to_string(a.isPatchControlPointData);
        return out + (f.vertexAttributes ? "" : "\nno vertex attributes") + (f.stageInputAttributes ? "" : "\nno stage input");
    };
    auto compare = [](const std::string& what, const std::string& got, const std::string& want) {
        if (!check(got == want, what))
            std::printf("  Direct\n%s\n  Metal\n%s\n", got.c_str(), want.c_str());
    };
    check([[NSSet setWithArray:library.ours.functionNames] isEqual:[NSSet setWithArray:library.apple.functionNames]], "function names");
    for (NSString* name in library.apple.functionNames)
        compare(std::string(name.UTF8String) + " properties", describe([library.ours newFunctionWithName:name]), describe([library.apple newFunctionWithName:name]));
    for (int color = 0; color < 2; ++color)
        compare("specialized draw_v properties", describe(function(library.ours, @"draw_v", color, -1)), describe(function(library.apple, @"draw_v", color, -1)));

    // The library's reflection of a function it need not make. Metal has it for some builds of a library only.
    unsigned reflected = 0;
    for (NSString* name in [library.apple.functionNames arrayByAddingObject:@"missing"]) {
        MTLFunctionReflection *mine = [library.ours reflectionForFunctionWithName:name], *theirs = [library.apple reflectionForFunctionWithName:name];
        reflected += theirs != nil;
        if (theirs) {
            same(std::string(name.UTF8String) + " library reflection", mine.bindings, theirs.bindings);
            check(mine.userAnnotation == theirs.userAnnotation || [mine.userAnnotation isEqual:theirs.userAnnotation], "its annotation");
        } else if (mine) {
            check(mine.bindings && [mine isKindOfClass:MTLFunctionReflection.class], "a library reflection of Direct's own");
        }
    }
    std::printf("%u of %lu functions have a library reflection in Metal\n", reflected, library.apple.functionNames.count);

    // Core Image reads these two of a stitchable function.
    auto stitched = [](id<MTLLibrary> from) {
        auto* f = (NAMDirectFunction*)[from newFunctionWithName:@"stitched"];
        std::string out = "returns " + text(f.returnType);
        for (MTLArgument* a in f.arguments)
            out += "\n" + std::string(a.name.UTF8String) + " type " + std::to_string(a.type) + " is " +
                (((NAMDirectVisibleArgument*)a).dataTypeDescription ? text(((NAMDirectVisibleArgument*)a).dataTypeDescription) : "nothing") +
                (a.type == MTLArgumentTypeTexture ? " or" + text((id<MTLBinding>)a) : "");
        return out;
    };
    compare("a stitchable function's signature", stitched(library.ours), stitched(library.apple));
    for (NSString* name in library.apple.functionNames) {
        auto hash = [&](id<MTLLibrary> from) { return [NSData dataWithBytes:((NAMDirectFunction*)[from newFunctionWithName:name]).bitCodeHash length:32]; };
        check([hash(library.ours) isEqual:hash(library.apple)], std::string(name.UTF8String) + " bitcode hash");
    }

    // The argument encoder's own reflection is the buffer's binding.
    MTLArgument *got = nil, *want = nil;
    id<MTLArgumentEncoder> mine = [[library.ours newFunctionWithName:@"nested"] newArgumentEncoderWithBufferIndex:3 reflection:&got];
    id<MTLArgumentEncoder> theirs = [[library.apple newFunctionWithName:@"nested"] newArgumentEncoderWithBufferIndex:3 reflection:&want];
    same("an argument encoder's reflection", got ? @[got] : nil, want ? @[want] : nil);
    check(mine.encodedLength >= theirs.encodedLength && mine.alignment, "an argument encoder");
}

// What the frontend spends on a pipeline beside the engine, over the kernels of one library that need no constants.
// "none" asks for no reflection, as MPS and MLX do. "all" asks for it and for the textures in argument buffers.
static void cost(NSData* bytes, const char* name)
{
    const Pair library = load(bytes);
    static const double tick = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return double(t.numer) / t.denom / 1000; }();
    struct Sum { double us = 0, parsing = 0; size_t allocations = 0, bytes = 0; unsigned parses = 0; } sums[2];
    unsigned count = 0, unknown = 0;
    std::vector<double> each[2];
    const uint64_t end = mach_absolute_time() + uint64_t(8e6 / tick);
    for (NSString* entry in [library.ours.functionNames sortedArrayUsingSelector:@selector(compare:)]) {
        @autoreleasepool {
            id<MTLFunction> kernel = [library.ours newFunctionWithName:entry];
            if (kernel.functionType != MTLFunctionTypeKernel || kernel.functionConstantsDictionary.count || mach_absolute_time() > end)
                continue;
            auto* wanted = [MTLComputePipelineDescriptor new];
            wanted.computeFunction = kernel;
            ++count;
            unknown += !make(wanted).reflection;
            for (int all = 0; all < 2; ++all) {
                const unsigned parsesBefore = parses;
                const size_t bytesBefore = parsedBytes;
                const uint64_t ticksBefore = parsedTicks;
                double best = INFINITY;
                for (int run = 0; run < 4; ++run) {
                    @autoreleasepool {
                        allocating = run == 0;
                        const size_t before = allocations;
                        const uint64_t start = mach_absolute_time();
                        const Made made = make(wanted, all ? everything : MTLPipelineOptionNone);
                        if (all)
                            [made.pipeline argumentHandles];
                        if (run)
                            best = std::min(best, (mach_absolute_time() - start) * tick);
                        else
                            sums[all].allocations += allocations - before;
                        allocating = false;
                    }
                }
                sums[all].us += best;
                each[all].push_back(best);
                sums[all].parses += parses - parsesBefore;
                sums[all].bytes += parsedBytes - bytesBefore;
                sums[all].parsing += (parsedTicks - ticksBefore) * tick;
            }
        }
    }
    for (int all = 0; all < 2 && count; ++all) {
        std::ranges::sort(each[all]);
        const auto at = [&](double q) { return each[all][size_t(q * (count - 1))]; };
        std::printf("%s %s: %u kernels, %u without reflection, mean %.0f us, median %.0f, p95 %.0f, %.2f parses in %.0f us, %.0f bytes, %.0f allocations\n",
                    name, all ? "all " : "none", count, unknown, sums[all].us / count, at(0.5), at(0.95),
                    sums[all].parses / 4.0 / count, sums[all].parsing / 4 / count, sums[all].bytes / 4.0 / count, double(sums[all].allocations) / count);
    }
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        ours = openFixture(1);
        apple = MTLCreateSystemDefaultDevice();
        if (argc < 5 || !ours || !apple)
            return 2;
        // The archive path reaches the engine through a pointer the fixture does not fill.
        static std::aligned_storage_t<sizeof(native::Engine), alignof(native::Engine)> engine;
        gDirectDeviceState->backend->compute.reset(reinterpret_cast<native::Engine*>(&engine));
        countParses();
        countTypes();
        const Pair library = load([NSData dataWithContentsOfFile:@(argv[1])]);
        linkable = load([NSData dataWithContentsOfFile:@(argv[2])]);
        if (argc > 5) {
            counted = pthread_self();
            malloc_logger = countAllocation;
cost([NSData dataWithContentsOfFile:@(argv[1])], "arguments");
            for (int i = 6; i < argc; ++i)
                cost([NSData dataWithContentsOfFile:@(argv[i])], @(argv[i]).pathComponents[@(argv[i]).pathComponents.count - 5].UTF8String);
        } else {
            const Pair tone = load([NSData dataWithContentsOfFile:@(argv[3])]);
            const Pair preloaded = load([NSData dataWithContentsOfFile:@(argv[4])]);
            NSError* error = nil;
            toneOurs = [ours newDynamicLibrary:tone.ours error:&error];
            toneApple = [apple newDynamicLibrary:tone.apple error:&error];
            check(toneOurs && toneApple, "dynamic libraries");
            compute(library, kernels);
            const Kernel calling{@"preloaded", -1, -1, nil, true};
            compute(preloaded, {&calling, 1});
            once(library, kernels);
            once(preloaded, {&calling, 1});
            archived(library);
            snapshots(library);
            drawn(library);
            functions(library);
        }
        std::printf("%u of %u checks passed\n", checks - failures, checks);
        std::fflush(stdout);
        std::_Exit(failures ? 1 : 0);
    }
}
#pragma clang diagnostic pop
