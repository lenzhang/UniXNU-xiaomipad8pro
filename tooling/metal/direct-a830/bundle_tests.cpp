/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "NBDirectComputeEngine.hpp"
#include "NativeAdrenoDirectShared.h"
#include "direct_defaults.h"
#include "gb71_fixture.hpp"
#include "texture.hpp"
#include "mock.hpp"

#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace direct = piano::a830;
using namespace piano::a830;
using namespace piano::a830::gb71;

static void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// Stand-ins for the bridge's objects. Their buffers and images live in the
// mock KMD's legacy IOVA range, not in the native arena.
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
    bool allow_native = true;

    void finish()
    {
        for (const auto& step : steps)
            require(step(), "ordered command buffer step failed");
        steps.clear();
    }
};

static int nmb_compute_direct(NmbEncoder *encoder, uintptr_t context,
                              bool (*run)(uintptr_t), void (*release)(uintptr_t))
{
    auto lease = std::shared_ptr<NmbEncoder::Lease>(new NmbEncoder::Lease{context, run, release});
    if (!encoder->allow_native)
        return 0;
    encoder->steps.emplace_back([lease] { return lease->run(lease->context); });
    ++encoder->native_steps;
    return 1;
}

static uint64_t nmb_buffer_direct_address(const NmbBuffer *buffer) { return buffer->buffer.gpu_address(); }
static uint64_t nmb_texture_direct_image(const NmbTexture *texture) { return reinterpret_cast<uint64_t>(texture); }
static NSData *functionBitcode(NBFunction *) { return nil; }
static bool directImage(uint64_t raw, NativeAdrenoDirectImage *out)
{
    if (!raw)
        return false;
    *out = reinterpret_cast<const NmbTexture *>(raw)->image;
    return true;
}
static auto gDirectImage = directImage;
static NBDirectComputeEngine *gDirect;
static bool gDirectCompute = true, gDirectRT = true;
static std::mutex gLazyLock;
static std::atomic<bool> gLazyMode{false}, gLazyAvailable{false};
static bool gLazyAttempted = false;
static std::atomic<NBDirectComputeEngine *> gLazyEngine{nullptr};
static std::function<std::unique_ptr<NBDirectComputeEngine>()> gLazyFactory;
static std::unique_ptr<NBDirectComputeEngine> gLazyOwned;

static NBDirectComputeEngine *directEngine()
{
    if (!gLazyMode.load(std::memory_order_acquire))
        return gDirect;
    if (auto *existing = gLazyEngine.load(std::memory_order_acquire))
        return existing;
    if (!gLazyAvailable.load(std::memory_order_acquire))
        return nullptr;
    std::lock_guard lock(gLazyLock);
    if (auto *existing = gLazyEngine.load(std::memory_order_relaxed))
        return existing;
    if (gLazyAttempted || !gLazyFactory)
        return nullptr;
    gLazyAttempted = true;
    try {
        auto created = gLazyFactory();
        if (created) {
            auto *raw = created.get();
            gLazyOwned = std::move(created);
            gLazyEngine.store(raw, std::memory_order_release);
            return raw;
        }
    } catch (const std::exception&) {
    }
    gLazyAvailable.store(false, std::memory_order_release);
    return nullptr;
}

static bool directSessionAvailable()
{
    return gLazyMode.load(std::memory_order_acquire)
        ? gLazyAvailable.load(std::memory_order_acquire)
        : gDirect != nullptr;
}
static bool directComputeEnabled() { return gDirectCompute; }
static bool directRayTracing() { return directSessionAvailable() && gDirectRT; }
static bool directImageLookup(uint64_t raw, NativeAdrenoDirectImage *out)
{
    return gDirectImage && gDirectImage(raw, out);
}

#include "DirectCompute.inc"

struct Session {
    explicit Session(detail::MockOptions options = {})
    {
        io = detail::make_counting_mock(options, packets);
        require(io->query(NativeAdrenoMethodQuery, params) == kIOReturnSuccess, "mock BO parameters");
        require(io->query(NativeAdrenoMethodGetDeviceInfo, info) == kIOReturnSuccess, "mock device info");
        require(native_adreno_direct_partition(info.va_start, info.va_size, 16384, &base, &bytes),
                "split mock device info aperture");
        SharedTransport callbacks{io.get(),
            +[](void *context, unsigned method, const void *in, size_t in_bytes,
                void *out, size_t *out_bytes) {
                return static_cast<detail::Transport *>(context)->call(method, in, in_bytes, out, out_bytes);
            },
            +[](void *context, unsigned token, bool coherent, uintptr_t *address, size_t *bytes) {
                return static_cast<detail::Transport *>(context)->map_cpu(token, coherent, *address, *bytes);
            },
            +[](void *context, unsigned token, uintptr_t address) {
                return static_cast<detail::Transport *>(context)->unmap_cpu(token, address);
            },
            io};
        legacy = std::make_unique<Engine>(callbacks, IovaWindow{info.va_start, base - info.va_start});
        native = NBDirectComputeEngine::create_if_enabled(callbacks, {base, bytes});
        require(bool(native), "enable the native frontend with PIANO_METAL_DIRECT_COMPUTE=1");
        gDirect = native.get();
    }

    ~Session() { gDirect = nullptr; }

    NBBuffer *buffer(size_t length)
    {
        auto *object = [NBBuffer new];
        object->resource.buffer = legacy->allocate(length);
        return object;
    }

    NBTexture *texture(const ImageData& data)
    {
        auto layout = detail::image_layout(info.chip_id, data.format, data.width, data.height, 0,
                                          std::min(params.max_bo_bytes, base - info.va_start));
        NBTexture *object = [NBTexture new];
        const auto allocation = legacy->allocate(layout->layout.size);
        auto& resource = object->resource;
        resource.buffer = allocation;
        resource.image.address = allocation.gpu_address();
        resource.image.bytes = allocation.size();
        resource.image.width = data.width;
        resource.image.height = data.height;
        resource.image.row_bytes = layout->layout.pitch0;
        resource.image.writable = true;
        const auto sampled = detail::image_descriptor(*layout, allocation.gpu_address(), false);
        const auto storage = detail::image_descriptor(*layout, allocation.gpu_address(), true);
        std::ranges::copy(sampled, resource.image.sampled);
        std::ranges::copy(storage, resource.image.storage);
        MTLPixelFormat format;
        switch (data.format) {
        case PixelFormat::r16_float: format = MTLPixelFormatR16Float; break;
        case PixelFormat::r16_uint: format = MTLPixelFormatR16Uint; break;
        case PixelFormat::rg16_float: format = MTLPixelFormatRG16Float; break;
        case PixelFormat::rgba8_uint: format = MTLPixelFormatRGBA8Uint; break;
        case PixelFormat::r32_float: format = MTLPixelFormatR32Float; break;
        case PixelFormat::r32_uint: format = MTLPixelFormatR32Uint; break;
        default: throw std::logic_error("unexpected fixture texture format");
        }
        resource.image.metal_format = uint32_t(format);
        object.descriptor = {format, data.width, data.height};
        return object;
    }

    uint64_t base = 0, bytes = 0;
    NativeAdrenoAbiParams params{};
    NativeAdrenoAbiDeviceInfo info{};
    detail::MockPm4Stats packets;
    std::shared_ptr<detail::Transport> io;
    std::unique_ptr<Engine> legacy;
    std::unique_ptr<NBDirectComputeEngine> native;
};

static NBComputePipeline *pipeline(NSData *air, const Step& step)
{
    auto *function = [NBFunction new];
    function.library = [NBLibrary new];
    function.library.rawAir = air;
    function.functionType = MTLFunctionTypeKernel;
    function.name = @(step.entry);
    std::vector<DirectConstant> constants;
    for (const auto& value : step.constants)
        constants.push_back({value.index, value.metal_data_type, std::string(value.name),
                             {value.bytes.begin(), value.bytes.end()}});
    function.directConstants = std::move(constants);
    auto *state = [NBComputePipeline new];
    state.directSource = directPipeline(function);
    return state;
}

static std::array<uint64_t, 3> dispatch_size(direct::Size size) { return {size[0], size[1], size[2]}; }

static void verify_routing(const Fixture& fixture, NSData *air, bool image_dependency = false)
{
    size_t dispatched = 0;
    using Trace = std::pair<const Fixture&, size_t&>;
    Trace trace{fixture, dispatched};
    Session session({.context = &trace, .complete = +[](void *context, const detail::MockDispatch& pm4) {
        auto& [fixture, count] = *static_cast<Trace *>(context);
        const auto& step = fixture.steps.at(count++);
        require(pm4.local == step.local && pm4.groups == step.groups, "routed native dispatch dimensions");
        require(pm4.dependency_barrier == step.dependency, "routed native dispatch UCHE dependency");
        for (unsigned slot = 0; slot < step.buffers.size(); ++slot)
            if (step.buffers[slot] >= 0)
                require(pm4.arguments[slot].bytes.size() == fixture.buffers[step.buffers[slot]].size(),
                        "routed native buffer range");
        require(pm4.images.size() >= step.textures.size(), "routed native texture descriptors");
    }});
    NSMutableArray<NBBuffer *> *buffers = [NSMutableArray array];
    std::optional<Heap> heap;
    constexpr size_t stride = 16 * 1024;
    if (fixture.heap)
        heap = session.legacy->allocate_heap(fixture.buffers.size() * stride);
    for (size_t i = 0; i < fixture.buffers.size(); ++i) {
        auto *object = [NBBuffer new];
        const auto& data = fixture.buffers[i];
        object->resource.buffer = heap ? heap->new_buffer(data.alias.value_or(i) * stride, data.size())
                                       : session.legacy->allocate(data.size());
        std::ranges::copy(data.initial, object->resource.buffer.contents().begin());
        [buffers addObject:object];
    }
    NSMutableArray<NBTexture *> *textures = [NSMutableArray array];
    for (const auto& image : fixture.images)
        [textures addObject:session.texture(image)];

    NmbEncoder ordered;
    DirectEncoder native;
    for (const auto& step : fixture.steps) {
        native.pipeline = pipeline(air, step);
        native.buffers = {};
        native.textures = {};
        native.threadgroup = {};
        for (unsigned slot = 0; slot < step.buffers.size(); ++slot)
            if (step.buffers[slot] >= 0)
                native.buffers[slot].buffer = buffers[step.buffers[slot]];
        for (unsigned slot = 0; slot < step.textures.size(); ++slot)
            native.textures[slot] = textures[step.textures[slot]];
        for (const auto& amount : step.shared)
            native.threadgroup[amount.index] = amount.length;
        require(native.dispatch(&ordered, dispatch_size(step.groups), dispatch_size(step.local), false) == 1,
                "a GB7.1 dispatch fell back from the production frontend router");
    }
    require(ordered.native_steps == 1 && dispatched == 0, "native work did not stay batched until submit");
    ordered.finish();
    require(dispatched == fixture.steps.size(), "one fence did not retire every GB7.1 dispatch");
    // Env unset means the shipped default; the PM4 expectation follows the mode the engine resolved.
    const bool turnip = piano::a830::direct_defaults::resolve_uche_turnip(std::getenv("PIANO_DIRECT_UCHE_BARRIER"));
    const auto& pm4 = session.packets;
    const size_t dependencies = std::ranges::count(fixture.steps, true, &Step::dependency);
    require(pm4.ibs == 1 && pm4.flush == 1 && pm4.timestamps == 1, "missing IB epilogue");
    require(pm4.cche == (turnip ? dependencies : 0) &&
            pm4.invalidate == (turnip ? 0 : dependencies) &&
            pm4.clean == (turnip ? size_t(image_dependency) : dependencies), "wrong compute cache barrier");
    // One ME wait per barrier, behind its last WFI: the CP can leave a dispatch that others wait for.
    require(pm4.idle >= 2 * pm4.cche && pm4.me == pm4.idle - pm4.cche, "wrong stage waits");
}

static void verify_partition()
{
    Session session;
    const auto native = session.native->new_buffer(4096);
    const auto legacy = session.legacy->allocate(4096);
    require(native.gpu_address() >= session.base &&
            native.gpu_address() + native.size() <= session.base + session.bytes,
            "direct allocation left its window");
    require(legacy.gpu_address() + legacy.size() <= session.base, "legacy allocation hit the direct aperture");
    auto owner = std::make_shared<unsigned>(1);
    auto alias = session.native->borrow_buffer(legacy.gpu_address(), legacy.size(), owner);
    require(alias.gpu_address() == legacy.gpu_address() && alias.contents().empty(),
            "borrowing changed the GPU address or mapped a new CPU alias");
    auto lease = std::make_shared<unsigned>(2);
    std::weak_ptr<unsigned> held = lease;
    auto view = alias.borrowed_view(256, 1024, lease);
    auto sibling = alias.borrowed_view(256, 64, owner);
    require(view.gpu_address() == legacy.gpu_address() + 256 && view.size() == 1024 &&
            sibling.gpu_address() == view.gpu_address() && sibling.size() == 64 &&
            view.contents().empty(), "borrowed heap placement and extent");
    for (size_t offset : {size_t(1), size_t(4096), SIZE_MAX - 3}) {
        try {
            (void)alias.borrowed_view(offset, 4, lease);
            throw std::runtime_error("accepted invalid borrowed heap placement");
        } catch (const std::invalid_argument&) {}
    }
    lease.reset();
    require(!held.expired(), "heap view lost its lease");
    view = {};
    require(held.expired(), "sibling or root retained a returned heap lease");
    for (uint64_t bad : {session.base - 4, session.base, UINT64_MAX - 3, session.info.va_start - 4}) {
        try {
            (void)session.native->borrow_buffer(bad, 8, owner);
            throw std::runtime_error("accepted an address outside the legacy window");
        } catch (const std::invalid_argument&) {
        }
    }
    uint64_t base, bytes;
    require(!native_adreno_direct_partition(UINT64_MAX - 16383, 32768, 16384, &base, &bytes),
            "accepted an overflowing VA window");
    require(!native_adreno_direct_partition(32768, 16384, 16384, &base, &bytes),
            "accepted a window too small for the aligned reservation");
    require(native_adreno_direct_partition(36864, 98304, 16384, &base, &bytes) &&
            base % 16384 == 0 && base + bytes == 36864 + 98304,
            "subdividing a 4 KiB-aligned client aperture lost its tail");
}

static void verify_mixed(NSData *air)
{
    unsigned retired = 0;
    Session session({.context = &retired, .complete = +[](void *context, const detail::MockDispatch& dispatch) {
        auto& completed = *static_cast<unsigned *>(context);
        require(dispatch.dependency_barrier == (completed == 1), "native/legacy dependency barrier");
        uint32_t input = 0;
        memcpy(&input, dispatch.arguments[0].bytes.data(), sizeof(input));
        ++input;
        memcpy(dispatch.arguments[1].bytes.data(), &input, sizeof(input));
        ++completed;
    }});
    auto *source = session.buffer(64), *middle = session.buffer(64), *end = session.buffer(64);
    auto at = [](NBBuffer *buffer) { return reinterpret_cast<uint32_t *>(buffer->resource.buffer.contents().data()); };
    *at(source) = 10;
    const auto fixture = make_fixture("background-blur");
    const auto& first = fixture.steps.front();
    auto *state = pipeline(air, first);
    auto *fallback = [NBComputePipeline new];
    NmbEncoder ordered;
    DirectEncoder native;
    auto *parameters = session.buffer(fixture.buffers[5].size());
    std::ranges::copy(fixture.buffers[5].initial, parameters->resource.buffer.contents().begin());
    native.buffers[4].buffer = parameters;
    auto encode = [&](NBComputePipeline *kernel, NBBuffer *in, NBBuffer *out) {
        native.pipeline = kernel;
        native.buffers[0].buffer = in;
        native.buffers[1].buffer = out;
        return native.dispatch(&ordered, dispatch_size(first.groups), dispatch_size(first.local), false);
    };
    require(encode(state, source, middle) == 1, "native prefix");
    require(encode(state, middle, end) == 1, "native dependency");
    require(encode(fallback, end, middle) == 0, "archive pipeline must reach Turnip");
    native.batch.reset();
    ordered.steps.emplace_back([=, &retired] {
        require(retired == 2 && *at(end) == 12, "legacy compute saw unretired native data");
        *at(middle) = *at(end) * 2;
        return true;
    });
    ordered.steps.emplace_back([=] {
        require(*at(middle) == 24, "blit saw stale fallback output");
        memcpy(at(source), at(middle), 64);
        return true;
    });
    ordered.allow_native = false;
    require(encode(state, source, end) == 0, "unavailable host step must fall back");
    ordered.allow_native = true;
    require(encode(state, source, end) == 1, "native suffix");
    require(ordered.native_steps == 2 && retired == 0 && *at(source) == 10, "mixed work ran before commit");
    ordered.finish();
    require(retired == 3 && *at(end) == 25 && *at(source) == 24, "mixed buffer content was corrupted");
}

static void verify_lazy(NSData *air)
{
    const auto fixture = make_fixture("background-blur");
    const auto& step = fixture.steps.front();

    auto run_cycle = [&](bool fail_create, bool concurrent) {
        detail::MockLedger ledger{};
        std::atomic<unsigned> created{0}, retired{0}, direct_allocs{0}, direct_frees{0};
        detail::MockPm4Stats packets{};
        auto io = detail::make_counting_mock({
            .context = &retired,
            .complete = +[](void *ctx, const detail::MockDispatch&) {
                ++*static_cast<std::atomic<unsigned> *>(ctx);
            },
            .ledger = &ledger,
        }, packets);
        NativeAdrenoAbiDeviceInfo info{};
        require(io->query(NativeAdrenoMethodGetDeviceInfo, info) == kIOReturnSuccess, "lazy device info");
        uint64_t base = 0, bytes = 0;
        require(native_adreno_direct_partition(info.va_start, info.va_size, 16384, &base, &bytes),
                "lazy VA partition");
        SharedTransport legacyCb{io.get(),
            +[](void *ctx, unsigned m, const void *in, size_t n, void *out, size_t *on) {
                return static_cast<detail::Transport *>(ctx)->call(m, in, n, out, on);
            },
            +[](void *ctx, unsigned t, bool c, uintptr_t *a, size_t *n) {
                return static_cast<detail::Transport *>(ctx)->map_cpu(t, c, *a, *n);
            },
            +[](void *ctx, unsigned t, uintptr_t a) {
                return static_cast<detail::Transport *>(ctx)->unmap_cpu(t, a);
            }, io};
        auto legacy = std::make_unique<Engine>(legacyCb, IovaWindow{info.va_start, base - info.va_start});

        struct DirectCtx {
            std::shared_ptr<detail::Transport> io;
            std::atomic<unsigned> *allocs, *frees;
        };
        auto directCtx = std::make_shared<DirectCtx>(DirectCtx{io, &direct_allocs, &direct_frees});
        SharedTransport directCb{directCtx.get(),
            +[](void *ptr, unsigned m, const void *in, size_t n, void *out, size_t *on) {
                auto *c = static_cast<DirectCtx *>(ptr);
                auto s = c->io->call(m, in, n, out, on);
                if (s == kIOReturnSuccess && m == NativeAdrenoMethodBoAlloc)
                    ++*c->allocs;
                if (s == kIOReturnSuccess && m == NativeAdrenoMethodBoFree)
                    ++*c->frees;
                return s;
            },
            +[](void *ptr, unsigned t, bool coh, uintptr_t *a, size_t *n) {
                return static_cast<DirectCtx *>(ptr)->io->map_cpu(t, coh, *a, *n);
            },
            +[](void *ptr, unsigned t, uintptr_t a) {
                return static_cast<DirectCtx *>(ptr)->io->unmap_cpu(t, a);
            }, directCtx};

        {
            std::lock_guard lock(gLazyLock);
            gLazyOwned.reset();
            gLazyEngine.store(nullptr, std::memory_order_release);
            gLazyAttempted = false;
            gLazyFactory = [&, directCb, base, bytes]() -> std::unique_ptr<NBDirectComputeEngine> {
                ++created;
                if (fail_create)
                    throw std::runtime_error("simulated lazy failure");
                return NBDirectComputeEngine::create_if_enabled(directCb, {base, bytes});
            };
            gLazyAvailable.store(true, std::memory_order_release);
            gLazyMode.store(true, std::memory_order_release);
        }

        // Open + non-compute work: zero Direct BOs and no engine.
        require(created == 0 && direct_allocs == 0 && gLazyEngine.load() == nullptr,
                "lazy session created engine before compute");
        @autoreleasepool {
            NSMutableArray<NBBuffer *> *buffers = [NSMutableArray array];
            for (const auto& input : fixture.buffers) {
                auto *obj = [NBBuffer new];
                obj->resource.buffer = legacy->allocate(input.size());
                std::ranges::copy(input.initial, obj->resource.buffer.contents().begin());
                [buffers addObject:obj];
            }
            require(created == 0 && direct_allocs == 0, "legacy buffer allocation created Direct engine");

            auto make_work = [&](DirectEncoder& enc, NBComputePipeline *p) {
                enc.pipeline = p;
                for (unsigned slot = 0; slot < step.buffers.size(); ++slot)
                    if (step.buffers[slot] >= 0)
                        enc.buffers[slot].buffer = buffers[step.buffers[slot]];
                for (const auto& amount : step.shared)
                    enc.threadgroup[amount.index] = amount.length;
            };

            if (concurrent) {
                auto *p1 = pipeline(air, step);
                auto *p2 = pipeline(air, step);
                std::barrier start(2);
                std::atomic<int> r1{0}, r2{0};
                NmbEncoder o1, o2;
                auto worker = [&](NBComputePipeline *p, NmbEncoder& o, std::atomic<int>& r) {
                    @autoreleasepool {
                        DirectEncoder d;
                        make_work(d, p);
                        start.arrive_and_wait();
                        r.store(d.dispatch(&o, dispatch_size(step.groups), dispatch_size(step.local), false),
                                std::memory_order_release);
                    }
                };
                std::thread t1(worker, p1, std::ref(o1), std::ref(r1));
                std::thread t2(worker, p2, std::ref(o2), std::ref(r2));
                t1.join();
                t2.join();
                require(created == 1 && r1 == 1 && r2 == 1, "concurrent lazy dispatches failed");
                o1.finish();
                o2.finish();
                require(retired == 2, "concurrent lazy dispatches did not retire");
            } else {
                auto *p = pipeline(air, step);
                NmbEncoder ordered;
                for (unsigned i = 0; i < 6; ++i) {
                    DirectEncoder d;
                    make_work(d, p);
                    const int route = d.dispatch(&ordered, dispatch_size(step.groups),
                                                 dispatch_size(step.local), false);
                    require(route == (fail_create ? 0 : 1), "unexpected lazy dispatch route");
                    require(created == 1, "lazy engine creation attempted more than once");
                }
                if (!fail_create) {
                    ordered.finish();
                    require(retired == 6, "lazy dispatches did not retire");
                } else {
                    require(ordered.native_steps == 0 && !directSessionAvailable(),
                            "failed lazy create did not stay disabled");
                }
            }
        }

        // Release engine and legacy device: all mock counters balance.
        {
            std::lock_guard lock(gLazyLock);
            gLazyMode.store(false, std::memory_order_release);
            gLazyAvailable.store(false, std::memory_order_release);
            gLazyEngine.store(nullptr, std::memory_order_release);
            gLazyFactory = nullptr;
            gLazyOwned.reset();
        }
        legacy.reset();
        require(direct_allocs == direct_frees && ledger.objects == 0 &&
                ledger.leases == 0 && ledger.cpu_maps == 0 && ledger.misuse == 0,
                "lazy release left leaked Direct BOs or leases");
    };

    run_cycle(false, false);
    run_cycle(true, false);
    for (unsigned i = 0; i < 16; ++i)
        run_cycle(false, true);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        try {
            require(argc == 3, "usage: bundle-tests fixture metallib");
            const std::string_view test = argv[1];
            NSData *air = [NSData dataWithContentsOfFile:@(argv[2])];
            require(air.length > 0, "missing GB7.1 metallib");
            if (test == "partition")
                verify_partition();
            else if (test == "mixed")
                verify_mixed(air);
            else if (test == "lazy")
                verify_lazy(air);
            else {
                auto fixture = make_fixture(test);
                verify_routing(fixture, air);
                if (test == "horizon-detection") {
                    // Preserve a pending image store across an independent
                    // buffer launch, then read the destination as a texture.
                    auto consume = fixture.steps.front();
                    std::swap(consume.textures[0], consume.textures[1]);
                    consume.dependency = true;
                    fixture.steps = {fixture.steps.front(), fixture.steps.back(), consume};
                    verify_routing(fixture, air, true);
                }
            }
            return 0;
        } catch (const std::exception& failure) {
            std::cerr << failure.what() << '\n';
            return 1;
        }
    }
}
