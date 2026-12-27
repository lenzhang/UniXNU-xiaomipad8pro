/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The Direct driver's own -newBufferWithBytesNoCopy:length:options:deallocator: and makeMetal (driver_body.inc, cut from the tree by
 * test-zero-buffer-host.py) with its own failure accounting, over a double of the import below them. W-258. Prints one row per
 * request; argument "quiet" also requires that an empty request leaves no failure behind. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "DirectFailureAccounting.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

struct piano_render_buffer { std::shared_ptr<const void> owner; };
static void piano_render_buffer_destroy(piano_render_buffer* buffer) { delete buffer; }
using BufferHandle = std::shared_ptr<piano_render_buffer>;

static unsigned gImports;          // requests that reached the import, so the kernel
static const char* gImportError;   // what the import answers instead of a buffer

static BufferHandle importMetal(void*, size_t, uint64_t, std::shared_ptr<const void> owner)
{
    ++gImports;
    if (gImportError)
        throw std::runtime_error(gImportError);
    return {new piano_render_buffer{std::move(owner)}, piano_render_buffer_destroy};
}

struct NoCopyImports {             // the cache never keeps anything here: every request asks the import
    template<class Import> BufferHandle get(void*, size_t, Import) { return {}; }
    void invalidate(const std::weak_ptr<piano_render_buffer>&) {}
};
static struct { NoCopyImports noCopyImports; } gState, *gDirectDeviceState = &gState;

namespace render {
struct View { View with_import_lifetime(std::shared_ptr<const void>) { return {}; } };
static View unwrap(piano_render_buffer*) { return {}; }
static piano_render_buffer* wrap(View) { return new piano_render_buffer; }
}

static NSError* directError(NSString* message, NSString* domain = MTLCommandBufferErrorDomain)
{
    return [NSError errorWithDomain:domain code:1 userInfo:@{NSLocalizedDescriptionKey: message}];
}
static void reportAllocationFailure(const char*, NSUInteger, NSUInteger, NSError*) {}
static void directRunNoCopyDeallocator(void (^cleanup)(void*, NSUInteger), const void* ptr, NSUInteger length)
{
    cleanup(const_cast<void*>(ptr), length);
}

#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@interface NAMDirectBuffer : NSObject <MTLBuffer> { @public BufferHandle backing; }
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic) NSUInteger length;
@end
@implementation NAMDirectBuffer
@synthesize device, resourceOptions, length;
@end

#include "driver_makemetal.inc"

@interface ReplayDevice : NSObject <MTLDevice>
@end
@implementation ReplayDevice
#include "driver_nocopy.inc"
@end

struct Line { bool fault; std::string text; };
static std::vector<Line> gLines;
static uint64_t gClock = 1;
static uint64_t replayClock() noexcept { return gClock; }
static void replaySink(const piano::direct::FailureLogEvent& event) noexcept { gLines.push_back({event.is_fault, event.message}); }
static uint64_t refusals() { return piano::direct::failure_count(piano::direct::FailureReason::creation_buffer_refused); }
static void fresh()                // a new process
{
    piano::direct::reset_failure_accounting_for_tests();
    piano::direct::set_failure_test_hooks(replayClock, replaySink);
    gLines.clear();
    gImports = 0;
    gImportError = nullptr;
}

int main(int argc, char** argv)
{
    const bool quiet = argc > 1 && !std::strcmp(argv[1], "quiet");
    @autoreleasepool {
        auto* device = (id<MTLDevice>)[ReplayDevice new];
        void* pages = nullptr;
        CHECK(!posix_memalign(&pages, 16384, 32768));
        __block unsigned freed = 0;
        void (^cleanup)(void*, NSUInteger) = ^(void*, NSUInteger) { ++freed; };
        const auto ask = [&](void* address, NSUInteger length) {
            return [device newBufferWithBytesNoCopy:address length:length options:MTLResourceStorageModeShared deallocator:cleanup] != nil;
        };

        // The contract of an empty request, for any address: nil, no import, the deallocator not run.
        for (void* address : {pages, (void*)nullptr, (void*)((char*)pages + 1)}) {
            fresh();
            freed = 0;
            CHECK(!ask(address, 0) && !gImports && !freed);
        }
        fresh();
        ask(pages, 0);
        const auto counted = refusals();
        std::printf("empty address=set length=0 -> nil import=%u failures=%llu fault-lines=%zu\n", gImports,
                    (unsigned long long)counted, gLines.size());
        for (const auto& line : gLines)
            std::printf("  %s %s\n", line.fault ? "F" : "E", line.text.c_str());
        CHECK(counted <= 1 && gLines.size() == counted);

        // The neighbours: every nonempty range that ends in the address space is imported and released once.
        for (NSUInteger length : {1ul, 63ul, 64ul, 4095ul, 4096ul, 4097ul, 16384ul, 32768ul}) {
            fresh();
            freed = 0;
            @autoreleasepool { CHECK(ask(pages, length)); }
            CHECK(gImports == 1 && !refusals() && freed == 1);
        }
        std::printf("nonempty lengths 1..32768 -> buffer import=1 failures=0\n");
        // Overflow and the null range stay refused before the import, each counted.
        fresh();
        freed = 0;
        CHECK(!ask(pages, UINTPTR_MAX - (uintptr_t)pages + 1) && !ask(pages, NSUIntegerMax) && !ask(nullptr, 4096));
        CHECK(!gImports && refusals() == 3 && !freed);
        std::printf("overflow, null address -> nil import=0 failures=3\n");
        // A full object table is met by the import: another line, another key.
        fresh();
        gImportError = "PianoA830 render BoImport: Unknown error: -536870210";
        CHECK(!ask(pages, 16384) && gImports == 1 && refusals() == 1 && gLines.size() == 1);
        CHECK(gLines[0].text.find("size=16384") != std::string::npos && gLines[0].text.find("BoImport") != std::string::npos);
        std::printf("full table -> nil import=1 failures=1\n  %s\n", gLines[0].text.c_str());

        // What the empty request does to the next refusal of its process: the two share reason, op and cause.
        fresh();
        ask(pages, 0);
        const size_t before = gLines.size();
        for (int i = 0; i < 8; ++i)
            ask(nullptr, 4096);
        const size_t shown = gLines.size() - before;
        std::printf("after one empty request, 8 refusals of a null range -> %zu lines (alone: 1 fault)\n", shown);
        CHECK(shown == (counted ? 0u : 1u));
        if (!counted)
            CHECK(gLines.back().fault);
        free(pages);
        if (quiet && counted) {
            std::fprintf(stderr, "an empty request is still recorded as a failure\n");
            return 1;
        }
    }
    std::puts("PASS: direct replay");
}
