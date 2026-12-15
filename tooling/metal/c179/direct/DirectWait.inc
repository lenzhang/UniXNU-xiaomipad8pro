/* SPDX-License-Identifier: MIT */
#pragma once
#include <os/log.h>
#include <IOKit/IOReturn.h>
#include <system_error>
#include <atomic>
#include <chrono>
#include <cstdio>

// CPU-side dependency waits (submission, events, fences, resource and handler waits): these are the ones that can form a
// cycle with the caller, so they give up fast and the timeout counter names the path.
constexpr auto directWaitLimit = std::chrono::milliseconds(2000);
// Waits for the GPU to retire work already submitted: long kernels are legitimate, so these keep the engine's
// previous 5 s bound (a hung GPU still ends, as before).
constexpr auto directGpuWaitLimit = std::chrono::milliseconds(5000);
// Waits for whole operations that are legitimately long: a command buffer's completion or scheduling behind earlier
// queued work (each internal step is itself bounded above), and runtime source compilation of large shaders.
constexpr auto directLongWaitLimit = std::chrono::milliseconds(60000);
constexpr auto directCompileWaitLimit = directLongWaitLimit;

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
        if (engine.wait(fence, directGpuWaitLimit))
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
