/* SPDX-License-Identifier: MIT */
// Metal queues on one connection, from SubmitQueueScope through the renderer and the compute engine to the SubmitJob record. The
// kernel double keeps PianoA830's queue rules: ids 1 to 7, a job only on an open queue, and a recovery that discards the job in front
// with what the same id has in flight behind it (NativeAdrenoSubmit::plan).
#include "iokit.hpp"
#include "DriverStats.hpp"
#include "GpuTiming.hpp"
#include "render/DirectRenderEngine.hpp"
#include "render/DirectRenderMock.hpp"
#include "spirv_file.hpp"
#include "transport.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>

using namespace piano::a830;
using namespace piano::a830::render;
using piano::a830::detail::SubmitQueue;
using piano::a830::detail::SubmitQueues;
using piano::a830::detail::SubmitQueueScope;

namespace {

void require(bool condition, const char* what)
{
    if (!condition)
        throw std::runtime_error(what);
}

struct QueueKernel final : piano::a830::detail::Transport {
    explicit QueueKernel(unsigned ids = NativeAdrenoAbiMaxQueues - 1, unsigned drop_compute = 0)
        : mock(true, {.max_jobs = 16, .discard_on_submit = drop_compute}), ids(ids) {}

    struct Job {
        uint64_t fence, queue;
    };
    test::GraphicsMock mock;
    unsigned ids; // that CreateQueue gives out
    std::set<uint64_t> open{0};
    std::vector<Job> issued;   // every accepted job
    std::vector<Job> inflight;
    std::set<uint64_t> discarded;
    unsigned creates = 0, closes = 0;
    std::function<IOReturn(uint64_t queue)> refuse; // before the job reaches the ring
    std::function<IOReturn()> after_submit;         // the job runs, its reply says otherwise

    // The GPU stands in `fence`: that queue's jobs from there on are over, the others run again under their fences.
    void hang(uint64_t fence)
    {
        const auto culprit = std::ranges::find(inflight, fence, &Job::fence);
        require(culprit != inflight.end(), "the culprit is in flight");
        for (auto job = culprit; job != inflight.end(); ++job)
            if (job->queue == culprit->queue)
                discarded.insert(job->fence);
    }

    IOReturn call(unsigned method, const void* in, size_t size, void* out, size_t* used) override
    {
        if (method == NativeAdrenoMethodCreateQueue) {
            // The dispatch table's exact sizes: an 8-byte record in, an 8-byte reply out.
            if (!in || size != sizeof(NativeAdrenoAbiQueue) || !out || !used || *used != sizeof(NativeAdrenoAbiQueueReply))
                return kIOReturnBadArgument;
            ++creates;
            for (uint64_t id = 1; id <= ids; ++id)
                if (open.insert(id).second) {
                    std::memcpy(out, &id, sizeof(id));
                    return kIOReturnSuccess;
                }
            return kIOReturnNoResources;
        }
        if (method == NativeAdrenoMethodCloseQueue) {
            ++closes;
            uint64_t id = 0;
            std::memcpy(&id, in, sizeof(id));
            return id && open.erase(id) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        if (method == NativeAdrenoMethodSubmitJob) {
            NativeAdrenoAbiSubmitJob head{};
            require(size >= sizeof(head), "a whole record");
            std::memcpy(&head, in, sizeof(head));
            if (!open.contains(head.queue))
                return kIOReturnBadArgument;
            if (refuse)
                if (const auto status = refuse(head.queue); status != kIOReturnSuccess)
                    return status;
            const auto queue = std::exchange(head.queue, 0); // GraphicsMock knows no queues.
            std::vector<std::byte> record(static_cast<const std::byte*>(in), static_cast<const std::byte*>(in) + size);
            std::memcpy(record.data(), &head, sizeof(head));
            const auto status = mock.call(method, record.data(), size, out, used);
            if (status == kIOReturnSuccess) {
                const Job job{static_cast<const NativeAdrenoAbiSubmitReply*>(out)->fence, queue};
                issued.push_back(job);
                inflight.push_back(job);
                if (after_submit)
                    return after_submit();
            }
            return status;
        }
        if (method == NativeAdrenoMethodWaitFence) {
            const auto wait = *static_cast<const NativeAdrenoAbiWaitFence*>(in);
            const auto status = mock.call(method, in, size, out, used);
            const auto job = std::ranges::find(inflight, wait.fence, &Job::fence);
            if (status == kIOReturnSuccess && job != inflight.end())
                inflight.erase(inflight.begin(), job + 1); // one ring
            return status == kIOReturnSuccess && discarded.contains(wait.fence) ? NativeAdrenoAbiFenceDiscarded : status;
        }
        return mock.call(method, in, size, out, used);
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        return mock.map_cpu(token, coherent, address, bytes);
    }
    IOReturn unmap_cpu(unsigned token, uintptr_t address) override { return mock.unmap_cpu(token, address); }
};

// One process: the renderer and the compute engine on one connection, as MetalBackend makes them.
struct Process {
    std::shared_ptr<QueueKernel> kernel;
    Engine compute;
    DirectRenderEngine renderer;
    // drop_compute: the compute job, counted from 1, that a recovery discards.
    explicit Process(unsigned ids = NativeAdrenoAbiMaxQueues - 1, unsigned drop_compute = 0)
        : kernel(std::make_shared<QueueKernel>(ids, drop_compute)), compute(kernel, {0x140000000, 0x40000000}),
          renderer(kernel, {0x100000000, 0x40000000}) {}
};

// A command buffer of `queue`. Its passes are clears of its own target, so what ran is what the target holds.
struct Buffer4 {
    Process& process;
    std::shared_ptr<SubmitQueue> queue;
    std::shared_ptr<RenderCompletion> completion = std::make_shared<RenderCompletion>(
        std::make_shared<piano::a830::detail::timing::EndpointRecords>());
    std::shared_ptr<int> residency = std::make_shared<int>(0);
    RenderBuffer source = process.renderer.allocate(64), target = process.renderer.allocate(64);

    Buffer4(Process& process, std::shared_ptr<SubmitQueue> queue, uint8_t value) : process(process), queue(std::move(queue))
    {
        std::memset(source.contents().data(), value, 64);
        std::memset(target.contents().data(), 0, 64);
    }
    template <class Work>
    auto in(Work&& work)
    {
        SubmitQueueScope scope(queue);
        RenderResidencyScope resident(residency, completion);
        return work();
    }
    uint64_t blit()
    {
        return in([&] {
            process.renderer.blit_pipelined(std::array{Blit{{source}, {target}, 64}}, "queue-test");
            process.renderer.submit_queued();
            return process.kernel->issued.back().fence;
        });
    }
    void pass(const RenderBuffer& surface)
    {
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
        pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm, .load = tiler::LoadAction::Clear,
                                    .store = tiler::StoreAction::Store, .backing = {.storage = {surface}, .row_pitch = 256}};
        const auto commands = process.renderer.encode(RenderEncoder(pass));
        in([&] { process.renderer.submit_pipelined(commands); });
    }
    bool ran() { return std::ranges::equal(target.contents().first(64), source.contents().first(64)); }
};

std::vector<uint32_t> spirv; // vadd

// A compute job with memory of its own.
Fence dispatch(Process& process, const std::shared_ptr<SubmitQueue>& queue)
{
    SubmitQueueScope scope(queue);
    std::array<Binding, 3> bindings;
    for (unsigned i = 0; i < bindings.size(); ++i)
        bindings[i] = {i, process.compute.allocate(4096), 0, 4096};
    return process.compute.dispatch(process.compute.compile(spirv), bindings, {1, 1, 1});
}

std::shared_ptr<SubmitQueue> queue() { return std::make_shared<SubmitQueue>(); }

// Render, blit and compute jobs of one queue carry one id, and another queue's a different one.
void identity()
{
    Process p;
    const auto a = queue(), b = queue();
    Buffer4 first(p, a, 0x11), second(p, b, 0x22);
    const auto& jobs = p.kernel->issued;
    first.blit();
    second.blit();
    p.renderer.drain(); // The two mocks number their fences alike: one has work in flight at a time.
    const auto fence = dispatch(p, a), last = dispatch(p, b);
    require(jobs.size() == 4, "four jobs");
    const auto id = jobs[0].queue, id2 = jobs[1].queue;
    require(id && id2 && id != id2, "two Metal queues, two kernel queues");
    require(jobs[2].queue == id && jobs[3].queue == id2, "a compute job has its queue's id");
    require(p.compute.wait(fence) && p.compute.wait(last), "both compute jobs end");
    Buffer4 third(p, a, 0x33), fourth(p, b, 0x44);
    third.pass(p.renderer.allocate(8192));
    fourth.pass(p.renderer.allocate(8192)); // may not share the job of the pass in front of it
    p.renderer.submit_queued();
    require(jobs.size() == 6 && jobs[4].queue == id && jobs[5].queue == id2, "a render job too, one for each queue");
    p.renderer.drain();
    require(first.ran() && second.ran(), "both queues' copies");
    // Work of no Metal queue stays on the connection's own.
    p.renderer.blit(Blit{{first.source}, {second.target}, 64}, "client");
    require(jobs.back().queue == 0 && p.kernel->creates == 2, "queue 0 without a scope");
}

// Queues that go idle between frames keep their ids, whichever comes first.
void stable_ids()
{
    Process p;
    std::shared_ptr<SubmitQueue> queues[] = {queue(), queue(), queue()};
    std::map<unsigned, std::set<uint64_t>> ids;
    for (unsigned frame = 0; frame < 6; ++frame)
        for (unsigned i = 0; i < 3; ++i) {
            const auto which = (frame + i) % 3;
            Buffer4 buffer(p, queues[which], 1);
            buffer.blit();
            ids[which].insert(p.kernel->issued.back().queue);
            buffer.in([&] { p.renderer.drain(); });
        }
    require(ids[0].size() == 1 && ids[1].size() == 1 && ids[2].size() == 1, "each keeps one id");
    require(*ids[0].begin() != *ids[1].begin() && *ids[1].begin() != *ids[2].begin() && *ids[0].begin() != *ids[2].begin(),
            "of its own");
}

// Two passes of one queue still share a job; the split is between queues only.
void batching()
{
    Process p;
    Buffer4 a(p, queue(), 1), b(p, queue(), 2);
    std::vector<RenderBuffer> surfaces;
    for (unsigned i = 0; i < 4; ++i)
        surfaces.push_back(p.renderer.allocate(8192));
    a.pass(surfaces[0]);
    a.pass(surfaces[1]);
    b.pass(surfaces[2]);
    b.pass(surfaces[3]);
    p.renderer.submit_queued();
    const auto& jobs = p.kernel->issued;
    require(jobs.size() == 2 && jobs[0].queue != jobs[1].queue && p.kernel->mock.stats().passes == 4,
            "one job of two passes for each queue");
    p.renderer.drain();

    // What a client's thread left queued goes ahead as a job of its own, not counted as one of the buffer that sends it.
    Buffer4 upload(p, nullptr, 3);
    upload.pass(surfaces[0]);
    std::atomic<uint32_t> own{0};
    {
        driver_stats::JobAttribution attribution(own);
        a.pass(surfaces[1]);
        a.in([&] { p.renderer.submit_queued(); });
    }
    require(jobs.size() == 4 && !jobs[2].queue && jobs[3].queue == jobs[0].queue && own == 1,
            "an upload of no queue is not in the buffer's job or in its count");
    p.renderer.drain();
}

// fault.bystanders-live-on inside one process, and fault.endless-kernel's share of it: the hung queue's buffers fail, whoever
// retires them, and the sibling's buffer completes with its bytes.
void sibling_recovery()
{
    Process p;
    const auto a = queue(), b = queue();
    Buffer4 hung(p, a, 0x11), behind(p, a, 0x33), sibling(p, b, 0x22), next(p, b, 0x44);
    const auto culprit = hung.blit();
    sibling.blit();
    behind.blit();
    p.kernel->hang(culprit);
    sibling.in([&] { p.renderer.drain(); }); // must not fail for a job of another command buffer
    require(sibling.completion->ready() && !sibling.completion->discarded && sibling.ran(), "the sibling completes");
    require(hung.completion->ready() && hung.completion->discarded, "the hung buffer is told");
    require(behind.completion->ready() && behind.completion->discarded, "so is the one behind it");
    next.blit();
    next.in([&] { p.renderer.drain(); });
    require(!next.completion->discarded && next.ran() && !p.renderer.lost(), "the connection goes on");

    // The queue that hung works again (Metal 4: "the next commit is not affected").
    Buffer4 again(p, a, 0x55);
    again.blit();
    again.in([&] { p.renderer.drain(); });
    require(!again.completion->discarded && again.ran(), "the failed queue's next buffer");

    // Its own drain does say so.
    Buffer4 own(p, a, 0x66);
    p.kernel->hang(own.blit());
    bool failed = false;
    try {
        own.in([&] { p.renderer.drain(); });
    } catch (const std::system_error& error) {
        failed = error.code().value() == NativeAdrenoAbiFenceDiscarded;
    }
    require(failed && own.completion->discarded, "a buffer's own dropped job fails it");
}

// The same between compute queues: a wait for one queue's fence passes the other's dropped job.
void compute_sibling()
{
    const auto a = queue(), b = queue();
    {
        Process p(NativeAdrenoAbiMaxQueues - 1, 1);
        const auto dropped = dispatch(p, a), kept = dispatch(p, b);
        require(p.compute.wait(kept), "the sibling's fence");
        require(p.compute.fence_status(kept) == FenceStatus::completed && p.compute.fence_status(dropped) == FenceStatus::discarded,
                "each fence has its own outcome");
        require(!p.compute.lost() && !p.compute.has_unretired_work() && p.compute.wait(dispatch(p, a)), "the engine goes on");
    }
    // A dropped job in front of a job of the same queue still fails the wait.
    Process p(NativeAdrenoAbiMaxQueues - 1, 1);
    const auto lost = dispatch(p, a), tail = dispatch(p, a);
    bool failed = false;
    try {
        (void)p.compute.wait(tail);
    } catch (const std::system_error& error) {
        failed = error.code().value() == NativeAdrenoAbiFenceDiscarded;
    }
    require(failed && p.compute.fence_status(lost) == FenceStatus::discarded, "the queue's own prefix");
}

// A second hang while the first recovery's survivors run again takes its own queue only.
void loss_during_replay()
{
    Process p;
    Buffer4 a(p, queue(), 0x11), b(p, queue(), 0x22), c(p, queue(), 0x33);
    const auto first = a.blit(), second = b.blit();
    c.blit();
    p.kernel->hang(first);
    p.kernel->hang(second);
    c.in([&] { p.renderer.drain(); });
    require(a.completion->discarded && b.completion->discarded && !c.completion->discarded && c.ran(),
            "both culprits fail once, the third queue completes");
}

// Any number of queues: an id is leased for as long as its queue has work.
void many_queues()
{
    constexpr unsigned Ids = 7; // a kernel with fewer than the queues in flight
    Process p(Ids);
    for (unsigned i = 0; i < 300; ++i) {
        Buffer4 buffer(p, queue(), uint8_t(i | 1));
        buffer.blit();
        buffer.in([&] { p.renderer.drain(); });
        require(buffer.ran() && p.kernel->issued.back().queue, "each has an id of its own");
    }
    require(p.kernel->creates == Ids + 1 && p.kernel->closes == 0, "seven ids serve them, NoResources is asked for once");

    // More queues with work in flight than ids: the rest shares the connection's queue, nobody is refused.
    std::vector<std::unique_ptr<Buffer4>> busy;
    p.kernel->issued.clear();
    for (unsigned i = 0; i < 9; ++i) {
        busy.push_back(std::make_unique<Buffer4>(p, queue(), uint8_t(i + 1)));
        busy.back()->blit();
    }
    std::set<uint64_t> ids;
    for (const auto& job : p.kernel->issued)
        ids.insert(job.queue);
    require(p.kernel->issued.size() == 9 && ids.size() == Ids + 1, "seven leases and the shared queue");
    p.renderer.drain();
    for (const auto& buffer : busy)
        require(buffer->ran(), "all nine complete");
    require(p.kernel->creates == Ids + 1, "and no kernel call before each job");
}

// A Metal queue released with a job in flight: no kernel call, no wait, and nobody else gets the id before the job is over.
void delayed_close()
{
    Process p(2);
    auto a = queue();
    const std::weak_ptr<SubmitQueue> gone = a;
    Buffer4 last(p, std::move(a), 0x11);
    const auto fence = last.blit();
    const auto id = p.kernel->issued.back().queue;
    last.queue.reset();
    require(gone.expired() && p.kernel->closes == 0 && p.kernel->inflight.size() == 1, "the queue goes, its job stays");
    Buffer4 b(p, queue(), 0x22), c(p, queue(), 0x33);
    b.blit();
    require(p.kernel->issued.back().queue != id, "not the id of a job in flight");
    p.kernel->hang(fence);
    b.in([&] { p.renderer.drain(); });
    require(last.completion->discarded && !b.completion->discarded && b.ran(), "a released queue's failure is its own");
    c.blit();
    require(p.kernel->issued.back().queue == id, "the id is used again");
    c.in([&] { p.renderer.drain(); });
    require(c.ran() && !c.completion->discarded, "and carries nothing over");
}

// What never reached the ring gives its lease back and touches no sibling.
void failed_enqueue()
{
    Process p(1);
    Buffer4 a(p, queue(), 0x11);
    p.kernel->refuse = [](uint64_t) { return kIOReturnUnsupported; };
    bool failed = false;
    try {
        a.blit();
    } catch (const std::exception&) {
        failed = true;
    }
    p.kernel->refuse = nullptr;
    require(failed && p.kernel->issued.empty(), "the enqueue fails");
    require(p.renderer.pending_count() == 0 && !p.renderer.lost(), "nothing is left pending");
    Buffer4 b(p, queue(), 0x22);
    b.blit();
    require(p.kernel->issued.back().queue == 1, "the only id is free again");
    b.in([&] { p.renderer.drain(); });
    require(b.ran() && !b.completion->discarded, "the sibling");

    p.kernel->refuse = [](uint64_t) { return kIOReturnNoMemory; };
    failed = false;
    try {
        (void)dispatch(p, queue());
    } catch (const std::exception&) {
        failed = true;
    }
    p.kernel->refuse = nullptr;
    require(failed && !p.compute.lost() && !p.compute.has_unretired_work(), "a refused compute job");
    require(p.compute.wait(dispatch(p, queue())) && p.kernel->issued.back().queue == 1, "gives its id back too");
}

// Encoded work that is dropped before a submission takes no id and leaves no memory behind.
void abandoned()
{
    Process p;
    const auto surface = p.renderer.allocate(8192);
    const auto bos = p.kernel->mock.stats().live_bos;
    {
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
        pass.colors[0] = Attachment{.format = rop::PixelFormat::BGRA8Unorm, .load = tiler::LoadAction::Clear,
                                    .store = tiler::StoreAction::Store, .backing = {.storage = {surface}, .row_pitch = 256}};
        SubmitQueueScope scope(queue());
        (void)p.renderer.encode(RenderEncoder(pass));
    }
    require(p.kernel->creates == 0 && p.kernel->issued.empty(), "no id for an encoding");
    require(p.kernel->mock.stats().live_bos <= bos + 1, "only the pooled command memory stays");
}

// The doorbell rang and the reply was lost: nobody can tell the job is over, so its queue's id is not given out again.
void ambiguous_doorbell()
{
    Process p;
    p.kernel->after_submit = [] { return kIOReturnIOError; };
    bool failed = false;
    try {
        (void)dispatch(p, queue());
    } catch (const std::exception&) {
        failed = true;
    }
    p.kernel->after_submit = nullptr;
    require(failed && p.compute.lost(), "the engine is lost");
    require(p.kernel->inflight.size() == 1 && p.kernel->inflight[0].queue, "the job is in flight on its queue");
    const auto lost = p.kernel->inflight[0].queue;
    Buffer4 other(p, queue(), 0x22);
    other.blit();
    require(p.kernel->issued.back().queue && p.kernel->issued.back().queue != lost, "another queue, another id");
}

// The lease and the owners of a command buffer go once, with its last job.
void released_once()
{
    Process p;
    const auto a = queue();
    std::weak_ptr<int> owner;
    std::shared_ptr<RenderCompletion> completion;
    {
        Buffer4 buffer(p, a, 0x11);
        owner = buffer.residency;
        completion = buffer.completion;
        buffer.blit();
        buffer.blit();
        require(!completion->ready(), "two jobs in flight");
        p.kernel->hang(p.kernel->issued.front().fence);
        Buffer4 sibling(p, queue(), 0x22);
        sibling.blit();
        sibling.in([&] { p.renderer.drain(); });
        require(sibling.ran() && completion->ready() && completion->discarded, "the sibling retires both");
    }
    require(p.renderer.pending_count() == 0, "nothing pending");
    require(!owner.expired(), "the owners wait for the command buffer's completion");
    completion->take_owners();
    require(owner.expired(), "and go with it");
    auto pool = SubmitQueues::of(p.kernel);
    require(a->lease(*pool).use_count() == 1, "no job holds the lease");
}

// A kernel without queues keeps every client on queue 0.
void no_queues()
{
    Process p(0);
    Buffer4 a(p, queue(), 1), b(p, queue(), 2);
    a.blit();
    b.blit();
    require(p.kernel->issued[0].queue == 0 && p.kernel->issued[1].queue == 0 && p.kernel->creates == 1, "queue 0, asked once");
    p.renderer.drain();
    require(a.ran() && b.ran(), "both run");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
        return std::printf("usage: %s VADD.spv [CASE]\n", argv[0]), 2;
    const std::pair<const char*, void (*)()> cases[] = {
        {"identity", identity}, {"stable-ids", stable_ids}, {"batching", batching}, {"sibling-recovery", sibling_recovery},
        {"compute-sibling", compute_sibling}, {"loss-during-replay", loss_during_replay}, {"many-queues", many_queues},
        {"delayed-close", delayed_close}, {"failed-enqueue", failed_enqueue}, {"abandoned", abandoned},
        {"ambiguous-doorbell", ambiguous_doorbell}, {"released-once", released_once}, {"no-queues", no_queues},
    };
    unsigned passed = 0, failed = 0;
    spirv = read_spirv(argv[1]);
    for (const auto& [name, run] : cases) {
        if (argc > 2 && std::strcmp(argv[2], name))
            continue;
        try {
            run();
            ++passed;
        } catch (const std::exception& error) {
            ++failed;
            std::printf("FAIL %s: %s\n", name, error.what());
        }
    }
    std::printf("iokit queues: %u passed, %u failed\n", passed, failed);
    return failed || !passed;
}
