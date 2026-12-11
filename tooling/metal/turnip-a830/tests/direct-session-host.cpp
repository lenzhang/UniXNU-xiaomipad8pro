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
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <mutex>
#include <unistd.h>

using namespace piano::a830;

constexpr io_service_t service_port = 0x1000;
constexpr io_connect_t connection_port = 0x2000;
struct FakeKernel {
    std::atomic<unsigned> opens{0}, closes{0};
    std::atomic<unsigned> legacy_submits{0}, native_submits{0}, native_dispatches{0};
    std::atomic<uint64_t> last_legacy{0}, last_native{0};
    std::vector<NativeAdrenoAbiBoMap> maps;
};

#ifdef PIANO_HOST_INTERPOSER
namespace {
constexpr uint32_t tunnel_magic = 0x4e544e4c;
constexpr uint32_t tunnel_selector = 17;
FakeKernel test;
std::mutex kernel_lock;
uint64_t direct_base, last_fence;
bool bundle_mode;
std::shared_ptr<detail::Transport> transport;

io_service_t get_matching_service(mach_port_t main_port, CFDictionaryRef matching)
{
    const auto provider = matching ? CFDictionaryGetValue(matching, CFSTR(kIOProviderClassKey)) : nullptr;
    if (provider && CFEqual(provider, CFSTR("PianoHostFakeAdreno"))) {
        CFRelease(matching);
        return service_port;
    }
    return IOServiceGetMatchingService(main_port, matching);
}

kern_return_t open_service(io_service_t service, task_port_t owner, uint32_t type, io_connect_t *out)
{
    if (service != service_port)
        return type == 0x4147 ? kIOReturnBadArgument : IOServiceOpen(service, owner, type, out);
    if (type != 0x4147 || !out || test.opens != test.closes)
        return kIOReturnBadArgument;
    ++test.opens;
    *out = connection_port;
    return kIOReturnSuccess;
}

kern_return_t close_service(io_connect_t connection)
{
    if (connection != connection_port)
        return IOServiceClose(connection);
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
    if (bundle_mode && method == NativeAdrenoMethodSubmit) {
        NativeAdrenoAbiSubmit request{};
        if (length != sizeof(header) + sizeof(request) || !output || !out_length ||
            *out_length < sizeof(NativeAdrenoAbiSubmitReply))
            return kIOReturnBadArgument;
        memcpy(&request, payload, sizeof(request));
        if (request.buffers[0].iova >= direct_base) {
            // Decode and retire native PM4 through the same mock as the library's
            // tests. Turnip's PM4 gets a simulated fence so the real Metal
            // command-buffer scheduler is exercised independently of rendering.
            NativeAdrenoAbiSubmitReply reply{};
            const auto status = transport->request(method, request, reply);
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
    if (status == kIOReturnSuccess && method == NativeAdrenoMethodGetDeviceInfo) {
        auto *info = static_cast<NativeAdrenoAbiDeviceInfo *>(output);
        info->gmem_bytes = 2 << 20;
        info->gmem_base = 0x100000;
        uint64_t bytes = 0;
        if (!native_adreno_direct_partition(info->va_start, info->va_size, getpagesize(), &direct_base, &bytes))
            return kIOReturnBadArgument;
    }
    if (status == kIOReturnSuccess && method == NativeAdrenoMethodBoMap) {
        NativeAdrenoAbiBoMap mapped{};
        std::memcpy(&mapped, payload, sizeof(mapped));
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

template<class Fn> Fn proc(PFN_vkGetInstanceProcAddr get, VkInstance instance, const char *name)
{
    const auto function = reinterpret_cast<Fn>(get(instance, name));
    require(function != nullptr, name);
    return function;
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

void verify_bundle(FakeKernel& test, const char *icd_path, const char *bundle, const char *cache,
                   const char *fixture, bool cycles)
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
        const char *compute_mode = getenv("PIANO_METAL_DIRECT_COMPUTE");
        const bool direct = compute_mode && !strcmp(compute_mode, "1");
        NativeAdrenoDirectSession native{};
        if (direct) {
            require(session(&native) && native.connection == connection_port &&
                    test.opens == 1 && test.closes == 0, "c179 bundle did not borrow Turnip's original connection");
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
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted)
                throw std::runtime_error(std::string(name) + ": " +
                    (commands.error.localizedDescription.UTF8String ?: "bundle command buffer failed"));
            if (test.native_submits != ib_before + 1 ||
                test.native_dispatches != dispatches_before + fixture.steps.size() ||
                (mixed && test.last_legacy <= test.last_native))
                throw std::runtime_error(std::string(name) + " did not submit one ordered native batch");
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
        require(test.opens == 1 && test.closes == 0, "c179 compute reopened the GPU connection");
        std::cout << "c179 bundle borrowed one connection, one native IB each for 11 shapes, G13 device/pipeline=32, RT=" << expected << '\n';
    }
}
} // namespace

int main(int argc, char **argv)
{
    try {
        const bool cycles = argc == 6 && !strcmp(argv[5], "--cycles-constants");
        require(argc == 2 || argc == 5 || cycles,
                "usage: direct-session-host TURNIP-ICD [BUNDLE-EXECUTABLE CACHE FIXTURE [--cycles-constants]]");
        auto *test = symbol<FakeKernel *(*)(bool)>(RTLD_DEFAULT, "piano_host_fake_kernel")(argc >= 5);
        if (argc >= 5) {
            verify_bundle(*test, argv[1], argv[2], argv[3], argv[4], cycles);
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
        require(prepare(service_port), "prepare direct session");
        const auto get = symbol<PFN_vkGetInstanceProcAddr>(icd, "vkGetInstanceProcAddr");
        const VkApplicationInfo application{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                            .apiVersion = VK_API_VERSION_1_2};
        const VkInstanceCreateInfo instance_info{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                                 .pApplicationInfo = &application};
        VkInstance instance = VK_NULL_HANDLE;
        require(proc<PFN_vkCreateInstance>(get, nullptr, "vkCreateInstance")(&instance_info, nullptr, &instance)
                == VK_SUCCESS, "create ICD instance");
        auto enumerate = proc<PFN_vkEnumeratePhysicalDevices>(get, instance, "vkEnumeratePhysicalDevices");
        uint32_t count = 1;
        VkPhysicalDevice physical;
        require(enumerate(instance, &count, &physical) == VK_SUCCESS && count == 1, "enumerate A830");
        require(opens == 1 && closes == 0 && !connection(), "probe reopened or published before device creation");

        const float priority = 1.0f;
        const VkDeviceQueueCreateInfo queue_info{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
        const VkDeviceCreateInfo device_info{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                            .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
        VkDevice device = VK_NULL_HANDLE;
        require(proc<PFN_vkCreateDevice>(get, instance, "vkCreateDevice")(physical, &device_info, nullptr, &device)
                == VK_SUCCESS, "create Turnip device");

        NativeAdrenoDirectSession borrowed{};
        require(session(&borrowed) && borrowed.connection == connection_port &&
                borrowed.connection == connection() && borrowed.service == service_port && borrowed.open_type == 0x4147,
                "session did not expose the ICD-owned connection");
        require(reserve(borrowed.direct_base, borrowed.direct_bytes) == kIOReturnSuccess &&
                reserve(borrowed.direct_base - 16384, borrowed.direct_bytes) != kIOReturnSuccess,
                "reservation was changed after Vulkan allocation");
        cancel();
        require(opens == 1 && closes == 0, "device opened a second user client");
        const auto allocate = proc<PFN_vkAllocateMemory>(get, instance, "vkAllocateMemory");
        const auto free_memory = proc<PFN_vkFreeMemory>(get, instance, "vkFreeMemory");
        const VkMemoryAllocateFlagsInfo replay_flags{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT};
        VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &replay_flags,
                                        .allocationSize = 65536};
        VkDeviceMemory replay = VK_NULL_HANDLE;
        require(allocate(device, &allocation, nullptr, &replay) == VK_SUCCESS &&
                maps.back().iova + allocation.allocationSize == borrowed.direct_base,
                "Turnip replayable allocation did not stop at the direct reservation");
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
        proc<PFN_vkDestroyDevice>(get, instance, "vkDestroyDevice")(device, nullptr);
        proc<PFN_vkDestroyInstance>(get, instance, "vkDestroyInstance")(instance, nullptr);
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
