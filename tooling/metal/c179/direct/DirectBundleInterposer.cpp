/* SPDX-License-Identifier: MIT */
#include "DirectBundleHost.hpp"
#include "NativeGOPWire.h"
#include "render/DirectRenderMock.hpp"
#include "present/DirectScanoutPlanner.hpp"

#include <IOKit/IOKitLib.h>
#include <condition_variable>
#include <cstring>
#include <dlfcn.h>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <unistd.h>


namespace {
using namespace piano::a830;
constexpr uint32_t tunnelSelector = 17;
constexpr uint32_t tunnelMagic = 0x4e544e4c;
constexpr uint32_t handoff = 0x7000;
constexpr uint32_t scanoutToken = 0x5343;

// The bundle's scanout service may still be parked in a mock wait
// during C++ static teardown. Match its process lifetime.
[[clang::no_destroy]] std::mutex mutex;
[[clang::no_destroy]] std::condition_variable offered;
[[clang::no_destroy]] std::condition_variable fenceGate;
bool fenceWaiting, fenceReleased;
DirectHostStats stats;
DirectHostCompletion completion;
DirectHostMode mode;
[[clang::no_destroy]] std::unique_ptr<render::test::GraphicsMock> gpu;
std::optional<NGPSwap> swap;
[[clang::no_destroy]] std::deque<std::pair<uint64_t, DirectHostOp>> pending;
alignas(16384) std::array<std::byte, scanoutWidth * scanoutHeight * 4> scanout;

IOReturn retain(io_object_t object)
{
    return object == hostService ? kIOReturnSuccess : IOObjectRetain(object);
}

IOReturn release(io_object_t object)
{
    return object == hostService ? kIOReturnSuccess : IOObjectRelease(object);
}

IOReturn registryID(io_registry_entry_t service, uint64_t* identifier)
{
    if (service != hostService)
        return IORegistryEntryGetRegistryEntryID(service, identifier);
    *identifier = hostService + 1;
    return kIOReturnSuccess;
}

io_service_t matchingService(mach_port_t main, CFDictionaryRef matching)
{
    auto name = matching ? CFDictionaryGetValue(matching, CFSTR(kIONameMatchKey)) : nullptr;
    auto type = matching ? CFDictionaryGetValue(matching, CFSTR(kIOProviderClassKey)) : nullptr;
    if ((name && (CFEqual(name, CFSTR("NativeAdrenoGpu")) || CFEqual(name, CFSTR("AGXAccelerator")))) ||
        (type && CFEqual(type, CFSTR("AGXAccelerator")))) {
        CFRelease(matching);
        return hostService;
    }
    return IOServiceGetMatchingService(main, matching);
}

IOReturn openService(io_service_t service, task_port_t owner, uint32_t type, io_connect_t* connection)
{
    if (service != hostService)
        return type == 0x4147 ? kIOReturnBadArgument : IOServiceOpen(service, owner, type, connection);
    std::lock_guard lock(mutex);
    ++stats.openAttempts;
    if (service != hostService || type != 0x4147 || !connection || stats.opens != stats.closes)
        return kIOReturnBadArgument;
    ++stats.opens;
    *connection = hostConnection;
    return kIOReturnSuccess;
}

size_t hostDirectory(int name, char* result, size_t length)
{
    if (name != _CS_DARWIN_USER_CACHE_DIR && name != _CS_DARWIN_USER_TEMP_DIR)
        return confstr(name, result, length);
    const auto* directory = std::getenv("PIANO_PHASE3_HOST_TMP");
    const size_t required = directory ? std::strlen(directory) + 1 : 0;
    if (result && length && required)
        strlcpy(result, directory, length);
    return required;
}

IOReturn closeService(io_connect_t connection)
{
    if (connection != hostConnection)
        return IOServiceClose(connection);
    std::lock_guard lock(mutex);
    ++stats.closes;
    return kIOReturnSuccess;
}

template<class T>
IOReturn reply(void* output, size_t* length, const T& value)
{
    if (!output || !length || *length < sizeof(T))
        return kIOReturnBadArgument;
    std::memcpy(output, &value, sizeof(T));
    *length = sizeof(T);
    return kIOReturnSuccess;
}

IOReturn call(io_connect_t connection, uint32_t selector, const void* input, size_t length,
              void* output, size_t* outputLength)
{
    if (connection != hostConnection)
        return IOConnectCallStructMethod(connection, selector, input, length, output, outputLength);
    if (selector != tunnelSelector || !input || length < 8)
        return kIOReturnBadArgument;
    std::array<uint32_t, 2> header;
    std::memcpy(header.data(), input, sizeof(header));
    if (header[0] != tunnelMagic)
        return kIOReturnBadArgument;
    const auto method = header[1];
    if (method == UINT32_MAX)
        return kIOReturnSuccess;

    std::unique_lock lock(mutex);
    const void* payload = static_cast<const char*>(input) + sizeof(header);
    const auto bytes = length - sizeof(header);
    if (method >= handoff && method <= handoff + NGP_METHOD_COMPLETE_SWAP) {
        if (mode != DirectHostMode::scanout)
            return kIOReturnUnsupported;
        switch (method - handoff) {
        case NGP_METHOD_MODE:
            return reply(output, outputLength, NGPMode{NGP_VERSION, NGP_BGRX8888, scanoutWidth, scanoutHeight,
                                                        scanoutWidth * 4, scanout.size()});
        case NGP_METHOD_WAIT_SWAP:
            if (!offered.wait_for(lock, std::chrono::milliseconds(10), [] { return swap.has_value(); }))
                return kIOReturnTimeout;
            return reply(output, outputLength, *swap);
        case NGP_METHOD_COMPLETE_SWAP: {
            if (!swap || bytes != sizeof(NGPComplete))
                return kIOReturnBadArgument;
            NGPComplete value{};
            std::memcpy(&value, payload, bytes);
            if (value.sequence != swap->sequence)
                return kIOReturnBadArgument;
            ++stats.swaps;
            stats.scanoutSuccess += value.status == 0;
            std::memcpy(&stats.pixel, scanout.data(), sizeof(stats.pixel));
            swap.reset();
            return kIOReturnSuccess;
        }
        default: return kIOReturnUnsupported;
        }
    }
    if (method == NativeAdrenoMethodWaitFence && bytes == sizeof(NativeAdrenoAbiWaitFence)) {
        NativeAdrenoAbiWaitFence wait{};
        std::memcpy(&wait, payload, sizeof(wait));
        stats.waitTimeoutNs = wait.timeout_ns;
        ++stats.waits;
    }
    if (method == NativeAdrenoMethodWaitFence && mode == DirectHostMode::timeout)
        return kIOReturnTimeout;
    if (method == NativeAdrenoMethodWaitFence && mode == DirectHostMode::hold_fence) {
        fenceWaiting = true;
        fenceGate.notify_all();
        if (!fenceGate.wait_for(lock, std::chrono::seconds(5), [] { return fenceReleased; }))
            return kIOReturnTimeout;
    }
    if (method == NativeAdrenoMethodSubmit && mode == DirectHostMode::legacy) {
        ++stats.legacy;
        return reply(output, outputLength, NativeAdrenoAbiSubmitReply{stats.legacy});
    }
    if (method == NativeAdrenoMethodWaitFence && mode == DirectHostMode::legacy)
        return kIOReturnSuccess;
    if (method == NativeAdrenoMethodGetTimestamp && mode == DirectHostMode::legacy)
        return reply(output, outputLength, NativeAdrenoAbiTimestamp{clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 52});

    const auto status = gpu->call(method, payload, bytes, output, outputLength);
    if (method == NativeAdrenoMethodSubmit && status == kIOReturnBusy)
        ++stats.busy;
    if (status != kIOReturnSuccess)
        return status;
    if (method == NativeAdrenoMethodGetDeviceInfo) {
        auto* info = static_cast<NativeAdrenoAbiDeviceInfo*>(output);
        info->gmem_bytes = 12 << 20;
        info->gmem_base = 0x4000000;
    }
    if (method == NativeAdrenoMethodSubmit || method == NativeAdrenoMethodSubmitManifest) {
        DirectHostOp op = DirectHostOp::compute;
        if (method == NativeAdrenoMethodSubmit) {
            ++stats.compute;
        } else {
            const auto blits = gpu->stats().blits;
            op = blits > stats.blits ? DirectHostOp::blit : DirectHostOp::render;
            stats.blits = blits;
            stats.renders += op == DirectHostOp::render;
        }
        NativeAdrenoAbiSubmitReply submitted{};
        std::memcpy(&submitted, output, sizeof(submitted));
        pending.emplace_back(submitted.fence, op);
    }
    if (method == NativeAdrenoMethodWaitFence) {
        NativeAdrenoAbiWaitFence wait{};
        std::memcpy(&wait, payload, sizeof(wait));
        while (!pending.empty()) {
            const auto [fence, op] = pending.front();
            pending.pop_front();
            ++stats.retired;
            stats.order = (stats.order << 4) | unsigned(op);
            if (fence == wait.fence)
                break;
        }
    }
    return status;
}

IOReturn mapMemory(io_connect_t connection, uint32_t token, task_port_t owner,
                   mach_vm_address_t* address, mach_vm_size_t* bytes, IOOptionBits options)
{
    if (connection != hostConnection)
        return IOConnectMapMemory64(connection, token, owner, address, bytes, options);
    if (mode == DirectHostMode::scanout && token == scanoutToken) {
        *address = uintptr_t(scanout.data());
        *bytes = scanout.size();
        return kIOReturnSuccess;
    }
    uintptr_t pointer = 0;
    size_t length = *bytes;
    const auto status = gpu->map_cpu(token, (options & kIOMapCacheMask) == kIOMapCopybackCache, pointer, length);
    *address = pointer;
    *bytes = length;
    return status;
}

IOReturn unmapMemory(io_connect_t connection, uint32_t token, task_port_t owner, mach_vm_address_t address)
{
    if (connection != hostConnection)
        return IOConnectUnmapMemory64(connection, token, owner, address);
    return mode == DirectHostMode::scanout && token == scanoutToken ? kIOReturnSuccess : gpu->unmap_cpu(token, address);
}

void* loadImage(const char* path, int flags)
{
    if (path && std::string_view(path).ends_with("libvulkan_freedreno.dylib")) {
        std::lock_guard lock(mutex);
        ++stats.icdLoads;
    }
    return dlopen(path, flags);
}

void completeCompute(void*, const detail::MockDispatch& dispatch)
{
    if (dispatch.blit) {
        ++stats.inlineBlits;
        stats.dispatchesAtLastInlineBlit = stats.dispatches;
        return;
    }
    ++stats.dispatches;
    if (completion)
        completion(dispatch);
    stats.dependencyBarriers += dispatch.dependency_barrier;
    stats.cachedReadDispatches += !dispatch.ibos.empty();
    if (dispatch.private_memory_bytes) {
        ++stats.scratchDispatches;
        stats.scratchChanges += stats.scratchAddress != dispatch.private_memory_address;
        stats.scratchAddress = dispatch.private_memory_address;
    }
    if (mode != DirectHostMode::scanout || !swap)
        return;
    const auto& args = dispatch.arguments;
    present::FrameParams params{};
    if (args[3].bytes.size() != sizeof(params))
        throw std::runtime_error("scanout uniform layout");
    std::memcpy(&params, args[3].bytes.data(), sizeof(params));
    bool success = false;
    if (swap->format == NGP_BGRX8888) {
        success = present::reference_opaque_bgra8(args[0].bytes, args[1].bytes, params);
    } else {
        const auto table = args[2].bytes;
        if (table.size() != 65536 * 4)
            throw std::runtime_error("scanout half table");
        auto codes = std::vector<uint32_t>(65536);
        std::memcpy(codes.data(), table.data(), table.size());
        success = present::reference_rgba16f_to_bgrx8(args[0].bytes, args[1].bytes, codes, params);
    }
    if (!success)
        throw std::runtime_error("scanout reference rejected decoded dispatch");
}
} // namespace

void piano_phase3_host_completion(DirectHostCompletion callback)
{
    std::lock_guard lock(mutex);
    completion = callback;
}

void piano_phase3_host_setup(DirectHostMode setting)
{
    mode = setting;
    detail::MockOptions options{.raytracing = mode != DirectHostMode::no_rt, .complete = completeCompute};
    if (mode == DirectHostMode::single_slot)
        options.max_jobs = 1;
    if (mode == DirectHostMode::benchmark)
        options.window_bytes = UINT64_C(10) << 30; // The board aperture in the Geekbench console.
    gpu = std::make_unique<render::test::GraphicsMock>(true, options);
}

void piano_phase3_host_stats(DirectHostStats* output)
{
    std::lock_guard lock(mutex);
    const auto result = gpu->stats();
    stats.draws = result.draws;
    stats.binDraws = result.bin_draws;
    stats.tiles = result.tiles;
    stats.resolves = result.resolves;
    stats.importedWrites = result.imported_writes;
    *output = stats;
}

void piano_phase3_host_offer(const void* pixels, uint64_t bytes, uint64_t pitch, uint32_t format)
{
    std::lock_guard lock(mutex);
    swap = NGPSwap{stats.swaps + 1, uintptr_t(pixels), bytes, pitch, scanoutWidth, scanoutHeight, format, 1};
    offered.notify_one();
}

bool piano_phase3_host_second_open_refused()
{
    try {
        return !detail::open_plugin_iokit(hostService);
    } catch (const std::logic_error&) {
        return true;
    }
}

bool piano_phase3_host_wait_for_fence()
{
    std::unique_lock lock(mutex);
    return fenceGate.wait_for(lock, std::chrono::seconds(5), [] { return fenceWaiting; });
}

void piano_phase3_host_release_fence()
{
    std::lock_guard lock(mutex);
    fenceReleased = true;
    fenceGate.notify_all();
}

#define INTERPOSE(replacement, system) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const void* const bind_##system[] = {reinterpret_cast<const void*>(&replacement), reinterpret_cast<const void*>(&system)}
INTERPOSE(retain, IOObjectRetain);
INTERPOSE(release, IOObjectRelease);
INTERPOSE(registryID, IORegistryEntryGetRegistryEntryID);
INTERPOSE(matchingService, IOServiceGetMatchingService);
INTERPOSE(openService, IOServiceOpen);
INTERPOSE(closeService, IOServiceClose);
INTERPOSE(call, IOConnectCallStructMethod);
INTERPOSE(mapMemory, IOConnectMapMemory64);
INTERPOSE(unmapMemory, IOConnectUnmapMemory64);
INTERPOSE(loadImage, dlopen);
INTERPOSE(hostDirectory, confstr);
