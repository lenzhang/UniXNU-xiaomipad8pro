// In-process GLVM translation for clients whose sandbox refuses nam-gl-compiler.
// The worker remains the primary lane. This file has no alarm, exit, or abort path.
#include "GLCoreIRProtocol.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr char pluginPath[] =
    "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib";
constexpr char glvmPath[] = "/System/Library/Frameworks/OpenGL.framework/Libraries/libGLVMPlugin32023.dylib";
constexpr char llvmPath[] =
    "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib";

extern "C" {
void *LLVMGetFirstFunction(void *); void *LLVMGetNextFunction(void *); int LLVMIsDeclaration(void *);
void *LLVMGetFirstUse(void *); const char *LLVMGetValueName2(void *, size_t *);
void *LLVMCreateMemoryBufferWithMemoryRangeCopy(const char *, size_t, const char *);
int LLVMParseBitcodeInContext2(void *, void *, void **); void *LLVMGetFirstNamedMetadata(void *);
void LLVMSetLinkage(void *, unsigned); unsigned LLVMGetLinkage(void *); int LLVMLinkModules2(void *, void *);
void LLVMAddGlobalDCEPass(void *); void LLVMGetNamedMetadataOperands(void *, const char *, void **);
unsigned LLVMGetMDNodeNumOperands(void *); void LLVMGetMDNodeOperands(void *, void **);
const char *LLVMGetMDString(void *, unsigned *); void *LLVMIsAMDString(void *); void *LLVMIsAMDNode(void *);
void *LLVMIsAConstantInt(void *); unsigned long long LLVMConstIntGetZExtValue(void *);
void *LLVMContextCreate(); void LLVMContextDispose(void *); void LLVMDisposeModule(void *);
void oglCodeGenServiceInitialize(); void *oglCodeGenServiceGenerateIR(void *, const void *, size_t);
void *oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData(void *, const void *, size_t, const void *,
                                                                   size_t, void **, size_t *);
unsigned LLVMGetNamedMetadataNumOperands(void *, const char *); void *LLVMGetNamedFunction(void *, const char *);
void LLVMSetValueName2(void *, const char *, size_t); void *LLVMWriteBitcodeToMemoryBuffer(void *);
void LLVMDisposeMemoryBuffer(void *); size_t LLVMGetBufferSize(void *); const char *LLVMGetBufferStart(void *);
void *LLVMCreatePassManager(); void LLVMDisposePassManager(void *);
void LLVMAddScalarReplAggregatesPass(void *); void LLVMAddFunctionInliningPass(void *);
void LLVMAddInstructionCombiningPass(void *); unsigned LLVMRunPassManager(void *, void *);
}

struct APIs {
    void *llvm = nullptr, *glvm = nullptr, *plugin = nullptr;
    NSString *failure = nil;
#define NB_GL_API(name) decltype(&::name) name = nullptr
    NB_GL_API(LLVMGetFirstFunction); NB_GL_API(LLVMGetNextFunction); NB_GL_API(LLVMIsDeclaration);
    NB_GL_API(LLVMGetFirstUse); NB_GL_API(LLVMGetValueName2);
    NB_GL_API(LLVMCreateMemoryBufferWithMemoryRangeCopy); NB_GL_API(LLVMParseBitcodeInContext2);
    NB_GL_API(LLVMGetFirstNamedMetadata); NB_GL_API(LLVMSetLinkage); NB_GL_API(LLVMGetLinkage);
    NB_GL_API(LLVMLinkModules2); NB_GL_API(LLVMAddGlobalDCEPass); NB_GL_API(LLVMGetNamedMetadataOperands);
    NB_GL_API(LLVMGetMDNodeNumOperands); NB_GL_API(LLVMGetMDNodeOperands); NB_GL_API(LLVMGetMDString);
    NB_GL_API(LLVMIsAMDString); NB_GL_API(LLVMIsAMDNode); NB_GL_API(LLVMIsAConstantInt);
    NB_GL_API(LLVMConstIntGetZExtValue); NB_GL_API(LLVMContextCreate); NB_GL_API(LLVMContextDispose);
    NB_GL_API(LLVMDisposeModule); NB_GL_API(oglCodeGenServiceInitialize); NB_GL_API(oglCodeGenServiceGenerateIR);
    NB_GL_API(oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData);
    NB_GL_API(LLVMGetNamedMetadataNumOperands); NB_GL_API(LLVMGetNamedFunction); NB_GL_API(LLVMSetValueName2);
    NB_GL_API(LLVMWriteBitcodeToMemoryBuffer); NB_GL_API(LLVMDisposeMemoryBuffer); NB_GL_API(LLVMGetBufferSize);
    NB_GL_API(LLVMGetBufferStart); NB_GL_API(LLVMCreatePassManager); NB_GL_API(LLVMDisposePassManager);
    NB_GL_API(LLVMAddScalarReplAggregatesPass); NB_GL_API(LLVMAddFunctionInliningPass);
    NB_GL_API(LLVMAddInstructionCombiningPass); NB_GL_API(LLVMRunPassManager);
#undef NB_GL_API
    void (*eraseNamedMetadata)(void *) = nullptr;
};

[[clang::no_destroy]] static APIs a;
static dispatch_once_t compilerOnce;
static void initializeCompiler() {
    a.llvm = dlopen(llvmPath, RTLD_NOW | RTLD_LOCAL);
    a.glvm = dlopen(glvmPath, RTLD_NOW | RTLD_LOCAL);
    a.plugin = dlopen(pluginPath, RTLD_NOW | RTLD_LOCAL);
    if (!a.llvm || !a.glvm || !a.plugin) {
        a.failure = @"system GL compiler 32023 unavailable";
        return;
    }
#define RESOLVE(handle, name) do { \
    a.name = reinterpret_cast<decltype(&::name)>(dlsym(handle, #name)); \
    if (!a.name) { a.failure = [NSString stringWithFormat:@"%s unavailable", #name]; return; } \
} while (0)
    RESOLVE(a.llvm, LLVMContextCreate); RESOLVE(a.llvm, LLVMContextDispose);
    RESOLVE(a.llvm, LLVMDisposeModule); RESOLVE(a.llvm, LLVMGetNamedMetadataNumOperands);
    RESOLVE(a.llvm, LLVMGetNamedFunction); RESOLVE(a.llvm, LLVMSetValueName2);
    RESOLVE(a.llvm, LLVMWriteBitcodeToMemoryBuffer); RESOLVE(a.llvm, LLVMDisposeMemoryBuffer);
    RESOLVE(a.llvm, LLVMGetBufferSize); RESOLVE(a.llvm, LLVMGetBufferStart);
    RESOLVE(a.llvm, LLVMCreatePassManager); RESOLVE(a.llvm, LLVMDisposePassManager);
    RESOLVE(a.llvm, LLVMAddScalarReplAggregatesPass); RESOLVE(a.llvm, LLVMAddFunctionInliningPass);
    RESOLVE(a.llvm, LLVMAddInstructionCombiningPass); RESOLVE(a.llvm, LLVMRunPassManager);
    RESOLVE(a.plugin, oglCodeGenServiceInitialize); RESOLVE(a.glvm, oglCodeGenServiceGenerateIR);
    RESOLVE(a.plugin, oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData);
    RESOLVE(a.llvm, LLVMGetNamedMetadataOperands); RESOLVE(a.llvm, LLVMGetMDNodeNumOperands);
    RESOLVE(a.llvm, LLVMGetMDNodeOperands); RESOLVE(a.llvm, LLVMGetMDString);
    RESOLVE(a.llvm, LLVMIsAMDString); RESOLVE(a.llvm, LLVMIsAMDNode);
    RESOLVE(a.llvm, LLVMIsAConstantInt); RESOLVE(a.llvm, LLVMConstIntGetZExtValue);
    RESOLVE(a.llvm, LLVMGetFirstFunction); RESOLVE(a.llvm, LLVMGetNextFunction);
    RESOLVE(a.llvm, LLVMIsDeclaration); RESOLVE(a.llvm, LLVMGetFirstUse); RESOLVE(a.llvm, LLVMGetValueName2);
    RESOLVE(a.llvm, LLVMCreateMemoryBufferWithMemoryRangeCopy); RESOLVE(a.llvm, LLVMParseBitcodeInContext2);
    RESOLVE(a.llvm, LLVMSetLinkage); RESOLVE(a.llvm, LLVMGetLinkage); RESOLVE(a.llvm, LLVMLinkModules2);
    RESOLVE(a.llvm, LLVMGetFirstNamedMetadata); RESOLVE(a.llvm, LLVMAddGlobalDCEPass);
    a.eraseNamedMetadata = (void (*)(void *))dlsym(a.llvm, "_ZN4llvm11NamedMDNode15eraseFromParentEv");
    if (!a.eraseNamedMetadata) { a.failure = @"cannot isolate GLDBuiltins module metadata"; return; }
#undef RESOLVE
    a.oglCodeGenServiceInitialize();
}

static NSData *refuse(NSString **reason, NSString *text) {
    if (reason) *reason = text;
    return nil;
}

// Return 0 for a match, 1 for a named difference, -1 for an unreadable description or AIR metadata.
static int compareInputs(void *module, const char *stage, NSData *description, std::string &difference) {
    difference.clear();
    if (!description.length) return 0;
    auto children = [&](void *node) {
        std::vector<void *> values;
        if (node && a.LLVMIsAMDNode(node)) {
            auto n = a.LLVMGetMDNodeNumOperands(node);
            if (n && n <= 65536) { values.resize(n); a.LLVMGetMDNodeOperands(node, values.data()); }
        }
        return values;
    };
    auto text = [&](void *value) -> std::string {
        unsigned n = 0;
        const char *p = value && a.LLVMIsAMDString(value) ? a.LLVMGetMDString(value, &n) : nullptr;
        return p ? std::string(p, n) : std::string();
    };
    void *entry = nullptr;
    a.LLVMGetNamedMetadataOperands(module, stage, &entry);
    auto fields = children(entry);
    if (fields.size() < 3) {
        difference = std::string("the AIR ") + stage + " metadata has no input list";
        return -1;
    }
    std::string slotTypes[64];
    for (void *arg : children(fields[2])) {
        auto fields = children(arg);
        if (fields.size() < 2) continue;
        auto role = text(fields[1]);
        if (role != "air.vertex_input" && role != "air.fragment_input") continue;
        unsigned long long slot = 64;
        std::string name;
        for (size_t i = 2; i < fields.size(); ++i) {
            auto key = text(fields[i]);
            if (key == "air.arg_type_name" && i + 1 < fields.size()) name = text(fields[i + 1]);
            if (role == "air.vertex_input" && key == "air.location_index" && i + 1 < fields.size() &&
                a.LLVMIsAConstantInt(fields[i + 1])) slot = a.LLVMConstIntGetZExtValue(fields[i + 1]);
            if (role == "air.fragment_input" && key.compare(0, 9, "user(slot") == 0) {
                unsigned n; int consumed = 0;
                if (sscanf(key.c_str(), "user(slot%u)%n", &n, &consumed) == 1 && consumed == (int)key.size()) slot = n;
            }
        }
        if (slot < 64) slotTypes[slot] = name;
    }
    uint16_t count;
    const uint8_t *data = (const uint8_t *)description.bytes;
    if (description.length < 2) {
        difference = "the input description holds " + std::to_string(description.length) +
                     " byte(s); its count alone needs 2";
        return -1;
    }
    memcpy(&count, data, 2);
    if (description.length != 2u + 2u * count) {
        difference = "the input description is " + std::to_string(description.length) + " bytes for a count of " +
                     std::to_string(count) + " (2 + 2 x count expected)";
        return -1;
    }
    struct Scalar { unsigned first; const char *name; };
    static const Scalar scalars[] = {
        {MTLDataTypeFloat, "float"}, {MTLDataTypeHalf, "half"}, {MTLDataTypeInt, "int"},
        {MTLDataTypeUInt, "uint"}, {MTLDataTypeShort, "short"}, {MTLDataTypeUShort, "ushort"},
        {MTLDataTypeChar, "char"}, {MTLDataTypeUChar, "uchar"}, {MTLDataTypeBool, "bool"}};
    unsigned differing = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint16_t record;
        memcpy(&record, data + 2 + 2 * i, 2);
        if (record & 3) continue;
        unsigned type = (record >> 2) & 63, slot = (record >> 8) & 63;
        std::string renderer = "type " + std::to_string(type);
        for (auto scalar : scalars) if (type >= scalar.first && type < scalar.first + 4) {
            renderer = scalar.name;
            if (type > scalar.first) renderer += std::to_string(type - scalar.first + 1);
            break;
        }
        if (renderer == slotTypes[slot]) continue;
        if (++differing <= 8) {
            if (differing > 1) difference += "; ";
            difference += "slot " + std::to_string(slot) + ": renderer " + renderer + ", AIR " +
                          (slotTypes[slot].empty() ? std::string("none") : slotTypes[slot]);
        }
    }
    if (differing > 8) difference += "; and " + std::to_string(differing - 8) + " more";
    return differing ? 1 : 0;
}

[[clang::no_destroy]] static std::mutex conversionMutex;
static NSData *convert(NSData *ir, dispatch_data_t inputs, NSData *variant, NSUInteger stage,
                       NSData **info, NSString **reason) {
    // The API is process-global. Keep the dedicated thread's one compile at a time explicit as well.
    std::lock_guard<std::mutex> serialized(conversionMutex);
    dispatch_once(&compilerOnce, ^{ initializeCompiler(); });
    if (a.failure) return refuse(reason, a.failure);
    if (ir.length < 8 || ir.length > nbGLLimit || variant.length > nbGLLimit ||
        (inputs && dispatch_data_get_size(inputs) > 2 + 2 * UINT16_MAX) || stage < 1 || stage > 3)
        return refuse(reason, @"bad request");
    uint32_t size;
    memcpy(&size, ir.bytes, 4);
    if (size != ir.length - 4) return refuse(reason, @"GLVM length mismatch");
    const void *inputBytes = nullptr; size_t inputSize = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t map =
        inputs ? dispatch_data_create_map(inputs, &inputBytes, &inputSize) : nil;
    NSData *description = [NSData dataWithBytes:inputBytes length:inputSize];

    struct Cleanup {
        void *ctx = nullptr, *module = nullptr, *builtins = nullptr, *pm = nullptr, *buffer = nullptr;
        void *bitcode = nullptr;  // GLDBuiltins.bc: LLVMParseBitcodeInContext2 does not take ownership.
        ~Cleanup() {
            if (buffer) a.LLVMDisposeMemoryBuffer(buffer);
            if (pm) a.LLVMDisposePassManager(pm);
            if (builtins) a.LLVMDisposeModule(builtins);
            if (module) a.LLVMDisposeModule(module);
            if (ctx) a.LLVMContextDispose(ctx);
            if (bitcode) a.LLVMDisposeMemoryBuffer(bitcode);
        }
    } cleanup;
    cleanup.ctx = a.LLVMContextCreate();
    void *returned = nullptr; size_t returnedSize = 0;
    const uint8_t *bytes = (const uint8_t *)ir.bytes;
    if (!variant.length) {
        cleanup.module = a.oglCodeGenServiceGenerateIR(cleanup.ctx, bytes + 4, size);
        if (!cleanup.module) return refuse(reason, @"GLVM base did not produce AIR");
        void *entry = a.LLVMGetNamedFunction(cleanup.module, "#main");
        if (entry) {
            if (a.LLVMGetNamedFunction(cleanup.module, "__main")) return refuse(reason, @"ambiguous base entry");
            a.LLVMSetValueName2(entry, "__main", 6);
        }
    } else {
        cleanup.module = a.oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData(
            cleanup.ctx, bytes + 4, size, variant.bytes, variant.length, &returned, &returnedSize);
    }
    const char *stages[] = {"", "air.vertex", "air.fragment", "air.kernel"};
    if (!cleanup.module || !a.LLVMGetNamedFunction(cleanup.module, "__main") ||
        a.LLVMGetNamedMetadataNumOperands(cleanup.module, stages[stage]) != 1)
        return refuse(reason, @"missing entry or stage mismatch");
    if (!variant.length) {
        std::string difference;
        int match = compareInputs(cleanup.module, stages[stage], description, difference);
        if (match < 0) return refuse(reason, @(difference.c_str()));
        if (match > 0)
            fprintf(stderr, "NAM GL compiler: input description differs from the AIR %s inputs (%s); building from the "
                            "AIR metadata\n", stages[stage], difference.c_str());
    }
    bool needBodies = false;
    for (void *f = a.LLVMGetFirstFunction(cleanup.module); f; f = a.LLVMGetNextFunction(f)) {
        if (!a.LLVMIsDeclaration(f) || !a.LLVMGetFirstUse(f)) continue;
        size_t n = 0; const char *name = a.LLVMGetValueName2(f, &n);
        if (n < 8 || memcmp(name, "gld_air.", 8)) continue;
        if (!cleanup.builtins) {
            NSData *bc = [NSData dataWithContentsOfFile:
                @"/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/Resources/GLDBuiltins.bc"];
            if (!bc || bc.length > nbGLLimit) return refuse(reason, @"GLDBuiltins unavailable");
            cleanup.bitcode =
                a.LLVMCreateMemoryBufferWithMemoryRangeCopy((const char *)bc.bytes, bc.length, "GLDBuiltins");
            if (a.LLVMParseBitcodeInContext2(cleanup.ctx, cleanup.bitcode, &cleanup.builtins) || !cleanup.builtins)
                return refuse(reason, @"invalid system GLDBuiltins");
        }
        std::string symbol(name, n);
        void *body = a.LLVMGetNamedFunction(cleanup.builtins, symbol.c_str());
        if (body && !a.LLVMIsDeclaration(body)) { needBodies = true; break; }
    }
    if (needBodies) {
        while (void *md = a.LLVMGetFirstNamedMetadata(cleanup.builtins)) a.eraseNamedMetadata(md);
        for (void *f = a.LLVMGetFirstFunction(cleanup.builtins); f; f = a.LLVMGetNextFunction(f))
            if (!a.LLVMIsDeclaration(f) && a.LLVMGetLinkage(f) == 0) a.LLVMSetLinkage(f, 3);
        int linked = a.LLVMLinkModules2(cleanup.module, cleanup.builtins);
        cleanup.builtins = nullptr;  // LLVMLinkModules2 consumes the source module.
        if (linked) return refuse(reason, @"GLDBuiltins link failed");
    }
    cleanup.pm = a.LLVMCreatePassManager();
    a.LLVMAddScalarReplAggregatesPass(cleanup.pm); a.LLVMAddFunctionInliningPass(cleanup.pm);
    a.LLVMAddInstructionCombiningPass(cleanup.pm); a.LLVMAddGlobalDCEPass(cleanup.pm);
    a.LLVMRunPassManager(cleanup.pm, cleanup.module);
    cleanup.buffer = a.LLVMWriteBitcodeToMemoryBuffer(cleanup.module);
    size_t length = cleanup.buffer ? a.LLVMGetBufferSize(cleanup.buffer) : 0;
    if (!length || length > nbGLLimit || returnedSize > nbGLLimit || (returnedSize && !returned))
        return refuse(reason, @"compiler output size");
    NSData *air = [NSData dataWithBytes:a.LLVMGetBufferStart(cleanup.buffer) length:length];
    if (info) *info = returnedSize ? [NSData dataWithBytes:returned length:returnedSize] : nil;
    return air;
}

struct Job {
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    NSData *ir = nil, *variant = nil, *air = nil, *info = nil;
    dispatch_data_t inputs = nil;
    NSUInteger stage = 0;
    NSString *reason = nil;
};

struct Scheduler {
    std::mutex mutex;
    std::condition_variable ready;
    std::queue<std::shared_ptr<Job>> jobs;

    Scheduler() { std::thread(&Scheduler::loop, this).detach(); }
    void loop() {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [&] { return !jobs.empty(); });
                job = jobs.front(); jobs.pop();
            }
            @autoreleasepool {
                NSData *compiledInfo = nil; NSString *compiledReason = nil;
                NSData *compiledAir = convert(job->ir, job->inputs, job->variant, job->stage,
                                              &compiledInfo, &compiledReason);
                job->air = compiledAir; job->info = compiledInfo; job->reason = compiledReason;
            }
            { std::lock_guard<std::mutex> lock(job->mutex); job->done = true; }
            job->ready.notify_one();
        }
    }
};

static Scheduler &scheduler() {
    // Never destroy the queue or its CVs: a timed-out compile may still be using them at process exit.
    static Scheduler *instance = new Scheduler();
    return *instance;
}
static std::atomic<bool> disabledAfterTimeout{false};
} // namespace

extern "C" __attribute__((visibility("hidden")))
NSData *nbGLConvertInProcess(NSData *ir, dispatch_data_t inputs, NSData *variant, NSUInteger stage,
                             NSData **info, NSString **reason) {
    if (info) *info = nil;
    if (reason) *reason = nil;
    if (disabledAfterTimeout.load(std::memory_order_relaxed))
        return refuse(reason, @"in-process compile timed out");
    try {
        auto job = std::make_shared<Job>();
        job->ir = ir; job->inputs = inputs; job->variant = variant; job->stage = stage;
        Scheduler &serial = scheduler();
        {
            std::lock_guard<std::mutex> lock(serial.mutex);
            if (disabledAfterTimeout.load(std::memory_order_relaxed))
                return refuse(reason, @"in-process compile timed out");
            serial.jobs.push(job);
        }
        serial.ready.notify_one();
        std::unique_lock<std::mutex> lock(job->mutex);
        if (!job->ready.wait_for(lock, std::chrono::seconds(20), [&] { return job->done; })) {
            disabledAfterTimeout.store(true, std::memory_order_relaxed);
            return refuse(reason, @"in-process compile timed out");
        }
        if (!job->air) return refuse(reason, job->reason ?: @"in-process compile failed");
        if (info) *info = job->info;
        return job->air;
    } catch (const std::exception &error) {
        return refuse(reason, [NSString stringWithFormat:@"in-process compiler setup: %s", error.what()]);
    } catch (...) {
        return refuse(reason, @"in-process compiler setup failed");
    }
}
