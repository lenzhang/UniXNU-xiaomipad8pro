/* SPDX-License-Identifier: MIT */
// OpenGL on the Direct device: the GL renderer's shader record as a Direct function.
//
// Apple's OpenGL renderer (AppleMetalOpenGLRenderer, label com.apple.metal.gl) compiles GLSL with the
// system's GLSL front end and hands the result to the Metal device:
//   newFunctionWithGLCoreIR:inputsDescription:functionType:   one shader: a u32 length, then the GLCoreIR record
//   newFunctionWithPluginData:bitcodeType:                     a state-dependent variant of that shader
// A pipeline is always built from variants. The reflection it asks for carries the generator's return data
// per stage (vertexPluginReturnData / fragmentPluginReturnData: a property list with the texture and sampler
// bindings), which the renderer reads to bind its resources.
//
// Before this existed the selector fell through to Apple's _MTLDevice, which answered an Apple function; the
// pipeline then refused it as a foreign Direct Metal object, so every GL program drew nothing (pad1,
// Step 3.6.74: Qianwen Helper 128 refusals, Photo Booth after its Core Image fix). The record is now translated
// here (DirectGLCompiler.inc) and the AIR is a Direct function of this device.

@interface NAMDirectGLFunction : NAMDirectFunction
@property(nonatomic, copy) NSData* glIR;                     // the record as it arrived
@property(nonatomic, strong) dispatch_data_t functionInputs; // the renderer's inputs description
@property(nonatomic, copy) NSData* glPluginReturn;           // a variant: the generator's return data
@end

// nil, with the refusal in the failure log and the same classification a source compile refusal gets.
static id<MTLFunction> directGLRefuse(const char* operation, const std::string& reason)
{
    char classified[240];
    piano::direct::classify_variant_failure(reason.empty() ? "GL shader translation failed" : reason.c_str(),
                                            classified, sizeof(classified));
    char detail[360];
    std::snprintf(detail, sizeof(detail), "op=%s %s", operation, classified);
    piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed, detail);
    return nil;
}

static id<MTLFunction> directGLFunction(id<MTLDevice> device, NSData* record, dispatch_data_t inputs,
                                        MTLFunctionType stage, NSData* pluginData, const char* operation)
{
    if (stage != MTLFunctionTypeVertex && stage != MTLFunctionTypeFragment && stage != MTLFunctionTypeKernel)
        return directGLRefuse(operation, "unsupported GL function type");
    NSData* info = nil;
    std::string failure;
    NSData* air = directGLTranslate(record, inputs, pluginData, NSUInteger(stage), &info, &failure);
    if (!air)
        return directGLRefuse(operation, failure);
    NSError* libraryError = nil;
    id<MTLLibrary> library = metalLibrary(device, air, @"glcoreir", @[], &libraryError, false);
    auto* entry = library ? (NAMDirectFunction*)[library newFunctionWithName:@"__main"] : nil;
    if (!entry)
        return directGLRefuse(operation, library ? "the translated GL function did not load as AIR"
            : std::string("the translated GL function did not load as AIR: ") +
                  (libraryError.localizedDescription.UTF8String ?: "invalid AIR"));
    if (entry.functionType != stage)
        return directGLRefuse(operation, "AIR entry stage differs from requested function type");
    auto* function = [NAMDirectGLFunction new];
    function.name = entry.name;
    function.entryName = entry.entryName;
    function.device = device;
    function.functionType = entry.functionType;
    function.dependencies = entry.dependencies;
    function.libraryBytes = entry.libraryBytes;
    function.parsedAIR = entry.parsedAIR;
    function.constants = entry.constants;
    function.glIR = record;
    function.functionInputs = inputs;
    function.glPluginReturn = info;
    return function;
}

// The record is copied before anything else is done with it: the renderer frees its copy when the call returns.
static NSData* directGLRecord(const void* ir, const char* operation, bool& valid)
{
    valid = false;
    uint32_t size = 0;
    if (!ir)
        return nil;
    memcpy(&size, ir, 4);
    if (size < 4 || size > directGLLimit - 4) {
        directGLRefuse(operation, "invalid GLCoreIR length prefix");
        return nil;
    }
    auto* snapshot = [NSMutableData dataWithLength:(size_t)size + 4];
    memcpy(snapshot.mutableBytes, ir, snapshot.length);
    if (memcmp(snapshot.bytes, &size, 4)) {
        directGLRefuse(operation, "unreadable GLCoreIR record");
        return nil;
    }
    valid = true;
    return snapshot;
}

@implementation NAMDirectGLFunction
- (id<MTLFunction>)newFunctionWithPluginData:(NSData*)data bitcodeType:(NSUInteger)kind
{
    // Apple's generator knows kinds 1 and 2; the renderer has only been seen sending 1.
    if ((kind != 1 && kind != 2) || ![data isKindOfClass:NSData.class] || !data.length || data.length > directGLLimit)
        return directGLRefuse("newFunctionWithPluginData", "invalid renderer variant");
    return directGLFunction(self.device, self.glIR, self.functionInputs, self.functionType, [data copy],
                            "newFunctionWithPluginData");
}
@end

@implementation NAMDirectDeviceMethods (DirectGLCoreIR)
- (id<MTLFunction>)newFunctionWithGLCoreIR:(const void*)ir inputsDescription:(dispatch_data_t)inputs
                             functionType:(MTLFunctionType)stage
{
    bool valid = false;
    NSData* record = directGLRecord(ir, "newFunctionWithGLCoreIR", valid);
    if (!valid)
        return nil;
    // The renderer's description of the inputs: a u16 count, then one u16 record per input.
    if (inputs) {
        size_t n = dispatch_data_get_size(inputs);
        const void* bytes = nullptr;
        __attribute__((objc_precise_lifetime)) dispatch_data_t map = dispatch_data_create_map(inputs, &bytes, &n);
        uint16_t count = 0;
        if (!map || !bytes || n < 2)
            return directGLRefuse("newFunctionWithGLCoreIR", "unreadable inputs description");
        memcpy(&count, bytes, 2);
        if (n != 2 + 2 * (size_t)count)
            return directGLRefuse("newFunctionWithGLCoreIR", "input description count differs from its length");
    }
    return directGLFunction(self, record, inputs, stage, nil, "newFunctionWithGLCoreIR");
}
- (id<MTLFunction>)newFunctionWithGLCoreIR:(const void*)ir functionType:(MTLFunctionType)stage
{
    return [self newFunctionWithGLCoreIR:ir inputsDescription:nil functionType:stage];
}
// Apple's Metal framework translates this selector with the same code as GLCoreIR on macOS (its other kind is
// the GLSL ES record of iOS).
- (id<MTLFunction>)newFunctionWithGLIR:(const void*)ir inputsDescription:(dispatch_data_t)inputs
                         functionType:(MTLFunctionType)stage
{
    return [self newFunctionWithGLCoreIR:ir inputsDescription:inputs functionType:stage];
}
// GLSL ES comes from the iOS OpenGL ES framework, whose front end is not part of the macOS system this
// device translates with. Saying so is truthful; letting Apple's device answer would hand back a foreign
// function again.
- (id<MTLFunction>)newFunctionWithGLESIR:(const void*)ir inputsDescription:(dispatch_data_t)inputs
                           functionType:(MTLFunctionType)stage
{
    (void)ir;
    (void)inputs;
    (void)stage;
    return directGLRefuse("newFunctionWithGLESIR", "GLSL ES shaders are not translated on this device");
}
@end
