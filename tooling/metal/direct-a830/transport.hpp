/* SPDX-License-Identifier: MIT */
#pragma once

#include "NativeAdrenoABI.h"
#include "piano_a830_direct.hpp"

#include <IOKit/IOReturn.h>

namespace piano::a830::detail {

class Transport {
public:
    virtual ~Transport() = default;
    virtual IOReturn call(unsigned selector, const void* input, size_t input_bytes,
                          void* output, size_t* output_bytes) = 0;
    virtual IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) = 0;
    virtual IOReturn unmap_cpu(unsigned token, uintptr_t address) = 0;

    template <class Request, class Reply>
    IOReturn request(unsigned method, const Request& request, Reply& reply)
    {
        size_t bytes = sizeof(reply);
        auto status = call(method, &request, sizeof(request), &reply, &bytes);
        return status == kIOReturnSuccess && bytes < sizeof(reply) ? kIOReturnUnderrun : status;
    }

    template <class Reply>
    IOReturn query(unsigned method, Reply& reply)
    {
        size_t bytes = sizeof(reply);
        auto status = call(method, nullptr, 0, &reply, &bytes);
        return status == kIOReturnSuccess && bytes < sizeof(reply) ? kIOReturnUnderrun : status;
    }

    template <class Request>
    IOReturn send(unsigned method, const Request& request)
    {
        return call(method, &request, sizeof(request), nullptr, nullptr);
    }
};

enum class MockFault { none, bo_map, cpu_map, free_bo, submit_reply, wait_error };

// Tests use the same wire records as IOKit, including the CPU-map lease.
struct MockOptions {
    unsigned max_jobs = queue_depth;
    MockFault fault = MockFault::none;
    unsigned fail_on = 1;
    bool raytracing = true;
};

std::shared_ptr<Transport> make_iokit(bool required);
std::shared_ptr<Transport> borrow_iokit(mach_port_t connection);
std::shared_ptr<Transport> make_callbacks(SharedTransport callbacks);
uint64_t native_recovery_count();
std::shared_ptr<Transport> make_mock(MockOptions options = {});

} // namespace piano::a830::detail

namespace piano::a830::detail {
std::unique_ptr<Engine> make_mock_engine(MockOptions options);
}
