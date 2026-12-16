/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "DirectFailureAccounting.hpp"

@interface NAMDirectObject : NSObject
@property(nonatomic,copy) NSString* label;
@property(nonatomic,strong) id<MTLDevice> device;
@end
@implementation NAMDirectObject
@end

@interface NAMDirectDeviceMethods : NSObject <MTLDevice>
- (id<MTLLibrary>)newLibraryWithDAG:(NSString*)dag functions:(NSArray<id<MTLFunction>>*)functions error:(NSError**)error;
@end

static NSError* directError(NSString* message, NSString* domain)
{
    return [NSError errorWithDomain:domain code:1 userInfo:@{NSLocalizedDescriptionKey: message}];
}

template<typename Result, typename Fn>
static Result makeMetal(NSError** error, NSString* domain, piano::direct::FailureReason, const char*, Fn&& fn)
{
    try {
        if (error) *error = nil;
        return fn();
    } catch (const std::exception& e) {
        if (error) *error = directError(@(e.what()), domain);
        return nil;
    }
}

static NSData* codeGenRequest(unsigned type, const std::vector<uint8_t>& request, NSString**, NSString**);
@class NAMDirectDAGCache;
static struct {
    NAMDirectDAGCache* dagCache;
    dispatch_queue_t callbacks;
} testDeviceState;
static auto* gDirectDeviceState = &testDeviceState;
#include "NAMStitchMethods.inc"
@implementation NAMDirectDynamicLibrary
@end

static void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

static NSData* fixtures[2];
static NSData* fixtureAIR[2];
static std::atomic<unsigned> specializations, dagBuilds;
static uint32_t word(const std::vector<uint8_t>& bytes, size_t offset)
{
    require(offset <= bytes.size() && bytes.size() - offset >= sizeof(uint32_t), "truncated compiler request");
    uint32_t result;
    std::memcpy(&result, bytes.data() + offset, sizeof(result));
    return result;
}

static NSData* codeGenRequest(unsigned type, const std::vector<uint8_t>& request, NSString**, NSString**)
{
    size_t offset, length;
    if (type == 15) {
        ++specializations;
        require(word(request, 0x128) == 1 && (word(request, 0x12c) & 0xffff) == 5,
                "named function constant did not resolve to slot 5");
        offset = word(request, 0x60);
        length = word(request, 0x64);
    } else {
        require(type == 14, "unsupported compiler request");
        ++dagBuilds;
        const auto end = std::find(request.begin() + 4, request.end(), 0);
        const size_t tag = size_t(end - request.begin()) + 1;
        require(word(request, tag + 4) == 1 && word(request, tag + 8) == 0x62697463,
                "invalid single-function DAG request");
        offset = tag + 16;
        length = word(request, tag + 12);
    }
    require(offset <= request.size() && request.size() - offset >= length, "invalid AIR range");
    NSData* input = [NSData dataWithBytes:request.data() + offset length:length];
    for (unsigned i = 0; i < 2; ++i)
        if ([fixtureAIR[i] isEqualToData:input])
            return fixtures[i];
    require(false, "compiler received unexpected AIR");
    return nil;
}

static NAMDirectLibrary* load(NAMDirectDeviceMethods* device, NSData* bytes)
{
    NSError* error = nil;
    auto* library = (NAMDirectLibrary*)metalLibrary((id<MTLDevice>)device, bytes, @"test", nil, &error);
    require(library && !error, "loading the fixture library");
    unsigned char expected[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.bytes, CC_LONG(bytes.length), expected);
    require(!memcmp(expected, piano_nam_air_library_hash(library.parsedAIR.get()), sizeof(expected)),
            "translator library hash changed");
    return library;
}

static NAMDirectFunction* specialized(NAMDirectLibrary* library)
{
    auto* constants = [MTLFunctionConstantValues new];
    uint32_t value = 123;
    [constants setConstantValue:&value type:MTLDataTypeUInt withName:@"value"];
    NSError* error = nil;
    auto* result = (NAMDirectFunction*)[library newFunctionWithName:@"shared" constantValues:constants error:&error];
    require(result && !error, "creating specialized function");
    return result;
}

static bool bitcodeIs(NAMDirectFunction* function, NSData* expected)
{
    dispatch_data_t bitcode = [function bitcodeData];
    if (!bitcode)
        return false;
    const void* bytes = nullptr;
    size_t length = 0;
    __attribute__((objc_precise_lifetime)) dispatch_data_t mapped = dispatch_data_create_map(bitcode, &bytes, &length);
    return length == expected.length && !memcmp(bytes, expected.bytes, length);
}

static NAMDirectLibrary* stitch(NAMDirectDeviceMethods* device, NAMDirectFunction* function, NSString* dag = @"test DAG")
{
    NSError* error = nil;
    auto* library = (NAMDirectLibrary*)[device newLibraryWithDAG:dag functions:@[(id<MTLFunction>)function] error:&error];
    require(library && !error, "stitching the fixture");
    return library;
}

static std::array<uint64_t, 2> counts()
{
    std::array<uint64_t, 2> result;
    piano_nam_air_hash_stats(&result[0], &result[1]);
    return result;
}

static NSData* largeFixture(NSData* fixture)
{
    // Pad outside the function sections. The existing AIR hashes and module
    // ranges stay valid, while the whole-container hash covers the padding.
    NSMutableData* bytes = [fixture mutableCopy];
    const uint64_t length = 16 * 1024 * 1024;
    [bytes setLength:length];
    std::memcpy(static_cast<uint8_t*>([bytes mutableBytes]) + 16, &length, sizeof(length));
    return bytes;
}

int main(int argc, char** argv)
{
    try {
        @autoreleasepool {
            require(argc == 3 || argc == 4, "expected two fixture paths");
            for (unsigned i = 0; i < 2; ++i) {
                fixtures[i] = [NSData dataWithContentsOfFile:@(argv[i + 1])];
                fixtureAIR[i] = metallibFunctionBitcode(static_cast<const uint8_t*>(fixtures[i].bytes),
                                                       fixtures[i].length, "shared");
                require(fixtureAIR[i].length, "fixture is missing AIR");
            }
            require(![fixtureAIR[0] isEqualToData:fixtureAIR[1]], "fixtures must have different AIR");
            auto* device = [NAMDirectDeviceMethods new];
            testDeviceState.dagCache = [NAMDirectDAGCache new];
            auto* large = largeFixture(fixtures[0]);
            const auto before = counts();
            auto* first = load(device, large);
            auto* fn = specialized(first);
            for (unsigned i = 0; i < 1000; ++i) {
                @autoreleasepool {
                    require(bitcodeIs(i % 2 ? fn : specialized(first), fixtureAIR[0]), "unstable bitcode");
                }
            }
            auto now = counts();
            std::printf("serial input containers_hashed=%llu bytes_hashed=%llu\n",
                        (unsigned long long)(now[0] - before[0]), (unsigned long long)(now[1] - before[1]));
            require(now[0] - before[0] == 1 && now[1] - before[1] == large.length, "serial container hash counts");
            auto* stitched = stitch(device, fn);
            stitched.label = @"private label";
            for (unsigned i = 1; i < 1000; ++i) {
                @autoreleasepool {
                    auto* result = stitch(device, specialized(first));
                    require([result.bytes isEqualToData:fixtures[0]] && !result.label, "unstable stitched result");
                }
            }
            now = counts();
            require(now[0] - before[0] == 2 && now[1] - before[1] == large.length + fixtures[0].length &&
                    dagBuilds == 1, "repeated DAG requests hashed or compiled again");
            std::puts("PASS serial 1000 bitcode calls and 1000 DAG calls");

            auto* second = load(device, fixtures[1]);
            auto* other = specialized(second);
            require(bitcodeIs(other, fixtureAIR[1]) && bitcodeIs(fn, fixtureAIR[0]), "same-name functions crossed libraries");
            require([stitch(device, other).bytes isEqualToData:fixtures[1]], "DAG crossed libraries");
            require([stitch(device, fn, @"different DAG").bytes isEqualToData:fixtures[0]] && dagBuilds == 3,
                    "DAG description missing from cache key");
            std::puts("PASS same-name isolation and DAG description");

            auto* concurrent = specialized(first);
            constexpr unsigned workers = 8;
            std::barrier start(workers);
            std::atomic<bool> good = true;
            std::vector<std::thread> threads;
            const auto threadBefore = counts();
            const unsigned specializationsBefore = specializations;
            for (unsigned t = 0; t < workers; ++t) {
                threads.emplace_back([&] {
                    start.arrive_and_wait();
                    for (unsigned i = 0; i < 1000; ++i) {
                        @autoreleasepool {
                            try {
                                if (!bitcodeIs(concurrent, fixtureAIR[0]) ||
                                    ![stitch(device, concurrent, @"concurrent DAG").bytes isEqualToData:fixtures[0]])
                                    good = false;
                            } catch (const std::exception&) {
                                good = false;
                            }
                        }
                    }
                });
            }
            for (auto& thread : threads)
                thread.join();
            now = counts();
            require(good && specializations == specializationsBefore + 1 && dagBuilds == 4 &&
                    now[0] - threadBefore[0] == 1 && now[1] - threadBefore[1] == fixtures[0].length,
                    "concurrent bitcode or DAG recomputed or changed");
            std::puts("PASS 8 threads x 1000 bitcode and DAG calls");

            uintptr_t freed;
            __weak NAMDirectLibrary* weak;
            @autoreleasepool {
                auto* library = load(device, fixtures[0]);
                weak = library;
                freed = uintptr_t((__bridge void*)library);
                require(bitcodeIs(specialized(library), fixtureAIR[0]), "old library bitcode");
            }
            require(!weak, "old library was not freed");
            bool reused = false;
            for (unsigned i = 0; i < 512 && !reused; ++i) {
                @autoreleasepool {
                    auto* library = load(device, fixtures[1]);
                    reused = uintptr_t((__bridge void*)library) == freed;
                    auto* function = specialized(library);
                    require(bitcodeIs(function, fixtureAIR[1]) &&
                            [stitch(device, function).bytes isEqualToData:fixtures[1]], "freed library data was reused");
                }
            }
            require(reused || argc == 3, "ASan allocator did not reuse a library address");
            std::printf("PASS freed library lifetime (address reused=%s)\n", reused ? "yes" : "no");
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
}
