/* SPDX-License-Identifier: MIT */
#include "compiler.h"

@interface NAMDirectArgument : MTLArgument {
@public
    piano_direct_reflected_binding binding;
    NSString* argumentName;
    NAMDirectFunction* sourceFunction;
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
- (MTLStructType*)bufferStructType { return nil; }
- (MTLPointerType*)bufferPointerType { return nil; }
- (NSUInteger)threadgroupMemoryAlignment { return binding.alignment; }
- (NSUInteger)threadgroupMemoryDataSize { return binding.data_size; }
- (MTLTextureType)textureType { return MTLTextureType(binding.texture_type); }
- (MTLDataType)textureDataType { return MTLDataType(binding.data_type); }
- (BOOL)isDepthTexture { return binding.depth; }
- (NSUInteger)arrayLength { return std::max(binding.array_length, 1u); }
@end

@interface NAMDirectComputeReflection : MTLComputePipelineReflection
@property(nonatomic,copy) NSArray<NAMDirectArgument*>* entries;
@end

@implementation NAMDirectComputeReflection
- (NSArray<MTLArgument*>*)arguments { return _entries; }
- (NSArray<id<MTLBinding>>*)bindings { return (NSArray*)_entries; }
@end

static MTLComputePipelineReflection* directComputeReflection(NAMDirectFunction* function)
{
    NSData* library = function.libraryBytes;
    const auto values = computeConstants(function);
    std::vector<piano_direct_function_constant> constants;
    for (const auto& value : values) {
        constants.push_back({value.index, value.metal_data_type,
                             reinterpret_cast<const uint8_t*>(value.bytes.data()), value.bytes.size(),
                             value.name.data(), value.name.size()});
    }
    auto* entries = [NSMutableArray<NAMDirectArgument*> array];
    if (!piano_direct_compute_reflection(library.bytes, library.length, (function.entryName ?: function.name).UTF8String,
        constants.data(), constants.size(), (__bridge void*)entries,
        [](void* context, const void* name, size_t length, const piano_direct_reflected_binding* binding) {
            auto* entries = (__bridge NSMutableArray*)context;
            auto* argument = [NAMDirectArgument new];
            argument->argumentName = [[NSString alloc] initWithBytes:name length:length encoding:NSUTF8StringEncoding];
            argument->binding = *binding;
            [entries addObject:argument];
        }))
        return nil;
    for (NAMDirectArgument* entry in entries)
        entry->sourceFunction = function;
    auto* reflection = [NAMDirectComputeReflection new];
    reflection.entries = entries;
    return reflection;
}
