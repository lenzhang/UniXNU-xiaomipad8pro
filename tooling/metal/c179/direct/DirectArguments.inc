/* SPDX-License-Identifier: MIT */
// Layout comes from the AIR compiler, including padded vectors, sparse IDs,
// by-value struct arrays and pointer members with a distinct pointee layout.
@interface NAMDirectArgumentEncoder : NAMDirectObject <MTLArgumentEncoder> {
@public
    struct piano_argument_layout layout;
}
@end

static NAMDirectArgumentEncoder* directEncoder(id<MTLDevice> device, struct piano_argument_layout layout)
{
    if (!layout.layout)
        return nil;
    auto* encoder = [NAMDirectArgumentEncoder new];
    encoder.device = device;
    encoder->layout = layout;
    return encoder;
}

@implementation NAMDirectArgumentEncoder {
    id<MTLBuffer> _destination;
    NSUInteger _base;
}
- (void)dealloc { piano_argument_release(layout.layout); }
- (NSUInteger)encodedLength { return layout.bytes; }
- (NSUInteger)alignment { return layout.alignment; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
    [self setArgumentBuffer:buffer startOffset:offset arrayElement:0];
}
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)offset arrayElement:(NSUInteger)element
{
    _destination = nil;
    if (!buffer || buffer.device != self.device || !buffer.contents || offset > buffer.length ||
        !layout.bytes || element >= (buffer.length - offset) / layout.bytes)
        return;
    _base = offset + element * layout.bytes;
    _destination = buffer;
}
- (void*)address:(NSUInteger)index constant:(BOOL)constant
{
    uint64_t offset;
    if (!_destination || index > UINT32_MAX ||
        !piano_argument_place(layout.layout, uint32_t(index), constant, &offset, nullptr))
        return nullptr;
    return static_cast<std::byte*>(_destination.contents) + _base + offset;
}
- (void*)constantDataAtIndex:(NSUInteger)index { return [self address:index constant:YES]; }
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
    struct piano_argument_layout child{};
    uint64_t offset;
    if (index > UINT32_MAX || !piano_argument_place(layout.layout, uint32_t(index), false, &offset, &child))
        return nil;
    return directEncoder(self.device, child);
}
- (void)write:(uint64_t)value atIndex:(NSUInteger)index
{
    if (auto* address = [self address:index constant:NO])
        std::memcpy(address, &value, sizeof(value));
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self write:buffer && buffer.device == self.device && offset <= buffer.length ?
                buffer.gpuAddress + offset : 0 atIndex:index];
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers
           offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length && i <= NSUIntegerMax - range.location; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
#define DIRECT_ARGUMENT_SETTERS(Name) \
- (void)set##Name:(id<MTL##Name>)resource atIndex:(NSUInteger)index \
{ \
    [self write:resource && resource.device == self.device ? resource.gpuResourceID._impl : 0 atIndex:index]; \
} \
- (void)set##Name##s:(const id<MTL##Name> __unsafe_unretained[])resources withRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length && i <= NSUIntegerMax - range.location; ++i) \
        [self set##Name:resources[i] atIndex:range.location + i]; \
}
DIRECT_ARGUMENT_SETTERS(Texture)
DIRECT_ARGUMENT_SETTERS(SamplerState)
DIRECT_ARGUMENT_SETTERS(RenderPipelineState)
DIRECT_ARGUMENT_SETTERS(ComputePipelineState)
DIRECT_ARGUMENT_SETTERS(IndirectCommandBuffer)
DIRECT_ARGUMENT_SETTERS(AccelerationStructure)
DIRECT_ARGUMENT_SETTERS(VisibleFunctionTable)
DIRECT_ARGUMENT_SETTERS(IntersectionFunctionTable)
#undef DIRECT_ARGUMENT_SETTERS
@end

static id<MTLArgumentEncoder> directDescriptorEncoder(id<MTLDevice> device, NSArray<MTLArgumentDescriptor*>* arguments)
{
    return makeMetal<id<MTLArgumentEncoder>>(nullptr, MTLLibraryErrorDomain, [&] {
        std::vector<piano_argument_spec> specs;
        for (MTLArgumentDescriptor* arg in arguments)
            specs.push_back({u32(arg.dataType), u32(arg.index), u32(arg.arrayLength), u32(arg.constantBlockAlignment)});
        return directEncoder(device, piano_argument_layout(specs.data(), specs.size(), nullptr, 0,
                                                            nullptr, 0, nullptr, 0));
    });
}

@implementation NAMDirectFunction (ArgumentBuffers)
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index
{
    return [self newArgumentEncoderWithBufferIndex:index reflection:nullptr];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index
                                                 reflection:(MTLAutoreleasedArgument*)reflection
{
    if (reflection)
        *reflection = nil;
    return makeMetal<id<MTLArgumentEncoder>>(nullptr, MTLLibraryErrorDomain, [&] {
        const auto values = computeConstants(self);
        std::vector<piano_direct_function_constant> constants;
        for (const auto& value : values)
            constants.push_back({value.index, value.metal_data_type,
                reinterpret_cast<const uint8_t*>(value.bytes.data()), value.bytes.size(),
                value.name.data(), value.name.size()});
        auto* encoder = directEncoder(self.device, piano_argument_layout(nullptr, 0,
            self.libraryBytes.bytes, self.libraryBytes.length, (self.entryName ?: self.name).UTF8String,
            u32(index), constants.data(), constants.size()));
        if (reflection && encoder) {
            for (NAMDirectArgument* arg in ((NAMDirectComputeReflection*)directComputeReflection(self)).entries)
                if (arg.type == MTLArgumentTypeBuffer && arg.index == index)
                    *reflection = arg;
        }
        return encoder;
    });
}
@end

// Unlike resources, samplers have no useResource call. Keep only weak
// registrations so that obtaining an ID never extends the object's lifetime.
static NSHashTable* directArgumentObjects()
{
    static NSHashTable* objects = [NSHashTable weakObjectsHashTable];
    return objects;
}

static MTLResourceID directArgumentID(NAMDirectObject* object)
{
    auto* objects = directArgumentObjects();
    @synchronized(objects) { [objects addObject:object]; }
    return {[object globalTraceObjectID]};
}

@implementation NAMDirectSampler (ArgumentBuffers)
- (MTLResourceID)gpuResourceID { return directArgumentID(self); }
@end
@implementation NAMDirectTexture (ArgumentBuffers)
- (MTLResourceID)gpuResourceID { return directArgumentID(self); }
@end
@implementation NAMDirectComputePipeline (ArgumentBuffers)
- (MTLResourceID)gpuResourceID { return {[self globalTraceObjectID]}; }
@end
@implementation NAMDirectRenderPipeline (ArgumentBuffers)
- (MTLResourceID)gpuResourceID { return {[self globalTraceObjectID]}; }
@end

static native::Buffer directResidentHeap(id<MTLHeap> heap);

static void directArgumentResources(native::Engine::Batch::Dispatch& dispatch, NSSet* residency,
                                    native::Engine& engine)
{
    const bool images = dispatch.pipeline.uses_argument_table(0);
    const bool samplers = dispatch.pipeline.uses_argument_table(1);
    if (!images && !samplers && !residency.count)
        return;
    auto args = std::make_shared<native::ArgumentResources>();
    for (id object in residency) {
        if ([object isKindOfClass:NAMDirectBuffer.class])
            args->buffers.push_back([(NAMDirectBuffer*)object computeBinding]);
        else if ([object isKindOfClass:NAMDirectTable.class] && dispatch.pipeline.uses_argument_table(2)) {
            auto* table = (NAMDirectTable*)object;
            // Borrowed render slices expose a GPU address only. Keep the actual
            // shared CPU mapping alive until the batch captures the table.
            auto* buffer = (NAMDirectBuffer*)table.storage;
            args->tables.push_back({[table globalTraceObjectID],
                {buffer->backing, static_cast<const std::byte*>(buffer.contents)}, buffer.length});
        } else if ([object conformsToProtocol:@protocol(MTLHeap)])
            args->buffers.push_back(directResidentHeap(object));
    }
    if (images || samplers) {
        NSHashTable* objects = directArgumentObjects();
        NSArray* snapshot;
        @synchronized(objects) { snapshot = objects.allObjects; }
        for (NAMDirectObject* object in snapshot) {
            if (images && [object isKindOfClass:NAMDirectTexture.class]) {
                auto* texture = (NAMDirectTexture*)object;
                if ([residency containsObject:texture] || (texture.heap && [residency containsObject:texture.heap]))
                    args->images.push_back({[texture globalTraceObjectID], [texture computeTexture:engine],
                        piano_argument_texture_flags(u32(texture.pixelFormat))});
            } else if (samplers && [object isKindOfClass:NAMDirectSampler.class]) {
                auto* desc = ((NAMDirectSampler*)object).descriptor;
                args->samplers.push_back({[object globalTraceObjectID],
                    computeSampler(desc, desc.lodMinClamp, desc.lodMaxClamp)});
            }
        }
    }
    dispatch.arguments = std::move(args);
}
