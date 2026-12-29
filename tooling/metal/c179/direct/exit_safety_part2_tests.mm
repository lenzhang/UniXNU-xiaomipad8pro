/* SPDX-License-Identifier: MIT */
// Host exit-safety stress test (part 2) for the remaining four process-lifetime
// statics in pure-Direct and GLCoreIR in-process paths:
//  1. DirectRayTracing.inc:64  nativeBvhBuilder()::builder
//  2. DirectCompilerService.inc directCompilerService()::service, whose lock codeGenRequest() takes
//  3. GLCoreIRInProcess.mm:69  static APIs a (holds ARC NSString *failure)
//  4. GLCoreIRInProcess.mm:198 static std::mutex conversionMutex
//
// Each child process warms all four real production statics, then starts 2
// worker threads repeatedly exercising nativeBvhBuilder(), codeGenRequest(),
// and nbGLConvertInProcess() while a 3rd thread calls exit(0).
//
// Compile with -DPIANO_EXIT_SAFETY_NEGATIVE_CONTROL=1 (TEST ONLY) to turn a
// test-only lock in the worker loop into a plain destroyable static mutex and
// verify the 100-run loop reproduces the exit-time crash.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "DirectWait.inc"
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <map>
#include <memory>
#include <mutex>
#include <objc/message.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <xpc/xpc.h>

#include "service/DirectTarget.h"

extern char **environ;

// Constructed BEFORE every function-local static in this TU and BEFORE globals
// in the linked GLCoreIRInProcess.mm TU. Darwin's __cxa_finalize_ranges runs
// destructors in LIFO order, so any static missing [[clang::no_destroy]] is
// destroyed *before* this destructor runs its brief delay, widening the race
// window reliably.
namespace {
struct AppExitDelay {
    std::atomic<bool> active{false};
    ~AppExitDelay()
    {
        if (active.load(std::memory_order_acquire))
            usleep(3000);
    }
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
AppExitDelay gAppExitDelay;
#pragma clang diagnostic pop

void require(bool condition, const char *reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}
} // namespace

// --- 1. Real generated DirectSourceCompiler.inc (extract-source-compiler.py) ---
// Only the connection to MTLCompilerService is a stub: it refuses every request at once, so the worker loops hammer
// codeGenRequest()'s lock without starting Apple's compiler service.
namespace {
static std::atomic<uint64_t> gFakeCompilerCalls{0};

static XPC_RETURNS_RETAINED xpc_connection_t dscTestConnection(const char *, dispatch_queue_t queue)
{
    return xpc_connection_create(nullptr, queue); // an anonymous listener that no one can reach
}

static void dscTestSend(xpc_connection_t, xpc_object_t message, dispatch_queue_t queue, xpc_handler_t handler)
{
    if (xpc_dictionary_get_uint64(message, "requestType") != 9)
        gFakeCompilerCalls.fetch_add(1, std::memory_order_relaxed);
    xpc_object_t answer = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_uint64(answer, "error", 1);
    xpc_dictionary_set_string(answer, "errorMessage", "host-test-fast-refusal");
    dispatch_async(queue, ^{ handler(answer); });
}

#define xpc_connection_create dscTestConnection
#define xpc_connection_send_message_with_reply dscTestSend
#include "DirectSourceCompiler.inc"
#undef xpc_connection_send_message_with_reply
#undef xpc_connection_create
} // namespace

// --- 2. Real DirectRayTracing.inc (nativeBvhBuilder()::builder + DirectBvh.inc) ---
#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "transport.hpp"

namespace native = piano::a830;

@interface NAMDirectResource : NSObject
@property(nonatomic, strong) id<MTLDevice> device;
@end
@implementation NAMDirectResource
@end

// The fixture only needs the placement fields returned by DirectRayTracing.inc.
struct DirectRange {
    uint64_t gpu, host, offset, length;
};

struct DirectBufferView {
    size_t offset = 0;
    size_t length = 0;
};

@interface NAMDirectBuffer : NAMDirectResource {
@public
    native::Buffer backing;
}
- (DirectBufferView)viewAt:(NSUInteger)offset length:(NSUInteger)length;
- (native::Buffer)computeBinding;
@end
@implementation NAMDirectBuffer
- (DirectBufferView)viewAt:(NSUInteger)offset length:(NSUInteger)length
{
    const size_t total = backing.size();
    return {offset, length ? length : (total - offset)};
}
- (native::Buffer)computeBinding { return backing; }
@end

struct DirectBackendStub {
    std::unique_ptr<native::Engine> compute;
};
struct DirectDeviceState {
    id<MTLDevice> device = nil;
    std::unique_ptr<DirectBackendStub> backend;
};
static DirectDeviceState *gDirectDeviceState = nullptr;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#include "DirectRayTracing.inc"
#pragma clang diagnostic pop

// --- 3 & 4. Real GLCoreIRInProcess.mm TU (static APIs a + conversionMutex) ---
extern "C" NSData *nbGLConvertInProcess(NSData *ir, dispatch_data_t inputs, NSData *variant, NSUInteger stage,
                                        NSData **info, NSString **reason);

namespace {

#ifdef PIANO_EXIT_SAFETY_NEGATIVE_CONTROL
static std::mutex gPart2NegativeControlLock;
#else
[[clang::no_destroy]] static std::mutex gPart2NegativeControlLock;
#endif

static native::SharedTransport wrapTransport(std::shared_ptr<native::detail::Transport> transport)
{
    return native::SharedTransport{
        transport.get(),
        +[](void *ctx, unsigned method, const void *in, size_t in_bytes,
            void *out, size_t *out_bytes) {
            return static_cast<native::detail::Transport *>(ctx)->call(method, in, in_bytes, out, out_bytes);
        },
        +[](void *ctx, unsigned token, bool coherent, uintptr_t *address, size_t *bytes) {
            return static_cast<native::detail::Transport *>(ctx)->map_cpu(token, coherent, *address, *bytes);
        },
        +[](void *ctx, unsigned token, uintptr_t address) {
            return static_cast<native::detail::Transport *>(ctx)->unmap_cpu(token, address);
        },
        std::move(transport),
    };
}

struct Part2Harness {
    native::detail::MockLedger ledger{};
    std::shared_ptr<native::detail::Transport> io;
    std::atomic<unsigned> dispatches{0};
    DirectDeviceState deviceState;

    void init(const char *scratchPath)
    {
        const auto cacheDir = std::filesystem::path(scratchPath) / "cache-exit-safety-part2";
        setenv("PIANO_DIRECT_SHADER_CACHE_DIR", cacheDir.c_str(), 1);
        setenv("NATIVE_METAL_NO_SHADER_CACHE", "1", 1);

        const uint64_t vaStart = UINT64_C(0x100000000);
        const uint64_t vaSize = UINT64_C(4) << 30;
        io = native::detail::make_mock({
            .raytracing = true,
            .context = this,
            .complete = +[](void *ctx, const native::detail::MockDispatch &) {
                ++static_cast<Part2Harness *>(ctx)->dispatches;
            },
            .window_bytes = vaSize,
            .ledger = &ledger,
        });
        deviceState.backend = std::make_unique<DirectBackendStub>();
        deviceState.backend->compute = std::make_unique<native::Engine>(
            wrapTransport(io), native::IovaWindow{vaStart, vaSize});
        gDirectDeviceState = &deviceState;
    }
};

[[clang::no_destroy]] Part2Harness gPart2;

int runChild(const char *scratchPath)
{
    @autoreleasepool {
        gPart2.init(scratchPath);
        auto &gpu = *gDirectDeviceState->backend->compute;

        // 1. Warm DirectRayTracing.inc::nativeBvhBuilder() (loads Resources/gpu_bvh.metallib).
        auto &builder = nativeBvhBuilder();
        auto warmSrc = allocateDirectAS(4096);
        auto warmDst = allocateDirectAS(4096);
        require(warmSrc && warmDst, "allocateDirectAS failed during warmup");
        const auto warmFence = builder.gpu_copy_as(bvhView(warmSrc->buffer), bvhView(warmDst->buffer));
        require(gpu.wait(warmFence), "initial nativeBvhBuilder().gpu_copy_as failed");
        require(gPart2.dispatches.load(std::memory_order_acquire) > 0, "nativeBvhBuilder did not dispatch");

        // 2. Warm DirectCompilerService.inc directCompilerService()::service.
        const std::vector<uint8_t> req(4, 0);
        {
            NSString *warn = nil, *fail = nil;
            (void)codeGenRequest(13, req, &warn, &fail);
            require(gFakeCompilerCalls.load(std::memory_order_relaxed) == 1,
                    "DirectSourceCompiler codeGenRequest did not acquire lock and invoke build");
        }

        // 3 & 4. Warm GLCoreIRInProcess.mm (static APIs a + static std::mutex conversionMutex).
        NSData *badIr = [NSData dataWithBytes:"\x00\x00\x00\x00" length:4];
        {
            NSData *info = nil;
            NSString *reason = nil;
            NSData *air = nbGLConvertInProcess(badIr, nil, nil, 0, &info, &reason);
            require(air == nil && reason != nil, "nbGLConvertInProcess did not run convert()");
        }

        // Warm test-only negative control lock.
        {
            std::lock_guard<std::mutex> hold(gPart2NegativeControlLock);
        }

        // Enable the pre-main exit delay so any non-no_destroy static destroyed
        // before gAppExitDelay is observed by the live worker threads.
        gAppExitDelay.active.store(true, std::memory_order_release);

        std::barrier ready(3);
        std::atomic<uint64_t> w1Iters{0};
        std::atomic<uint64_t> w2Iters{0};

        auto workerLoop = [&](std::atomic<uint64_t> &counter) {
            ready.arrive_and_wait();
            auto srcAS = allocateDirectAS(4096);
            auto dstAS = allocateDirectAS(4096);
            for (;;) {
                @autoreleasepool {
                    {
                        std::lock_guard<std::mutex> hold(gPart2NegativeControlLock);
                    }
                    auto &b = nativeBvhBuilder();
                    const auto fence = b.gpu_copy_as(bvhView(srcAS->buffer), bvhView(dstAS->buffer));
                    (void)gpu.wait(fence);

                    NSString *w = nil, *f = nil;
                    (void)codeGenRequest(13, req, &w, &f);

                    NSData *info = nil;
                    NSString *reason = nil;
                    (void)nbGLConvertInProcess(badIr, nil, nil, 0, &info, &reason);

                    counter.fetch_add(1, std::memory_order_release);
                }
            }
        };

        std::thread worker1(workerLoop, std::ref(w1Iters));
        std::thread worker2(workerLoop, std::ref(w2Iters));
        std::thread exiter([&] {
            ready.arrive_and_wait();
            while (w1Iters.load(std::memory_order_acquire) < 2 ||
                   w2Iters.load(std::memory_order_acquire) < 2) {
                usleep(50);
            }
            std::exit(0);
        });

        worker1.detach();
        worker2.detach();
        exiter.join();
    }
    return 0;
}

bool stderrHasError(const std::string &text)
{
    static const char *const needles[] = {
        "mutex lock failed",
        "Invalid argument",
        "terminating",
        "AddressSanitizer",
        "ThreadSanitizer",
        "SUMMARY:",
        "FAIL:",
    };
    for (const char *needle : needles) {
        if (text.find(needle) != std::string::npos)
            return true;
    }
    return false;
}

struct ChildSlot {
    unsigned index = 0;
    pid_t pid = 0;
    int fd = -1;
    std::string stderrText;
};

int runParent(const char *selfPath, const char *scratchPath, unsigned iterations)
{
    unsigned jobs = 4;
    if (const char *envJobs = std::getenv("PIANO_EXIT_SAFETY_JOBS"); envJobs && *envJobs) {
        const unsigned parsed = static_cast<unsigned>(std::stoul(envJobs));
        if (parsed >= 1 && parsed <= 16)
            jobs = parsed;
    }

    unsigned passed = 0;
    unsigned signaled = 0;
    unsigned nonzero = 0;
    unsigned stderrErr = 0;
    std::vector<std::string> samples;

    auto runBatch = [&](unsigned startIdx, unsigned count) {
        std::vector<ChildSlot> slots(count);
        for (unsigned k = 0; k < count; ++k) {
            int pipefd[2];
            require(pipe(pipefd) == 0, "pipe");
            const int flags = fcntl(pipefd[0], F_GETFL, 0);
            require(flags >= 0 && fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK) == 0, "fcntl O_NONBLOCK");

            posix_spawn_file_actions_t actions;
            require(posix_spawn_file_actions_init(&actions) == 0, "posix_spawn_file_actions_init");
            require(posix_spawn_file_actions_addclose(&actions, pipefd[0]) == 0, "addclose");
            require(posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO) == 0, "adddup2");
            require(posix_spawn_file_actions_addclose(&actions, pipefd[1]) == 0, "addclose write");

            char *argv[] = {
                const_cast<char *>(selfPath),
                const_cast<char *>("--child"),
                const_cast<char *>(scratchPath),
                nullptr,
            };
            pid_t pid = 0;
            const int rc = posix_spawn(&pid, selfPath, &actions, nullptr, argv, environ);
            posix_spawn_file_actions_destroy(&actions);
            close(pipefd[1]);
            if (rc != 0) {
                close(pipefd[0]);
                throw std::runtime_error(std::string("posix_spawn failed: ") + std::strerror(rc));
            }
            slots[k] = {startIdx + k, pid, pipefd[0], {}};
        }

        size_t openPipes = count;
        std::vector<struct pollfd> pfds(count);
        while (openPipes > 0) {
            for (size_t k = 0; k < count; ++k) {
                pfds[k].fd = slots[k].fd;
                pfds[k].events = slots[k].fd >= 0 ? POLLIN : 0;
                pfds[k].revents = 0;
            }
            const int ready = poll(pfds.data(), static_cast<nfds_t>(count), -1);
            if (ready < 0) {
                if (errno == EINTR)
                    continue;
                throw std::runtime_error(std::string("poll failed: ") + std::strerror(errno));
            }
            char buf[1024];
            for (size_t k = 0; k < count; ++k) {
                if (slots[k].fd < 0 || !pfds[k].revents)
                    continue;
                for (;;) {
                    const ssize_t n = read(slots[k].fd, buf, sizeof(buf));
                    if (n > 0) {
                        slots[k].stderrText.append(buf, static_cast<size_t>(n));
                    } else if (n == 0) {
                        close(slots[k].fd);
                        slots[k].fd = -1;
                        --openPipes;
                        break;
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    } else if (errno != EINTR) {
                        close(slots[k].fd);
                        slots[k].fd = -1;
                        --openPipes;
                        break;
                    }
                }
            }
        }

        for (auto &slot : slots) {
            int status = 0;
            while (waitpid(slot.pid, &status, 0) < 0 && errno == EINTR) {}
            const bool okExit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            const bool badStderr = stderrHasError(slot.stderrText);
            if (okExit && !badStderr) {
                ++passed;
            } else {
                if (WIFSIGNALED(status))
                    ++signaled;
                else if (!okExit)
                    ++nonzero;
                if (badStderr)
                    ++stderrErr;
                if (samples.size() < 3) {
                    std::string desc = "iter " + std::to_string(slot.index) + ": ";
                    if (WIFSIGNALED(status))
                        desc += "signal " + std::to_string(WTERMSIG(status));
                    else if (WIFEXITED(status))
                        desc += "exit " + std::to_string(WEXITSTATUS(status));
                    else
                        desc += "status " + std::to_string(status);
                    if (!slot.stderrText.empty())
                        desc += " | stderr: " + slot.stderrText.substr(0, 300);
                    samples.push_back(std::move(desc));
                }
            }
        }
    };

    // Run child 0 alone first so it populates cache-exit-safety-part2 cleanly.
    if (iterations > 0)
        runBatch(0, 1);
    for (unsigned next = 1; next < iterations;) {
        const unsigned batch = std::min(jobs, iterations - next);
        runBatch(next, batch);
        next += batch;
    }

    const unsigned failed = iterations - passed;
    if (failed == 0) {
        std::cout << "PASS exit-safety-part2: " << passed << "/" << iterations
                  << " children exited 0 (no signal, no abort, no mutex error)\n";
        return 0;
    }

    std::cerr << "FAIL exit-safety-part2: " << passed << "/" << iterations << " passed, "
              << failed << "/" << iterations << " failed (signaled=" << signaled
              << " nonzero=" << nonzero << " stderr_err=" << stderrErr << ")\n";
    for (const auto &s : samples)
        std::cerr << "  sample: " << s << "\n";
    return 1;
}

} // namespace

int main(int argc, char **argv)
{
    try {
        const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
        require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");

        if (argc == 3 && std::strcmp(argv[1], "--child") == 0)
            return runChild(argv[2]);

        require(argc == 2 || argc == 3,
                "usage: exit-safety-part2-tests SCRATCH-DIR [ITERATIONS]");
        const unsigned iterations = argc == 3 ? static_cast<unsigned>(std::stoul(argv[2])) : 100u;
        return runParent(argv[0], argv[1], iterations);
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
