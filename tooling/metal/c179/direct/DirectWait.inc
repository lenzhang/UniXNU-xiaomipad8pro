/* SPDX-License-Identifier: MIT */
#pragma once
#include <os/log.h>
#include <IOKit/IOReturn.h>
#include <system_error>
#include <atomic>
#include <chrono>
#include <cstdio>

constexpr auto directWaitLimit = std::chrono::milliseconds(2000);

struct DirectWaitSite {
    const char* name;
    std::atomic<uint64_t> timeouts{0};

    void timeout()
    {
        const auto count = timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1) {
            static os_log_t log = os_log_create("com.unixnu.piano.direct", "failure");
            os_log_fault(log, "Direct timeout site=%{public}s count=%{public}llu",
                         name, (unsigned long long)count);
        }
    }

    void observe(const std::exception& error)
    {
        if (auto* system = dynamic_cast<const std::system_error*>(&error)) {
            const auto code = system->code().value();
            if (code == kIOReturnTimeout || code == kIOReturnBusy)
                timeout();
        }
    }

    template<class Engine, class Fence>
    bool wait(Engine& engine, const Fence& fence)
    {
        if (engine.wait(fence, directWaitLimit))
            return true;
        timeout();
        return false;
    }

    void report() const
    {
        fprintf(stderr, "native-metal timeout: site=%s count=%llu\n", name,
                (unsigned long long)timeouts.load(std::memory_order_relaxed));
    }
};

// Also used by the standalone compiler exit-safety fixture.
inline DirectWaitSite directCompilerWait{"sourceCompiler"};
