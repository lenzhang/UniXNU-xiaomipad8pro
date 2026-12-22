/* SPDX-License-Identifier: MIT */
// Host harness for the real withComputeAir -> linked_air_info path: the seed
// slot, the owner FFI and the key path all come from the shipped sources; only
// the device state and the pipeline shell are local.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "cache/DirectShaderCache.hpp"
#include "piano_a830_direct.hpp"
#include "render/DirectRenderC.h"

namespace native = piano::a830;

static uint32_t u32(NSUInteger value)
{
    if (value > UINT32_MAX)
        throw std::out_of_range("Metal value exceeds the native 32-bit field");
    return uint32_t(value);
}

@interface NAMDirectObject : NSObject
@property(nonatomic,copy) NSString* label;
@property(nonatomic,strong) id<MTLDevice> device;
@end
@implementation NAMDirectObject
@end

#include "key-seed-partA.inc"
@implementation NAMDirectFunction
@end
@implementation NAMDirectDynamicLibrary
@end

#include "key-seed-partF.inc"
#include "key-seed-partB.inc"

namespace {
struct FakeBackend { std::unique_ptr<native::Engine> compute; };
struct FakeDeviceState { FakeBackend* backend; };
FakeBackend fakeBackend;
FakeDeviceState testDeviceState{&fakeBackend};
auto* gDirectDeviceState = &testDeviceState;
} // namespace

@interface NAMDirectComputePipeline : NAMDirectObject <MTLComputePipelineState>
@property(nonatomic,strong) NAMDirectFunction* function;
@property(nonatomic) BOOL supportIndirectCommandBuffers;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* linkedFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* privateFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* binaryFunctions;
@property(nonatomic,copy) NSArray<NAMDirectDynamicLibrary*>* preloadedLibraries;
@property(nonatomic) native::ComputePipelineInfo computeInfo;
- (void)queryInfoWithMaxThreads:(uint32_t)maxThreads archive:(const native::DirectShaderArchiveAccess&)archive;
@end

#include "key-seed-partC.inc"
#include "key-seed-partD.inc"
#include "key-seed-partG.inc"

@implementation NAMDirectComputePipeline
#include "key-seed-partE.inc"
@end

static void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// The archive matcher sees the computed key before any compilation happens.
struct Capture {
    native::DirectShaderKey key{};
    bool seen = false;
    native::DirectShaderArchiveAccess access()
    {
        native::DirectShaderArchiveAccess archive;
        archive.contains = [this](const native::DirectShaderKey& key) {
            this->key = key;
            this->seen = true;
            return true;
        };
        return archive;
    }
};

static native::DirectShaderKey query(NAMDirectComputePipeline* pipeline, uint32_t max_threads)
{
    Capture capture;
    native::DirectShaderArchiveAccess archive = capture.access();
    @autoreleasepool {
        try {
            [pipeline queryInfoWithMaxThreads:max_threads archive:archive];
        } catch (...) {
            // The host has no ir3 compiler; the key was captured before that.
        }
    }
    require(capture.seen, "queryInfo did not reach the key path");
    return capture.key;
}

static NSData* paddedLibrary(NSData* fixture)
{
    // Pad outside the function sections: the section hashes stay valid while
    // the whole-container bytes (and the seed) cover the padding.
    NSMutableData* bytes = [fixture mutableCopy];
    const uint64_t length = 16ull * 1024 * 1024;
    [bytes setLength:length];
    std::memcpy(static_cast<uint8_t*>([bytes mutableBytes]) + 16, &length, sizeof(length));
    return bytes;
}

static NAMDirectComputePipeline* pipelineFor(NAMDirectFunction* function)
{
    NAMDirectComputePipeline* pipeline = [NAMDirectComputePipeline new];
    pipeline.function = function;
    return pipeline;
}

static NAMDirectFunction* functionFor(NSData* libraryBytes, NSString* name, DirectAirLibrary parsed)
{
    NAMDirectFunction* function = [NAMDirectFunction new];
    function.libraryBytes = libraryBytes;
    function.name = name;
    function.parsedAIR = parsed;
    return function;
}

static MTLFunctionConstantValues* constantValues(uint32_t value)
{
    MTLFunctionConstantValues* values = [MTLFunctionConstantValues new];
    [values setConstantValue:&value type:MTLDataTypeUInt withName:@"value"];
    return values;
}

int main(int argc, char** argv)
{
    try {
        @autoreleasepool {
            require(argc == 3, "expected two fixture paths");
            std::filesystem::path pattern = std::filesystem::temp_directory_path() / "direct-key-seed-XXXXXX";
            std::vector<char> directory(pattern.string().begin(), pattern.string().end());
            directory.push_back('\0');
            require(mkdtemp(directory.data()) != nullptr, "cannot create the cache directory");
            setenv("PIANO_DIRECT_SHADER_CACHE_DIR", directory.data(), 1);
            fakeBackend.compute = std::make_unique<native::Engine>(native::Backend::mock);

            NSData* fixture0 = [NSData dataWithContentsOfFile:@(argv[1])];
            NSData* fixture1 = [NSData dataWithContentsOfFile:@(argv[2])];
            require(fixture0.length && fixture1.length && ![fixture0 isEqualToData:fixture1],
                    "the two fixtures must differ");
            NSData* padded0 = paddedLibrary(fixture0);

            // Known positive before any seed exists: the full path hashes the
            // whole library on every call, so the counters must move by its size.
            NAMDirectComputePipeline* full = pipelineFor(functionFor(padded0, @"kernel_0", DirectAirLibrary{}));
            auto before = native::direct_shader_key_stats();
            native::DirectShaderKey kfull = query(full, 1024);
            auto after = native::direct_shader_key_stats();
            require(after.calls - before.calls == 1, "full path must count one key call");
            require(after.bytes_hashed - before.bytes_hashed >= padded0.length,
                    "known positive: the full path hashes the whole library");

            // First seeded query computes the seed once: library + a small tail.
            DirectAirLibrary parsedA = parseDirectAirLibrary(padded0);
            require(parsedA.operator bool(), "the padded fixture did not parse");
            NAMDirectComputePipeline* seeded = pipelineFor(functionFor(padded0, @"kernel_0", parsedA));
            before = native::direct_shader_key_stats();
            native::DirectShaderKey kseed1 = query(seeded, 1024);
            after = native::direct_shader_key_stats();
            uint64_t first = after.bytes_hashed - before.bytes_hashed;
            require(after.calls - before.calls == 1, "seeded query must count one key call");
            require(first >= padded0.length && first < padded0.length + 4096,
                    "the first seeded query hashes the library once plus a tail");
            require(kseed1 == kfull, "the seeded key must equal the full-path key");
            std::printf("PASS key equality and one-time seed (library=%llu first_tail=%llu)\n",
                        (unsigned long long)padded0.length, (unsigned long long)(first - padded0.length));

            // A new entry and a new constant value change the key, never the seed.
            seeded.function.name = @"kernel_1";
            before = native::direct_shader_key_stats();
            native::DirectShaderKey kseed2 = query(seeded, 1024);
            after = native::direct_shader_key_stats();
            uint64_t tail = after.bytes_hashed - before.bytes_hashed;
            require(after.calls - before.calls == 1 && tail > 0 && tail < 4096,
                    "the second query hashes only its tail");
            require(kseed2 != kseed1, "the entry must change the key");
            seeded.function.constants = copyConstants(constantValues(9));
            seeded.function.entryName = @"kernel_2";
            before = native::direct_shader_key_stats();
            native::DirectShaderKey kseed3 = query(seeded, 1024);
            after = native::direct_shader_key_stats();
            require(after.bytes_hashed - before.bytes_hashed < 4096, "the third query hashes only its tail");
            require(kseed3 != kseed2 && kseed3 != kfull, "the constant must change the key");
            std::puts("PASS entry and constant variation reuse the stored seed");

            // A different library is a different owner: a fresh seed, a new key.
            DirectAirLibrary parsedB = parseDirectAirLibrary(fixture1);
            require(parsedB.operator bool(), "the second fixture did not parse");
            NAMDirectComputePipeline* other = pipelineFor(functionFor(fixture1, @"kernel_0", parsedB));
            before = native::direct_shader_key_stats();
            native::DirectShaderKey kother = query(other, 1024);
            after = native::direct_shader_key_stats();
            require(after.bytes_hashed - before.bytes_hashed >= fixture1.length,
                    "a fresh owner must compute its own seed");
            require(kother != kseed1 && kother != kfull, "a different library must key differently");
            std::puts("PASS a fresh owner computes a fresh seed");

            // Racing queries on one owner compute the seed exactly once.
            DirectAirLibrary parsedC = parseDirectAirLibrary(fixture0);
            require(parsedC.operator bool(), "the shared fixture did not parse");
            constexpr unsigned workers = 4, iterations = 500;
            std::atomic<bool> sound{true};
            std::vector<std::thread> threads;
            before = native::direct_shader_key_stats();
            for (unsigned worker = 0; worker < workers; ++worker) {
                threads.emplace_back([&, worker] {
                    NAMDirectFunction* function = functionFor(directAirBytes(parsedC, fixture0.length), @"kernel_t",
                                                             parsedC);
                    NAMDirectComputePipeline* pipeline = pipelineFor(function);
                    std::vector<native::DirectShaderKey> keys;
                    for (unsigned i = 0; i < iterations; ++i) {
                        function.name = [NSString stringWithFormat:@"kernel_t%u", worker];
                        native::DirectShaderKey key = query(pipeline, 1024);
                        if (!keys.empty() && keys.front() != key)
                            sound = false;
                        keys.push_back(key);
                    }
                });
            }
            for (std::thread& thread : threads)
                thread.join();
            after = native::direct_shader_key_stats();
            uint64_t total = after.bytes_hashed - before.bytes_hashed;
            require(sound, "concurrent keys of one entry diverged");
            require(after.calls - before.calls == size_t(workers) * iterations,
                    "every concurrent query counts one key call");
            require(total >= fixture0.length && total < fixture0.length + size_t(workers) * iterations * 512,
                    "racing queries must compute the seed once, not per call");
            std::printf("PASS %u threads x %u queries hashed the library once (%llu bytes)\n",
                        workers, iterations, (unsigned long long)total);

            // Graphics keys name a library by the owner's hash. Each way a library reaches a render pipeline -
            // stage function, linked function, preloaded library - hands that hash over, and it is the SHA-256
            // of exactly the bytes handed over with it.
            const auto owned = [&](std::span<const std::byte> bytes, const uint8_t* hash, const char* message) {
                require(hash && hash == piano_nam_air_library_hash(parsedA.get()) &&
                        bytes.data() == piano_nam_air_library_bytes(parsedA.get()), message);
                const auto expected = native::direct_library_hash(bytes);
                require(!std::memcmp(expected.data(), hash, expected.size()), "the owner's hash is of these bytes");
            };
            const auto bytesOf = [](const piano_render_shader& stage) {
                return std::span(static_cast<const std::byte*>(stage.bytes), stage.length);
            };
            NAMDirectFunction* stage = functionFor(directAirBytes(parsedA, padded0.length), @"vs", parsedA);
            for (MTLFunctionType type : {MTLFunctionTypeVertex, MTLFunctionTypeFragment}) {
                stage.functionType = type;
                const auto described = shader((id<MTLFunction>)stage, type, nil, true);
                owned(bytesOf(described), described.content_hash, "the stage function carries its library's hash");
            }
            require(!shader(nil, MTLFunctionTypeFragment, nil, false).content_hash, "no fragment function, no hash");
            const auto link = directAirFunction(stage, {}, native::LinkedAirVisibility::public_function);
            owned(link.air, link.content_hash, "the linked function carries its library's hash");
            NAMDirectDynamicLibrary* preloaded = [NAMDirectDynamicLibrary new];
            preloaded.bytes = directAirBytes(parsedA, padded0.length);
            preloaded.parsedAIR = parsedA;
            preloaded.installName = @"preloaded";
            std::vector<native::LinkedAirFunction> links;
            directAppendLibraries(links, @[preloaded]);
            require(links.size() == 1, "one preloaded library, one link");
            owned(links.front().air, links.front().content_hash, "the preloaded library carries its hash");
            NAMDirectFunction* bare = functionFor(padded0, @"vs", DirectAirLibrary{});
            require(!directAirFunction(bare, {}, native::LinkedAirVisibility::public_function).content_hash,
                    "a function without a parsed library leaves the hash to the engine");
            std::puts("PASS stage, linked and preloaded libraries hand over their owner's hash");
            std::filesystem::remove_all(std::filesystem::path(directory.data()));
            std::puts("PASS real-path key seed harness");
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
    return 0;
}