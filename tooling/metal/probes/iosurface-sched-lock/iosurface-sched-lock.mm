/* SPDX-License-Identifier: MIT */
// iosurface-sched-lock: a CPU reader in another process against a GPU writer that is only scheduled.
//
// This process renders into an IOSurface and waits for "scheduled". A second process then takes
// IOSurfaceLock and compares every pixel. Correct drivers give three results at once: "scheduled"
// comes well before the GPU has finished, the lock waits for the GPU, and the pixels are complete.
//
//   single        one job, one surface
//   two-surfaces  one job that writes two surfaces, both locked by the reader
//   two-writers   two command buffers writing the same surface; the reader must see the second one
//   writer-dies   the writer is killed while its job is outstanding; the lock must still be granted
//
// Usage: iosurface-sched-lock [frames per case, default 20] [GPU milliseconds per job, default 40]
// Exit status: 0 pass, 1 a check failed, 2 the probe could not run.

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <spawn.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

extern char** environ;

namespace {

constexpr uint32_t kSize = 1024;
constexpr uint32_t kMultiplier = 1664525u, kIncrement = 1013904223u, kSecondSurface = 0x5a5a5a5au;
// Three recoveries in a row and the kernel driver's own limit (10 s without progress) fit in this; a lock that takes longer is lost.
constexpr int kReplyTimeoutMs = 40000;

// Each pixel's value goes through `rounds` steps of a linear congruential generator. The GPU has to
// run them all; the CPU knows the closed form. Two seeds differ in every pixel, so a pixel of an
// older frame, of the clear or of an unresolved tile never compares equal.
NSString* const kShader = @R"(
#include <metal_stdlib>
using namespace metal;
struct Job { uint seed; uint rounds; };
struct Out { float4 first [[color(0)]]; };
struct Outs { float4 first [[color(0)]]; float4 second [[color(1)]]; };
vertex float4 cover(uint i [[vertex_id]]) {
    return float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
static uint value(float4 position, constant Job& job) {
    const uint2 at = uint2(position.xy);
    uint x = (at.x | at.y << 16) ^ job.seed;
    for (uint i = 0; i < job.rounds; ++i)
        x = x * 1664525u + 1013904223u;
    return x;
}
fragment Out one(float4 position [[position]], constant Job& job [[buffer(0)]]) {
    return { unpack_unorm4x8_to_float(value(position, job)) };
}
fragment Outs two(float4 position [[position]], constant Job& job [[buffer(0)]]) {
    const uint x = value(position, job);
    return { unpack_unorm4x8_to_float(x), unpack_unorm4x8_to_float(x ^ 0x5a5a5a5au) };
}
)";

struct Request {
    uint32_t surfaces[2];
    uint32_t count;
    uint32_t seed;
    uint32_t rounds;
};

struct Reply {
    uint64_t asked;   // mach time before the first lock
    uint64_t granted; // mach time after the last lock
    uint32_t wrong[2];
    int32_t status;
};

double milliseconds(uint64_t from, uint64_t to)
{
    static const auto base = [] {
        mach_timebase_info_data_t info;
        mach_timebase_info(&info);
        return info;
    }();
    return (double(to) - double(from)) * base.numer / base.denom / 1e6;
}

bool readAll(int fd, void* data, size_t bytes, int timeoutMs)
{
    auto* at = static_cast<char*>(data);
    while (bytes) {
        pollfd ready{fd, POLLIN, 0};
        const int polled = poll(&ready, 1, timeoutMs);
        if (polled < 0 && errno == EINTR)
            continue;
        if (polled <= 0)
            return false;
        const ssize_t got = read(fd, at, bytes);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return false;
        at += got;
        bytes -= size_t(got);
    }
    return true;
}

bool writeAll(int fd, const void* data, size_t bytes)
{
    return write(fd, data, bytes) == ssize_t(bytes); // Both records are far below PIPE_BUF.
}

IOSurfaceRef makeSurface()
{
    // Global: the reader looks the surface up by its ID.
    NSDictionary* properties = @{
        (id)kIOSurfaceWidth : @(kSize), (id)kIOSurfaceHeight : @(kSize),
        (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @(uint32_t('BGRA')),
        @"IOSurfaceIsGlobal" : @YES,
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)properties);
}

uint32_t wrongPixels(IOSurfaceRef surface, uint32_t seed, uint32_t rounds, uint32_t mask)
{
    uint32_t a = 1, c = 0;
    for (uint32_t i = 0; i < rounds; ++i) {
        a *= kMultiplier;
        c = c * kMultiplier + kIncrement;
    }
    uint32_t wrong = 0;
    const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
    const size_t pitch = IOSurfaceGetBytesPerRow(surface);
    std::vector<uint32_t> row(kSize);
    for (uint32_t y = 0; y < kSize; ++y) {
        std::memcpy(row.data(), base + y * pitch, kSize * 4);
        for (uint32_t x = 0; x < kSize; ++x) {
            const uint32_t rgba = (a * ((x | y << 16) ^ seed) + c) ^ mask;
            const uint32_t bgra = (rgba & 0xff00ff00u) | (rgba >> 16 & 0xffu) | (rgba & 0xffu) << 16;
            wrong += row[x] != bgra;
        }
    }
    return wrong;
}

// The second process: lock, compare, unlock, report.
int readerMain()
{
    Request request;
    while (readAll(STDIN_FILENO, &request, sizeof(request), -1)) {
        Reply reply{};
        std::array<IOSurfaceRef, 2> surfaces{};
        for (uint32_t i = 0; i < request.count; ++i)
            if (!(surfaces[i] = IOSurfaceLookup(request.surfaces[i])))
                reply.status = kIOReturnNotFound;
        if (!reply.status) {
            reply.asked = mach_absolute_time();
            for (uint32_t i = 0; i < request.count && !reply.status; ++i)
                reply.status = IOSurfaceLock(surfaces[i], kIOSurfaceLockReadOnly, nullptr);
            reply.granted = mach_absolute_time();
        }
        for (uint32_t i = 0; i < request.count && !reply.status; ++i) {
            reply.wrong[i] = wrongPixels(surfaces[i], request.seed, request.rounds, i ? kSecondSurface : 0);
            IOSurfaceUnlock(surfaces[i], kIOSurfaceLockReadOnly, nullptr);
        }
        for (auto surface : surfaces)
            if (surface)
                CFRelease(surface);
        if (!writeAll(STDOUT_FILENO, &reply, sizeof(reply)))
            return 2;
    }
    return 0;
}

struct Child {
    pid_t pid = -1;
    int in = -1, out = -1;

    explicit Child(std::vector<const char*> arguments)
    {
        char path[4096];
        uint32_t length = sizeof(path);
        int toChild[2], fromChild[2];
        if (_NSGetExecutablePath(path, &length) || pipe(toChild) || pipe(fromChild))
            return;
        arguments.insert(arguments.begin(), path);
        arguments.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
        for (int fd : {toChild[0], toChild[1], fromChild[0], fromChild[1]})
            posix_spawn_file_actions_addclose(&actions, fd);
        if (posix_spawn(&pid, path, &actions, nullptr, const_cast<char**>(arguments.data()), environ))
            pid = -1;
        posix_spawn_file_actions_destroy(&actions);
        close(toChild[0]);
        close(fromChild[1]);
        in = toChild[1];
        out = fromChild[0];
    }
    ~Child()
    {
        close(in);
        close(out);
        if (pid > 0)
            waitpid(pid, nullptr, 0);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
};

struct Gpu {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> one, two;
    uint32_t rounds = 64;

    bool open()
    {
        device = MTLCreateSystemDefaultDevice();
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kShader options:nil error:&error];
        for (uint32_t targets = 1; library && targets <= 2; ++targets) {
            auto* descriptor = [MTLRenderPipelineDescriptor new];
            descriptor.vertexFunction = [library newFunctionWithName:@"cover"];
            descriptor.fragmentFunction = [library newFunctionWithName:targets == 1 ? @"one" : @"two"];
            for (uint32_t i = 0; i < targets; ++i)
                descriptor.colorAttachments[i].pixelFormat = MTLPixelFormatBGRA8Unorm;
            (targets == 1 ? one : two) = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        }
        queue = [device newCommandQueue];
        if (device && queue && one && two)
            return true;
        std::fprintf(stderr, "cannot set up Metal: %s\n", error.localizedDescription.UTF8String ?: "no device");
        return false;
    }

    id<MTLTexture> texture(IOSurfaceRef surface)
    {
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                             width:kSize height:kSize mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget;
        descriptor.storageMode = MTLStorageModeShared;
        return [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    }

    id<MTLCommandBuffer> encode(NSArray<id<MTLTexture>>* targets, uint32_t seed)
    {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        for (NSUInteger i = 0; i < targets.count; ++i) {
            pass.colorAttachments[i].texture = targets[i];
            pass.colorAttachments[i].loadAction = MTLLoadActionClear;
            pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        const uint32_t job[2] = {seed, rounds};
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:targets.count == 1 ? one : two];
        [encoder setFragmentBytes:job length:sizeof(job) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        return commands;
    }

    // Choose the loop count that keeps the GPU busy for about `target` ms.
    bool calibrate(id<MTLTexture> target, double wanted)
    {
        for (int i = 0; i < 12; ++i) {
            id<MTLCommandBuffer> commands = encode(@[ target ], 1);
            [commands commit];
            [commands waitUntilCompleted];
            const double took = (commands.GPUEndTime - commands.GPUStartTime) * 1e3;
            if (commands.status != MTLCommandBufferStatusCompleted || took <= 0)
                return false;
            if (took > wanted * 0.7 && took < wanted * 1.5)
                return true;
            rounds = uint32_t(std::clamp(rounds * std::clamp(wanted / took, 0.1, 8.0), 1.0, 4e6));
        }
        return true; // The rows below print what the jobs really took.
    }
};

struct Result {
    int frames = 0, late = 0, unlocked = 0, wrongFrames = 0, errors = 0;
    double outstanding = 0, waited = 0;
};

// One frame: commit, wait for "scheduled", let the reader lock, wait for the completion.
bool frame(Gpu& gpu, Child& reader, NSArray<id<MTLTexture>>* targets, IOSurfaceRef const* surfaces,
           int writers, uint32_t seed, Result& result)
{
    const auto completed = std::make_shared<std::atomic<uint64_t>>(0);
    id<MTLCommandBuffer> last;
    for (int i = 0; i < writers; ++i) {
        last = gpu.encode(targets, seed + uint32_t(i));
        if (i == writers - 1)
            [last addCompletedHandler:^(id<MTLCommandBuffer>) { completed->store(mach_absolute_time()); }];
        [last commit];
    }
    [last waitUntilScheduled];
    Request request{{}, uint32_t(targets.count), seed + uint32_t(writers - 1), gpu.rounds};
    for (uint32_t i = 0; i < request.count; ++i)
        request.surfaces[i] = IOSurfaceGetID(surfaces[i]);
    Reply reply;
    if (!writeAll(reader.in, &request, sizeof(request)) ||
        !readAll(reader.out, &reply, sizeof(reply), kReplyTimeoutMs)) {
        std::printf("the reader gave no answer within %d s\n", kReplyTimeoutMs / 1000);
        return false;
    }
    [last waitUntilCompleted];
    while (!completed->load())
        usleep(100);
    const double outstanding = milliseconds(reply.asked, completed->load());
    const double waited = milliseconds(reply.asked, reply.granted);
    ++result.frames;
    result.errors += reply.status != 0 || last.status != MTLCommandBufferStatusCompleted;
    result.wrongFrames += reply.wrong[0] || reply.wrong[1];
    if (outstanding < 5)
        ++result.late; // The GPU had (nearly) finished before the reader asked: "scheduled" was not early.
    else if (waited < outstanding / 2)
        ++result.unlocked;
    result.outstanding += outstanding;
    result.waited += waited;
    return true;
}

// The writer of writer-dies: one job, "scheduled", one byte, then death with the job outstanding.
int doomedMain(uint32_t surfaceID, uint32_t rounds)
{
    Gpu gpu;
    IOSurfaceRef surface = IOSurfaceLookup(surfaceID);
    if (!surface || !gpu.open())
        return 2;
    gpu.rounds = rounds;
    id<MTLCommandBuffer> commands = gpu.encode(@[ gpu.texture(surface) ], 1);
    [commands commit];
    [commands waitUntilScheduled];
    writeAll(STDOUT_FILENO, "s", 1);
    kill(getpid(), SIGKILL);
    return 2;
}

bool writerDies(IOSurfaceRef surface, uint32_t rounds, int count)
{
    double longest = 0;
    for (int i = 0; i < count; ++i) {
        char id[16], loops[16], byte;
        std::snprintf(id, sizeof(id), "%u", IOSurfaceGetID(surface));
        std::snprintf(loops, sizeof(loops), "%u", rounds);
        Child writer({"--doomed-writer", id, loops});
        if (writer.pid < 0 || !readAll(writer.out, &byte, 1, kReplyTimeoutMs)) {
            std::printf("writer-dies: the writer did not start\n");
            return false;
        }
        const uint64_t asked = mach_absolute_time();
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            std::printf("writer-dies: the lock failed\n");
            return false;
        }
        longest = std::max(longest, milliseconds(asked, mach_absolute_time()));
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    }
    const bool pass = longest < 2000;
    std::printf("%-12s %s  writers %d  longest lock %.1f ms\n", "writer-dies", pass ? "PASS" : "FAIL", count, longest);
    return pass;
}

void printKernelCounters(const char* when)
{
    char text[512] = "";
    size_t length = sizeof(text) - 1;
    if (sysctlbyname("machdep.piano_surface_sync", text, &length, nullptr, 0))
        std::snprintf(text, sizeof(text), "not present");
    std::printf("machdep.piano_surface_sync %s: %s\n", when, text);
}

int probeMain(int frames, double gpuMs)
{
    IOSurfaceRef surfaces[2] = {makeSurface(), makeSurface()};
    Gpu gpu;
    if (!surfaces[0] || !surfaces[1] || !gpu.open())
        return 2;
    NSArray<id<MTLTexture>>* textures = @[ gpu.texture(surfaces[0]), gpu.texture(surfaces[1]) ];
    Child reader({"--reader"});
    if (reader.pid < 0 || !gpu.calibrate(textures[0], gpuMs)) {
        std::fprintf(stderr, "cannot start the reader or run a job\n");
        return 2;
    }
    std::printf("device %s, %d frames per case, %u rounds per pixel\n", gpu.device.name.UTF8String, frames, gpu.rounds);
    printKernelCounters("before");
    bool pass = true;
    uint32_t seed = 2;
    const struct { const char* name; NSUInteger targets; int writers; } cases[] = {
        {"single", 1, 1}, {"two-surfaces", 2, 1}, {"two-writers", 1, 2}};
    for (const auto& test : cases) {
        Result result;
        for (int i = 0; i < frames; ++i) {
            @autoreleasepool {
                if (!frame(gpu, reader, [textures subarrayWithRange:NSMakeRange(0, test.targets)], surfaces,
                           test.writers, seed, result))
                    return 1;
                seed += uint32_t(test.writers);
            }
        }
        const bool good = !result.late && !result.unlocked && !result.wrongFrames && !result.errors;
        pass &= good;
        std::printf("%-12s %s  frames %d  job outstanding at the lock %.1f ms  lock waited %.1f ms (means)  "
                    "scheduled late %d  lock did not wait %d  incomplete pixels %d  errors %d\n",
                    test.name, good ? "PASS" : "FAIL", result.frames, result.outstanding / frames,
                    result.waited / frames, result.late, result.unlocked, result.wrongFrames, result.errors);
    }
    pass &= writerDies(surfaces[0], gpu.rounds, 3);
    printKernelCounters("after");
    std::printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    @autoreleasepool {
        if (argc == 2 && !std::strcmp(argv[1], "--reader"))
            return readerMain();
        if (argc == 4 && !std::strcmp(argv[1], "--doomed-writer"))
            return doomedMain(uint32_t(std::strtoul(argv[2], nullptr, 10)), uint32_t(std::strtoul(argv[3], nullptr, 10)));
        const int frames = argc > 1 ? std::atoi(argv[1]) : 20;
        const double gpuMs = argc > 2 ? std::atof(argv[2]) : 40;
        if (argc > 3 || frames < 1 || gpuMs < 10 || gpuMs > 500) {
            std::fprintf(stderr, "usage: %s [frames per case] [GPU milliseconds per job, 10 to 500]\n", argv[0]);
            return 2;
        }
        return probeMain(frames, gpuMs);
    }
}
