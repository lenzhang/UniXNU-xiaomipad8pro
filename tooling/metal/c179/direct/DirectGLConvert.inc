// Part of DirectGLCompiler.inc (inside its anonymous namespace): one GLSL record to AIR.
#include <CommonCrypto/CommonDigest.h>

// Caller holds the compiler lock. One LLVM context and module per translation; every object is disposed.
// Fills out.air, or leaves it nil with out.failure naming why; out.info is the code generator's return data
// for a variant (the property list the GL renderer reads back from the pipeline reflection).
static void directGLTranslateLocked(NSData* ir, dispatch_data_t inputs, NSData* variant, NSUInteger stage,
                                    DirectGLTranslation& out)
{
    auto& a = directGLAPIs();
    auto& failure = out.failure;
    auto& difference = out.difference;
    if (const char* why = directGLLoad()) {
        failure = why;
        return;
    }
    if (ir.length < 8 || ir.length > directGLLimit || variant.length > directGLLimit ||
        (inputs && dispatch_data_get_size(inputs) > 2 + 2 * UINT16_MAX) || stage < 1 || stage > 3) {
        failure = "bad request";
        return;
    }
    uint32_t size;
    memcpy(&size, ir.bytes, 4);
    if (size != ir.length - 4) {
        failure = "GLVM length mismatch";
        return;
    }
    const void* inputBytes = nullptr;
    size_t inputSize = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t map =
        inputs ? dispatch_data_create_map(inputs, &inputBytes, &inputSize) : nil;
    NSData* description = [NSData dataWithBytes:inputBytes length:inputSize];

    unsigned char key[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    const uint32_t stageWord = uint32_t(stage);
    CC_SHA256_Update(&hash, &stageWord, sizeof stageWord);
    CC_SHA256_Update(&hash, ir.bytes, CC_LONG(ir.length));
    if (variant.length)
        CC_SHA256_Update(&hash, variant.bytes, CC_LONG(variant.length));
    CC_SHA256_Final(key, &hash);
    NSData* digest = [NSData dataWithBytes:key length:sizeof key];
    @synchronized(directGLCache->entries) {
        if (NSArray* kept = directGLCache->entries[digest]) {
            out.air = kept[0];
            out.info = kept[1] == NSNull.null ? nil : kept[1];
            return;
        }
    }

    struct Cleanup {
        void* context = nullptr;
        void* module = nullptr;
        void* builtins = nullptr;
        void* passManager = nullptr;
        void* buffer = nullptr;
        void* bitcode = nullptr; // GLDBuiltins.bc: LLVMParseBitcodeInContext2 does not take ownership
        ~Cleanup()
        {
            auto& a = directGLAPIs();
            if (buffer) a.LLVMDisposeMemoryBuffer(buffer);
            if (passManager) a.LLVMDisposePassManager(passManager);
            if (builtins) a.LLVMDisposeModule(builtins);
            if (module) a.LLVMDisposeModule(module);
            if (context) a.LLVMContextDispose(context);
            if (bitcode) a.LLVMDisposeMemoryBuffer(bitcode);
        }
    } cleanup;
    const auto* bytes = static_cast<const uint8_t*>(ir.bytes);
    void* returned = nullptr;
    size_t returnedSize = 0;
    cleanup.context = a.LLVMContextCreate();
    a.LLVMContextSetDiagnosticHandler(cleanup.context, directGLNoteDiagnostic, nullptr);
    directGLDiagnostic = &out.diagnostic;
    struct DiagnosticScope {
        ~DiagnosticScope() { directGLDiagnostic = nullptr; }
    } diagnosticScope;
    if (!variant.length) {
        cleanup.module = a.oglCodeGenServiceGenerateIR(cleanup.context, bytes + 4, size);
        if (!cleanup.module) {
            failure = "GLVM base did not produce AIR";
            return;
        }
        void* entry = a.LLVMGetNamedFunction(cleanup.module, "#main");
        if (entry) {
            if (a.LLVMGetNamedFunction(cleanup.module, "__main")) {
                failure = "ambiguous base entry";
                return;
            }
            a.LLVMSetValueName2(entry, "__main", 6);
        }
    } else {
        cleanup.module = a.oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData(
            cleanup.context, bytes + 4, size, variant.bytes, variant.length, &returned, &returnedSize);
    }
    static const char* const stages[] = {"", "air.vertex", "air.fragment", "air.kernel"};
    if (!cleanup.module || !a.LLVMGetNamedFunction(cleanup.module, "__main") ||
        a.LLVMGetNamedMetadataNumOperands(cleanup.module, stages[stage]) != 1) {
        failure = "missing entry or stage mismatch";
        return;
    }
    if (!variant.length) {
        // A differing description is not a failed build: the AIR metadata carries the layout the GLSL compiler
        // generated the function for, so the pipeline is built from that, and the difference is named once.
        if (directGLCompareInputs(cleanup.module, stages[stage], description, difference) < 0) {
            failure = difference;
            return;
        }
    }
    // Prefer the renderer's function bodies over matching their spelling to an AIR intrinsic. Link-once
    // definitions let LLVM import just the dependency closure, including internal tables.
    bool needBodies = false;
    for (void* function = a.LLVMGetFirstFunction(cleanup.module); function; function = a.LLVMGetNextFunction(function)) {
        if (!a.LLVMIsDeclaration(function) || !a.LLVMGetFirstUse(function))
            continue;
        size_t n = 0;
        const char* name = a.LLVMGetValueName2(function, &n);
        if (n < 8 || memcmp(name, "gld_air.", 8))
            continue;
        if (!cleanup.builtins) {
            NSData* bc = [NSData dataWithContentsOfFile:@(directGLBuiltinsPath)];
            if (!bc || bc.length > directGLLimit) {
                failure = "GLDBuiltins unavailable";
                return;
            }
            cleanup.bitcode = a.LLVMCreateMemoryBufferWithMemoryRangeCopy(
                static_cast<const char*>(bc.bytes), bc.length, "GLDBuiltins");
            if (a.LLVMParseBitcodeInContext2(cleanup.context, cleanup.bitcode, &cleanup.builtins) || !cleanup.builtins) {
                failure = "invalid system GLDBuiltins";
                return;
            }
        }
        std::string symbol(name, n);
        void* body = a.LLVMGetNamedFunction(cleanup.builtins, symbol.c_str());
        if (body && !a.LLVMIsDeclaration(body)) {
            needBodies = true;
            break;
        }
    }
    if (needBodies) {
        while (void* metadata = a.LLVMGetFirstNamedMetadata(cleanup.builtins))
            a.eraseNamedMetadata(metadata);
        for (void* function = a.LLVMGetFirstFunction(cleanup.builtins); function; function = a.LLVMGetNextFunction(function))
            if (!a.LLVMIsDeclaration(function) && a.LLVMGetLinkage(function) == 0)
                a.LLVMSetLinkage(function, 3); // LLVMLinkOnceODRLinkage
        const int linked = a.LLVMLinkModules2(cleanup.module, cleanup.builtins);
        cleanup.builtins = nullptr; // LLVMLinkModules2 consumes the source module
        if (linked) {
            failure = "GLDBuiltins link failed";
            return;
        }
    }
    // GLVM emits the pre-SSA shader. Promote local aggregates and inline the generator's wrapper.
    cleanup.passManager = a.LLVMCreatePassManager();
    a.LLVMAddScalarReplAggregatesPass(cleanup.passManager);
    a.LLVMAddFunctionInliningPass(cleanup.passManager);
    a.LLVMAddInstructionCombiningPass(cleanup.passManager);
    a.LLVMAddGlobalDCEPass(cleanup.passManager);
    a.LLVMRunPassManager(cleanup.passManager, cleanup.module);
    cleanup.buffer = a.LLVMWriteBitcodeToMemoryBuffer(cleanup.module);
    const size_t length = cleanup.buffer ? a.LLVMGetBufferSize(cleanup.buffer) : 0;
    if (!length || length > directGLLimit || returnedSize > directGLLimit || (returnedSize && !returned)) {
        failure = "compiler output size";
        return;
    }
    out.air = [NSData dataWithBytes:a.LLVMGetBufferStart(cleanup.buffer) length:length];
    out.info = returnedSize ? [NSData dataWithBytes:returned length:returnedSize] : nil;
    @synchronized(directGLCache->entries) {
        [directGLCache->order addObject:digest];
        directGLCache->entries[digest] = @[out.air, out.info ?: NSNull.null];
        while (directGLCache->order.count > directGLCacheEntries) {
            [directGLCache->entries removeObjectForKey:directGLCache->order[0]];
            [directGLCache->order removeObjectAtIndex:0];
        }
    }
}

// The entry point: serialized, on a 16 MiB stack, kept by content. nil with *failure naming why: the system
// compiler is missing, the record is malformed or the generator refuses it.
static NSData* directGLTranslate(NSData* ir, dispatch_data_t inputs, NSData* variant, NSUInteger stage,
                                 NSData** info, std::string* failure)
{
    if (info) *info = nil;
    failure->clear();
    auto translation = std::make_shared<DirectGLTranslation>();
    const bool ran = onLargeStack(directGLLock, ^(void) {
        directGLTranslateLocked(ir, inputs, variant, stage, *translation);
    });
    if (!ran) {
        *failure = "the GL compiler did not answer in time";
        return nil;
    }
    *failure = translation->failure;
    if (!translation->air) {
        if (failure->empty())
            *failure = "the GL compiler did not translate the record";
        if (!translation->diagnostic.empty())
            *failure += ": " + translation->diagnostic;
        return nil;
    }
    if (translation->difference.size()) {
        static std::atomic_flag noted = ATOMIC_FLAG_INIT;
        if (!noted.test_and_set(std::memory_order_relaxed))
            fprintf(stderr, "native-metal direct: GL input description differs from the AIR inputs (%s); "
                            "building from the AIR metadata\n", translation->difference.c_str());
    }
    if (info) *info = translation->info;
    return translation->air;
}
