// SPDX-License-Identifier: MIT
// Host checks of the Direct source compiler's transport (DirectCompilerService.inc inside the generated
// DirectSourceCompiler.inc, extract-source-compiler.py): Metal source compiles in Apple's MTLCompilerService, byte-identical
// to the in-process compiler; an app image exporting weak LLVM definitions (Blender's liboslexec shape) no longer meets the
// compiler; a killed or hung service costs one bounded request and is replaced. Driven by compiler-service-host.py.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <memory>
#include <mutex>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "service/DirectTarget.h"

#ifndef TEST_WAIT_MS
#define TEST_WAIT_MS 8000
#endif
struct TestWaitSite {
    std::atomic<uint64_t> timeouts{0};
    void timeout() { timeouts.fetch_add(1); }
};
static TestWaitSite directCompilerWait;
static constexpr auto directCompileWaitLimit = std::chrono::milliseconds(TEST_WAIT_MS);

// The driver's side of the Direct compiler transport, present for the device class's methods.
extern "C" void piano_target_connect(piano_target_transport, void*) {}
extern "C" void piano_target_identity(uint8_t identity[32]) { memset(identity, 0, 32); }

namespace {
#include "DirectSourceCompiler.inc"
} // namespace

static int gFailures = 0;
static void check(bool condition, const char* what)
{
    printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition)
        gFailures++;
}

// The reference: the same request answered by Apple's compiler library in this process, on a stack as deep as the service's.
static NSData* codeGenRequestInProcess(uint32_t type, const std::vector<uint8_t>& request, NSString** warnings, NSString** failure)
{
    typedef void (^Reply)(int32_t, const void*, size_t, const char*);
    void* library = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
    const auto create = reinterpret_cast<void* (*)(const char*)>(dlsym(library, "MTLCodeGenServiceCreate"));
    const auto build = reinterpret_cast<void (*)(void*, void*, uint32_t, const void*, size_t, Reply)>(
        dlsym(library, "MTLCodeGenServiceBuildRequest"));
    static void* service = create("");
    __block NSData* metallib = nil;
    __block NSString *warned = nil, *failed = nil;
    NSThread* thread = [[NSThread alloc] initWithBlock:^{
        build(service, nullptr, type, request.data(), request.size(),
              ^(int32_t status, const void* reply, size_t length, const char* message) {
                  uint32_t sizes[2]{}; // of the header and of the warnings
                  if (status || length < 16) {
                      failed = @(message ?: "no reply");
                      return;
                  }
                  memcpy(sizes, static_cast<const uint8_t*>(reply) + 8, sizeof sizes);
                  const auto* bytes = static_cast<const uint8_t*>(reply) + sizes[0];
                  warned = [[NSString alloc] initWithBytes:bytes length:sizes[1] encoding:NSUTF8StringEncoding];
                  metallib = [NSData dataWithBytes:bytes + sizes[1] length:length - sizes[0] - sizes[1]];
              });
    }];
    thread.stackSize = 16u << 20;
    [thread start];
    while (!thread.finished)
        usleep(500);
    *warnings = warned;
    *failure = failed;
    return metallib;
}

static std::vector<uint8_t> sourceRequest(NSString* source, NSString* arguments)
{
    // compileMetalSource's request 13, built the same way.
    NSData* text = [source dataUsingEncoding:NSUTF8StringEncoding];
    const char* options = arguments.UTF8String;
    const uint64_t sourceBytes = (text.length + 1 + 3) & ~uint64_t(3), optionBytes = strlen(options) + 1;
    std::vector<uint8_t> request(16 + sourceBytes + optionBytes, 0);
    memcpy(request.data(), &sourceBytes, 8);
    memcpy(request.data() + 8, &optionBytes, 8);
    memcpy(request.data() + 16, text.bytes, text.length);
    memcpy(request.data() + 16 + sourceBytes, options, optionBytes);
    return request;
}

// Compiler images (MTLCompiler.framework, GPUCompiler.framework's LLVM) that were not already loaded when main began:
// Metal.framework itself links a few GPUCompiler libraries (libllvm-flatbuffers) at launch.
static std::vector<std::string>& launchImages()
{
    static auto* images = new std::vector<std::string>;
    return *images;
}
static void noteLaunchImages()
{
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++)
        if (const char* name = _dyld_get_image_name(i))
            launchImages().push_back(name);
}
static bool compilerImageLoaded()
{
    bool loaded = false;
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const char* name = _dyld_get_image_name(i);
        if (!name || (!strstr(name, "/MTLCompiler.framework/") && !strstr(name, "/GPUCompiler.framework/")))
            continue;
        if (std::find(launchImages().begin(), launchImages().end(), name) != launchImages().end())
            continue;
        printf("     loaded since launch: %s\n", name);
        loaded = true;
    }
    return loaded;
}

static NSString* bigSource(unsigned functions)
{
    NSMutableString* text = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"];
    for (unsigned i = 0; i < functions; i++)
        [text appendFormat:@"kernel void k%u(device float4 *a [[buffer(0)]], texture2d<float> t [[texture(0)]], sampler s "
                           @"[[sampler(0)]], uint i [[thread_position_in_grid]]) { float4 v = a[i]; for (int j = 0; j < 16; j++) "
                           @"{ v = sin(v) * cos(v + float(j)) + t.sample(s, float2(v.xy)) * %u.0f; } a[i] = v; }\n", i, i + 1];
    return text;
}

// corpus FILE...: every file through the service, then every file in process; identical results.
static void corpus(int count, char** files)
{
    NSString* arguments = compileArguments(nil);
    std::vector<NSData*> viaService, inProcess;
    std::vector<NSString*> failService, failProcess;
    for (int i = 0; i < count; i++) {
        NSString* source = [NSString stringWithContentsOfFile:@(files[i]) encoding:NSUTF8StringEncoding error:nil];
        NSString *warnings = nil, *failure = nil;
        viaService.push_back(codeGenRequest(13, sourceRequest(source ?: @"", arguments), &warnings, &failure));
        failService.push_back(failure);
    }
    DirectCompilerService& service = directCompilerService();
    check(service.requests.load() == uint64_t(count), "corpus: every request went to the compiler service");
    check(!compilerImageLoaded(), "corpus: no MTLCompiler/GPUCompiler image in the client after the service compiles");
    unsigned same = 0, compiled = 0;
    for (int i = 0; i < count; i++) {
        NSString* source = [NSString stringWithContentsOfFile:@(files[i]) encoding:NSUTF8StringEncoding error:nil];
        NSString *warnings = nil, *failure = nil;
        NSData* local = codeGenRequestInProcess(13, sourceRequest(source ?: @"", arguments), &warnings, &failure);
        const bool match = (local && viaService[i] && [local isEqualToData:viaService[i]]) || (!local && !viaService[i]);
        if (match)
            same++;
        if (local)
            compiled++;
        if (!match)
            printf("     differs: %s (service %s, in process %s)\n", files[i],
                   viaService[i] ? "compiled" : failService[i].UTF8String, local ? "compiled" : failure.UTF8String);
    }
    printf("     corpus: %u/%d identical, %u compiled\n", same, count, compiled);
    check(same == (unsigned)count, "corpus: service and in-process results byte-identical");
    check(compiled * 2 >= (unsigned)count, "corpus: at least half the corpus compiles");
}

// weak-llvm DYLIB: an app image that exports weak LLVM definitions which abort when called (liboslexec's shape).
static void weakLlvm(const char* dylib)
{
    void* fake = dlopen(dylib, RTLD_NOW | RTLD_GLOBAL);
    check(fake != nullptr, "weak-llvm: the fake LLVM image loaded");
    NSString* source = [NSString stringWithContentsOfFile:@(getenv("TEST_SHADER")) encoding:NSUTF8StringEncoding error:nil];
    NSString *warnings = nil, *failure = nil;
    NSData* library = codeGenRequest(13, sourceRequest(source, compileArguments(nil)), &warnings, &failure);
    check(library.length > 0, "weak-llvm: Metal source compiled with the weak LLVM image loaded");
    check(!compilerImageLoaded(), "weak-llvm: the compiler never entered the client");
}

// in-process-weak-llvm DYLIB: the same compile in process (informational; the parent reports how it ended).
static void inProcessWeakLlvm(const char* dylib)
{
    dlopen(dylib, RTLD_NOW | RTLD_GLOBAL);
    NSString* source = [NSString stringWithContentsOfFile:@(getenv("TEST_SHADER")) encoding:NSUTF8StringEncoding error:nil];
    NSString *warnings = nil, *failure = nil;
    NSData* library = codeGenRequestInProcess(13, sourceRequest(source, compileArguments(nil)), &warnings, &failure);
    printf("in-process with weak LLVM: %s\n", library.length ? "compiled" : failure.UTF8String);
}

static pid_t servicePid()
{
    DirectCompilerService& service = directCompilerService();
    std::lock_guard<std::timed_mutex> guard(service.lock);
    return service.connection ? xpc_connection_get_pid(service.connection) : 0;
}

// faults: a service killed during a request, and a service that stops answering.
static void faults()
{
    DirectCompilerService& service = directCompilerService();
    NSString* arguments = compileArguments(nil);
    NSString *warnings = nil, *failure = nil;
    NSData* small = codeGenRequest(13, sourceRequest(bigSource(1), arguments), &warnings, &failure);
    check(small.length > 0, "faults: first compile through the service");
    const auto big = sourceRequest(bigSource(400), arguments);
    auto began = std::chrono::steady_clock::now();
    NSData* reference = codeGenRequestInProcess(13, big, &warnings, &failure);
    const double referenceMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    printf("     big shader in process: %.0f ms, %lu bytes\n", referenceMs, (unsigned long)reference.length);

    // 1. SIGKILL the service while it compiles: the request is sent once more to a new instance.
    const pid_t first = servicePid();
    check(first > 0, "kill: the service instance is known");
    const uint64_t replacedBefore = service.replaced.load();
    __block NSData* result = nil;
    __block NSString* why = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *w = nil, *f = nil;
        result = codeGenRequest(13, big, &w, &f);
        why = f;
        dispatch_semaphore_signal(done);
    });
    usleep(useconds_t(std::min(referenceMs / 3, 300.0) * 1000));
    const bool killed = first > 0 && kill(first, SIGKILL) == 0;
    began = std::chrono::steady_clock::now();
    const bool finished = !dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, int64_t(3 * TEST_WAIT_MS) * NSEC_PER_MSEC));
    printf("     kill: killed=%d finished=%d after %.0f ms, replaced %llu -> %llu, %s\n", killed, finished,
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(),
           (unsigned long long)replacedBefore, (unsigned long long)service.replaced.load(),
           result ? "compiled" : why.UTF8String);
    check(killed && finished, "kill: the request returned after the service was killed");
    check(service.replaced.load() == replacedBefore + 1, "kill: the dead instance was replaced once");
    check(result && [result isEqualToData:reference], "kill: the resent request compiled the same bytes");
    check(servicePid() != first, "kill: a new service instance serves the process");

    // 2. SIGSTOP the service during a request: bounded wait, clean error, then a fresh instance.
    small = codeGenRequest(13, sourceRequest(bigSource(2), arguments), &warnings, &failure);
    check(small.length > 0, "hang: a compile on the current instance");
    const pid_t stopped = servicePid();
    __block NSData* hung = nil;
    __block NSString* hungWhy = nil;
    dispatch_semaphore_t hungDone = dispatch_semaphore_create(0);
    const uint64_t timeoutsBefore = directCompilerWait.timeouts.load();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *w = nil, *f = nil;
        hung = codeGenRequest(13, big, &w, &f);
        hungWhy = f;
        dispatch_semaphore_signal(hungDone);
    });
    usleep(100000);
    const bool paused = stopped > 0 && kill(stopped, SIGSTOP) == 0;
    began = std::chrono::steady_clock::now();
    const bool returned = !dispatch_semaphore_wait(hungDone, dispatch_time(DISPATCH_TIME_NOW, int64_t(3 * TEST_WAIT_MS) * NSEC_PER_MSEC));
    const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    if (paused)
        kill(stopped, SIGKILL);   // the instance this test stopped
    printf("     hang: stopped=%d returned=%d after %.0f ms: %s\n", paused, returned, waited,
           hung ? "compiled" : hungWhy.UTF8String);
    check(paused && returned && waited < 2 * TEST_WAIT_MS, "hang: the request returned within the wait limit");
    check(!hung && [hungWhy isEqualToString:@"Metal compiler timed out"], "hang: a clean timeout error");
    check(directCompilerWait.timeouts.load() == timeoutsBefore + 1, "hang: the sourceCompiler timeout counter counted it");
    NSData* after = codeGenRequest(13, big, &warnings, &failure);
    check(after && [after isEqualToData:reference], "hang: the next request compiles on a new instance");
    check(servicePid() != stopped, "hang: the stopped instance is no longer used");
}

// unavailable FILE: built with a service name that does not exist: a request fails and says so.
static void unavailable(const char* file)
{
    NSString* source = [NSString stringWithContentsOfFile:@(file) encoding:NSUTF8StringEncoding error:nil];
    NSString *warnings = nil, *failure = nil;
    const auto request = sourceRequest(source, compileArguments(nil));
    NSData* first = codeGenRequest(13, request, &warnings, &failure);
    printf("     unavailable: %s\n", failure.UTF8String ?: "no error");
    check(!first && failure.length, "unavailable: the request fails with an error");
    check(!compilerImageLoaded(), "unavailable: nothing compiled in the client");
}

// The Versions/N parser: any uint64 the directory name holds, refusing only non-digits, zero and overflow
// (review79: it refused every value above UINT32_MAX).
static void versionDecimal()
{
    uint64_t v = 0;
    check(directDecimal("31", &v) && v == 31, "decimal: a plain version");
    check(directDecimal("5000000000", &v) && v == 5000000000ull, "decimal: above UINT32_MAX is a version");
    check(directDecimal("18446744073709551615", &v) && v == UINT64_MAX, "decimal: the uint64 limit");
    check(!directDecimal("18446744073709551616", &v), "decimal: overflow refused");
    check(!directDecimal("12a", &v) && !directDecimal("", &v) && !directDecimal(nullptr, &v) &&
          !directDecimal("0", &v), "decimal: non-digits, empty, null and zero refused");
}

// The first MTLCompiler version directory Metal.framework itself names among its C strings: the compiler Metal
// loads and the version its devices report (32023 on macOS 27.2 and 27.3, while MTLCompiler.framework/Versions/Current
// is 32024).
static uint64_t metalNamedCompilerVersion()
{
    static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
        const char* name = _dyld_get_image_name(i);
        if (!name || !strstr(name, "/Metal.framework/") || strcmp(strrchr(name, '/'), "/Metal"))
            continue;
        unsigned long size = 0;
        const char* strings = reinterpret_cast<const char*>(getsectiondata(
            reinterpret_cast<const struct mach_header_64*>(_dyld_get_image_header(i)), "__TEXT", "__cstring", &size));
        for (unsigned long at = 0; strings && at + sizeof kPrefix < size;) {
            const char* text = strings + at;
            const size_t length = strnlen(text, size - at);
            if (!strncmp(text, kPrefix, sizeof kPrefix - 1) && length > sizeof kPrefix &&
                !strcmp(text + length - 12, "/MTLCompiler")) {
                uint64_t version = 0;
                const std::string number(text + sizeof kPrefix - 1, length - (sizeof kPrefix - 1) - 12);
                if (directDecimal(number.c_str(), &version))
                    return version;
            }
            at += length + 1;
        }
    }
    return 0;
}

static uint64_t gpuCompilerCurrentVersion()
{
    char link[64] = {};
    const ssize_t linked = readlink("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/Current",
                                    link, sizeof link - 1);
    uint64_t version = 0;
    if (linked > 0) {
        link[linked] = 0;
        if (!directDecimal(link, &version))
            version = 0;
    }
    return version;
}

// llvm-version: NAMDirectCompilerDevice reports, and every service request names, the llvmVersion of the compiler
// the system's Metal and its devices use (32023 on macOS 27.2/27.3), not MTLCompiler.framework/Versions/Current
// (32024): on macOS 27.3 26C5035r the real MTLCompilerService refuses 32024 with "Cannot compile for given LLVM
// version" and compiles with 32023. A harness staging libpiano_a830_compiler.dylib for the real service must put it
// under /System/Library: the service sandbox refuses /private/tmp (run_turnmetal.dylib compiles in process).
static void llvmVersionContract()
{
    const uint64_t named = metalNamedCompilerVersion();
    const uint64_t gpu = gpuCompilerCurrentVersion();
    const uint64_t reported = directCompiler().version;
    const uint64_t identified = directCompilerIdentity().version;
    printf("     llvm-version: Metal names %llu, GPUCompiler Current %llu, directCompiler %llu, identity %llu\n",
           (unsigned long long)named, (unsigned long long)gpu, (unsigned long long)reported, (unsigned long long)identified);
    check(named != 0, "llvm-version: Metal.framework names a compiler version");
    check(reported == named, "llvm-version: directCompiler reports the version Metal names");
    check(identified == named, "llvm-version: the request identity is the version Metal names");
    if (gpu)
        check(reported == gpu, "llvm-version: the version is the system GPUCompiler LLVM");
    Class cls = directTargetDeviceClass();
    Method method = cls ? class_getInstanceMethod(cls, sel_registerName("llvmVersion")) : nullptr;
    const auto imp = method ? reinterpret_cast<int (*)(id, SEL)>(method_getImplementation(method)) : nullptr;
    const uint64_t deviceReports = imp ? uint64_t(imp(reinterpret_cast<id>(cls), sel_registerName("llvmVersion"))) : 0;
    check(imp && deviceReports == named, "llvm-version: NAMDirectCompilerDevice reports the version Metal names");
    NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                        "kernel void k(device float* a [[buffer(0)]]) { a[0] = 1.0f; }\n";
    NSString *warnings = nil, *failure = nil;
    NSData* library = codeGenRequest(13, sourceRequest(source, compileArguments(nil)), &warnings, &failure);
    check(library.length > 0, "llvm-version: the real MTLCompilerService accepts the reported version");
    if (!library.length)
        printf("     llvm-version: %s\n", failure.UTF8String ?: "no error");
}

// plugin-path: the service refuses a compiler named by its path in the App cryptex, where dyld finds an installed driver.
static void pluginPath()
{
    NSFileManager* files = NSFileManager.defaultManager;
    NSString* top = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSString* inside = @"NativeAdrenoMetal6.bundle/Contents/MacOS";
    NSString* cryptex = [[top stringByAppendingPathComponent:@"cryptex"] stringByAppendingPathComponent:inside];
    NSString* extensions = [top stringByAppendingPathComponent:@"Extensions"];
    NSString* links = [extensions stringByAppendingPathComponent:inside];
    NSString* name = @"libpiano_a830_compiler.dylib";
    for (NSString* folder in @[ cryptex, links ])
        [files createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* beside = [cryptex stringByAppendingPathComponent:name];
    NSString* listed = [links stringByAppendingPathComponent:name];
    NSString* driver = [cryptex stringByAppendingPathComponent:@"libpiano_a830_direct.dylib"];
    [NSData.data writeToFile:beside atomically:NO];
    check([directTargetPluginPath(driver, extensions) isEqual:beside], "plugin-path: no link, the driver's neighbour");
    [files createSymbolicLinkAtPath:listed withDestinationPath:beside error:nil];
    check([directTargetPluginPath(driver, extensions) isEqual:listed], "plugin-path: an installed driver, the link the service accepts");
    [files removeItemAtPath:listed error:nil];
    [NSData.data writeToFile:listed atomically:NO];
    check([directTargetPluginPath(driver, extensions) isEqual:beside], "plugin-path: another build's compiler is not taken");
    [files removeItemAtPath:top error:nil];
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        setvbuf(stdout, nullptr, _IONBF, 0);
        noteLaunchImages();
        if (argc < 2)
            return 2;
        const std::string mode = argv[1];
        if (mode == "corpus")
            corpus(argc - 2, argv + 2);
        else if (mode == "weak-llvm" && argc == 3)
            weakLlvm(argv[2]);
        else if (mode == "in-process-weak-llvm" && argc == 3)
            inProcessWeakLlvm(argv[2]);
        else if (mode == "faults")
            faults();
        else if (mode == "decimal")
            versionDecimal();
        else if (mode == "llvm-version")
            llvmVersionContract();
        else if (mode == "plugin-path")
            pluginPath();
        else if (mode == "unavailable" && argc == 3)
            unavailable(argv[2]);
        else
            return 2;
        printf("%s %s\n", gFailures ? "FAIL" : "PASS", mode.c_str());
        return gFailures ? 1 : 0;
    }
}
