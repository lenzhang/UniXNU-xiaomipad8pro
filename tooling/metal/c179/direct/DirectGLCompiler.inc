/* SPDX-License-Identifier: MIT */
// GLSL to AIR, in the client, with the system's own GL compiler.
//
// OpenGL on this system is Apple's OpenGL renderer over Metal (label com.apple.metal.gl). Its GLSL front end
// (OpenGL.framework's libGLVMPlugin32023) hands each shader to the device as a GLCoreIR record through
// newFunctionWithGLCoreIR:inputsDescription:functionType:, and each state-dependent variant as plugin data
// through newFunctionWithPluginData:bitcodeType:. Apple's Metal framework wraps the record and lets
// MTLCompiler turn it into AIR: OGLCodeGenService (MTLCompiler.framework) loads the renderer's code generator,
// libGLDPlugin32023.dylib, creates an LLVM module from the record and links the GL helper bodies
// (GLDBuiltins.bc) into it. The same three libraries answer in a client's process, so the Direct device
// runs the same translation here and hands the AIR to its own pipeline: no Apple GPU code is produced and no
// Apple Metal object crosses into a Direct pipeline (pad1, Step 3.6.74: Qianwen Helper, Photo Booth).
//
// One translation at a time on a 16 MiB stack, as the Metal source compiler runs: the generator was written
// for the compiler service's threads. A translation is kept by content (record, inputs, plugin data, stage),
// so a program drawn through several pipeline states translates once per variant.
#include <dlfcn.h>
#include <Foundation/Foundation.h>

// The version Apple's own compiler names (MTLCompiler 384.5, macOS 27.3): its OGLCodeGenService loads the
// generator from this path, and the generator and the GLSL front end are built for this LLVM.
#define DIRECT_GL_COMPILER_VERSION "32023"

// The APIs of the OS shader compiler. Every one is resolved at run time from the libraries below; none is
// linked at build time. (handle, result type, name, argument types)
using LLVMDiagnosticHandler = void (*)(void*, void*);
#define DIRECT_GL_APIS(X)                                                                                            \
    X(llvm, void*, LLVMGetFirstFunction, (void*))                                                                    \
    X(llvm, void*, LLVMGetNextFunction, (void*))                                                                     \
    X(llvm, int, LLVMIsDeclaration, (void*))                                                                         \
    X(llvm, void*, LLVMGetFirstUse, (void*))                                                                         \
    X(llvm, const char*, LLVMGetValueName2, (void*, size_t*))                                                        \
    X(llvm, void*, LLVMCreateMemoryBufferWithMemoryRangeCopy, (const char*, size_t, const char*))                    \
    X(llvm, int, LLVMParseBitcodeInContext2, (void*, void*, void**))                                                 \
    X(llvm, void*, LLVMGetFirstNamedMetadata, (void*))                                                               \
    X(llvm, void, LLVMSetLinkage, (void*, unsigned))                                                                 \
    X(llvm, unsigned, LLVMGetLinkage, (void*))                                                                       \
    X(llvm, int, LLVMLinkModules2, (void*, void*))                                                                   \
    X(llvm, void, LLVMAddGlobalDCEPass, (void*))                                                                     \
    X(llvm, void, LLVMGetNamedMetadataOperands, (void*, const char*, void**))                                        \
    X(llvm, unsigned, LLVMGetMDNodeNumOperands, (void*))                                                             \
    X(llvm, void, LLVMGetMDNodeOperands, (void*, void**))                                                            \
    X(llvm, const char*, LLVMGetMDString, (void*, unsigned*))                                                        \
    X(llvm, void*, LLVMIsAMDString, (void*))                                                                         \
    X(llvm, void*, LLVMIsAMDNode, (void*))                                                                           \
    X(llvm, void*, LLVMIsAConstantInt, (void*))                                                                      \
    X(llvm, unsigned long long, LLVMConstIntGetZExtValue, (void*))                                                   \
    X(llvm, void*, LLVMContextCreate, (void))                                                                        \
    X(llvm, void, LLVMContextDispose, (void*))                                                                       \
    X(llvm, void, LLVMDisposeModule, (void*))                                                                        \
    X(plugin, void, oglCodeGenServiceInitialize, (void))                                                             \
    X(glvm, void*, oglCodeGenServiceGenerateIR, (void*, const void*, size_t))                                        \
    X(plugin, void*, oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData,                                   \
          (void*, const void*, size_t, const void*, size_t, void**, size_t*))                                        \
    X(llvm, unsigned, LLVMGetNamedMetadataNumOperands, (void*, const char*))                                         \
    X(llvm, void*, LLVMGetNamedFunction, (void*, const char*))                                                       \
    X(llvm, void, LLVMSetValueName2, (void*, const char*, size_t))                                                   \
    X(llvm, void*, LLVMWriteBitcodeToMemoryBuffer, (void*))                                                          \
    X(llvm, void, LLVMDisposeMemoryBuffer, (void*))                                                                  \
    X(llvm, size_t, LLVMGetBufferSize, (void*))                                                                      \
    X(llvm, const char*, LLVMGetBufferStart, (void*))                                                                \
    X(llvm, void*, LLVMCreatePassManager, (void))                                                                    \
    X(llvm, void, LLVMDisposePassManager, (void*))                                                                   \
    X(llvm, void, LLVMAddScalarReplAggregatesPass, (void*))                                                          \
    X(llvm, void, LLVMAddFunctionInliningPass, (void*))                                                              \
    X(llvm, void, LLVMAddInstructionCombiningPass, (void*))                                                          \
    X(llvm, unsigned, LLVMRunPassManager, (void*, void*))                                                            \
    X(llvm, void, LLVMContextSetDiagnosticHandler, (void*, LLVMDiagnosticHandler, void*))                              \
    X(llvm, char*, LLVMGetDiagInfoDescription, (void*))                                                              \
    X(llvm, void, LLVMDisposeMessage, (char*))

namespace {

// Plain pointers only: nothing to destroy at exit.
struct DirectGLAPIs {
    void* llvm = nullptr;
    void* glvm = nullptr;
    void* plugin = nullptr;
    const char* failure = nullptr;
    void (*eraseNamedMetadata)(void*) = nullptr;
#define DIRECT_GL_MEMBER(handle, ret, name, args) ret (*name) args = nullptr;
    DIRECT_GL_APIS(DIRECT_GL_MEMBER)
#undef DIRECT_GL_MEMBER
};

DirectGLAPIs& directGLAPIs()
{
    static DirectGLAPIs APIs;
    return APIs;
}

// Once per process, under the compiler lock. A failure names the library or entry point that is missing and is
// final for the process.
static const char* directGLLoad()
{
    auto& a = directGLAPIs();
    if (a.failure || a.plugin)
        return a.failure;
    a.llvm = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/"
                    DIRECT_GL_COMPILER_VERSION "/Libraries/libLLVM.dylib", RTLD_NOW | RTLD_LOCAL);
    a.glvm = dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGLVMPlugin"
                    DIRECT_GL_COMPILER_VERSION ".dylib", RTLD_NOW | RTLD_LOCAL);
    a.plugin = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin"
                      DIRECT_GL_COMPILER_VERSION ".dylib", RTLD_NOW | RTLD_LOCAL);
    if (!a.llvm || !a.glvm || !a.plugin)
        a.failure = !a.llvm ? "the system LLVM (GPUCompiler " DIRECT_GL_COMPILER_VERSION ") is unavailable"
                    : !a.glvm ? "the system GLSL compiler (libGLVMPlugin" DIRECT_GL_COMPILER_VERSION ") is unavailable"
                              : "the system GL code generator (libGLDPlugin" DIRECT_GL_COMPILER_VERSION ") is unavailable";
#define DIRECT_GL_RESOLVE(handle, ret, name, args)                                                                  \
    if (!a.failure && !(a.name = reinterpret_cast<ret (*) args>(dlsym(a.handle, #name))))                           \
        a.failure = #name " is not exported by the system GL compiler";
    if (!a.failure)
        DIRECT_GL_APIS(DIRECT_GL_RESOLVE)
#undef DIRECT_GL_RESOLVE
    if (!a.failure) {
        a.eraseNamedMetadata =
            reinterpret_cast<void (*)(void*)>(dlsym(a.llvm, "_ZN4llvm11NamedMDNode15eraseFromParentEv"));
        if (!a.eraseNamedMetadata)
            a.failure = "the system LLVM does not export NamedMDNode::eraseFromParent";
    }
    if (!a.failure)
        a.oglCodeGenServiceInitialize();
    return a.failure;
}

#include "DirectGLTranslate.inc"

} // namespace
