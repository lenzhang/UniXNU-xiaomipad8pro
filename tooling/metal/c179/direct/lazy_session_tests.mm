/* SPDX-License-Identifier: MIT */
// Host test for the production DirectSession.inc + DirectCompute.inc lazy
// NBDirectComputeEngine lifecycle (no real GPU / IOKit device required).
#include "NativeAdrenoABI.h"
#include "NativeAdrenoDirectShared.h"

#include <atomic>
#include <cstdint>
#include <mutex>

struct FakeIcdState {
    std::mutex mutex;
    std::atomic<unsigned> prepare_calls{0};
    std::atomic<unsigned> cancel_calls{0};
    std::atomic<unsigned> connection_calls{0};
    std::atomic<unsigned> session_calls{0};
    std::atomic<unsigned> reserve_calls{0};
    std::atomic<unsigned> image_calls{0};
    std::atomic<unsigned> opens{0};
    std::atomic<unsigned> closes{0};
    std::atomic<unsigned> active_connections{0};
    std::atomic<unsigned> active_reservations{0};
    std::atomic<unsigned> service_retains{0};
    std::atomic<unsigned> service_releases{0};
    uint64_t va_start = UINT64_C(0x100000000);
    uint64_t va_size = UINT64_C(4) << 30;
    uint32_t device_flags = NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing;
    bool fail_reserve = false;
    bool requested = false;
    bool direct_device = false;
    io_service_t requested_service = IO_OBJECT_NULL;
    NativeAdrenoDirectSession session{};
};

#ifdef PIANO_LAZY_FAKE_ICD
namespace {
[[clang::no_destroy]] FakeIcdState gFakeIcd;
constexpr io_connect_t kFakeConnection = 0x2000;
} // namespace

extern "C" __attribute__((visibility("default"))) FakeIcdState *piano_lazy_fake_icd_state(void)
{
    return &gFakeIcd;
}

extern "C" __attribute__((visibility("default"))) void piano_lazy_fake_icd_reset(
    uint64_t va_start, uint64_t va_size, uint32_t device_flags, bool fail_reserve)
{
    std::lock_guard lk(gFakeIcd.mutex);
    gFakeIcd.prepare_calls = 0;
    gFakeIcd.cancel_calls = 0;
    gFakeIcd.connection_calls = 0;
    gFakeIcd.session_calls = 0;
    gFakeIcd.reserve_calls = 0;
    gFakeIcd.image_calls = 0;
    gFakeIcd.opens = 0;
    gFakeIcd.closes = 0;
    gFakeIcd.active_connections = 0;
    gFakeIcd.active_reservations = 0;
    gFakeIcd.service_retains = 0;
    gFakeIcd.service_releases = 0;
    gFakeIcd.va_start = va_start;
    gFakeIcd.va_size = va_size;
    gFakeIcd.device_flags = device_flags;
    gFakeIcd.fail_reserve = fail_reserve;
    gFakeIcd.requested = false;
    gFakeIcd.direct_device = false;
    gFakeIcd.requested_service = IO_OBJECT_NULL;
    gFakeIcd.session = {};
}

// Mirrors 0032-turnip-darwin-direct-connection.patch dw_open_connection +
// darwin_device_init: VA-only partition, zero physically backed memory.
extern "C" __attribute__((visibility("default"))) void piano_lazy_fake_icd_device_open(bool commit_device)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.opens;
    ++gFakeIcd.active_connections;
    uint64_t base = 0, bytes = 0;
    if (gFakeIcd.requested && native_adreno_direct_requested() &&
        (gFakeIcd.device_flags & NativeAdrenoDeviceClientIova) &&
        native_adreno_direct_partition(gFakeIcd.va_start, gFakeIcd.va_size, 16384, &base, &bytes)) {
        if (gFakeIcd.requested_service)
            ++gFakeIcd.service_retains;
        gFakeIcd.session = {kFakeConnection, gFakeIcd.requested_service, NativeAdrenoPluginOpenType,
                            gFakeIcd.va_start, gFakeIcd.va_size, base, bytes, gFakeIcd.device_flags};
        ++gFakeIcd.active_reservations;
    }
    if (commit_device)
        gFakeIcd.direct_device = gFakeIcd.session.connection != IO_OBJECT_NULL;
}

extern "C" __attribute__((visibility("default"))) void piano_lazy_fake_icd_device_finish(void)
{
    std::lock_guard lk(gFakeIcd.mutex);
    if (gFakeIcd.active_connections.load() > 0) {
        ++gFakeIcd.closes;
        --gFakeIcd.active_connections;
    }
    gFakeIcd.direct_device = false;
    if (gFakeIcd.session.connection) {
        if (gFakeIcd.session.service)
            ++gFakeIcd.service_releases;
        --gFakeIcd.active_reservations;
        gFakeIcd.session = {};
    }
}

extern "C" __attribute__((visibility("default"))) bool piano_gpu_prepare_direct(io_service_t service)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.prepare_calls;
    if (!native_adreno_direct_requested())
        return false;
    if (gFakeIcd.active_connections.load() > 0)
        return gFakeIcd.session.connection != IO_OBJECT_NULL;
    if (gFakeIcd.requested)
        return gFakeIcd.requested_service == service;
    if (service)
        ++gFakeIcd.service_retains;
    gFakeIcd.requested_service = service;
    gFakeIcd.requested = true;
    return true;
}

extern "C" __attribute__((visibility("default"))) void piano_gpu_cancel_direct_probe(void)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.cancel_calls;
    if (gFakeIcd.requested_service)
        ++gFakeIcd.service_releases;
    gFakeIcd.requested_service = IO_OBJECT_NULL;
    gFakeIcd.requested = false;
    if (gFakeIcd.session.connection && !gFakeIcd.direct_device) {
        if (gFakeIcd.active_connections.load() > 0) {
            ++gFakeIcd.closes;
            --gFakeIcd.active_connections;
        }
        if (gFakeIcd.session.service)
            ++gFakeIcd.service_releases;
        --gFakeIcd.active_reservations;
        gFakeIcd.session = {};
    }
}

extern "C" __attribute__((visibility("default"))) io_connect_t piano_gpu_connection(void)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.connection_calls;
    return gFakeIcd.direct_device ? gFakeIcd.session.connection : IO_OBJECT_NULL;
}

extern "C" __attribute__((visibility("default"))) bool piano_gpu_direct_session(NativeAdrenoDirectSession *out)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.session_calls;
    if (!out || !gFakeIcd.direct_device)
        return false;
    *out = gFakeIcd.session;
    return true;
}

extern "C" __attribute__((visibility("default"))) IOReturn darwin_direct_window_reserve(uint64_t base, uint64_t bytes)
{
    std::lock_guard lk(gFakeIcd.mutex);
    ++gFakeIcd.reserve_calls;
    if (gFakeIcd.fail_reserve)
        return kIOReturnBadArgument;
    return gFakeIcd.session.connection && base == gFakeIcd.session.direct_base &&
           bytes == gFakeIcd.session.direct_bytes ? kIOReturnSuccess : kIOReturnBadArgument;
}

extern "C" __attribute__((visibility("default"))) bool piano_gpu_direct_image(uint64_t, NativeAdrenoDirectImage *)
{
    ++gFakeIcd.image_calls;
    return false;
}
#else

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>

#include "mock.hpp"
#include "transport.hpp"

#include <array>
#include <barrier>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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

unsigned currentThreadCount()
{
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t count = 0;
    require(task_threads(mach_task_self(), &list, &count) == KERN_SUCCESS, "task_threads");
    for (mach_msg_type_number_t i = 0; i < count; ++i)
        mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), count * sizeof(thread_act_t));
    return count;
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

namespace {

constexpr io_service_t kFakeService = 0x1000;

struct DirectCallCounters {
    std::atomic<unsigned> bo_allocs{0};
    std::atomic<unsigned> bo_maps{0};
    std::atomic<unsigned> bo_frees{0};
    std::atomic<unsigned> lease_maps{0};
    std::atomic<unsigned> lease_unmaps{0};
    std::atomic<unsigned> cpu_maps{0};
    std::atomic<unsigned> cpu_unmaps{0};
    std::atomic<unsigned> submits{0};

    void clear()
    {
        bo_allocs = bo_maps = bo_frees = 0;
        lease_maps = lease_unmaps = 0;
        cpu_maps = cpu_unmaps = submits = 0;
    }

    bool allZero() const
    {
        return bo_allocs == 0 && bo_maps == 0 && bo_frees == 0 &&
               lease_maps == 0 && lease_unmaps == 0 &&
               cpu_maps == 0 && cpu_unmaps == 0 && submits == 0;
    }

    bool balanced() const
    {
        return bo_allocs == bo_frees && lease_maps == lease_unmaps && cpu_maps == cpu_unmaps;
    }
};

struct MockHarness {
    detail::MockLedger ledger{};
    DirectCallCounters direct{};
    std::shared_ptr<detail::Transport> io;
    std::unique_ptr<Engine> legacy;
    std::atomic<unsigned> factory_calls{0};
    std::atomic<unsigned> dispatches_completed{0};
    enum class FailMode { none, throw_error, return_null } fail_mode = FailMode::none;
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

    struct CountingContext {
        std::shared_ptr<detail::Transport> transport;
        DirectCallCounters *counters;
    };

    SharedTransport wrapDirectTransport()
    {
        auto ctx = std::make_shared<CountingContext>(CountingContext{io, &direct});
        auto *raw = ctx.get();
        return SharedTransport{
            raw,
            +[](void *ptr, unsigned method, const void *in, size_t in_bytes,
                void *out, size_t *out_bytes) {
                auto *c = static_cast<CountingContext *>(ptr);
                const auto status = c->transport->call(method, in, in_bytes, out, out_bytes);
                if (status == kIOReturnSuccess) {
                    switch (method) {
                    case NativeAdrenoMethodBoAlloc: ++c->counters->bo_allocs; break;
                    case NativeAdrenoMethodBoMap: ++c->counters->bo_maps; break;
                    case NativeAdrenoMethodBoFree: ++c->counters->bo_frees; break;
                    case NativeAdrenoMethodBoCpuMap: ++c->counters->lease_maps; break;
                    case NativeAdrenoMethodBoCpuUnmap: ++c->counters->lease_unmaps; break;
                    case NativeAdrenoMethodSubmitJob: ++c->counters->submits; break;
                    default: break;
                    }
                }
                return status;
            },
            +[](void *ptr, unsigned token, bool coherent, uintptr_t *address, size_t *bytes) {
                auto *c = static_cast<CountingContext *>(ptr);
                const auto status = c->transport->map_cpu(token, coherent, *address, *bytes);
                if (status == kIOReturnSuccess)
                    ++c->counters->cpu_maps;
                return status;
            },
            +[](void *ptr, unsigned token, uintptr_t address) {
                auto *c = static_cast<CountingContext *>(ptr);
                const auto status = c->transport->unmap_cpu(token, address);
                if (status == kIOReturnSuccess)
                    ++c->counters->cpu_unmaps;
                return status;
            },
            std::move(ctx),
        };
    }

    void reset(bool raytracing_fuse = true, FailMode mode = FailMode::none)
    {
        releaseDirectSession();
        legacy.reset();
        io.reset();
        ledger = {};
        direct.clear();
        factory_calls = 0;
        dispatches_completed = 0;
        fail_mode = mode;
        rt_fuse = raytracing_fuse;

        io = detail::make_mock({
            .raytracing = rt_fuse,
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

    void releaseAll()
    {
        releaseDirectSession();
        legacy.reset();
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
    if (gHarness.fail_mode == MockHarness::FailMode::throw_error)
        throw std::runtime_error("simulated direct engine creation failure");
    if (gHarness.fail_mode == MockHarness::FailMode::return_null)
        return {};
    auto callbacks = gHarness.wrapDirectTransport();
    return NBDirectComputeEngine::create_if_enabled(callbacks, {session.direct_base, session.direct_bytes});
}

struct FakeIcdHandle {
    void *image = nullptr;
    FakeIcdState *(*state)() = nullptr;
    void (*reset)(uint64_t, uint64_t, uint32_t, bool) = nullptr;
    void (*device_open)(bool) = nullptr;
    void (*device_finish)() = nullptr;

    explicit FakeIcdHandle(const char *path)
    {
        image = dlopen(path, RTLD_LOCAL | RTLD_NOW);
        require(image != nullptr, "dlopen fake ICD");
        state = reinterpret_cast<decltype(state)>(dlsym(image, "piano_lazy_fake_icd_state"));
        reset = reinterpret_cast<decltype(reset)>(dlsym(image, "piano_lazy_fake_icd_reset"));
        device_open = reinterpret_cast<decltype(device_open)>(dlsym(image, "piano_lazy_fake_icd_device_open"));
        device_finish = reinterpret_cast<decltype(device_finish)>(dlsym(image, "piano_lazy_fake_icd_device_finish"));
        require(state && reset && device_open && device_finish, "fake ICD symbols");
    }

    ~FakeIcdHandle()
    {
        if (image)
            dlclose(image);
    }
};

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

void openHybridDevice(const char *icdPath, FakeIcdHandle& icd, bool commitDevice = true)
{
    native_bridge_metal_direct_service(kFakeService);
    std::optional<DirectOpen> directOpen;
    prepareDirectOpen(directOpen, icdPath);
    icd.device_open(commitDevice);
    if (directOpen && commitDevice)
        directOpen->attach();
}

void clearEnvOverrides()
{
    unsetenv("PIANO_METAL_DIRECT");
    unsetenv("PIANO_METAL_DIRECT_COMPUTE");
    unsetenv("PIANO_METAL_DIRECT_RT");
}

// (a) Device open + blit/render only: zero Direct BOs, zero shader cache scan,
// no engine object, zero engine threads/queues. Also verify disabled override.
void testOpenBlitRenderOnly(const char *icdPath, FakeIcdHandle& icd, NSData *air, const std::filesystem::path& scratch)
{
    clearEnvOverrides();
    const auto isolatedCache = scratch / "cache-render-only";
    std::filesystem::remove_all(isolatedCache);
    setenv("PIANO_DIRECT_SHADER_CACHE_DIR", isolatedCache.c_str(), 1);

    gHarness.reset(true, MockHarness::FailMode::none);
    icd.reset(gHarness.va_start, gHarness.va_size,
              NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);

    const unsigned threadsBefore = currentThreadCount();
    openHybridDevice(icdPath, icd, true);

    auto *st = icd.state();
    require(st->prepare_calls == 1 && st->reserve_calls == 1 && st->cancel_calls == 1,
            "open did not perform VA-only prepare/reserve/cancel lifecycle");
    require(directSessionAvailable(), "attached session should be available");
    require(gDirectState.engine.load() == nullptr && gHarness.factory_calls == 0,
            "device open eagerly created NBDirectComputeEngine");
    require(gHarness.direct.allZero(),
            "device open backed Direct GPU memory");
    require(!std::filesystem::exists(isolatedCache),
            "device open touched or scanned the Direct shader cache");

    // native_bridge_metal_direct_session and supportsRaytracing must not force creation.
    NativeAdrenoDirectSession snap{};
    require(native_bridge_metal_direct_session(&snap) && snap.connection == 0x2000 &&
            snap.direct_bytes > 0, "native_bridge_metal_direct_session failed before engine creation");
    // Row 3 ships RT on (this test process is not WindowServer) and the harness fuse is set.
    require(directRayTracing(), "RT should follow the shipped default (on) and the fuse");
    require(gDirectState.engine.load() == nullptr && gHarness.factory_calls == 0,
            "session/RT query forced engine creation");

    // Simulate render & blit work only: vertex/fragment functions + legacy buffers.
    auto *vtx = [NBFunction new];
    vtx.library = [NBLibrary new];
    vtx.library.rawAir = air;
    vtx.functionType = MTLFunctionTypeVertex;
    vtx.name = @"vector_add";
    require(!directPipeline(vtx), "vertex function must not build a direct compute pipeline");
    auto *frag = [NBFunction new];
    frag.library = vtx.library;
    frag.functionType = MTLFunctionTypeFragment;
    frag.name = @"vector_add";
    require(!directPipeline(frag), "fragment function must not build a direct compute pipeline");
    NBBuffer *blitSrc = gHarness.makeLegacyBuffer(4096);
    NBBuffer *blitDst = gHarness.makeLegacyBuffer(4096);
    std::memcpy(blitDst->resource.buffer.contents().data(),
                blitSrc->resource.buffer.contents().data(), 4096);

    require(gDirectState.engine.load() == nullptr && gHarness.factory_calls == 0,
            "render/blit-only work created NBDirectComputeEngine");
    require(gHarness.direct.allZero(),
            "render/blit-only work backed Direct GPU memory");
    require(!std::filesystem::exists(isolatedCache),
            "render/blit-only work touched the Direct shader cache");
    const unsigned threadsAfter = currentThreadCount();
    require(threadsAfter == threadsBefore,
            "device open + render/blit started unexpected engine threads");

    releaseDirectSession();
    icd.device_finish();
    require(!directSessionAvailable() && !native_bridge_metal_direct_session(&snap),
            "release did not clear direct session");
    require(st->opens == 1 && st->closes == 1 && st->active_connections == 0 &&
            st->active_reservations == 0 && st->service_retains == st->service_releases,
            "ICD counters did not balance after render-only release");

    // Check RT fuse query without forcing engine creation when PIANO_METAL_DIRECT_RT=1.
    for (bool fuse : {true, false}) {
        setenv("PIANO_METAL_DIRECT_RT", "1", 1);
        gHarness.reset(fuse, MockHarness::FailMode::none);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | (fuse ? NativeAdrenoDeviceRaytracing : NativeAdrenoDeviceDesktopTiles), false);
        openHybridDevice(icdPath, icd, true);
        require(directRayTracing() == fuse, "RT query before creation disagreed with hardware fuse");
        require(directDesktopTiles() == !fuse, "the desktop's layout is not what the kernel said");
        require(gDirectState.engine.load() == nullptr && gHarness.factory_calls == 0,
                "RT query with RT=1 forced engine creation");
        releaseDirectSession();
        icd.device_finish();
    }

    // Verify PIANO_METAL_DIRECT_COMPUTE=0 and PIANO_METAL_DIRECT=0 disable Direct completely.
    for (const char *knob : {"PIANO_METAL_DIRECT_COMPUTE", "PIANO_METAL_DIRECT"}) {
        clearEnvOverrides();
        gHarness.reset(true, MockHarness::FailMode::none);
        setenv(knob, "0", 1);
        // Row 3 ships RT on: switching compute off alone leaves the RT session; pin RT off for "completely".
        if (!strcmp(knob, "PIANO_METAL_DIRECT_COMPUTE"))
            setenv("PIANO_METAL_DIRECT_RT", "0", 1);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        openHybridDevice(icdPath, icd, true);
        require(st->prepare_calls == 0 && st->reserve_calls == 0 && !directSessionAvailable() &&
                !native_bridge_metal_direct_session(&snap) && !directEngine() && gHarness.factory_calls == 0,
                "disabled override did not disable Direct completely");
        releaseDirectSession();
        icd.device_finish();
    }
    clearEnvOverrides();
    std::cout << "PASS (a) open + render/blit only: 0 BOs, 0 cache scans, 0 engine, 0 threads, RT/off checks ok\n";
}

// (b) First compute pipeline/dispatch creates the engine exactly once;
// two concurrent queues racing on first dispatch create it once with no race.
void testFirstComputeAndConcurrentQueues(const char *icdPath, FakeIcdHandle& icd, NSData *air,
                                         const std::filesystem::path& scratch)
{
    clearEnvOverrides();
    const auto lazyCache = scratch / "cache-first-compute";
    std::filesystem::remove_all(lazyCache);
    setenv("PIANO_DIRECT_SHADER_CACHE_DIR", lazyCache.c_str(), 1);

    // (b1) Single-threaded first dispatch creates engine once.
    gHarness.reset(true, MockHarness::FailMode::none);
    icd.reset(gHarness.va_start, gHarness.va_size,
              NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
    openHybridDevice(icdPath, icd, true);
    require(gHarness.factory_calls == 0 && gHarness.direct.allZero(),
            "engine existed before first compute");

    @autoreleasepool {
        NBComputePipeline *pipe = makeKernelPipeline(air, "vector_add");
        require(pipe.directSource != nullptr, "directPipeline missing source");

        NBBuffer *a = gHarness.makeLegacyBuffer(256);
        NBBuffer *b = gHarness.makeLegacyBuffer(256);
        NBBuffer *c = gHarness.makeLegacyBuffer(256);
        NmbEncoder encoder;
        DirectEncoder work;
        work.pipeline = pipe;
        work.buffers[0].buffer = a;
        work.buffers[1].buffer = b;
        work.buffers[2].buffer = c;
        require(work.dispatch(&encoder, {1, 1, 1}, {64, 1, 1}, false) == 1,
                "first compute dispatch did not route to Direct");
        require(gHarness.factory_calls == 1 && gDirectState.engine.load() != nullptr,
                "first compute dispatch did not create engine exactly once");
        require(gHarness.direct.bo_allocs >= 3 && std::filesystem::exists(lazyCache),
                "lazy engine did not initialize BOs and shader cache on first compute");

        // Second dispatch reuses the exact same engine.
        require(work.dispatch(&encoder, {1, 1, 1}, {64, 1, 1}, false) == 1,
                "second compute dispatch did not route to Direct");
        require(gHarness.factory_calls == 1, "second dispatch recreated engine");
        encoder.finish();
        require(gHarness.dispatches_completed == 2, "direct dispatches did not retire");
    }

    gHarness.releaseAll();
    icd.device_finish();
    require(gHarness.direct.balanced() && gHarness.ledger.objects == 0 &&
            gHarness.ledger.leases == 0 && gHarness.ledger.cpu_maps == 0 && gHarness.ledger.misuse == 0,
            "b1 release left Direct BOs or leases");

    // (b2) Native-only compute pipeline creation (variant({64,1,1}) fallback) creates engine once.
    gHarness.reset(true, MockHarness::FailMode::none);
    icd.reset(gHarness.va_start, gHarness.va_size,
              NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
    openHybridDevice(icdPath, icd, true);
    @autoreleasepool {
        NBComputePipeline *nativeOnly = makeKernelPipeline(air, "vector_add");
        require(gHarness.factory_calls == 0, "pipeline metadata capture created engine early");
        auto compiled = nativeOnly.directSource->variant({64, 1, 1});
        require(bool(compiled) && gHarness.factory_calls == 1,
                "native-only compute pipeline creation did not create engine once");
    }
    gHarness.releaseAll();
    icd.device_finish();
    require(gHarness.direct.balanced() && gHarness.ledger.objects == 0 &&
            gHarness.ledger.leases == 0 && gHarness.ledger.cpu_maps == 0 && gHarness.ledger.misuse == 0,
            "b2 release left Direct BOs or leases");

    // (b3) Two concurrent queues racing on first dispatch across many iterations + concurrent session reader.
    constexpr unsigned iterations = 50;
    for (unsigned iter = 0; iter < iterations; ++iter) {
        gHarness.reset(true, MockHarness::FailMode::none);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        openHybridDevice(icdPath, icd, true);

        @autoreleasepool {
            NBComputePipeline *pipe1 = makeKernelPipeline(air, "vector_add");
            NBComputePipeline *pipe2 = makeKernelPipeline(air, "vector_add");
            NBBuffer *a1 = gHarness.makeLegacyBuffer(256), *b1 = gHarness.makeLegacyBuffer(256), *c1 = gHarness.makeLegacyBuffer(256);
            NBBuffer *a2 = gHarness.makeLegacyBuffer(256), *b2 = gHarness.makeLegacyBuffer(256), *c2 = gHarness.makeLegacyBuffer(256);

            std::barrier start(3);
            std::atomic<int> route1{0}, route2{0};
            std::atomic<NBDirectComputeEngine *> seen1{nullptr}, seen2{nullptr};
            std::atomic<bool> reader_ok{true};
            NmbEncoder enc1, enc2;

            auto dispatchQueue = [&](NBComputePipeline *p, NBBuffer *ba, NBBuffer *bb, NBBuffer *bc,
                                     NmbEncoder& enc, std::atomic<int>& routeOut,
                                     std::atomic<NBDirectComputeEngine *>& engineOut) {
                @autoreleasepool {
                    DirectEncoder w;
                    w.pipeline = p;
                    w.buffers[0].buffer = ba;
                    w.buffers[1].buffer = bb;
                    w.buffers[2].buffer = bc;
                    start.arrive_and_wait();
                    const int r = w.dispatch(&enc, {1, 1, 1}, {64, 1, 1}, false);
                    routeOut.store(r, std::memory_order_release);
                    engineOut.store(directEngine(), std::memory_order_release);
                }
            };

            std::thread q1(dispatchQueue, pipe1, a1, b1, c1, std::ref(enc1), std::ref(route1), std::ref(seen1));
            std::thread q2(dispatchQueue, pipe2, a2, b2, c2, std::ref(enc2), std::ref(route2), std::ref(seen2));
            std::thread reader([&] {
                start.arrive_and_wait();
                for (unsigned k = 0; k < 64; ++k) {
                    NativeAdrenoDirectSession s{};
                    if (!native_bridge_metal_direct_session(&s) || s.connection != 0x2000)
                        reader_ok.store(false, std::memory_order_relaxed);
                    (void)directRayTracing();
                }
            });
            q1.join();
            q2.join();
            reader.join();

            require(gHarness.factory_calls == 1, "concurrent first dispatches created engine more than once");
            require(route1 == 1 && route2 == 1, "concurrent first dispatch failed to route");
            require(seen1 != nullptr && seen1 == seen2, "concurrent queues observed different engines");
            require(reader_ok.load(), "concurrent session reader saw inconsistent snapshot");

            enc1.finish();
            enc2.finish();
            require(gHarness.dispatches_completed == 2, "concurrent dispatches did not both retire");
        }
        gHarness.releaseAll();
        icd.device_finish();
        require(gHarness.direct.balanced() && gHarness.ledger.objects == 0 &&
                gHarness.ledger.leases == 0 && gHarness.ledger.cpu_maps == 0 && gHarness.ledger.misuse == 0,
                "concurrent iteration release leaked Direct resources");
    }
    std::cout << "PASS (b) first compute + " << iterations
              << " concurrent 2-queue stress iterations: exact-once creation, zero races\n";
}

// (c) Engine creation failure falls back to non-Direct with zero retries per dispatch.
void testCreationFailureNoRetry(const char *icdPath, FakeIcdHandle& icd, NSData *air)
{
    clearEnvOverrides();
    for (auto mode : {MockHarness::FailMode::throw_error, MockHarness::FailMode::return_null}) {
        gHarness.reset(true, mode);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        openHybridDevice(icdPath, icd, true);

        NativeAdrenoDirectSession snap{};
        require(native_bridge_metal_direct_session(&snap), "session should be visible before failed create");
        NBComputePipeline *pipe = makeKernelPipeline(air, "vector_add");
        require(pipe.directSource != nullptr, "pipeline should capture source before create attempt");

        NBBuffer *a = gHarness.makeLegacyBuffer(256);
        NBBuffer *b = gHarness.makeLegacyBuffer(256);
        NBBuffer *c = gHarness.makeLegacyBuffer(256);
        NmbEncoder encoder;
        for (unsigned i = 0; i < 16; ++i) {
            DirectEncoder work;
            work.pipeline = pipe;
            work.buffers[0].buffer = a;
            work.buffers[1].buffer = b;
            work.buffers[2].buffer = c;
            const int route = work.dispatch(&encoder, {1, 1, 1}, {64, 1, 1}, false);
            require(route == 0, "failed engine creation did not fall back to non-Direct path");
            require(gHarness.factory_calls == 1, "subsequent dispatch retried engine creation");
        }
        require(encoder.native_steps == 0 && gHarness.dispatches_completed == 0,
                "failed engine enqueued native work");
        require(!directSessionAvailable() && !native_bridge_metal_direct_session(&snap) &&
                !directRayTracing() && !directEngine(),
                "failure state was not remembered across accessors");
        NBComputePipeline *later = makeKernelPipeline(air, "vector_add");
        require(later.directSource == nullptr && gHarness.factory_calls == 1,
                "new pipeline after failure retried engine creation");
        releaseDirectSession();
        icd.device_finish();
    }

    // Concurrent racing first dispatches against a failing factory: still exactly 1 attempt.
    for (unsigned iter = 0; iter < 20; ++iter) {
        gHarness.reset(true, MockHarness::FailMode::throw_error);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        openHybridDevice(icdPath, icd, true);

        NBComputePipeline *p1 = makeKernelPipeline(air, "vector_add");
        NBComputePipeline *p2 = makeKernelPipeline(air, "vector_add");
        NBBuffer *a = gHarness.makeLegacyBuffer(256);
        NBBuffer *b = gHarness.makeLegacyBuffer(256);
        NBBuffer *c = gHarness.makeLegacyBuffer(256);
        std::barrier start(2);
        std::atomic<int> r1{-1}, r2{-1};
        auto run = [&](NBComputePipeline *p, std::atomic<int>& out) {
            NmbEncoder enc;
            DirectEncoder w;
            w.pipeline = p;
            w.buffers[0].buffer = a;
            w.buffers[1].buffer = b;
            w.buffers[2].buffer = c;
            start.arrive_and_wait();
            int first = w.dispatch(&enc, {1, 1, 1}, {64, 1, 1}, false);
            int second = w.dispatch(&enc, {1, 1, 1}, {64, 1, 1}, false);
            out.store(first == 0 && second == 0 ? 0 : 1, std::memory_order_release);
        };
        std::thread t1(run, p1, std::ref(r1));
        std::thread t2(run, p2, std::ref(r2));
        t1.join();
        t2.join();
        require(r1 == 0 && r2 == 0 && gHarness.factory_calls == 1,
                "concurrent failing first dispatches retried or did not fall back");
        releaseDirectSession();
        icd.device_finish();
    }
    std::cout << "PASS (c) engine creation failure (throw + null + concurrent): clean fallback, 0 retries\n";
}

// (d) Device release frees the engine and reservation; mock counters balance;
// duplicate attach and failed open never leak a second reservation.
void testDeviceReleaseAndCountersBalance(const char *icdPath, FakeIcdHandle& icd, NSData *air)
{
    clearEnvOverrides();
    auto *st = icd.state();

    // Failed nmb_device_open: DirectOpen destructor must cancel probe and close connection.
    gHarness.reset(true, MockHarness::FailMode::none);
    icd.reset(gHarness.va_start, gHarness.va_size,
              NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
    openHybridDevice(icdPath, icd, false);
    require(st->opens == 1 && st->closes == 1 && st->active_connections == 0 &&
            st->active_reservations == 0 && st->service_retains == st->service_releases &&
            !directSessionAvailable() && gHarness.factory_calls == 0 &&
            gHarness.direct.allZero(),
            "failed device open leaked reservation or created engine");

    // Two full open -> lazy compute -> duplicate attach guard -> release cycles.
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
        gHarness.reset(true, MockHarness::FailMode::none);
        icd.reset(gHarness.va_start, gHarness.va_size,
                  NativeAdrenoDeviceClientIova | NativeAdrenoDeviceRaytracing, false);
        openHybridDevice(icdPath, icd, true);

        // A second attach while active must not leak or replace the active session.
        {
            std::optional<DirectOpen> duplicate;
            prepareDirectOpen(duplicate, icdPath);
            if (duplicate)
                duplicate->attach();
        }
        require(st->active_reservations == 1 && st->active_connections == 1,
                "duplicate attach leaked a second reservation");

        @autoreleasepool {
            NBComputePipeline *pipe = makeKernelPipeline(air, "vector_add");
            NBBuffer *a = gHarness.makeLegacyBuffer(256);
            NBBuffer *b = gHarness.makeLegacyBuffer(256);
            NBBuffer *c = gHarness.makeLegacyBuffer(256);
            NmbEncoder enc;
            DirectEncoder w;
            w.pipeline = pipe;
            w.buffers[0].buffer = a;
            w.buffers[1].buffer = b;
            w.buffers[2].buffer = c;
            require(w.dispatch(&enc, {1, 1, 1}, {64, 1, 1}, false) == 1, "cycle compute dispatch");
            enc.finish();
            require(gHarness.direct.bo_allocs >= 3 && gHarness.direct.lease_maps >= 3 &&
                    gHarness.direct.cpu_maps >= 3 && gHarness.direct.submits >= 1,
                    "active engine had zero mock BO/lease counters");
        }
        releaseDirectSession();
        require(gHarness.direct.balanced(),
                "Direct BO/lease/CPU-map counters did not balance immediately on releaseDirectSession");
        gHarness.releaseAll();
        icd.device_finish();

        NativeAdrenoDirectSession snap{};
        require(gDirectState.engine.load() == nullptr && !directSessionAvailable() &&
                !native_bridge_metal_direct_session(&snap) && !directRayTracing(),
                "release did not tear down engine and session state");
        require(gHarness.ledger.objects == 0 && gHarness.ledger.leases == 0 &&
                gHarness.ledger.cpu_maps == 0 &&
                gHarness.ledger.map_calls == gHarness.ledger.unmap_calls &&
                gHarness.ledger.misuse == 0 && gHarness.ledger.abandons == 0,
                "mock kernel ledger did not balance to zero after release");
        require(st->opens == st->closes && st->active_connections == 0 &&
                st->active_reservations == 0 && st->service_retains == st->service_releases,
                "ICD reservation and service ref counters did not balance after release");
    }
    std::cout << "PASS (d) device release + failed-open + duplicate-attach: all mock & ICD counters balanced\n";
}

} // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            require(argc == 4, "usage: lazy-session-tests FAKE-ICD VECTOR-ADD-METALLIB SCRATCH-DIR");
            const char *noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
            require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");
            NSData *air = [NSData dataWithContentsOfFile:@(argv[2])];
            require(air && air.length > 0, "missing vector_add.metallib fixture");
            FakeIcdHandle icd(argv[1]);
            gDirectState.factory = mockFactory;

            const std::filesystem::path scratch(argv[3]);
            testOpenBlitRenderOnly(argv[1], icd, air, scratch);
            testFirstComputeAndConcurrentQueues(argv[1], icd, air, scratch);
            testCreationFailureNoRetry(argv[1], icd, air);
            testDeviceReleaseAndCountersBalance(argv[1], icd, air);
            gHarness.releaseAll();
            gHarness.io.reset();
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "FAIL: " << error.what() << '\n';
            return 1;
        }
    }
}
#endif
