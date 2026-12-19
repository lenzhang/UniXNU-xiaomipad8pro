// Included by failure_accounting_tests.mm in its pure Direct mode, after DirectMetal.mm.
// OpenGL's renderer on the Direct device: the GL shader record becomes a Direct function.
//
// The renderer's record is produced by the system's GLSL front end in Apple's own format. The generator also
// reads a plain LLVM bitcode module as the record, so the records here are written as LLVM IR text and turned
// into bitcode by the system compiler's LLVM at run time (nothing of Apple's is kept in the repository).
// With PIANO_GL_CAPTURE_DIR (a directory of records Apple's renderer handed its own device on this Mac, kept
// outside the repository) the case also runs those: base records, and the variants the renderer makes with
// their plugin data, each compared with the plugin return data Apple's pipeline reported.

// require() takes plain text; the GL cases build theirs.
static void glRequire(bool condition, const std::string& message)
{
    require(condition, message.c_str());
}

static NSData* glRecordFromIR(const char* ir)
{
    auto& a = directGLAPIs();
    glRequire(directGLLoad() == nullptr, std::string("GL compiler: ") + (a.failure ?: ""));
    auto parse = reinterpret_cast<int (*)(void*, void*, void**, char**)>(dlsym(a.llvm, "LLVMParseIRInContext"));
    require(parse != nullptr, "LLVMParseIRInContext");
    void* context = a.LLVMContextCreate();
    void* buffer = a.LLVMCreateMemoryBufferWithMemoryRangeCopy(ir, std::strlen(ir), "record");
    void* module = nullptr;
    char* diagnostic = nullptr;
    const int parsed = parse(context, buffer, &module, &diagnostic);
    glRequire(parsed == 0 && module, diagnostic ?: "the GL record's IR did not parse");
    void* bitcode = a.LLVMWriteBitcodeToMemoryBuffer(module);
    const size_t length = a.LLVMGetBufferSize(bitcode);
    auto* record = [NSMutableData dataWithLength:8 + length];
    const uint32_t size = uint32_t(4 + length); // the payload: a u32, then the module
    std::memcpy(record.mutableBytes, &size, 4);
    std::memcpy(static_cast<uint8_t*>(record.mutableBytes) + 8, a.LLVMGetBufferStart(bitcode), length);
    a.LLVMDisposeMemoryBuffer(bitcode);
    a.LLVMDisposeModule(module);
    a.LLVMContextDispose(context);
    return record;
}

// A vertex shader with one attribute and a uniform buffer, writing a position and one varying (slot 8),
// in the shape the GL code generator writes for a variant, and the fragment shader that colours the pixel
// with that varying.
static const char* const kGLVertexIR = R"IR(
target triple = "air64-apple-macosx"
define { <4 x float>, <4 x float> } @"#main"(<4 x float> %0, <4 x float> addrspace(2)* %1) {
gldPluginBody:
  %2 = load <4 x float>, <4 x float> addrspace(2)* %1, align 16
  %3 = fmul <4 x float> %2, %0
  %4 = insertvalue { <4 x float>, <4 x float> } undef, <4 x float> %3, 0
  %5 = insertvalue { <4 x float>, <4 x float> } %4, <4 x float> %0, 1
  ret { <4 x float>, <4 x float> } %5
}
!air.vertex = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}
!air.compile_options = !{!8, !9, !10, !11}
!gld.plugin_info = !{}
!0 = !{ { <4 x float>, <4 x float> } (<4 x float>, <4 x float> addrspace(2)*)* @"#main", !1, !3}
!1 = !{!12, !13}
!12 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"#air_position"}
!13 = !{!"air.vertex_output", !"user(slot8)", !"air.arg_type_name", !"float4", !"air.arg_name", !"user(slot8)"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"attrib_0", !"air.arg_type_name", !"float4", !"air.arg_name", !"attrib_0"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"vs_uniform_buffer"}
!6 = !{i32 2, i32 3, i32 0}
!7 = !{!"OpenGL GLSL", i32 1, i32 0, i32 0}
!8 = !{!"air.compile.fast_math_enable"}
!9 = !{!"air.compile.denorms_disable"}
!10 = !{!"air.compile.native_double_disable"}
!11 = !{!"air.compile.framebuffer_fetch_disable"}
)IR";
static const char* const kGLFragmentIR = R"IR(
target triple = "air64-apple-macosx"
define { <4 x float> } @"#main"(<4 x float> %0) {
gldPluginBody:
  %1 = call <4 x float> @air.fast_saturate.v4f32(<4 x float> %0)
  %2 = insertvalue { <4 x float> } undef, <4 x float> %1, 0
  ret { <4 x float> } %2
}
declare <4 x float> @air.fast_saturate.v4f32(<4 x float>)
!air.fragment = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}
!air.compile_options = !{!7, !8, !9, !10}
!gld.plugin_info = !{}
!0 = !{ { <4 x float> } (<4 x float>)* @"#main", !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.fragment_input", !"user(slot8)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"user(slot8)"}
!5 = !{i32 2, i32 3, i32 0}
!6 = !{!"OpenGL GLSL", i32 1, i32 0, i32 0}
!7 = !{!"air.compile.fast_math_enable"}
!8 = !{!"air.compile.denorms_disable"}
!9 = !{!"air.compile.native_double_disable"}
!10 = !{!"air.compile.framebuffer_fetch_disable"}
)IR";

// The renderer's own call: a pointer to the record and a dispatch_data of the inputs description.
static id<MTLFunction> glFunction(id<MTLDevice> device, NSData* record, NSData* inputs, MTLFunctionType stage)
{
    dispatch_data_t description = inputs.length
        ? dispatch_data_create(inputs.bytes, inputs.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT) : nil;
    SEL selector = sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:");
    return ((id (*)(id, SEL, const void*, dispatch_data_t, MTLFunctionType))objc_msgSend)(
        device, selector, record.bytes, description, stage);
}

static MTLArgument* glArgument(NSArray<MTLArgument*>* arguments, NSString* name)
{
    for (MTLArgument* argument in arguments)
        if ([argument.name isEqualToString:name])
            return argument;
    return nil;
}

#include "pure_gl_coreir_captured.inc"

static void testGLCoreIR()
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(500'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "GLCoreIR: device");
    const SEL selector = sel_registerName("newFunctionWithGLCoreIR:inputsDescription:functionType:");
    // The method is this device's own, not the trampoline that hands the selector to Apple's _MTLDevice.
    unsigned methods = 0;
    Method* list = class_copyMethodList(object_getClass(device), &methods);
    bool own = false;
    for (unsigned i = 0; i < methods; ++i)
        own |= method_getName(list[i]) == selector &&
               method_getImplementation(list[i]) != (IMP)piano_direct_missing_selector_trampoline;
    free(list);
    require(own, "GLCoreIR: newFunctionWithGLCoreIR:inputsDescription:functionType: is not implemented by the Direct device");
    const uint64_t missing = directMissingSelectorCount.load();
    const uint64_t refusals = failure_count(FailureReason::dispatch_variant_failed);
    NSMutableData* vertexRecord = glRecordFromIR(kGLVertexIR);
    auto* fragmentRecord = glRecordFromIR(kGLFragmentIR);
    id<MTLFunction> vertex = glFunction(device, vertexRecord, nil, MTLFunctionTypeVertex);
    require(vertex != nil, "GLCoreIR: the GLSL vertex record did not become a function");
    require([vertex isKindOfClass:NAMDirectGLFunction.class] && vertex.device == device,
            "GLCoreIR: the vertex function is not this device's own");
    require([vertex.name isEqualToString:@"__main"] && vertex.functionType == MTLFunctionTypeVertex,
            "GLCoreIR: the vertex function is not __main of the vertex stage");
    id<MTLFunction> fragment = glFunction(device, fragmentRecord, nil, MTLFunctionTypeFragment);
    require(fragment != nil && [fragment isKindOfClass:NAMDirectGLFunction.class] &&
            fragment.functionType == MTLFunctionTypeFragment, "GLCoreIR: the fragment record did not become a function");
    require(failure_count(FailureReason::dispatch_variant_failed) == refusals, "GLCoreIR: a good record was refused");

    // A length prefix that names no payload is refused before anything reads it...
    std::memcpy(vertexRecord.mutableBytes, "\0\0\0\0", 4);
    require(glFunction(device, vertexRecord, nil, MTLFunctionTypeVertex) == nil,
            "GLCoreIR: a record with a zero length prefix was accepted");
    // ...and a record the prefix describes correctly but that is cut short is refused by the compiler. The
    // compiler's own way to report that ends the process: reaching the next line is the check.
    vertexRecord = glRecordFromIR(kGLVertexIR);
    auto* cut = (NSMutableData*)[vertexRecord mutableCopy];
    cut.length = 24;   // the prefix still names a 2084-byte payload
    uint32_t cutSize = uint32_t(cut.length - 4);
    std::memcpy(cut.mutableBytes, &cutSize, 4);
    require(glFunction(device, cut, nil, MTLFunctionTypeVertex) == nil,
            "GLCoreIR: a record that is cut short was accepted");
    require(gLogCapture.firstFaultMessage(FailureReason::dispatch_variant_failed).find("op=newFunctionWithGLCoreIR") !=
                std::string::npos, "GLCoreIR: a refusal does not name its operation");
    // The inputs description is checked against its count.
    const uint8_t twoInputs[] = {2, 0, 0x10, 0x89};
    auto* inputs = [NSData dataWithBytes:twoInputs length:sizeof twoInputs];
    require(glFunction(device, fragmentRecord, inputs, MTLFunctionTypeFragment) == nil,
            "GLCoreIR: an inputs description whose count contradicts its length was accepted");
    require(failure_count(FailureReason::dispatch_variant_failed) == refusals + 3, "GLCoreIR: refusals were not counted once");

    // The same translation answers the two-record selector and the older GLIR spelling.
    vertexRecord = glRecordFromIR(kGLVertexIR);
    SEL shortSelector = sel_registerName("newFunctionWithGLCoreIR:functionType:");
    id<MTLFunction> same = ((id (*)(id, SEL, const void*, MTLFunctionType))objc_msgSend)(
        device, shortSelector, vertexRecord.bytes, MTLFunctionTypeVertex);
    require(same != nil && [same isKindOfClass:NAMDirectGLFunction.class],
            "GLCoreIR: newFunctionWithGLCoreIR:functionType: did not answer a Direct function");
    SEL glirSelector = sel_registerName("newFunctionWithGLIR:inputsDescription:functionType:");
    same = ((id (*)(id, SEL, const void*, dispatch_data_t, MTLFunctionType))objc_msgSend)(
        device, glirSelector, vertexRecord.bytes, nil, MTLFunctionTypeVertex);
    require(same != nil && [same isKindOfClass:NAMDirectGLFunction.class],
            "GLCoreIR: newFunctionWithGLIR:inputsDescription:functionType: did not answer a Direct function");
    // A translated record is kept: the same bytes are not translated again.
    const size_t translated = directGLCache->entries.count;
    id<MTLFunction> again = glFunction(device, vertexRecord, nil, MTLFunctionTypeVertex);
    require(again != nil && directGLCache->entries.count == translated,
            "GLCoreIR: a record translated before was translated again");
    // A kernel is a stage the generator knows; a stage that is not a shader is refused.
    require(glFunction(device, vertexRecord, nil, MTLFunctionTypeVisible) == nil,
            "GLCoreIR: a visible function type was accepted");
    require(directMissingSelectorCount.load() == missing, "GLCoreIR: a GL selector fell through to Apple's device");

    // A variant of a GL function comes from its plugin data. The kinds the generator knows are 1 and 2.
    SEL variantSelector = sel_registerName("newFunctionWithPluginData:bitcodeType:");
    id<MTLFunction> variant = ((id (*)(id, SEL, NSData*, NSUInteger))objc_msgSend)(
        vertex, variantSelector, [NSData dataWithBytes:"x" length:1], NSUInteger(3));
    require(variant == nil, "GLCoreIR: a plugin data kind the generator does not know was accepted");
    variant = ((id (*)(id, SEL, NSData*, NSUInteger))objc_msgSend)(vertex, variantSelector, nil, NSUInteger(1));
    require(variant == nil, "GLCoreIR: a variant without plugin data was accepted");
    require(gLogCapture.events.back().message.find("op=newFunctionWithPluginData") != std::string::npos,
            "GLCoreIR: a refused variant does not name its operation");

    // The pipeline the renderer builds from its two shaders, with the reflection it asks for.
    auto* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.label = @"com.apple.metal.gl";
    descriptor.vertexFunction = vertex;
    descriptor.fragmentFunction = fragment;
    descriptor.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat4;
    descriptor.vertexDescriptor.attributes[0].bufferIndex = 2;
    descriptor.vertexDescriptor.attributes[0].offset = 0;
    descriptor.vertexDescriptor.layouts[2].stride = 16;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    MTLRenderPipelineReflection* reflection = nil;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:descriptor
        options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo reflection:&reflection error:&error];
    glRequire(state != nil, std::string("GLCoreIR: the pipeline of the two GL shaders was refused: ") +
                                (error.localizedDescription.UTF8String ?: ""));
    require(reflection != nil, "GLCoreIR: no reflection for the GL pipeline");
    require([reflection respondsToSelector:sel_registerName("vertexPluginReturnData")] &&
            [reflection respondsToSelector:sel_registerName("fragmentPluginReturnData")],
            "GLCoreIR: the reflection does not answer the GL plugin return data selectors");
    require(((id (*)(id, SEL))objc_msgSend)(reflection, sel_registerName("vertexPluginReturnData")) == nil &&
            ((id (*)(id, SEL))objc_msgSend)(reflection, sel_registerName("fragmentPluginReturnData")) == nil,
            "GLCoreIR: shaders without plugin data reported plugin return data");
    MTLArgument* uniforms = glArgument(reflection.vertexArguments, @"vs_uniform_buffer");
    require(uniforms != nil && uniforms.type == MTLArgumentTypeBuffer && uniforms.index == 0 && uniforms.active,
            "GLCoreIR: the vertex uniform buffer is not reflected where the shader reads it");

    // Encode as the renderer does: the uniform buffer at the reflected index, then the draw.
    id<MTLCommandQueue> queue = [device newCommandQueue];
    // Six vertices of 16 bytes each, the uniforms at index 0 and the vertex array at index 2.
    id<MTLBuffer> buffer = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    auto* target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                     width:8 height:8 mipmapped:NO];
    target.usage = MTLTextureUsageRenderTarget;
    target.storageMode = MTLStorageModePrivate; // as a drawable's
    id<MTLTexture> colour = [device newTextureWithDescriptor:target];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = colour;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "GLCoreIR: the GL render pass did not begin");
    [encoder setRenderPipelineState:state];
    [encoder setVertexBuffer:buffer offset:0 atIndex:uniforms.index];
    // The vertex descriptor reads attribute 0 from buffer 2, as the renderer's does.
    [encoder setVertexBuffer:buffer offset:0 atIndex:2];
    [encoder setColorStoreAction:MTLStoreActionStore atIndex:0];
    [encoder setCullMode:MTLCullModeNone];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [encoder endEncoding];
    // Not committed: this harness has a compute-only transport, whose mock refuses a render submit and leaves
    // the connection with unretired work. Encoding the GL draw with its pipeline and bindings is the check
    // here; the bundle host case (dm-97) has the render mock and completes the draw.
    require(directMissingSelectorCount.load() == missing,
            "GLCoreIR: an encoder selector of the GL draw fell through");
    std::cout << "PASS GLCoreIR: GL shader records become Direct functions, the pipeline reflects them and the "
                 "draw is encoded\n";
    testGLCoreIRCaptured(device);
    set_failure_test_hooks(nullptr, nullptr);
}
