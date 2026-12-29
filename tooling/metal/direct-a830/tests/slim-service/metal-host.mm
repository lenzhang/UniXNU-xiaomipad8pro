// SPDX-License-Identifier: MIT
// The Direct driver's requests through Metal's own device code, as an app's pipelines make them: the shipped transport
// (c179/direct/DirectCompilerService.inc), Metal's _MTLDevice, library, function and pipeline, and the shipped plugin,
// which is loaded from the path the driver gives. Only the service is replaced (metal-service.mm). Driven by metal_host.py.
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
#include "metal-service.h"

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
        auto& m = directServiceStandIn();
        const auto unconnected = compile(library, entry);
        check(unconnected.status && unconnected.error == "no connection to the Direct compiler",
              "before the driver connects a compile fails and says so: " + unconnected.error);
        piano_target_device(chip, trap);
        directConnectTarget([StandInDriver new]);
        check(m.compilers == 0, "connecting starts nothing");

        // One process for each core that compiles, with one thread each; every core when the program asks for it.
        {
            const NSUInteger cores = NSProcessInfo.processInfo.activeProcessorCount, usual = directTargetProcesses();
            check(!directTargetMaximized() && usual > 1 && usual <= cores,
                  "more than one pipeline compiles at once: " + std::to_string(usual) + " on " + std::to_string(cores) + " cores");
            directMaximizeTarget(true);
            check(directTargetMaximized() && directTargetProcesses() == cores, "and one for each core on request: " +
                                                                                   std::to_string(directTargetProcesses()));
            directMaximizeTarget(false);
            check(!directTargetMaximized() && directTargetProcesses() == usual, "until the request is taken back");
            typedef int (*Answer)(id, SEL);
            check(reinterpret_cast<Answer>(objc_msgSend)(directTarget().device, sel_registerName("threadsPerCompilerProcess")) == 1,
                  "a process compiles one");
        }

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
