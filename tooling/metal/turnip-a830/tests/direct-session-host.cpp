/* SPDX-License-Identifier: MIT */
#include "NBDirectComputeEngine.hpp"
#include "NativeAdrenoDirectShared.h"
#include "transport.hpp"

#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <vulkan/vulkan.h>

#ifndef PIANO_HOST_INTERPOSER
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "gb71_fixture.hpp"
#include "spirv_file.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

using namespace piano::a830;

constexpr io_service_t service_port = 0x1000;
constexpr io_connect_t connection_port = 0x2000;
enum class HostFault { none, wait_timeout, wait_error, submit_reply };
struct FakeKernel {
    std::atomic<unsigned> opens{0}, closes{0};
    std::atomic<unsigned> open_attempts{0}, direct_loads{0}, waits{0};
    std::atomic<HostFault> fault{HostFault::none};
    std::atomic<unsigned> legacy_submits{0}, native_submits{0}, native_dispatches{0}, direct_maps{0};
    std::atomic<uint64_t> last_legacy{0}, last_native{0};
    uint64_t va_start = 0, va_size = 0;
    std::vector<NativeAdrenoAbiBoMap> maps;
};

#ifdef PIANO_HOST_INTERPOSER
namespace {
constexpr uint32_t tunnel_magic = 0x4e544e4c;
constexpr uint32_t tunnel_selector = 17;
// The interposed IOKit entry points stay live through process exit. Turnip's
// idle trim timer can unmap a BO after the C++ static destructors have run.
// Keep the simulated kernel, its lock and its backing transport alive together.
[[clang::no_destroy]] FakeKernel test;
[[clang::no_destroy]] std::mutex kernel_lock;
uint64_t direct_base, last_fence;
bool bundle_mode;
[[clang::no_destroy]] std::shared_ptr<detail::Transport> transport;

io_service_t get_matching_service(mach_port_t main_port, CFDictionaryRef matching)
{
    const auto provider = matching ? CFDictionaryGetValue(matching, CFSTR(kIOProviderClassKey)) : nullptr;
    const auto name = matching ? CFDictionaryGetValue(matching, CFSTR(kIONameMatchKey)) : nullptr;
    if ((provider && CFEqual(provider, CFSTR("PianoHostFakeAdreno"))) ||
        (name && CFEqual(name, CFSTR("NativeAdrenoGpu")))) {
        CFRelease(matching);
        return service_port;
    }
    return IOServiceGetMatchingService(main_port, matching);
}

kern_return_t open_service(io_service_t service, task_port_t owner, uint32_t type, io_connect_t *out)
{
    if (service != service_port)
        return type == NativeAdrenoPluginOpenType ? kIOReturnBadArgument : IOServiceOpen(service, owner, type, out);
    ++test.open_attempts;
    std::lock_guard guard(kernel_lock);
    if (type != NativeAdrenoPluginOpenType || !out || test.opens != test.closes)
        return kIOReturnBadArgument;
    ++test.opens;
    *out = connection_port;
    return kIOReturnSuccess;
}

kern_return_t close_service(io_connect_t connection)
{
    if (connection != connection_port)
        return IOServiceClose(connection);
    std::lock_guard guard(kernel_lock);
    if (test.closes == test.opens)
        return kIOReturnBadArgument;
    ++test.closes;
    return kIOReturnSuccess;
}

kern_return_t retain_service(io_object_t service)
{
    return service == service_port ? kIOReturnSuccess : IOObjectRetain(service);
}

kern_return_t release_service(io_object_t service)
{
    return service == service_port ? kIOReturnSuccess : IOObjectRelease(service);
}

kern_return_t call(io_connect_t connection, uint32_t selector, const void *input, size_t length,
                   void *output, size_t *out_length)
{
    if (connection != connection_port)
        return IOConnectCallStructMethod(connection, selector, input, length, output, out_length);
    if (selector != tunnel_selector || length < 8)
        return kIOReturnBadArgument;
    uint32_t header[2];
    std::memcpy(header, input, sizeof(header));
    if (header[0] != tunnel_magic)
        return kIOReturnBadArgument;
    if (header[1] == UINT32_MAX)
        return kIOReturnSuccess;
    std::lock_guard guard(kernel_lock);
    const auto method = header[1];
    const void *payload = static_cast<const char *>(input) + sizeof(header);
    if (method == NativeAdrenoMethodWaitFence) {
        ++test.waits;
        if (test.fault == HostFault::wait_timeout)
            return kIOReturnTimeout;
        if (test.fault == HostFault::wait_error)
            return kIOReturnIOError;
    }
    if (bundle_mode && method == NativeAdrenoMethodSubmitJob) {
        NativeAdrenoAbiSubmitJob head{};
        uint64_t pins_offset = 0;
        if (!NativeAdrenoSubmitJobLayout(payload, length - sizeof(header), head, pins_offset) || !output || !out_length ||
            *out_length < sizeof(NativeAdrenoAbiSubmitReply))
            return kIOReturnBadArgument;
        NativeAdrenoSubmitCommands commands;
        NativeAdrenoDecodeSubmitJob(payload, head, commands);
        if (commands.buffers[0].iova >= direct_base) {
            // Decode and retire native PM4 through the same mock as the library's
            // tests. Turnip's PM4 gets a simulated fence so the real Metal
            // command-buffer scheduler is exercised independently of rendering.
            NativeAdrenoAbiSubmitReply reply{};
            size_t reply_bytes = sizeof(reply);
            const auto status = transport->call(method, payload, length - sizeof(header), &reply, &reply_bytes);
            if (status != kIOReturnSuccess)
                return status;
            const auto retired = transport->send(NativeAdrenoMethodWaitFence, NativeAdrenoAbiWaitFence{reply.fence, UINT64_C(1000000000)});
            if (retired != kIOReturnSuccess)
                return retired;
            ++test.native_submits;
            test.last_native = last_fence + 1;
        } else {
            ++test.legacy_submits;
            test.last_legacy = last_fence + 1;
        }
        const NativeAdrenoAbiSubmitReply reply{++last_fence};
        memcpy(output, &reply, sizeof(reply));
        *out_length = sizeof(reply);
        return kIOReturnSuccess;
    }
    if (bundle_mode && method == NativeAdrenoMethodWaitFence)
        return kIOReturnSuccess;
    if (bundle_mode && method == NativeAdrenoMethodGetTimestamp && output && out_length &&
        *out_length >= sizeof(NativeAdrenoAbiTimestamp)) {
        const NativeAdrenoAbiTimestamp ticks{clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 52};
        memcpy(output, &ticks, sizeof(ticks));
        *out_length = sizeof(ticks);
        return kIOReturnSuccess;
    }
    const auto status = transport->call(method, payload, length - sizeof(header), output, out_length);
    if (status == kIOReturnSuccess && method == NativeAdrenoMethodSubmitJob &&
        test.fault == HostFault::submit_reply)
        *out_length = 0;
    if (status == kIOReturnSuccess && method == NativeAdrenoMethodGetDeviceInfo) {
        auto *info = static_cast<NativeAdrenoAbiDeviceInfo *>(output);
        info->gmem_bytes = 2 << 20;
        info->gmem_base = 0x100000;
        test.va_start = info->va_start;
        test.va_size = info->va_size;
        uint64_t bytes = 0;
        if (!native_adreno_direct_partition(info->va_start, info->va_size, getpagesize(), &direct_base, &bytes))
            return kIOReturnBadArgument;
    }
    if (status == kIOReturnSuccess && method == NativeAdrenoMethodBoMap) {
        NativeAdrenoAbiBoMap mapped{};
        std::memcpy(&mapped, payload, sizeof(mapped));
        if (direct_base && mapped.iova >= direct_base)
            ++test.direct_maps;
        test.maps.push_back(mapped);
    }
    return status;
}

kern_return_t map_cpu(io_connect_t connection, uint32_t token, task_port_t owner,
                      mach_vm_address_t *address, mach_vm_size_t *bytes, IOOptionBits options)
{
    if (connection != connection_port)
        return IOConnectMapMemory64(connection, token, owner, address, bytes, options);
    uintptr_t result = 0;
    size_t size = *bytes;
    const auto status = transport->map_cpu(token, (options & kIOMapCacheMask) == kIOMapCopybackCache, result, size);
    *address = result;
    *bytes = size;
    return status;
}

kern_return_t unmap_cpu(io_connect_t connection, uint32_t token, task_port_t owner, mach_vm_address_t address)
{
    return connection == connection_port ? transport->unmap_cpu(token, address) :
           IOConnectUnmapMemory64(connection, token, owner, address);
}

void *load_image(const char *path, int flags)
{
    if (path && (flags & RTLD_FIRST) && (flags & RTLD_NOW) &&
        std::string_view(path).ends_with("/libvulkan_freedreno.dylib"))
        ++test.direct_loads;
    return dlopen(path, flags);
}

} // namespace

extern "C" FakeKernel *piano_host_fake_kernel(bool bundle)
{
    bundle_mode = bundle;
    transport = detail::make_mock({.context = &test,
        .complete = +[](void *context, const detail::MockDispatch&) {
            ++static_cast<FakeKernel *>(context)->native_dispatches;
        }});
    return &test;
}

#define HOST_INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const struct { const void *test, *system; } interpose_##original = { \
        reinterpret_cast<const void *>(&replacement), reinterpret_cast<const void *>(&original) \
    };

HOST_INTERPOSE(get_matching_service, IOServiceGetMatchingService)
HOST_INTERPOSE(open_service, IOServiceOpen)
HOST_INTERPOSE(close_service, IOServiceClose)
HOST_INTERPOSE(retain_service, IOObjectRetain)
HOST_INTERPOSE(release_service, IOObjectRelease)
HOST_INTERPOSE(call, IOConnectCallStructMethod)
HOST_INTERPOSE(map_cpu, IOConnectMapMemory64)
HOST_INTERPOSE(unmap_cpu, IOConnectUnmapMemory64)
HOST_INTERPOSE(load_image, dlopen)
#else
namespace {
void require(bool condition, const char *reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

template<class Fn> Fn symbol(void *image, const char *name)
{
    const auto function = reinterpret_cast<Fn>(dlsym(image, name));
    require(function != nullptr, name);
    return function;
}

template<class Fn> Fn vk_proc(PFN_vkGetInstanceProcAddr get, VkInstance instance, const char *name)
{
    const auto function = reinterpret_cast<Fn>(get(instance, name));
    require(function != nullptr, name);
    return function;
}

template<class Create> void require_slot_refusal(Create create)
{
    try {
        create();
    } catch (const std::logic_error&) {
        return;
    }
    throw std::runtime_error("a second direct engine claimed the connection slot");
}

void verify_connection_slot(FakeKernel& test)
{
    const auto raw_owned = [] { return std::make_unique<Engine>(Backend::iokit); };
    const auto metal_owned = [] { return NBDirectComputeEngine::create_if_enabled(); };
    {
        auto engine = raw_owned();
        require_slot_refusal(metal_owned);
        require_slot_refusal([] { return Engine(connection_port, {0, 0}); });
        require(test.open_attempts == 1, "second owned engine called IOServiceOpen");
    }
    {
        auto engine = metal_owned();
        require(bool(engine), "Metal owned engine failed to claim a released slot");
        require_slot_refusal(raw_owned);
    }
    require(test.opens == 2 && test.closes == 2, "owned connection slot was not released after close");

    // Exercise contention through the two public owned entry points, holding
    // the winner's connection through both construction attempts.
    std::barrier attempts(2);
    std::atomic<unsigned> winners{0}, refusals{0}, errors{0};
    const auto contend = [&](auto create) {
        decltype(create()) engine;
        attempts.arrive_and_wait();
        try {
            engine = create();
            if (engine)
                ++winners;
        } catch (const std::logic_error&) {
            ++refusals;
        } catch (const std::exception&) {
            ++errors;
        }
        attempts.arrive_and_wait();
    };
    std::thread first(contend, raw_owned);
    std::thread second(contend, metal_owned);
    first.join();
    second.join();
    require(winners == 1 && refusals == 1 && errors == 0 && test.open_attempts == 3 && test.closes == 3,
            "concurrent owned constructors issued more than one IOServiceOpen");

    io_connect_t connection = IO_OBJECT_NULL;
    require(IOServiceOpen(service_port, mach_task_self(), NativeAdrenoPluginOpenType, &connection) == kIOReturnSuccess,
            "fixture could not open a connection for the borrower");
    IovaWindow aperture{};
    require(native_adreno_direct_partition(test.va_start, test.va_size, getpagesize(),
                                           &aperture.base, &aperture.bytes), "fixture VA partition");
    const auto raw_borrowed = [&] { return std::make_unique<Engine>(connection, aperture); };
    const auto metal_borrowed = [&] { return NBDirectComputeEngine::create_if_enabled(connection, aperture); };
    winners = refusals = errors = 0;
    std::thread third(contend, raw_borrowed);
    std::thread fourth(contend, metal_borrowed);
    third.join();
    fourth.join();
    require(winners == 1 && refusals == 1 && errors == 0 && test.open_attempts == 4,
            "concurrent borrowed constructors did not share the connection slot");
    {
        auto engine = metal_borrowed();
        require(bool(engine), "Metal borrowed engine failed to claim a released slot");
        require_slot_refusal(raw_owned);
        require_slot_refusal(metal_owned);
        require_slot_refusal(raw_borrowed);
        require(test.open_attempts == 4 && test.closes == 3, "borrower opened or closed the owner's session");
    }
    require(IOServiceClose(connection) == kIOReturnSuccess, "fixture could not close the borrowed connection");
    std::cout << "Direct connection slot: sequential and concurrent owned/borrowed entry points passed\n";
}

Fence submit_with_fault(Engine& engine, const Pipeline& program, const std::array<Binding, 3>& buffers,
                        HostFault fault)
{
    Fence fence;
    bool submit_failed = false;
    try {
        fence = engine.dispatch(program, buffers, {1, 1, 1});
    } catch (const std::runtime_error&) {
        submit_failed = true;
    }
    require(submit_failed == (fault == HostFault::submit_reply), "unexpected submit result");
    return fence;
}

void wait_with_fault(Engine& engine, Fence fence, HostFault fault)
{
    if (fault == HostFault::wait_timeout)
        require(!engine.wait(fence, std::chrono::nanoseconds(1)), "fixture fence failed to time out");
    if (fault == HostFault::wait_error) {
        bool wait_failed = false;
        try {
            engine.wait(fence);
        } catch (const std::runtime_error&) {
            wait_failed = true;
        }
        require(wait_failed, "fixture did not propagate the wait transport error");
    }
}

void verify_owned_abandon(FakeKernel& test, const char *spirv, HostFault fault, std::string_view scenario)
{
    unsigned before_wait = 0;
    {
        Engine engine(Backend::iokit);
        const std::array buffers{
            Binding{0, engine.allocate(4096), 0, 4096},
            Binding{1, engine.allocate(4096), 0, 4096},
            Binding{2, engine.allocate(4096), 0, 4096},
        };
        const auto program = engine.compile(read_spirv(spirv));
        test.fault = fault;
        const auto fence = submit_with_fault(engine, program, buffers, fault);
        before_wait = test.waits;
        wait_with_fault(engine, fence, fault);
    }
    require(test.opens == 1 && test.open_attempts == 1 && test.closes == 1,
            "abandoned owned transport did not close successfully");
    if (fault == HostFault::wait_timeout)
        require(test.waits >= before_wait + 2, "owned teardown did not encounter the outstanding timeout");
    if (fault == HostFault::wait_error)
        require(test.waits == before_wait + 1, "owned wait error was not injected");
    test.fault = HostFault::none;
    require_slot_refusal([] { return detail::make_iokit(true); });
    require_slot_refusal([] { return NBDirectComputeEngine::create_if_enabled(); });
    require_slot_refusal([] { return detail::borrow_iokit(connection_port); });
    require(test.open_attempts == 1, "reclaim after owned teardown called IOServiceOpen");
    std::cout << "Owned teardown " << scenario << ": clean close, all three reclaims refused, zero second IOServiceOpen calls\n";
}

void verify_owner_lifetime(FakeKernel& test, const NativeAdrenoDirectSession& session,
                           uint64_t legacy_address, const char *spirv, HostFault fault)
{
    const IovaWindow aperture{session.direct_base, session.direct_bytes};
    auto engine = std::make_unique<Engine>(session.connection, aperture);
    const auto commands = read_spirv(spirv);
    std::weak_ptr<int> first_owner, second_owner;
    Fence fence;
    test.fault = fault;
    {
        auto input_owner = std::make_shared<int>(1);
        auto output_owner = std::make_shared<int>(2);
        first_owner = input_owner;
        second_owner = output_owner;
        const std::array buffers{
            Binding{0, engine->borrow_buffer(legacy_address, 4096, input_owner), 0, 4096},
            Binding{1, engine->allocate(4096), 0, 4096},
            Binding{2, engine->borrow_buffer(legacy_address + 4096, 4096, output_owner), 0, 4096},
        };
        const auto program = engine->compile(commands);
        fence = submit_with_fault(*engine, program, buffers, fault);
    }
    require(first_owner.use_count() > 0 && second_owner.use_count() > 0,
            "pending work dropped the borrowed Metal owners");
    const unsigned before_wait = test.waits;
    wait_with_fault(*engine, fence, fault);
    engine.reset();
    if (fault == HostFault::none) {
        require(test.waits > before_wait && first_owner.expired() && second_owner.expired() &&
                piano_direct_connection() == IO_OBJECT_NULL, "retired work did not release the owners and slot");
        const Engine reclaimed(session.connection, aperture);
        std::cout << "Borrowed teardown: retired owners released and VA lease reclaimed\n";
        return;
    }
    require(first_owner.use_count() > 0 && second_owner.use_count() > 0 &&
            piano_direct_connection() == session.connection, "abandoned owners or borrowed connection were released");
    if (fault == HostFault::wait_timeout)
        require(test.waits >= before_wait + 2, "teardown did not encounter the outstanding timeout");
    require_slot_refusal([&] { return Engine(session.connection, aperture); });
    require_slot_refusal([&] { return Engine(Backend::iokit); });
    test.fault = HostFault::none;
    const char *reason = fault == HostFault::wait_timeout ? "timeout" :
                         fault == HostFault::wait_error ? "wait transport error" : "short submit reply";
    std::cout << "Borrowed teardown: " << reason << " kept both owners and poisoned the VA lease\n";
}
void verify_cycles_constants(FakeKernel& test, id<MTLDevice> device, id<MTLLibrary> library, bool direct)
{
    auto *values = [MTLFunctionConstantValues new];
    const int dummy = 0, use_sun_guiding = 2;
    const std::array<float, 4> background_sun{1.0f, 2.0f, 3.0f, 4.0f};
    [values setConstantValue:&dummy type:MTLDataTypeInt atIndex:0];
    [values setConstantValue:background_sun.data() type:MTLDataTypeFloat4 atIndex:1];
    [values setConstantValue:&use_sun_guiding type:MTLDataTypeInt atIndex:2];
    [values setConstantValue:&dummy type:MTLDataTypeInt withName:@"undeclared_name"];

    NSError *error = nil;
    id<MTLFunction> function = [library newFunctionWithName:@"cycles_constant_probe"
                                           constantValues:values error:&error];
    if (!function || error)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "specialize Cycles constants");
    auto *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function;
    descriptor.maxCallStackDepth = 1;
    id<MTLComputePipelineState> pipelines[2];
    pipelines[0] = [device newComputePipelineStateWithFunction:function error:&error];
    if (!pipelines[0] || error)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "build function pipeline");
    pipelines[1] = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone
                                                      reflection:nil error:&error];
    if (!pipelines[1] || error)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "build descriptor pipeline");

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> output = [device newBufferWithLength:64 * sizeof(uint32_t)
                                             options:MTLResourceStorageModeShared];
    require(queue && output, "allocate Cycles dispatch resources");
    for (id<MTLComputePipelineState> pipeline : pipelines) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        require(compute != nil, "create Cycles encoder");
        [compute setComputePipelineState:pipeline];
        [compute setBuffer:output offset:0 atIndex:0];
        [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [compute endEncoding];
        const unsigned legacy_before = test.legacy_submits;
        const unsigned native_before = test.native_submits;
        const unsigned dispatches_before = test.native_dispatches;
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted || commands.error)
            throw std::runtime_error(commands.error.localizedDescription.UTF8String ?: "Cycles dispatch failed");
        if (direct) {
            require(test.native_submits == native_before + 1 && test.native_dispatches == dispatches_before + 1,
                    "Cycles compute fell back from native PM4");
        } else {
            require(test.legacy_submits > legacy_before && test.native_submits == native_before &&
                    test.native_dispatches == dispatches_before, "Cycles compute did not submit through Turnip");
        }
    }

    // Use a float with the same width as the declared int to exercise the type check.
    const float wrong_type = 2.0f;
    [values setConstantValue:&wrong_type type:MTLDataTypeFloat atIndex:2];
    function = [library newFunctionWithName:@"cycles_constant_probe" constantValues:values error:&error];
    require(function && !error, "function should defer declared constant type validation to the pipeline");
    auto refused = [device newComputePipelineStateWithFunction:function error:&error];
    require(!refused && error && [error.localizedDescription containsString:@"FunctionConstantType"] &&
            [error.localizedDescription containsString:@"index: 2"], "function pipeline did not refuse the wrong type at index 2");
    descriptor.computeFunction = function;
    error = nil;
    refused = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone
                                                reflection:nil error:&error];
    require(!refused && error && [error.localizedDescription containsString:@"FunctionConstantType"] &&
            [error.localizedDescription containsString:@"index: 2"], "descriptor pipeline did not refuse the wrong type at index 2");
    std::cout << "Cycles " << (direct ? "Direct" : "Turnip")
              << ": 2/2 pipeline entry points dispatched, 2/2 wrong-type pipelines refused\n";
}

void verify_generic_private(FakeKernel& test, id<MTLDevice> device, id<MTLLibrary> library, bool shareable)
{
    NSError *error = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"generic_private"]
                                                          error:&error];
    if (!pipeline)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "create Generic AIR pipeline");
    id<MTLBuffer> output;
    if (shareable) {
        const auto page = size_t(getpagesize());
        void *bytes = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        require(bytes != MAP_FAILED, "allocate shareable host pages");
        const auto options = MTLResourceOptions(0x100000 | (MTLStorageModeShared << MTLResourceStorageModeShift));
        output = [device newBufferWithBytesNoCopy:bytes length:page options:options
                                     deallocator:^(void *pointer, NSUInteger length) { munmap(pointer, length); }];
        if (!output)
            munmap(bytes, page);
        require(output && output.contents == bytes, "import bit-20 no-copy buffer on the Hybrid device");
    } else {
        output = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    }
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    require(output && encoder, "allocate Generic AIR dispatch resources");
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:output offset:0 atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    const auto previous = test.legacy_submits.load();
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted || commands.error)
        throw std::runtime_error(commands.error.localizedDescription.UTF8String ?: "Generic AIR dispatch failed");
    require(test.legacy_submits > previous && !test.native_submits, "Generic AIR did not dispatch through Turnip");
    std::cout << (shareable ? "Hybrid Direct compute kept a bit-20 no-copy dispatch on Turnip\n" :
                             "AIR address space 8 private-pointer dispatch retired through Turnip\n");
}

void verify_bundle(FakeKernel& test, const char *icd_path, const char *bundle, const char *cache,
                   const char *fixture, bool cycles, bool generic, bool shareable, bool disabled)
{
    @autoreleasepool {
        void *image = dlopen(bundle, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!image)
            throw std::runtime_error(dlerror());
        using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
        auto set_service = symbol<void (*)(io_service_t)>(image, "native_bridge_metal_direct_service");
        auto open = symbol<Open>(image, "native_bridge_metal_open");
        auto session = symbol<decltype(&native_bridge_metal_direct_session)>(image, "native_bridge_metal_direct_session");
        set_service(service_port);
        id<MTLDevice> device = open(icd_path, cache, 0, nullptr);
        require(device != nil, "open the installed c179 bundle over the fake kernel");
        NativeAdrenoDirectSession native{};
        if (disabled) {
            require(!session(&native) && test.direct_loads == 0 && test.opens == test.closes + 1,
                    "disabled bundle used DirectOpen or left Turnip without a connection");
            std::cout << "Disabled bundle: zero DirectOpen ICD loads and zero Direct sessions\n";
            return;
        }
        const bool direct = NBDirectComputeEngine::compute_requested();
        if (direct) {
            require(test.direct_loads == 1 && session(&native) && native.connection == connection_port &&
                    test.opens == 1 && test.closes == 0, "c179 bundle did not borrow Turnip's original connection");
            // Lazy Direct engine: device open, session/RT queries, and blit-only work
            // must not instantiate NBDirectComputeEngine or map Direct BOs.
            const char *rt_env = getenv("PIANO_METAL_DIRECT_RT");
            const bool rt_expected = rt_env && !strcmp(rt_env, "1");
            require(bool(device.supportsRaytracing) == rt_expected && !device.supportsRaytracingFromRender,
                    "c179 pre-compute RT capability disagreed with hardware fuse");
            id<MTLBuffer> blit_buf = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> blit_cb = [[device newCommandQueue] commandBuffer];
            id<MTLBlitCommandEncoder> blit = [blit_cb blitCommandEncoder];
            require(blit_buf && blit, "c179 pre-compute blit encoder");
            [blit fillBuffer:blit_buf range:NSMakeRange(0, 256) value:0];
            [blit endEncoding];
            [blit_cb commit];
            [blit_cb waitUntilCompleted];
            require(piano_direct_connection() == IO_OBJECT_NULL && test.direct_maps == 0,
                    "c179 bundle eagerly created the Direct engine before compute");
        } else {
            require(!session(&native) && test.opens == test.closes + 1, "Turnip-only bundle needs a live connection");
        }
        for (NSString *name in @[@"maxThreadExecutionWidth", @"maxTotalThreadExecutionWidth"]) {
            SEL selector = NSSelectorFromString(name);
            const auto imp = reinterpret_cast<NSUInteger (*)(id, SEL)>([(NSObject *)device methodForSelector:selector]);
            require(imp && imp(device, selector) == 32, "c179 device width is not the G13 ABI");
        }
        NSData *data = [NSData dataWithContentsOfFile:@(fixture)];
        require(data.length, "input metallib is missing");
        auto library_data = dispatch_data_create(data.bytes, data.length,
                                                 dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                                 DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithData:library_data error:&error];
        if (!library)
            throw std::runtime_error(error.localizedDescription.UTF8String ?: "load bundle fixture");
        if (cycles) {
            verify_cycles_constants(test, device, library, direct);
            return;
        }
        if (generic || shareable) {
            verify_generic_private(test, device, library, shareable);
            return;
        }
        const char *names[] = {"background-blur", "fluid-simulation", "photo-filter", "face-tracking",
                               "horizon-detection", "super-resolution", "video-filter", "raw",
                               "feature-matching", "particle-physics", "path-tracer"};
        for (const char *name : names) {
            const auto fixture = gb71::make_fixture(name);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
            require(compute != nil, "missing c179 compute encoder");
            NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray array];
            constexpr auto options = MTLResourceStorageModeShared;
            constexpr size_t stride = 16384;
            id<MTLHeap> heap = nil;
            if (fixture.heap) {
                auto *descriptor = [MTLHeapDescriptor new];
                descriptor.type = MTLHeapTypePlacement;
                descriptor.storageMode = MTLStorageModeShared;
                descriptor.size = fixture.buffers.size() * stride;
                heap = [device newHeapWithDescriptor:descriptor];
                require(heap != nil, "missing c179 placement heap");
            }
            for (size_t i = 0; i < fixture.buffers.size(); ++i) {
                const auto& input = fixture.buffers[i];
                id<MTLBuffer> buffer = input.alias ? buffers[*input.alias] : heap ?
                    [heap newBufferWithLength:input.size() options:options offset:i * stride] :
                    [device newBufferWithLength:input.size() options:options];
                require(buffer != nil, "missing c179 fixture buffer");
                if (!input.initial.empty())
                    memcpy(buffer.contents, input.initial.data(), input.initial.size());
                [buffers addObject:buffer];
            }

            NSMutableArray<id<MTLTexture>> *images = [NSMutableArray array];
            for (const auto& image : fixture.images) {
                MTLPixelFormat format;
                switch (image.format) {
                case PixelFormat::r16_float: format = MTLPixelFormatR16Float; break;
                case PixelFormat::r16_uint: format = MTLPixelFormatR16Uint; break;
                case PixelFormat::rg16_float: format = MTLPixelFormatRG16Float; break;
                case PixelFormat::rgba8_uint: format = MTLPixelFormatRGBA8Uint; break;
                case PixelFormat::r32_float: format = MTLPixelFormatR32Float; break;
                case PixelFormat::r32_uint: format = MTLPixelFormatR32Uint; break;
                default: throw std::logic_error("unexpected fixture texture format");
                }
                auto *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                        width:image.width height:image.height mipmapped:NO];
                descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                descriptor.storageMode = MTLStorageModePrivate;
                id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
                require(texture != nil, "missing c179 fixture texture");
                [images addObject:texture];
            }

            for (const auto& step : fixture.steps) {
                id<MTLFunction> function;
                if (step.constants.empty()) {
                    function = [library newFunctionWithName:@(step.entry)];
                } else {
                    auto *values = [MTLFunctionConstantValues new];
                    for (const auto& value : step.constants) {
                        if (value.name.empty()) {
                            [values setConstantValue:value.bytes.data() type:(MTLDataType)value.metal_data_type
                                            atIndex:value.index];
                        } else {
                            auto *name = [[NSString alloc] initWithBytes:value.name.data()
                                             length:value.name.size() encoding:NSUTF8StringEncoding];
                            [values setConstantValue:value.bytes.data() type:(MTLDataType)value.metal_data_type
                                            withName:name];
                        }
                    }
                    function = [library newFunctionWithName:@(step.entry) constantValues:values error:&error];
                }
                id<MTLComputePipelineState> pipeline = function ?
                    [device newComputePipelineStateWithFunction:function error:&error] : nil;
                if (!pipeline)
                    throw std::runtime_error(error.localizedDescription.UTF8String ?: step.entry);
                require(pipeline.threadExecutionWidth == 32, "c179 pipeline width is not the G13 ABI");
                [compute setComputePipelineState:pipeline];
                for (unsigned index = 0; index < step.buffers.size(); ++index) {
                    const int slot = step.buffers[index];
                    [compute setBuffer:slot >= 0 ? buffers[slot] : nil offset:0 atIndex:index];
                }
                for (unsigned index = 0; index < step.textures.size(); ++index)
                    [compute setTexture:images[step.textures[index]] atIndex:index];
                for (const auto& amount : step.shared)
                    [compute setThreadgroupMemoryLength:amount.length atIndex:amount.index];
                [compute dispatchThreadgroups:MTLSizeMake(step.groups[0], step.groups[1], step.groups[2])
                        threadsPerThreadgroup:MTLSizeMake(step.local[0], step.local[1], step.local[2])];
            }
            [compute endEncoding];
            const bool mixed = !strcmp(name, "background-blur");
            if (mixed) {
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                require(blit != nil, "missing mixed-path blit encoder");
                [blit fillBuffer:buffers[1] range:NSMakeRange(0, buffers[1].length) value:0];
                [blit endEncoding];
            }
            const unsigned ib_before = test.native_submits;
            const unsigned dispatches_before = test.native_dispatches;
            const unsigned legacy_before = test.legacy_submits;
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted)
                throw std::runtime_error(std::string(name) + ": " +
                    (commands.error.localizedDescription.UTF8String ?: "bundle command buffer failed"));
            if (direct) {
                if (test.native_submits != ib_before + 1 ||
                    test.native_dispatches != dispatches_before + fixture.steps.size() ||
                    (mixed && test.last_legacy <= test.last_native))
                    throw std::runtime_error(std::string(name) + " did not submit one ordered native batch");
            } else if (test.legacy_submits <= legacy_before || test.native_submits != ib_before ||
                       test.native_dispatches != dispatches_before) {
                throw std::runtime_error(std::string(name) + " did not submit through Turnip");
            }
        }
        const char *rt = getenv("PIANO_METAL_DIRECT_RT");
        const bool expected = rt && !strcmp(rt, "1");
        require(bool(device.supportsRaytracing) == expected && !device.supportsRaytracingFromRender,
                "unexpected c179 hardware ray query capability");
        if (expected) {
            MTLPrimitiveAccelerationStructureDescriptor *descriptor = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
            const auto sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
            id<MTLAccelerationStructure> structure = [device newAccelerationStructureWithDescriptor:descriptor];
            require(structure && sizes.accelerationStructureSize == structure.size &&
                    structure.gpuResourceID._impl >= native.direct_base,
                    "RT resource did not use the reserved acceleration structure heap");
        }
        require(direct ? test.opens == 1 && test.closes == 0 &&
                         piano_direct_connection() == connection_port && test.direct_maps > 0
                       : test.opens == test.closes + 1 && piano_direct_connection() == IO_OBJECT_NULL,
                "c179 compute left an unexpected number of GPU connections open");
        std::cout << "11/11 Geekbench-shaped Metal fixtures submitted through "
                  << (direct ? "Direct (one ordered native IB each)" : "Turnip")
                  << ", one connection, G13 device/pipeline=32, RT=" << expected << '\n';
    }
}
} // namespace

int main(int argc, char **argv)
{
    try {
        const bool cycles = argc == 6 && !strcmp(argv[5], "--cycles-constants");
        const bool generic = argc == 6 && !strcmp(argv[5], "--generic-private");
        const bool shareable = argc == 6 && !strcmp(argv[5], "--shareable-no-copy");
        const bool disabled_bundle = argc == 6 && !strcmp(argv[5], "--direct-disabled");
        const std::string_view option = argc == 3 || argc == 4 ? argv[2] : "";
        const bool disabled_icd = argc == 3 && option == "--direct-disabled";
        const bool slots = argc == 3 && option == "--connection-slot";
        const bool owned = argc == 4 && option.starts_with("--owned-");
        const auto lifetime = owned ? option.substr(8) : option.starts_with("--") ? option.substr(2) : "";
        const auto fault = lifetime == "timeout" ? HostFault::wait_timeout :
                           lifetime == "wait-error" ? HostFault::wait_error :
                           lifetime == "submit-reply" ? HostFault::submit_reply : HostFault::none;
        const bool owners = argc == 4 && (fault != HostFault::none || option == "--retired");
        require(argc == 2 || argc == 5 || cycles || generic || shareable || disabled_bundle || disabled_icd || slots || owners,
                "expected ICD, bundle fixture, connection-slot test, or owner lifetime fixture");
        auto *test = symbol<FakeKernel *(*)(bool)>(RTLD_DEFAULT, "piano_host_fake_kernel")(argc >= 5);
        if (slots) {
            verify_connection_slot(*test);
            return 0;
        }
        if (owned) {
            verify_owned_abandon(*test, argv[3], fault, lifetime);
            return 0;
        }
        if (argc >= 5) {
            verify_bundle(*test, argv[1], argv[2], argv[3], argv[4], cycles, generic, shareable, disabled_bundle);
            return 0;
        }
        const auto& opens = test->opens;
        const auto& closes = test->closes;
        const auto& maps = test->maps;
        void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!icd)
            throw std::runtime_error(dlerror());
        const auto prepare = symbol<decltype(&piano_gpu_prepare_direct)>(icd, "piano_gpu_prepare_direct");
        const auto cancel = symbol<decltype(&piano_gpu_cancel_direct_probe)>(icd, "piano_gpu_cancel_direct_probe");
        const auto session = symbol<decltype(&piano_gpu_direct_session)>(icd, "piano_gpu_direct_session");
        const auto connection = symbol<decltype(&piano_gpu_connection)>(icd, "piano_gpu_connection");
        const auto reserve = symbol<decltype(&darwin_direct_window_reserve)>(icd, "darwin_direct_window_reserve");
        require(prepare(service_port) != disabled_icd, "Turnip Direct prepare disagreed with the environment");
        const auto get = symbol<PFN_vkGetInstanceProcAddr>(icd, "vkGetInstanceProcAddr");
        const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                            .apiVersion = VK_API_VERSION_1_2};
        const VkInstanceCreateInfo instance_info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                                 .pApplicationInfo = &application};
        VkInstance instance = VK_NULL_HANDLE;
        require(vk_proc<PFN_vkCreateInstance>(get, nullptr, "vkCreateInstance")(&instance_info, nullptr, &instance)
                == VK_SUCCESS, "create ICD instance");
        auto enumerate = vk_proc<PFN_vkEnumeratePhysicalDevices>(get, instance, "vkEnumeratePhysicalDevices");
        uint32_t count = 1;
        VkPhysicalDevice physical;
        require(enumerate(instance, &count, &physical) == VK_SUCCESS && count == 1, "enumerate A830");
        require(opens == 1 && closes == unsigned(disabled_icd) && !connection(),
                "enumeration used the wrong connection lifecycle");

        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue_info{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
        const VkDeviceCreateInfo device_info{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                            .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
        VkDevice device = VK_NULL_HANDLE;
        require(vk_proc<PFN_vkCreateDevice>(get, instance, "vkCreateDevice")(physical, &device_info, nullptr, &device)
                == VK_SUCCESS, "create Turnip device");

        const auto allocate = vk_proc<PFN_vkAllocateMemory>(get, instance, "vkAllocateMemory");
        const auto free_memory = vk_proc<PFN_vkFreeMemory>(get, instance, "vkFreeMemory");
        const VkMemoryAllocateFlagsInfo replay_flags{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT};
        VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &replay_flags,
                                        .allocationSize = 65536};
        VkDeviceMemory replay = VK_NULL_HANDLE;
        NativeAdrenoDirectSession borrowed{};
        if (disabled_icd) {
            uint64_t boundary = 0, reserved = 0;
            require(native_adreno_direct_partition(test->va_start, test->va_size, getpagesize(),
                                                   &boundary, &reserved), "simulate the full VA aperture");
            require(!session(&borrowed) && !connection() && reserve(boundary, reserved) != kIOReturnSuccess &&
                    allocate(device, &allocation, nullptr, &replay) == VK_SUCCESS &&
                    maps.back().iova + allocation.allocationSize == test->va_start + test->va_size,
                    "Direct disabled but Turnip lost the top of va_size");
            const IovaWindow aperture{boundary, reserved};
            require(!NBDirectComputeEngine::create_if_enabled() &&
                    !NBDirectComputeEngine::create_if_enabled(connection_port, aperture),
                    "Direct disabled but the Metal engine factories created a session");
            if (getenv("PIANO_METAL_DIRECT") || getenv("PIANO_METAL_DIRECT_COMPUTE")) {
                require_slot_refusal([] { return Engine(Backend::iokit); });
                require_slot_refusal([&] { return Engine(connection_port, aperture); });
                const SharedTransport callbacks{
                    .call = +[](void*, unsigned, const void*, size_t, void*, size_t*) -> kern_return_t {
                        return kIOReturnUnsupported;
                    },
                    .map_cpu = +[](void*, unsigned, bool, uintptr_t*, size_t*) -> kern_return_t {
                        return kIOReturnUnsupported;
                    },
                    .unmap_cpu = +[](void*, unsigned, uintptr_t) -> kern_return_t {
                        return kIOReturnUnsupported;
                    },
                };
                require_slot_refusal([&] { return Engine(callbacks, aperture); });
            }
            free_memory(device, replay, nullptr);
            vk_proc<PFN_vkDestroyDevice>(get, instance, "vkDestroyDevice")(device, nullptr);
            vk_proc<PFN_vkDestroyInstance>(get, instance, "vkDestroyInstance")(instance, nullptr);
            require(opens == 2 && closes == 2 && test->open_attempts == 2,
                    "Direct disabled but ICD changed the legacy open/close lifecycle");
            std::cout << "Disabled ICD: zero reservation and 100% of Turnip va_size available\n";
            dlclose(icd);
            return 0;
        }
        require(session(&borrowed) && borrowed.connection == connection_port &&
                borrowed.connection == connection() && borrowed.service == service_port && borrowed.open_type == NativeAdrenoPluginOpenType,
                "session did not expose the ICD-owned connection");
        require(reserve(borrowed.direct_base, borrowed.direct_bytes) == kIOReturnSuccess &&
                reserve(borrowed.direct_base - 16384, borrowed.direct_bytes) != kIOReturnSuccess,
                "reservation was changed after Vulkan allocation");
        cancel();
        require(opens == 1 && closes == 0, "device opened a second user client");
        require(allocate(device, &allocation, nullptr, &replay) == VK_SUCCESS &&
                maps.back().iova + allocation.allocationSize == borrowed.direct_base,
                "Turnip replayable allocation did not stop at the direct reservation");
        if (owners) {
            verify_owner_lifetime(*test, borrowed, maps.back().iova, argv[3], fault);
            if (fault != HostFault::none)
                return 0; // Keep the simulated ICD and BO live until process exit.
            free_memory(device, replay, nullptr);
            vk_proc<PFN_vkDestroyDevice>(get, instance, "vkDestroyDevice")(device, nullptr);
            vk_proc<PFN_vkDestroyInstance>(get, instance, "vkDestroyInstance")(instance, nullptr);
            require(opens == 1 && closes == 1, "retired borrower changed the connection lifecycle");
            dlclose(icd);
            return 0;
        }
        free_memory(device, replay, nullptr);
        const VkMemoryOpaqueCaptureAddressAllocateInfo fixed{.sType = VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO,
                                                             .opaqueCaptureAddress = borrowed.direct_base};
        allocation.pNext = &fixed;
        require(allocate(device, &allocation, nullptr, &replay) == VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
                "Turnip replay attempted to map in the direct reservation");

        const size_t legacy_maps = maps.size();
        require(legacy_maps > 0, "Turnip did not allocate its first IOVA");
        require(std::ranges::all_of(maps, [&](const auto& map) {
            return map.iova >= borrowed.va_start && map.iova < borrowed.direct_base;
        }), "Turnip used the native IOVA window");

        auto engine = NBDirectComputeEngine::create_if_enabled(borrowed.connection,
                                                               {borrowed.direct_base, borrowed.direct_bytes});
        require(engine && piano_direct_connection() == borrowed.connection && opens == 1, "native borrow opened an extra GPU client");
        auto buffer = engine->new_buffer(65536);
        require(maps.size() > legacy_maps && buffer.gpu_address() >= borrowed.direct_base &&
                buffer.gpu_address() + buffer.size() <= borrowed.va_start + borrowed.va_size,
                "native allocation escaped its reserved range");
        engine.reset();
        require(piano_direct_connection() == borrowed.connection, "a live BO lost the direct aperture lease");
        bool duplicate = false;
        try {
            (void)NBDirectComputeEngine::create_if_enabled(borrowed.connection,
                                                           {borrowed.direct_base, borrowed.direct_bytes});
        } catch (const std::logic_error&) {
            duplicate = true;
        }
        require(duplicate, "two direct allocators claimed the same window");
        buffer = {};
        require(opens == 1 && closes == 0 && piano_direct_connection() == IO_OBJECT_NULL,
                "borrower closed the ICD session");
        vk_proc<PFN_vkDestroyDevice>(get, instance, "vkDestroyDevice")(device, nullptr);
        vk_proc<PFN_vkDestroyInstance>(get, instance, "vkDestroyInstance")(instance, nullptr);
        require(opens == 1 && closes == 1, "the connection owner did not close exactly once");
        std::cout << "ICD owner opens=1 closes=1, disjoint GPU VA maps=" << maps.size() << '\n';
        dlclose(icd);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
#endif
