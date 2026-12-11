/* SPDX-License-Identifier: MIT */
#include "transport.hpp"

#include "PianoGpuInputs.h"
#include "pm4.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>

#include "fd6_hw.h"
#include "adreno_pm4.xml.h"

namespace piano::a830::detail {
namespace {

constexpr uint64_t window_start = UINT64_C(0x100000000);
constexpr uint64_t window_size = UINT64_C(4) << 30;
constexpr uint64_t object_limit = UINT64_C(1) << NativeAdrenoAbiMaxBoBytesShift;

struct Object {
    std::vector<std::byte> owned;
    std::span<std::byte> imported;
    uint64_t address = 0;
    uint32_t token = 0;
    bool cpu_mapped = false;
    bool read_only = false;

    std::span<const std::byte> data() const { return imported.empty() ? std::span(owned) : imported; }
    std::span<std::byte> data() { return imported.empty() ? std::span(owned) : imported; }
};

struct Job {
    uint32_t fence;
    Object* writeback;
    size_t offset;
    uint32_t tag;
    std::set<uint64_t> handles;
};

class MockTransport final : public Transport {
public:
    explicit MockTransport(MockOptions options) : options_(options) {}

    IOReturn call(unsigned selector, const void* input, size_t input_bytes,
                  void* output, size_t* output_bytes) override
    {
        std::lock_guard guard(mutex_);
        auto read = [=]<class Record>(Record& record) {
            if (!input || input_bytes != sizeof(record))
                return false;
            std::memcpy(&record, input, sizeof(record));
            return true;
        };
        auto reply = [=]<class Record>(const Record& record) -> IOReturn {
            if (!output || !output_bytes || *output_bytes < sizeof(record))
                return kIOReturnBadArgument;
            std::memcpy(output, &record, sizeof(record));
            *output_bytes = sizeof(record);
            return kIOReturnSuccess;
        };

        switch (selector) {
        case NativeAdrenoMethodQuery: {
            // Exercise callers' handling of optional flags.
            const NativeAdrenoAbiParams params{NativeAdrenoAbiVersion, 39, 48,
                                                NativeAdrenoParamsHostImport | 0x80000000u, object_limit};
            return reply(params);
        }
        case NativeAdrenoMethodGetDeviceInfo: {
            const NativeAdrenoAbiDeviceInfo device{
                .chip_id = PIANO_GPU_CHIP_ID,
                .uche_trap_base = UINT64_C(0x1fffffffff000),
                .va_start = window_start,
                .va_size = window_size,
                .flags = NativeAdrenoDeviceClientIova | 0x80000000u,
            };
            return reply(device);
        }
        case NativeAdrenoMethodGetStatus:
            return reply(NativeAdrenoAbiStatus{});
        case NativeAdrenoMethodBoAlloc: {
            NativeAdrenoAbiBoAlloc req{};
            if (!read(req) || !req.bytes || req.bytes > object_limit || req.bytes % 4096 ||
                req.align_log2 < 12 || req.align_log2 > 24)
                return kIOReturnBadArgument;
            const uint64_t handle = next_handle_++;
            objects_.emplace(handle, Object{std::vector<std::byte>(req.bytes)});
            auto status = reply(NativeAdrenoAbiBoAllocReply{handle});
            if (status != kIOReturnSuccess)
                objects_.erase(handle);
            return status;
        }
        case NativeAdrenoMethodBoImport: {
            NativeAdrenoAbiBoImport req{};
            if (!read(req) || !req.address || !req.bytes || req.bytes > object_limit ||
                req.bytes > UINTPTR_MAX - req.address || (req.address | req.bytes) % 4096)
                return kIOReturnBadArgument;
            const uint64_t handle = next_handle_++;
            const auto status = reply(NativeAdrenoAbiBoAllocReply{handle});
            if (status == kIOReturnSuccess)
                objects_.emplace(handle, Object{.imported = {
                    reinterpret_cast<std::byte*>(req.address), size_t(req.bytes)}});
            return status;
        }
        case NativeAdrenoMethodBoMap: {
            NativeAdrenoAbiBoMap req{};
            if (!read(req))
                return kIOReturnBadArgument;
            auto* bo = find(req.handle);
            if (!bo || bo->address || req.iova < window_start || req.iova % 4096 ||
                req.iova - window_start >= window_size ||
                bo->data().size() > window_size - (req.iova - window_start) ||
                (req.permissions != 3 && (req.permissions != 1 || bo->imported.empty())) ||
                req.writeback != 0 || req.shareability != 2)
                return kIOReturnBadArgument;
            if (fault(MockFault::bo_map))
                return kIOReturnNoMemory;
            for (const auto& [handle, other] : objects_)
                if (other.address && req.iova < other.address + other.data().size() &&
                    other.address < req.iova + bo->data().size())
                    return kIOReturnBadArgument;
            auto status = reply(NativeAdrenoAbiBoMapReply{req.iova});
            if (status == kIOReturnSuccess) {
                bo->address = req.iova;
                bo->read_only = req.permissions == 1;
            }
            return status;
        }
        case NativeAdrenoMethodBoCpuMap: {
            NativeAdrenoAbiBoCpuMap req{};
            if (!read(req))
                return kIOReturnBadArgument;
            auto* bo = find(req.handle);
            if (!bo || bo->token || !bo->imported.empty())
                return kIOReturnBadArgument;
            const uint32_t token = next_token_++;
            auto status = reply(NativeAdrenoAbiBoCpuMapReply{token, 0, bo->data().size()});
            if (status == kIOReturnSuccess)
                bo->token = token;
            return status;
        }
        case NativeAdrenoMethodBoCpuUnmap: {
            NativeAdrenoAbiBoCpuUnmap req{};
            if (!read(req))
                return kIOReturnBadArgument;
            auto* bo = find(req.handle);
            if (!bo || !bo->token || bo->token != req.token || bo->cpu_mapped)
                return kIOReturnBadArgument;
            bo->token = 0;
            return kIOReturnSuccess;
        }
        case NativeAdrenoMethodBoFree: {
            NativeAdrenoAbiBoFree req{};
            if (!read(req))
                return kIOReturnBadArgument;
            auto* bo = find(req.handle);
            if (!bo || bo->token || bo->cpu_mapped)
                return kIOReturnBadArgument;
            for (const auto& job : jobs_)
                if (job.handles.contains(req.handle))
                    return kIOReturnBusy;
            if (fault(MockFault::free_bo))
                return kIOReturnIOError;
            objects_.erase(req.handle);
            return kIOReturnSuccess;
        }
        case NativeAdrenoMethodSubmit: {
            NativeAdrenoAbiSubmit req{};
            if (!read(req))
                return kIOReturnBadArgument;
            return submit(req, reply, output_bytes);
        }
        case NativeAdrenoMethodWaitFence: {
            NativeAdrenoAbiWaitFence req{};
            if (!read(req))
                return kIOReturnBadArgument;
            if (fault(MockFault::wait_error))
                return kIOReturnIOError;
            return wait(req);
        }
        default:
            return kIOReturnUnsupported;
        }
    }

    IOReturn map_cpu(unsigned token, bool, uintptr_t& address, size_t& bytes) override
    {
        std::lock_guard guard(mutex_);
        auto* bo = from_token(token);
        if (!bo || bo->cpu_mapped)
            return kIOReturnBadArgument;
        if (fault(MockFault::cpu_map))
            return kIOReturnNoMemory;
        bo->cpu_mapped = true;
        address = reinterpret_cast<uintptr_t>(bo->data().data());
        bytes = bo->data().size();
        return kIOReturnSuccess;
    }

    IOReturn unmap_cpu(unsigned token, uintptr_t address) override
    {
        std::lock_guard guard(mutex_);
        auto* bo = from_token(token);
        if (!bo || !bo->cpu_mapped || address != reinterpret_cast<uintptr_t>(bo->data().data()))
            return kIOReturnBadArgument;
        bo->cpu_mapped = false;
        return kIOReturnSuccess;
    }

private:
    bool fault(MockFault point)
    {
        return options_.fault == point && ++fault_attempts_ == options_.fail_on;
    }

    Object* find(uint64_t handle)
    {
        const auto iter = objects_.find(handle);
        return iter == objects_.end() ? nullptr : &iter->second;
    }

    Object* from_token(unsigned token)
    {
        for (auto& [handle, bo] : objects_)
            if (token && bo.token == token)
                return &bo;
        return nullptr;
    }

    Object* referenced(Job& job, uint64_t address, uint64_t bytes, uint64_t alignment,
                       bool allow_import = false)
    {
        for (const auto handle : job.handles) {
            auto* bo = find(handle);
            if ((allow_import || bo->imported.empty()) &&
                GpuRange{bo->address, bo->data().size()}.contains(address, bytes, alignment))
                return bo;
        }
        if (allow_import)
            for (auto& [handle, bo] : objects_)
                if (!bo.imported.empty() &&
                    GpuRange{bo.address, bo.data().size()}.contains(address, bytes, alignment)) {
                    job.handles.insert(handle);
                    return &bo;
                }
        return nullptr;
    }

    std::span<const uint32_t> words(const Object& bo, uint64_t address, uint64_t bytes)
    {
        const auto* data = bo.data().data() + (address - bo.address);
        return {reinterpret_cast<const uint32_t*>(data), size_t(bytes / 4)};
    }

    template<class Reply>
    IOReturn submit(const NativeAdrenoAbiSubmit& req, Reply reply, size_t* reply_bytes)
    {
        if (!req.buffer_count || req.buffer_count > NativeAdrenoAbiMaxBuffers ||
            req.queue != 0 || req.reserved || req.wait_fence > UINT32_MAX)
            return kIOReturnBadArgument;
        if (jobs_.size() >= options_.max_jobs)
            return kIOReturnBusy;

        Job job{};
        for (unsigned i = 0; i < req.buffer_count; ++i) {
            const auto& ib = req.buffers[i];
            const auto* bo = find(ib.handle);
            if (!bo || !bo->address || !bo->imported.empty() || ib.bytes % 4 || ib.bytes > 0xfffff * 4 ||
                !GpuRange{bo->address, bo->data().size()}.contains(ib.iova, ib.bytes, 4))
                return kIOReturnBadArgument;
            job.handles.insert(ib.handle);
            if (i && (ib.iova != bo->address ||
                      !std::ranges::equal(words(*bo, ib.iova, ib.bytes),
                                          std::array{anchor_header(), uint32_t(0)})))
                return kIOReturnBadArgument;
        }

        const auto& primary = req.buffers[0];
        auto stream = words(*find(primary.handle), primary.iova, primary.bytes);
        Packet packet{};
        if (!read_packet(stream, packet) || packet.register_write ||
            packet.id != CP_INDIRECT_BUFFER || packet.payload.size() != 3)
            return kIOReturnBadArgument;
        auto address = [](std::span<const uint32_t> pair) {
            return pair[0] | (uint64_t(pair[1]) << 32);
        };
        const uint64_t preamble = address(packet.payload);
        const uint64_t preamble_bytes = uint64_t(packet.payload[2]) * 4;
        const auto* preamble_bo = referenced(job, preamble, preamble_bytes, 4);
        if (!preamble_bo || !validate_preamble(words(*preamble_bo, preamble, preamble_bytes)))
            return kIOReturnBadArgument;
        bool executed = false;
        uint64_t code = 0;
        uint64_t instruction_bytes = 0;
        while (!stream.empty()) {
            if (!read_packet(stream, packet))
                return kIOReturnBadArgument;
            if (packet.register_write) {
                if (packet.id == REG_A6XX_SP_CS_BASE && packet.payload.size() == 2)
                    code = address(packet.payload);
                if (packet.id == REG_A6XX_SP_CS_INSTR_SIZE && packet.payload.size() == 1)
                    instruction_bytes = uint64_t(packet.payload.front()) * 128;
                continue;
            }
            if (packet.id == CP_LOAD_STATE6_FRAG && !check_cs_load(job, packet.payload))
                return kIOReturnBadArgument;
            if (packet.id == CP_EXEC_CS) {
                if (executed || packet.payload.size() != 4 ||
                    !referenced(job, code, instruction_bytes, 128))
                    return kIOReturnBadArgument;
                executed = true;
            }
            if (packet.id == CP_EVENT_WRITE7 && packet.payload.size() == 4 &&
                packet.payload[0] == (CACHE_CLEAN | CP_EVENT_WRITE7_0_WRITE_ENABLED)) {
                const uint64_t writeback = address(packet.payload.subspan(1));
                job.writeback = referenced(job, writeback, sizeof(uint32_t), 4);
                if (!job.writeback)
                    return kIOReturnBadArgument;
                job.offset = writeback - job.writeback->address;
                job.tag = packet.payload[3];
            }
        }
        if (!executed || !job.writeback || !job.tag)
            return kIOReturnBadArgument;

        // Start near rollover to verify that the userspace FIFO never compares
        // native 32-bit fence values as monotonically increasing integers.
        if (++last_fence_ == 0)
            ++last_fence_;
        job.fence = last_fence_;
        auto status = reply(NativeAdrenoAbiSubmitReply{job.fence});
        if (status != kIOReturnSuccess)
            return status;
        jobs_.push_back(std::move(job));
        if (fault(MockFault::submit_reply))
            *reply_bytes = 0;
        return kIOReturnSuccess;
    }

    bool check_cs_load(Job& job, std::span<const uint32_t> payload)
    {
        if (payload.size() < 3 || payload[1] || payload[2])
            return false;
        const auto ctrl = payload.front();
        if ((ctrl & CP_LOAD_STATE6_0_STATE_SRC__MASK) != CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) ||
            (ctrl & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) != CP_LOAD_STATE6_0_STATE_BLOCK(SB6_CS_SHADER))
            return false;
        if ((ctrl & CP_LOAD_STATE6_0_STATE_TYPE__MASK) != CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO) ||
            (ctrl >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT) != 1 || payload.size() != 5)
            return false;

        const uint64_t iova = payload[3] | (uint64_t(payload[4] & A6XX_UBO_1_BASE_HI__MASK) << 32);
        const uint64_t bytes = uint64_t(payload[4] >> A6XX_UBO_1_SIZE__SHIFT) * 16;
        const auto* bo = referenced(job, iova, bytes, 16);
        if (!bo)
            return false;
        if ((ctrl & CP_LOAD_STATE6_0_DST_OFF__MASK) != PIANO_DIRECT_ARGUMENT_UBO)
            return true;
        if (bytes > sizeof(ArgumentTable))
            return false;

        auto entries = words(*bo, iova, bytes);
        const uint64_t first = entries[0] | (uint64_t(entries[1]) << 32);
        if (entries.size() == 4 && first && !entries[2] && !entries[3])
            return check_root_table(job, first);
        while (!entries.empty()) {
            const uint64_t arg = entries[0] | (uint64_t(entries[1]) << 32);
            if (entries[3] || ((arg || entries[2]) && !referenced(job, arg, entries[2], 4, true)))
                return false;
            entries = entries.subspan(4);
        }
        return true;
    }

    bool check_root_table(Job& job, uint64_t iova)
    {
        const auto* bo = referenced(job, iova, sizeof(RootTable), 32);
        if (!bo)
            return false;
        RootTable table;
        std::memcpy(&table, bo->data().data() + (iova - bo->address), sizeof(table));
        const auto& sink = table.entries[1];
        if (table.entries[0] != RootTable::Entry{} ||
            sink[0] != iova + offsetof(RootTable, sink) ||
            sink[1] != RootTable::first_resident || sink[2] > PIANO_DIRECT_BINDINGS || sink[3])
            return false;

        uint64_t end = 0;
        for (unsigned i = 2; i < table.entries.size(); ++i) {
            const auto& entry = table.entries[i];
            const bool resident = i >= RootTable::first_resident;
            if ((resident && i >= sink[1] + sink[2]) ||
                (!resident && !entry[0])) {
                if (entry != RootTable::Entry{})
                    return false;
                continue;
            }
            if (entry[0] != entry[1] || entry[3] || !referenced(job, entry[0], entry[2], 4, true) ||
                (resident && entry[0] < end))
                return false;
            if (resident)
                end = entry[0] + entry[2];
        }
        return true;
    }

    IOReturn wait(const NativeAdrenoAbiWaitFence& req)
    {
        if (req.fence > UINT32_MAX || !req.fence)
            return kIOReturnBadArgument;
        const auto iter = std::ranges::find(jobs_, req.fence, &Job::fence);
        if (iter == jobs_.end())
            return kIOReturnBadArgument;
        if (!req.timeout_ns)
            return kIOReturnTimeout;

        auto count = std::distance(jobs_.begin(), iter) + 1;
        while (count-- > 0) {
            const auto& job = jobs_.front();
            std::memcpy(job.writeback->data().data() + job.offset, &job.tag, sizeof(job.tag));
            jobs_.pop_front();
        }
        return kIOReturnSuccess;
    }

    std::mutex mutex_;
    MockOptions options_;
    unsigned fault_attempts_ = 0;
    std::map<uint64_t, Object> objects_;
    std::deque<Job> jobs_;
    uint64_t next_handle_ = 1;
    uint32_t next_token_ = 1;
    uint32_t last_fence_ = UINT32_MAX - 2;
};
} // namespace

std::shared_ptr<Transport> make_mock(MockOptions options)
{
    return std::make_shared<MockTransport>(options);
}

} // namespace piano::a830::detail
