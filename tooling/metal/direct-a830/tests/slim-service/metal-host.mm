// SPDX-License-Identifier: MIT
// The Direct driver's requests through Metal's own device code, as an app's pipelines make them: the shipped transport
// (c179/direct/DirectCompilerService.inc), Metal's _MTLDevice, library, function and pipeline, and the shipped plugin,
// which is loaded from the path the driver gives. Only MTLCompiler is replaced, where it is allocated, by one that calls
// the plugin in this process and keeps replies as Metal's cache does. No compiler service starts. Driven by metal_host.py.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <map>
#include <memory>
#include <mutex>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>
#include "DirectWait.inc"
#include "service/DirectTargetClient.h"

namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#include "DirectSourceCompiler.inc"
#pragma clang diagnostic pop
} // namespace

static int failures = 0;
static void check(bool condition, const std::string& what)
{
    printf("%s %s\n", condition ? "ok  " : "FAIL", what.c_str());
    failures += !condition;
}

// ---- the stand-in for Metal's compiler client and its service

using Build = int (*)(void*, const void*, size_t, uint32_t, const void*, size_t, const void**, size_t*, const void**, size_t*,
                      const void**, size_t*, const char**);
struct Metal {
    std::mutex mutex;
    std::map<std::string, NSData*> cache;       // identity and key -> reply; a file stands for Metal's on disk
    std::atomic<unsigned> compilers{0}, pipelines{0}, builds{0}, foreignKeys{0};
    std::atomic<bool> dies{false};              // the service ends during a request
    std::string plugin;
    NSUInteger flags = 0;
    int bitcode = 0;
    NSString* function = nil;
};
static Metal& metal() { static auto* value = new Metal; return *value; }

@protocol DirectDeviceCallbacks
- (void*)computeFunctionKeyWithComputePipelineDescriptor:(id)descriptor options:(NSUInteger)options keySize:(NSUInteger*)size;
- (void)freeComputeFunctionKey:(void*)key keySize:(NSUInteger)size;
- (id)newComputeVariantWithCompilerOutput:(id)output pipelineStatisticsOutput:(id)statistics;
- (id)newComputePipelineWithDescriptor:(id)descriptor variant:(id)variant errorMessage:(NSString**)message;
- (int)llvmVersion;
- (id)compiler;
@end

@interface StandInCompiler : NSObject
@end
@implementation StandInCompiler {
    std::array<uint8_t, 32> _identity;
    void* _library;
    __unsafe_unretained id<DirectDeviceCallbacks> _device;
}
- (instancetype)initWithTargetData:(dispatch_data_t)target cacheUUID:(const uint8_t*)uuid pluginPath:(NSString*)path
                            device:(id)device compilerFlags:(NSUInteger)flags
{
    (void)target;
    self = [super init];
    memcpy(_identity.data(), uuid, 32);
    _device = device;
    _library = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    metal().plugin = path.UTF8String;
    metal().flags = flags;
    metal().compilers++;
    return self;
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor options:(NSUInteger)options
                                 reflection:(void*)reflection error:(NSError**)error completionHandler:(id)handler
{
    (void)reflection, (void)handler;
    auto& m = metal();
    m.pipelines++;
    m.function = descriptor.computeFunction.name;
    m.bitcode = [_device llvmVersion];
    const auto fail = [&](NSString* why) -> id {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:2 userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    };
    if (!_library)
        return fail(@"no plugin");
    NSUInteger size = 0;
    void* key = [_device computeFunctionKeyWithComputePipelineDescriptor:descriptor options:options keySize:&size];
    std::string name(reinterpret_cast<const char*>(_identity.data()), 32);
    name.append(static_cast<const char*>(key), size);
    NSData* reply = nil;
    {
        std::lock_guard lock(m.mutex);
        if (const auto hit = m.cache.find(name); hit != m.cache.end())
            reply = hit->second;
    }
    if (!reply) {
        if (m.dies) {
            [_device freeComputeFunctionKey:key keySize:size];
            return fail(@"Compiler encountered XPC_ERROR_CONNECTION_INTERRUPTED (is the OS shutting down?)");
        }
        const auto create = (void* (*)(const void*, size_t))dlsym(_library, "MTLCompilerCreate");
        const auto build = (Build)dlsym(_library, "MTLCompilerBuildRequestWithSerializedBitcode");
        const auto release = (void (*)(void*))dlsym(_library, "MTLCompilerReleaseReply");
        const auto destroy = (void (*)(void*))dlsym(_library, "MTLCompilerDelete");
        void* plugin = create(_identity.data(), 32);
        const void* outputs[3]{};
        size_t sizes[3]{};
        const char* why = nullptr;
        m.builds++;
        const int status = build(plugin, key, size, 0, nullptr, 0, &outputs[0], &sizes[0], &outputs[1], &sizes[1], &outputs[2],
                                 &sizes[2], &why);
        NSString* message = status ? @(why ?: "") : nil;
        if (!status) {
            reply = [NSData dataWithBytes:outputs[0] length:sizes[0]];
            std::lock_guard lock(m.mutex);
            m.cache[name] = reply;
            release(plugin);
        }
        destroy(plugin);
        if (status) {
            [_device freeComputeFunctionKey:key keySize:size];
            return fail(message);
        }
    }
    [_device freeComputeFunctionKey:key keySize:size];
    // Two pieces, as a reply that arrives over XPC may be.
    dispatch_data_t first = dispatch_data_create(reply.bytes, reply.length / 2, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_data_t second = dispatch_data_create((const char*)reply.bytes + reply.length / 2, reply.length - reply.length / 2, nil,
                                                  DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id variant = [_device newComputeVariantWithCompilerOutput:dispatch_data_create_concat(first, second) pipelineStatisticsOutput:nil];
    NSString* message = nil;
    return [_device newComputePipelineWithDescriptor:descriptor variant:variant errorMessage:&message];
}
@end

// The Direct device, as far as Metal asks it: what it gets here is what its own class does not answer.
@interface StandInDriver : NSObject
@end
@implementation StandInDriver
- (uint64_t)registryID { return 0x1234; }
- (id)targetDeviceArchitecture { return nil; }
@end

struct Compiled {
    int status = -1;
    std::string error;
    piano_direct_compute_info info{};
    std::vector<uint32_t> spirv;
    std::string entry;
    piano_direct_air_abi abi{};
    std::vector<uint8_t> code;
};
static constexpr uint32_t chip = 0x44050001;
static constexpr uint64_t trap = 0x1fffffffff000;

// What a compute pipeline asks of the compiler: its limits, its translation and the program of its first dispatch.
static Compiled compile(NSData* library, const char* entry)
{
    Compiled out;
    char error[2048]{};
    const auto caps = piano_direct_compute_capabilities(chip);
    const auto* bytes = static_cast<const uint8_t*>(library.bytes);
    const uint32_t local[3]{32, 1, 1};
    out.status = piano_target_linked_air_info(bytes, library.length, entry, true, nullptr, 0, nullptr, 0, 0, caps, &out.info, error,
                                              sizeof error);
    if (!out.status)
        out.status = piano_target_translate_linked_air(bytes, library.length, entry, local, true, nullptr, 0, nullptr, 0, caps,
            [](void* context, const uint32_t* words, size_t count, const char* name, const piano_direct_air_abi* abi) {
                auto& self = *static_cast<Compiled*>(context);
                self.spirv.assign(words, words + count);
                self.entry = name;
                piano_direct_shader shader{};
                const char* why = nullptr;
                if (piano_direct_compile_grid_partition_entry(chip, trap, words, count, name, "k", abi, UINT32_MAX,
                                                              PIANO_GRID_WHOLE, &shader, &why)) {
                    self.error = why;
                    return -1;
                }
                const auto* code = static_cast<const uint8_t*>(shader.binary);
                self.code.assign(code, code + shader.binary_bytes);
                free(shader.binary);
                return 0;
            }, &out, error, sizeof error);
    if (out.status && out.error.empty())
        out.error = error;
    return out;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc != 5)
            return 2;
        NSData* library = [NSData dataWithContentsOfFile:@(argv[1])];
        const char* entry = argv[2];
        const std::string plugin = argv[3];
        auto& m = metal();
        // Before anything of Metal's runs: no MTLCompiler can exist here.
        Class compiler = objc_getClass("MTLCompiler");
        class_replaceMethod(object_getClass(compiler), @selector(alloc), imp_implementationWithBlock(^id(id) {
            return (__bridge id)CFBridgingRetain([StandInCompiler alloc]);
        }), "@@:");

        const auto unconnected = compile(library, entry);
        check(unconnected.status && unconnected.error == "no connection to the Direct compiler",
              "before the driver connects a compile fails and says so: " + unconnected.error);
        piano_target_device(chip, trap);
        directConnectTarget([StandInDriver new]);
        check(m.compilers == 0, "connecting starts nothing");

        const auto first = compile(library, entry);
        check(!first.status && !first.code.empty(), "a kernel compiles through Metal's device: " + first.error);
        check(m.function && [m.function isEqualToString:@"piano_direct_compiler"], "Metal is given the carrier function");
        char resolved[2][PATH_MAX]{};
        check(realpath(m.plugin.c_str(), resolved[0]) && realpath(plugin.c_str(), resolved[1]) && !strcmp(resolved[0], resolved[1]),
              "the plugin is the compiler library beside the driver: " + m.plugin);
        check(m.flags == (1u << 3 | 1u << 4 | 1u << 8) && m.bitcode > 0,
              "Metal is asked for serialized bitcode of its own compiler's version " + std::to_string(m.bitcode));
        check(m.pipelines == 2 && m.builds == 2, "a miss is two requests: limits, and translation with its code (" +
                                                     std::to_string(m.pipelines) + ", " + std::to_string(m.builds) + " built)");
        const auto again = compile(library, entry);
        check(again.code == first.code && again.spirv == first.spirv && m.builds == 2,
              "the same kernel again is Metal's cached reply, byte for byte, and builds nothing");
        check(m.compilers == 1, "one MTLCompiler for the process");

        const auto missing = compile(library, "no_such_function");
        check(missing.status && !missing.error.empty(), "the compiler's own error reaches the caller: " + missing.error);
        const unsigned refused = m.builds;
        const auto stillMissing = compile(library, "no_such_function");
        check(stillMissing.error == missing.error && m.builds == refused, "and is cached with the same text");

        {
            std::lock_guard lock(m.mutex);
            m.cache.clear();
        }
        m.dies = true;
        const auto interrupted = compile(library, entry);
        check(interrupted.status && interrupted.error.find("INTERRUPTED") != std::string::npos,
              "a service that dies during a compile fails it with Metal's error: " + interrupted.error);
        m.dies = false;
        const auto recovered = compile(library, entry);
        check(!recovered.status && recovered.code == first.code, "and the next compile gives the same code");

        {
            std::lock_guard lock(m.mutex);
            m.cache.clear();
        }
        const int entries = atoi(argv[4]);
        std::atomic<int> same{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < entries; ++i)
            threads.emplace_back([&] {
                @autoreleasepool {
                    for (int round = 0; round < 8; ++round)
                        same += compile(library, entry).code == first.code;
                }
            });
        for (auto& thread : threads)
            thread.join();
        check(same == entries * 8, "concurrent compiles each get their own reply: " + std::to_string(int(same)));
        printf("%s\n", failures ? "FAILED" : "passed");
        return failures != 0;
    }
}
