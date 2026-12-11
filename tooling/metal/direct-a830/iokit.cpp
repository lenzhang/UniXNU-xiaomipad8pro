/* SPDX-License-Identifier: MIT */
#include "transport.hpp"
#include "NativeAdrenoDirectShared.h"

#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>

#include <cerrno>
#include <charconv>
#include <array>
#include <atomic>
#include <cstring>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace {
std::atomic<io_connect_t> borrowed_connection;
}
extern "C" io_connect_t piano_direct_connection(void)
{
    return borrowed_connection.load();
}

namespace piano::a830::detail {
namespace {

// NativeAdrenoPluginOpenType, NativeAdrenoPublish.h. The same ABI is published
// on the standalone NativeAdrenoGpu service.
constexpr uint32_t plugin_open_type = 0x4147;
constexpr uint32_t tunnel_magic = 0x4e544e4c;

void require_direct_connection_enabled()
{
    const char* compute = std::getenv(native_adreno_direct_compute_knob);
    if (!native_adreno_direct_master_enabled() ||
        (compute && std::strcmp(compute, "0") == 0 && !native_adreno_direct_rt_requested()))
        throw std::logic_error("PianoA830 Direct is disabled");
}

class ConnectionSlot {
public:
    ConnectionSlot()
    {
        State expected = State::free;
        if (!state_.compare_exchange_strong(expected, State::claimed))
            throw std::logic_error("a PianoA830 direct connection is already claimed or abandoned");
    }

    ~ConnectionSlot()
    {
        if (!poisoned())
            state_.store(State::free);
    }

    ConnectionSlot(const ConnectionSlot&) = delete;
    ConnectionSlot& operator=(const ConnectionSlot&) = delete;

    void poison() noexcept { state_.store(State::poisoned); }
    bool poisoned() const noexcept { return state_.load() == State::poisoned; }

private:
    enum class State { free, claimed, poisoned };
    static inline std::atomic<State> state_{State::free};
};

class IOKitTransport final : public Transport {
public:
    IOKitTransport(io_service_t service, bool owned) : owned_(owned)
    {
        if (owned_) {
            IOReturn status = IOServiceOpen(service, mach_task_self(), plugin_open_type, &connection_);
            if (status != kIOReturnSuccess)
                throw std::system_error(status, std::system_category(), "PianoA830 IOServiceOpen");
        } else {
            connection_ = service;
        }

        constexpr std::array probe{tunnel_magic, UINT32_MAX};
        for (unsigned selector = 0; selector < 256; ++selector) {
            if (IOConnectCallStructMethod(connection_, selector, probe.data(), sizeof(probe),
                                          nullptr, nullptr) == kIOReturnSuccess) {
                tunnel_ = selector;
                break;
            }
        }
        if (!owned_)
            borrowed_connection.store(connection_);
    }

    ~IOKitTransport() override
    {
        if (owned_) {
            if (IOServiceClose(connection_) != kIOReturnSuccess)
                slot_.poison();
        } else if (!slot_.poisoned()) {
            borrowed_connection.store(IO_OBJECT_NULL);
        }
    }

    void abandon() noexcept override
    {
        // Only the ICD can close a borrowed connection. Its pending work
        // may still access the reserved addresses after this transport dies.
        if (!owned_)
            slot_.poison();
    }

    mach_port_t connection() const noexcept override { return connection_; }

    IOReturn call(unsigned selector, const void* input, size_t input_bytes,
                  void* output, size_t* output_bytes) override
    {
        if (!tunnel_)
            return IOConnectCallStructMethod(connection_, selector, input, input_bytes,
                                             output, output_bytes);
        alignas(uint64_t) std::array<std::byte, sizeof(NativeAdrenoAbiSubmitManifest) + 8> wire;
        if (input_bytes > wire.size() - 8)
            return kIOReturnBadArgument;
        const std::array header{tunnel_magic, uint32_t(selector)};
        std::memcpy(wire.data(), header.data(), sizeof(header));
        if (input_bytes)
            std::memcpy(wire.data() + sizeof(header), input, input_bytes);
        return IOConnectCallStructMethod(connection_, *tunnel_, wire.data(),
                                         input_bytes + sizeof(header), output, output_bytes);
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
    ConnectionSlot slot_;
    io_connect_t connection_ = IO_OBJECT_NULL;
    bool owned_;
    std::optional<unsigned> tunnel_;
};

class CallbackTransport final : public Transport {
public:
    explicit CallbackTransport(SharedTransport table) : table_(std::move(table))
    {
        if (!table_.call || !table_.map_cpu || !table_.unmap_cpu)
            throw std::invalid_argument("incomplete PianoA830 transport callbacks");
    }

    IOReturn call(unsigned selector, const void* input, size_t input_bytes,
                  void* output, size_t* output_bytes) override
    {
        return table_.call(table_.context, selector, input, input_bytes, output, output_bytes);
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        return table_.map_cpu(table_.context, token, coherent, &address, &bytes);
    }

    IOReturn unmap_cpu(unsigned token, uintptr_t address) override
    {
        return table_.unmap_cpu(table_.context, token, address);
    }

private:
    SharedTransport table_;
};
} // namespace

std::shared_ptr<Transport> make_iokit(bool required)
{
    require_direct_connection_enabled();
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceNameMatching("NativeAdrenoGpu"));
    if (!service) {
        if (required)
            throw std::runtime_error("PianoA830 NativeAdrenoGpu service is unavailable");
        return {};
    }
    struct ServiceLease {
        io_service_t service;
        ~ServiceLease() { IOObjectRelease(service); }
    } lease{service};
    return std::make_shared<IOKitTransport>(service, true);
}

std::shared_ptr<Transport> borrow_iokit(io_connect_t connection)
{
    require_direct_connection_enabled();
    if (!connection)
        throw std::invalid_argument("an open PianoA830 connection is required");
    // A resource can outlive its frontend engine. Keep the reservation
    // claimed through its arena's last transport reference.
    return std::make_shared<IOKitTransport>(connection, false);
}

std::shared_ptr<Transport> open_plugin_iokit(mach_port_t service)
{
    if (!native_adreno_direct_master_enabled() || !service)
        throw std::invalid_argument("PianoA830 Direct is disabled or has no accelerator service");
    return std::make_shared<IOKitTransport>(service, true);
}

std::shared_ptr<Transport> make_callbacks(SharedTransport callbacks)
{
    require_direct_connection_enabled();
    return std::make_shared<CallbackTransport>(std::move(callbacks));
}

uint64_t native_recovery_count()
{
    constexpr char key[] = "machdep.piano_gpu_recovery";
    size_t length = 0;
    if (sysctlbyname(key, nullptr, &length, nullptr, 0) < 0)
        throw std::system_error(errno, std::generic_category(), key);
    std::string snapshot(length, '\0');
    if (sysctlbyname(key, snapshot.data(), &length, nullptr, 0) < 0)
        throw std::system_error(errno, std::generic_category(), key);
    snapshot.resize(length);
    if (const auto end = snapshot.find_first_of(std::string_view("\n\0", 2));
        end != std::string::npos)
        snapshot.resize(end);

    std::istringstream line(snapshot);
    for (std::string field; line >> field;) {
        if (field != "recoveries")
            continue;
        std::string value;
        line >> value;
        uint64_t count = 0;
        auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), count);
        if (error == std::errc{} && end == value.data() + value.size())
            return count;
        break;
    }
    throw std::runtime_error("PianoA830 recovery snapshot has no recovery count");
}

} // namespace piano::a830::detail
