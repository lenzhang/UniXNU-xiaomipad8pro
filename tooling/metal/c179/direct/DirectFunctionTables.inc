/* SPDX-License-Identifier: MIT */
@interface NAMDirectFunctionHandle : NAMDirectObject <MTLFunctionHandle>
@property(nonatomic,strong) NAMDirectFunction* function;
@property(nonatomic,strong) id pipeline;
@property(nonatomic) MTLRenderStages stage;
@property(nonatomic) uint32_t word;
@end

@implementation NAMDirectFunctionHandle
- (NSString*)name { return _function.name; }
- (MTLFunctionType)functionType { return _function.functionType; }
- (MTLResourceID)gpuResourceID { return {[self globalTraceObjectID]}; }
@end

// Called in place of piano_render_pipeline_create by the render lane. All
// borrowed data lives until both the cache lookup and AIR compilation finish.
static int directCreateLinkedRenderPipeline(piano_render_engine* engine, const piano_render_pipeline_desc* desc,
                                           piano_render_pipeline** out, MTLRenderPipelineDescriptor* source)
{
    id<MTLDevice> device = source.vertexFunction.device;
    auto stage = [&](id<MTLFunction> entry, MTLLinkedFunctions* list, NSArray* preloaded, auto consume) {
        if (!entry) {
            std::vector<native::LinkedAirFunction> empty;
            return consume(empty);
        }
        for (NSArray* group in @[list.functions ?: @[], list.privateFunctions ?: @[], list.binaryFunctions ?: @[]])
            for (id function in group)
                verifyObject((NAMDirectObject*)function, NAMDirectFunction.class, device);
        for (id library in preloaded)
            verifyObject((NAMDirectObject*)library, NAMDirectDynamicLibrary.class, device);
        return withDirectLinks(list.functions, list.privateFunctions, list.binaryFunctions, [&](auto& links) {
            directAppendLibraries(links, preloaded);
            directAppendLibraries(links, ((NAMDirectFunction*)entry).dependencies);
            return consume(links);
        });
    };
    return stage(source.vertexFunction, source.vertexLinkedFunctions, source.vertexPreloadedLibraries,
        [&](const auto& vertex) {
            return stage(source.fragmentFunction, source.fragmentLinkedFunctions, source.fragmentPreloadedLibraries,
                [&](const auto& fragment) { return render::create_linked_pipeline(engine, desc, out, vertex, fragment); });
        });
}

static char directVertexLinks, directFragmentLinks;
static void directRenderLinks(id<MTLRenderPipelineState> pipeline, MTLRenderPipelineDescriptor* desc)
{
    objc_setAssociatedObject(pipeline, &directVertexLinks, desc.vertexLinkedFunctions, OBJC_ASSOCIATION_COPY_NONATOMIC);
    objc_setAssociatedObject(pipeline, &directFragmentLinks, desc.fragmentLinkedFunctions, OBJC_ASSOCIATION_COPY_NONATOMIC);
}

static uint32_t directFunctionWord(id owner, MTLRenderStages stage, NAMDirectFunction* function)
{
    const auto constants = computeConstants(function);
    const auto candidate = directAirFunction(function, constants, native::LinkedAirVisibility::public_function);
    auto resolve = [&](const auto& links) { return native::function_word(links, candidate); };
    if ([owner isKindOfClass:NAMDirectComputePipeline.class]) {
        auto* pipeline = (NAMDirectComputePipeline*)owner;
        return withDirectLinks(pipeline.linkedFunctions, pipeline.privateFunctions, pipeline.binaryFunctions, resolve);
    }
    MTLLinkedFunctions* list = objc_getAssociatedObject(owner,
        stage == MTLRenderStageVertex ? &directVertexLinks : &directFragmentLinks);
    return withDirectLinks(list.functions, list.privateFunctions, list.binaryFunctions, resolve);
}

static NAMDirectFunctionHandle* directHandle(id<MTLDevice> device, id pipeline, MTLRenderStages stage,
                                              id<MTLFunction> function)
{
    if (![function isKindOfClass:NAMDirectFunction.class] || function.device != device ||
        (function.functionType != MTLFunctionTypeVisible && function.functionType != MTLFunctionTypeIntersection))
        return nil;
    return makeMetal<NAMDirectFunctionHandle*>(nullptr, MTLLibraryErrorDomain, [&]() -> NAMDirectFunctionHandle* {
        auto* handle = [NAMDirectFunctionHandle new];
        handle.device = device;
        handle.function = (NAMDirectFunction*)function;
        handle.pipeline = pipeline;
        handle.stage = stage;
        if (pipeline) {
            handle.word = directFunctionWord(pipeline, stage, handle.function);
            if (!handle.word)
                return nil;
        }
        return handle;
    });
}

@interface NAMDirectTable : NAMDirectResource
@property(nonatomic,strong) id pipeline;
@property(nonatomic) MTLRenderStages stage;
@property(nonatomic,strong) id<MTLBuffer> storage;
@end

@implementation NAMDirectTable
- (MTLResourceID)gpuResourceID { return {[self argumentID]}; }
- (piano::a830::HandleKind)argumentKind { return piano::a830::HandleKind::function_table; }
- (NSUInteger)allocatedSize { return _storage.allocatedSize; }
- (void)writeWord:(uint32_t)word atIndex:(NSUInteger)index
{
    auto* words = static_cast<uint32_t*>(_storage.contents);
    if (index < words[1])
        words[2 + index] = word;
}
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
    if (![function isKindOfClass:NAMDirectFunctionHandle.class] || function.device != self.device) {
        [self writeWord:0 atIndex:index];
        return;
    }
    auto* handle = (NAMDirectFunctionHandle*)function;
    // A device handle has no stage-specific word until installed.
    const auto word = handle.pipeline == _pipeline && handle.stage == _stage ?
        handle.word : directFunctionWord(_pipeline, _stage, handle.function);
    if (word)
        [self writeWord:word atIndex:index];
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained[])functions withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length && i <= NSUIntegerMax - range.location; ++i)
        [self setFunction:functions[i] atIndex:range.location + i];
}
@end

@interface NAMDirectVisibleTable : NAMDirectTable <MTLVisibleFunctionTable>
@end
@implementation NAMDirectVisibleTable
@end
@interface NAMDirectIntersectionTable : NAMDirectTable <MTLIntersectionFunctionTable>
@end
@implementation NAMDirectIntersectionTable
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                    atIndex:(NSUInteger)index
{
    [self writeWord:1 atIndex:index];
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                  withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length && i <= NSUIntegerMax - range.location; ++i)
        [self writeWord:1 atIndex:range.location + i];
}
@end

static id directTable(Class cls, NAMDirectObject* pipeline, MTLRenderStages stage, NSUInteger count)
{
    if (count > UINT32_MAX || !pipeline)
        return nil;
    auto storage = [pipeline.device newBufferWithLength:(count + 2) * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    if (!storage.contents)
        return nil;
    // AIR reads a present bit, element count, then one switch label per entry.
    std::memset(storage.contents, 0, storage.length);
    auto* words = static_cast<uint32_t*>(storage.contents);
    words[0] = 1;
    words[1] = uint32_t(count);
    NAMDirectTable* table = [cls new];
    table.device = pipeline.device;
    table.pipeline = pipeline;
    table.stage = stage;
    table.storage = storage;
    return table;
}

@implementation NAMDirectComputePipeline (FunctionTables)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function
{ return directHandle(self.device, self, 0, function); }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor*)desc
{ return directTable(NAMDirectVisibleTable.class, self, 0, desc.functionCount); }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor*)desc
{ return directTable(NAMDirectIntersectionTable.class, self, 0, desc.functionCount); }
@end

@implementation NAMDirectRenderPipeline (FunctionTables)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage
{ return directHandle(self.device, self, stage, function); }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor*)desc
                                                             stage:(MTLRenderStages)stage
{ return directTable(NAMDirectVisibleTable.class, self, stage, desc.functionCount); }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor*)desc
                                                                       stage:(MTLRenderStages)stage
{ return directTable(NAMDirectIntersectionTable.class, self, stage, desc.functionCount); }
@end

#define DIRECT_BIND_TABLE(Stage, Kind) \
- (void)set##Stage##Kind##FunctionTable:(id<MTL##Kind##FunctionTable>)table atBufferIndex:(NSUInteger)index \
{ \
    if (table && ![table isKindOfClass:NAMDirect##Kind##Table.class]) \
        [self fail:@"invalid Direct function table"]; \
    else \
        [self set##Stage##Buffer:((NAMDirectTable*)table).storage offset:0 atIndex:index]; \
} \
- (void)set##Stage##Kind##FunctionTables:(const id<MTL##Kind##FunctionTable> __unsafe_unretained[])tables \
                        withBufferRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length && i <= NSUIntegerMax - range.location; ++i) \
        [self set##Stage##Kind##FunctionTable:tables[i] atBufferIndex:range.location + i]; \
}
@implementation NAMDirectComputeEncoder (FunctionTables)
DIRECT_BIND_TABLE(, Visible)
DIRECT_BIND_TABLE(, Intersection)
@end
@implementation NAMDirectRenderEncoder (FunctionTables)
DIRECT_BIND_TABLE(Vertex, Visible)
DIRECT_BIND_TABLE(Fragment, Visible)
DIRECT_BIND_TABLE(Vertex, Intersection)
DIRECT_BIND_TABLE(Fragment, Intersection)
@end
#undef DIRECT_BIND_TABLE
