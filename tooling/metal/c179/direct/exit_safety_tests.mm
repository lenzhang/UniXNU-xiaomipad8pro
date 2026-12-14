/* SPDX-License-Identifier: MIT */
// Host exit-safety stress test for hybrid NAM + Direct process-lifetime state.
// Spawns child processes that open the device through DirectSession.inc, create
// NBDirectComputeEngine lazily on first compute dispatch, hammer compute
// dispatch / directEngine() / directImageLookup() / DirectBvh.inc / frontend
// locks from 2 worker threads while a 3rd thread calls exit(0).
//
// Compile with -DPIANO_EXIT_SAFETY_NEGATIVE_CONTROL=1 (TEST ONLY) to make one
// of the frontend-side locks a plain destroyable static and verify the 100-run
// loop reproduces the exit-time crash.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <atomic>
#include <barrier>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern char **environ;

// Constructed BEFORE every Direct / frontend static below. Darwin's
// __cxa_finalize_ranges runs destructors in LIFO order, so any static lacking
// [[clang::no_destroy]] is destroyed *before* this destructor runs its brief
// delay, widening the exact race window seen in real apps whose own pre-main
// static destructors outlive NAM's lazily registered ones.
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
} // namespace

#include "NativeAdrenoABI.h"
#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "transport.hpp"

struct NmbEncoder;
struct NmbBuffer;
struct NmbTexture;

#include "DirectSession.inc"

using namespace piano::a830;

namespace {

void require(bool condition, const char *reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

} // namespace

struct NmbBuffer { Buffer buffer; };
struct NmbTexture { Buffer buffer; NativeAdrenoDirectImage image; };
struct NmbTextureDescriptor { uint64_t format, width, height; };
struct NmbSamplerDescriptor {
    uint64_t s_address, t_address, max_anisotropy, min_filter, mag_filter, normalized;
    float lod_min, lod_max;
};
struct DirectPipeline;
struct DirectConstant {
    uint32_t index, type;
    std::string name;
    std::vector<std::byte> bytes;
};

@interface NBBuffer : NSObject {
@public
    NmbBuffer resource;
}
- (NmbBuffer *)handle;
- (NSUInteger)length;
@end
@implementation NBBuffer
- (NmbBuffer *)handle { return &resource; }
- (NSUInteger)length { return resource.buffer.size(); }
@end

@interface NBTexture : NSObject {
@public
    NmbTexture resource;
}
@property(nonatomic) NmbTextureDescriptor descriptor;
@property(nonatomic) uint32_t pvrtc;
- (NmbTexture *)handle;
@end
@implementation NBTexture
- (NmbTexture *)handle { return &resource; }
@end

@interface NBLibrary : NSObject
@property(nonatomic,strong) NSData *rawAir;
@end
@implementation NBLibrary
@end

@interface NBFunction : NSObject
@property(nonatomic,strong) NBLibrary *library;
@property(nonatomic,copy) NSString *name, *bitcodeName;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic) std::vector<DirectConstant> directConstants;
@end
@implementation NBFunction
@end

@interface NBComputePipeline : NSObject
@property(nonatomic) std::shared_ptr<DirectPipeline> directSource;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
@end
@implementation NBComputePipeline
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
@end

@interface NBSampler : NSObject
@property(nonatomic) NmbSamplerDescriptor descriptor;
@end
@implementation NBSampler
@end

struct NmbEncoder {
    struct Lease {
        uintptr_t context;
        bool (*run)(uintptr_t);
        void (*release)(uintptr_t);
        ~Lease() { release(context); }
    };
    std::vector<std::function<bool()>> steps;
    size_t native_steps = 0;

    void finish()
    {
        for (const auto& step : steps)
            require(step(), "ordered direct command step failed");
        steps.clear();
    }
};

extern "C" int nmb_compute_direct(NmbEncoder *encoder, uintptr_t context,
                                  bool (*run)(uintptr_t), void (*release)(uintptr_t))
{
    auto lease = std::shared_ptr<NmbEncoder::Lease>(new NmbEncoder::Lease{context, run, release});
    encoder->steps.emplace_back([lease] { return lease->run(lease->context); });
    ++encoder->native_steps;
    return 1;
}

extern "C" size_t nmb_function_constant_size(uint64_t) { return 4; }
extern "C" uint64_t nmb_buffer_direct_address(const NmbBuffer *buffer) { return buffer->buffer.gpu_address(); }
extern "C" uint64_t nmb_texture_direct_image(const NmbTexture *texture) { return reinterpret_cast<uint64_t>(texture); }
static NSData *functionBitcode(NBFunction *) { return nil; }

#include "DirectCompute.inc"

// Pull in production DirectBvh.inc so gASLock and gASPools are exercised live
// under concurrent exit alongside DirectSession.inc and DirectCompute.inc.
static direct::NBDirectComputeEngine& requireDirectEngine()
{
    if (auto *engine = directEngine())
        return *engine;
    throw std::runtime_error("direct compute engine is unavailable");
}
static direct::Heap allocateBvhHeap(size_t bytes) { return requireDirectEngine().new_heap(bytes); }
static NBBuffer *nativeBuffer(id<MTLBuffer> object) { return (NBBuffer *)object; }
using DirectBuildBuffer = NBBuffer;
#include "DirectBvh.inc"

namespace {

// Frontend-side locks & containers matching the patched frontend.mm statics.
// Under -DPIANO_EXIT_SAFETY_NEGATIVE_CONTROL=1 (TEST ONLY), gFrontendCommitLock
// becomes a plain destroyable static std::mutex to prove the test catches the
// exact exit-time destruction bug.
#ifdef PIANO_EXIT_SAFETY_NEGATIVE_CONTROL
static std::mutex gFrontendCommitLock;
#else
[[clang::no_destroy]] static std::mutex gFrontendCommitLock;
#endif
[[clang::no_destroy]] static std::mutex gFrontendSurfaceImportLock;
[[clang::no_destroy]] static std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> gFrontendSurfaceImportFlights;
[[clang::no_destroy]] static std::mutex gFrontendResidentTexturesLock;
[[clang::no_destroy]] static std::mutex gFrontendXpcLock;
[[clang::no_destroy]] static std::mutex gFrontendXpcExchangeLock;
[[clang::no_destroy]] static std::shared_ptr<std::atomic<bool>> gFrontendXpcDead;
[[clang::no_destroy]] static std::mutex gFrontendRuntimeHandleLock;
[[clang::no_destroy]] static std::unordered_map<uint64_t, uint64_t> gFrontendAnswers;

static uint64_t frontendAskAnswer(uint64_t key)
{
    [[clang::no_destroy]] static std::mutex lock;
    [[clang::no_destroy]] static std::unordered_map<uint64_t, uint64_t> kept;
    std::lock_guard<std::mutex> hold(lock);
    auto it = kept.find(key);
    if (it != kept.end())
        return it->second;
    const uint64_t value = key ^ 0x5a5a5a5au;
    kept[key] = value;
    return value;
}

static uint64_t frontendCodeGenInProc(uint64_t tag)
{
    [[clang::no_destroy]] static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    return tag + 1;
}

static std::string_view frontendIsolationList()
{
    [[clang::no_destroy]] static const std::string names = std::getenv("PIANO_DIRECT_ISOLATE_KERNELS") ?: "";
    return names;
}

static void exerciseFrontendLocks(uint64_t iter)
{
    {
        std::lock_guard<std::mutex> hold(gFrontendCommitLock);
        (void)iter;
    }
    {
        std::lock_guard<std::mutex> hold(gFrontendRuntimeHandleLock);
        (void)iter;
    }
    {
        std::lock_guard<std::mutex> hold(gFrontendSurfaceImportLock);
        const uint64_t k = iter & 7u;
        auto flight = std::make_shared<std::atomic<bool>>(false);
        gFrontendSurfaceImportFlights[k] = flight;
        flight->store(true, std::memory_order_release);
        gFrontendSurfaceImportFlights.erase(k);
    }
    {
        std::lock_guard<std::mutex> hold(gFrontendResidentTexturesLock);
        (void)iter;
    }
    {
        std::lock_guard<std::mutex> exchange(gFrontendXpcExchangeLock);
        std::lock_guard<std::mutex> hold(gFrontendXpcLock);
        if (!gFrontendXpcDead)
            gFrontendXpcDead = std::make_shared<std::atomic<bool>>(false);
        (void)gFrontendXpcDead->load(std::memory_order_relaxed);
    }
    (void)gFrontendAnswers.at(1u);
    (void)frontendAskAnswer(iter & 15u);
    (void)frontendCodeGenInProc(iter);
    (void)frontendIsolationList().size();
}

struct FakeIcdState;
struct FakeIcdHandle {
    void *image = nullptr;
    void (*reset)(uint64_t, uint64_t, uint32_t, bool) = nullptr;
    void (*device_open)(bool) = nullptr;

    explicit FakeIcdHandle(const char *path)
    {
        image = dlopen(path, RTLD_LOCAL | RTLD_NOW);
        require(image != nullptr, "dlopen fake ICD");
        reset = reinterpret_cast<decltype(reset)>(dlsym(image, "piano_lazy_fake_icd_reset"));
        device_open = reinterpret_cast<decltype(device_open)>(dlsym(image, "piano_lazy_fake_icd_device_open"));
        require(reset && device_open, "fake ICD symbols");
    }
    // Intentionally leak handle for process lifetime in child mode.
};

struct MockHarness {
    detail::MockLedger ledger{};
    std::shared_ptr<detail::Transport> io;
    std::unique_ptr<Engine> legacy;
    std::atomic<unsigned> factory_calls{0};
    std::atomic<unsigned> dispatches_completed{0};
    uint64_t va_start = UINT64_C(0x100000000);
    uint64_t va_size = UINT64_C(4) << 30;

    static SharedTransport wrapTransport(std::shared_ptr<detail::Transport> transport)
    {
        return SharedTransport{
            transport.get(),
            +[](void *ctx, unsigned method, const void *in, size_t in_bytes,
                void *out, size_t *out_bytes) {
                return static_cast<detail::Transport *>(ctx)->call(method, in, in_bytes, out, out_bytes);
            },
            +[](void *ctx, unsigned token, bool coherent, uintptr_t *address, size_t *bytes) {
                return static_cast<detail::Transport *>(ctx)->map_cpu(token, coherent, *address, *bytes);
            },
            +[](void *ctx, unsigned token, uintptr_t address) {
                return static_cast<detail::Transport *>(ctx)->unmap_cpu(token, address);
            },
            std::move(transport),
        };
    }

    void init()
    {
        io = detail::make_mock({
            .raytracing = true,
            .context = this,
            .complete = +[](void *ctx, const detail::MockDispatch&) {
                ++static_cast<MockHarness *>(ctx)->dispatches_completed;
            },
            .window_bytes = va_size,
            .ledger = &ledger,
        });
        uint64_t base = 0, bytes = 0;
        require(native_adreno_direct_partition(va_start, va_size, 16384, &base, &bytes), "partition");
        const char *savedCache = std::getenv("PIANO_DIRECT_SHADER_CACHE");
        std::string savedValue = savedCache ? savedCache : "";
        setenv("PIANO_DIRECT_SHADER_CACHE", "0", 1);
        legacy = std::make_unique<Engine>(wrapTransport(io), IovaWindow{va_start, base - va_start});
        if (savedCache)
            setenv("PIANO_DIRECT_SHADER_CACHE", savedValue.c_str(), 1);
        else
            unsetenv("PIANO_DIRECT_SHADER_CACHE");
    }

    NBBuffer *makeLegacyBuffer(size_t length)
    {
        auto *buf = [NBBuffer new];
        buf->resource.buffer = legacy->allocate(length);
        return buf;
    }
};

[[clang::no_destroy]] MockHarness gHarness;

std::unique_ptr<NBDirectComputeEngine> mockFactory(const NativeAdrenoDirectSession& session)
{
    ++gHarness.factory_calls;
    return NBDirectComputeEngine::create_if_enabled(
        MockHarness::wrapTransport(gHarness.io), {session.direct_base, session.direct_bytes});
}

NBComputePipeline *makeKernelPipeline(NSData *air, const char *entry)
{
    auto *fn = [NBFunction new];
    fn.library = [NBLibrary new];
    fn.library.rawAir = air;
    fn.functionType = MTLFunctionTypeKernel;
    fn.name = @(entry);
    auto *state = [NBComputePipeline new];
    state.directSource = directPipeline(fn);
    return state;
}

int runChild(const char *icdPath, const char *metallibPath, const char *scratchPath)
{
    @autoreleasepool {
        unsetenv("PIANO_METAL_DIRECT");
        unsetenv("PIANO_METAL_DIRECT_COMPUTE");
        unsetenv("PIANO_METAL_DIRECT_RT");
        const auto cacheDir = std::filesystem::path(scratchPath) / "cache-exit-safety";
        setenv("PIANO_DIRECT_SHADER_CACHE_DIR", cacheDir.c_str(), 1);

        NSData *air = [NSData dataWithContentsOfFile:@(metallibPath)];
        require(air && air.length > 0, "missing vector_add.metallib");

        gHarness.init();
        FakeIcdHandle icd(icdPath);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        gDirectState.factory = mockFactory;

        // Open device through the real lazy DirectSession.inc path.
        native_bridge_metal_direct_service(0x1000);
        {
            std::optional<DirectOpen> directOpen;
            prepareDirectOpen(directOpen, icdPath);
            icd.device_open(true);
            if (directOpen)
                directOpen->attach();
        }
        require(directSessionAvailable(), "direct session unavailable");
        require(gDirectState.engine.load() == nullptr && gHarness.factory_calls == 0,
                "engine created eagerly before first dispatch");

        // Pre-allocate pipeline and buffers and run the first compute dispatch
        // through the real lazy creation path.
        NBComputePipeline *pipe = makeKernelPipeline(air, "vector_add");
        require(pipe.directSource != nullptr, "missing directSource");
        NBBuffer *a = gHarness.makeLegacyBuffer(256);
        NBBuffer *b = gHarness.makeLegacyBuffer(256);
        NBBuffer *c = gHarness.makeLegacyBuffer(256);
        {
            NmbEncoder encoder;
            DirectEncoder work;
            work.pipeline = pipe;
            work.buffers[0].buffer = a;
            work.buffers[1].buffer = b;
            work.buffers[2].buffer = c;
            require(work.dispatch(&encoder, {1, 1, 1}, {64, 1, 1}, false) == 1,
                    "first compute dispatch did not route to Direct");
            encoder.finish();
        }
        require(gHarness.factory_calls == 1 && directEngine() != nullptr && gHarness.dispatches_completed == 1,
                "lazy engine did not initialize and retire first dispatch");

        // Warm DirectBvh.inc and frontend-side statics so all function-local
        // statics are initialized before exit(0) starts __cxa_finalize_ranges.
        {
            auto placement = allocateDirectAS(4096);
            require(placement != nullptr, "initial allocateDirectAS failed");
        }
        gFrontendAnswers[1u] = 42u;
        exerciseFrontendLocks(0);

        // Enable the pre-main exit delay so any non-no_destroy static destroyed
        // before gAppExitDelay is guaranteed to be observed by live workers.
        gAppExitDelay.active.store(true, std::memory_order_release);

        std::barrier ready(3);
        std::atomic<uint64_t> w1Iters{0};
        std::atomic<uint64_t> w2Iters{0};

        std::thread worker1([&] {
            ready.arrive_and_wait();
            for (;;) {
                @autoreleasepool {
                    (void)directEngine();
                    (void)directSessionAvailable();
                    (void)directRayTracing();
                    NativeAdrenoDirectSession snap{};
                    (void)native_bridge_metal_direct_session(&snap);

                    NmbEncoder enc;
                    DirectEncoder work;
                    work.pipeline = pipe;
                    work.buffers[0].buffer = a;
                    work.buffers[1].buffer = b;
                    work.buffers[2].buffer = c;
                    (void)work.dispatch(&enc, {1, 1, 1}, {64, 1, 1}, false);
                    enc.finish();

                    auto placement = allocateDirectAS(4096);
                    (void)placement;
                    w1Iters.fetch_add(1, std::memory_order_release);
                }
            }
        });

        std::thread worker2([&] {
            ready.arrive_and_wait();
            for (uint64_t i = 1;; ++i) {
                @autoreleasepool {
                    (void)directEngine();
                    NativeAdrenoDirectImage img{};
                    (void)directImageLookup(0x1234 + (i & 7u), &img);

                    auto placement = allocateDirectAS(2048);
                    (void)placement;

                    exerciseFrontendLocks(i);
                    w2Iters.fetch_add(1, std::memory_order_release);
                }
            }
        });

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

bool stderrHasError(const std::string& text)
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

int runParent(const char *selfPath, const char *icdPath, const char *metallibPath,
              const char *scratchPath, unsigned iterations)
{
    unsigned passed = 0;
    unsigned signaled = 0;
    unsigned nonzero = 0;
    unsigned stderrErr = 0;
    std::vector<std::string> samples;

    for (unsigned i = 0; i < iterations; ++i) {
        int pipefd[2];
        require(pipe(pipefd) == 0, "pipe");

        posix_spawn_file_actions_t actions;
        require(posix_spawn_file_actions_init(&actions) == 0, "posix_spawn_file_actions_init");
        require(posix_spawn_file_actions_addclose(&actions, pipefd[0]) == 0, "addclose");
        require(posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO) == 0, "adddup2");
        require(posix_spawn_file_actions_addclose(&actions, pipefd[1]) == 0, "addclose write");

        char *argv[] = {
            const_cast<char *>(selfPath),
            const_cast<char *>("--child"),
            const_cast<char *>(icdPath),
            const_cast<char *>(metallibPath),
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

        std::string childStderr;
        char buf[1024];
        for (;;) {
            const ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0)
                childStderr.append(buf, static_cast<size_t>(n));
            else if (n == 0)
                break;
            else if (errno != EINTR)
                break;
        }
        close(pipefd[0]);

        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

        const bool okExit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        const bool badStderr = stderrHasError(childStderr);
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
                std::string desc = "iter " + std::to_string(i) + ": ";
                if (WIFSIGNALED(status))
                    desc += "signal " + std::to_string(WTERMSIG(status));
                else if (WIFEXITED(status))
                    desc += "exit " + std::to_string(WEXITSTATUS(status));
                else
                    desc += "status " + std::to_string(status);
                if (!childStderr.empty()) {
                    desc += " | stderr: " + childStderr.substr(0, 300);
                }
                samples.push_back(std::move(desc));
            }
        }
    }

    const unsigned failed = iterations - passed;
    if (failed == 0) {
        std::cout << "PASS exit-safety: " << passed << "/" << iterations
                  << " children exited 0 (no signal, no abort, no mutex error)\n";
        return 0;
    }

    std::cerr << "FAIL exit-safety: " << passed << "/" << iterations << " passed, "
              << failed << "/" << iterations << " failed (signaled=" << signaled
              << " nonzero=" << nonzero << " stderr_err=" << stderrErr << ")\n";
    for (const auto& s : samples)
        std::cerr << "  sample: " << s << "\n";
    return 1;
}

} // namespace

int main(int argc, char **argv)
{
    try {
        const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
        require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");

        if (argc == 5 && std::strcmp(argv[1], "--child") == 0)
            return runChild(argv[2], argv[3], argv[4]);

        require(argc == 4 || argc == 5,
                "usage: exit-safety-tests FAKE-ICD VECTOR-ADD-METALLIB SCRATCH-DIR [ITERATIONS]");
        const unsigned iterations = argc == 5 ? static_cast<unsigned>(std::stoul(argv[4])) : 100u;
        return runParent(argv[0], argv[1], argv[2], argv[3], iterations);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
