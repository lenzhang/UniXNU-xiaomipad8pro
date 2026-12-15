/* SPDX-License-Identifier: MIT */
#include "DirectRenderMock.hpp"

#include "../pm4.hpp"
#include "../blit/DirectBlitPm4.hpp"
#include "AdrenoPM4.h"
#include "fd6_hw.h"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

namespace piano::a830::render::test {
namespace {

constexpr uint64_t page = 4096;
constexpr uint32_t read = NativeAdrenoAccessFlagRead;
constexpr uint32_t write = NativeAdrenoAccessFlagWrite;

template<class Record>
bool read_record(const void* input, size_t bytes, Record& record)
{
    if (!input || bytes < sizeof(record))
        return false;
    std::memcpy(&record, input, sizeof(record));
    return true;
}

template<class Record>
IOReturn reply(void* output, size_t* bytes, const Record& record)
{
    if (!output || !bytes || *bytes < sizeof(record))
        return kIOReturnBadArgument;
    std::memcpy(output, &record, sizeof(record));
    *bytes = sizeof(record);
    return kIOReturnSuccess;
}

uint64_t address(std::span<const uint32_t> words)
{
    return uint64_t(words[1]) << 32 | words[0];
}

struct Object {
    uint64_t bytes = 0, address = 0, generation = 0;
    const std::byte* cpu = nullptr;
    uint32_t token = 0;
    bool imported = false, read_only = false;
};

struct View {
    uint64_t address, bytes;
    uint32_t flags;
    Object* object;
};

const View* find(std::span<const View> views, uint64_t address, uint64_t bytes, uint32_t flags)
{
    for (const auto& view : views)
        if ((view.flags & flags) == flags &&
            a830::detail::GpuRange{view.address, view.bytes}.contains(address, bytes, 4))
            return &view;
    return nullptr;
}

std::span<const uint32_t> mapped_words(const View& view, uint64_t address, uint32_t count)
{
    return {reinterpret_cast<const uint32_t*>(view.object->cpu + address - view.object->address), count};
}

class Interpreter {
public:
    explicit Interpreter(std::span<const View> views) : views_(views) {}

    bool decode(std::span<const uint32_t> words, unsigned level = 0)
    {
        std::vector<AdrenoPM4Packet> packets(words.size());
        size_t count = 0;
        if (AdrenoPM4Plan(words.data(), words.size(), packets.data(), packets.size(), &count) != AdrenoPM4Success)
            return false;
        while (!words.empty()) {
            a830::detail::Packet packet{};
            if (!a830::detail::read_packet(words, packet))
                return false;
            const auto data = packet.payload;
            if (packet.register_write) {
                for (size_t i = 0; i < data.size(); ++i)
                    registers_[packet.id + uint32_t(i)] = data[i];
                continue;
            }
            switch (packet.id) {
            case CP_INDIRECT_BUFFER:
                if (level || data.size() != 3 || !call(data))
                    return false;
                break;
            case CP_SET_VISIBILITY_OVERRIDE:
                if (level || data.size() != 1 || data.front() > 1)
                    return false;
                override_ = data.front() != 0;
                break;
            case CP_SET_MARKER:
                if (level || data.size() != 1)
                    return false;
                if (data.front() == A8XX_CP_SET_MARKER_0_MODE(RM6_BIN_VISIBILITY))
                    binning_ = true;
                if (data.front() == A8XX_CP_SET_MARKER_0_MODE(RM7_BIN_VISIBILITY_END))
                    binning_ = false;
                if (data.front() == (A8XX_CP_SET_MARKER_0_MODE(RM6_BIN_RENDER_START) | A8XX_CP_SET_MARKER_0_USES_GMEM))
                    ++stats.tiles;
                break;
            case CP_LOAD_STATE6_GEOM:
            case CP_LOAD_STATE6_FRAG:
                if (!level || data.size() != 5 || !ubo(data))
                    return false;
                break;
            case CP_DRAW_INDX_OFFSET:
            case CP_DRAW_INDIRECT:
            case CP_DRAW_INDX_INDIRECT:
                if (!level || !draw(packet.id, data))
                    return false;
                break;
            case CP_EVENT_WRITE7:
                if (!data.empty() && (data[0] & CP_EVENT_WRITE7_0_EVENT__MASK) == CCU_RESOLVE &&
                    (registers_[REG_A6XX_RB_RESOLVE_OPERATION] & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK) ==
                        A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_STORE) &&
                    (registers_[REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO] & A6XX_RB_RESOLVE_GMEM_BUFFER_INFO_SAMPLES__MASK) &&
                    !(registers_[REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO] & A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO_SAMPLES__MASK))
                    ++stats.resolves;
                // On-chip events have no DMA address. Memory-destination
                // writebacks in a render stream must have manifest coverage.
                if (data.size() == 4 && (data[0] & CP_EVENT_WRITE7_0_WRITE_ENABLED) &&
                    (data[0] & CP_EVENT_WRITE7_0_WRITE_DST__MASK) == CP_EVENT_WRITE7_0_WRITE_DST(EV_DST_RAM) &&
                    !find(views_, address(data.subspan(1)), 4, write))
                    return false;
                break;
            case CP_MEM_TO_MEM:
                if (!level || data.size() != 5 || data[0] ||
                    !find(views_, address(data.subspan(1)), 4, write) ||
                    !find(views_, address(data.subspan(3)), 4, read))
                    return false;
                break;
            case CP_REG_TO_MEM:
                if (data.size() != 3 || !find(views_, address(data.subspan(1)), 4, write))
                    return false;
                break;
            case CP_COND_WRITE5:
                if (data.size() != 8 || !find(views_, address(data.subspan(5)), 4, write))
                    return false;
                if (!overflow_word.first)
                    overflow_word = {address(data.subspan(5)), data[7]};
                break;
            default:
                break;
            }
        }
        return true;
    }

    SubmissionStats stats;
    std::pair<uint64_t, uint32_t> overflow_word{};

private:
    bool call(std::span<const uint32_t> data)
    {
        const auto base = address(data);
        const auto count = data[2];
        const auto* view = find(views_, base, uint64_t(count) * 4, read);
        if (!view || !count || count > 0xfffff || !view->object->cpu || view->object->imported)
            return false;
        ++stats.ib_calls;
        return decode(mapped_words(*view, base, count), 1);
    }

    bool ubo(std::span<const uint32_t> data)
    {
        const auto base = uint64_t(data[4] & A6XX_UBO_1_BASE_HI__MASK) << 32 | data[3];
        return find(views_, base, uint64_t(data[4] >> A6XX_UBO_1_SIZE__SHIFT) * 16, read);
    }

    uint64_t reg_address(uint32_t first) { return uint64_t(registers_[first + 1]) << 32 | registers_[first]; }

    bool shader(uint32_t base, uint32_t instructions, bool required)
    {
        const auto iova = reg_address(base);
        const auto bytes = 128ull * registers_[instructions];
        if (!required)
            return iova == 0 && bytes == 0;
        return bytes && iova % 128 == 0 && find(views_, iova, bytes, read);
    }

    bool draw(uint32_t opcode, std::span<const uint32_t> data)
    {
        if (!shader(REG_A6XX_SP_VS_BASE, REG_A6XX_SP_VS_INSTR_SIZE, true) ||
            !shader(REG_A6XX_SP_PS_BASE, REG_A6XX_SP_PS_INSTR_SIZE, !binning_) ||
            (!override_ && binning_))
            return false;
        if (opcode == CP_DRAW_INDX_OFFSET && data.size() != 3 && data.size() != 7)
            return false;
        if (opcode == CP_DRAW_INDIRECT && (data.size() != 3 || !find(views_, address(data.subspan(1)), 16, read)))
            return false;
        if (opcode == CP_DRAW_INDX_INDIRECT &&
            (data.size() != 6 || !find(views_, address(data.subspan(4)), 20, read)))
            return false;
        if (data.empty())
            return false;
        const auto index_stride = (data[0] & (3u << 10)) == (1u << 10) ? 2u : 4u;
        if (opcode == CP_DRAW_INDX_OFFSET && data.size() == 7 &&
            !find(views_, address(data.subspan(4)) & ~UINT64_C(3), uint64_t(data[6]) * index_stride, read))
            return false;
        if (opcode == CP_DRAW_INDX_INDIRECT &&
            !find(views_, address(data.subspan(1)) & ~UINT64_C(3), uint64_t(data[3]) * index_stride, read))
            return false;
        if (binning_) {
            ++stats.bin_draws;
        } else {
            ++stats.draws;
            const auto heap = reg_address(REG_A7XX_SP_GFX_BINDLESS_BASE(1)) & ~UINT64_C(3);
            const auto count = uint32_t(stats.fragment_descriptor.size());
            if (const auto* view = find(views_, heap, count * sizeof(uint32_t), read))
                std::ranges::copy(mapped_words(*view, heap, count), stats.fragment_descriptor.begin());
        }
        return true;
    }

    std::span<const View> views_;
    std::map<uint32_t, uint32_t> registers_;
    bool binning_ = false, override_ = false;
};

} // namespace

struct GraphicsMock::State {
    explicit State(a830::detail::MockOptions options) : base(a830::detail::make_mock(options)) {}
    std::shared_ptr<a830::detail::Transport> base;
    std::mutex mutex;
    std::map<uint64_t, Object> objects;
    std::set<uint64_t> written;
    struct Copy { void* destination; const void* source; uint32_t value; size_t bytes = 4; };
    std::vector<Copy> copies;
    SubmissionStats stats;
    uint32_t fence = UINT32_MAX - 2, pending = 0;
    uint64_t sequence = 0;
    bool tagged = true;
    bool force_overflow = false;

    IOReturn submit(const NativeAdrenoAbiSubmitManifest& req, void* out, size_t* out_bytes)
    {
        if (pending)
            return kIOReturnBusy;
        const bool cpu_tags = req.manifest_flags & NativeAdrenoManifestFlagHasCpuTags;
        if (!req.base.buffer_count || req.base.buffer_count > NativeAdrenoAbiMaxBuffers ||
            !req.manifest_seq || req.manifest_seq <= sequence || cpu_tags != tagged ||
            !req.access_count || req.access_count > (tagged ? NativeAdrenoAbiMaxManifestAccesses :
                                                       NativeAdrenoAbiMaxManifestLegacyAccesses) ||
            !(req.manifest_flags & NativeAdrenoManifestFlagComplete))
            return kIOReturnBadArgument;

        std::vector<View> views;
        std::set<uint64_t> seen, writes;
        for (unsigned i = 0; i < req.access_count; ++i) {
            NativeAdrenoAbiSubmitAccessLegacy entry{};
            if (tagged)
                entry = {req.accesses[i].handle, req.accesses[i].offset_pages, req.accesses[i].pages_and_flags};
            else
                std::memcpy(&entry, reinterpret_cast<const std::byte*>(req.accesses) + i * sizeof(entry),
                            sizeof(entry));
            const auto found = objects.find(entry.handle);
            const auto bytes = uint64_t(entry.pages_and_flags & NativeAdrenoAccessPageCountMask) * page;
            const auto offset = uint64_t(entry.offset_pages) * page;
            const auto flags = entry.pages_and_flags & (read | write);
            if (found == objects.end() || !found->second.address ||
                !bytes || !flags || offset > found->second.bytes || bytes > found->second.bytes - offset ||
                !seen.insert(entry.handle).second || ((flags & write) && found->second.read_only))
                return kIOReturnBadArgument;
            auto& object = found->second;
            views.push_back({object.address + offset, bytes, flags, &object});
            if (flags & write)
                writes.insert(entry.handle);
        }
        const auto& primary = req.base.buffers[0];
        for (unsigned i = 0; i < req.base.buffer_count; ++i) {
            const auto& entry = req.base.buffers[i];
            const auto* ib = find(views, entry.iova, entry.bytes, i ? 0 : read);
            const auto object = objects.find(entry.handle);
            if (!ib || object == objects.end() || ib->object != &object->second ||
                !ib->object->cpu || ib->object->imported || entry.bytes > 0xfffff * 4 ||
                entry.bytes % 4 || (i && entry.bytes != 8))
                return kIOReturnBadArgument;
            if (i && !std::ranges::equal(mapped_words(*ib, entry.iova, 2),
                                         std::array{a830::detail::anchor_header(), 0u}))
                return kIOReturnBadArgument;
        }
        const auto* root = find(views, primary.iova, primary.bytes, read);
        const auto words = mapped_words(*root, primary.iova, uint32_t(primary.bytes / 4));
        Interpreter interpreter(views);
        std::vector<blit::BlitPacket> packets;
        std::vector<Copy> transfers;
        if (blit::decode_blit_stream(words, {}, packets, nullptr)) {
            auto pointer = [&](uint64_t iova, size_t bytes, uint32_t flags) -> std::byte* {
                const auto* view = find(views, iova, bytes, flags);
                return view && view->object->cpu ? const_cast<std::byte*>(view->object->cpu) + iova - view->object->address : nullptr;
            };
            for (const auto& packet : packets) {
                if (packet.kind == blit::BlitPacketKind::MemToMem || packet.kind == blit::BlitPacketKind::Memcpy) {
                    auto* dst = pointer(packet.address, packet.copy_bytes, write);
                    const auto* src = pointer(packet.src, packet.copy_bytes, read);
                    if (!dst || !src)
                        return kIOReturnBadArgument;
                    transfers.push_back({dst, src, 0, packet.copy_bytes});
                } else if (packet.kind == blit::BlitPacketKind::MemWrite) {
                    auto* dst = pointer(packet.address, packet.data.size_bytes(), write);
                    if (!dst)
                        return kIOReturnBadArgument;
                    for (size_t i = 0; i < packet.data.size(); ++i)
                        transfers.push_back({dst + i * sizeof(uint32_t), nullptr, packet.data[i]});
                }
            }
            if (transfers.empty())
                return kIOReturnBadArgument;
        } else if (!interpreter.decode(words)) {
            return kIOReturnBadArgument;
        }

        uint32_t next = fence == UINT32_MAX ? 1 : fence + 1;
        const auto status = reply(out, out_bytes, NativeAdrenoAbiSubmitReply{next});
        if (status != kIOReturnSuccess)
            return status;
        pending = fence = next;
        sequence = req.manifest_seq;
        written = std::move(writes);
        stats.blits += !transfers.empty();
        copies = std::move(transfers);
        if (force_overflow && interpreter.overflow_word.first) {
            const auto [address, value] = interpreter.overflow_word;
            const auto* view = find(views, address, sizeof(value), write);
            std::memcpy(const_cast<std::byte*>(view->object->cpu) + address - view->object->address,
                        &value, sizeof(value));
            force_overflow = false;
        }
        ++stats.submitted;
        stats.draws += interpreter.stats.draws;
        if (interpreter.stats.draws)
            stats.fragment_descriptor = interpreter.stats.fragment_descriptor;
        stats.bin_draws += interpreter.stats.bin_draws;
        stats.ib_calls += interpreter.stats.ib_calls;
        stats.tiles += interpreter.stats.tiles;
        stats.resolves += interpreter.stats.resolves;
        stats.max_manifest = std::max(stats.max_manifest, req.access_count);
        stats.max_buffers = std::max(stats.max_buffers, req.base.buffer_count);
        return kIOReturnSuccess;
    }
};

GraphicsMock::GraphicsMock(bool tagged, a830::detail::MockOptions options)
    : state_(std::make_unique<State>(options)) { state_->tagged = tagged; }
GraphicsMock::~GraphicsMock() = default;

IOReturn GraphicsMock::call(unsigned method, const void* in, size_t in_bytes,
                            void* out, size_t* out_bytes)
{
    auto& s = *state_;
    std::lock_guard guard(s.mutex);
    if (method == NativeAdrenoMethodSubmitManifest) {
        NativeAdrenoAbiSubmitManifest request{};
        return read_record(in, in_bytes, request) ?
            s.submit(request, out, out_bytes) : kIOReturnBadArgument;
    }
    if (method == NativeAdrenoMethodGetSurfaceGen) {
        NativeAdrenoAbiSurfaceGenQuery request{};
        if (!read_record(in, in_bytes, request) || !s.objects.contains(request.handle))
            return kIOReturnBadArgument;
        return reply(out, out_bytes, NativeAdrenoAbiSurfaceGenReply{s.objects[request.handle].generation});
    }
    if (method == NativeAdrenoMethodWaitFence && s.pending) {
        NativeAdrenoAbiWaitFence request{};
        if (!read_record(in, in_bytes, request) || request.fence != s.pending)
            return kIOReturnBadArgument;
        if (!request.timeout_ns)
            return kIOReturnTimeout;
        for (const auto& copy : s.copies)
            std::memmove(copy.destination, copy.source ? copy.source : &copy.value, copy.bytes);
        s.copies.clear();
        for (uint64_t handle : s.written) {
            auto& object = s.objects.at(handle);
            object.generation += UINT64_C(1) << 32;
            s.stats.imported_writes += object.imported;
        }
        s.pending = 0;
        s.written.clear();
        ++s.stats.retired;
        return kIOReturnSuccess;
    }

    const auto status = s.base->call(method, in, in_bytes, out, out_bytes);
    if (status != kIOReturnSuccess)
        return status;
    if (method == NativeAdrenoMethodQuery) {
        NativeAdrenoAbiParams params{};
        if (!out_bytes || !read_record(out, *out_bytes, params))
            return kIOReturnBadArgument;
        params.flags |= NativeAdrenoParamsSubmitManifest |
                        (s.tagged ? NativeAdrenoParamsSubmitManifestSeed : 0u);
        return reply(out, out_bytes, params);
    }
    if (method == NativeAdrenoMethodBoAlloc || method == NativeAdrenoMethodBoImport) {
        NativeAdrenoAbiBoAllocReply response{};
        if (!out_bytes || !read_record(out, *out_bytes, response))
            return kIOReturnBadArgument;
        NativeAdrenoAbiBoAlloc alloc{};
        NativeAdrenoAbiBoImport import{};
        if (method == NativeAdrenoMethodBoAlloc && read_record(in, in_bytes, alloc))
            s.objects.emplace(response.handle, Object{.bytes = alloc.bytes});
        if (method == NativeAdrenoMethodBoImport && read_record(in, in_bytes, import))
            s.objects.emplace(response.handle, Object{.bytes = import.bytes,
                .cpu = reinterpret_cast<const std::byte*>(import.address), .imported = true});
    }
    if (method == NativeAdrenoMethodBoMap) {
        NativeAdrenoAbiBoMap request{};
        if (read_record(in, in_bytes, request)) {
            auto& object = s.objects.at(request.handle);
            object.address = request.iova;
            object.read_only = (request.permissions & 2) == 0;
        }
    }
    if (method == NativeAdrenoMethodBoCpuMap) {
        NativeAdrenoAbiBoCpuMap request{};
        NativeAdrenoAbiBoCpuMapReply response{};
        if (out_bytes && read_record(in, in_bytes, request) && read_record(out, *out_bytes, response))
            s.objects.at(request.handle).token = response.token;
    }
    if (method == NativeAdrenoMethodBoFree) {
        NativeAdrenoAbiBoFree request{};
        if (read_record(in, in_bytes, request))
            s.objects.erase(request.handle);
    }
    return status;
}

IOReturn GraphicsMock::map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes)
{
    auto& s = *state_;
    std::lock_guard guard(s.mutex);
    const auto status = s.base->map_cpu(token, coherent, address, bytes);
    if (status == kIOReturnSuccess)
        for (auto& [handle, object] : s.objects)
            if (object.token == token)
                object.cpu = reinterpret_cast<const std::byte*>(address);
    return status;
}

IOReturn GraphicsMock::unmap_cpu(unsigned token, uintptr_t address)
{
    auto& s = *state_;
    std::lock_guard guard(s.mutex);
    const auto status = s.base->unmap_cpu(token, address);
    if (status == kIOReturnSuccess)
        for (auto& [handle, object] : s.objects)
            if (object.token == token)
                object.cpu = nullptr;
    return status;
}

void GraphicsMock::overflow_next_binning_pass()
{
    std::lock_guard guard(state_->mutex);
    state_->force_overflow = true;
}

SubmissionStats GraphicsMock::stats() const
{
    std::lock_guard guard(state_->mutex);
    return state_->stats;
}

} // namespace piano::a830::render::test
