/* SPDX-License-Identifier: MIT */
#include "DirectFailureAccounting.hpp"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoDirectShared.h"
#include "NBDirectComputeEngine.hpp"
#include "render/DirectRenderC.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>

namespace direct = piano::a830;

#define PIANO_DIRECT_HAS_SESSION_ERROR 1

extern "C" int nmb_compute_direct(NmbEncoder *, uintptr_t,
                                  bool (*)(uintptr_t), void (*)(uintptr_t));
extern "C" size_t nmb_function_constant_size(uint64_t);
extern "C" uint64_t nmb_buffer_direct_address(const NmbBuffer *);
extern "C" uint64_t nmb_texture_direct_image(const NmbTexture *);
#ifdef __OBJC__
extern "C" id native_bridge_metal_open_direct(io_service_t, uint64_t);
#endif

static io_service_t gDirectService;

using DirectEngineFactory = std::unique_ptr<direct::NBDirectComputeEngine> (*)(
    const NativeAdrenoDirectSession&);

static std::unique_ptr<direct::NBDirectComputeEngine> createDefaultDirectEngine(
    const NativeAdrenoDirectSession& session)
{
    return direct::NBDirectComputeEngine::create_if_enabled(
        session.connection, {session.direct_base, session.direct_bytes});
}

namespace {
struct DirectSessionState {
    std::mutex mutex;
    std::atomic<direct::NBDirectComputeEngine *> engine{nullptr};
    std::atomic<bool> available{false};
    std::atomic<bool> compute{false};
    std::atomic<bool> raytracing{false};
    std::atomic<bool> rt_requested{false};
    std::atomic<bool> stats_registered{false};
    std::atomic<decltype(&piano_gpu_direct_image)> image{nullptr};
    std::unique_ptr<direct::NBDirectComputeEngine> owned;
    bool attempted = false;
    NativeAdrenoDirectSession session{};
    DirectEngineFactory factory = createDefaultDirectEngine;
    // Writers already hold mutex. Failure reporting must never wait on it.
    static_assert(std::atomic<char>::is_always_lock_free);
    std::atomic<uint64_t> error_generation{0};
    std::atomic<char> session_error[192]{};
};

// The frontend and its Rust device are process singletons: avoid running C++
// static destructors during exit while Turnip or GCD may still be winding down.
// releaseDirectSession() destroys the owned engine explicitly when a device is
// released.
[[clang::no_destroy]] DirectSessionState gDirectState;

void setDirectSessionErrorLocked(const char *message)
{
    if (!message || !*message) {
        gDirectState.session_error[0] = '\0';
        return;
    }
    ++gDirectState.error_generation;
    size_t i = 0;
    for (; i + 1 < std::size(gDirectState.session_error) && message[i]; ++i)
        gDirectState.session_error[i] = message[i];
    gDirectState.session_error[i] = '\0';
    ++gDirectState.error_generation;
}

void registerDirectFailureStatsIfEnabled()
{
    const char *stats = std::getenv("PIANO_METAL_DIRECT_STATS");
    if (stats && std::strcmp(stats, "1") == 0 &&
        !gDirectState.stats_registered.exchange(true, std::memory_order_acq_rel)) {
        std::atexit([] { piano::direct::print_failure_stats(stderr); });
    }
}
} // namespace

extern "C" void native_bridge_metal_direct_service(io_service_t service)
{
    gDirectService = service;
}

static bool directSessionAvailable()
{
    return gDirectState.available.load(std::memory_order_acquire);
}

static bool directComputeEnabled()
{
    return gDirectState.compute.load(std::memory_order_acquire);
}

static bool directComputeOrRtRequested()
{
    return gDirectState.compute.load(std::memory_order_acquire) ||
           gDirectState.rt_requested.load(std::memory_order_acquire);
}

static bool directRayTracing()
{
    return gDirectState.raytracing.load(std::memory_order_acquire);
}

static bool directImageLookup(uint64_t handle, NativeAdrenoDirectImage *out)
{
    const auto lookup = gDirectState.image.load(std::memory_order_acquire);
    return lookup && lookup(handle, out);
}

static void copyDirectSessionError(char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    // Use the generic cause during a concurrent update instead of spinning
    // or publishing a mixture of two diagnostics.
    const auto generation = gDirectState.error_generation.load();
    size_t i = 0;
    for (; i + 1 < cap && i < std::size(gDirectState.session_error); ++i) {
        out[i] = gDirectState.session_error[i].load();
        if (!out[i])
            break;
    }
    out[i] = '\0';
    if ((generation & 1) || generation != gDirectState.error_generation.load())
        out[0] = '\0';
}

static direct::NBDirectComputeEngine *directEngine()
{
    if (auto *existing = gDirectState.engine.load(std::memory_order_acquire))
        return existing;
    if (!gDirectState.available.load(std::memory_order_acquire))
        return nullptr;

    std::lock_guard lock(gDirectState.mutex);
    if (auto *existing = gDirectState.engine.load(std::memory_order_relaxed))
        return existing;
    if (gDirectState.attempted || !gDirectState.session.connection)
        return nullptr;
    gDirectState.attempted = true;
    try {
        auto created = gDirectState.factory(gDirectState.session);
        if (created) {
            const bool rt = gDirectState.rt_requested.load(std::memory_order_relaxed) &&
                            created->supports_raytracing();
            gDirectState.raytracing.store(rt, std::memory_order_release);
            gDirectState.session_error[0] = '\0';
            auto *raw = created.get();
            gDirectState.owned = std::move(created);
            gDirectState.engine.store(raw, std::memory_order_release);
            return raw;
        }
        setDirectSessionErrorLocked("create_if_enabled returned null");
    } catch (const std::exception& error) {
        setDirectSessionErrorLocked(error.what());
        fprintf(stderr, "native-metal: direct GPU session unavailable: %s\n", error.what());
    }
    gDirectState.raytracing.store(false, std::memory_order_release);
    gDirectState.available.store(false, std::memory_order_release);
    return nullptr;
}

static void releaseDirectSession()
{
    std::unique_ptr<direct::NBDirectComputeEngine> released;
    {
        std::lock_guard lock(gDirectState.mutex);
        gDirectState.available.store(false, std::memory_order_release);
        gDirectState.raytracing.store(false, std::memory_order_release);
        gDirectState.engine.store(nullptr, std::memory_order_release);
        gDirectState.compute.store(false, std::memory_order_release);
        gDirectState.rt_requested.store(false, std::memory_order_release);
        gDirectState.image.store(nullptr, std::memory_order_release);
        gDirectState.attempted = false;
        gDirectState.session = {};
        gDirectState.session_error[0] = '\0';
        released = std::move(gDirectState.owned);
    }
    released.reset();
}

extern "C" bool native_bridge_metal_direct_session(NativeAdrenoDirectSession *out)
{
    if (!out || !directSessionAvailable())
        return false;
    std::lock_guard lock(gDirectState.mutex);
    if (!gDirectState.available.load(std::memory_order_relaxed) || !gDirectState.session.connection)
        return false;
    *out = gDirectState.session;
    return true;
}

// Keep the local ICD handle for symbol lookup across nmb_device_open. The
// Rust device owns its separate loader reference for the life of the engine.
class DirectOpen {
public:
    explicit DirectOpen(const char *loader)
    {
        icd_ = dlopen(loader, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        const auto prepare = symbol<decltype(&piano_gpu_prepare_direct)>("piano_gpu_prepare_direct");
        cancel_ = symbol<decltype(&piano_gpu_cancel_direct_probe)>("piano_gpu_cancel_direct_probe");
        prepared_ = prepare && cancel_ && prepare(gDirectService);
    }

    ~DirectOpen()
    {
        if (prepared_)
            cancel_();
        if (icd_)
            dlclose(icd_);
    }

    void attach()
    {
        if (!prepared_) {
            std::lock_guard lock(gDirectState.mutex);
            if (!gDirectState.session.connection)
                setDirectSessionErrorLocked("direct_probe_unprepared");
            return;
        }
        const auto connection = symbol<decltype(&piano_gpu_connection)>("piano_gpu_connection");
        const auto session = symbol<decltype(&piano_gpu_direct_session)>("piano_gpu_direct_session");
        const auto reserve = symbol<decltype(&darwin_direct_window_reserve)>("darwin_direct_window_reserve");
        NativeAdrenoDirectSession obtained{};
        if (!connection || !session || !reserve || !session(&obtained) ||
            !obtained.connection || connection() != obtained.connection) {
            std::lock_guard lock(gDirectState.mutex);
            if (!gDirectState.session.connection)
                setDirectSessionErrorLocked("direct_session_unavailable");
            return;
        }
        if (reserve(obtained.direct_base, obtained.direct_bytes) != kIOReturnSuccess) {
            std::lock_guard lock(gDirectState.mutex);
            if (!gDirectState.session.connection)
                setDirectSessionErrorLocked("direct_window_reserve_failed");
            return;
        }
        const auto image = symbol<decltype(&piano_gpu_direct_image)>("piano_gpu_direct_image");
        std::lock_guard lock(gDirectState.mutex);
        if (gDirectState.session.connection)
            return;
        gDirectState.session = obtained;
        gDirectState.image.store(image, std::memory_order_release);
        gDirectState.attempted = false;
        gDirectState.session_error[0] = '\0';
        gDirectState.engine.store(nullptr, std::memory_order_release);
        gDirectState.raytracing.store(
            gDirectState.rt_requested.load(std::memory_order_relaxed) &&
                (obtained.device_flags & NativeAdrenoDeviceRaytracing) != 0,
            std::memory_order_release);
        gDirectState.available.store(true, std::memory_order_release);
    }

private:
    template<typename Function> Function symbol(const char *name)
    {
        return icd_ ? reinterpret_cast<Function>(dlsym(icd_, name)) : nullptr;
    }
    void *icd_ = nullptr;
    decltype(&piano_gpu_cancel_direct_probe) cancel_ = nullptr;
    bool prepared_ = false;
};

static void prepareDirectOpen(std::optional<DirectOpen>& open, const char *loader)
{
    const bool compute = direct::NBDirectComputeEngine::compute_requested();
    const bool rt = direct::NBDirectComputeEngine::raytracing_requested();
    {
        std::lock_guard lock(gDirectState.mutex);
        gDirectState.compute.store(compute, std::memory_order_release);
        gDirectState.rt_requested.store(rt, std::memory_order_release);
        gDirectState.session_error[0] = '\0';
    }
    registerDirectFailureStatsIfEnabled();
    if (loader && (compute || rt))
        open.emplace(loader);
}
