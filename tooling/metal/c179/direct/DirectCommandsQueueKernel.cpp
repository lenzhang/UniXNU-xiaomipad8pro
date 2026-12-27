/* SPDX-License-Identifier: MIT */
// The bundle host's simulated kernel (DirectBundleInterposer.cpp) with PianoA830's submission queues in front of it: ids 1 to 7, a job
// only on an open queue, jobs held in flight on request, and a GPU recovery that discards the job in front with what the same
// queue has in flight behind it while every other queue's jobs run (NativeAdrenoSubmit::plan and replay).
#include "DirectCommandsQueueKernel.hpp"

#include <IOKit/IOKitLib.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

static IOReturn countedCall(io_connect_t, uint32_t, const void*, size_t, void*, size_t*);
// Its own entry becomes hostCall. INTERPOSE(countedCall, ...), without arguments, keeps the name and takes the function below.
#define countedCall(...) hostCall(__VA_ARGS__)
#include "DirectBundleInterposer.cpp"
#undef countedCall

namespace queue_kernel {
constexpr size_t header = 8; // of the tunnel: magic, method
struct State {
    std::mutex mutex;
    std::condition_variable changed;
    std::set<uint64_t> open{0}, discarded;
    std::map<uint64_t, uint64_t> behind; // The mocks behind number render and compute fences alike: theirs, by this kernel's.
    std::vector<QueueJob> jobs, inflight;
    bool held = false, hang = false;
    uint64_t culprit = 0;
};
[[clang::no_destroy]] State state;

// With state.mutex held. The watchdog found the ring standing in the culprit.
void recover()
{
    const auto culprit = std::ranges::find(state.inflight, state.culprit, &QueueJob::fence);
    if (state.culprit && culprit != state.inflight.end())
        for (auto job = culprit; job != state.inflight.end(); ++job)
            if (job->queue == culprit->queue)
                state.discarded.insert(job->fence);
    state.culprit = 0;
}
} // namespace queue_kernel

static IOReturn countedCall(io_connect_t connection, uint32_t selector, const void* input, size_t length,
                            void* output, size_t* outputLength)
{
    using namespace queue_kernel;
    const auto forward = [&](const void* record) {
        return hostCall(connection, selector, record, length, output, outputLength);
    };
    if (connection != hostConnection || selector != tunnelSelector || !input || length < header)
        return forward(input);
    uint32_t method = 0;
    std::memcpy(&method, static_cast<const char*>(input) + 4, sizeof(method));
    const auto* payload = static_cast<const char*>(input) + header;
    const size_t bytes = length - header;
    if (method == NativeAdrenoMethodCreateQueue || method == NativeAdrenoMethodCloseQueue) {
        std::lock_guard lock(state.mutex);
        uint64_t id = 0;
        if (bytes != sizeof(id))
            return kIOReturnBadArgument;
        std::memcpy(&id, payload, sizeof(id));
        if (method == NativeAdrenoMethodCloseQueue)
            return id && state.open.erase(id) ? kIOReturnSuccess : kIOReturnBadArgument;
        for (id = 1; id < NativeAdrenoAbiMaxQueues; ++id)
            if (state.open.insert(id).second)
                return reply(output, outputLength, NativeAdrenoAbiQueueReply{id});
        return kIOReturnNoResources;
    }
    if (method == NativeAdrenoMethodSubmitJob && bytes >= sizeof(NativeAdrenoAbiSubmitJob)) {
        std::lock_guard lock(state.mutex);
        std::vector<char> record(static_cast<const char*>(input), static_cast<const char*>(input) + length);
        NativeAdrenoAbiSubmitJob head{};
        std::memcpy(&head, record.data() + header, sizeof(head));
        if (!state.open.contains(head.queue))
            return kIOReturnBadArgument;
        const auto queue = std::exchange(head.queue, 0); // the mock behind knows queue 0 only
        if (head.wait_fence)
            head.wait_fence = state.behind[head.wait_fence];
        std::memcpy(record.data() + header, &head, sizeof(head));
        const auto status = forward(record.data());
        if (status == kIOReturnSuccess) {
            auto& answer = *static_cast<NativeAdrenoAbiSubmitReply*>(output);
            const QueueJob job{state.jobs.size() + 1, queue};
            state.behind[job.fence] = std::exchange(answer.fence, job.fence);
            state.jobs.push_back(job);
            state.inflight.push_back(job);
            if (std::exchange(state.hang, false))
                state.culprit = job.fence;
            state.changed.notify_all();
        }
        return status;
    }
    if (method == NativeAdrenoMethodWaitFence && bytes == sizeof(NativeAdrenoAbiWaitFence)) {
        std::unique_lock lock(state.mutex);
        NativeAdrenoAbiWaitFence wait{};
        std::memcpy(&wait, payload, sizeof(wait));
        const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(std::min<uint64_t>(wait.timeout_ns, 20000000000));
        const auto find = [&] { return std::ranges::find(state.inflight, wait.fence, &QueueJob::fence); };
        while (state.held && find() != state.inflight.end())
            if (!wait.timeout_ns || state.changed.wait_until(lock, until) == std::cv_status::timeout)
                return kIOReturnTimeout;
        if (const auto job = find(); job != state.inflight.end()) {
            const auto hung = std::ranges::find(state.inflight, state.culprit, &QueueJob::fence);
            if (state.culprit && hung <= job)
                recover();
            // One ring: the jobs in front are over too, and the mock runs them in its order.
            for (bool last = false; !last;) {
                const auto fence = state.inflight.front().fence;
                const NativeAdrenoAbiWaitFence drain{state.behind[fence], 1000000000};
                std::vector<char> record(static_cast<const char*>(input), static_cast<const char*>(input) + length);
                std::memcpy(record.data() + header, &drain, sizeof(drain));
                if (const auto status = forward(record.data()); status != kIOReturnSuccess)
                    return status;
                state.inflight.erase(state.inflight.begin());
                last = fence == wait.fence;
            }
        }
        return state.discarded.contains(wait.fence) ? NativeAdrenoAbiFenceDiscarded :
               wait.fence && wait.fence <= state.jobs.size() ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    return forward(input);
}

extern "C" size_t queueKernelJobs(QueueJob* jobs, size_t capacity)
{
    std::lock_guard lock(queue_kernel::state.mutex);
    const auto& all = queue_kernel::state.jobs;
    std::copy_n(all.begin(), std::min(capacity, all.size()), jobs);
    return all.size();
}

extern "C" void queueKernelHang()
{
    std::lock_guard lock(queue_kernel::state.mutex);
    queue_kernel::state.hang = true;
}

extern "C" void queueKernelHold(bool held)
{
    std::lock_guard lock(queue_kernel::state.mutex);
    queue_kernel::state.held = held;
    queue_kernel::state.changed.notify_all();
}

extern "C" size_t queueKernelInFlight()
{
    std::lock_guard lock(queue_kernel::state.mutex);
    return queue_kernel::state.inflight.size();
}
