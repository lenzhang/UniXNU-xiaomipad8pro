/* SPDX-License-Identifier: MIT */
#include "direct_defaults.h"
#include <chrono>
#include <condition_variable>
#include <deque>

@interface NAMDirectSharedEvent : NAMDirectObject <MTLSharedEvent>
@end

@implementation NAMDirectSharedEvent {
    struct Notification {
        dispatch_queue_t queue;
        MTLSharedEventNotificationBlock block;
    };
    std::mutex _mutex;
    std::condition_variable _changed;
    uint64_t _value;
    std::multimap<uint64_t, Notification> _notifications;
}
- (uint64_t)signaledValue
{
    const std::lock_guard lock(_mutex);
    return _value;
}
- (void)setSignaledValue:(uint64_t)value
{
    {
        const std::lock_guard lock(_mutex);
        if (value <= _value)
            return;
        _value = value;
        auto pending = _notifications.upper_bound(value);
        for (auto it = _notifications.begin(); it != pending; ++it) {
            auto block = it->second.block;
            dispatch_async(it->second.queue, ^{ block(self, value); });
        }
        _notifications.erase(_notifications.begin(), pending);
    }
    _changed.notify_all();
}
- (void)notifyListener:(MTLSharedEventListener*)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
    if (!block)
        return;
    const std::lock_guard lock(_mutex);
    auto queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    if (value <= _value) {
        const uint64_t reached = _value;
        dispatch_async(queue, ^{ block(self, reached); });
    } else {
        _notifications.emplace(value, Notification{queue, [block copy]});
    }
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto maxWait = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    const auto wait = std::chrono::milliseconds(std::min<uint64_t>(milliseconds, maxWait.count()));
    std::unique_lock lock(_mutex);
    return _changed.wait_until(lock, now + wait, [&] { return _value >= value; });
}
- (MTLSharedEventHandle*)newSharedEventHandle { return nil; }
@end

@class NAMDirectQueue;

@interface NAMDirectCommandBuffer : NAMDirectObject <MTLCommandBuffer>
@property(nonatomic,strong) NAMDirectQueue* queue;
- (void)fail:(NSString*)reason;
- (void)fail:(NSString*)reason accounting:(piano::direct::FailureReason)kind detail:(const char*)detail;
- (BOOL)singleCompute;
- (void)markScheduled;
- (void)finishExecution;
- (BOOL)beginEncoder;
- (void)endEncoder:(void (^)(void))task;
- (void)endComputeEncoder:(native::Engine::Batch&&)batch trailingBarrier:(BOOL)barrier;
- (void)endBlitEncoder:(std::vector<render::Blit>&&)blits;
- (void)retainResource:(id)resource;
- (void)retainScene:(DirectSceneRef)scene;
@end

@interface NAMDirectQueue : NAMDirectObject <MTLCommandQueue>
- (void)queueBuffer:(NAMDirectCommandBuffer*)buffer task:(dispatch_block_t)task;
- (void)completedBuffer;
- (NAMDirectCommandBuffer*)takeComputeFollower;
@end

@implementation NAMDirectQueue {
    struct Submission {
        __weak NAMDirectCommandBuffer* buffer;
        dispatch_block_t task;
    };
    std::deque<Submission> _pending;
    bool _running;
}
- (void)advance
{
    if (_running)
        return;
    while (!_pending.empty()) {
        const auto& next = _pending.front();
        if (next.task) {
            _running = true;
            dispatch_async(gDirectDeviceState->worker, next.task);
        } else if (next.buffer) {
            return;
        }
        _pending.pop_front();
        if (_running)
            return;
    }
}
// Called only on the device worker. Claim an already committed, adjacent
// compute buffer without crossing an enqueue hole or another operation.
- (NAMDirectCommandBuffer*)takeComputeFollower
{
    @synchronized(self) {
        if (_pending.empty() || !_pending.front().task)
            return nil;
        auto* next = _pending.front().buffer;
        if (![next singleCompute])
            return nil;
        _pending.pop_front();
        return next;
    }
}
- (void)completedBuffer
{
    @synchronized(self) {
        _running = false;
        [self advance];
    }
}
- (void)queueBuffer:(NAMDirectCommandBuffer*)buffer task:(dispatch_block_t)task
{
    @synchronized(self) {
        auto entry = std::ranges::find_if(_pending, [&](const auto& submit) { return submit.buffer == buffer; });
        if (entry == _pending.end())
            _pending.push_back({buffer, task});
        else
            entry->task = task;
        [self advance];
    }
}
- (id<MTLCommandBuffer>)commandBuffer
{
    auto* buffer = [NAMDirectCommandBuffer new];
    buffer.device = self.device;
    buffer.queue = self;
    return buffer;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor*)descriptor
{
    (void)descriptor;
    return [self commandBuffer];
}
@end

@implementation NAMDirectCommandBuffer {
    native::Engine::Batch _compute;
    std::vector<DirectSceneRef> _scenes;
    std::vector<render::Blit> _blits;
    struct EventWait {
        NAMDirectSharedEvent* event;
        uint64_t value;
    };
    std::map<NSUInteger, EventWait> _waits;
    size_t _inlineBlitBytes;
    NSMutableArray<void (^)(void)>* _tasks;
    NSMutableSet* _residency;
    NSMutableArray<MTLCommandBufferHandler>* _scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler>* _doneHandlers;
    NSMutableArray<void (^)(void)>* _presents;
    dispatch_group_t _scheduled;
    dispatch_group_t _done;
    dispatch_group_t _handlersDone;
    MTLCommandBufferStatus _status;
    NSError* _error;
    bool _active;
    bool _didBatch;
    bool _singleCompute;
    bool _windowCompute;
    bool _pendingComputeBarrier;
    unsigned _tracedEncoders;
}
- (instancetype)init
{
    if ((self = [super init])) {
        _tasks = [NSMutableArray array];
        _scheduledHandlers = [NSMutableArray array];
        _doneHandlers = [NSMutableArray array];
        _presents = [NSMutableArray array];
        _scheduled = dispatch_group_create();
        _done = dispatch_group_create();
        _handlersDone = dispatch_group_create();
        dispatch_group_enter(_scheduled);
        dispatch_group_enter(_done);
        dispatch_group_enter(_handlersDone);
    }
    return self;
}
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferStatus)status { @synchronized(self) { return _status; } }
- (NSError*)error { @synchronized(self) { return _error; } }
- (void)fail:(NSString*)reason accounting:(piano::direct::FailureReason)kind detail:(const char*)detail
{
    bool recorded = false;
    @synchronized(self) {
        if (!_error) {
            _error = directError(reason);
            recorded = true;
            if (gDirectDeviceState->statsEnabled && gDirectDeviceState->reportedErrors.fetch_add(1) < 8)
                fprintf(stderr, "native-metal direct: command buffer failed: %s\n", reason.UTF8String);
        }
    }
    if (recorded) {
        if (detail && *detail) {
            piano::direct::record_failure(kind, detail);
        } else {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "op=command_buffer detail=%.220s",
                          reason ? reason.UTF8String : "unknown");
            piano::direct::record_failure(kind, buf);
        }
    }
}
- (void)fail:(NSString*)reason
{
    [self fail:reason accounting:piano::direct::FailureReason::command_buffer_failed detail:nullptr];
}
- (void)unsupported:(SEL)selector
{
    const char* name = sel_getName(selector);
    char detail[256];
    std::snprintf(detail, sizeof(detail), "class=%.96s selector=%.110s source=direct_command_buffer",
                  object_getClassName(self), name ?: "?");
    [self fail:@(name) accounting:piano::direct::FailureReason::selector_fallthrough detail:detail];
}
- (BOOL)beginEncoder
{
    @synchronized(self) {
        if (_active || _status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct command buffer cannot begin another encoder"];
            return NO;
        }
        _active = true;
        return YES;
    }
}
- (void)retainResource:(id)resource
{
    @synchronized(self) {
        if (_status >= MTLCommandBufferStatusCommitted)
            return;
        if (!_residency)
            _residency = [NSMutableSet set];
        [_residency addObject:resource];
    }
}
static_assert(native::direct_defaults::encoder_capacity == native::encoder_dispatch_limit);
static size_t directMaxDispatches()
{
    static const size_t limit = native::direct_defaults::resolve_max_dispatches(std::getenv("PIANO_DIRECT_MAX_DISPATCHES"));
    return limit;
}

// Diagnostic mode. Separate named AIR entry points without changing
// their grids, specialization or resource bindings. Keep one outstanding
// fence so the failed-wait diagnostic identifies a single launch.
static std::string_view directIsolationList()
{
    [[clang::no_destroy]] static const std::string names = std::getenv("PIANO_DIRECT_ISOLATE_KERNELS") ?: "";
    return names;
}

static bool directMergePasses()
{
    static const bool merge = [] {
        const char* value = std::getenv("PIANO_DIRECT_MERGE_PASSES");
        return (!value || std::strcmp(value, "1") == 0) && directIsolationList().empty();
    }();
    return merge;
}

// On by default, separately from within-pass pipelining (PIANO_DIRECT_PIPELINE_PASSES=0
// turns it off). Direct AIR buffer and image bindings have access masks and ranges.
// Opaque residency and scene references still require the conservative pass boundary.
// Needs pipelined dispatches and merged passes.
static bool directPipelinePasses()
{
    static const bool enabled = native::direct_defaults::resolve_pipeline_passes(
        std::getenv("PIANO_DIRECT_PIPELINE_PASSES"), std::getenv("PIANO_DIRECT_PIPELINE_DISPATCHES"),
        directMergePasses());
    return enabled;
}

static bool directTraceCompute()
{
    static const bool enabled = [] {
        const char* value = std::getenv("PIANO_DIRECT_TRACE_COMPUTE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

static bool directCoalesceCommands()
{
    static const bool enabled = [] {
        const char* value = std::getenv("PIANO_DIRECT_COALESCE_COMMANDS");
        return value && std::strcmp(value, "1") == 0 && directMergePasses();
    }();
    return enabled;
}

static unsigned directComputeDepth()
{
    return directIsolationList().empty() ? native::compute_window_depth() : 1u;
}

// An explicit legacy limit still controls every batch unless the caller
// opts into a larger ceiling for a single encoder. Never infer ownership
// from barrier_before, which can be clear across pipelined passes.
static size_t directChunkLimit(const native::Engine::Batch& batch)
{
    const auto ordinary = directMaxDispatches();
    if (!batch.single_encoder || !batch.blits.empty() || !directMergePasses() || directCoalesceCommands())
        return ordinary;
    static const size_t limit = native::direct_defaults::resolve_encoder_dispatches(
        std::getenv("PIANO_DIRECT_MAX_ENCODER_DISPATCHES"), std::getenv("PIANO_DIRECT_MAX_DISPATCHES") != nullptr,
        directMaxDispatches());
    return limit;
}

static size_t directChunkEnd(const native::Engine::Batch& batch, size_t first)
{
    const auto work = std::span(batch.dispatches);
    const auto end = first + std::min(work.size() - first, directChunkLimit(batch));
    // Each partial axis can double the physical region count. Bound the
    // expanded window too, without shrinking an existing ordinary chunk.
    if (end - first > directMaxDispatches()) {
        unsigned regions = 0;
        for (size_t i = first; i < end; ++i) {
            const auto& d = work[i];
            unsigned boxes = 1;
            if (d.threads && !d.indirect && d.pipeline) {
                const auto local = d.pipeline.threads_per_threadgroup();
                for (unsigned a = 0; a < 3; ++a)
                    if (local[a] && d.groups[a] > local[a] && d.groups[a] % local[a])
                        boxes *= 2;
            }
            regions += boxes;
            if (regions > native::encoder_dispatch_limit)
                return std::max(i, first + directMaxDispatches());
        }
    }
    // With merging enabled the engine consumes barrier_before in the IB.
    // It still emits clean/invalidate and waits before replacing CS state.
    if (!directMergePasses())
        for (size_t i = first + 1; i < end; ++i)
            if (work[i].barrier_before)
                return i;
    return end;
}

// Worker-local, bounded by the engine slots on the ordered ring.
// The engine owns DispatchStorage until retirement. The Metal tasks retain
// the source batches until every writeback in the prefix has been checked.
struct DirectComputeWindow {
    native::Engine& engine = *gDirectDeviceState->backend->compute;
    native::Fence previous, tail;
    unsigned pending = 0;
    size_t dispatches = 0, blits = 0;

    void drain()
    {
        if (!pending)
            return;
        if (!engine.wait(tail))
            throw std::runtime_error("Direct compute fence timed out");
        gDirectDeviceState->nativeDispatches += dispatches;
        gDirectDeviceState->nativeBlits += blits;
        dispatches = blits = pending = 0;
    }

    void issue(const native::Engine::Batch& batch, unsigned commands = 1)
    {
        const auto work = std::span(batch.dispatches);
        const auto copies = std::span(batch.blits);
        if (directTraceCompute())
            std::fprintf(stderr, "direct-batch dispatches=%zu blits=%zu pending=%u cap=%zu depth=%u commands=%u\n",
                         work.size(), copies.size(), pending, directChunkLimit(batch), directComputeDepth(), commands);
        size_t first = 0, firstBlit = 0;
        do {
            if (pending == directComputeDepth()) {
                // At depth 2+ leave one IB queued while the CPU prepares the
                // next prefix. Busy may already have retired previous. Its
                // fence remains waitable and the engine verifies every tag.
                if (pending >= 2) {
                    if (!engine.wait(previous))
                        throw std::runtime_error("Direct compute prefix timed out");
                    pending = 1;
                } else {
                    drain();
                }
            }
            size_t end = directChunkEnd(batch, first);
            // Blits on a split belong before the following dispatch.
            size_t endBlit = firstBlit;
            while (endBlit < copies.size() &&
                   (copies[endBlit].before_dispatch < end || end == work.size()))
                ++endBlit;
            try {
                previous = tail;
                try {
                    tail = engine.submit(work.subspan(first, end - first),
                        copies.subspan(firstBlit, endBlit - firstBlit), first);
                } catch (const native::ComputeIBTooLarge&) {
                    // The extra window has no blits. Fall back to the old
                    // chunk only on a known pre-submit capacity failure.
                    if (!copies.empty() || end - first <= directMaxDispatches())
                        throw;
                    end = first + directMaxDispatches();
                    tail = engine.submit(work.subspan(first, end - first), {}, first);
                }
            } catch (...) {
                // A later chunk can fail validation before its doorbell.
                // Retire accepted work even on that path.
                drain();
                throw;
            }
            ++pending;
            ++gDirectDeviceState->computeSubmits;
            dispatches += end - first;
            blits += endBlit - firstBlit;
            first = end;
            firstBlit = endBlit;
        } while (first < work.size());
    }

    void checkLoss()
    {
        if (engine.has_unretired_work()) {
            gDirectDeviceState->lost = true;
            gDirectDeviceState->backend->transport->abandon();
        }
    }
};

- (void)retainScene:(DirectSceneRef)scene
{
    @synchronized(self) {
        _scenes.push_back(std::move(scene));
    }
}
- (void)flushCompute
{
    if (_compute.dispatches.empty() && _compute.blits.empty())
        return;
    auto batch = std::make_shared<native::Engine::Batch>();
    std::swap(*batch, _compute);
    auto scenes = std::move(_scenes);
    _inlineBlitBytes = 0;
    _didBatch |= batch->dispatches.size() + batch->blits.size() > 1;
    [_tasks addObject:[^{
        for (const auto& scene : scenes)
            scene->checkReady();
        DirectComputeWindow window;
        try {
            window.issue(*batch);
            window.drain();
        } catch (...) {
            window.checkLoss();
            throw;
        }
    } copy]];
}
- (BOOL)appendInlineBlits:(std::span<const render::Blit>)operations
{
    // The manifest path preserves IOSurface generation and imported cache
    // ownership. Keep small, ordinary BO copies with adjacent compute work.
    constexpr size_t maxBlits = NativeAdrenoAbiMaxBuffers / 2;
    if (operations.size() > maxBlits - _compute.blits.size())
        return NO;
    size_t bytes = _inlineBlitBytes;
    for (const auto& op : operations) {
        const auto extent = uint64_t(op.row_bytes) * op.rows;
        if (op.source.buffer.is_imported() || op.destination.buffer.is_imported() ||
            extent > native::max_inline_blit_bytes - bytes)
            return NO;
        bytes += extent;
    }
    auto& engine = *gDirectDeviceState->backend->compute;
    auto bind = [&](const render::BufferView& view, bool readOnly) -> native::Binding {
        if (!view.buffer)
            return {};
        if (view.offset > view.buffer.size() || view.length > view.buffer.size() - view.offset)
            throw std::out_of_range("Direct inline blit exceeds its view");
        const auto length = view.length ? view.length : view.buffer.size() - view.offset;
        return {0, view.buffer.compute_binding(engine, readOnly), view.offset, length};
    };
    try {
        std::vector<native::Engine::Batch::Blit> converted;
        for (const auto& op : operations) {
            if (op.row_bytes && op.rows)
                converted.push_back({_compute.dispatches.size(), bind(op.source, true), bind(op.destination, false),
                                     op.row_bytes, op.rows, op.source_pitch, op.destination_pitch, op.fill});
        }
        _compute.blits.insert(_compute.blits.end(), std::make_move_iterator(converted.begin()),
                             std::make_move_iterator(converted.end()));
        _inlineBlitBytes = bytes;
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
    return YES;
}
- (void)flushBlits
{
    if (_blits.empty())
        return;
    auto operations = std::make_shared<std::vector<render::Blit>>();
    operations->swap(_blits);
    _didBatch |= operations->size() > 1;
    [_tasks addObject:[^{
        auto& engine = render::unwrap(gDirectDeviceState->backend->render);
        try {
            engine.blit(*operations);
            gDirectDeviceState->nativeBlits += operations->size();
        } catch (...) {
            gDirectDeviceState->lost = engine.lost();
            throw;
        }
    } copy]];
}
- (void)endEncoder:(void (^)(void))task
{
    @synchronized(self) {
        if (!_active || _status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct encoder ended outside an active command buffer"];
            return;
        }
        _active = false;
        if (task && !_error) {
            [self flushCompute];
            [self flushBlits];
            [_tasks addObject:[task copy]];
        }
    }
}
- (void)endComputeEncoder:(native::Engine::Batch&&)batch trailingBarrier:(BOOL)barrier
{
    @synchronized(self) {
        [self endEncoder:nil];
        if (_error)
            return;
        if (directTraceCompute()) {
            ++_tracedEncoders;
            std::fprintf(stderr, "direct-encoder dispatches=%zu trailing=%u\n",
                         batch.dispatches.size(), unsigned(barrier));
        }
        if (batch.dispatches.empty()) {
            _pendingComputeBarrier |= barrier;
            return;
        }
        if (!_blits.empty()) {
            if ([self appendInlineBlits:_blits])
                _blits.clear();
            else
                [self flushBlits];
        }
        // Preserve explicit barriers on either side (even across empty
        // encoders). Otherwise let the engine check the entire outstanding
        // epoch, including writes from nonadjacent encoders in this IB.
        batch.dispatches.front().barrier_before |= !directPipelinePasses() ||
            _pendingComputeBarrier || _residency != nil || !_scenes.empty();
        _pendingComputeBarrier = barrier;
        auto& work = _compute.dispatches;
        _compute.single_encoder = work.empty();
        work.insert(work.end(), std::make_move_iterator(batch.dispatches.begin()),
                                std::make_move_iterator(batch.dispatches.end()));
    }
}
- (void)endBlitEncoder:(std::vector<render::Blit>&&)blits
{
    @synchronized(self) {
        [self endEncoder:nil];
        if (_error || blits.empty())
            return;
        if (!_compute.dispatches.empty() && [self appendInlineBlits:blits])
            return;
        [self flushCompute];
        _blits.insert(_blits.end(), std::make_move_iterator(blits.begin()), std::make_move_iterator(blits.end()));
    }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    @synchronized(self) {
        if (_active || _status >= MTLCommandBufferStatusCommitted ||
            ![event isKindOfClass:NAMDirectSharedEvent.class] || event.device != self.device) {
            [self fail:@"Invalid Direct shared event signal"];
            return;
        }
        if (directTraceCompute())
            std::fprintf(stderr, "direct-sync kind=signal\n");
        auto* shared = (NAMDirectSharedEvent*)event;
        if (!_error) {
            [self flushCompute];
            [self flushBlits];
            [_tasks addObject:[^{ shared.signaledValue = value; } copy]];
        }
    }
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    @synchronized(self) {
        if (_active || _status >= MTLCommandBufferStatusCommitted ||
            ![event isKindOfClass:NAMDirectSharedEvent.class] || event.device != self.device) {
            [self fail:@"Invalid Direct shared event wait"];
            return;
        }
        if (!_error) {
            [self flushCompute];
            [self flushBlits];
            if (directTraceCompute())
                std::fprintf(stderr, "direct-sync kind=event_wait\n");
            _waits.emplace(_tasks.count, EventWait{(NAMDirectSharedEvent*)event, value});
            [_tasks addObject:[^{} copy]];
        }
    }
}
- (void)enqueue
{
    @synchronized(self) {
        if (_status == MTLCommandBufferStatusNotEnqueued) {
            _status = MTLCommandBufferStatusEnqueued;
            [self.queue queueBuffer:self task:nil];
        }
    }
}
- (void)addHandler:(MTLCommandBufferHandler)handler scheduled:(BOOL)scheduled
{
    if (!handler)
        return;
    @synchronized(self) {
        if (directTraceCompute())
            std::fprintf(stderr, "direct-sync kind=%s\n", scheduled ? "scheduled_handler" : "completed_handler");
        auto list = scheduled ? _scheduledHandlers : _doneHandlers;
        if (list)
            [list addObject:[handler copy]];
        else
            dispatch_async(gDirectDeviceState->callbacks, ^{ handler(self); });
    }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler scheduled:YES]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler scheduled:NO]; }
// Immutable once the commit has been published under the queue lock.
// In particular, this accessor must not take the command-buffer lock.
- (BOOL)singleCompute { return _singleCompute; }
- (void)markScheduled
{
    @synchronized(self) {
        _status = MTLCommandBufferStatusScheduled;
        for (MTLCommandBufferHandler handler in _scheduledHandlers)
            dispatch_async(gDirectDeviceState->callbacks, ^{ handler(self); });
        _scheduledHandlers = nil;
    }
    dispatch_group_leave(_scheduled);
}
// Only preclaimed single-IB commands can share a submission. Keep their
// original batches intact through completion, including validation failures.
- (unsigned)issueTogether:(NAMDirectCommandBuffer* const __strong*)commands available:(unsigned)available
                   window:(DirectComputeWindow&)window
{
    size_t total = 0;
    unsigned count = 0;
    for (; count < available; ++count) {
        const auto size = commands[count]->_compute.dispatches.size();
        if (size > directMaxDispatches() - total || commands[count].error)
            break;
        total += size;
    }
    if (count < 2)
        return 0;
    native::Engine::Batch combined;
    combined.dispatches.reserve(total);
    for (unsigned i = 0; i < count; ++i) {
        const auto& work = commands[i]->_compute.dispatches;
        const size_t start = combined.dispatches.size();
        combined.dispatches.insert(combined.dispatches.end(), work.begin(), work.end());
        // Replace the end timestamp + next IB preamble with the full
        // in-IB dependency. Never pipeline across command buffers.
        if (i)
            combined.dispatches[start].barrier_before = true;
    }
    try {
        window.issue(combined, count);
    } catch (const std::logic_error&) {
        // The combined batch fits one chunk. On pre-submit validation
        // failure, run separately to attribute the error to its owner.
        // Never retry ambiguous submissions or a failed wait.
        if (window.engine.has_unretired_work())
            throw;
        return 0;
    }
    return count;
}
- (void)runComputeWindow
{
    DirectComputeWindow window;
    // Only the leader can span multiple IBs. Issue it exactly once, outside
    // the retryable single-IB join. Already committed followers can use the
    // remaining slots after its last chunk, with the usual IB end + preamble.
    NAMDirectCommandBuffer* commands[native::max_compute_depth + 1] = {self};
    unsigned count = 1;
    try {
        unsigned issued = 0;
        if (!_singleCompute) {
            window.issue(_compute);
            ++issued;
        }
        const unsigned limit = window.pending == directComputeDepth() ? issued : issued + directComputeDepth();
        // The client can commit more commands during PM4 preparation.
        // Check again after each submit without waiting for new arrivals.
        bool coalesce = directCoalesceCommands();
        while (issued < limit) {
            while (count < limit && (coalesce || count == issued)) {
                auto* next = [_queue takeComputeFollower];
                if (!next)
                    break;
                commands[count++] = next;
                [next markScheduled];
            }
            if (issued == count)
                break;
            if (coalesce && count - issued > 1) {
                const auto joined = [self issueTogether:commands + issued available:count - issued window:window];
                if (joined) {
                    issued += joined;
                    continue;
                }
                coalesce = false;
            }
            auto* command = commands[issued++];
            try {
                if (!command.error)
                    window.issue(command->_compute);
            } catch (const std::exception& error) {
                // A rejected submit drains the accepted prefix. A lost
                // connection cannot establish any outstanding completion.
                if (window.engine.has_unretired_work())
                    throw;
                [command fail:@(error.what())];
            }
        }
        window.drain();
    } catch (const std::exception& error) {
        window.checkLoss();
        for (unsigned i = 0; i < count; ++i)
            [commands[i] fail:@(error.what())];
    }
    for (unsigned i = 0; i < count; ++i)
        [commands[i] finishExecution];
    [_queue completedBuffer];
}
- (void)runTasksFrom:(NSUInteger)first
{
    @autoreleasepool {
        if (gDirectDeviceState->lost)
            [self fail:@"PianoA830 connection has unretired work"];
        if (!self.error && _windowCompute) {
            [self runComputeWindow];
            return;
        }
        if (!self.error) {
            @try {
                try {
                    for (NSUInteger index = first; index < _tasks.count; ++index) {
                        auto wait = _waits.find(index);
                        if (wait != _waits.end() && wait->second.event.signaledValue < wait->second.value) {
                            // Keep this Metal queue ordered without blocking the device
                            // worker that must service signals from other queues.
                            auto* listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:gDirectDeviceState->worker];
                            [wait->second.event notifyListener:listener atValue:wait->second.value
                                block:^(id<MTLSharedEvent>, uint64_t) { [self runTasksFrom:index + 1]; }];
                            return;
                        }
                        _tasks[index]();
                    }
                    for (void (^present)(void) in _presents) {
                        dispatch_async(gDirectDeviceState->presentation, ^{
                            @try { present(); }
                            @catch (NSException* exception) {
                                const char* why = exception.reason ? exception.reason.UTF8String : "present exception";
                                char detail[256];
                                std::snprintf(detail, sizeof(detail), "op=present detail=%.220s", why);
                                piano::direct::record_failure(piano::direct::FailureReason::present_failed, detail);
                                fprintf(stderr, "native-metal direct: present: %s\n", why);
                            }
                        });
                    }
                } catch (const std::exception& error) {
                    [self fail:@(error.what())];
                }
            } @catch (NSException* exception) {
                [self fail:exception.reason];
            }
        }
        [self finishExecution];
        [_queue completedBuffer];
    }
}
- (void)finishExecution
{
    _compute = {};
    _tasks = nil;
    _presents = nil;
    _waits.clear();
    @synchronized(self) {
        if (gDirectDeviceState->lost && _residency && !gDirectDeviceState->abandonedResidency)
            gDirectDeviceState->abandonedResidency = _residency;
        _residency = nil;
        _status = _error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
        if (!_error) {
            ++gDirectDeviceState->commandBuffers;
            if (_didBatch)
                ++gDirectDeviceState->batchedCommandBuffers;
        }
        auto* handlers = _doneHandlers;
        dispatch_async(gDirectDeviceState->callbacks, ^{
            @try {
                for (MTLCommandBufferHandler handler in handlers)
                    handler(self);
            } @finally {
                dispatch_group_leave(self->_handlersDone);
            }
        });
        _doneHandlers = nil;
    }
    dispatch_group_leave(_done);
}
- (void)commit
{
    @synchronized(self) {
        if (_status >= MTLCommandBufferStatusCommitted)
            return;
        if (_active)
            [self fail:@"Direct command buffer committed with an open encoder"];
        // Only a pure compute command can lead a window. Events, presents,
        // residency declarations and other tasks remain host boundaries.
        const bool computeOnly = directComputeDepth() > 1 && !_error && !_tasks.count &&
            !_presents.count && !_residency && _scenes.empty() && _blits.empty() &&
            _compute.blits.empty() && !_compute.dispatches.empty();
        _singleCompute = computeOnly && directChunkEnd(_compute, 0) == _compute.dispatches.size();
        _windowCompute = _singleCompute || (computeOnly && directCoalesceCommands());
        if (directTraceCompute())
            std::fprintf(stderr, "direct-command dispatches=%zu blits=%zu tasks=%zu single_ib=%u encoders=%u\n",
                         _compute.dispatches.size(), _compute.blits.size() + _blits.size(),
                         size_t(_tasks.count), unsigned(_singleCompute), _tracedEncoders);
        if (_windowCompute) {
            _didBatch = _compute.dispatches.size() > 1;
        } else {
            if (!_error) {
                [self flushCompute];
                [self flushBlits];
            }
            _compute = {};
            _blits.clear();
        }
        _status = MTLCommandBufferStatusCommitted;
        [self.queue queueBuffer:self task:^{
            [self markScheduled];
            [self runTasksFrom:0];
        }];
    }
}
- (void)waitUntilScheduled
{
    if (directTraceCompute())
        std::fprintf(stderr, "direct-sync kind=wait_scheduled\n");
    dispatch_group_wait(_scheduled, DISPATCH_TIME_FOREVER);
}
- (void)waitUntilCompleted
{
    if (directTraceCompute())
        std::fprintf(stderr, "direct-sync kind=wait_completed\n");
    dispatch_group_wait(_done, DISPATCH_TIME_FOREVER);
    if (!dispatch_get_specific(&gDirectDeviceState->callbacks))
        dispatch_group_wait(_handlersDone, DISPATCH_TIME_FOREVER);
}
- (void)addPresent:(void (^)(void))operation
{
    @synchronized(self) {
        if (_status >= MTLCommandBufferStatusCommitted) {
            [self fail:@"Direct presentation must be encoded before commit"];
            return;
        }
        [_presents addObject:[operation copy]];
    }
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { [self addPresent:^{ [drawable present]; }]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time
{
    [self addPresent:^{ [drawable presentAtTime:time]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
    [self addPresent:^{ [drawable presentAfterMinimumDuration:duration]; }];
}
@end

@interface NAMDirectEncoder : NAMDirectObject
@property(nonatomic,strong) NAMDirectCommandBuffer* commandBuffer;
@property(nonatomic,readonly) BOOL ended;
- (BOOL)finish;
- (void)fail:(NSString*)reason;
- (void)fail:(NSString*)reason accounting:(piano::direct::FailureReason)kind detail:(const char*)detail;
@end
@implementation NAMDirectEncoder {
    BOOL _ended;
}
- (BOOL)ended { return _ended; }
- (BOOL)finish
{
    if (_ended) {
        [self fail:@"Direct encoder already ended"];
        return NO;
    }
    _ended = YES;
    return YES;
}
- (void)fail:(NSString*)reason { [self.commandBuffer fail:reason]; }
- (void)fail:(NSString*)reason accounting:(piano::direct::FailureReason)kind detail:(const char*)detail
{
    [self.commandBuffer fail:reason accounting:kind detail:detail];
}
- (void)unsupported:(SEL)selector
{
    const char* name = sel_getName(selector);
    char detail[256];
    std::snprintf(detail, sizeof(detail), "class=%.96s selector=%.110s source=direct_encoder",
                  object_getClassName(self), name ?: "?");
    [self fail:@(name) accounting:piano::direct::FailureReason::selector_fallthrough detail:detail];
}
- (void)insertDebugSignpost:(NSString*)label { (void)label; }
- (void)pushDebugGroup:(NSString*)label { (void)label; }
- (void)popDebugGroup {}
@end

static void verifyObject(NAMDirectObject* object, Class type, id<MTLDevice> device)
{
    if (object && (![object isKindOfClass:type] || object.device != device))
        throw std::invalid_argument("foreign Direct Metal object");
}

static native::Size nativeSize(MTLSize value) { return {u32(value.width), u32(value.height), u32(value.depth)}; }

@interface NAMDirectComputePipeline : NAMDirectObject <MTLComputePipelineState> {
@public
    std::mutex mutex;
    std::map<std::pair<native::Size, bool>, native::Pipeline> variants;
}
@property(nonatomic,strong) NAMDirectFunction* function;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* linkedFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* privateFunctions;
@property(nonatomic,copy) NSArray<NAMDirectFunction*>* binaryFunctions;
@property(nonatomic,copy) NSArray<NAMDirectDynamicLibrary*>* preloadedLibraries;
@property(nonatomic) native::ComputePipelineInfo computeInfo;
- (void)queryInfoWithMaxThreads:(uint32_t)maxThreads;
- (native::Pipeline)variant:(native::Size)local fullThreadgroups:(bool)fullThreadgroups;
@end
static native::LinkedAirFunction directAirFunction(NAMDirectFunction* function,
    std::span<const native::FunctionConstant> values, native::LinkedAirVisibility visibility)
{
    NSData* library = function.libraryBytes;
    return {{static_cast<const std::byte*>(library.bytes), library.length},
            (function.entryName ?: function.name).UTF8String,
            function.entryName ? function.name.UTF8String : "", values, visibility};
}

static auto withDirectLinks(NSArray* functions, NSArray* privateFunctions, NSArray* binaryFunctions, auto consume)
{
    std::vector<std::vector<native::FunctionConstant>> linkConstants;
    std::vector<native::LinkedAirFunction> links;
    auto append = [&](NSArray* list, native::LinkedAirVisibility visibility) {
        for (NAMDirectFunction* function in list) {
            const auto& values = linkConstants.emplace_back(computeConstants(function));
            links.push_back(directAirFunction(function, values, visibility));
        }
    };
    append(functions, native::LinkedAirVisibility::public_function);
    append(privateFunctions, native::LinkedAirVisibility::private_function);
    append(binaryFunctions, native::LinkedAirVisibility::binary_function);
    return consume(links);
}

static auto withComputeAir(NAMDirectComputePipeline* pipeline, auto consume)
{
    NSData* data = pipeline.function.libraryBytes;
    const auto bytes = std::span(static_cast<const std::byte*>(data.bytes), size_t(data.length));
    const auto constants = computeConstants(pipeline.function);
    const char* entry = (pipeline.function.entryName ?: pipeline.function.name).UTF8String;
    return withDirectLinks(pipeline.linkedFunctions, pipeline.privateFunctions, pipeline.binaryFunctions,
        [&](auto& links) {
            directAppendLibraries(links, pipeline.preloadedLibraries);
            directAppendLibraries(links, pipeline.function.dependencies);
            return consume(bytes, entry, constants, links);
        });
}

static bool directIsolatedKernel(NAMDirectComputePipeline* pipeline)
{
    auto entries = directIsolationList();
    if (entries.empty())
        return false;
    const char* name = (pipeline.function.entryName ?: pipeline.function.name).UTF8String;
    if (!name || !*name)
        return false;
    for (;;) {
        const auto end = entries.find(',');
        if (entries.substr(0, end) == name)
            return true;
        if (end == std::string_view::npos)
            return false;
        entries.remove_prefix(end + 1);
    }
}

@implementation NAMDirectComputePipeline
- (NSUInteger)threadExecutionWidth { return _computeInfo.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _computeInfo.static_threadgroup_bytes; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _computeInfo.max_total_threads; }
- (void)queryInfoWithMaxThreads:(uint32_t)maxThreads
{
    auto& engine = *gDirectDeviceState->backend->compute;
    _computeInfo = withComputeAir(self, [&](auto bytes, auto entry, const auto& constants, const auto& links) {
        return engine.linked_air_info(bytes, entry, constants, links, maxThreads);
    });
}
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (native::Pipeline)variant:(native::Size)local fullThreadgroups:(bool)fullThreadgroups
{
    uint64_t count = 1;
    for (auto axis : local) {
        if (!axis || axis > self.maxTotalThreadsPerThreadgroup / count)
            throw std::invalid_argument("Direct threadgroup exceeds the pipeline limit");
        count *= axis;
    }
    std::lock_guard lock(mutex);
    const auto key = std::pair(local, fullThreadgroups);
    auto it = variants.find(key);
    if (it != variants.end())
        return it->second;
    auto& engine = *gDirectDeviceState->backend->compute;
    auto pipeline = withComputeAir(self, [&](auto bytes, auto entry, const auto& constants, const auto& links) {
        return engine.compile_linked_air(bytes, entry, local, constants, links, nullptr, fullThreadgroups);
    });
    ++gDirectDeviceState->compiledPipelines;
    return variants.emplace(key, std::move(pipeline)).first->second;
}
@end

@interface NAMDirectSampler : NAMDirectObject <MTLSamplerState>
@property(nonatomic,strong) MTLSamplerDescriptor* descriptor;
@end
@implementation NAMDirectSampler
@end

static uint32_t samplerAddress(MTLSamplerAddressMode mode)
{
    switch (mode) {
    case MTLSamplerAddressModeRepeat: return 0;
    case MTLSamplerAddressModeClampToEdge: return 1;
    case MTLSamplerAddressModeMirrorRepeat: return 2;
    case MTLSamplerAddressModeClampToZero: return 3;
    default: throw std::invalid_argument("unsupported Direct sampler address mode");
    }
}

static piano_render_sampler_desc samplerState(MTLSamplerDescriptor* desc, float min, float max)
{
    return {u32(desc.minFilter), u32(desc.magFilter), u32(desc.mipFilter),
        samplerAddress(desc.sAddressMode), samplerAddress(desc.tAddressMode), samplerAddress(desc.rAddressMode),
        u32(desc.maxAnisotropy), u32(desc.compareFunction), min, max, 0, 0, uint8_t(desc.normalizedCoordinates)};
}

static native::Sampler computeSampler(MTLSamplerDescriptor* desc, float min, float max)
{
    const auto state = samplerState(desc, min, max);
    if (state.max_anisotropy > 16 || state.depth_compare != MTLCompareFunctionNever ||
        state.mip_filter > 2)
        throw std::invalid_argument("unsupported Direct compute sampler state");
    native::Sampler sampler;
    sampler.min_filter = state.min_filter ? native::SamplerFilter::linear : native::SamplerFilter::nearest;
    sampler.mag_filter = state.mag_filter ? native::SamplerFilter::linear : native::SamplerFilter::nearest;
    const auto address = [](uint32_t mode) {
        return mode == 0 ? native::SamplerAddress::repeat :
               mode == 2 ? native::SamplerAddress::mirror_repeat :
               mode == 3 ? native::SamplerAddress::clamp_to_zero : native::SamplerAddress::clamp_to_edge;
    };
    sampler.address_s = address(state.s);
    sampler.address_t = address(state.t);
    sampler.address_r = address(state.r);
    sampler.mip_filter = state.mip_filter;
    sampler.max_anisotropy = state.max_anisotropy;
    sampler.min_lod = state.mip_filter ? state.min_lod : 0;
    sampler.max_lod = state.max_lod;
    sampler.normalized_coordinates = state.normalized_coordinates;
    return sampler;
}

static void directArgumentResources(native::Engine::Batch::Dispatch&, NSSet*, native::Engine&);

@interface NAMDirectComputeEncoder : NAMDirectEncoder <MTLComputeCommandEncoder>
@property(nonatomic) MTLDispatchType dispatchType;
@end

@implementation NAMDirectComputeEncoder {
    NAMDirectComputePipeline* _pipeline;
    struct BufferSlot {
        NAMDirectBuffer* buffer;
        NSData* bytes;
        NSUInteger offset = 0;
        native::InlineBytes inlineBuffer;
        DirectSceneRef scene;
    };
    std::array<BufferSlot, native::buffer_slots> _buffers;
    std::array<NAMDirectTexture*, native::texture_slots> _textures;
    std::array<std::optional<native::Sampler>, native::sampler_slots> _samplers;
    std::array<size_t, native::buffer_slots> _threadgroup;
    native::Engine::Batch _batch;
    bool _barrier;
    NSMutableSet* _indirectResources;
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline
{
    if (![pipeline isKindOfClass:[NAMDirectComputePipeline class]] || pipeline.device != self.device)
        [self fail:@"foreign Direct compute pipeline"];
    else
        _pipeline = (NAMDirectComputePipeline*)pipeline;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (index >= _buffers.size() || (buffer && (![buffer isKindOfClass:[NAMDirectBuffer class]] || buffer.device != self.device)))
        [self fail:@"invalid Direct compute buffer binding"];
    else
        _buffers[index] = {(NAMDirectBuffer*)buffer, nil, offset};
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{
    try {
        if (index >= _buffers.size() || !directRayTracing())
            throw std::invalid_argument("invalid Direct acceleration structure binding");
        auto scene = structure ? directStructure(structure).scene : DirectSceneRef{};
        if (structure && !scene)
            throw std::invalid_argument("Direct acceleration structure has no build");
        _buffers[index] = {.scene = std::move(scene)};
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (index >= _buffers.size())
        [self fail:@"invalid Direct compute buffer slot"];
    else
        _buffers[index].offset = offset;
}
- (void)setBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (index >= _buffers.size() || (!bytes && length))
        [self fail:@"invalid Direct compute inline bytes"];
    else
        _buffers[index] = {nil, length ? [NSData dataWithBytes:bytes length:length] : nil, 0};
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    if (range.location > _buffers.size() || range.length > _buffers.size() - range.location) {
        [self fail:@"invalid Direct compute buffer range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    if (index >= _textures.size() || (texture && (![texture isKindOfClass:[NAMDirectTexture class]] || texture.device != self.device)))
        [self fail:@"invalid Direct compute texture binding"];
    else
        _textures[index] = (NAMDirectTexture*)texture;
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
    if (range.location > _textures.size() || range.length > _textures.size() - range.location) {
        [self fail:@"invalid Direct compute texture range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)min lodMaxClamp:(float)max atIndex:(NSUInteger)index
{
    try {
        verifyObject((NAMDirectObject*)sampler, [NAMDirectSampler class], self.device);
        auto& slot = _samplers.at(index);
        if (sampler)
            slot = computeSampler(((NAMDirectSampler*)sampler).descriptor, min, max);
        else
            slot.reset();
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    auto desc = [sampler isKindOfClass:NAMDirectSampler.class] ? ((NAMDirectSampler*)sampler).descriptor : nil;
    [self setSamplerState:sampler lodMinClamp:desc.lodMinClamp lodMaxClamp:desc.lodMaxClamp atIndex:index];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers withRange:(NSRange)range
{
    if (range.location > _samplers.size() || range.length > _samplers.size() - range.location) {
        [self fail:@"invalid Direct compute sampler range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers
             lodMinClamps:(const float[])mins lodMaxClamps:(const float[])maxs withRange:(NSRange)range
{
    if (range.location > _samplers.size() || range.length > _samplers.size() - range.location) {
        [self fail:@"invalid Direct compute sampler range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] lodMinClamp:mins[i] lodMaxClamp:maxs[i] atIndex:range.location + i];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    (void)usage;
    if (resource.device != self.device)
        [self fail:@"foreign Direct compute resource"];
    else {
        // Allocation/import already pinned the pages. Keep the declared
        // resource alive and include it in the shader's indirect lookup.
        if (!_indirectResources)
            _indirectResources = [NSMutableSet set];
        [_indirectResources addObject:resource];
        [self.commandBuffer retainResource:resource];
    }
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained[])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    for (NSUInteger i = 0; i < count; ++i)
        [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap
{
    if (heap.device != self.device)
        [self fail:@"foreign Direct compute heap"];
    else {
        // Allocation/import already pinned the pages. Keep the declared
        // resource alive and include it in the shader's indirect lookup.
        if (!_indirectResources)
            _indirectResources = [NSMutableSet set];
        [_indirectResources addObject:heap];
        [self.commandBuffer retainResource:heap];
    }
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained[])heaps count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; ++i)
        [self useHeap:heaps[i]];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (index >= _threadgroup.size())
        [self fail:@"invalid Direct threadgroup-memory slot"];
    else
        _threadgroup[index] = length;
}
- (void)record:(MTLSize)size local:(MTLSize)local threads:(BOOL)threads indirect:(id<MTLBuffer>)indirect offset:(NSUInteger)offset
{
    if (self.ended || self.commandBuffer.error)
        return;
    bool inVariant = false;
    try {
        if (!_pipeline)
            throw std::invalid_argument("Direct dispatch has no pipeline");
        if (!indirect && (!size.width || !size.height || !size.depth))
            return;
        auto& engine = *gDirectDeviceState->backend->compute;
        native::Engine::Batch::Dispatch dispatch;
        const auto group = nativeSize(local);
        const auto grid = nativeSize(size);
        // A partial edge may shrink a wave even if the nominal group is full.
        const bool fullThreadgroups = !threads || (group[0] && group[1] && group[2] &&
            grid[0] % group[0] == 0 && grid[1] % group[1] == 0 && grid[2] % group[2] == 0);
        inVariant = true;
        dispatch.pipeline = [_pipeline variant:group fullThreadgroups:fullThreadgroups];
        inVariant = false;
        dispatch.groups = grid;
        dispatch.threads = threads;
        dispatch.indirect_offset = offset;
        if (indirect) {
            verifyObject((NAMDirectObject*)indirect, [NAMDirectBuffer class], self.device);
            const auto view = [(NAMDirectBuffer*)indirect viewAt:offset length:3 * sizeof(uint32_t)];
            dispatch.indirect = view.buffer.compute_binding(engine, true);
            dispatch.indirect_offset = view.offset;
        }
        dispatch.bindings.reserve(std::popcount(dispatch.pipeline.buffer_mask()));
        for (unsigned i = 0; i < _buffers.size(); ++i) {
            auto& slot = _buffers[i];
            if (_threadgroup[i])
                dispatch.threadgroup.push_back({i, _threadgroup[i]});
            if (!(dispatch.pipeline.buffer_mask() & (1u << i)))
                continue;
            if (slot.scene) {
                [self.commandBuffer retainScene:slot.scene];
                dispatch.bindings.push_back(slot.scene->structure->bind(i));
                continue;
            }
            native::Buffer buffer;
            size_t offset = slot.offset, length = 0;
            if (slot.bytes) {
                if (!slot.inlineBuffer)
                    slot.inlineBuffer = engine.copy_inline({static_cast<const std::byte*>(slot.bytes.bytes),
                                                           slot.bytes.length});
                if (offset >= slot.bytes.length)
                    throw std::out_of_range("Direct inline byte offset exceeds its copy");
                dispatch.bindings.push_back({i, {}, offset, slot.bytes.length - offset, {}, slot.inlineBuffer});
                continue;
            } else if (slot.buffer) {
                if (offset >= slot.buffer.length)
                    throw std::out_of_range("Direct buffer view exceeds its Metal resource");
                length = slot.buffer.length - offset;
                buffer = [slot.buffer computeBinding];
            }
            if (!buffer || !length)
                throw std::invalid_argument("missing or out-of-range Direct compute buffer");
            dispatch.bindings.push_back({i, std::move(buffer), offset, length});
        }
        for (unsigned i = 0; i < _textures.size(); ++i) {
            if (dispatch.pipeline.uses_texture(i) && _textures[i])
                dispatch.textures.push_back({i, [_textures[i] computeTexture:engine]});
        }
        for (unsigned i = 0; i < _samplers.size(); ++i) {
            if (dispatch.pipeline.uses_sampler(i) && _samplers[i])
                dispatch.samplers.push_back({i, *_samplers[i]});
        }
        directArgumentResources(dispatch, _indirectResources, engine);
        // useResource/useHeap may describe shader pointers outside the
        // direct binding table. Keep these launches ordered on both sides.
        const bool isolate = _indirectResources || directIsolatedKernel(_pipeline);
        dispatch.barrier_before = std::exchange(_barrier, isolate) || isolate;
        _batch.dispatches.push_back(std::move(dispatch));
    } catch (const std::exception& error) {
        NSString* message = [NSString stringWithFormat:@"%@: %s", _pipeline.function.name ?: @"Direct compute", error.what()];
        if ([message containsString:@"AddressSpace("])
            message = [message stringByAppendingString:
                @". Supported AIR pointer spaces: Thread Device Constant Threadgroup ThreadgroupImageblock ObjectData MeshOutput Generic (private provenance)."];
        if (inVariant) {
            char classified[240];
            piano::direct::classify_variant_failure(error.what(), classified, sizeof(classified));
            char detail[320];
            std::snprintf(detail, sizeof(detail), "op=variant entry=%.64s %.230s",
                          _pipeline.function.name ? _pipeline.function.name.UTF8String : "unknown",
                          classified);
            [self fail:message accounting:piano::direct::FailureReason::dispatch_variant_failed detail:detail];
        } else {
            [self fail:message];
        }
    }
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { _barrier |= scope != 0; }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained[])resources count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; ++i) {
        if (!resources[i] || resources[i].device != self.device) {
            [self fail:@"foreign Direct memory barrier resource"];
            return;
        }
    }
    _barrier |= count != 0;
}
- (void)dispatchThreadgroups:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    [self record:size local:local threads:NO indirect:nil offset:0];
}
- (void)dispatchThreads:(MTLSize)size threadsPerThreadgroup:(MTLSize)local
{
    [self record:size local:local threads:YES indirect:nil offset:0];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
                          threadsPerThreadgroup:(MTLSize)local
{
    [self record:MTLSizeMake(1, 1, 1) local:local threads:NO indirect:indirect offset:offset];
}
- (void)endEncoding
{
    if (![self finish])
        return;
    [self.commandBuffer endComputeEncoder:std::move(_batch) trailingBarrier:_barrier];
    _batch.dispatches.clear();
}
@end
