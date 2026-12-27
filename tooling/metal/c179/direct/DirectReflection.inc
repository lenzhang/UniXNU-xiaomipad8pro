/* SPDX-License-Identifier: MIT */
#include "compiler.h"

struct NAMDirectReflectionAttrSpec {
    uint32_t attribute_index;
    uint32_t format;
    uint32_t offset;
    uint32_t buffer_index;
};

struct NAMDirectReflectionLayoutSpec {
    uint32_t buffer_index;
    uint64_t stride;
    uint32_t step_function;
    uint32_t step_rate;
};

extern "C" {
bool piano_nam_air_function_reflection(const PianoNamAirLibrary*, const void*, size_t, const char*,
                                       void*, void (*)(void*, const void*, size_t));
bool piano_nam_air_function_properties(const PianoNamAirLibrary*, const void*, size_t, const char*,
                                       bool, const struct piano_direct_function_constant*, size_t,
                                       void*, void (*)(void*, const void*, size_t));
bool piano_nam_air_stage_reflection(const PianoNamAirLibrary*, const void*, size_t, const char*,
                                    const struct piano_direct_function_constant*, size_t,
                                    void*, void (*)(void*, const void*, size_t));
bool piano_nam_air_compute_pipeline_reflection(const PianoNamAirLibrary*, const void*, size_t, const char*,
                                               const struct piano_direct_function_constant*, size_t,
                                               const struct piano_direct_linked_function*, size_t, uint32_t,
                                               const NAMDirectReflectionAttrSpec*, size_t,
                                               const NAMDirectReflectionLayoutSpec*, size_t,
                                               uint32_t, uint32_t,
                                               void*, void (*)(void*, const void*, size_t));
bool piano_nam_air_render_pipeline_reflection(const PianoNamAirLibrary*, const void*, size_t, const char*,
                                              const struct piano_direct_function_constant*, size_t,
                                              const struct piano_direct_linked_function*, size_t, uint32_t,
                                              const PianoNamAirLibrary*, const void*, size_t, const char*,
                                              const struct piano_direct_function_constant*, size_t,
                                              const struct piano_direct_linked_function*, size_t, uint32_t,
                                              const NAMDirectReflectionAttrSpec*, size_t,
                                              const NAMDirectReflectionLayoutSpec*, size_t,
                                              void*, void (*)(void*, const void*, size_t), char*, size_t);
}

@class NAMDirectStructType, NAMDirectArrayType, NAMDirectPointerType, NAMDirectTextureReferenceType;

@interface NAMDirectTextureReferenceType : MTLTextureReferenceType {
@public
    MTLDataType _textureDataType;
    MTLTextureType _textureType;
    MTLBindingAccess _access;
    BOOL _depthTexture;
}
@end

@interface NAMDirectPointerType : MTLPointerType {
@public
    MTLDataType _elementType;
    MTLBindingAccess _access;
    NSUInteger _alignment;
    NSUInteger _dataSize;
    BOOL _elementIsArgumentBuffer;
    NAMDirectStructType* _elementStructType;
    NAMDirectArrayType* _elementArrayType;
}
@end

@interface NAMDirectArrayType : MTLArrayType {
@public
    MTLDataType _elementType;
    NSUInteger _arrayLength;
    NSUInteger _stride;
    NSUInteger _argumentIndexStride;
    NAMDirectStructType* _elementStructType;
    NAMDirectArrayType* _elementArrayType;
    NAMDirectPointerType* _elementPointerType;
    NAMDirectTextureReferenceType* _elementTextureReferenceType;
}
@end

@interface NAMDirectStructMember : MTLStructMember {
@public
    NSString* _memberName;
    NSUInteger _offset;
    MTLDataType _dataType;
    NSUInteger _argumentIndex;
    NAMDirectStructType* _structType;
    NAMDirectArrayType* _arrayType;
    NAMDirectPointerType* _pointerType;
    NAMDirectTextureReferenceType* _textureReferenceType;
}
@end

@interface NAMDirectStructType : MTLStructType {
@public
    NSArray<NAMDirectStructMember*>* _members;
    NSDictionary<NSString*, NAMDirectStructMember*>* _byName;
}
@end

@implementation NAMDirectTextureReferenceType
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return _textureDataType; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLBindingAccess)access { return _access; }
- (BOOL)isDepthTexture { return _depthTexture; }
@end

@implementation NAMDirectPointerType
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return _elementType; }
- (MTLBindingAccess)access { return _access; }
- (NSUInteger)alignment { return _alignment; }
- (NSUInteger)dataSize { return _dataSize; }
- (BOOL)elementIsArgumentBuffer { return _elementIsArgumentBuffer; }
- (MTLStructType*)elementStructType { return _elementStructType; }
- (MTLArrayType*)elementArrayType { return _elementArrayType; }
@end

@implementation NAMDirectArrayType
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType { return _elementType; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (NSUInteger)stride { return _stride; }
- (NSUInteger)argumentIndexStride { return _argumentIndexStride; }
- (MTLStructType*)elementStructType { return _elementStructType; }
- (MTLArrayType*)elementArrayType { return _elementArrayType; }
- (MTLPointerType*)elementPointerType { return _elementPointerType; }
- (MTLTextureReferenceType*)elementTextureReferenceType { return _elementTextureReferenceType; }
@end

@implementation NAMDirectStructMember
- (NSString*)name { return _memberName; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (NSUInteger)argumentIndex { return _argumentIndex; }
- (MTLStructType*)structType { return _structType; }
- (MTLArrayType*)arrayType { return _arrayType; }
- (MTLPointerType*)pointerType { return _pointerType; }
- (MTLTextureReferenceType*)textureReferenceType { return _textureReferenceType; }
@end

@implementation NAMDirectStructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember*>*)members { return _members; }
- (MTLStructMember*)memberByName:(NSString*)name
{
    return name ? _byName[name] : nil;
}
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface NAMDirectArgument : MTLArgument {
@public
    piano_direct_reflected_binding binding;
    NSString* argumentName;
    NAMDirectFunction* sourceFunction;
    NAMDirectStructType* structType;
    NAMDirectPointerType* pointerType;
}
@end

@implementation NAMDirectArgument
- (NSString*)name { return argumentName; }
- (MTLArgumentType)type { return MTLArgumentType(binding.type); }
- (MTLBindingAccess)access { return MTLBindingAccess(binding.access); }
- (NSUInteger)index { return binding.index; }
- (BOOL)isActive { return binding.used; }
- (BOOL)isUsed { return binding.used; }
- (BOOL)isArgument { return binding.argument; }
- (NSUInteger)bufferAlignment { return binding.alignment; }
- (NSUInteger)bufferDataSize { return binding.data_size; }
- (MTLDataType)bufferDataType { return MTLDataType(binding.data_type); }
- (MTLStructType*)bufferStructType { return structType; }
- (MTLPointerType*)bufferPointerType { return pointerType; }
- (NSUInteger)threadgroupMemoryAlignment { return binding.alignment; }
- (NSUInteger)threadgroupMemoryDataSize { return binding.data_size; }
- (MTLTextureType)textureType { return MTLTextureType(binding.texture_type); }
- (MTLDataType)textureDataType { return MTLDataType(binding.data_type); }
- (BOOL)isDepthTexture { return binding.depth; }
- (NSUInteger)arrayLength { return std::max<NSUInteger>(binding.array_length, 1u); }
@end

@interface NAMDirectBufferArgument : NAMDirectArgument
@end
@implementation NAMDirectBufferArgument
@end

@interface NAMDirectTextureArgument : NAMDirectArgument
@end
@implementation NAMDirectTextureArgument
@end

@interface NAMDirectThreadgroupArgument : NAMDirectArgument
@end
@implementation NAMDirectThreadgroupArgument
@end

static void directRegisterReflectionProtocols()
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        class_addProtocol(NAMDirectArgument.class, @protocol(MTLBinding));
        class_addProtocol(NAMDirectBufferArgument.class, @protocol(MTLBufferBinding));
        class_addProtocol(NAMDirectTextureArgument.class, @protocol(MTLTextureBinding));
        class_addProtocol(NAMDirectThreadgroupArgument.class, @protocol(MTLThreadgroupBinding));
    });
}

@interface NAMDirectComputeReflection : MTLComputePipelineReflection
@property(nonatomic,copy) NSArray<NAMDirectArgument*>* entries;
@end

@implementation NAMDirectComputeReflection
- (NSArray<MTLArgument*>*)arguments { return _entries; }
- (NSArray<id<MTLBinding>>*)bindings { return (NSArray*)_entries; }
- (NSDictionary*)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0; }
- (NSData*)pluginReturnData { return nil; }
@end

// OpenGL's renderer asks a pipeline's reflection for the GL code generator's return data per stage
// (MTLRenderPipelineReflectionInternal's vertexPluginReturnData / fragmentPluginReturnData): a property list
// with the texture and sampler bindings of the variant the stage was built from, nil for a Metal function.
@interface NAMDirectRenderReflection : MTLRenderPipelineReflection
@property(nonatomic,copy) NSArray<NAMDirectArgument*>* vertexEntries;
@property(nonatomic,copy) NSArray<NAMDirectArgument*>* fragmentEntries;
@property(nonatomic,copy) NSData* vertexPluginReturnData;
@property(nonatomic,copy) NSData* fragmentPluginReturnData;
@end

@implementation NAMDirectRenderReflection
- (NSArray<MTLArgument*>*)vertexArguments { return _vertexEntries; }
- (NSArray<MTLArgument*>*)fragmentArguments { return _fragmentEntries; }
// MTLRenderPipelineReflectionSPI, both read by OpenGL's renderer for every pipeline it builds
// (createMapping): the instruction count per stage (MTLPipelinePerformanceKeyVertexShader /
// FragmentShader -> InstructionCount) and the pipeline's usage flags. Neither is produced by this
// translation: no statistics (an empty dictionary reads as zero instructions) and no flag set.
- (NSDictionary*)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0; }
- (NSArray<MTLArgument*>*)tileArguments { return nil; }
- (NSArray<id<MTLBinding>>*)vertexBindings { return (NSArray*)_vertexEntries; }
- (NSArray<id<MTLBinding>>*)fragmentBindings { return (NSArray*)_fragmentEntries; }
- (NSArray<id<MTLBinding>>*)tileBindings { return @[]; }
- (NSArray<id<MTLBinding>>*)objectBindings { return @[]; }
- (NSArray<id<MTLBinding>>*)meshBindings { return @[]; }
@end
#pragma clang diagnostic pop

static uint64_t directJsonU64(NSDictionary* dict, NSString* key)
{
    NSNumber* value = [dict isKindOfClass:NSDictionary.class] ? dict[key] : nil;
    return [value isKindOfClass:NSNumber.class] ? value.unsignedLongLongValue : 0;
}

static BOOL directJsonBool(NSDictionary* dict, NSString* key)
{
    NSNumber* value = [dict isKindOfClass:NSDictionary.class] ? dict[key] : nil;
    return [value isKindOfClass:NSNumber.class] ? value.boolValue : NO;
}

static NAMDirectStructType* directBuildStructType(NSDictionary* json);
static NAMDirectArrayType* directBuildArrayType(NSDictionary* json);
static NAMDirectPointerType* directBuildPointerType(NSDictionary* json);
static NAMDirectTextureReferenceType* directBuildTextureReferenceType(NSDictionary* json);

static NAMDirectTextureReferenceType* directBuildTextureReferenceType(NSDictionary* json)
{
    if (![json isKindOfClass:NSDictionary.class])
        return nil;
    auto* type = [NAMDirectTextureReferenceType new];
    type->_textureDataType = MTLDataType(directJsonU64(json, @"dataType"));
    type->_textureType = MTLTextureType(directJsonU64(json, @"textureType"));
    type->_access = MTLBindingAccess(directJsonU64(json, @"access"));
    type->_depthTexture = directJsonBool(json, @"depth");
    return type;
}

static NAMDirectPointerType* directBuildPointerType(NSDictionary* json)
{
    if (![json isKindOfClass:NSDictionary.class])
        return nil;
    auto* type = [NAMDirectPointerType new];
    type->_elementType = MTLDataType(directJsonU64(json, @"elementType"));
    type->_access = MTLBindingAccess(directJsonU64(json, @"access"));
    type->_alignment = NSUInteger(directJsonU64(json, @"alignment"));
    type->_dataSize = NSUInteger(directJsonU64(json, @"size"));
    type->_elementIsArgumentBuffer = directJsonBool(json, @"argumentBuffer");
    type->_elementStructType = directBuildStructType(json[@"struct"]);
    type->_elementArrayType = directBuildArrayType(json[@"array"]);
    return type;
}

static NAMDirectArrayType* directBuildArrayType(NSDictionary* json)
{
    if (![json isKindOfClass:NSDictionary.class])
        return nil;
    auto* type = [NAMDirectArrayType new];
    type->_elementType = MTLDataType(directJsonU64(json, @"elementType"));
    type->_arrayLength = NSUInteger(directJsonU64(json, @"length"));
    type->_stride = NSUInteger(directJsonU64(json, @"stride"));
    type->_argumentIndexStride = NSUInteger(directJsonU64(json, @"argumentIndexStride"));
    type->_elementStructType = directBuildStructType(json[@"struct"]);
    type->_elementArrayType = directBuildArrayType(json[@"array"]);
    type->_elementPointerType = directBuildPointerType(json[@"pointer"]);
    type->_elementTextureReferenceType = directBuildTextureReferenceType(json[@"texture"]);
    return type;
}

static NAMDirectStructType* directBuildStructType(NSDictionary* json)
{
    if (![json isKindOfClass:NSDictionary.class])
        return nil;
    NSArray* rawMembers = json[@"members"];
    if (![rawMembers isKindOfClass:NSArray.class])
        return nil;
    auto* members = [NSMutableArray<NAMDirectStructMember*> arrayWithCapacity:rawMembers.count];
    auto* byName = [NSMutableDictionary<NSString*, NAMDirectStructMember*> dictionaryWithCapacity:rawMembers.count];
    for (NSDictionary* m in rawMembers) {
        if (![m isKindOfClass:NSDictionary.class])
            continue;
        auto* member = [NAMDirectStructMember new];
        NSString* name = m[@"name"];
        member->_memberName = [name isKindOfClass:NSString.class] ? [name copy] : @"";
        member->_offset = NSUInteger(directJsonU64(m, @"offset"));
        member->_dataType = MTLDataType(directJsonU64(m, @"dataType"));
        member->_argumentIndex = NSUInteger(directJsonU64(m, @"argumentIndex"));
        member->_structType = directBuildStructType(m[@"struct"]);
        member->_arrayType = directBuildArrayType(m[@"array"]);
        member->_pointerType = directBuildPointerType(m[@"pointer"]);
        member->_textureReferenceType = directBuildTextureReferenceType(m[@"texture"]);
        [members addObject:member];
        if (member->_memberName)
            byName[member->_memberName] = member;
    }
    auto* type = [NAMDirectStructType new];
    type->_members = [members copy];
    type->_byName = [byName copy];
    return type;
}

static NSArray<NAMDirectArgument*>* directBuildReflectionArguments(NSArray* rawBindings, NAMDirectFunction* sourceFunction)
{
    directRegisterReflectionProtocols();
    if (![rawBindings isKindOfClass:NSArray.class])
        return @[];
    auto* result = [NSMutableArray<NAMDirectArgument*> arrayWithCapacity:rawBindings.count];
    for (NSDictionary* b in rawBindings) {
        if (![b isKindOfClass:NSDictionary.class])
            continue;
        const uint32_t kind = uint32_t(directJsonU64(b, @"type"));
        NAMDirectArgument* arg = nil;
        switch (kind) {
        case MTLBindingTypeBuffer:
            arg = [NAMDirectBufferArgument new];
            break;
        case MTLBindingTypeThreadgroupMemory:
            arg = [NAMDirectThreadgroupArgument new];
            break;
        case MTLBindingTypeTexture:
            arg = [NAMDirectTextureArgument new];
            break;
        default:
            arg = [NAMDirectArgument new];
            break;
        }
        NSString* name = b[@"name"];
        arg->argumentName = [name isKindOfClass:NSString.class] ? [name copy] : @"";
        arg->sourceFunction = sourceFunction;
        arg->binding = {};
        arg->binding.type = kind;
        arg->binding.access = uint32_t(directJsonU64(b, @"access"));
        arg->binding.index = uint32_t(directJsonU64(b, @"index"));
        arg->binding.used = bool(directJsonBool(b, @"used"));
        arg->binding.argument = bool(directJsonBool(b, @"argument"));
        arg->binding.array_length = 1;

        if (NSDictionary* buf = b[@"buffer"]; [buf isKindOfClass:NSDictionary.class]) {
            arg->binding.alignment = directJsonU64(buf, @"alignment");
            arg->binding.data_size = directJsonU64(buf, @"size");
            arg->binding.data_type = uint32_t(directJsonU64(buf, @"dataType"));
            arg->structType = directBuildStructType(buf[@"struct"]);
            arg->pointerType = directBuildPointerType(buf[@"pointer"]);
        } else if (NSDictionary* tg = b[@"threadgroup"]; [tg isKindOfClass:NSDictionary.class]) {
            arg->binding.alignment = directJsonU64(tg, @"alignment");
            arg->binding.data_size = directJsonU64(tg, @"size");
        } else if (NSDictionary* tex = b[@"texture"]; [tex isKindOfClass:NSDictionary.class]) {
            arg->binding.texture_type = uint32_t(directJsonU64(tex, @"textureType"));
            arg->binding.data_type = uint32_t(directJsonU64(tex, @"dataType"));
            arg->binding.depth = bool(directJsonBool(tex, @"depth"));
            arg->binding.array_length = uint32_t(std::max<uint64_t>(directJsonU64(tex, @"arrayLength"), 1));
        }
        [result addObject:arg];
    }
    return [result copy];
}

static NSDictionary* directDecodeReflectionJson(const void* bytes, size_t length)
{
    if (!bytes || !length)
        return nil;
    NSData* data = [NSData dataWithBytesNoCopy:const_cast<void*>(bytes) length:length freeWhenDone:NO];
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [object isKindOfClass:NSDictionary.class] ? (NSDictionary*)object : nil;
}

struct DirectReflectionStageWire {
    std::vector<piano_direct_function_constant> constants;
    std::vector<std::vector<piano_direct_function_constant>> linkConstantStorage;
    std::vector<piano_direct_linked_function> links;

    static std::vector<piano_direct_function_constant> packConstants(const std::vector<native::FunctionConstant>& values)
    {
        std::vector<piano_direct_function_constant> out;
        out.reserve(values.size());
        for (const auto& v : values) {
            out.push_back({v.index, v.metal_data_type,
                           reinterpret_cast<const uint8_t*>(v.bytes.data()), v.bytes.size(),
                           v.name.data(), v.name.size()});
        }
        return out;
    }

    void build(NAMDirectFunction* fn, MTLLinkedFunctions* linked, NSArray* preloaded,
               std::vector<native::FunctionConstant>& fnConstantOwner)
    {
        if (!fn)
            return;
        fnConstantOwner = computeConstants(fn);
        constants = packConstants(fnConstantOwner);

        std::vector<std::vector<native::FunctionConstant>> rawLinkConsts;
        auto countFns = (linked ? linked.functions.count : 0) +
                        (linked ? linked.privateFunctions.count : 0) +
                        (linked ? linked.binaryFunctions.count : 0);
        rawLinkConsts.reserve(countFns);
        linkConstantStorage.reserve(countFns);
        links.reserve(countFns + preloaded.count + fn.dependencies.count);

        auto appendGroup = [&](NSArray* group, uint32_t visibility) {
            for (NAMDirectFunction* item in group) {
                const auto& raw = rawLinkConsts.emplace_back(computeConstants(item));
                const auto& packed = linkConstantStorage.emplace_back(packConstants(raw));
                NSData* libBytes = item.libraryBytes;
                links.push_back({
                    static_cast<const uint8_t*>(libBytes.bytes),
                    libBytes.length,
                    (item.entryName ?: item.name).UTF8String,
                    item.entryName ? item.name.UTF8String : nullptr,
                    packed.data(),
                    packed.size(),
                    visibility,
                });
            }
        };
        if (linked) {
            appendGroup(linked.functions, 0);
            appendGroup(linked.privateFunctions, 1);
            appendGroup(linked.binaryFunctions, 2);
        }
        auto appendDylibs = [&](NSArray* libs) {
            for (NAMDirectDynamicLibrary* lib in libs) {
                NSData* libBytes = lib.bytes;
                links.push_back({
                    static_cast<const uint8_t*>(libBytes.bytes),
                    libBytes.length,
                    lib.installName.UTF8String,
                    nullptr,
                    nullptr,
                    0,
                    3,
                });
            }
        };
        appendDylibs(preloaded);
        appendDylibs(fn.dependencies);
    }
};

static char kDirectFnRefBindingsKey, kDirectFnRefAnnotationKey;

static Class directFunctionReflectionClass()
{
    static Class cls = Nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = objc_getClass("MTLFunctionReflection") ?: NSObject.class;
        Class allocated = objc_allocateClassPair(base, "NAMDirectFunctionReflection", 0);
        if (!allocated)
            return;
        auto bindingsImp = imp_implementationWithBlock(^id(id self) {
            return objc_getAssociatedObject(self, &kDirectFnRefBindingsKey);
        });
        auto annotationImp = imp_implementationWithBlock(^id(id self) {
            return objc_getAssociatedObject(self, &kDirectFnRefAnnotationKey);
        });
        class_addMethod(allocated, @selector(bindings), bindingsImp, "@@:");
        class_addMethod(allocated, @selector(userAnnotation), annotationImp, "@@:");
        objc_registerClassPair(allocated);
        cls = allocated;
    });
    return cls;
}

static id directLibraryFunctionReflection(NAMDirectLibrary* library, NSString* name)
{
    if (!library || !name.length)
        return nil;
    NSData* bytes = library.bytes;
    __strong NSDictionary* decoded = nil;
    if (!piano_nam_air_function_reflection(
            library.parsedAIR.get(), bytes.bytes, bytes.length, name.UTF8String,
            &decoded, [](void* ctx, const void* ptr, size_t len) {
                *static_cast<__strong NSDictionary**>(ctx) = directDecodeReflectionJson(ptr, len);
            }) || !decoded)
        return nil;
    Class cls = directFunctionReflectionClass();
    if (!cls)
        return nil;
    NAMDirectFunction* fn = (NAMDirectFunction*)[library newFunctionWithName:name];
    NSArray<NAMDirectArgument*>* bindings = directBuildReflectionArguments(decoded[@"bindings"], fn);
    id reflection = [cls new];
    if (bindings.count)
        objc_setAssociatedObject(reflection, &kDirectFnRefBindingsKey, bindings, OBJC_ASSOCIATION_COPY_NONATOMIC);
    if (NSString* annotation = decoded[@"userAnnotation"]; [annotation isKindOfClass:NSString.class])
        objc_setAssociatedObject(reflection, &kDirectFnRefAnnotationKey, annotation, OBJC_ASSOCIATION_COPY_NONATOMIC);
    return reflection;
}

static NSArray<NAMDirectArgument*>* directFunctionStageReflection(NAMDirectFunction* function)
{
    if (!function)
        return @[];
    NSData* library = function.libraryBytes;
    const auto values = computeConstants(function);
    const auto constants = DirectReflectionStageWire::packConstants(values);
    __strong NSDictionary* decoded = nil;
    if (!piano_nam_air_stage_reflection(
            function.parsedAIR.get(), library.bytes, library.length,
            (function.entryName ?: function.name).UTF8String,
            constants.data(), constants.size(),
            &decoded, [](void* ctx, const void* ptr, size_t len) {
                *static_cast<__strong NSDictionary**>(ctx) = directDecodeReflectionJson(ptr, len);
            }) || !decoded)
        return @[];
    return directBuildReflectionArguments(decoded[@"bindings"], function);
}

// Where a function finds textures in its argument buffers: the statistics read these handles, and only these.
struct DirectArgumentHandles {
    static constexpr size_t most = 64;
    // A pointer to records has a reflected pointee size but no element count.
    // Only its bound view can supply an upper bound, at commit or replay.
    struct Place { uint32_t buffer; uint64_t offset; uint64_t stride = 0; };
    std::vector<Place> places;
    uint32_t pointers = 0;   // to argument buffers with textures behind another one
    bool incomplete = false;   // reflection or diagnostics left a region uninspected

    // One texture, struct or array at `offset`; the arguments are what reflection holds for it, all but one nil.
    void add(uint32_t buffer, uint64_t offset, NAMDirectTextureReferenceType* texture, NAMDirectStructType* record,
             NAMDirectArrayType* array, NAMDirectPointerType* pointer)
    {
        if (texture) {
            if (places.size() < most)
                places.push_back({buffer, offset});
            else
                incomplete = true;
        } else if (record) {
            for (NAMDirectStructMember* one in record->_members) {
                if (one->_offset > UINT64_MAX - offset) {
                    incomplete = true;
                    continue;
                }
                add(buffer, offset + one->_offset, one->_textureReferenceType, one->_structType, one->_arrayType, one->_pointerType);
            }
        } else if (array) {
            for (NSUInteger i = 0; i < array->_arrayLength; ++i) {
                const auto before = places.size() + pointers;
                if (i && (!array->_stride || i > (UINT64_MAX - offset) / array->_stride || places.size() >= most)) {
                    incomplete = true;
                    break;
                }
                add(buffer, offset + i * array->_stride, array->_elementTextureReferenceType, array->_elementStructType,
                    array->_elementArrayType, array->_elementPointerType);
                if (places.size() + pointers == before)
                    break;   // an element holds none
            }
        } else if (pointer) {
            DirectArgumentHandles behind;
            behind.add(0, 0, nil, pointer->_elementStructType, pointer->_elementArrayType, nil);
            pointers += !behind.places.empty() || behind.pointers || behind.incomplete;
        }
    }
};
static std::shared_ptr<const DirectArgumentHandles> directArgumentHandles(NAMDirectFunction* function)
{
    auto result = std::make_shared<DirectArgumentHandles>();
    for (NAMDirectArgument* argument in directFunctionStageReflection(function)) {
        if (argument->binding.type != MTLBindingTypeBuffer || !argument->binding.used)
            continue;
        if (argument->binding.index >= native::buffer_slots) {
            result->incomplete = true;
            continue;
        }
        auto* pointer = argument->pointerType;
        const size_t first = result->places.size();
        result->add(argument->binding.index, 0, nil, argument->structType ?: (pointer ? pointer->_elementStructType : nil),
                    pointer ? pointer->_elementArrayType : nil, nil);
        if (pointer && pointer->_elementStructType) {
            for (size_t i = first; i < result->places.size(); ++i) {
                auto& place = result->places[i];
                if (pointer->_dataSize < sizeof(uint64_t) || place.offset > pointer->_dataSize - sizeof(uint64_t))
                    result->incomplete = true;
                else
                    place.stride = pointer->_dataSize;
            }
        }
    }
    // Both callers already know the stage uses the image table. An empty
    // result (including failed reflection) cannot establish zero lookups.
    if (result->places.empty() && !result->pointers)
        result->incomplete = true;
    return result;
}

static NAMDirectComputeReflection* directComputePipelineReflection(MTLComputePipelineDescriptor* descriptor)
{
    auto* function = (NAMDirectFunction*)descriptor.computeFunction;
    if (!function)
        return nil;
    std::vector<native::FunctionConstant> fnConstantOwner;
    DirectReflectionStageWire wire;
    wire.build(function, descriptor.linkedFunctions, descriptor.preloadedLibraries, fnConstantOwner);

    std::vector<NAMDirectReflectionAttrSpec> attrs;
    std::vector<NAMDirectReflectionLayoutSpec> layouts;
    uint32_t indexType = 0;
    uint32_t indexBufferIndex = 0;
    if (MTLStageInputOutputDescriptor* sid = descriptor.stageInputDescriptor) {
        indexType = uint32_t(sid.indexType);
        indexBufferIndex = uint32_t(sid.indexBufferIndex);
        std::array<bool, 31> referenced{};
        for (uint32_t i = 0; i < 31; ++i) {
            MTLAttributeDescriptor* a = sid.attributes[i];
            if (a && a.format != MTLAttributeFormatInvalid) {
                attrs.push_back({i, uint32_t(a.format), uint32_t(a.offset), uint32_t(a.bufferIndex)});
                if (a.bufferIndex < referenced.size())
                    referenced[a.bufferIndex] = true;
            }
        }
        for (uint32_t b = 0; b < 31; ++b) {
            MTLBufferLayoutDescriptor* l = sid.layouts[b];
            if (!l)
                continue;
            const bool isUnset = (l.stride == 0 && l.stepFunction == MTLStepFunctionPerVertex && l.stepRate == 1);
            if (!isUnset || referenced[b]) {
                const uint64_t stride = (l.stride == MTLBufferLayoutStrideDynamic) ? UINT64_MAX : uint64_t(l.stride);
                layouts.push_back({b, stride, uint32_t(l.stepFunction), uint32_t(l.stepRate)});
            }
        }
    }

    NSData* libBytes = function.libraryBytes;
    const uint32_t maxDepth = uint32_t(std::clamp<NSUInteger>(descriptor.maxCallStackDepth, 1, UINT32_MAX));
    __strong NSDictionary* decoded = nil;
    if (!piano_nam_air_compute_pipeline_reflection(
            function.parsedAIR.get(), libBytes.bytes, libBytes.length,
            (function.entryName ?: function.name).UTF8String,
            wire.constants.data(), wire.constants.size(),
            wire.links.data(), wire.links.size(), maxDepth,
            attrs.data(), attrs.size(),
            layouts.data(), layouts.size(),
            indexType, indexBufferIndex,
            &decoded, [](void* ctx, const void* ptr, size_t len) {
                *static_cast<__strong NSDictionary**>(ctx) = directDecodeReflectionJson(ptr, len);
            }) || !decoded)
        return nil;

    auto* reflection = [NAMDirectComputeReflection new];
    reflection.entries = directBuildReflectionArguments(decoded[@"bindings"], function);
    return reflection;
}

static NAMDirectRenderReflection* directRenderPipelineReflection(MTLRenderPipelineDescriptor* descriptor,
                                                                 std::string& note)
{
    auto* vs = (NAMDirectFunction*)descriptor.vertexFunction;
    if (!vs)
        return nil;
    auto* fs = (NAMDirectFunction*)descriptor.fragmentFunction;

    std::vector<native::FunctionConstant> vsConstOwner, fsConstOwner;
    DirectReflectionStageWire vsWire, fsWire;
    vsWire.build(vs, descriptor.vertexLinkedFunctions, descriptor.vertexPreloadedLibraries, vsConstOwner);
    if (fs)
        fsWire.build(fs, descriptor.fragmentLinkedFunctions, descriptor.fragmentPreloadedLibraries, fsConstOwner);

    std::vector<NAMDirectReflectionAttrSpec> attrs;
    std::vector<NAMDirectReflectionLayoutSpec> layouts;
    if (MTLVertexDescriptor* vd = descriptor.vertexDescriptor) {
        std::array<bool, 31> referenced{};
        for (uint32_t i = 0; i < 31; ++i) {
            MTLVertexAttributeDescriptor* a = vd.attributes[i];
            if (a && a.format != MTLVertexFormatInvalid) {
                attrs.push_back({i, uint32_t(a.format), uint32_t(a.offset), uint32_t(a.bufferIndex)});
                if (a.bufferIndex < referenced.size())
                    referenced[a.bufferIndex] = true;
            }
        }
        for (uint32_t b = 0; b < 31; ++b) {
            MTLVertexBufferLayoutDescriptor* l = vd.layouts[b];
            // Only buffers referenced by attributes contribute vertex descriptor reflection.
            if (!l || !referenced[b])
                continue;
            const uint64_t stride = l.stride == MTLBufferLayoutStrideDynamic ? UINT64_MAX : uint64_t(l.stride);
            layouts.push_back({b, stride, uint32_t(l.stepFunction), uint32_t(l.stepRate)});
        }
    }

    NSData* vsBytes = vs.libraryBytes;
    NSData* fsBytes = fs ? fs.libraryBytes : nil;
    const uint32_t vsDepth = uint32_t(std::clamp<NSUInteger>(descriptor.maxVertexCallStackDepth, 1, UINT32_MAX));
    const uint32_t fsDepth = uint32_t(std::clamp<NSUInteger>(descriptor.maxFragmentCallStackDepth, 1, UINT32_MAX));

    __strong NSDictionary* decoded = nil;
    char cause[1024] = "";
    const bool reflected = piano_nam_air_render_pipeline_reflection(
            vs.parsedAIR.get(), vsBytes.bytes, vsBytes.length,
            (vs.entryName ?: vs.name).UTF8String,
            vsWire.constants.data(), vsWire.constants.size(),
            vsWire.links.data(), vsWire.links.size(), vsDepth,
            fs ? fs.parsedAIR.get() : nullptr,
            fsBytes ? fsBytes.bytes : nullptr,
            fsBytes ? fsBytes.length : 0,
            fs ? (fs.entryName ?: fs.name).UTF8String : nullptr,
            fsWire.constants.data(), fsWire.constants.size(),
            fsWire.links.data(), fsWire.links.size(), fsDepth,
            attrs.data(), attrs.size(),
            layouts.data(), layouts.size(),
            &decoded, [](void* ctx, const void* ptr, size_t len) {
                *static_cast<__strong NSDictionary**>(ctx) = directDecodeReflectionJson(ptr, len);
            }, cause, sizeof(cause));
    if (cause[0])
        note = cause;
    if (!reflected || !decoded)
        return nil;

    auto* reflection = [NAMDirectRenderReflection new];
    reflection.vertexEntries = directBuildReflectionArguments(decoded[@"vertex"], vs);
    reflection.fragmentEntries = directBuildReflectionArguments(decoded[@"fragment"], fs);
    if ([vs isKindOfClass:NAMDirectGLFunction.class])
        reflection.vertexPluginReturnData = ((NAMDirectGLFunction*)vs).glPluginReturn;
    if ([fs isKindOfClass:NAMDirectGLFunction.class])
        reflection.fragmentPluginReturnData = ((NAMDirectGLFunction*)fs).glPluginReturn;
    return reflection;
}

@implementation NAMDirectLibrary (NAMDirectReflection)
- (id)reflectionForFunctionWithName:(NSString*)name
{
    return directLibraryFunctionReflection(self, name);
}
@end

@interface NAMDirectVertexAttribute : MTLVertexAttribute {
@public
    NSString* _attrName;
    NSUInteger _attributeIndex;
    MTLDataType _attributeType;
    BOOL _active;
    BOOL _patchData;
    BOOL _patchControlPointData;
}
@end

@implementation NAMDirectVertexAttribute
- (NSString*)name { return _attrName; }
- (NSUInteger)attributeIndex { return _attributeIndex; }
- (MTLDataType)attributeType { return _attributeType; }
- (BOOL)isActive { return _active; }
- (BOOL)isPatchData { return _patchData; }
- (BOOL)isPatchControlPointData { return _patchControlPointData; }
@end

@interface NAMDirectAttribute : MTLAttribute {
@public
    NSString* _attrName;
    NSUInteger _attributeIndex;
    MTLDataType _attributeType;
    BOOL _active;
    BOOL _patchData;
    BOOL _patchControlPointData;
}
@end

@implementation NAMDirectAttribute
- (NSString*)name { return _attrName; }
- (NSUInteger)attributeIndex { return _attributeIndex; }
- (MTLDataType)attributeType { return _attributeType; }
- (BOOL)isActive { return _active; }
- (BOOL)isPatchData { return _patchData; }
- (BOOL)isPatchControlPointData { return _patchControlPointData; }
@end

@interface NAMDirectFunctionConstant : MTLFunctionConstant {
@public
    NSString* _constName;
    MTLDataType _dataType;
    NSUInteger _constIndex;
    BOOL _required;
}
@end

@implementation NAMDirectFunctionConstant
- (NSString*)name { return _constName; }
- (MTLDataType)type { return _dataType; }
- (NSUInteger)index { return _constIndex; }
- (BOOL)required { return _required; }
@end

@interface NAMDirectFunctionPropertiesSnapshot : NSObject {
@public
    MTLPatchType patchType;
    NSInteger patchControlPointCount;
    NSArray<MTLVertexAttribute*>* vertexAttributes;
    NSArray<MTLAttribute*>* stageInputAttributes;
    NSDictionary<NSString*, MTLFunctionConstant*>* functionConstantsDictionary;
}
@end

@implementation NAMDirectFunctionPropertiesSnapshot
@end

static const char kDirectFnPropertiesSnapshotKey = 0;

static NSArray<MTLVertexAttribute*>* directBuildVertexAttributes(id raw)
{
    if (![raw isKindOfClass:NSArray.class])
        return nil;
    NSArray* arr = (NSArray*)raw;
    auto* out = [NSMutableArray<MTLVertexAttribute*> arrayWithCapacity:arr.count];
    for (NSDictionary* d in arr) {
        if (![d isKindOfClass:NSDictionary.class])
            continue;
        auto* a = [NAMDirectVertexAttribute new];
        NSString* name = d[@"name"];
        a->_attrName = [name isKindOfClass:NSString.class] ? [name copy] : @"";
        a->_attributeIndex = NSUInteger(directJsonU64(d, @"attributeIndex"));
        a->_attributeType = MTLDataType(directJsonU64(d, @"attributeType"));
        a->_active = directJsonBool(d, @"active");
        a->_patchData = directJsonBool(d, @"patchData");
        a->_patchControlPointData = directJsonBool(d, @"patchControlPointData");
        [out addObject:a];
    }
    return [out copy];
}

static NSArray<MTLAttribute*>* directBuildStageInputAttributes(id raw)
{
    if (![raw isKindOfClass:NSArray.class])
        return nil;
    NSArray* arr = (NSArray*)raw;
    auto* out = [NSMutableArray<MTLAttribute*> arrayWithCapacity:arr.count];
    for (NSDictionary* d in arr) {
        if (![d isKindOfClass:NSDictionary.class])
            continue;
        auto* a = [NAMDirectAttribute new];
        NSString* name = d[@"name"];
        a->_attrName = [name isKindOfClass:NSString.class] ? [name copy] : @"";
        a->_attributeIndex = NSUInteger(directJsonU64(d, @"attributeIndex"));
        a->_attributeType = MTLDataType(directJsonU64(d, @"attributeType"));
        a->_active = directJsonBool(d, @"active");
        a->_patchData = directJsonBool(d, @"patchData");
        a->_patchControlPointData = directJsonBool(d, @"patchControlPointData");
        [out addObject:a];
    }
    return [out copy];
}

static NSDictionary<NSString*, MTLFunctionConstant*>* directBuildFunctionConstants(id raw)
{
    if (![raw isKindOfClass:NSArray.class])
        return @{};
    NSArray* arr = (NSArray*)raw;
    auto* out = [NSMutableDictionary<NSString*, MTLFunctionConstant*> dictionaryWithCapacity:arr.count];
    for (NSDictionary* d in arr) {
        if (![d isKindOfClass:NSDictionary.class])
            continue;
        auto* c = [NAMDirectFunctionConstant new];
        NSString* name = d[@"name"];
        c->_constName = [name isKindOfClass:NSString.class] ? [name copy] : @"";
        c->_dataType = MTLDataType(directJsonU64(d, @"type"));
        c->_constIndex = NSUInteger(directJsonU64(d, @"index"));
        c->_required = directJsonBool(d, @"required");
        if (c->_constName.length)
            out[c->_constName] = c;
    }
    return [out copy];
}

static NAMDirectFunctionPropertiesSnapshot* directFunctionProperties(NAMDirectFunction* fn)
{
    if (!fn)
        return nil;
    @synchronized(fn) {
        if (auto* cached = (NAMDirectFunctionPropertiesSnapshot*)objc_getAssociatedObject(fn, &kDirectFnPropertiesSnapshotKey))
            return cached;

        auto* snap = [NAMDirectFunctionPropertiesSnapshot new];
        snap->patchType = MTLPatchTypeNone;
        snap->patchControlPointCount = -1;
        snap->vertexAttributes = nil;
        snap->stageInputAttributes = nil;
        snap->functionConstantsDictionary = @{};

        NSData* library = fn.libraryBytes;
        const char* entry = (fn.entryName ?: fn.name).UTF8String;
        if (entry) {
            const bool specialized = (fn.constants != nil);
            const auto values = specialized ? computeConstants(fn) : std::vector<native::FunctionConstant>{};
            const auto packed = DirectReflectionStageWire::packConstants(values);
            __strong NSDictionary* decoded = nil;
            if (piano_nam_air_function_properties(
                    fn.parsedAIR.get(),
                    library ? library.bytes : nullptr,
                    library ? library.length : 0,
                    entry,
                    specialized,
                    packed.data(),
                    packed.size(),
                    &decoded,
                    [](void* ctx, const void* ptr, size_t len) {
                        *static_cast<__strong NSDictionary**>(ctx) = directDecodeReflectionJson(ptr, len);
                    }) && decoded) {
                snap->patchType = MTLPatchType(directJsonU64(decoded, @"patchType"));
                NSNumber* countNum = decoded[@"patchControlPointCount"];
                snap->patchControlPointCount = [countNum isKindOfClass:NSNumber.class] ? countNum.integerValue : -1;
                snap->vertexAttributes = directBuildVertexAttributes(decoded[@"vertexAttributes"]);
                snap->stageInputAttributes = directBuildStageInputAttributes(decoded[@"stageInputAttributes"]);
                snap->functionConstantsDictionary = directBuildFunctionConstants(decoded[@"functionConstants"]);
            }
        }
        objc_setAssociatedObject(fn, &kDirectFnPropertiesSnapshotKey, snap, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return snap;
    }
}

@implementation NAMDirectFunction (NAMDirectReflection)
- (MTLPatchType)patchType
{
    NAMDirectFunctionPropertiesSnapshot* snap = directFunctionProperties(self);
    return snap ? snap->patchType : MTLPatchTypeNone;
}
- (NSInteger)patchControlPointCount
{
    NAMDirectFunctionPropertiesSnapshot* snap = directFunctionProperties(self);
    return snap ? snap->patchControlPointCount : -1;
}
- (NSArray<MTLVertexAttribute*>*)vertexAttributes
{
    NAMDirectFunctionPropertiesSnapshot* snap = directFunctionProperties(self);
    return snap ? snap->vertexAttributes : nil;
}
- (NSArray<MTLAttribute*>*)stageInputAttributes
{
    NAMDirectFunctionPropertiesSnapshot* snap = directFunctionProperties(self);
    return snap ? snap->stageInputAttributes : nil;
}
- (NSDictionary<NSString*, MTLFunctionConstant*>*)functionConstantsDictionary
{
    NAMDirectFunctionPropertiesSnapshot* snap = directFunctionProperties(self);
    return snap ? snap->functionConstantsDictionary : @{};
}
@end
