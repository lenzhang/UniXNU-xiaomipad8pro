/* SPDX-License-Identifier: MIT */
#include "piano_a830_direct.hpp"

#include "PianoGpuInputs.h"
#include "compiler.h"
#include "pm4.hpp"
#include "transport.hpp"

#include <libkern/OSCacheControl.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace piano::a830::detail {
namespace {

using namespace std::chrono_literals;
constexpr size_t gpu_page = 4096;
constexpr size_t slab_bytes = 64 * 1024;
constexpr size_t slot_alignment = 256;
constexpr size_t small_slot_max = 16 * 1024;
constexpr size_t anchor_space = slot_alignment;
constexpr size_t idle_budget = 16 * 1024 * 1024;
constexpr size_t command_bytes = 2048;
constexpr size_t root_offset = (sizeof(ArgumentTable) + sizeof(piano_direct_driver_params) + 31) &
                               ~size_t(31);
constexpr auto queue_timeout = 5s;

// The CPU and GPU can sit in different shareability domains. Use
// outer-shareable barriers around submission and fence observation.
void publish_to_gpu() { __asm__ volatile("dmb oshst" ::: "memory"); }
void acquire_from_gpu() { __asm__ volatile("dmb oshld" ::: "memory"); }

void check(IOReturn status, const char* operation)
{
    if (status == kIOReturnSuccess)
        return;
    char code[16];
    std::snprintf(code, sizeof(code), "0x%08x", uint32_t(status));
    throw std::runtime_error(std::string(operation) + " (" + code + ")");
}

struct Slab {
    enum class Slot : uint8_t { unused, live, reusable };

    size_t slot_bytes;
    GpuRange range;
    std::vector<Slot> slots;
    size_t used = 0;
    uint64_t handle = 0;
    uintptr_t cpu = 0;
    uint32_t token = 0;
    bool retiring = false;
    bool imported = false;
    bool read_only = false;
};

class Arena;
} // namespace

struct Slice {
    Slice(std::shared_ptr<Arena> owner, Slab* slab, size_t slot, size_t length)
        : arena(std::move(owner)), backing(slab), index(slot), bytes(length) {}
    ~Slice();

    size_t offset() const { return backing->imported ? 0 : anchor_space + index * backing->slot_bytes; }
    GpuRange range() const { return {backing->range.address + offset(), bytes}; }
    std::byte* data() const { return reinterpret_cast<std::byte*>(backing->cpu) + offset(); }

    std::shared_ptr<Arena> arena;
    Slab* backing;
    size_t index;
    size_t bytes;
};

namespace {

class Arena : public std::enable_shared_from_this<Arena> {
public:
    explicit Arena(std::shared_ptr<Transport> io, std::optional<IovaWindow> window)
        : io_(std::move(io)), shared_(window.has_value())
    {
        check(io_->query(NativeAdrenoMethodQuery, params), "PianoA830 Query");
        if (params.abi_version < NativeAdrenoAbiVersion)
            throw std::runtime_error("PianoA830 requires the ABI v3 selectors");
        check(io_->query(NativeAdrenoMethodGetDeviceInfo, device), "PianoA830 GetDeviceInfo");
        if (device.chip_id != PIANO_GPU_CHIP_ID || !(device.flags & NativeAdrenoDeviceClientIova))
            throw std::runtime_error("PianoA830 did not advertise a client-managed A830 VA window");

        if (params.input_bits < 32 || params.input_bits > 48 || !device.va_start ||
            ((device.va_start | device.va_size) % gpu_page) != 0)
            throw std::runtime_error("PianoA830 returned an invalid VA aperture");
        const uint64_t limit = UINT64_C(1) << params.input_bits;
        if (device.va_start >= limit || device.va_size < gpu_page ||
            device.va_size > limit - device.va_start)
            throw std::runtime_error("PianoA830 VA aperture exceeds its reported address width");

        if (window) {
            const GpuRange aperture{device.va_start, device.va_size};
            if (window->bytes % gpu_page || !aperture.contains(window->base, window->bytes, gpu_page))
                throw std::invalid_argument("PianoA830 partition is outside the client VA aperture");
            device.va_start = window->base;
            device.va_size = window->bytes;
        }

        max_bo_ = std::min(params.max_bo_bytes, device.va_size) & ~(gpu_page - 1);
        if (max_bo_ < gpu_page)
            throw std::runtime_error("PianoA830 BO limit cannot hold one GPU page");
    }

    ~Arena()
    {
        // Close owns cleanup after an ambiguous job or mapping failure. Every
        // backing object named by a job is in that job's kernel IB list.
        if (!abandoned_) {
            const auto deadline = std::chrono::steady_clock::now() + queue_timeout;
            for (auto& slab : slabs_) {
                for (;;) {
                    const auto result = dispose(slab);
                    if (!shared_ || (result != kIOReturnBusy && result != kIOReturnNotReady) ||
                        std::chrono::steady_clock::now() >= deadline)
                        break;
                    std::this_thread::sleep_for(1ms);
                }
            }
        } else {
            // Release CPU mappings. Leave BO and lease recovery to close.
            for (auto& slab : slabs_)
                if (slab.cpu && !slab.imported)
                    (void)io_->unmap_cpu(slab.token, slab.cpu);
        }
    }

    std::shared_ptr<Slice> allocate(size_t bytes)
    {
        std::lock_guard lock(mutex_);
        if (abandoned_)
            throw std::runtime_error("PianoA830 allocator is unavailable after a transport error");
        if (!bytes || bytes > max_bo_ - anchor_space)
            throw std::invalid_argument("buffer exceeds the PianoA830 BO size limit");

        size_t slot_bytes = std::bit_ceil(std::max(bytes, slot_alignment));
        if (slot_bytes > max_bo_ - anchor_space)
            slot_bytes = max_bo_ - anchor_space;
        auto slab = std::ranges::find_if(slabs_, [&](const Slab& candidate) {
            return !candidate.retiring && candidate.slot_bytes == slot_bytes &&
                   candidate.used < candidate.slots.size();
        });
        if (slab == slabs_.end())
            slab = new_slab(slot_bytes);

        const auto reusable = std::ranges::find(slab->slots, Slab::Slot::reusable);
        const bool reused = reusable != slab->slots.end();
        const auto slot = reused ? reusable : std::ranges::find(slab->slots, Slab::Slot::unused);
        const size_t index = size_t(slot - slab->slots.begin());

        auto slice = std::make_shared<Slice>(shared_from_this(), &*slab, index, bytes);
        *slot = Slab::Slot::live;
        if (slab->used++ == 0)
            idle_bytes_ -= slab->range.bytes;
        ++stats_.allocations;
        stats_.reuses += reused;
        std::memset(slice->data(), 0, bytes);
        return slice;
    }

    std::shared_ptr<Slice> import(void* pointer, size_t bytes, bool read_only)
    {
        std::lock_guard lock(mutex_);
        if (abandoned_)
            throw std::runtime_error("PianoA830 allocator is unavailable after a transport error");
        if (!(params.flags & NativeAdrenoParamsHostImport))
            throw std::runtime_error("PianoA830 connection does not support host imports");
        const auto address = reinterpret_cast<uintptr_t>(pointer);
        if (!address || !bytes || bytes > max_bo_ || bytes > UINTPTR_MAX - address ||
            ((address | bytes) % gpu_page))
            throw std::invalid_argument("host buffer must contain complete aligned GPU pages");

        auto slab = reserve(bytes, bytes, true);
        slab->read_only = read_only;
        try {
            NativeAdrenoAbiBoAllocReply imported{};
            const auto status = io_->request(NativeAdrenoMethodBoImport,
                                             NativeAdrenoAbiBoImport{address, bytes}, imported);
            check_allocation(*slab, status, imported, "PianoA830 BoImport");
            map_gpu(*slab, read_only ? 1 : 3, false);
            slab->cpu = address;
            auto slice = std::make_shared<Slice>(shared_from_this(), &*slab, 0, bytes);
            slab->slots[0] = Slab::Slot::live;
            slab->used = 1;
            ++stats_.allocations;
            ++stats_.backing_objects;
            return slice;
        } catch (...) {
            if (dispose(*slab) == kIOReturnSuccess)
                slabs_.erase(slab);
            throw;
        }
    }

    void release(Slab& slab, size_t slot)
    {
        std::lock_guard lock(mutex_);
        slab.slots[slot] = Slab::Slot::reusable;
        if (--slab.used == 0) {
            if (slab.imported)
                slab.retiring = true;
            else
                idle_bytes_ += slab.range.bytes;
            trim();
        }
    }

    void begin_job()
    {
        std::lock_guard lock(mutex_);
        if (abandoned_)
            throw std::runtime_error("PianoA830 connection is unavailable");
        ++jobs_;
    }

    void end_job()
    {
        std::lock_guard lock(mutex_);
        --jobs_;
        trim();
    }

    void abandon()
    {
        std::lock_guard lock(mutex_);
        abandoned_ = true;
    }

    CacheStats stats() const
    {
        std::lock_guard lock(mutex_);
        return stats_;
    }

    Transport& io() const { return *io_; }

    NativeAdrenoAbiParams params{};
    NativeAdrenoAbiDeviceInfo device{};

private:
    using Slabs = std::list<Slab>;

    Slabs::iterator reserve(size_t bytes, size_t slot_bytes, bool imported)
    {
        uint64_t next = device.va_start;
        auto position = slabs_.begin();
        for (; position != slabs_.end(); ++position) {
            if (bytes <= position->range.address - next)
                break;
            next = position->range.address + position->range.bytes;
        }
        const GpuRange aperture{device.va_start, device.va_size};
        if (!aperture.contains(next, bytes, gpu_page))
            throw std::runtime_error("PianoA830 client VA window is full");

        // Reserve the extent and metadata before touching the kernel. A
        // failed rollback leaves it reserved until the connection closes.
        return slabs_.emplace(position, Slab{
            .slot_bytes = slot_bytes,
            .range = {next, bytes},
            .slots = std::vector<Slab::Slot>(imported ? 1 : (bytes - anchor_space) / slot_bytes),
            .imported = imported,
        });
    }

    void check_allocation(Slab& slab, IOReturn status, NativeAdrenoAbiBoAllocReply reply,
                          const char* operation)
    {
        slab.handle = reply.handle;
        if (status == kIOReturnUnderrun || (status == kIOReturnSuccess && !slab.handle))
            abandoned_ = true;
        check(status, operation);
        if (!slab.handle)
            throw std::runtime_error(std::string(operation) + " returned an empty handle");
    }

    void map_gpu(const Slab& slab, unsigned permissions, bool coherent)
    {
        NativeAdrenoAbiBoMap request{slab.handle, slab.range.address, permissions,
                                    coherent ? 1u : 0u, coherent ? 3u : 2u, 0};
        NativeAdrenoAbiBoMapReply mapping{};
        // The VM can temporarily be restoring process mappings.
        IOReturn status;
        for (unsigned attempt = 0;; ++attempt) {
            status = io_->request(NativeAdrenoMethodBoMap, request, mapping);
            if (status != kIOReturnNotReady || attempt == 3)
                break;
            std::this_thread::sleep_for(1ms);
        }
        check(status, "PianoA830 BoMap");
        if (mapping.iova != request.iova)
            throw std::runtime_error("PianoA830 BoMap did not preserve the requested IOVA");
    }

    Slabs::iterator new_slab(size_t slot_bytes)
    {
        const size_t entry_bytes = slot_bytes + anchor_space;
        const size_t rounded = (entry_bytes + gpu_page - 1) & ~(gpu_page - 1);
        const size_t bytes = slot_bytes <= small_slot_max
            ? std::max(rounded, std::min(slab_bytes, max_bo_))
            : rounded;
        auto slab = reserve(bytes, slot_bytes, false);
        try {
            NativeAdrenoAbiBoAllocReply allocation{};
            auto status = io_->request(NativeAdrenoMethodBoAlloc,
                                       NativeAdrenoAbiBoAlloc{bytes, 12, 0}, allocation);
            check_allocation(*slab, status, allocation, "PianoA830 BoAlloc");

            const bool coherent = device.flags & NativeAdrenoDeviceCachedCoherent;
            map_gpu(*slab, 3, coherent);

            NativeAdrenoAbiBoCpuMapReply lease{};
            status = io_->request(NativeAdrenoMethodBoCpuMap,
                                  NativeAdrenoAbiBoCpuMap{slab->handle}, lease);
            slab->token = lease.token;
            check(status, "PianoA830 BoCpuMap");
            if (!slab->token || lease.bytes < bytes)
                throw std::runtime_error("PianoA830 BoCpuMap returned an invalid CPU lease");

            size_t length = lease.bytes;
            check(io_->map_cpu(lease.token, coherent, slab->cpu, length), "PianoA830 IOConnectMapMemory64");
            if (!slab->cpu || length < bytes)
                throw std::runtime_error("PianoA830 CPU mapping is shorter than its BO");

            const std::array anchor{anchor_header(), uint32_t(0)};
            std::memcpy(reinterpret_cast<void*>(slab->cpu), anchor.data(), sizeof(anchor));
        } catch (...) {
            slab->retiring = true;
            if (dispose(*slab) == kIOReturnSuccess)
                slabs_.erase(slab);
            throw;
        }

        ++stats_.backing_objects;
        idle_bytes_ += bytes;
        return slab;
    }

    IOReturn dispose(Slab& slab)
    {
        slab.retiring = true;
        IOReturn status = kIOReturnSuccess;
        if (slab.cpu && !slab.imported) {
            status = io_->unmap_cpu(slab.token, slab.cpu);
            if (status != kIOReturnSuccess)
                return status;
            slab.cpu = 0;
        }
        if (slab.token) {
            status = io_->send(NativeAdrenoMethodBoCpuUnmap,
                               NativeAdrenoAbiBoCpuUnmap{slab.handle, slab.token, 0});
            if (status != kIOReturnSuccess)
                return status;
            slab.token = 0;
        }
        return slab.handle ? io_->send(NativeAdrenoMethodBoFree, NativeAdrenoAbiBoFree{slab.handle})
                           : kIOReturnSuccess;
    }

    void trim()
    {
        if (jobs_ || abandoned_)
            return;

        for (auto slab = slabs_.begin(); slab != slabs_.end();) {
            if (slab->used || (!slab->retiring && idle_bytes_ <= idle_budget)) {
                ++slab;
                continue;
            }
            if (!slab->retiring)
                idle_bytes_ -= slab->range.bytes;
            const auto status = dispose(*slab);
            if (status == kIOReturnSuccess) {
                slab = slabs_.erase(slab);
            } else if (status == kIOReturnBusy || status == kIOReturnNotReady) {
                ++slab;
            } else {
                abandoned_ = true;
                return;
            }
        }
    }

    std::shared_ptr<Transport> io_;
    Slabs slabs_;
    size_t idle_bytes_ = 0;
    size_t max_bo_ = 0;
    unsigned jobs_ = 0;
    bool abandoned_ = false;
    bool shared_;
    CacheStats stats_{};
    mutable std::mutex mutex_;
};
} // namespace

Slice::~Slice() { arena->release(*backing, index); }

struct Program {
    piano_direct_shader shader;
    std::shared_ptr<Slice> code;
};

struct Completion {
    std::weak_ptr<Arena> owner;
    uint64_t kernel_fence = 0;
    uint32_t tag = 0;
    bool done = false;
};

struct Submission {
    std::shared_ptr<Slice> command;
    std::shared_ptr<Slice> parameters;
    std::shared_ptr<Slice> writeback;
    std::shared_ptr<Program> pipeline;
    std::array<std::shared_ptr<Slice>, PIANO_DIRECT_BINDINGS> buffers;
    std::shared_ptr<Completion> fence;
};

struct EngineState {
    explicit EngineState(std::shared_ptr<Transport> io, Backend backend = Backend::mock,
                         std::optional<IovaWindow> window = {})
        : arena(std::make_shared<Arena>(std::move(io), window)), backend(backend)
    {
        const auto words = build_preamble();
        if (!validate_preamble(words))
            throw std::logic_error("invalid A830 compute preamble");
        preamble = arena->allocate(words.size() * sizeof(uint32_t));
        std::memcpy(preamble->data(), words.data(), preamble->bytes);

        for (auto& slot : slots) {
            slot.command = arena->allocate(command_bytes);
            slot.parameters = arena->allocate(root_offset + sizeof(RootTable));
            slot.writeback = arena->allocate(sizeof(uint32_t));
        }
    }

    ~EngineState()
    {
        // A normal teardown drains all issued work. On timeout/loss, keep
        // every BO quarantined and let the UserClient close path recover.
        try {
            if (pending && !failed && retire(pending, queue_timeout))
                return;
        } catch (...) {
            failed = true;
        }
        if (pending || failed)
            arena->abandon();
    }

    static std::unique_ptr<Engine> with_transport(std::shared_ptr<Transport> io)
    {
        return std::unique_ptr<Engine>(new Engine(std::make_unique<EngineState>(std::move(io))));
    }

    static std::unique_ptr<EngineState> for_backend(Backend backend)
    {
        if (backend != Backend::mock) {
            if (auto io = make_iokit(backend == Backend::iokit))
                return std::make_unique<EngineState>(std::move(io), Backend::iokit);
        }
        return std::make_unique<EngineState>(make_mock());
    }

    Fence submit(const Pipeline& pipeline, std::span<const Binding> bindings, Size groups)
    {
        std::lock_guard lock(mutex);
        if (failed)
            throw std::runtime_error("PianoA830 queue is unavailable after a transport error");
        if (!pipeline || pipeline.program_->code->arena != arena)
            throw std::invalid_argument("pipeline belongs to a different PianoA830 connection");
        const auto& program = *pipeline.program_;
        if (std::ranges::find(groups, 0u) != groups.end()) {
            if (pending)
                return Fence(slots[(first + pending - 1) % queue_depth].fence);
            return Fence(std::make_shared<Completion>(Completion{arena, 0, 0, true}));
        }

        std::array<GpuRange, PIANO_DIRECT_BINDINGS> args{};
        std::array<std::shared_ptr<Slice>, PIANO_DIRECT_BINDINGS> buffers{};
        uint32_t bound = 0;
        for (const auto& bind : bindings) {
            if (bind.index >= args.size() || (bound & (1u << bind.index)))
                throw std::invalid_argument("duplicate or out-of-range buffer binding");
            if (!bind.buffer || bind.buffer.slice_->arena != arena ||
                !bind.length || ((bind.offset | bind.length) % 4) ||
                bind.offset > bind.buffer.slice_->bytes ||
                bind.length > bind.buffer.slice_->bytes - bind.offset)
                throw std::invalid_argument("invalid GPU buffer binding");
            bound |= 1u << bind.index;
            if (program.shader.bindings & (1u << bind.index)) {
                if (bind.buffer.slice_->backing->read_only && (program.shader.writes & (1u << bind.index)))
                    throw std::invalid_argument("shader writes to a read-only import");
                args[bind.index] = {bind.buffer.gpu_address() + bind.offset, bind.length};
                buffers[bind.index] = bind.buffer.slice_;
            }
        }
        if ((bound & program.shader.bindings) != program.shader.bindings)
            throw std::invalid_argument("a shader buffer binding is missing");

        if (pending == queue_depth && !retire(1, queue_timeout))
            throw std::runtime_error("PianoA830 submission queue is full after waiting for its oldest fence");

        auto& slot = slots[(first + pending) % queue_depth];
        const uint32_t tag = next_tag;
        if (++next_tag == 0)
            ++next_tag;
        const uint64_t base = slot.parameters->range().address;
        Dispatch dispatch{program.shader, groups, preamble->range(), program.code->range(),
                          {base, sizeof(ArgumentTable)},
                          {base + sizeof(ArgumentTable), sizeof(piano_direct_driver_params)},
                          slot.writeback->range(), args, tag, {base + root_offset, sizeof(RootTable)}};
        const auto table = pack_arguments(dispatch);
        const auto words = build_dispatch(dispatch);
        if (!validate_dispatch(words, dispatch, table) || words.size() > slot.command->bytes / 4)
            throw std::logic_error("generated A830 PM4 failed validation");

        const auto params = piano_direct_compute_params(groups.data(), program.shader.subgroup_size);
        std::memcpy(slot.parameters->data(), table.data(), sizeof(table));
        std::memcpy(slot.parameters->data() + sizeof(table), &params, sizeof(params));
        if (program.shader.uses_root_table) {
            const auto roots = pack_roots(dispatch);
            std::memcpy(slot.parameters->data() + root_offset, &roots, sizeof(roots));
        }
        std::memcpy(slot.command->data(), words.data(), words.size() * sizeof(uint32_t));
        std::memset(slot.writeback->data(), 0, sizeof(uint32_t));

        NativeAdrenoAbiSubmit request{};
        request.buffers[request.buffer_count++] = {
            slot.command->backing->handle, slot.command->range().address, words.size() * sizeof(uint32_t)
        };
        // Method 5 retains its IB objects only. Name each dependency's slab
        // with a tiny retention IB so it stays mapped even on process exit.
        auto retain = [&](const Slice& slice) {
            const auto* slab = slice.backing;
            // The driver scopes data accesses and BoFree to the client VA
            // window. Imported data has no command anchor of its own.
            if (slab->imported)
                return;
            for (unsigned i = 0; i < request.buffer_count; ++i)
                if (request.buffers[i].handle == slab->handle)
                    return;
            request.buffers[request.buffer_count++] = {
                slab->handle, slab->range.address, 2 * sizeof(uint32_t)
            };
        };
        static_assert(5 + PIANO_DIRECT_BINDINGS <= NativeAdrenoAbiMaxBuffers);
        retain(*preamble);
        retain(*program.code);
        retain(*slot.parameters);
        retain(*slot.writeback);
        for (const auto& buffer : buffers)
            if (buffer)
                retain(*buffer);

        auto completion = std::make_shared<Completion>(Completion{arena, 0, tag, false});
        arena->begin_job();
        slot.pipeline = pipeline.program_;
        slot.buffers = std::move(buffers);
        slot.fence = completion;

        for (const auto& buffer : slot.buffers) {
            if (!buffer || !buffer->backing->imported)
                continue;
            bool already_in_flight = false;
            for (unsigned i = 0; i < pending; ++i) {
                const auto& earlier = slots[(first + i) % queue_depth].buffers;
                already_in_flight |= std::ranges::find(earlier, buffer) != earlier.end();
            }
            if (!already_in_flight)
                sys_dcache_flush(buffer->data(), buffer->bytes);
        }
        publish_to_gpu();
        auto deadline = std::chrono::steady_clock::now() + queue_timeout;
        NativeAdrenoAbiSubmitReply reply{};
        IOReturn status;
        for (;;) {
            try {
                status = arena->io().request(NativeAdrenoMethodSubmit, request, reply);
            } catch (...) {
                poison();
                throw;
            }
            if (status != kIOReturnBusy)
                break;

            ++stats.backpressure;
            const auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining <= 0ns)
                break;
            if (pending) {
                if (!retire(1, remaining))
                    break;
            } else {
                std::this_thread::sleep_for(1ms);
            }
        }

        if (status == kIOReturnBusy) {
            release_slot(slot);
            check(status, "PianoA830 Submit remained busy");
        }
        if (status != kIOReturnSuccess || !reply.fence || reply.fence > UINT32_MAX) {
            // A short/error reply can race the doorbell. Hold all references
            // and prevent reuse until the kernel has closed the connection.
            poison();
            check(status, "PianoA830 Submit");
            throw std::runtime_error("PianoA830 Submit returned an invalid fence");
        }

        completion->kernel_fence = reply.fence;
        ++pending;
        ++stats.submitted;
        stats.in_flight = pending;
        stats.peak_in_flight = std::max(stats.peak_in_flight, pending);
        return Fence(std::move(completion));
    }

    bool wait(const Fence& fence, std::chrono::nanoseconds timeout)
    {
        std::lock_guard lock(mutex);
        if (!fence || fence.completion_->owner.lock() != arena || timeout < 0ns)
            throw std::invalid_argument("invalid PianoA830 fence or timeout");
        if (fence.completion_->done)
            return true;
        if (failed)
            throw std::runtime_error("PianoA830 queue is unavailable after a transport error");

        for (unsigned i = 0; i < pending; ++i)
            if (slots[(first + i) % queue_depth].fence == fence.completion_)
                return retire(i + 1, timeout);
        throw std::logic_error("PianoA830 fence is missing from the submission queue");
    }

    bool retire(unsigned count, std::chrono::nanoseconds timeout)
    {
        const auto& last = slots[(first + count - 1) % queue_depth];
        const auto status = arena->io().send(NativeAdrenoMethodWaitFence,
                                             NativeAdrenoAbiWaitFence{
                                                 last.fence->kernel_fence,
                                                 uint64_t(timeout.count()),
                                             });
        if (status == kIOReturnTimeout)
            return false;
        if (status != kIOReturnSuccess) {
            poison();
            check(status, "PianoA830 WaitFence");
        }

        acquire_from_gpu();
        for (unsigned i = 0; i < count; ++i) {
            auto& slot = slots[(first + i) % queue_depth];
            uint32_t observed = 0;
            std::memcpy(&observed, slot.writeback->data(), sizeof(observed));
            if (observed != slot.fence->tag) {
                poison();
                throw std::runtime_error("PianoA830 fence retired without its compute cache writeback");
            }
        }

        for (unsigned i = 0; i < count; ++i) {
            auto& slot = slots[first];
            for (const auto& buffer : slot.buffers)
                if (buffer && buffer->backing->imported && !buffer->backing->read_only)
                    sys_dcache_flush(buffer->data(), buffer->bytes);
            slot.fence->done = true;
            release_slot(slot);
            first = (first + 1) % queue_depth;
        }
        pending -= count;
        stats.in_flight = pending;
        return true;
    }

    void release_slot(Submission& slot)
    {
        slot.fence.reset();
        slot.pipeline.reset();
        slot.buffers.fill(nullptr);
        arena->end_job();
    }

    void poison()
    {
        failed = true;
        arena->abandon();
    }

    std::shared_ptr<Arena> arena;
    Backend backend;
    std::shared_ptr<Slice> preamble;
    std::array<Submission, queue_depth> slots;
    mutable std::mutex mutex;
    QueueStats stats{};
    unsigned first = 0;
    unsigned pending = 0;
    uint32_t next_tag = 1;
    bool failed = false;
};

std::unique_ptr<Engine> make_mock_engine(MockOptions options)
{
    return EngineState::with_transport(make_mock(options));
}

} // namespace piano::a830::detail

namespace piano::a830 {

Buffer::Buffer(std::shared_ptr<detail::Slice> slice) : slice_(std::move(slice)) {}

std::span<std::byte> Buffer::contents() const
{
    return slice_ ? std::span(slice_->data(), slice_->bytes) : std::span<std::byte>{};
}

uint64_t Buffer::gpu_address() const { return slice_ ? slice_->range().address : 0; }

Pipeline::Pipeline(std::shared_ptr<detail::Program> program) : program_(std::move(program)) {}

Size Pipeline::threads_per_threadgroup() const
{
    if (!program_)
        return {};
    const auto& local = program_->shader.local;
    return {local[0], local[1], local[2]};
}

unsigned Pipeline::thread_execution_width() const
{
    return program_ ? program_->shader.subgroup_size : 0;
}

size_t Pipeline::binary_bytes() const { return program_ ? program_->shader.binary_bytes : 0; }

size_t Pipeline::shared_memory_bytes() const { return program_ ? program_->shader.shared_bytes : 0; }

bool Pipeline::uses_physical_addresses() const { return program_ && program_->shader.physical_spirv; }

Fence::Fence(std::shared_ptr<detail::Completion> completion) : completion_(std::move(completion)) {}

Engine::Engine(Backend backend)
    : Engine(detail::EngineState::for_backend(backend)) {}

Engine::Engine(io_connect_t connection, IovaWindow aperture)
    : Engine(std::make_unique<detail::EngineState>(detail::borrow_iokit(connection),
                                                   Backend::iokit, aperture)) {}

Engine::Engine(SharedTransport transport, IovaWindow aperture)
    : Engine(std::make_unique<detail::EngineState>(detail::make_callbacks(std::move(transport)),
                                                   Backend::iokit, aperture)) {}

Engine::Engine(std::unique_ptr<detail::EngineState> state) : state_(std::move(state)) {}
Engine::~Engine() = default;

Buffer Engine::allocate(size_t bytes) { return Buffer(state_->arena->allocate(bytes)); }
Buffer Engine::import_host_buffer(void* bytes, size_t length, bool read_only)
{
    return Buffer(state_->arena->import(bytes, length, read_only));
}

Pipeline Engine::compile(std::span<const uint32_t> spirv, std::string_view entry)
{
    if (entry.empty() || entry.find('\0') != std::string_view::npos)
        throw std::invalid_argument("invalid compute entry point");
    auto program = std::make_shared<detail::Program>();
    const std::string name(entry);
    const char* error = nullptr;
    if (piano_direct_compile(chip_id(), state_->arena->device.uche_trap_base,
                             spirv.data(), spirv.size(), name.c_str(), &program->shader, &error))
        throw std::runtime_error(error);
    return upload(std::move(program));
}

Pipeline Engine::compile_air(std::span<const std::byte> air, std::string_view entry, Size threads,
                             std::vector<uint32_t>* translated_spirv)
{
    if (air.empty() || entry.empty() || entry.find('\0') != std::string_view::npos)
        throw std::invalid_argument("AIR input and compute entry point are required");
    const std::string name(entry);
    auto program = std::make_shared<detail::Program>();
    struct Translation {
        uint32_t chip;
        uint64_t uche_trap;
        piano_direct_shader& result;
        const char* error = nullptr;
        std::exception_ptr exception;
        std::vector<uint32_t>* spirv;
    } translation{chip_id(), state_->arena->device.uche_trap_base, program->shader,
                  nullptr, nullptr, translated_spirv};
    auto consume = +[](void* context, const uint32_t* words, size_t count, const char* name,
                       uint32_t bindings, uint32_t writes, uint32_t root_offset, const piano_direct_spec* specs,
                       size_t spec_count) -> int {
        auto& result = *static_cast<Translation*>(context);
        if (result.spirv) {
            try {
                result.spirv->assign(words, words + count);
            } catch (...) {
                result.exception = std::current_exception();
                return -1;
            }
        }
        const piano_direct_air_abi abi{bindings, writes, root_offset, specs, spec_count};
        return piano_direct_compile_air_spirv(result.chip, result.uche_trap, words, count, name,
                                             &abi, &result.result, &result.error);
    };
    char error[2048]{};
    if (piano_direct_translate_air(reinterpret_cast<const uint8_t*>(air.data()), air.size(),
                                   name.c_str(), threads.data(), consume, &translation,
                                   error, sizeof(error))) {
        if (translation.exception)
            std::rethrow_exception(translation.exception);
        throw std::runtime_error(translation.error ? translation.error : error);
    }
    Pipeline pipeline = upload(std::move(program));
    if (pipeline.threads_per_threadgroup() != threads)
        throw std::runtime_error("translated AIR workgroup shape differs from the requested shape");
    return pipeline;
}

Pipeline Engine::upload(std::shared_ptr<detail::Program> program)
{
    std::unique_ptr<void, decltype(&std::free)> binary(program->shader.binary, std::free);
    program->shader.binary = nullptr;
    const auto& shader = program->shader;
    size_t bytes = shader.binary_bytes;
    if (shader.constant_ubo >= 0) {
        if (shader.constant_data_offset > bytes ||
            shader.constant_data_bytes > bytes - shader.constant_data_offset)
            throw std::runtime_error("ir3 constant data exceeds the shader binary");
        bytes = (bytes + 15) & ~size_t(15);
    }
    program->code = state_->arena->allocate(bytes);
    std::memcpy(program->code->data(), binary.get(), shader.binary_bytes);
    return Pipeline(std::move(program));
}

Fence Engine::dispatch(const Pipeline& pipeline, std::span<const Binding> bindings, Size groups)
{
    return state_->submit(pipeline, bindings, groups);
}

bool Engine::wait(const Fence& fence, std::chrono::nanoseconds timeout)
{
    return state_->wait(fence, timeout);
}

uint32_t Engine::chip_id() const { return state_->arena->device.chip_id; }
Backend Engine::backend() const { return state_->backend; }
CacheStats Engine::cache_stats() const { return state_->arena->stats(); }

DeviceStatus Engine::device_status() const
{
    std::lock_guard lock(state_->mutex);
    NativeAdrenoAbiStatus status{};
    detail::check(state_->arena->io().query(NativeAdrenoMethodGetStatus, status),
                  "PianoA830 GetStatus");
    const uint64_t recoveries = backend() == Backend::iokit ? detail::native_recovery_count() : 0;
    return {status.faults, status.suspends, recoveries};
}

QueueStats Engine::queue_stats() const
{
    std::lock_guard lock(state_->mutex);
    return state_->stats;
}

} // namespace piano::a830
