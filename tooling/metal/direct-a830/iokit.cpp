/* SPDX-License-Identifier: MIT */
#include "transport.hpp"

#include <IOKit/IOKitLib.h>

#include <stdexcept>
#include <system_error>

namespace piano::a830::detail {
namespace {

// NativeAdrenoPluginOpenType, NativeAdrenoPublish.h. The same ABI is published
// on the standalone NativeAdrenoGpu service.
constexpr uint32_t plugin_open_type = 0x4147;

class IOKitTransport final : public Transport {
public:
    IOKitTransport()
    {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                           IOServiceNameMatching("NativeAdrenoGpu"));
        if (!service)
            throw std::runtime_error("PianoA830 NativeAdrenoGpu service is unavailable");
        IOReturn status = IOServiceOpen(service, mach_task_self(), plugin_open_type, &connection_);
        IOObjectRelease(service);
        if (status != kIOReturnSuccess)
            throw std::system_error(status, std::system_category(), "PianoA830 IOServiceOpen");
    }

    ~IOKitTransport() override { IOServiceClose(connection_); }

    IOReturn call(unsigned selector, const void* input, size_t input_bytes,
                  void* output, size_t* output_bytes) override
    {
        return IOConnectCallStructMethod(connection_, selector, input, input_bytes,
                                         output, output_bytes);
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        mach_vm_address_t mapped = 0;
        mach_vm_size_t length = bytes;
        uint32_t options = kIOMapAnywhere |
            (coherent ? kIOMapCopybackCache : kIOMapWriteCombineCache);
        IOReturn status = IOConnectMapMemory64(connection_, token, mach_task_self(),
                                               &mapped, &length, options);
        if (status == kIOReturnSuccess) {
            address = mapped;
            bytes = length;
        }
        return status;
    }

    IOReturn unmap_cpu(unsigned token, uintptr_t address) override
    {
        return IOConnectUnmapMemory64(connection_, token, mach_task_self(), address);
    }

private:
    io_connect_t connection_ = IO_OBJECT_NULL;
};
} // namespace

std::shared_ptr<Transport> make_iokit()
{
    return std::make_shared<IOKitTransport>();
}

} // namespace piano::a830::detail
