/* SPDX-License-Identifier: MIT */
// Verify-run host test for the barrier/isolate/ICB-replay/flush counters added
// to the PIANO_METAL_DIRECT_STATS line (brief 01-fix-direct-barrier-stats-1216).
//
// Pure-Direct mode: production DirectMetal.mm + every *.inc runs over the mock
// backend (no real GPU). Child processes run exactly one scenario each, so the
// process-lifetime counters printed by the atexit stats line ARE the deltas.
//
//   --plain-child  : 3 plain dispatches, 2 dispatches after useResource, and an
//                    ICB range of 4 dispatches with one barrier record.
//   --isolate-child: 2 dispatches of an env-listed kernel (PIANO_DIRECT_ISOLATE_
//                    KERNELS=vector_add), no useResource.
// The parent parses the child's stats line and pins every new field exactly.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>

#include "DirectFailureAccounting.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

std::string runChildCaptureStderr(const std::vector<std::string> &args,
                                  const std::vector<std::pair<std::string, std::string>> &extraEnv)
{
    int pipefd[2];
    require(pipe(pipefd) == 0, "pipe");

    posix_spawn_file_actions_t actions;
    require(posix_spawn_file_actions_init(&actions) == 0, "posix_spawn_file_actions_init");
    require(posix_spawn_file_actions_addclose(&actions, pipefd[0]) == 0, "addclose read");
    require(posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO) == 0, "adddup2 stderr");
    require(posix_spawn_file_actions_addclose(&actions, pipefd[1]) == 0, "addclose write");

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    std::vector<std::string> envStrings;
    for (char **p = environ; p && *p; ++p) {
        std::string entry(*p);
        const auto eq = entry.find('=');
        const std::string key = eq == std::string::npos ? entry : entry.substr(0, eq);
        bool replaced = false;
        for (const auto &[k, v] : extraEnv) {
            if (k == key) {
                replaced = true;
                break;
            }
        }
        if (!replaced)
            envStrings.push_back(std::move(entry));
    }
    for (const auto &[k, v] : extraEnv)
        envStrings.push_back(k + "=" + v);
    std::vector<char *> envp;
    envp.reserve(envStrings.size() + 1);
    for (auto &e : envStrings)
        envp.push_back(e.data());
    envp.push_back(nullptr);

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, args[0].c_str(), &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);
    if (rc != 0) {
        close(pipefd[0]);
        throw std::runtime_error(std::string("posix_spawn failed: ") + std::strerror(rc));
    }

    std::string captured;
    char buf[1024];
    for (;;) {
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n > 0)
            captured.append(buf, static_cast<size_t>(n));
        else if (n == 0)
            break;
        else if (errno != EINTR)
            break;
    }
    close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            ("stats child failed; stderr: " + captured).c_str());
    return captured;
}

// Parse "key=value" tokens out of the single PIANO_METAL_DIRECT_STATS line.
std::map<std::string, std::string> parseStatsLine(const std::string &stderrOut)
{
    const auto start = stderrOut.find("native-metal direct:");
    require(start != std::string::npos, "no PIANO_METAL_DIRECT_STATS line on stderr");
    const auto end = stderrOut.find('\n', start);
    require(end != std::string::npos, "stats line unterminated");
    std::map<std::string, std::string> fields;
    const std::string line = stderrOut.substr(start, end - start);
    size_t pos = line.find(' ');
    while (pos != std::string::npos) {
        const auto space = line.find(' ', pos);
        const std::string token = line.substr(pos, space == std::string::npos ? std::string::npos : space - pos);
        const auto eq = token.find('=');
        if (eq != std::string::npos)
            fields[token.substr(0, eq)] = token.substr(eq + 1);
        if (space == std::string::npos)
            break;
        pos = space + 1;
    }
    return fields;
}

void requireField(const std::map<std::string, std::string> &fields, const char *name,
                  const std::string &expected, const char *context)
{
    const auto it = fields.find(name);
    require(it != fields.end(), context);
    require(it->second == expected, context);
}

} // namespace

#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "render/DirectMetalBackend.hpp"
#include "render/DirectRenderC.h"
#include "transport.hpp"

namespace piano::a830::render {

struct PureMockBackend {
    std::shared_ptr<piano::a830::detail::Transport> transport;
    std::unique_ptr<piano::a830::Engine> compute;
    piano_render_engine *render = nullptr;
    piano::a830::detail::MockLedger ledger{};

    static std::atomic<bool> fail_open;

    explicit PureMockBackend(mach_port_t)
    {
        if (fail_open.load(std::memory_order_acquire))
            throw std::runtime_error("simulated accelerator open failure");
        constexpr uint64_t vaSize = UINT64_C(4) << 30;
        transport = piano::a830::detail::make_mock({
            .raytracing = false,
            .window_bytes = vaSize,
            .ledger = &ledger,
        });
        NativeAdrenoAbiDeviceInfo info{};
        piano::a830::IovaWindow upper{};
        if (transport->query(NativeAdrenoMethodGetDeviceInfo, info) != kIOReturnSuccess ||
            !native_adreno_direct_partition(info.va_start, info.va_size, 4096, &upper.base, &upper.bytes))
            throw std::runtime_error("mock direct partition failed");
        setenv("PIANO_DIRECT_SHADER_CACHE", "0", 1);
        compute = std::make_unique<piano::a830::Engine>(transport, upper);

        struct Holder {
            std::shared_ptr<piano::a830::detail::Transport> io;
            std::atomic<unsigned> refs{1};
        };
        auto *holder = new Holder{transport};
        piano_render_transport callbacks{
            .context = holder,
            .call = +[](void *ctx, uint32_t method, const void *in, size_t in_bytes,
                        void *out, size_t *out_bytes) -> int32_t {
                return static_cast<Holder *>(ctx)->io->call(method, in, in_bytes, out, out_bytes);
            },
            .map_cpu = +[](void *ctx, uint32_t token, uint8_t coherent, uintptr_t *address,
                           size_t *bytes) -> int32_t {
                return static_cast<Holder *>(ctx)->io->map_cpu(token, coherent != 0, *address, *bytes);
            },
            .unmap_cpu = +[](void *ctx, uint32_t token, uintptr_t address) -> int32_t {
                return static_cast<Holder *>(ctx)->io->unmap_cpu(token, address);
            },
            .retain = +[](void *ctx) { ++static_cast<Holder *>(ctx)->refs; },
            .release = +[](void *ctx) {
                auto *h = static_cast<Holder *>(ctx);
                if (--h->refs == 0)
                    delete h;
            },
        };
        const int st = piano_render_engine_create_with_transport(
            &callbacks, info.va_start, upper.base - info.va_start, &render);
        callbacks.release(holder);
        if (st != PIANO_RENDER_OK || !render)
            throw std::runtime_error(piano_render_last_error());
    }

    ~PureMockBackend()
    {
        if (render)
            piano_render_engine_destroy(render);
    }

    PureMockBackend(const PureMockBackend &) = delete;
    PureMockBackend &operator=(const PureMockBackend &) = delete;
};

std::atomic<bool> PureMockBackend::fail_open{false};

} // namespace piano::a830::render
using piano::a830::render::PureMockBackend;

// Route DirectMetal.mm's render::MetalBackend directly to PureMockBackend so
// the full production DirectMetal.mm + *.inc stack runs without a real GPU.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"
#define MetalBackend PureMockBackend
#include "DirectMetal.mm"
#undef MetalBackend
#pragma clang diagnostic pop

namespace {

id<MTLComputePipelineState> makePipeline(id<MTLDevice> device, NSData *air)
{
    NSError *err = nil;
    dispatch_data_t data = dispatch_data_create(air.bytes, air.length, nullptr,
                                                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [device newLibraryWithData:data error:&err];
    require(lib != nil, "metallib load failed");
    id<MTLFunction> fn = [lib newFunctionWithName:@"vector_add"];
    require(fn != nil, "vector_add function missing");
    id<MTLComputePipelineState> pipe = [device newComputePipelineStateWithFunction:fn error:&err];
    require(pipe != nil, "compute pipeline creation failed");
    return pipe;
}

void bindTriple(id<MTLComputeCommandEncoder> enc, id<MTLBuffer> a, id<MTLBuffer> b, id<MTLBuffer> c)
{
    [enc setBuffer:a offset:0 atIndex:0];
    [enc setBuffer:b offset:0 atIndex:1];
    [enc setBuffer:c offset:0 atIndex:2];
}

constexpr MTLSize kGrid = {2, 1, 1};
constexpr MTLSize kLocal = {64, 1, 1};

// Exactly one command buffer per scenario: at depth 1 every commit takes the
// flushCompute path, so compute_flushes/flush_dispatches are pinned too.
int runPlainChild(const char *metallibPath)
{
    setenv("NMB_DEVICE_BASE_NSOBJECT", "1", 1);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "stats child open_direct");
    NSData *air = [NSData dataWithContentsOfFile:@(metallibPath)];
    require(air && air.length > 0, "stats child missing metallib");
    id<MTLComputePipelineState> pipe = makePipeline(device, air);
    id<MTLBuffer> a = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> c = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    require(a && b && c, "stats child buffers");
    id<MTLCommandQueue> q = [device newCommandQueue];
    require(q != nil, "stats child queue");

    // (1) plain dispatches: no useResource, no listed kernel.
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipe];
        bindTriple(enc, a, b, c);
        for (int i = 0; i < 3; ++i)
            [enc dispatchThreadgroups:kGrid threadsPerThreadgroup:kLocal];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.error == nil, "plain dispatches failed the command buffer");
    }
    // (2) useResource first, then dispatches: every one isolates.
    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipe];
        bindTriple(enc, a, b, c);
        [enc useResource:a usage:MTLResourceUsageRead];
        for (int i = 0; i < 2; ++i)
            [enc dispatchThreadgroups:kGrid threadsPerThreadgroup:kLocal];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.error == nil, "useResource dispatches failed the command buffer");
    }
    // (3) ICB: 4 concurrent dispatches, entry 2 carries the barrier record.
    {
        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        desc.inheritPipelineState = NO;
        desc.inheritBuffers = NO;
        desc.maxKernelBufferBindCount = 3;
        id<MTLIndirectCommandBuffer> icb =
            [device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:4
                                                   options:MTLResourceStorageModeShared];
        require(icb != nil, "stats child ICB create");
        for (NSUInteger i = 0; i < 4; ++i) {
            id<MTLIndirectComputeCommand> cmd = [icb indirectComputeCommandAtIndex:i];
            require(cmd != nil, "stats child ICB command");
            [cmd setComputePipelineState:pipe];
            [cmd setKernelBuffer:a offset:0 atIndex:0];
            [cmd setKernelBuffer:b offset:0 atIndex:1];
            [cmd setKernelBuffer:c offset:0 atIndex:2];
            [cmd concurrentDispatchThreadgroups:kGrid threadsPerThreadgroup:kLocal];
            if (i == 2)
                [cmd setBarrier];
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pipe];
        bindTriple(enc, a, b, c);
        [enc dispatchThreadgroups:kGrid threadsPerThreadgroup:kLocal];  // enclosing plain dispatch
        [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 4)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.error == nil, "ICB replay failed the command buffer");
    }
    return 0;
}

int runIsolateChild(const char *metallibPath)
{
    setenv("NMB_DEVICE_BASE_NSOBJECT", "1", 1);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "isolate child open_direct");
    NSData *air = [NSData dataWithContentsOfFile:@(metallibPath)];
    require(air && air.length > 0, "isolate child missing metallib");
    id<MTLComputePipelineState> pipe = makePipeline(device, air);
    id<MTLBuffer> a = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> c = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    require(a && b && c, "isolate child buffers");
    id<MTLCommandQueue> q = [device newCommandQueue];

    // env-listed kernel (the spawn env carries PIANO_DIRECT_ISOLATE_KERNELS);
    // the list is captured on the first dispatch, so no useResource here.
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pipe];
    bindTriple(enc, a, b, c);
    for (int i = 0; i < 2; ++i)
        [enc dispatchThreadgroups:kGrid threadsPerThreadgroup:kLocal];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.error == nil, "isolate-listed dispatches failed the command buffer");
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
            require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");

            if (argc == 3 && std::strcmp(argv[1], "--plain-child") == 0)
                return runPlainChild(argv[2]);
            if (argc == 3 && std::strcmp(argv[1], "--isolate-child") == 0)
                return runIsolateChild(argv[2]);
            require(argc == 2, "usage: barrier-stats-verify-tests VECTOR-ADD-METALLIB");

            // Child 1: plain + useResource + ICB with one barrier. The stats
            // line must carry every new field name, with exact values.
            const std::string plain = runChildCaptureStderr(
                {argv[0], "--plain-child", argv[1]},
                {{"PIANO_METAL_DIRECT_STATS", "1"}, {"PIANO_TEST_NO_REAL_DEVICE", "1"},
                 {"PIANO_DIRECT_COMPUTE_DEPTH", "1"}});
            const auto fields = parseStatsLine(plain);
            requireField(fields, "direct_dispatches", "10", "plain direct_dispatches");
            requireField(fields, "barrier_before", "2", "plain barrier_before");
            requireField(fields, "isolate_indirect", "2", "plain isolate_indirect");
            requireField(fields, "isolate_listed", "0", "plain isolate_listed");
            requireField(fields, "replay_dispatches", "4", "plain replay_dispatches");
            requireField(fields, "replay_ranges", "1", "plain replay_ranges");
            requireField(fields, "replay_drains", "2", "plain replay_drains");
            requireField(fields, "replay_barrier_drains", "1", "plain replay_barrier_drains");
            requireField(fields, "compute_flushes", "3", "plain compute_flushes");
            requireField(fields, "flush_dispatches", "6", "plain flush_dispatches");
            // The pre-existing fields must still print (same stats line).
            for (const char *name : {"compute_submits", "native_dispatches", "native_blits"})
                require(fields.count(name) != 0, "stats line lost a pre-existing field");

            // Child 2: env-listed kernel, two dispatches, no useResource.
            const std::string listed = runChildCaptureStderr(
                {argv[0], "--isolate-child", argv[1]},
                {{"PIANO_METAL_DIRECT_STATS", "1"}, {"PIANO_TEST_NO_REAL_DEVICE", "1"},
                 {"PIANO_DIRECT_COMPUTE_DEPTH", "1"}, {"PIANO_DIRECT_ISOLATE_KERNELS", "vector_add"}});
            const auto listedFields = parseStatsLine(listed);
            requireField(listedFields, "direct_dispatches", "2", "listed direct_dispatches");
            requireField(listedFields, "barrier_before", "2", "listed barrier_before");
            requireField(listedFields, "isolate_indirect", "0", "listed isolate_indirect");
            requireField(listedFields, "isolate_listed", "2", "listed isolate_listed");
            requireField(listedFields, "replay_dispatches", "0", "listed replay_dispatches");
            requireField(listedFields, "replay_ranges", "0", "listed replay_ranges");
            requireField(listedFields, "replay_drains", "0", "listed replay_drains");
            requireField(listedFields, "replay_barrier_drains", "0", "listed replay_barrier_drains");
            requireField(listedFields, "compute_flushes", "1", "listed compute_flushes");
            requireField(listedFields, "flush_dispatches", "2", "listed flush_dispatches");

            std::cout << "PASS barrier/isolate/replay/flush counter deltas exact "
                         "(plain + env-listed children, stats line fields pinned)\n";
            return 0;
        } catch (const std::exception &error) {
            std::cerr << "FAIL: " << error.what() << "\n";
            return 1;
        }
    }
}
