/* SPDX-License-Identifier: MIT */
// What an application sees of a command buffer's references, through public Metal calls only: on this Mac's own
// device (the reference), or with --bundle on this driver over the host's mock kernel. host.sh builds and runs both.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "DirectBundleHost.hpp"

@interface NSObject (NativeAdrenoMetalDevice)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

namespace {

constexpr auto shared = MTLResourceStorageModeShared;
id<MTLDevice> device;
bool direct;
unsigned checks, failures;
std::atomic<unsigned> calls;   // of the case's deallocators

void need(bool ok, const char* what)
{
    if (ok)
        return;
    std::fprintf(stderr, "STOP %s\n", what);
    std::_Exit(2);
}
void check(bool ok, const std::string& what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}
void openBundle(const char* bundle)
{
    auto* setup = reinterpret_cast<decltype(&dmHostSetup)>(dlsym(RTLD_DEFAULT, "dmHostSetup"));
    need(setup && setup(DirectHostMode::native, 0, false), "set up the mock kernel");
    NSString* executable = [@(bundle) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    need(dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW), "load the bundle");
    device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
}

void copy(id<MTLCommandBuffer> commands, id<MTLBuffer> from, id<MTLBuffer> to, NSUInteger length)
{
    auto encoder = [commands blitCommandEncoder];
    [encoder copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:length];
    [encoder endEncoding];
}

// A graph's constants, wherever they lie in a page (donor 93957e5a: MPSGraph passes them so and ends the process
// without a buffer). The command buffer is the last owner; the client gets its own range back, once.
void literals()
{
    const size_t page = size_t(getpagesize());
    auto* pages = static_cast<uint8_t*>(mmap(nullptr, 3 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    need(pages != MAP_FAILED, "map pages");
    for (size_t i = 0; i < 3 * page; ++i)
        pages[i] = uint8_t(i * 11 + i / page);
    const NSRange ranges[] = {{4, 4}, {12, 100}, {64, 128}, {page - 20, 40}, {page + 1, 255}, {48, 2 * page}, {0, page}};
    auto queue = [device newCommandQueue];
    auto gate = [device newSharedEvent];
    uint64_t opened = 0;
    for (bool writable : {true, false}) {
        if (!writable)
            need(!mprotect(pages, 3 * page, PROT_READ), "protect pages");
        for (const NSRange range : ranges) {
            const std::string name = std::to_string(range.length) + " bytes at " + std::to_string(range.location) +
                (writable ? "" : ", read only");
            auto* bytes = pages + range.location;
            calls = 0;
            __block bool exact = true;
            auto result = [device newBufferWithLength:range.length options:shared];
            auto commands = [queue commandBuffer];
            __block unsigned heard = 0;
            [commands addCompletedHandler:^(id<MTLCommandBuffer>) { heard = calls.load(); }];
            [commands encodeWaitForEvent:gate value:++opened];
            bool made = false;
            @autoreleasepool {
                auto buffer = [device newBufferWithBytesNoCopy:bytes length:range.length options:shared
                    deallocator:^(void* pointer, NSUInteger length) {
                        ++calls;
                        exact &= pointer == bytes && length == range.length;
                    }];
                made = buffer != nil;
                if (made) {
                    check(buffer.contents == bytes && buffer.length == range.length, name + ": the requested range");
                    copy(commands, buffer, result, range.length);
                }
            }
            check(made, name + ": a buffer");
            [commands commit];
            check(!calls, name + ": held while the work waits");
            gate.signaledValue = opened;
            [commands waitUntilCompleted];
            check(!commands.error && !std::memcmp(result.contents, bytes, range.length), name + ": its bytes");
            for (unsigned i = 0; i < 1000 && !calls && !direct; ++i)
                usleep(1000);
            check(calls == 1 && exact, name + ": one deallocator call with the client's range");
            if (direct)   // the reference lets go a moment after the handler
                check(heard == 1, name + ": before the completion handler");
            if (!writable)
                continue;
            const uint8_t before = range.location ? bytes[-1] : 0, after = bytes[range.length];
            @autoreleasepool {
                auto buffer = [device newBufferWithBytesNoCopy:bytes length:range.length options:shared deallocator:nil];
                auto fill = [queue commandBuffer];
                auto encoder = [fill blitCommandEncoder];
                [encoder fillBuffer:buffer range:NSMakeRange(0, range.length) value:0x5a];
                [encoder endEncoding];
                [fill commit];
                [fill waitUntilCompleted];
            }
            check(bytes[0] == 0x5a && bytes[range.length - 1] == 0x5a && bytes[range.length] == after &&
                  (!range.location || bytes[-1] == before), name + ": writes stay inside");
        }
    }
    munmap(pages, 3 * page);
}

// Two command buffers hold the same heap buffer. Its range is free again after the second, at the same address.
void heap()
{
    auto* descriptor = [MTLHeapDescriptor new];
    descriptor.size = 1 << 16;
    descriptor.storageMode = MTLStorageModeShared;
    auto heap = [device newHeapWithDescriptor:descriptor];
    need(heap, "a heap");
    const NSUInteger size = 40000;   // no room for a second one
    auto first = [device newCommandQueue], second = [device newCommandQueue];
    auto gate = [device newSharedEvent];
    auto one = [first commandBuffer], two = [second commandBuffer];
    auto out = [device newBufferWithLength:size options:shared];
    [one encodeWaitForEvent:gate value:1];
    [two encodeWaitForEvent:gate value:2];
    uint64_t address = 0;
    @autoreleasepool {
        auto buffer = [heap newBufferWithLength:size options:shared];
        need(buffer, "a heap buffer");
        address = buffer.gpuAddress;
        std::memset(buffer.contents, 0x21, size);
        copy(one, buffer, out, 64);
        copy(two, buffer, out, size);
    }
    [one commit];
    [two commit];
    const auto fits = [&] { @autoreleasepool { return [heap newBufferWithLength:size options:shared] != nil; } };
    check(!fits(), "occupied while two command buffers hold it");
    gate.signaledValue = 1;
    [one waitUntilCompleted];
    check(!fits(), "occupied while the second still holds it");
    gate.signaledValue = 2;
    [two waitUntilCompleted];
    check(!two.error && static_cast<uint8_t*>(out.contents)[size - 1] == 0x21, "the second copied what it held");
    id<MTLBuffer> again = nil;
    for (unsigned i = 0; i < 1000 && !(again = [heap newBufferWithLength:size options:shared]) && !direct; ++i)
        usleep(1000);
    check(again && (!direct || again.gpuAddress == address), "free after the completion, at the address it had");
    if (!again)
        return;
    std::memset(again.contents, 0x43, size);
    auto next = [first commandBuffer];
    copy(next, again, out, size);
    [next commit];
    [next waitUntilCompleted];
    check(!next.error && static_cast<uint8_t*>(out.contents)[size - 1] == 0x43, "the new buffer is its own");
}

// A long command buffer over many resources, recorded on a thread whose pool never drains.
void many()
{
    constexpr size_t count = 500;
    auto queue = [device newCommandQueue];
    auto gate = [device newSharedEvent];
    auto out = [device newBufferWithLength:4096 options:shared];
    calls = 0;
    const size_t page = size_t(getpagesize());
    auto* pages = static_cast<uint8_t*>(mmap(nullptr, count * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    need(pages != MAP_FAILED, "map pages");
    auto commands = [queue commandBuffer];
    [commands encodeWaitForEvent:gate value:1];
    @autoreleasepool {
        auto* buffers = [NSMutableArray<id<MTLBuffer>> new];
        for (size_t i = 0; i < count; ++i)
            [buffers addObject:[device newBufferWithBytesNoCopy:pages + i * page length:page options:shared
                                                    deallocator:^(void*, NSUInteger) { ++calls; }]];
        auto encoder = [commands blitCommandEncoder];
        for (unsigned round = 0; round < 3; ++round)
            for (id<MTLBuffer> buffer in buffers)
                [encoder copyFromBuffer:buffer sourceOffset:0 toBuffer:out destinationOffset:0 size:16];
        [encoder endEncoding];
    }
    check(!calls, "recorded resources are held");
    [commands commit];
    usleep(20000);
    check(!calls, "held while an event stalls the work");
    gate.signaledValue = 1;
    [commands waitUntilCompleted];
    if (!direct)
        usleep(100000);
    check(!commands.error && calls == count, "every resource let go once, the recorder's pool not drained");
    munmap(pages, count * page);
}

void dropped()
{
    auto queue = [device newCommandQueue];
    calls = 0;
    const size_t page = size_t(getpagesize());
    auto* memory = static_cast<uint8_t*>(mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
    need(memory != MAP_FAILED, "map a page");
    const auto make = [&] {
        return [device newBufferWithBytesNoCopy:memory length:page options:shared
                                    deallocator:^(void*, NSUInteger) { ++calls; }];
    };
    auto out = [device newBufferWithLength:page options:shared];
    @autoreleasepool {
        auto commands = [queue commandBuffer];
        copy(commands, make(), out, 16);
    }
    check(calls == 1, "an uncommitted command buffer lets go when it is dropped");
    if (!direct)
        return;   // nothing below ends on the reference
    calls = 0;
    auto never = [device newSharedEvent];
    auto stuck = [queue commandBuffer];
    [stuck encodeWaitForEvent:never value:1];
    @autoreleasepool { copy(stuck, make(), out, 16); }
    [stuck commit];
    check(!calls, "held by work that waits for an event nobody signals");
    [stuck waitUntilCompleted];
    check(stuck.status == MTLCommandBufferStatusError && calls == 1, "the failed work lets go, once");
    auto next = [queue commandBuffer];
    [next commit];
    [next waitUntilCompleted];
    check(!next.error, "the queue goes on");
    munmap(memory, page);
}

// CPU of the whole process for one command buffer that copies from `count` buffers four times each.
void cost(size_t count, unsigned runs)
{
    auto queue = [device newCommandQueue];
    auto out = [device newBufferWithLength:4096 options:shared];
    std::vector<id<MTLBuffer>> buffers;
    for (size_t i = 0; i < count; ++i)
        buffers.push_back([device newBufferWithLength:4096 options:shared]);
    std::vector<double> record, whole;
    for (unsigned run = 0; run < runs; ++run) @autoreleasepool {
        const auto p0 = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID), t0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        auto commands = [queue commandBuffer];
        auto encoder = [commands blitCommandEncoder];
        for (unsigned round = 0; round < 4; ++round)
            for (const auto& buffer : buffers)
                [encoder copyFromBuffer:buffer sourceOffset:0 toBuffer:out destinationOffset:0 size:16];
        [encoder endEncoding];
        [commands commit];
        const auto t1 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        [commands waitUntilCompleted];
        const auto p1 = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
        record.push_back(double(t1 - t0) / 1000);
        whole.push_back(double(p1 - p0) / 1000);
    }
    std::ranges::sort(record);
    std::ranges::sort(whole);
    std::printf("cost buffers=%-4zu runs=%u us per command buffer: record p5 %.1f median %.1f p95 %.1f, process p5 %.1f median %.1f p95 %.1f\n",
                count, runs, record[runs / 20], record[runs / 2], record[runs - runs / 20 - 1],
                whole[runs / 20], whole[runs / 2], whole[runs - runs / 20 - 1]);
}

struct Case { const char* name; void (*run)(); };
constexpr Case cases[] = {{"literals", literals}, {"heap", heap}, {"many", many}, {"dropped", dropped}};

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        int next = 1;
        if (argc > 2 && !std::strcmp(argv[1], "--bundle")) {
            direct = true;
            openBundle(argv[2]);
            next = 3;
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        need(device, "open the device");
        const char* wanted = argc > next ? argv[next] : nullptr;
        if (wanted && !std::strcmp(wanted, "cost")) {
            for (size_t count : {8, 64, 512})
                cost(count, 1001);
            return 0;
        }
        for (const auto& entry : cases)
            if (!wanted || !std::strcmp(wanted, entry.name)) {
                @autoreleasepool { entry.run(); }
                std::printf("%s done\n", entry.name);
            }
        std::printf("%u checks, %u failures\n", checks, failures);
        return failures != 0 || !checks;
    }
}
