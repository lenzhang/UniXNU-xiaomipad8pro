/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoDirectShared.h"
#include "NBDirectComputeEngine.hpp"
#include "render/DirectRenderC.h"

#include <optional>

namespace direct = piano::a830;

extern "C" int nmb_compute_direct(NmbEncoder *, uintptr_t,
                                  bool (*)(uintptr_t), void (*)(uintptr_t));
extern "C" size_t nmb_function_constant_size(uint64_t);
extern "C" uint64_t nmb_buffer_direct_address(const NmbBuffer *);
extern "C" uint64_t nmb_texture_direct_image(const NmbTexture *);
extern "C" id native_bridge_metal_open_direct(io_service_t, uint64_t);

static direct::NBDirectComputeEngine *gDirect;
static bool gDirectCompute, gDirectRT;
static NativeAdrenoDirectSession gDirectSession;
static decltype(&piano_gpu_direct_image) gDirectImage;
static io_service_t gDirectService;

extern "C" void native_bridge_metal_direct_service(io_service_t service)
{
    gDirectService = service;
}

extern "C" bool native_bridge_metal_direct_session(NativeAdrenoDirectSession *out)
{
    if (!out || !gDirect)
        return false;
    *out = gDirectSession;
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
        if (!prepared_)
            return;
        const auto connection = symbol<decltype(&piano_gpu_connection)>("piano_gpu_connection");
        const auto session = symbol<decltype(&piano_gpu_direct_session)>("piano_gpu_direct_session");
        const auto reserve = symbol<decltype(&darwin_direct_window_reserve)>("darwin_direct_window_reserve");
        NativeAdrenoDirectSession obtained{};
        if (!connection || !session || !reserve || !session(&obtained) ||
            !obtained.connection || connection() != obtained.connection ||
            reserve(obtained.direct_base, obtained.direct_bytes) != kIOReturnSuccess)
            return;
        try {
            auto engine = direct::NBDirectComputeEngine::create_if_enabled(
                obtained.connection, {obtained.direct_base, obtained.direct_bytes});
            if (!engine)
                return;
            gDirectSession = obtained;
            gDirectImage = symbol<decltype(&piano_gpu_direct_image)>("piano_gpu_direct_image");
            gDirectRT = gDirectRT && engine->supports_raytracing();
            // The frontend and its Rust device are process singletons.
            gDirect = engine.release();
        } catch (const std::exception& error) {
            fprintf(stderr, "native-metal: direct GPU session unavailable: %s\n", error.what());
        }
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
    gDirectCompute = direct::NBDirectComputeEngine::compute_requested();
    gDirectRT = direct::NBDirectComputeEngine::raytracing_requested();
    if (loader && (gDirectCompute || gDirectRT))
        open.emplace(loader);
}
