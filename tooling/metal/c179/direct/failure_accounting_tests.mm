/* SPDX-License-Identifier: MIT */
// Comprehensive host test for Direct failure accounting and hybrid compute
// hard errors (no real GPU / IOKit device required; PIANO_TEST_NO_REAL_DEVICE=1).
//
// Compiled in two modes from this single test file:
//   1. Default (hybrid mode): exercises DirectSession.inc + DirectCompute.inc +
//      DirectFailureAccounting.cpp + hybrid NBCommandBuffer / NBComputeEncoder /
//      NBDevice fallback harness, verifying every former Vulkan fallback fails
//      the command buffer with MTLCommandBufferErrorDomain + reason, 0 Vulkan
//      dispatches, exact-once counting, first-occurrence FAULT log once,
//      10 s summary rate limit, PIANO_METAL_DIRECT_STATS stderr line, and
//      multi-threaded TSan-clean counter updates.
//   2. -DPIANO_TEST_PURE_DIRECT: includes DirectMetal.mm directly over a mock
//      transport/DirectRenderEngine to exercise every pure Direct device path
//      (open failure, heap/buffer/texture/AS creation refusals, selector
//      fall-through, variant/library failure, command-buffer failure, present
//      failure, and the NAMDirectDevice PIANO_METAL_DIRECT_STATS stderr line).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "DirectFailureAccounting.hpp"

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
#include <os/log.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

extern char **environ;

namespace {

using piano::direct::FailureLogEvent;
using piano::direct::FailureReason;
using piano::direct::failure_count;
using piano::direct::failure_reason_name;
using piano::direct::format_failure_stats;
using piano::direct::kFailureReasonCount;
using piano::direct::kFailureSummaryIntervalNs;
using piano::direct::maybe_log_failure_summary;
using piano::direct::record_failure;
using piano::direct::reset_failure_accounting_for_tests;
using piano::direct::set_failure_test_hooks;
using piano::direct::total_failure_count;

void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void requireContains(std::string_view haystack, std::string_view needle, const char *context)
{
    if (haystack.find(needle) == std::string_view::npos) {
        throw std::runtime_error(std::string(context) + ": expected \"" + std::string(needle) +
                                 "\" in \"" + std::string(haystack) + "\"");
    }
}

struct CapturedLog {
    bool is_fault = false;
    bool is_summary = false;
    FailureReason reason = FailureReason::count;
    uint64_t count = 0;
    std::string message;
};

struct LogCapture {
    std::mutex mutex;
    std::atomic<uint64_t> fake_now_ns{100'000'000'000ULL};
    std::vector<CapturedLog> events;

    void clear(uint64_t start_ns = 100'000'000'000ULL)
    {
        std::lock_guard lock(mutex);
        events.clear();
        fake_now_ns.store(start_ns, std::memory_order_release);
    }

    size_t faultCount(FailureReason r)
    {
        std::lock_guard lock(mutex);
        size_t n = 0;
        for (const auto &e : events)
            if (e.is_fault && !e.is_summary && e.reason == r)
                ++n;
        return n;
    }

    size_t summaryCount()
    {
        std::lock_guard lock(mutex);
        size_t n = 0;
        for (const auto &e : events)
            if (e.is_summary)
                ++n;
        return n;
    }

    std::string firstFaultMessage(FailureReason r)
    {
        std::lock_guard lock(mutex);
        for (const auto &e : events)
            if (e.is_fault && !e.is_summary && e.reason == r)
                return e.message;
        return {};
    }

    std::string lastSummaryMessage()
    {
        std::lock_guard lock(mutex);
        for (auto it = events.rbegin(); it != events.rend(); ++it)
            if (it->is_summary)
                return it->message;
        return {};
    }
};

[[clang::no_destroy]] LogCapture gLogCapture;

uint64_t testClockNowNs() noexcept
{
    return gLogCapture.fake_now_ns.load(std::memory_order_acquire);
}

void testLogSink(const FailureLogEvent &event) noexcept
{
    std::lock_guard lock(gLogCapture.mutex);
    gLogCapture.events.push_back(CapturedLog{
        event.is_fault,
        event.is_summary,
        event.reason,
        event.count,
        event.message ? event.message : "",
    });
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

void testDistinctFailureKeys()
{
    constexpr auto reason = FailureReason::creation_texture_refused;
    reset_failure_accounting_for_tests();
    gLogCapture.clear();
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    for (unsigned i = 1; i <= 10001; ++i) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "op=newTextureIOSurface fourcc=%s surface=%u bpr=64 alloc=64 plane=0 detail=short by %u at 0x%x",
                      i == 1 ? "BGRA" : "RGhA", i, i, i);
        record_failure(reason, detail);
    }
    record_failure(reason, "op=newTextureIOSurface fourcc=BGRA plane=1 detail=missing plane 1");
    record_failure(reason, "op=buffer_newTexture detail=short by 5 at 0xff");
    require(gLogCapture.events.size() == 7, "detail numbers or descriptor fields split a key");
    const uint64_t milestones[] = {1, 10, 100, 1000, 10000, 1, 1};
    for (size_t i = 0; i < std::size(milestones); ++i)
        require(gLogCapture.events[i].count == milestones[i], "wrong per-key milestone");
    require(gLogCapture.faultCount(reason) == 1, "only the first reason may log a fault");
    requireContains(gLogCapture.events.front().message, "fourcc=BGRA surface=1 bpr=64 alloc=64 plane=0",
                    "first log preserves descriptor and IOSurface details");
    requireContains(gLogCapture.events[1].message, "surface=10", "milestone preserves current detail");
    char census[2048];
    piano::direct::format_iosurface_refusal_stats(census, sizeof(census));
    requireContains(census, "BGRA=2 RGhA=10000", "exact fourcc counts across keys and milestones");

    reset_failure_accounting_for_tests();
    gLogCapture.clear();
    for (size_t i = 0; i < piano::direct::kFailureKeyLimit + 5; ++i) {
        char detail[128];
        std::snprintf(detail, sizeof(detail), "site=placement_%zu detail=invalid range 32", i);
        record_failure(reason, detail);
    }
    for (unsigned i = 0; i < 9; ++i)
        record_failure(reason, "site=placement_0 detail=invalid range 64");
    require(gLogCapture.events.size() == piano::direct::kFailureKeyLimit + 1, "distinct key cap was not enforced");
    require(gLogCapture.events.back().count == 10, "old key stopped counting at capacity");
    require(failure_count(reason) == piano::direct::kFailureKeyLimit + 14, "overflow events lost from totals");
    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS refusal keys, milestones, capacity and IOSurface census\n";
}

} // namespace

#if defined(PIANO_TEST_FAILURE_KEYS_ONLY)
int main()
{
    try {
        testDistinctFailureKeys();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
}
#elif !defined(PIANO_TEST_PURE_DIRECT)

// ============================================================================
// Mode 1: Hybrid compute path + core accounting + rate-limit + TSan stress
// ============================================================================

#include "NativeAdrenoABI.h"
#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "transport.hpp"

struct NmbEncoder;
struct NmbBuffer;
struct NmbTexture;

#include "DirectSession.inc"

using namespace piano::a830;

struct NmbBuffer {
    Buffer buffer;
    bool directBindable = true;
};
struct NmbTexture {
    Buffer buffer;
    NativeAdrenoDirectImage image{};
    bool hasDirectImage = true;
};
struct NmbTextureDescriptor {
    uint64_t type = 2; // MTLTextureType2D
    uint64_t format = MTLPixelFormatRGBA8Unorm;
    uint64_t width = 16;
    uint64_t height = 16;
    uint64_t usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    uint64_t options = MTLResourceStorageModeShared;
};
struct NmbSamplerDescriptor {
    uint64_t s_address = MTLSamplerAddressModeClampToEdge;
    uint64_t t_address = MTLSamplerAddressModeClampToEdge;
    uint64_t max_anisotropy = 1;
    uint64_t min_filter = 0;
    uint64_t mag_filter = 0;
    uint64_t normalized = 1;
    float lod_min = 0.0f;
    float lod_max = 0.0f;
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
@property(nonatomic) MTLResourceOptions options;
- (NmbBuffer *)handle;
- (NSUInteger)length;
- (MTLStorageMode)storageMode;
@end
@implementation NBBuffer
- (NmbBuffer *)handle { return &resource; }
- (NSUInteger)length { return resource.buffer ? resource.buffer.size() : 256; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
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
@property(nonatomic, strong) NSData *rawAir;
@end
@implementation NBLibrary
@end

@interface NBFunction : NSObject
@property(nonatomic, strong) NBLibrary *library;
@property(nonatomic, copy) NSString *name, *bitcodeName;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic) std::vector<DirectConstant> directConstants;
@end
@implementation NBFunction
@end

@interface NBComputePipeline : NSObject
@property(nonatomic) std::shared_ptr<DirectPipeline> directSource;
@property(nonatomic) BOOL hasDirectFailure;
@property(nonatomic) uint32_t directFailureReason;
@property(nonatomic, copy) NSString *directFailureDetail;
@property(nonatomic) NSUInteger directMaxThreads;
@property(nonatomic) void *handle;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
@end
@implementation NBComputePipeline
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _directMaxThreads ? _directMaxThreads : 1024; }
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
    int enqueue_return = 1;
    unsigned vulkanDispatches = 0;

    void finish()
    {
        for (const auto &step : steps)
            require(step(), "ordered direct step failed");
        steps.clear();
    }
};

extern "C" int nmb_compute_direct(NmbEncoder *encoder, uintptr_t context,
                                  bool (*run)(uintptr_t), void (*release)(uintptr_t))
{
    auto lease = std::shared_ptr<NmbEncoder::Lease>(new NmbEncoder::Lease{context, run, release});
    if (encoder->enqueue_return != 1)
        return encoder->enqueue_return;
    encoder->steps.emplace_back([lease] { return lease->run(lease->context); });
    ++encoder->native_steps;
    return 1;
}

extern "C" size_t nmb_function_constant_size(uint64_t) { return 4; }
extern "C" uint64_t nmb_buffer_direct_address(const NmbBuffer *buffer)
{
    return (buffer && buffer->directBindable && buffer->buffer) ? buffer->buffer.gpu_address() : 0;
}
extern "C" uint64_t nmb_texture_direct_image(const NmbTexture *texture)
{
    return (texture && texture->hasDirectImage) ? reinterpret_cast<uint64_t>(texture) : 0;
}
static NSData *functionBitcode(NBFunction *) { return nil; }

#define PIANO_FRONTEND_HAS_DIRECT_FAILURE_FIELDS 1
#include "DirectCompute.inc"

// Compile production methods over synchronous bridge stubs. A regression to
// the old route calls one of these functions, even with a valid legacy handle.
static bool nmb_compute_dispatch(NmbEncoder *enc, const uint64_t *, const uint64_t *, bool)
{
    ++enc->vulkanDispatches;
    return true;
}
static bool nmb_compute_dispatch_indirect(NmbEncoder *enc, NmbBuffer *, size_t, const uint64_t *)
{
    ++enc->vulkanDispatches;
    return true;
}

static int nmb_command_buffer_status(void *) { return MTLCommandBufferStatusCompleted; }
static void nmb_command_buffer_error(void *, char *, size_t) { std::abort(); }
static uint64_t nmb_command_buffer_metal_error_code(void *) { std::abort(); }
static bool nativeBridgeHasMetalFallback(Class, SEL) { return true; }
static void (*gMissing)(const char *, const char *);
static bool logToStderr() { return false; }
static void noteProblem(NSString *) {}
#include "TestMissing.inc"

@interface NBEncoderInfo : NSObject
@property(nonatomic) MTLCommandEncoderErrorState errorState;
@end
@interface HybridCommandBuffer : NSObject {
@public
    NmbEncoder _nmb;
    void *_handle;
    NSArray *_encoderInfo;
    struct { unsigned dispatches; } encodedWork;
}
@property(atomic, copy) NSString *encodeFailure;
@property(atomic) BOOL committed, submitted, failedLocally, queueSlot, schedulingDelivered;
@property(nonatomic, strong) NSMutableSet *resourceOwners;
- (void)refuse:(NSString *)what;
- (void)commit;
- (MTLCommandBufferStatus)status;
- (NSError *)error;
@end

@implementation HybridCommandBuffer
- (void)commit
{
    self.committed = YES;
    if (self.encodeFailure)
        self.failedLocally = YES;
    else
        _nmb.finish();
    self.submitted = YES;
}
#define NBLOG(...) ((void)0)
#include "TestCommandBuffer.inc"
#undef NBLOG
@end

static unsigned gDispatches;
static bool dumpMaybe(HybridCommandBuffer *) { return false; }

@interface NBIndirectCommandBuffer : NSObject
@end
@implementation NBIndirectCommandBuffer
@end

// The installed NBEncoder implements ICB execution using the bridge. Trap
// inherited calls if either compute override disappears.
@interface HybridBridgeEncoder : NSObject
@property(nonatomic, strong) HybridCommandBuffer *commandBuffer;
@end
@implementation HybridBridgeEncoder
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range
{
    (void)icb;
    if (range.length)
        ++self.commandBuffer->_nmb.vulkanDispatches;
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb
               indirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset
{
    (void)icb; (void)buffer; (void)offset;
    ++self.commandBuffer->_nmb.vulkanDispatches;
}
@end

@interface HybridComputeEncoder : HybridBridgeEncoder {
    std::unique_ptr<DirectEncoder> _directWork;
}
- (DirectEncoder *)nativeCompute;
- (NmbEncoder *)handle;
@end

@implementation HybridComputeEncoder
- (instancetype)initWithCommandBuffer:(HybridCommandBuffer *)cb
{
    if ((self = [super init])) {
        self.commandBuffer = cb;
        cb.resourceOwners = [NSMutableSet set];
    }
    return self;
}
- (NmbEncoder *)handle { return &self.commandBuffer->_nmb; }
- (void)dumpDraw:(NSString *)line { (void)line; }
- (void)check:(bool)ok what:(const char *)what { require(ok, what); }
#define ENCODE(...) do { __VA_ARGS__; } while (0)
#include "TestComputeEncoder.inc"
#undef ENCODE
@end

namespace {

struct HybridMockHarness {
    detail::MockLedger ledger{};
    std::shared_ptr<detail::Transport> io;
    std::unique_ptr<Engine> legacy;
    std::atomic<unsigned> factory_calls{0};
    std::atomic<unsigned> dispatches_completed{0};
    bool fail_create = false;
    bool rt_fuse = true;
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

    static bool mockImageLookup(uint64_t raw, NativeAdrenoDirectImage *out)
    {
        if (!raw)
            return false;
        const auto *tex = reinterpret_cast<const NmbTexture *>(raw);
        if (!tex->hasDirectImage)
            return false;
        *out = tex->image;
        return true;
    }

    void reset(bool failCreate = false, bool rtFuse = false)
    {
        releaseDirectSession();
        legacy.reset();
        io.reset();
        ledger = {};
        factory_calls = 0;
        dispatches_completed = 0;
        fail_create = failCreate;
        rt_fuse = rtFuse;

        io = detail::make_mock({
            .raytracing = rt_fuse,
            .context = this,
            .complete = +[](void *ctx, const detail::MockDispatch &) {
                ++static_cast<HybridMockHarness *>(ctx)->dispatches_completed;
            },
            .window_bytes = va_size,
            .ledger = &ledger,
        });
        uint64_t base = 0, bytes = 0;
        require(native_adreno_direct_partition(va_start, va_size, 16384, &base, &bytes), "partition");
        setenv("PIANO_DIRECT_SHADER_CACHE", "0", 1);
        legacy = std::make_unique<Engine>(wrapTransport(io), IovaWindow{va_start, base - va_start});
    }

    void attachMockSession(bool computeEnabled = true, bool rtRequested = false)
    {
        uint64_t base = 0, bytes = 0;
        require(native_adreno_direct_partition(va_start, va_size, 16384, &base, &bytes), "partition");
        std::lock_guard lock(gDirectState.mutex);
        gDirectState.compute.store(computeEnabled, std::memory_order_release);
        gDirectState.rt_requested.store(rtRequested, std::memory_order_release);
        gDirectState.session = {0x2000, 0x1000, 0x4147, va_start, va_size, base, bytes,
                                NativeAdrenoDeviceClientIova | (rt_fuse ? NativeAdrenoDeviceRaytracing : 0u)};
        gDirectState.image.store(&mockImageLookup, std::memory_order_release);
        gDirectState.attempted = false;
        gDirectState.session_error[0] = '\0';
        gDirectState.engine.store(nullptr, std::memory_order_release);
        gDirectState.raytracing.store(rtRequested && rt_fuse, std::memory_order_release);
        gDirectState.available.store(computeEnabled || rtRequested, std::memory_order_release);
    }

    NBBuffer *makeBuffer(size_t length, MTLResourceOptions options = MTLResourceStorageModeShared,
                         bool bindable = true)
    {
        auto *buf = [NBBuffer new];
        buf.options = options;
        buf->resource.buffer = legacy->allocate(length);
        buf->resource.directBindable = bindable;
        return buf;
    }

    NBTexture *makeTexture(MTLPixelFormat format, uint64_t type = MTLTextureType2D,
                           uint64_t usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
                           MTLResourceOptions options = MTLResourceStorageModeShared,
                           bool hasImage = true, uint32_t pvrtc = 0)
    {
        auto *tex = [NBTexture new];
        tex.descriptor = {type, static_cast<uint64_t>(format), 16, 16, usage, static_cast<uint64_t>(options)};
        tex.pvrtc = pvrtc;
        tex->resource.hasDirectImage = hasImage;
        if (hasImage) {
            tex->resource.buffer = legacy->allocate(4096);
            auto &img = tex->resource.image;
            img.address = tex->resource.buffer.gpu_address();
            img.bytes = tex->resource.buffer.size();
            img.width = 16;
            img.height = 16;
            img.row_bytes = 64;
            img.metal_format = static_cast<uint32_t>(format);
            img.writable = true;
        }
        return tex;
    }
};

[[clang::no_destroy]] HybridMockHarness gHybrid;

std::unique_ptr<NBDirectComputeEngine> hybridMockFactory(const NativeAdrenoDirectSession &session)
{
    ++gHybrid.factory_calls;
    if (gHybrid.fail_create)
        throw std::runtime_error("simulated lazy engine open failure");
    return NBDirectComputeEngine::create_if_enabled(
        HybridMockHarness::wrapTransport(gHybrid.io), {session.direct_base, session.direct_bytes});
}

NBComputePipeline *makeHybridPipeline(NSData *air, NSString *entry)
{
    auto *fn = [NBFunction new];
    fn.library = [NBLibrary new];
    fn.library.rawAir = air;
    fn.functionType = MTLFunctionTypeKernel;
    fn.name = entry;

    DirectPipelineFailure failure{};
    auto native = directPipeline(fn, &failure);
    auto *pipe = [NBComputePipeline new];
    pipe.handle = reinterpret_cast<void *>(0x1); // Stand-in Vulkan handle (was silent fallback!).
    pipe.directSource = std::move(native);
    if (!pipe.directSource && failure.failed) {
        pipe.hasDirectFailure = YES;
        pipe.directFailureReason = static_cast<uint32_t>(failure.reason);
        pipe.directFailureDetail = [NSString stringWithUTF8String:failure.detail];
    }
    return pipe;
}

void assertHybridHardError(HybridCommandBuffer *cb, FailureReason expectedReason,
                           std::string_view expectedDetailSubstr, const char *label)
{
    [cb commit];
    require(cb->_nmb.vulkanDispatches == 0, (std::string(label) + ": fell back to Vulkan!").c_str());
    require(cb.status == MTLCommandBufferStatusError,
            (std::string(label) + ": command buffer did not fail").c_str());
    NSError *err = cb.error;
    require(err != nil, (std::string(label) + ": missing NSError").c_str());
    require([err.domain isEqualToString:MTLCommandBufferErrorDomain],
            (std::string(label) + ": wrong NSError domain").c_str());
    const std::string desc = err.localizedDescription ? err.localizedDescription.UTF8String : "";
    requireContains(desc, failure_reason_name(expectedReason), label);
    if (!expectedDetailSubstr.empty())
        requireContains(desc, expectedDetailSubstr, label);
}

void testHybridFallbacksBecomeHardErrors(NSData *vectorAddAir, NSData *texturesAir, NSData *rtAir)
{
    unsetenv("PIANO_METAL_DIRECT");
    unsetenv("PIANO_METAL_DIRECT_COMPUTE");
    unsetenv("PIANO_METAL_DIRECT_RT");

    reset_failure_accounting_for_tests();
    gLogCapture.clear(100'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    gDirectState.factory = hybridMockFactory;
    gHybrid.reset(false, false);
    gHybrid.attachMockSession(true, false);

    NBBuffer *bufA = gHybrid.makeBuffer(256, MTLResourceStorageModeShared, true);
    NBBuffer *bufB = gHybrid.makeBuffer(256, MTLResourceStorageModeShared, true);
    NBBuffer *bufC = gHybrid.makeBuffer(256, MTLResourceStorageModeShared, true);
    NBComputePipeline *goodPipe = makeHybridPipeline(vectorAddAir, @"vector_add");
    require(goodPipe.directSource != nullptr, "goodPipe missing directSource");

    // Sanity check: happy dispatch routes to Direct with 0 failures and 0 Vulkan dispatches.
    {
        auto *cb = [HybridCommandBuffer new];
        auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
        auto *w = [enc nativeCompute];
        w->pipeline = goodPipe;
        w->buffers[0].buffer = bufA;
        w->buffers[1].buffer = bufB;
        w->buffers[2].buffer = bufC;
        [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
        [cb commit];
        require(cb.status == MTLCommandBufferStatusCompleted && cb->_nmb.vulkanDispatches == 0,
                "happy Direct dispatch failed");
        require(gHybrid.dispatches_completed == 1, "happy dispatch did not execute");
        require(total_failure_count() == 0, "happy dispatch recorded failures");
    }

    // 1. dispatch_no_air_source (archive-only / nil rawAir + nil entry)
    {
        NBComputePipeline *archiveOnly = makeHybridPipeline(nil, @"archive_kernel");
        require(archiveOnly.directSource == nullptr && archiveOnly.hasDirectFailure,
                "archive-only directPipeline did not record failure metadata");
        for (int attempt = 1; attempt <= 2; ++attempt) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            [enc nativeCompute]->pipeline = archiveOnly;
            [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_no_air_source, "archive_only_or_no_air",
                                  "archive-only dispatch");
            require(failure_count(FailureReason::dispatch_no_air_source) == uint64_t(attempt),
                    "dispatch_no_air_source count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_no_air_source) == 1,
                    "dispatch_no_air_source FAULT logged more than once");
        }
    }

    // An ICB bypasses dispatchNative: entirely. Its two execution methods
    // must reject bridge-only kernels on the compute command buffer.
    {
        auto icb = (id<MTLIndirectCommandBuffer>)[NBIndirectCommandBuffer new];
        for (bool indirectRange : {false, true}) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 0)];
            require(!cb.encodeFailure, "empty ICB range failed");
            if (indirectRange)
                [enc executeCommandsInBuffer:icb indirectBuffer:(id<MTLBuffer>)bufA indirectBufferOffset:0];
            else
                [enc executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
            assertHybridHardError(cb, FailureReason::dispatch_no_air_source, "indirect_command_buffers",
                                  "compute ICB");
        }
        require(failure_count(FailureReason::dispatch_no_air_source) == 4, "ICB refusal count");
        require(gLogCapture.faultCount(FailureReason::dispatch_no_air_source) == 1, "ICB repeated FAULT");
    }

    // 2. dispatch_size_limit (zero group axis, > UINT32_MAX grid, > maxTotalThreads)
    {
        auto runSizeCase = [&](MTLSize grid, MTLSize group,
                               uint64_t expectedCount, const char *detailSubstr) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = goodPipe;
            w->buffers[0].buffer = bufA;
            w->buffers[1].buffer = bufB;
            w->buffers[2].buffer = bufC;
            [enc dispatch:grid group:group threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_size_limit, detailSubstr, "size limit");
            require(failure_count(FailureReason::dispatch_size_limit) == expectedCount,
                    "dispatch_size_limit count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_size_limit) == 1,
                    "dispatch_size_limit FAULT logged more than once");
        };
        runSizeCase({1, 1, 1}, {0, 1, 1}, 1, "axis_zero_or_overflow");
        runSizeCase({uint64_t(UINT32_MAX) + 1, 1, 1}, {64, 1, 1}, 2, "axis_zero_or_overflow");
        runSizeCase({1, 1, 1}, {2048, 1, 1}, 3, "exceeds_max_threads");
    }

    // A 64-byte entry preview can truncate a multi-byte character. A nil
    // NSString passed to refuse: would leave the command buffer successful.
    {
        auto *cb = [HybridCommandBuffer new];
        auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
        NSString *prefix = [@"" stringByPaddingToLength:63 withString:@"a" startingAtIndex:0];
        [enc nativeCompute]->pipeline = makeHybridPipeline(vectorAddAir, [prefix stringByAppendingString:@"é"]);
        [enc dispatch:{1, 1, 1} group:{0, 1, 1} threads:false];
        assertHybridHardError(cb, FailureReason::dispatch_size_limit, "", "truncated UTF-8");
        require(failure_count(FailureReason::dispatch_size_limit) == 4, "truncated diagnostic counted twice");
    }

    // 3. dispatch_variant_failed (corrupt/unsupported AIR + cached second dispatch + RT disabled)
    {
        NSData *corruptAir = [NSData dataWithBytes:"NOT_VALID_AIR_PAYLOAD" length:21];
        NBComputePipeline *badPipe = makeHybridPipeline(corruptAir, @"unsupported_kernel");
        require(badPipe.directSource != nullptr, "badPipe should hold rawAir for variant()");
        for (int attempt = 1; attempt <= 2; ++attempt) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = badPipe;
            w->buffers[0].buffer = bufA;
            [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_variant_failed, "class=",
                                  "corrupt AIR variant");
            require(failure_count(FailureReason::dispatch_variant_failed) == uint64_t(attempt),
                    "dispatch_variant_failed count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_variant_failed) == 1,
                    "dispatch_variant_failed FAULT logged more than once");
        }
        // RT kernel with RT disabled (uses_ray_intersection() == true, directRayTracing() == false).
        {
            NBComputePipeline *rtPipe = makeHybridPipeline(rtAir, @"trace_to_texture");
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            [enc nativeCompute]->pipeline = rtPipe;
            [enc dispatch:{1, 1, 1} group:{8, 8, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_variant_failed, "ray_intersection",
                                  "RT disabled variant");
            require(failure_count(FailureReason::dispatch_variant_failed) == 3,
                    "RT-disabled dispatch_variant_failed count mismatch");
        }
    }

    // 4. dispatch_buffer_unbindable (missing buffer, non-Direct-bindable private buffer, offset >= size)
    {
        NBBuffer *unbindablePrivate = gHybrid.makeBuffer(256, MTLResourceStorageModePrivate, false);
        auto runBufCase = [&](NBBuffer *slot0, size_t off0, uint64_t expectedCount, const char *detailSubstr) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = goodPipe;
            w->buffers[0].buffer = slot0;
            w->buffers[0].offset = off0;
            w->buffers[1].buffer = bufB;
            w->buffers[2].buffer = bufC;
            [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_buffer_unbindable, detailSubstr, "buffer unbindable");
            require(failure_count(FailureReason::dispatch_buffer_unbindable) == expectedCount,
                    "dispatch_buffer_unbindable count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_buffer_unbindable) == 1,
                    "dispatch_buffer_unbindable FAULT logged more than once");
        };
        runBufCase(nil, 0, 1, "missing_buffer");
        runBufCase(unbindablePrivate, 0, 2, "storage=private");
        runBufCase(bufA, 256, 3, "offset_out_of_range");
    }

    // 5. dispatch_texture_unbindable (missing, PVRTC, unsupported pixel format, no Direct image)
    {
        NBComputePipeline *texPipe = makeHybridPipeline(texturesAir, @"phase2_gaussian_sample");
        require(texPipe.directSource != nullptr, "texPipe missing directSource");
        NBSampler *goodSampler = [NBSampler new];
        goodSampler.descriptor = NmbSamplerDescriptor{};
        NBTexture *goodTex = gHybrid.makeTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D,
                                                 MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
                                                 MTLResourceStorageModeShared, true, 0);
        NBTexture *pvrtcTex = gHybrid.makeTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D,
                                                  MTLTextureUsageShaderRead, MTLResourceStorageModePrivate,
                                                  true, 1);
        NBTexture *depth3dTex = gHybrid.makeTexture(MTLPixelFormatDepth32Float, MTLTextureType3D,
                                                    MTLTextureUsageShaderRead, MTLResourceStorageModePrivate,
                                                    true, 0);
        NBTexture *noImageTex = gHybrid.makeTexture(MTLPixelFormatRGBA8Unorm, MTLTextureType2D,
                                                    MTLTextureUsageShaderRead, MTLResourceStorageModePrivate,
                                                    false, 0);

        auto runTexCase = [&](NBTexture *slot0, uint64_t expectedCount, const char *detailSubstr) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = texPipe;
            w->buffers[0].buffer = bufA;
            w->textures[2] = slot0;
            w->textures[7] = goodTex;
            w->samplers[3] = goodSampler;
            [enc dispatch:{1, 1, 1} group:{8, 4, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_texture_unbindable, detailSubstr, "texture unbindable");
            require(failure_count(FailureReason::dispatch_texture_unbindable) == expectedCount,
                    "dispatch_texture_unbindable count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_texture_unbindable) == 1,
                    "dispatch_texture_unbindable FAULT logged more than once");
        };
        runTexCase(nil, 1, "missing_texture");
        runTexCase(pvrtcTex, 2, "cause=pvrtc");
        runTexCase(depth3dTex, 3, "type=3d");
        runTexCase(noImageTex, 4, "cause=no_direct_image");

        // 6. dispatch_sampler_unbindable (missing, bad address mode, max_anisotropy, lod_clamp)
        auto runSamplerCase = [&](NBSampler *samp, uint64_t expectedCount, const char *detailSubstr) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = texPipe;
            w->buffers[0].buffer = bufA;
            w->textures[2] = goodTex;
            w->textures[7] = goodTex;
            w->samplers[3] = samp;
            [enc dispatch:{1, 1, 1} group:{8, 4, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_sampler_unbindable, detailSubstr, "sampler unbindable");
            require(failure_count(FailureReason::dispatch_sampler_unbindable) == expectedCount,
                    "dispatch_sampler_unbindable count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_sampler_unbindable) == 1,
                    "dispatch_sampler_unbindable FAULT logged more than once");
        };
        runSamplerCase(nil, 1, "missing_sampler");
        NBSampler *badAddr = [NBSampler new];
        {
            NmbSamplerDescriptor d{};
            d.s_address = MTLSamplerAddressModeClampToBorderColor;
            badAddr.descriptor = d;
        }
        runSamplerCase(badAddr, 2, "unsupported_address_mode");
        NBSampler *badAniso = [NBSampler new];
        {
            NmbSamplerDescriptor d{};
            d.max_anisotropy = 4;
            badAniso.descriptor = d;
        }
        runSamplerCase(badAniso, 3, "max_anisotropy");
        NBSampler *badLod = [NBSampler new];
        {
            NmbSamplerDescriptor d{};
            d.lod_min = 1.0f;
            badLod.descriptor = d;
        }
        runSamplerCase(badLod, 4, "unsupported_lod_clamp");
    }

    // 7. dispatch_indirect_unbindable (indirect buffer not Direct-bindable, storage=private)
    {
        NBBuffer *unbindableIndirect = gHybrid.makeBuffer(64, MTLResourceStorageModePrivate, false);
        for (int attempt = 1; attempt <= 2; ++attempt) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = goodPipe;
            w->buffers[0].buffer = bufA;
            w->buffers[1].buffer = bufB;
            w->buffers[2].buffer = bufC;
            [enc dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)unbindableIndirect
                                  indirectBufferOffset:16 threadsPerThreadgroup:{64, 1, 1}];
            assertHybridHardError(cb, FailureReason::dispatch_indirect_unbindable, "storage=private",
                                  "indirect unbindable");
            require(failure_count(FailureReason::dispatch_indirect_unbindable) == uint64_t(attempt),
                    "dispatch_indirect_unbindable count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_indirect_unbindable) == 1,
                    "dispatch_indirect_unbindable FAULT logged more than once");
        }
    }

    // 8. dispatch_validate_failed (engine->validate rejects a misaligned indirect offset)
    {
        for (int attempt = 1; attempt <= 2; ++attempt) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = goodPipe;
            w->buffers[0].buffer = bufA;
            w->buffers[1].buffer = bufB;
            w->buffers[2].buffer = bufC;
            [enc dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)bufA
                                  indirectBufferOffset:1 threadsPerThreadgroup:{64, 1, 1}];
            assertHybridHardError(cb, FailureReason::dispatch_validate_failed, "invalid GPU indirect-dispatch buffer",
                                  "validate throw");
            require(failure_count(FailureReason::dispatch_validate_failed) == uint64_t(attempt),
                    "dispatch_validate_failed count mismatch");
            require(gLogCapture.faultCount(FailureReason::dispatch_validate_failed) == 1,
                    "dispatch_validate_failed FAULT logged more than once");
        }
    }

    // 9. The bridge can decline (0) or reject (-1) the enqueue.
    for (int status : {0, -1}) {
        auto *cb = [HybridCommandBuffer new];
        auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
        cb->_nmb.enqueue_return = status;
        auto *w = [enc nativeCompute];
        w->pipeline = goodPipe;
        w->buffers[0].buffer = bufA;
        w->buffers[1].buffer = bufB;
        w->buffers[2].buffer = bufC;
        [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
        assertHybridHardError(cb, FailureReason::command_buffer_failed, "op=enqueue",
                              "enqueue rejection");
        require(failure_count(FailureReason::command_buffer_failed) == uint64_t(1 - status),
                "command_buffer_failed count mismatch");
    }

    // 10. dispatch_engine_missing (lazy create fails -> hard error on 1st & 2nd dispatch + pipeline after failure)
    {
        gHybrid.reset(true, false);
        gHybrid.attachMockSession(true, false);
        NBComputePipeline *pipeBeforeFail = makeHybridPipeline(vectorAddAir, @"vector_add");
        require(pipeBeforeFail.directSource != nullptr, "pipeBeforeFail should have source");
        for (int attempt = 1; attempt <= 2; ++attempt) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            auto *w = [enc nativeCompute];
            w->pipeline = pipeBeforeFail;
            w->buffers[0].buffer = bufA;
            w->buffers[1].buffer = bufB;
            w->buffers[2].buffer = bufC;
            [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
            assertHybridHardError(cb, FailureReason::dispatch_engine_missing, "simulated lazy engine open failure",
                                  "engine missing");
            require(failure_count(FailureReason::dispatch_engine_missing) == uint64_t(attempt),
                    "dispatch_engine_missing count mismatch");
            require(gHybrid.factory_calls == 1, "lazy create retried after failure");
            require(gLogCapture.faultCount(FailureReason::dispatch_engine_missing) == 1,
                    "dispatch_engine_missing FAULT logged more than once");
        }
        // A failed session remains queryable even while another caller holds
        // the lifecycle mutex. Release it before joining on a regression.
        char diagnostic[192]{};
        auto copied = dispatch_semaphore_create(0);
        std::unique_lock held(gDirectState.mutex);
        std::thread reader([&] {
            copyDirectSessionError(diagnostic, sizeof(diagnostic));
            dispatch_semaphore_signal(copied);
        });
        const auto blocked = dispatch_semaphore_wait(copied, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        held.unlock();
        reader.join();
        require(!blocked, "failure accounting waited on the Direct session lock");
        requireContains(diagnostic, "simulated lazy engine open failure", "lock-free session diagnostic");

        // Pipeline created after session failed also carries dispatch_engine_missing to hard error!
        NBComputePipeline *pipeAfterFail = makeHybridPipeline(vectorAddAir, @"vector_add");
        require(pipeAfterFail.directSource == nullptr && pipeAfterFail.hasDirectFailure,
                "pipeAfterFail missing saved engine-missing failure");
        auto *cb = [HybridCommandBuffer new];
        auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
        [enc nativeCompute]->pipeline = pipeAfterFail;
        [enc dispatch:{1, 1, 1} group:{64, 1, 1} threads:false];
        assertHybridHardError(cb, FailureReason::dispatch_engine_missing, "simulated lazy engine open failure",
                              "pipeline after engine failure");
        require(failure_count(FailureReason::dispatch_engine_missing) == 3,
                "dispatch_engine_missing after-fail count mismatch");
    }

    // 11. selector_fallthrough (frontend guardMetalSuperclass / logMissing)
    {
        logMissing([NSObject new], @selector(newCommandQueueWithDescriptor:));
        logMissing([NSObject new], @selector(newCommandQueueWithDescriptor:));
        require(failure_count(FailureReason::selector_fallthrough) == 2, "selector_fallthrough count mismatch");
        require(gLogCapture.faultCount(FailureReason::selector_fallthrough) == 1,
                "selector_fallthrough FAULT logged more than once");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::selector_fallthrough),
                        "selector=newCommandQueueWithDescriptor:", "selector_fallthrough detail");
    }

    // No compute or RT session, including the compositor default. Both
    // entry points must refuse even if the legacy pipeline has a handle.
    {
        const uint64_t totalBefore = total_failure_count();
        gHybrid.reset(false, false);
        gHybrid.attachMockSession(false, false);
        auto *pipe = makeHybridPipeline(vectorAddAir, @"vector_add");
        for (bool indirect : {false, true}) {
            auto *cb = [HybridCommandBuffer new];
            auto *enc = [[HybridComputeEncoder alloc] initWithCommandBuffer:cb];
            if (auto *work = [enc nativeCompute])
                work->pipeline = pipe;
            if (indirect)
                [enc dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)bufA
                                      indirectBufferOffset:0 threadsPerThreadgroup:{64, 1, 1}];
            else
                [enc dispatchThreads:{64, 1, 1} threadsPerThreadgroup:{64, 1, 1}];
            [enc dispatchThreadgroups:{1, 1, 1} threadsPerThreadgroup:{64, 1, 1}];
            assertHybridHardError(cb, FailureReason::dispatch_engine_missing, "engine_unavailable",
                                  "no Direct session");
        }
        require(total_failure_count() == totalBefore + 2, "failed buffers counted more than once");
    }

    // Print sample os_log FAULT lines captured for hybrid reason classes.
    std::cout << "=== Hybrid sample os_log lines ===\n";
    for (FailureReason r : {
             FailureReason::dispatch_no_air_source,
             FailureReason::dispatch_engine_missing,
             FailureReason::dispatch_size_limit,
             FailureReason::dispatch_variant_failed,
             FailureReason::dispatch_buffer_unbindable,
             FailureReason::dispatch_texture_unbindable,
             FailureReason::dispatch_sampler_unbindable,
             FailureReason::dispatch_indirect_unbindable,
             FailureReason::dispatch_validate_failed,
             FailureReason::selector_fallthrough,
             FailureReason::command_buffer_failed,
         }) {
        const std::string line = gLogCapture.firstFaultMessage(r);
        require(!line.empty(), "missing sample FAULT line");
        std::cout << "  [FAULT] " << line << "\n";
    }

    releaseDirectSession();
    gHybrid.legacy.reset();
    gHybrid.io.reset();
    std::cout << "PASS hybrid hard-error & accounting checks (all former fallbacks)\n";
}

void testSummaryRateLimitAndFormat()
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(50'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    // Event 1 at t=50s: first-occurrence FAULT logged, 10s window armed, 0 summaries yet.
    record_failure(FailureReason::dispatch_size_limit, "op=test t=50s");
    require(failure_count(FailureReason::dispatch_size_limit) == 1, "rate-limit count 1");
    require(gLogCapture.faultCount(FailureReason::dispatch_size_limit) == 1, "rate-limit fault 1");
    require(gLogCapture.summaryCount() == 0, "summary fired prematurely at t=50s");

    // Events 2..5 inside [50s, 59.9s]: still 0 summaries (<= 1 per 10 s).
    for (uint64_t dt = 1; dt <= 9; ++dt) {
        gLogCapture.fake_now_ns.store(50'000'000'000ULL + dt * 1'000'000'000ULL, std::memory_order_release);
        record_failure(FailureReason::dispatch_size_limit, "op=test repeat");
    }
    require(failure_count(FailureReason::dispatch_size_limit) == 10, "rate-limit count 10");
    require(gLogCapture.faultCount(FailureReason::dispatch_size_limit) == 1, "fault repeated on same reason");
    require(gLogCapture.summaryCount() == 0, "summary fired before 10 s elapsed");

    // At t=60s (exactly 10 s later): summary emits ONCE with only non-zero counters!
    gLogCapture.fake_now_ns.store(50'000'000'000ULL + kFailureSummaryIntervalNs, std::memory_order_release);
    record_failure(FailureReason::creation_heap_refused, "op=newHeap type=sparse");
    require(gLogCapture.faultCount(FailureReason::creation_heap_refused) == 1, "second reason fault");
    require(gLogCapture.summaryCount() == 1, "summary did not fire at 10 s");
    const std::string s1 = gLogCapture.lastSummaryMessage();
    requireContains(s1, "direct-failure summary total=11", "summary 1 total");
    requireContains(s1, "dispatch_size_limit=10", "summary 1 size_limit");
    requireContains(s1, "creation_heap_refused=1", "summary 1 heap_refused");
    require(s1.find("present_failed=") == std::string::npos, "summary included zero counter");
    std::cout << "  [ERROR] " << s1 << "\n";

    // At t=65s: more events do NOT trigger another summary (< 10 s since t=60s).
    gLogCapture.fake_now_ns.store(65'000'000'000ULL, std::memory_order_release);
    record_failure(FailureReason::creation_heap_refused, "op=newHeap repeat");
    require(gLogCapture.summaryCount() == 1, "summary exceeded 1 per 10 s rate limit");

    // At t=71s (>= 10 s since t=60s) with counts changed (11 -> 12): summary emits once.
    gLogCapture.fake_now_ns.store(71'000'000'000ULL, std::memory_order_release);
    maybe_log_failure_summary();
    require(gLogCapture.summaryCount() == 2, "summary did not fire after counts changed");
    requireContains(gLogCapture.lastSummaryMessage(), "total=12", "summary 2 total");

    // At t=90s (>= 10 s since t=71s) with NO new failures: summary MUST NOT fire!
    gLogCapture.fake_now_ns.store(90'000'000'000ULL, std::memory_order_release);
    maybe_log_failure_summary();
    require(gLogCapture.summaryCount() == 2, "summary fired when counts did not change");

    // Format stats check.
    char statsBuf[1024]{};
    format_failure_stats(statsBuf, sizeof(statsBuf));
    requireContains(statsBuf, "direct_failures=12", "stats total");
    requireContains(statsBuf, "dispatch_size_limit=10", "stats size_limit");
    requireContains(statsBuf, "creation_heap_refused=2", "stats heap_refused");

    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS summary rate limit (<= 1/10s, only when changed) & format_failure_stats\n";
}

void testConcurrentCountersTSan()
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(200'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    constexpr unsigned kThreads = 8;
    constexpr unsigned kPerThreadPerReason = 64;
    std::barrier start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (unsigned t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            start.arrive_and_wait();
            for (unsigned i = 0; i < kPerThreadPerReason; ++i) {
                for (size_t r = 0; r < kFailureReasonCount; ++r) {
                    if (t == 0 && i == 32 && r == 0)
                        gLogCapture.fake_now_ns.fetch_add(kFailureSummaryIntervalNs, std::memory_order_acq_rel);
                    record_failure(static_cast<FailureReason>(r), "op=tsan_stress");
                }
            }
        });
    }
    for (auto &th : threads)
        th.join();

    const uint64_t expectedPerReason = uint64_t(kThreads) * kPerThreadPerReason;
    for (size_t r = 0; r < kFailureReasonCount; ++r) {
        const auto reason = static_cast<FailureReason>(r);
        require(failure_count(reason) == expectedPerReason, "concurrent counter lost increments");
        require(gLogCapture.faultCount(reason) == 1, "concurrent first-occurrence FAULT fired != 1");
    }
    require(total_failure_count() == expectedPerReason * kFailureReasonCount,
            "concurrent total counter mismatch");
    require(gLogCapture.summaryCount() == 1, "concurrent summary must fire once at 10 s");
    for (const auto& event : gLogCapture.events)
        if (event.is_fault)
            require(event.count == 1, "a later occurrence won the first FAULT");

    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS concurrent TSan stress (" << kThreads << " threads x "
              << (kPerThreadPerReason * kFailureReasonCount) << " events = "
              << total_failure_count() << " exact, 1 FAULT per reason)\n";
}

int runHybridStatsChild()
{
    std::optional<DirectOpen> open;
    prepareDirectOpen(open, nullptr);
    record_failure(FailureReason::dispatch_no_air_source, "op=stats_child archive_only");
    record_failure(FailureReason::dispatch_variant_failed, "op=stats_child class=air_address_space");
    record_failure(FailureReason::dispatch_variant_failed, "op=stats_child second");
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
            require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");
            if (argc == 2 && std::strcmp(argv[1], "--stats-child") == 0)
                return runHybridStatsChild();

            require(argc == 4, "usage: failure-accounting-tests VECTOR-ADD-METALLIB TEXTURES-METALLIB INTERSECTOR-METALLIB");
            NSData *vectorAddAir = [NSData dataWithContentsOfFile:@(argv[1])];
            NSData *texturesAir = [NSData dataWithContentsOfFile:@(argv[2])];
            NSData *rtAir = [NSData dataWithContentsOfFile:@(argv[3])];
            require(vectorAddAir && vectorAddAir.length > 0, "missing vector_add.metallib");
            require(texturesAir && texturesAir.length > 0, "missing phase2_textures.metallib");

            require(rtAir && rtAir.length > 0, "missing intersector.metallib");
            testHybridFallbacksBecomeHardErrors(vectorAddAir, texturesAir, rtAir);
            testSummaryRateLimitAndFormat();
            testConcurrentCountersTSan();
            testDistinctFailureKeys();

            // Verify PIANO_METAL_DIRECT_STATS=1 stderr line via spawned child.
            const std::string stderrOut = runChildCaptureStderr(
                {argv[0], "--stats-child"},
                {{"PIANO_METAL_DIRECT_STATS", "1"}, {"PIANO_TEST_NO_REAL_DEVICE", "1"},
                 {"PIANO_METAL_DIRECT_COMPUTE", "0"}, {"PIANO_METAL_DIRECT_RT", "0"}});
            requireContains(stderrOut, "native-metal direct-failures: direct_failures=3", "hybrid STATS total");
            requireContains(stderrOut, "dispatch_no_air_source=1", "hybrid STATS no_air_source");
            requireContains(stderrOut, "dispatch_variant_failed=2", "hybrid STATS variant_failed");
            std::cout << "PASS hybrid PIANO_METAL_DIRECT_STATS=1 stderr line: " << stderrOut;
            return 0;
        } catch (const std::exception &error) {
            std::cerr << "FAIL: " << error.what() << "\n";
            return 1;
        }
    }
}

#else

// ============================================================================
// Mode 2 (-DPIANO_TEST_PURE_DIRECT): Real DirectMetal.mm + *.inc over mock
// ============================================================================

#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "render/DirectMetalBackend.hpp"
#include "render/DirectRenderC.h"
#include "transport.hpp"

namespace piano::a830::render {

class PureRecoveryTransport final : public piano::a830::detail::Transport {
public:
    explicit PureRecoveryTransport(std::shared_ptr<piano::a830::detail::Transport> inner)
        : inner_(std::move(inner)) {}

    IOReturn call(unsigned method, const void* in, size_t in_bytes,
                  void* out, size_t* out_bytes) override
    {
        if (method == NativeAdrenoMethodBoMap && lost.load(std::memory_order_acquire)) {
            if (!revive_on_map.load(std::memory_order_acquire)) {
                ++refusals;
                return kIOReturnNotReady; // 0xE00002D8, the pad2 creation refusal.
            }
            // The production VM gate revives before admitting this same BoMap.
            lost.store(false, std::memory_order_release);
            ++revives;
        }
        return inner_->call(method, in, in_bytes, out, out_bytes);
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        return inner_->map_cpu(token, coherent, address, bytes);
    }
    IOReturn unmap_cpu(unsigned token, uintptr_t address) override
    {
        return inner_->unmap_cpu(token, address);
    }
    void abandon() noexcept override { inner_->abandon(); }

    void lose(bool can_revive)
    {
        revive_on_map.store(can_revive, std::memory_order_release);
        lost.store(true, std::memory_order_release);
    }

    std::atomic<bool> lost{false}, revive_on_map{false};
    std::atomic<unsigned> refusals{0}, revives{0};

private:
    std::shared_ptr<piano::a830::detail::Transport> inner_;
};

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
        transport = std::make_shared<PureRecoveryTransport>(piano::a830::detail::make_mock({
            .raytracing = false,
            .window_bytes = vaSize,
            .ledger = &ledger,
        }));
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

@interface ThrowingDrawable : NSObject <MTLDrawable>
@end
@implementation ThrowingDrawable
- (void)present
{
    @throw [NSException exceptionWithName:@"MockPresentError"
                                   reason:@"simulated drawable present failure"
                                 userInfo:nil];
}
- (void)presentAtTime:(CFTimeInterval)presentationTime { (void)presentationTime; [self present]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { (void)duration; [self present]; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block { (void)block; }
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 0; }
@end

static void testPostRecoveryCreations(id<MTLDevice> device)
{
    auto* io = static_cast<piano::a830::render::PureRecoveryTransport*>(
        gDirectDeviceState->backend->transport.get());
    constexpr NSUInteger noCopyBytes = 53248;
    void* refusedPages = nullptr;
    require(posix_memalign(&refusedPages, 4096, noCopyBytes) == 0, "aligned refused no-copy pages");
    io->lose(false); // Mutation: no VM-gate revive, so the real BoMap NotReady persists.
    id<MTLBuffer> refused = [device newBufferWithBytesNoCopy:refusedPages length:noCopyBytes
        options:MTLResourceStorageModeShared deallocator:nil];
    require(refused == nil, "post-loss creation unexpectedly succeeded without a revive");
    free(refusedPages);
    require(io->refusals == 1 && io->revives == 0, "one real NotReady refusal and no implicit test revive");
    require(failure_count(FailureReason::creation_buffer_refused) == 1,
            "the refused no-copy creation is accounted once");
    const auto refusal = gLogCapture.firstFaultMessage(FailureReason::creation_buffer_refused);
    requireContains(refusal, "op=newBufferNoCopy storage=shared size=53248", "real no-copy context");
    requireContains(refusal, "PianoA830 render BoMap", "BoMap refusal names its holder");
    requireContains(refusal, "-536870184", "real kIOReturnNotReady value");

    io->lose(true); // The first VM access performs the one-shot reset and reopens the gate.
    auto texture = [&](NSUInteger width, NSUInteger height, MTLStorageMode storage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = storage;
        return [device newTextureWithDescriptor:desc];
    };
    NSMutableArray* live = [NSMutableArray array];
    id<MTLTexture> privateTexture = texture(3200, 2136, MTLStorageModePrivate);
    id<MTLTexture> compositeTexture = texture(3200, 2136, MTLStorageModeManaged);
    id<MTLTexture> captureTexture = texture(518, 64, MTLStorageModeManaged);
    require(privateTexture && compositeTexture && captureTexture,
            "full-screen private, composite managed and 518x64 capture textures succeed after revive");
    [live addObject:privateTexture];
    [live addObject:compositeTexture];
    [live addObject:captureTexture];

    void* pages = nullptr;
    require(posix_memalign(&pages, 4096, noCopyBytes) == 0, "aligned post-recovery no-copy pages");
    id<MTLBuffer> noCopy = [device newBufferWithBytesNoCopy:pages length:noCopyBytes
        options:MTLResourceStorageModeShared deallocator:^(void* p, NSUInteger) { free(p); }];
    require(noCopy != nil, "53248-byte shared newBufferNoCopy succeeds after revive");
    [live addObject:noCopy];
    require(io->revives == 1 && io->refusals == 1 && live.count == 4,
            "one VM-gate revive admits every later creation without another refusal");
    std::cout << "PASS post-recovery Metal creations: 3200x2136 private/managed BGRA8, "
                 "518x64 managed BGRA8, 53248-byte shared no-copy; mutation refuses\n";

    // The following legacy checks count their own first failures from zero.
    reset_failure_accounting_for_tests();
    gLogCapture.clear(300'000'000'000ULL);
    record_failure(FailureReason::device_open_failed, "op=open_direct cause=master_disabled");
    record_failure(FailureReason::device_open_failed, "op=open_direct detail=simulated accelerator open failure");
}

static void testPureDirectPaths(NSData *vectorAddAir)
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(300'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    // 1. device_open_failed: probe with IO_OBJECT_NULL is silent (0 failures),
    //    master disabled counts once, backend throw counts once.
    require(native_bridge_metal_open_direct(IO_OBJECT_NULL, 0) == nil, "null probe returned device");
    require(failure_count(FailureReason::device_open_failed) == 0, "null probe counted failure");

    setenv("PIANO_METAL_DIRECT", "0", 1);
    require(native_bridge_metal_open_direct(0x1000, 1) == nil, "master=0 returned device");
    require(failure_count(FailureReason::device_open_failed) == 1, "master=0 not counted once");
    require(gLogCapture.faultCount(FailureReason::device_open_failed) == 1, "device_open_failed FAULT != 1");
    requireContains(gLogCapture.firstFaultMessage(FailureReason::device_open_failed),
                    "master_disabled", "device_open_failed detail");

    unsetenv("PIANO_METAL_DIRECT");
    setenv("NMB_DEVICE_BASE_NSOBJECT", "1", 1);
    PureMockBackend::fail_open.store(true, std::memory_order_release);
    require(native_bridge_metal_open_direct(0x1000, 1) == nil, "failing open returned device");
    require(failure_count(FailureReason::device_open_failed) == 2, "backend open throw not counted once");
    require(gLogCapture.faultCount(FailureReason::device_open_failed) == 1,
            "device_open_failed FAULT logged more than once");

    // Open real NAMDirectDevice over PureMockBackend.
    PureMockBackend::fail_open.store(false, std::memory_order_release);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "failed to open mock NAMDirectDevice");
    testPostRecoveryCreations(device);

    // 2. creation_heap_refused (sparse heap type + zero size)
    {
        auto *desc = [MTLHeapDescriptor new];
        desc.type = MTLHeapTypeSparse;
        desc.storageMode = MTLStorageModePrivate;
        desc.size = 65536;
        require([device newHeapWithDescriptor:desc] == nil, "sparse heap accepted");
        require(failure_count(FailureReason::creation_heap_refused) == 1, "sparse heap not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_heap_refused) == 1, "heap FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::creation_heap_refused),
                        "type=sparse", "heap detail");

        desc.type = MTLHeapTypeAutomatic;
        desc.size = 0;
        require([device newHeapWithDescriptor:desc] == nil, "zero-size heap accepted");
        require(failure_count(FailureReason::creation_heap_refused) == 2, "zero heap not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_heap_refused) == 1, "heap FAULT repeated");
    }

    // Create a valid shared heap for heap suballocation refusal tests.
    id<MTLHeap> sharedHeap = nil;
    {
        auto *desc = [MTLHeapDescriptor new];
        desc.type = MTLHeapTypeAutomatic;
        desc.storageMode = MTLStorageModeShared;
        desc.size = 65536;
        sharedHeap = [device newHeapWithDescriptor:desc];
        require(sharedHeap != nil, "valid shared heap failed");
    }

    // 3. creation_buffer_refused (memoryless, null bytes, null no-copy, heap options mismatch)
    {
        require([device newBufferWithLength:4096 options:MTLResourceStorageModeMemoryless] == nil,
                "memoryless buffer accepted");
        require(failure_count(FailureReason::creation_buffer_refused) == 1, "memoryless buffer not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_buffer_refused) == 1, "buffer FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::creation_buffer_refused),
                        "storage=memoryless", "buffer detail");

        require([device newBufferWithBytes:nullptr length:16 options:MTLResourceStorageModeShared] == nil,
                "null bytes buffer accepted");
        require(failure_count(FailureReason::creation_buffer_refused) == 2, "null bytes not counted once");

        require([device newBufferWithBytesNoCopy:nullptr length:16 options:MTLResourceStorageModeShared deallocator:nil] == nil,
                "null no-copy buffer accepted");
        require(failure_count(FailureReason::creation_buffer_refused) == 3, "null no-copy not counted once");

        require([sharedHeap newBufferWithLength:256 options:MTLResourceStorageModePrivate] == nil,
                "mismatched heap buffer accepted");
        require(failure_count(FailureReason::creation_buffer_refused) == 4, "heap buffer mismatch not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_buffer_refused) == 1, "buffer FAULT repeated");
    }

    // 4. creation_texture_refused (3D texture, unsupported pixel format, buffer linear pitch=0, nil iosurface, heap mismatch)
    {
        auto *d3d = [MTLTextureDescriptor new];
        d3d.textureType = MTLTextureType3D;
        d3d.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3d.width = 4096;
        d3d.height = 8;
        d3d.depth = 4;
        d3d.usage = MTLTextureUsageShaderRead;
        require([device newTextureWithDescriptor:d3d] == nil, "3D texture accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 1, "3D texture not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_texture_refused) == 1, "texture FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::creation_texture_refused),
                        "type=3d", "texture detail");

        auto *badFmt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(160)
                                                                          width:16 height:16 mipmapped:NO];
        require([device newTextureWithDescriptor:badFmt] == nil, "unsupported pixel format accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 2, "bad format not counted once");

        id<MTLBuffer> validBuf = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        require(validBuf != nil, "valid shared buffer failed");
        auto *d2d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                       width:16 height:16 mipmapped:NO];
        require([validBuf newTextureWithDescriptor:d2d offset:0 bytesPerRow:0] == nil,
                "zero-pitch buffer texture accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 3, "zero-pitch not counted once");

        require([device newTextureWithDescriptor:d2d iosurface:nullptr plane:0] == nil,
                "nil iosurface accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 4, "nil iosurface not counted once");

        d2d.storageMode = MTLStorageModePrivate;
        require([sharedHeap newTextureWithDescriptor:d2d] == nil, "mismatched heap texture accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 5, "heap texture mismatch not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_texture_refused) == 1, "texture FAULT repeated");

        // Every nil texture view, remote view, tiled no-copy and non-zero slice IOSurface path
        // must also log a direct-failure line with full descriptor context (no silent nil).
        auto *viewSrcDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                               width:16 height:16 mipmapped:NO];
        viewSrcDesc.storageMode = MTLStorageModeShared;
        viewSrcDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> viewSrc = [device newTextureWithDescriptor:viewSrcDesc];
        require(viewSrc != nil, "valid BGRA8 view source texture failed");

        const size_t evBeforeBadViewFmt = gLogCapture.events.size();
        require([viewSrc newTextureViewWithPixelFormat:MTLPixelFormat(160)] == nil,
                "unsupported view pixel format accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 6,
                "unsupported view pixel format must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeBadViewFmt + 1,
                "unsupported view pixel format must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "op=newTextureView", "view bad format op");
        requireContains(gLogCapture.events.back().message, "format=160", "view bad format code");
        requireContains(gLogCapture.events.back().message, "width=16 height=16 depth=1 layers=1 mips=1 samples=1",
                        "view bad format full descriptor");

        const size_t evBeforeIncompatView = gLogCapture.events.size();
        require([viewSrc newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float] == nil,
                "incompatible view format accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 7,
                "incompatible view format must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeIncompatView + 1,
                "incompatible view format must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "op=newTextureView", "incompat view op");
        requireContains(gLogCapture.events.back().message, "format=115", "incompat view format");
        requireContains(gLogCapture.events.back().message, "parent_format=80", "incompat view parent format");

        const size_t evBeforeBadRange = gLogCapture.events.size();
        require([viewSrc newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                           textureType:MTLTextureType2D
                                                levels:NSMakeRange(3, 1)
                                                slices:NSMakeRange(0, 1)] == nil,
                "out-of-range texture view accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 8,
                "out-of-range view must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeBadRange + 1,
                "out-of-range view must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "levels=3+1", "out-of-range view levels");

        const size_t evBeforeNullViewDesc = gLogCapture.events.size();
        id nullViewDescRes = ((id (*)(id, SEL, id))objc_msgSend)(
            viewSrc, sel_registerName("newTextureViewWithDescriptor:"), nil);
        require(nullViewDescRes == nil, "nil texture view descriptor accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 9,
                "nil view descriptor must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeNullViewDesc + 1,
                "nil view descriptor must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "op=newTextureViewDescriptor", "nil view desc op");
        requireContains(gLogCapture.events.back().message, "desc=null", "nil view desc marker");

        const size_t evBeforeRemote = gLogCapture.events.size();
        id remoteRes = ((id (*)(id, SEL, id))objc_msgSend)(
            viewSrc, sel_registerName("newRemoteTextureViewForDevice:"), device);
        require(remoteRes == nil, "remote texture view accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 10,
                "remote texture view must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeRemote + 1,
                "remote texture view must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "op=newRemoteTextureView", "remote view op");
        requireContains(gLogCapture.events.back().message, "format=80", "remote view descriptor format");

        const size_t evBeforeTiled = gLogCapture.events.size();
        uint8_t dummyBytes[4096]{};
        id tiled1 = ((id (*)(id, SEL, void*, NSUInteger, id, id, NSUInteger, NSUInteger))objc_msgSend)(
            device,
            sel_registerName("newTiledTextureWithBytesNoCopy:length:deallocator:descriptor:offset:bytesPerRow:"),
            dummyBytes, sizeof(dummyBytes), nil, d2d, 0, 64);
        require(tiled1 == nil, "tiled no-copy texture (with deallocator) accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 11,
                "tiled no-copy texture must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeTiled + 1,
                "tiled no-copy texture must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "op=newTiledTextureNoCopy", "tiled no-copy op");
        requireContains(gLogCapture.events.back().message, "format=70", "tiled no-copy descriptor format");
        id tiled2 = ((id (*)(id, SEL, void*, NSUInteger, id, NSUInteger, NSUInteger))objc_msgSend)(
            device,
            sel_registerName("newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:"),
            dummyBytes, sizeof(dummyBytes), d2d, 0, 64);
        require(tiled2 == nil, "tiled no-copy texture accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 12,
                "second tiled no-copy overload must increment creation_texture_refused");

        const size_t evBeforeSlice = gLogCapture.events.size();
        id sliceRes = ((id (*)(id, SEL, id, IOSurfaceRef, NSUInteger, NSUInteger))objc_msgSend)(
            device,
            sel_registerName("newTextureWithDescriptor:iosurface:plane:slice:"),
            d2d, nullptr, 0, 1);
        require(sliceRes == nil, "nonzero slice IOSurface texture accepted");
        require(failure_count(FailureReason::creation_texture_refused) == 13,
                "nonzero slice IOSurface must increment creation_texture_refused");
        require(gLogCapture.events.size() == evBeforeSlice + 1,
                "nonzero slice IOSurface must emit a direct-failure line");
        requireContains(gLogCapture.events.back().message, "slice=1", "nonzero slice field");

        require(gLogCapture.faultCount(FailureReason::creation_texture_refused) == 1, "texture FAULT repeated");
    }

    // 5. creation_accel_struct_refused (RT off -> newAccelerationStructureWithSize & WithDescriptor)
    {
        require([device newAccelerationStructureWithSize:256] == nil, "AS accepted with RT off");
        require(failure_count(FailureReason::creation_accel_struct_refused) == 1, "AS size not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_accel_struct_refused) == 1, "AS FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::creation_accel_struct_refused),
                        "rt_disabled", "AS detail");

        auto *asDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        require([device newAccelerationStructureWithDescriptor:asDesc] == nil, "AS desc accepted with RT off");
        require(failure_count(FailureReason::creation_accel_struct_refused) == 2, "AS desc not counted once");
        require(gLogCapture.faultCount(FailureReason::creation_accel_struct_refused) == 1, "AS FAULT repeated");
    }

    // 6. selector_fallthrough (NAMDirectDevice forwardInvocation + NAMDirectCommandBuffer unsupported:)
    {
        const uint64_t baseFallthrough = failure_count(FailureReason::selector_fallthrough);
        // This factory has a protocol signature and no Direct implementation.
        auto *descriptor = [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(8, 8, 1)];
        require(![device newRasterizationRateMapWithDescriptor:descriptor], "missing device factory did not return nil");
        require(failure_count(FailureReason::selector_fallthrough) == baseFallthrough + 1, "device forwardInvocation not counted once");
        NAMDirectObject *object = [NAMDirectObject new];
        NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:
            [NSMethodSignature signatureWithObjCTypes:"Q@:"]];
        invocation.target = object;
        invocation.selector = @selector(maxBufferLength);
        [object forwardInvocation:invocation];
        NSUInteger result = 1;
        [invocation getReturnValue:&result];
        require(result == 0, "selector fall-through did not zero the return value");
        require(failure_count(FailureReason::selector_fallthrough) == baseFallthrough + 2, "object forwarding not counted once");
        require(gLogCapture.faultCount(FailureReason::selector_fallthrough) == 0,
                "forwardInvocation duplicated the missing-selector FAULT");

        // Command buffer unsupported: counts ONCE as selector_fallthrough and NOT as command_buffer_failed!
        id<MTLCommandQueue> q = [device newCommandQueue];
        auto *cb = (NAMDirectCommandBuffer *)[q commandBuffer];
        [cb unsupported:@selector(encodeSignalEvent:value:)];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                "unsupported non-writing selector failed the command buffer");
        require(failure_count(FailureReason::selector_fallthrough) == baseFallthrough + 3, "CB unsupported not counted as selector_fallthrough");
        require(failure_count(FailureReason::command_buffer_failed) == 0, "CB unsupported double-counted as command_buffer_failed");
    }

    // 7. dispatch_no_air_source (invalid metallib) & dispatch_variant_failed (unsupported pipeline options)
    {
        NSError *err = nil;
        dispatch_data_t bad = dispatch_data_create("BAD!", 4, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        require([device newLibraryWithData:bad error:&err] == nil && err != nil, "bad metallib accepted");
        require(failure_count(FailureReason::dispatch_no_air_source) == 1, "bad metallib not counted once");

        dispatch_data_t goodData = dispatch_data_create(vectorAddAir.bytes, vectorAddAir.length, nullptr,
                                                        DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [device newLibraryWithData:goodData error:&err];
        require(lib != nil, "valid metallib failed");
        id<MTLFunction> fn = [lib newFunctionWithName:@"vector_add"];
        require(fn != nil, "vector_add function missing");
        require([device newComputePipelineStateWithFunction:fn
                                                    options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                 reflection:nil
                                                      error:&err] == nil,
                "unsupported compute pipeline option accepted");
        require(failure_count(FailureReason::dispatch_variant_failed) == 1, "pipeline refusal not counted once");
    }

    // 8. command_buffer_failed (unsupported render pass + repeated fail: on same CB counts ONCE)
    {
        id<MTLCommandQueue> q = [device newCommandQueue];
        auto *cb = (NAMDirectCommandBuffer *)[q commandBuffer];
        auto *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.threadgroupMemoryLength = 64;
        require([cb renderCommandEncoderWithDescriptor:rp] == nil, "unsupported render pass accepted");
        [cb fail:@"second failure on same command buffer must not double count"];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "failed CB did not report error status");
        require(failure_count(FailureReason::command_buffer_failed) == 1, "command_buffer_failed not counted once");
        require(gLogCapture.faultCount(FailureReason::command_buffer_failed) == 1, "CB FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::command_buffer_failed),
                        "threadgroupMemoryLength", "command_buffer_failed must name refused pass feature");
    }

    // 9. present_failed (ThrowingDrawable triggers present catch on presentation queue)
    {
        id<MTLCommandQueue> q = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [cb presentDrawable:[ThrowingDrawable new]];
        [cb commit];
        [cb waitUntilCompleted];
        // Drain DirectDeviceState->presentation queue so the async present block finishes.
        dispatch_sync(gDirectDeviceState->presentation, ^{});
        require(failure_count(FailureReason::present_failed) == 1, "present_failed not counted once");
        require(gLogCapture.faultCount(FailureReason::present_failed) == 1, "present FAULT != 1");
        requireContains(gLogCapture.firstFaultMessage(FailureReason::present_failed),
                        "simulated drawable present failure", "present_failed detail");
    }

    std::cout << "=== Pure Direct sample os_log lines ===\n";
    for (FailureReason r : {
             FailureReason::creation_heap_refused,
             FailureReason::creation_buffer_refused,
             FailureReason::creation_texture_refused,
             FailureReason::creation_accel_struct_refused,
             FailureReason::command_buffer_failed,
             FailureReason::present_failed,
             FailureReason::device_open_failed,
         }) {
        const std::string line = gLogCapture.firstFaultMessage(r);
        require(!line.empty(), "missing pure Direct sample FAULT line");
        std::cout << "  [FAULT] " << line << "\n";
    }

    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS pure Direct device accounting checks (all creation/selector/CB/present/open paths)\n";
}

// Core Image compiles CIKL at run time: -[CIKernelLibrary initWithSource:error:] hands the device its
// __TEXT,__runtimeheader text followed by the converted kernel, and passes
// "-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__" only through the
// MTLCompileOptions.additionalCompilerArguments SPI. The header ends with
//   #ifndef __BUILDING_RUNTIME_COMPILE_HEADER__
//   #include "CIKernelMetalLib.h"
//   #include "CIKernelMetalLibPrivate.h"
//   #endif
// so the caller's define is what carries the compile past that include. Without it
// +[CIKernel kernelsWithString:] returns the empty array it allocated, and a client that reads
// element 0 raises NSRangeException (Photo Booth 13.1 -[PBEffectFishEye init], pad1, 2026-12-19).
static MTLCompileOptions *coreImageCompileOptions(NSString *extra)
{
    auto *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_1;
    SEL extraSelector = sel_registerName("setAdditionalCompilerArguments:");
    require([options respondsToSelector:extraSelector],
            "MTLCompileOptions no longer answers additionalCompilerArguments (SPI renamed?)");
    if (extra)
        ((void (*)(id, SEL, id))objc_msgSend)(options, extraSelector, extra);
    return options;
}

static void testCallerCompileOptions()
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(500'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "compile options: device");
    NSString *runtimeSource = @"#include <metal_stdlib>\n"
                              @"using namespace metal;\n"
                              @"#ifndef __BUILDING_RUNTIME_COMPILE_HEADER__\n"
                              @"#include \"CIKernelMetalLib.h\"\n"
                              @"#include \"CIKernelMetalLibPrivate.h\"\n"
                              @"#endif //__BUILDING_RUNTIME_COMPILE_HEADER__\n"
                              @"kernel void ci_runtime_probe(device uint *out [[buffer(0)]], "
                              @"uint id [[thread_position_in_grid]])\n"
                              @"{ out[id] = 1u; }\n";

    // 0. The forwarder answers a non-empty string, and only from options that carry the SPI.
    SEL setExtra = sel_registerName("setAdditionalCompilerArguments:");
    auto *options = [MTLCompileOptions new];
    require(directCallerCompileArguments(nil) == nil, "nil options answered additional arguments");
    require(directCallerCompileArguments(options) == nil, "unset additional arguments answered");
    require(directCallerCompileArguments((MTLCompileOptions *)[NSObject new]) == nil,
            "an object without the SPI answered additional arguments");
    ((void (*)(id, SEL, id))objc_msgSend)(options, setExtra, @"-DPIANO_DIRECT_EXTRA_PROBE=420");
    require([directCallerCompileArguments(options) isEqualToString:@"-DPIANO_DIRECT_EXTRA_PROBE=420"],
            "additional arguments not answered verbatim");
    ((void (*)(id, SEL, id))objc_msgSend)(options, setExtra, @"");
    require(directCallerCompileArguments(options) == nil, "empty additional arguments answered");

    // 1. Core Image's runtime header: the guarded include compiles with Core Image's own arguments.
    NSError *err = nil;
    const uint64_t refusals = failure_count(FailureReason::dispatch_variant_failed);
    id<MTLLibrary> library = [device newLibraryWithSource:runtimeSource
        options:coreImageCompileOptions(@"-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__")
        error:&err];
    require(library != nil, "Core Image's runtime header did not compile with its additional compiler arguments");
    require([library newFunctionWithName:@"ci_runtime_probe"] != nil, "runtime header library lacks its kernel");

    // 2. Control: the same source without the define is refused at that include, so 1 passed because the
    //    caller's arguments reached the compiler.
    err = nil;
    id<MTLLibrary> refused = [device newLibraryWithSource:runtimeSource
        options:coreImageCompileOptions(nil) error:&err];
    require(refused == nil && err != nil, "the runtime header compiled without __BUILDING_RUNTIME_COMPILE_HEADER__");
    requireContains(err.localizedDescription.UTF8String ?: "", "CIKernelMetalLib.h",
                    "control refusal names the include");
    require(failure_count(FailureReason::dispatch_variant_failed) == refusals + 1,
            "compile refusal not counted once");

    // 3. The arguments are compiler input: a kernel that needs the caller's macro exists only with it.
    NSString *probe = @"#include <metal_stdlib>\nusing namespace metal;\n"
                      "kernel void ci_extra_probe(device uint *out [[buffer(0)]], "
                      "uint id [[thread_position_in_grid]])\n"
                      "{ out[id] = PIANO_DIRECT_EXTRA_PROBE; }\n";
    id<MTLLibrary> defined = [device newLibraryWithSource:probe
        options:coreImageCompileOptions(@"-DPIANO_DIRECT_EXTRA_PROBE=420") error:&err];
    require(defined != nil, "a caller's -D did not reach the compiler");
    require([defined newFunctionWithName:@"ci_extra_probe"] != nil,
            "kernel defined through additional compiler arguments is missing");
    err = nil;
    require([device newLibraryWithSource:probe options:nil error:&err] == nil, "kernel compiled without its macro");

    // 4. Opt-in fidelity check: what a real Core Image process handed its device for a custom CIKL kernel
    //    (captured outside the repository; these are Apple's texts). PIANO_CI_RUNTIME_SOURCE is the run-time
    //    Metal source and PIANO_CI_RUNTIME_KERNEL its kernel; both compile through the options above. With
    //    PIANO_CI_DAG (the render DAG), PIANO_CI_DAG_KERNEL (its entry), PIANO_CI_DAG_FUNCTIONS (its functions,
    //    one name per line, the run-time kernel among the stdlib's) and PIANO_CI_STDLIB (the stitchable stdlib
    //    metallib), the device also links, translates and encodes that DAG, as newLibraryWithStitchedDescriptor:
    //    does for Core Image.
    if (const char *captured = std::getenv("PIANO_CI_RUNTIME_SOURCE")) {
        NSString *source = [NSString stringWithContentsOfFile:@(captured)
                                                     encoding:NSUTF8StringEncoding error:nil];
        const char *kernel = std::getenv("PIANO_CI_RUNTIME_KERNEL");
        require(source.length > 0 && kernel, "PIANO_CI_RUNTIME_SOURCE unreadable or PIANO_CI_RUNTIME_KERNEL unset");
        err = nil;
        id<MTLLibrary> real = [device newLibraryWithSource:source
            options:coreImageCompileOptions(@"-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__")
            error:&err];
        require(real != nil, "captured Core Image run-time source did not compile");
        require([real.functionNames containsObject:@(kernel)],
                "captured Core Image kernel is not in the library's function names");
        require([real newFunctionWithName:@(kernel)] != nil, "captured Core Image kernel is not handed out");
        std::cout << "PASS captured Core Image run-time source: " << real.functionNames.count
                  << " function(s), kernel " << kernel << " present\n";

        if (const char *dagPath = std::getenv("PIANO_CI_DAG")) {
            const char *stdlibPath = std::getenv("PIANO_CI_STDLIB");
            const char *functionsPath = std::getenv("PIANO_CI_DAG_FUNCTIONS");
            const char *entry = std::getenv("PIANO_CI_DAG_KERNEL");
            require(stdlibPath && functionsPath && entry,
                    "PIANO_CI_DAG needs PIANO_CI_DAG_FUNCTIONS, PIANO_CI_DAG_KERNEL and PIANO_CI_STDLIB");
            NSString *dag = [NSString stringWithContentsOfFile:@(dagPath) encoding:NSUTF8StringEncoding error:nil];
            NSString *names = [NSString stringWithContentsOfFile:@(functionsPath)
                                                        encoding:NSUTF8StringEncoding error:nil];
            require(dag.length > 0 && names.length > 0, "PIANO_CI_DAG or PIANO_CI_DAG_FUNCTIONS unreadable");
            err = nil;
            id<MTLLibrary> stdlib = [device newLibraryWithURL:[NSURL fileURLWithPath:@(stdlibPath)] error:&err];
            require(stdlib != nil, "Core Image's stitchable stdlib did not load");
            NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray array];
            for (NSString *line in [names componentsSeparatedByString:@"\n"]) {
                NSString *name = [line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if (!name.length)
                    continue;
                id<MTLFunction> function = [real newFunctionWithName:name] ?: [stdlib newFunctionWithName:name];
                require(function != nil, "a DAG function is in neither the run-time nor the stdlib library");
                [functions addObject:function];
            }
            err = nil;
            // newLibraryWithDAG:functions:error: is SPI; it is what newLibraryWithStitchedDescriptor: ends in.
            SEL dagSelector = sel_registerName("newLibraryWithDAG:functions:error:");
            require([device respondsToSelector:dagSelector], "device lacks newLibraryWithDAG:functions:error:");
            id<MTLLibrary> linked = ((id (*)(id, SEL, NSString *, NSArray *, NSError **))objc_msgSend)(
                device, dagSelector, dag, functions, &err);
            require(linked != nil, "Core Image's render DAG did not link");
            id<MTLFunction> kernelFunction = [linked newFunctionWithName:@(entry)];
            require(kernelFunction != nil, "the linked DAG lacks its entry kernel");
            err = nil;
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:kernelFunction
                                                                                         error:&err];
            require(pipeline != nil, "Core Image's render DAG did not translate");

            // Encode as Core Image does: constant buffer 0, destination texture 0, source texture 1, sampler 0.
            id<MTLCommandQueue> queue = [device newCommandQueue];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            id<MTLBuffer> constants = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
            [encoder setComputePipelineState:pipeline];
            auto *texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                            width:64 height:64 mipmapped:NO];
            texture.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> destination = [device newTextureWithDescriptor:texture];
            texture.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> sourceTexture = [device newTextureWithDescriptor:texture];
            auto *sampler = [MTLSamplerDescriptor new];
            sampler.minFilter = MTLSamplerMinMagFilterLinear;
            sampler.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> samplerState = [device newSamplerStateWithDescriptor:sampler];
            require(constants && destination && sourceTexture && samplerState && encoder,
                    "DAG dispatch resources");
            [encoder setBuffer:constants offset:0 atIndex:0];
            [encoder setTexture:destination atIndex:0];
            [encoder setTexture:sourceTexture atIndex:1];
            [encoder setSamplerState:samplerState atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [encoder endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            require(cb.status == MTLCommandBufferStatusCompleted,
                    "Core Image's render DAG command buffer did not complete on the mock engine");
            std::cout << "PASS captured Core Image render DAG: " << functions.count << " function(s) linked, "
                         << entry << " translated and encoded\n";
        }
    }

    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS caller compile options: Core Image runtime header compiles with its define, is refused "
                 "without it, and a -D from the caller reaches the compiler\n";
}

static void testANGLEWebGL2()
{
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "ANGLE WebGL2: device");

    // ANGLE eb725ace1839's CreateShaderLibrary: WebKit 626.1.12 translates the tour's GLSL ES 3.00
    // vertex and fragment shaders to MSL, then compiles with these options. Keep the compile before the
    // family assertions so the unfixed driver proves this source path independently of its red family gate.
    auto *options = [MTLCompileOptions new];
    options.preserveInvariance = YES;
    const SEL mathModeSel = sel_registerName("setMathMode:");
    const SEL mathFunctionsSel = sel_registerName("setMathFloatingPointFunctions:");
    if ([options respondsToSelector:mathModeSel])
        ((void (*)(id, SEL, NSUInteger))objc_msgSend)(options, mathModeSel, 2); // MTLMathModeFast
    if ([options respondsToSelector:mathFunctionsSel])
        ((void (*)(id, SEL, NSUInteger))objc_msgSend)(options, mathFunctionsSel, 0); // fast functions
    options.preprocessorMacros = @{ @"ANGLE_WEBGL2": @1 };
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "#ifndef ANGLE_WEBGL2\n#error ANGLE options did not reach the compiler\n#endif\n"
        "struct ANGLEVertexInput { float2 uv [[attribute(0)]]; };\n"
        "struct ANGLEVertexOutput {\n"
        "  float4 gl_Position [[position]];\n"
        "  float3 vn [[user(locn0)]];\n"
        "  float3 vp [[user(locn1)]];\n"
        "};\n"
        "vertex ANGLEVertexOutput angle_vertex(ANGLEVertexInput in [[stage_in]],\n"
        "    constant float &uT [[buffer(0)]], constant float4 &uOff [[buffer(1)]]) {\n"
        "  float u = in.uv.x * 6.28318;\n"
        "  float v = in.uv.y * 6.28318;\n"
        "  float r = 0.42 + 0.12 * sin(3.0 * u + uT);\n"
        "  float3 p = float3((1.0 + r * cos(v)) * cos(u), r * sin(v),\n"
        "                    (1.0 + r * cos(v)) * sin(u));\n"
        "  ANGLEVertexOutput out;\n"
        "  out.vp = p + uOff.xyz;\n"
        "  out.vn = normalize(float3(cos(v) * cos(u), sin(v), cos(v) * sin(u)));\n"
        "  out.gl_Position = float4(out.vp * 0.62, 1.0);\n"
        "  return out;\n"
        "}\n"
        "fragment float4 angle_fragment(ANGLEVertexOutput in [[stage_in]],\n"
        "    constant float &uT [[buffer(0)]]) {\n"
        "  float3 L = normalize(float3(0.6, 0.8, 0.5));\n"
        "  float d = max(dot(normalize(in.vn), L), 0.0);\n"
        "  return float4(0.2 + 0.8 * d * float3(0.95, 0.55 + 0.3 * sin(uT + in.vp.y), 0.2), 1.0);\n"
        "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
    require(library != nil, "ANGLE-generated MSL did not compile");
    id<MTLFunction> vertex = [library newFunctionWithName:@"angle_vertex"];
    id<MTLFunction> fragment = [library newFunctionWithName:@"angle_fragment"];
    require(vertex && fragment, "ANGLE MSL library lacks its entry points");
    auto *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = vertex;
    pipeline.fragmentFunction = fragment;
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pipeline.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat2;
    pipeline.vertexDescriptor.attributes[0].offset = 0;
    pipeline.vertexDescriptor.attributes[0].bufferIndex = 0;
    pipeline.vertexDescriptor.layouts[0].stride = 8;
    require([device newRenderPipelineStateWithDescriptor:pipeline error:&error] != nil,
            "ANGLE MSL render pipeline was refused");

    // WebKit GraphicsContextGLCocoa::platformInitializeContext (27.3 0x1ba1ba29c) asks Mac2 before EGL.
    // DisplayMtl::initializeImpl then accepts Apple1 or Mac2; getMaxSupportedESVersion exposes ES 3 only
    // for Apple4 or Mac2. The Direct Apple ladder is intentionally monotonic through the approved Apple7.
    require([device supportsFamily:MTLGPUFamilyMac2], "WebKit platformSupportsMetal rejects the Direct device (Mac2=NO)");
    require([device supportsFamily:MTLGPUFamilyApple1], "ANGLE DisplayMtl requireGpuFamily2 rejects Apple1=NO");
    require([device supportsFamily:MTLGPUFamilyApple4], "ANGLE getMaxSupportedESVersion is limited to ES2 (Apple4=NO)");
    for (NSUInteger family = MTLGPUFamilyApple1; family <= MTLGPUFamilyApple7; ++family)
        require([device supportsFamily:(MTLGPUFamily)family], "Direct Apple family ladder is not monotonic through Apple7");
    require(![device supportsFamily:MTLGPUFamilyApple8] && ![device supportsFamily:MTLGPUFamilyMetal4],
            "unsupported Apple8/Metal4 family advertised");
    std::cout << "PASS ANGLE WebGL2: generated MSL compiled and linked; WebKit/ANGLE family gates passed\n";
}

static void testRenderFailureDiagnostics(NSData *vectorAddAir)
{
    reset_failure_accounting_for_tests();
    gLogCapture.clear(400'000'000'000ULL);
    set_failure_test_hooks(&testClockNowNs, &testLogSink);

    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "render diag: device");
    NSError *err = nil;
    dispatch_data_t goodData = dispatch_data_create(vectorAddAir.bytes, vectorAddAir.length, nullptr,
                                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> computeLib = [device newLibraryWithData:goodData error:&err];
    require(computeLib != nil, "render diag: compute lib");
    id<MTLFunction> computeFn = [computeLib newFunctionWithName:@"vector_add"];
    require(computeFn != nil, "render diag: vector_add");

    // 1. Failed newRenderPipelineStateWithDescriptor must log vs=, fs=, label= and reason.
    {
        auto *desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"diag test pipeline";
        desc.vertexFunction = computeFn;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        const size_t before = gLogCapture.events.size();
        require([device newRenderPipelineStateWithDescriptor:desc error:&err] == nil && err != nil,
                "render diag: non-vertex shader accepted");
        require(gLogCapture.events.size() == before + 1, "render diag: newRenderPipeline did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=newRenderPipeline", "render diag: op");
        requireContains(line, "vs=vector_add", "render diag: vs name");
        requireContains(line, "fs=none", "render diag: fs=none");
        requireContains(line, "label=diag_test_pipeline", "render diag: sanitized label");
        requireContains(line, "non-vertex function type", "render diag: specific reason");
    }
    {
        auto *desc = [MTLRenderPipelineDescriptor new];
        desc.label = @"missing vs";
        desc.fragmentFunction = computeFn;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        const size_t before = gLogCapture.events.size();
        require([device newRenderPipelineStateWithDescriptor:desc error:&err] == nil && err != nil,
                "render diag: missing vertex accepted");
        require(gLogCapture.events.size() == before + 1, "render diag: missing vertex did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=newRenderPipeline", "render diag: missing vs op");
        requireContains(line, "vs=none", "render diag: missing vs=none");
        requireContains(line, "fs=vector_add", "render diag: fs name");
        requireContains(line, "label=missing_vs", "render diag: missing vs label");
        requireContains(line, "missing Direct vertex render shader", "render diag: missing vs reason");
    }

    // Helper: 8x8 BGRA8Unorm texture and render pass descriptor.
    auto makePass = [&]() -> MTLRenderPassDescriptor * {
        auto *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:8
                                                                     height:8
                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        require(tex != nil, "render diag: render target texture");
        auto *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        return rp;
    };
    id<MTLCommandQueue> q = [device newCommandQueue];
    require(q != nil, "render diag: queue");

    // 2. setRenderPipelineState:nil must emit direct-failure naming nil pipeline.
    {
        const size_t before = gLogCapture.events.size();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        require(enc != nil, "render diag: encoder for nil pipeline");
        [enc setRenderPipelineState:nil];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "render diag: nil pipeline CB did not fail");
        require(gLogCapture.events.size() == before + 1, "render diag: nil pipeline did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=setRenderPipelineState", "render diag: nil setRenderPipelineState op");
        requireContains(line, "vs=none", "render diag: nil setRenderPipelineState vs");
        requireContains(line, "fs=none", "render diag: nil setRenderPipelineState fs");
        requireContains(line, "nil Direct render pipeline", "render diag: nil pipeline reason");
    }

    // 3. drawPrimitives without a bound pipeline must never silently drop.
    {
        const size_t before = gLogCapture.events.size();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        require(enc != nil, "render diag: encoder for unbound drawPrimitives");
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "render diag: unbound drawPrimitives CB did not fail");
        require(gLogCapture.events.size() == before + 1, "render diag: unbound drawPrimitives did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=drawPrimitives", "render diag: unbound drawPrimitives op");
        requireContains(line, "vs=none", "render diag: unbound drawPrimitives vs");
        requireContains(line, "fs=none", "render diag: unbound drawPrimitives fs");
        requireContains(line, "without a bound pipeline", "render diag: unbound drawPrimitives reason");
    }

    // 4. drawIndexedPrimitives without a bound pipeline must never silently drop.
    {
        const uint16_t idx[3] = {0, 1, 2};
        id<MTLBuffer> ib = [device newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        require(ib != nil, "render diag: index buffer");
        const size_t before = gLogCapture.events.size();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        require(enc != nil, "render diag: encoder for unbound drawIndexedPrimitives");
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:3
                         indexType:MTLIndexTypeUInt16
                       indexBuffer:ib
                 indexBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "render diag: unbound drawIndexed CB did not fail");
        require(gLogCapture.events.size() == before + 1, "render diag: unbound drawIndexed did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=drawIndexedPrimitives", "render diag: unbound drawIndexed op");
        requireContains(line, "vs=none", "render diag: unbound drawIndexed vs");
        requireContains(line, "fs=none", "render diag: unbound drawIndexed fs");
        requireContains(line, "without a bound pipeline", "render diag: unbound drawIndexed reason");
    }

    // 5. Real render pipeline failing at draw/encode time must log vs=, fs= and reason.
    {
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs_diag_fail(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)};\n"
             "    return float4(p[vid % 3], 0.0, 1.0);\n"
             "}\n"
             "fragment float4 fs_diag_fail() { return float4(1, 0, 0, 1); }\n";
        id<MTLLibrary> rlib = [device newLibraryWithSource:src options:nil error:&err];
        require(rlib != nil, "render diag: compile tiny render MSL");
        id<MTLFunction> vs = [rlib newFunctionWithName:@"vs_diag_fail"];
        id<MTLFunction> fs = [rlib newFunctionWithName:@"fs_diag_fail"];
        require(vs && fs, "render diag: vs/fs functions");

        // Pipeline built for RGBA8Unorm drawn into BGRA8Unorm pass -> format mismatch at encode time.
        auto *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&err];
        require(pso != nil, "render diag: build VS+FS pipeline");

        const size_t before = gLogCapture.events.size();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "render diag: format mismatch CB did not fail");
        require(gLogCapture.events.size() == before + 1, "render diag: format mismatch did not log");
        const std::string &line = gLogCapture.events.back().message;
        requireContains(line, "op=renderDraw", "render diag: renderDraw op");
        requireContains(line, "vs=vs_diag_fail", "render diag: renderDraw vs name");
        requireContains(line, "fs=fs_diag_fail", "render diag: renderDraw fs name");
        requireContains(line, "color format differs from the pass", "render diag: renderDraw reason");

        // Same check with a fragment-less pipeline (fs=none).
        auto *fpd = [MTLRenderPipelineDescriptor new];
        fpd.vertexFunction = vs;
        fpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> fpso = [device newRenderPipelineStateWithDescriptor:fpd error:&err];
        require(fpso != nil, "render diag: build fragment-less pipeline");

        const size_t beforeF = gLogCapture.events.size();
        id<MTLCommandBuffer> fcb = [q commandBuffer];
        id<MTLRenderCommandEncoder> fenc = [fcb renderCommandEncoderWithDescriptor:makePass()];
        [fenc setRenderPipelineState:fpso];
        [fenc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [fenc endEncoding];
        [fcb commit];
        [fcb waitUntilCompleted];
        require(fcb.status == MTLCommandBufferStatusError, "render diag: fragmentless mismatch CB did not fail");
        require(gLogCapture.events.size() == beforeF + 1, "render diag: fragmentless mismatch did not log");
        const std::string &fline = gLogCapture.events.back().message;
        requireContains(fline, "op=renderDraw", "render diag: fragmentless renderDraw op");
        requireContains(fline, "vs=vs_diag_fail", "render diag: fragmentless renderDraw vs name");
        requireContains(fline, "fs=none", "render diag: fragmentless renderDraw fs=none");
        requireContains(fline, "color format differs from the pass", "render diag: fragmentless renderDraw reason");
    }

    set_failure_test_hooks(nullptr, nullptr);
    std::cout << "PASS render failure diagnostics (pipeline, nil bind, unbound draws, encode-time draw errors)\n";
}

// Exact deltas of the barrier/isolate/replay/flush counters on the stats line:
// N plain dispatches, N with useResource set, and one ICB range of M dispatches
// whose second entry carries a barrier. Counters are process-lifetime, so the
// workload is judged by its deltas only.
static void testDispatchStatsCounters(NSData *vectorAddAir)
{
    auto& state = *gDirectDeviceState;
    const uint64_t baseDispatches = state.directDispatches.load();
    const uint64_t baseBarrier = state.barrierBefore.load();
    const uint64_t baseIsolateIndirect = state.isolateIndirect.load();
    const uint64_t baseIsolateListed = state.isolateListed.load();
    const uint64_t baseReplayDispatches = state.replayDispatches.load();
    const uint64_t baseReplayRanges = state.replayRanges.load();
    const uint64_t baseReplayDrains = state.replayDrains.load();
    const uint64_t baseReplayBarrierDrains = state.replayBarrierDrains.load();
    const uint64_t baseComputeFlushes = state.computeFlushes.load();
    const uint64_t baseFlushDispatches = state.flushDispatches.load();

    unsetenv("PIANO_DIRECT_ISOLATE_KERNELS");
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "stats counters: device");
    dispatch_data_t data = dispatch_data_create(vectorAddAir.bytes, vectorAddAir.length, nullptr,
                                                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    require(library != nil, "stats counters: library");
    id<MTLFunction> function = [library newFunctionWithName:@"vector_add"];
    require(function != nil, "stats counters: vector_add");
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    require(pipeline != nil, "stats counters: pipeline");
    id<MTLBuffer> input = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> addend = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    require(input && addend && output, "stats counters: buffers");

    constexpr NSUInteger plain = 3, replayed = 4;
    const MTLSize grid = MTLSizeMake(1, 1, 1), local = MTLSizeMake(32, 1, 1);

    auto *descriptor = [MTLIndirectCommandBufferDescriptor new];
    descriptor.commandTypes =
        MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    descriptor.inheritPipelineState = descriptor.inheritBuffers = YES;
    descriptor.maxKernelBufferBindCount = 0;
    descriptor.maxKernelThreadgroupMemoryBindCount = 2;
    id<MTLIndirectCommandBuffer> icb =
        [device newIndirectCommandBufferWithDescriptor:descriptor maxCommandCount:replayed
                                              options:MTLResourceStorageModeShared];
    require(icb != nil && icb.size == replayed, "stats counters: ICB");
    for (NSUInteger i = 0; i < replayed; ++i) {
        id command = [icb indirectComputeCommandAtIndex:i];
        [command concurrentDispatchThreadgroups:MTLSizeMake(i + 1, 1, 1) threadsPerThreadgroup:local];
    }
    id barrierCommand = [icb indirectComputeCommandAtIndex:1];
    [barrierCommand setBarrier];

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commandBuffer computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:input offset:0 atIndex:0];
    [encoder setBuffer:addend offset:0 atIndex:1];
    [encoder setBuffer:output offset:0 atIndex:2];
    for (NSUInteger i = 0; i < plain; ++i)
        [encoder dispatchThreadgroups:grid threadsPerThreadgroup:local];
    for (NSUInteger i = 0; i < plain; ++i) {
        ((void (*)(id, SEL, id, MTLResourceUsage))objc_msgSend)(
            encoder, sel_registerName("useResource:usage:"), addend, MTLResourceUsageRead);
        [encoder dispatchThreadgroups:grid threadsPerThreadgroup:local];
    }
    [encoder endEncoding];
    // A fresh encoder keeps the replayed range free of indirect resources, so
    // only the useResource dispatches above may isolate.
    id<MTLComputeCommandEncoder> replayEncoder = [commandBuffer computeCommandEncoder];
    [replayEncoder setComputePipelineState:pipeline];
    [replayEncoder setBuffer:input offset:0 atIndex:0];
    [replayEncoder setBuffer:addend offset:0 atIndex:1];
    [replayEncoder setBuffer:output offset:0 atIndex:2];
    [replayEncoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, replayed)];
    [replayEncoder endEncoding];
    [commandBuffer commit];
    [commandBuffer waitUntilCompleted];
    require(commandBuffer.status == MTLCommandBufferStatusCompleted && !commandBuffer.error,
            "stats counters: command buffer failed");

    const uint64_t dispatches = state.directDispatches.load() - baseDispatches;
    const uint64_t barrier = state.barrierBefore.load() - baseBarrier;
    const uint64_t isolateIndirect = state.isolateIndirect.load() - baseIsolateIndirect;
    const uint64_t isolateListed = state.isolateListed.load() - baseIsolateListed;
    const uint64_t replayDispatches = state.replayDispatches.load() - baseReplayDispatches;
    const uint64_t replayRanges = state.replayRanges.load() - baseReplayRanges;
    const uint64_t replayDrains = state.replayDrains.load() - baseReplayDrains;
    const uint64_t replayBarrierDrains = state.replayBarrierDrains.load() - baseReplayBarrierDrains;
    const uint64_t computeFlushes = state.computeFlushes.load() - baseComputeFlushes;
    const uint64_t flushDispatches = state.flushDispatches.load() - baseFlushDispatches;
    require(dispatches == 2 * plain + replayed, "direct_dispatches delta");
    require(barrier == plain, "barrier_before delta");
    require(isolateIndirect == plain, "isolate_indirect delta");
    require(isolateListed == 0, "isolate_listed delta");
    require(replayDispatches == replayed, "replay_dispatches delta");
    require(replayRanges == 1, "replay_ranges delta");
    require(replayDrains == 2, "replay_drains delta");
    require(replayBarrierDrains == 1, "replay_barrier_drains delta");
    require(computeFlushes == 1, "compute_flushes delta");
    require(flushDispatches == 2 * plain, "flush_dispatches delta");
    std::cout << "PASS pure Direct counter deltas: direct_dispatches=" << dispatches
              << " barrier_before=" << barrier << " isolate_indirect=" << isolateIndirect
              << " isolate_listed=" << isolateListed << " replay_dispatches=" << replayDispatches
              << " replay_ranges=" << replayRanges << " replay_drains=" << replayDrains
              << " replay_barrier_drains=" << replayBarrierDrains << " compute_flushes=" << computeFlushes
              << " flush_dispatches=" << flushDispatches << "\n";
}

int runPureStatsChild()
{
    setenv("NMB_DEVICE_BASE_NSOBJECT", "1", 1);
    setenv("PIANO_METAL_DIRECT_STATS", "1", 1);
    PureMockBackend::fail_open.store(false, std::memory_order_release);
    id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
    require(device != nil, "stats child open_direct");
    auto *desc = [MTLHeapDescriptor new];
    desc.type = MTLHeapTypeSparse;
    desc.size = 4096;
    require([device newHeapWithDescriptor:desc] == nil, "stats child sparse heap");
    require([device newBufferWithLength:64 options:MTLResourceStorageModeMemoryless] == nil,
            "stats child memoryless buffer");
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
            require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");
            if (argc == 2 && std::strcmp(argv[1], "--pure-stats-child") == 0)
                return runPureStatsChild();

            require(argc == 2, "usage: pure-failure-accounting-tests VECTOR-ADD-METALLIB");
            NSData *vectorAddAir = [NSData dataWithContentsOfFile:@(argv[1])];
            require(vectorAddAir && vectorAddAir.length > 0, "missing vector_add.metallib");

            testPureDirectPaths(vectorAddAir);
            testCallerCompileOptions();
            testANGLEWebGL2();
            testRenderFailureDiagnostics(vectorAddAir);
            testDistinctFailureKeys();
            testDispatchStatsCounters(vectorAddAir);

            const std::string stderrOut = runChildCaptureStderr(
                {argv[0], "--pure-stats-child"},
                {{"PIANO_METAL_DIRECT_STATS", "1"}, {"PIANO_TEST_NO_REAL_DEVICE", "1"}});
            requireContains(stderrOut, "native-metal direct: device=\"Piano A830 Direct\"", "pure STATS line");
            requireContains(stderrOut, "direct_failures=2", "pure STATS direct_failures");
            requireContains(stderrOut, "creation_heap_refused=1", "pure STATS heap");
            requireContains(stderrOut, "creation_buffer_refused=1", "pure STATS buffer");
            // The child never dispatches: every new counter field prints zero.
            requireContains(stderrOut,
                            "direct_dispatches=0 barrier_before=0 isolate_indirect=0 isolate_listed=0 "
                            "replay_dispatches=0 replay_ranges=0 replay_drains=0 replay_barrier_drains=0 "
                            "compute_flushes=0 flush_dispatches=0",
                            "pure STATS new counter fields");
            std::cout << "PASS pure Direct PIANO_METAL_DIRECT_STATS=1 stderr line verified\n";
            return 0;
        } catch (const std::exception &error) {
            std::cerr << "FAIL: " << error.what() << "\n";
            return 1;
        }
    }
}

#endif
