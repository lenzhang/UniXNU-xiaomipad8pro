/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace piano::a830::detail {

class Transport;

// The kernel's submission queues of one connection (ABI CreateQueue). A recovery discards the job the GPU stood in with what the
// same queue put behind it and replays every other queue's jobs (NativeAdrenoSubmit::plan), so two Metal queues must not have work
// in flight under one id.
//
// A connection gets NativeAdrenoAbiMaxQueues - 1 ids and a process may make any number of Metal queues, so an id is leased for as
// long as a queue has unretired jobs, not for the queue's life. An external client has at most six jobs in flight
// (NativeAdrenoSubmitMaxExtInflight) and needs no more ids than that. The ids stay with the connection, and a queue gets the one it
// had again unless another queue has it: as many queues as there are ids keep theirs.
class SubmitQueues {
public:
    // What each job of a queue holds until its outcome is known. Two queues never share one.
    using Lease = std::shared_ptr<const uint64_t>;

    // The one set of this connection.
    static std::shared_ptr<SubmitQueues> of(const std::shared_ptr<Transport>& transport);
    explicit SubmitQueues(std::weak_ptr<Transport> transport) : transport_(std::move(transport)) {}

private:
    friend class SubmitQueue;
    struct Slot {
        uint64_t id;
        std::weak_ptr<const uint64_t> lease;
    };
    // `last`: the id the queue had, or 0.
    Lease take(uint64_t last);
    std::mutex mutex_;
    std::weak_ptr<Transport> transport_;
    std::vector<Slot> slots_; // the longest unused first
    bool all_created_ = false;
};

// The identity of one Metal command queue. Destroying it makes no kernel call and waits for nothing: jobs still in flight keep
// their lease.
class SubmitQueue {
public:
    // The queue's lease while one of its jobs lives, else a new one.
    SubmitQueues::Lease lease(SubmitQueues& queues);

private:
    std::mutex mutex_;
    std::weak_ptr<const uint64_t> lease_;
    uint64_t last_ = 0;
};

// The queue whose command buffer this thread runs. Work outside a scope (an upload on the client's thread, a client of the engine
// without Metal queues) uses the connection's queue 0.
class SubmitQueueScope {
public:
    explicit SubmitQueueScope(std::shared_ptr<SubmitQueue> queue);
    ~SubmitQueueScope();
    SubmitQueueScope(const SubmitQueueScope&) = delete;
    SubmitQueueScope& operator=(const SubmitQueueScope&) = delete;

    // Null outside a scope.
    static SubmitQueues::Lease lease(SubmitQueues& queues);

private:
    std::shared_ptr<SubmitQueue> previous_;
};

} // namespace piano::a830::detail
