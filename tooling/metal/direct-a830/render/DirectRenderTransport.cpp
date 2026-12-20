/* SPDX-License-Identifier: MIT */
#include "DirectRenderTransport.hpp"

#include "AdrenoPM4.h"
#include "../pm4.hpp"
#include "../mock.hpp"
#include "../GpuTiming.hpp"

#include <libkern/OSCacheControl.h>
#include <os/lock.h>
#include <os/log.h>
#include <algorithm>
#include <iterator>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace {
struct ImportResidency {
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    uint64_t count = 0, bytes = 0, window = 0, aperture = 0;
    unsigned high_water = 0;
    bool refusal_reported = false;
};
ImportResidency imports;

struct ResidencySnapshot {
    uint64_t private_bytes = 0, pending_count = 0, pending_bytes = 0;
    uint64_t deferred_count = 0, deferred_bytes = 0, largest_free = 0;
    bool pending_read = false;
};
using MetalResidencyStats = void (*)(uint64_t* abandoned, uint64_t* cache);
std::atomic<MetalResidencyStats> metal_residency_stats;

void emit_residency(unsigned threshold, bool refusal, const ResidencySnapshot& snapshot,
                    uint64_t count, uint64_t total, uint64_t window)
{
    uint64_t abandoned = 0, cache = 0;
    if (const auto provider = metal_residency_stats.load(std::memory_order_acquire))
        provider(&abandoned, &cache);
    char line[768];
    std::snprintf(line, sizeof(line), "native-metal direct: import_threshold=%u aperture_refusal=%u "
        "import_count=%llu import_bytes=%llu va_window_bytes=%llu private_bytes=%llu "
        "pending_submissions=%llu pending_bytes=%llu deferred_frees=%llu deferred_bytes=%llu "
        "abandoned_objects=%llu surface_cache_entries=%llu largest_free_iova_bytes=%llu pending_read=%u",
        threshold, unsigned(refusal), (unsigned long long)count, (unsigned long long)total,
        (unsigned long long)window, (unsigned long long)snapshot.private_bytes,
        (unsigned long long)snapshot.pending_count, (unsigned long long)snapshot.pending_bytes,
        (unsigned long long)snapshot.deferred_count, (unsigned long long)snapshot.deferred_bytes,
        (unsigned long long)abandoned, (unsigned long long)cache, (unsigned long long)snapshot.largest_free,
        unsigned(snapshot.pending_read));
    static os_log_t log = os_log_create("com.unixnu.piano.direct", "residency");
    os_log(log, "%{public}s", line);
    std::fprintf(stderr, "%s\n", line);
}

template<class MakeSnapshot>
void count_import(uint64_t bytes, uint64_t window, MakeSnapshot&& make_snapshot)
{
    os_unfair_lock_lock(&imports.lock);
    ++imports.count;
    imports.bytes += bytes;
    imports.window = window;
    const uint64_t total = imports.bytes, count = imports.count;
    const unsigned previous = imports.high_water;
    if (window && total >= window / 2)
        imports.high_water = std::max(imports.high_water, 50u);
    if (window && total >= window - window / 5)
        imports.high_water = 80;
    const unsigned reached = imports.high_water;
    os_unfair_lock_unlock(&imports.lock);
    if ((previous >= 50 || reached < 50) && (previous >= 80 || reached < 80))
        return;
    const auto snapshot = make_snapshot();
    for (const auto threshold : {50u, 80u}) {
        if (previous < threshold && reached >= threshold)
            emit_residency(threshold, false, snapshot, count, total, window);
    }
}

template<class MakeSnapshot>
void report_aperture_refusal(MakeSnapshot&& make_snapshot)
{
    os_unfair_lock_lock(&imports.lock);
    if (imports.refusal_reported) {
        os_unfair_lock_unlock(&imports.lock);
        return;
    }
    imports.refusal_reported = true;
    const auto count = imports.count, total = imports.bytes, window = imports.window;
    os_unfair_lock_unlock(&imports.lock);
    emit_residency(0, true, make_snapshot(), count, total, window);
}

void release_import(uint64_t bytes)
{
    os_unfair_lock_lock(&imports.lock);
    --imports.count;
    imports.bytes -= bytes;
    os_unfair_lock_unlock(&imports.lock);
}
} // namespace

extern "C" void piano_render_set_metal_residency_stats(MetalResidencyStats provider)
{
    metal_residency_stats.store(provider, std::memory_order_release);
}

extern "C" void piano_render_import_stats(uint64_t* count, uint64_t* bytes, uint64_t* window)
{
    os_unfair_lock_lock(&imports.lock);
    *count = imports.count;
    *bytes = imports.bytes;
    *window = imports.window;
    os_unfair_lock_unlock(&imports.lock);
}

namespace piano::a830::render {

thread_local std::shared_ptr<const void> RenderResidencyScope::current_;

RenderResidencyScope::RenderResidencyScope(std::shared_ptr<const void> residency)
    : previous_(std::exchange(current_, std::move(residency)))
{}

RenderResidencyScope::~RenderResidencyScope()
{
    current_ = std::move(previous_);
}

} // namespace piano::a830::render

namespace piano::a830::render::detail {
namespace {

constexpr uint64_t page = 4096;
constexpr uint64_t va_limit = UINT64_C(1) << 48;
constexpr uint64_t wait_ns = 5'000'000'000;
// The first wait can expire before a 10 s watchdog even starts the reset.
constexpr uint64_t resync_wait_ns = 10'000'000'000;
constexpr uint64_t anchor_bytes = 8;
// Sized for the passes a pipelined queue keeps outstanding: two batched jobs
// in flight plus the batch being encoded, a few BOs each (draw IB, primary
// IB, a 256 KiB arena).
constexpr size_t max_transient_pool_bos = Device::max_inflight_jobs * NativeAdrenoAbiMaxBuffers;
constexpr uint64_t max_transient_pool_bytes = 16u << 20;
// Keep a recyclable working set in flight. A single large job can use the
// existing BO/VA allocation limits, but waits for previous transient users.
constexpr uint64_t inflight_transient_budget = max_transient_pool_bytes;
constexpr uint64_t max_transient_pool_bo_bytes = 2u << 20;

void check(IOReturn status, const char* action)
{
    if (status != kIOReturnSuccess)
        throw std::system_error(status, std::system_category(), action);
}

bool valid_window(IovaWindow window)
{
    return window.base && window.bytes && !(window.base % page) && !(window.bytes % page) &&
           window.base < va_limit && window.bytes <= va_limit - window.base;
}

const Access* live_mapping(const Chunk& chunk, uint64_t address, uint64_t bytes, uint64_t alignment,
                           uint32_t flags = NativeAdrenoAccessFlagRead)
{
    if (!address || !bytes || !alignment || address % alignment)
        return nullptr;
    for (const auto& access : chunk.accesses) {
        const auto& bo = *access.allocation;
        if ((access.flags & flags) == flags && address >= bo.address && address - bo.address < bo.length &&
            bytes <= bo.length - (address - bo.address))
            return &access;
    }
    return nullptr;
}

[[noreturn]] void descriptor_error(const DescriptorTrace& draw, std::string_view reason)
{
    throw std::runtime_error("descriptor-submit rejected draw=" + std::to_string(draw.draw) +
                             " stage=" + draw.stage + ": " + std::string(reason));
}

} // namespace

void validate_descriptors(const Chunk& chunk)
{
    const auto locate = [&](uint64_t address, uint64_t length, unsigned alignment,
                            bool writable) -> std::optional<a830::detail::MockAddress> {
        const auto flags = writable ? NativeAdrenoAccessFlagWrite : NativeAdrenoAccessFlagRead;
        const auto* access = live_mapping(chunk, address, length, alignment, flags);
        if (!access)
            return std::nullopt;
        return a830::detail::MockAddress{access->allocation->handle, address - access->allocation->address};
    };
    for (const auto& draw : chunk.descriptor_trace) {
        if (draw.emitted_heap != draw.heap.iova) {
            char values[96];
            std::snprintf(values, sizeof(values), "emitted=0x%llx encoded=0x%llx",
                          (unsigned long long)draw.emitted_heap, (unsigned long long)draw.heap.iova);
            descriptor_error(draw, std::string("PM4 bindless base differs from the encoded heap: ") + values);
        }
        if (!draw.heap.bytes) {
            if (!draw.kinds.empty() || draw.emitted_heap)
                descriptor_error(draw, "bindless resources have no descriptor heap");
        } else {
            if (draw.kinds.size() * sizeof(tex::TextureDescriptor) != draw.heap.bytes)
                descriptor_error(draw, "reflected heap layout has the wrong byte size");
            const auto* owner = live_mapping(chunk, draw.heap.iova, draw.heap.bytes, 64);
            if (!owner || !owner->allocation->cpu)
                descriptor_error(draw, "bindless heap is outside the live mappings");
            a830::detail::MockLayout layout;
            layout.key.stage = std::string_view(draw.stage) == "fs" ? a830::detail::MockStage::fragment :
                                                                      a830::detail::MockStage::vertex;
            layout.key.set = layout.key.stage == a830::detail::MockStage::fragment ? 1 : 0;
            layout.sentinel = false;
            layout.kinds = draw.kinds;
            const auto offset = draw.heap.iova - owner->allocation->address;
            const auto words = std::span(reinterpret_cast<const uint32_t*>(owner->allocation->cpu + offset),
                                         draw.heap.bytes / sizeof(uint32_t));
            a830::detail::MockLayoutResult result;
            if (!a830::detail::check_mock_layout(layout, draw.heap.iova, 0, words, locate, result))
                descriptor_error(draw, "descriptor word or texture base is outside the live mappings");
        }
        if (draw.data.bytes && !live_mapping(chunk, draw.data.iova, draw.data.bytes, 16))
            descriptor_error(draw, "root-data upload is outside the live mappings");
        if (draw.emitted_input_attachments != draw.input_attachments.iova)
            descriptor_error(draw, "PM4 input-attachment base differs from the encoded heap");
        if (draw.input_attachments.bytes) {
            const auto count = draw.input_attachments.bytes / sizeof(tex::TextureDescriptor);
            if (!count || count * sizeof(tex::TextureDescriptor) != draw.input_attachments.bytes ||
                !live_mapping(chunk, draw.input_attachments.iova, draw.input_attachments.bytes, 64))
                descriptor_error(draw, "input-attachment heap is outside the live mappings");
            if (!draw.input_attachments_gmem) {
                std::vector<uint8_t> kinds(count, 1);
                DescriptorTrace input = draw;
                input.heap = draw.input_attachments;
                input.kinds = std::move(kinds);
                // Validate the input descriptors with the same sampled-image layout.
                const auto* owner = live_mapping(chunk, input.heap.iova, input.heap.bytes, 64);
                a830::detail::MockLayout layout;
                layout.key.stage = a830::detail::MockStage::fragment;
                layout.key.set = 1;
                layout.sentinel = false;
                layout.kinds = input.kinds;
                const auto offset = input.heap.iova - owner->allocation->address;
                const auto words = std::span(reinterpret_cast<const uint32_t*>(owner->allocation->cpu + offset),
                                             input.heap.bytes / sizeof(uint32_t));
                a830::detail::MockLayoutResult result;
                if (!a830::detail::check_mock_layout(layout, input.heap.iova, 0, words, locate, result))
                    descriptor_error(draw, "input-attachment texture base is outside the live mappings");
            }
        }
        if (!draw.root.bytes)
            continue;
        const auto* owner = live_mapping(chunk, draw.root.iova, draw.root.bytes, 32,
                                         NativeAdrenoAccessFlagRead | NativeAdrenoAccessFlagWrite);
        if (!owner || draw.root.bytes < sizeof(a830::detail::RootTable))
            descriptor_error(draw, "root table is outside the live mappings");
        const auto* table = reinterpret_cast<const a830::detail::RootTable*>(
            owner->allocation->cpu + draw.root.iova - owner->allocation->address);
        for (unsigned slot = 0; slot < buffer_slots; ++slot) {
            if (!(draw.buffer_mask & (1u << slot)))
                continue;
            const auto& entry = table->entries[a830::detail::RootTable::first_resident - buffer_slots + slot];
            const auto flags = draw.written_buffers & (1u << slot) ? NativeAdrenoAccessFlagWrite :
                                                                     NativeAdrenoAccessFlagRead;
            if (!entry[0] || !entry[2] || !live_mapping(chunk, entry[0], entry[2], 1, flags))
                descriptor_error(draw, "root-table buffer " + std::to_string(slot) +
                                       " is outside the live mappings");
        }
    }
}

namespace {

void trace_descriptors(RuntimeTrace& trace, const Chunk& chunk, size_t index, uint64_t sequence)
{
    const std::string pass = " pass=" + std::to_string(chunk.trace_pass) + " chunk=" + std::to_string(index);
    char line[288];
    std::snprintf(line, sizeof(line), "descriptor-submit%s seq=%llu primary=0x%llx draw_ib=0x%llx",
                  pass.c_str(), (unsigned long long)sequence,
                  (unsigned long long)chunk.wire.base.buffers[0].iova,
                  (unsigned long long)chunk.trace_draw_ib);
    trace.emit(line);
    for (const auto& access : chunk.accesses) {
        const auto& bo = *access.allocation;
        const auto base = bo.address - (bo.host ? bo.host->head : 0);
        std::snprintf(line, sizeof(line),
                      "descriptor-map%s handle=%llu iova=0x%llx mapped=%llu usable=0x%llx bytes=%llu "
                      "imported=%u tag=%llu access=0x%x", pass.c_str(), (unsigned long long)bo.handle,
                      (unsigned long long)base, (unsigned long long)bo.mapped, (unsigned long long)bo.address,
                      (unsigned long long)bo.length, unsigned(bo.imported), (unsigned long long)bo.tag, access.flags);
        trace.emit(line);
    }
    for (const auto& draw : chunk.descriptor_trace) {
        const std::string prefix = "descriptor-read" + pass + " draw=" + std::to_string(draw.draw) +
                                   " stage=" + draw.stage;
        const auto dump = [&](const char* kind, gfx::GpuRange view, bool words) {
            if (!view.bytes)
                return;
            const auto owner = std::ranges::find_if(chunk.accesses, [&](const Access& access) {
                const auto& bo = *access.allocation;
                return view.iova >= bo.address && view.bytes <= bo.length &&
                       view.iova - bo.address <= bo.length - view.bytes;
            });
            const auto* bo = owner == chunk.accesses.end() ? nullptr : owner->allocation.get();
            const auto mapping = bo ? std::to_string(bo->handle) : "none";
            std::snprintf(line, sizeof(line), "%s %s iova=0x%llx bytes=%llu owner=%s", prefix.c_str(), kind,
                          (unsigned long long)view.iova, (unsigned long long)view.bytes, mapping.c_str());
            trace.emit(line);
            if (!bo || !words)
                return;
            const auto bytes = std::span<const std::byte>(bo->cpu + (view.iova - bo->address), view.bytes);
            for (size_t at = 0; at < bytes.size(); at += 64) {
                std::string row = prefix + " " + kind + " slot=" + std::to_string(at / 64);
                RuntimeTrace::append_hex(row, bytes.subspan(at, std::min<size_t>(64, bytes.size() - at)), 64);
                trace.emit(row);
            }
        };
        dump("heap", draw.heap, true);
        dump("input", draw.input_attachments, true);
        dump("data", draw.data, false);
        dump("root", draw.root, false);
    }
}

void flush_imports(const Chunk& chunk, bool after)
{
    for (const auto& access : chunk.accesses) {
        const auto& bo = *access.allocation;
        if (bo.imported && (!after || (access.flags & NativeAdrenoAccessFlagWrite)))
            bo.host->sync(after);
    }
}

bool staged_logical_overlap(const Allocation& older, const Allocation& newer)
{
    if (!older.host || !newer.host || (!older.host->staging && !newer.host->staging))
        return false;
    const auto a = reinterpret_cast<uintptr_t>(older.host->logical);
    const auto b = reinterpret_cast<uintptr_t>(newer.host->logical);
    return a <= b ? b - a < older.host->bytes : a - b < newer.host->bytes;
}

bool staging_conflict(const Chunk& older, const Chunk& newer, bool shared_job)
{
    if (!older.staging_imports && !newer.staging_imports)
        return false;
    for (const auto& a : older.accesses) {
        if (!a.allocation->host)
            continue;
        for (const auto& b : newer.accesses) {
            // Different mappings of overlapping logical pages need the
            // older GPU writes copied back before the next upload or read.
            // Even a GPU read of the same staging mapping must finish before
            // another CPU upload overwrites it. One job uploads before all
            // its passes, so that last hazard only spans separate jobs.
            if (!staged_logical_overlap(*a.allocation, *b.allocation))
                continue;
            if (a.allocation == b.allocation ? !shared_job : bool(a.flags & NativeAdrenoAccessFlagWrite))
                return true;
        }
    }
    return false;
}

std::atomic<uint64_t> gmem_transfer_events_skipped{0};
std::atomic<uint64_t> vsc_fallbacks{0}, vsc_pitch_growths{0};
std::atomic<uint64_t> empty_sysmem_passes_elided{0};
std::atomic<uint64_t> sysmem_batch_sync_pairs_folded{0};
std::atomic<uint64_t> blit_transient_bo_reuses{0};
enum : unsigned { SkipHeadSync = 1, SkipTailSync = 2, BatchVariants = 4 };

void write_access(NativeAdrenoAbiSubmitManifest& wire, size_t index, const NativeAdrenoAbiSubmitAccess& access)
{
    if (wire.manifest_flags & NativeAdrenoManifestFlagHasCpuTags) {
        wire.accesses[index] = access;
        return;
    }
    const NativeAdrenoAbiSubmitAccessLegacy entry{access.handle, access.offset_pages, access.pages_and_flags};
    std::memcpy(reinterpret_cast<std::byte*>(wire.accesses) + index * sizeof(entry), &entry, sizeof(entry));
}

// Only a primary's position matters to execution. Each following entry is
// a two-word NOP anchor. One identical anchor holds that mapping for the
// whole fence. Leave the destination's live prefix alone on overflow.
bool append_batch_buffers(NativeAdrenoAbiSubmit& merged, const NativeAdrenoAbiSubmit& chunk)
{
    auto count = merged.buffer_count;
    for (uint32_t i = 0; i < chunk.buffer_count; ++i) {
        const auto& entry = chunk.buffers[i];
        if (i && std::ranges::any_of(std::span(merged.buffers, count), [&](const auto& known) {
                return known.handle == entry.handle && known.iova == entry.iova && known.bytes == entry.bytes;
            }))
            continue;
        if (count == NativeAdrenoAbiMaxBuffers)
            return false;
        merged.buffers[count++] = entry;
    }
    merged.buffer_count = count;
    return true;
}

// Access declarations track surface fences. The kernel's execution list and
// Commands still retain the real BO references. Fit all distinct writes
// first, add read hints with the remaining space, and use the same incomplete
// manifest fallback as a single chunk when a write cannot be represented.
bool pack_batch_manifest(NativeAdrenoAbiSubmitManifest& wire, std::span<const PendingSubmission> entries)
{
    std::array<uint64_t, NativeAdrenoAbiMaxManifestLegacyAccesses> handles{};
    const auto capacity = wire.manifest_flags & NativeAdrenoManifestFlagHasCpuTags ?
        NativeAdrenoAbiMaxManifestAccesses : NativeAdrenoAbiMaxManifestLegacyAccesses;
    bool complete = true;
    for (bool writes : {true, false}) {
        for (const auto& entry : entries) {
            const auto& chunk = entry.commands->chunks[entry.chunk];
            for (const auto& access : chunk.accesses) {
                const auto& bo = *access.allocation;
                // The primary's timestamp tail and the private blit tag
                // belong to the command. Neither BO can back a surface.
                const bool surface_write = (access.flags & NativeAdrenoAccessFlagWrite) &&
                    bo.handle != chunk.wire.base.buffers[0].handle &&
                    access.allocation != entry.commands->blit_writeback;
                if (surface_write != writes)
                    continue;
                const auto end = handles.begin() + wire.access_count;
                if (std::find(handles.begin(), end, bo.handle) != end)
                    continue;
                if (wire.access_count == capacity) {
                    if (writes)
                        complete = false;
                    continue;
                }
                handles[wire.access_count] = bo.handle;
                // A writer may be read in another pass sharing this fence.
                write_access(wire, wire.access_count++, {bo.handle, 0,
                    uint32_t(bo.mapped / page) | NativeAdrenoAccessFlagRead |
                    (surface_write ? uint32_t(NativeAdrenoAccessFlagWrite) : 0), bo.tag});
            }
        }
        if (wire.access_count == capacity)
            break;
    }
    if (complete)
        wire.manifest_flags |= NativeAdrenoManifestFlagComplete;
    return complete;
}

// Kernel jobs in flight: consecutive pending entries of one batched job share
// its fence.
size_t inflight_jobs(const std::deque<PendingSubmission>& pending)
{
    size_t jobs = 0;
    for (size_t i = 0; i < pending.size(); ++i)
        jobs += !i || pending[i].fence != pending[i - 1].fence;
    return jobs;
}

size_t oldest_job_entries(const std::deque<PendingSubmission>& pending)
{
    size_t count = pending.empty() ? 0 : 1;
    while (count < pending.size() && pending[count].fence == pending.front().fence)
        ++count;
    return count;
}

} // namespace

bool allocations_alias(const Allocation* left, const Allocation* right)
{
    if (left == right)
        return true;
    if (!left || !right || !left->host || !right->host)
        return false;
    const auto left_end = left->host->base + left->host->mapped;
    return left->host->base < right->host->base + right->host->mapped && right->host->base < left_end;
}

bool has_submit_anchor(const Allocation& allocation) noexcept
{
    return !allocation.imported && allocation.mapped - allocation.length >= anchor_bytes;
}

size_t submit_buffer_count(std::span<const Access> accesses) noexcept
{
    // The primary IB always has a slot. Only BOs with an executable anchor
    // occupy the other slots. The command retains the full access list.
    return 1 + std::ranges::count_if(accesses, [](const Access& access) {
        return has_submit_anchor(*access.allocation);
    });
}

uint64_t skipped_gmem_transfer_events() noexcept
{
    return gmem_transfer_events_skipped.load(std::memory_order_relaxed);
}

uint64_t vsc_fallback_count() noexcept
{
    return vsc_fallbacks.load(std::memory_order_relaxed);
}

uint64_t vsc_pitch_growth_count() noexcept
{
    return vsc_pitch_growths.load(std::memory_order_relaxed);
}

uint64_t elided_sysmem_passes() noexcept
{
    return empty_sysmem_passes_elided.load(std::memory_order_relaxed);
}

uint64_t folded_sysmem_sync_pairs() noexcept
{
    return sysmem_batch_sync_pairs_folded.load(std::memory_order_relaxed);
}

uint64_t reused_blit_transient_bos() noexcept
{
    return blit_transient_bo_reuses.load(std::memory_order_relaxed);
}

Memory::Memory(std::shared_ptr<a830::detail::Transport> io, IovaWindow aperture)
    : transport(std::move(io))
{
    if (!transport)
        throw std::invalid_argument("missing PianoA830 render transport");
    check(transport->query(NativeAdrenoMethodQuery, params), "PianoA830 Query");
    check(transport->query(NativeAdrenoMethodGetDeviceInfo, gpu), "PianoA830 GetDeviceInfo");
    const IovaWindow advertised{gpu.va_start, gpu.va_size};
    const auto limit = UINT64_C(1) << std::min(params.input_bits, 48u);
    if (!aperture.bytes)
        aperture = advertised;
    if (params.abi_version < NativeAdrenoAbiVersion || !(gpu.flags & NativeAdrenoDeviceClientIova) ||
        !valid_window(advertised) || advertised.base >= limit || advertised.bytes > limit - advertised.base ||
        !valid_window(aperture) || aperture.base < advertised.base ||
        aperture.base - advertised.base >= advertised.bytes ||
        aperture.bytes > advertised.bytes - (aperture.base - advertised.base))
        throw std::invalid_argument("invalid PianoA830 render ABI or IOVA aperture");
    max_bo_bytes = std::min(params.max_bo_bytes, aperture.bytes) & ~(page - 1);
    free_ranges.emplace(aperture.base, aperture.bytes);
    os_unfair_lock_lock(&imports.lock);
    imports.window = advertised.bytes;
    imports.aperture = aperture.bytes;
    os_unfair_lock_unlock(&imports.lock);
}

uint64_t Memory::reserve(uint64_t length, IovaPlacement placement)
{
    std::lock_guard lock(mutex);
    if (placement == IovaPlacement::High) {
        // Keep long-lived code above short-lived rendering and imported
        // images, so recycling a surface can coalesce its lower IOVA range.
        for (auto reverse = free_ranges.rbegin(); reverse != free_ranges.rend(); ++reverse) {
            if (reverse->second < length)
                continue;
            auto entry = std::prev(reverse.base());
            entry->second -= length;
            const auto address = entry->first + entry->second;
            if (!entry->second)
                free_ranges.erase(entry);
            return address;
        }
    } else {
        for (auto i = free_ranges.begin(); i != free_ranges.end(); ++i) {
            const auto start = i->first, end = start + i->second;
            auto address = start;
            // The IB length/base registers only cover one 4 GiB address segment.
            if (placement == IovaPlacement::SingleIb && (address >> 32) != ((address + length - 1) >> 32))
                address = ((address >> 32) + 1) << 32;
            if (address > end || length > end - address)
                continue;
            if (address + length < end)
                free_ranges.emplace(address + length, end - address - length);
            if (address != start)
                i->second = address - start;
            else
                free_ranges.erase(i);
            return address;
        }
    }
    throw std::runtime_error("PianoA830 render aperture exhausted");
}

void Memory::release(uint64_t address, uint64_t length)
{
    std::lock_guard lock(mutex);
    auto next = free_ranges.lower_bound(address);
    if (next != free_ranges.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == address) {
            previous->second += length;
            if (next != free_ranges.end() && address + length == next->first) {
                previous->second += next->second;
                free_ranges.erase(next);
            }
            return;
        }
    }
    const bool merge = next != free_ranges.end() && address + length == next->first;
    free_ranges.emplace_hint(next, address, length + (merge ? next->second : 0));
    if (merge)
        free_ranges.erase(next);
}

bool Memory::free_bo(const BoRelease& bo)
{
    try {
        if (transport->send(NativeAdrenoMethodBoFree, NativeAdrenoAbiBoFree{bo.handle}) != kIOReturnSuccess)
            return false;
    } catch (...) {
        return false;
    }
    if (bo.imported)
        release_import(bo.bytes);
    try {
        release(bo.address, bo.bytes);
    } catch (...) {
        // The handle is gone even if we cannot return its range to the allocator.
    }
    return true;
}

void Memory::defer_frees(std::list<BoRelease>& frees)
{
    std::lock_guard lock(mutex);
    deferred_frees.splice(deferred_frees.end(), frees);
}

void Memory::retry_frees()
{
    std::list<BoRelease> frees;
    {
        std::lock_guard lock(mutex);
        frees.splice(frees.end(), deferred_frees);
    }
    frees.remove_if([this](const BoRelease& bo) { return free_bo(bo); });
    if (!frees.empty())
        defer_frees(frees);
}

Allocation::~Allocation()
{
    try {
        auto& io = *memory->transport;
        if (token) {
            if (cpu)
                io.unmap_cpu(token, reinterpret_cast<uintptr_t>(cpu));
            io.send(NativeAdrenoMethodBoCpuUnmap, NativeAdrenoAbiBoCpuUnmap{handle, token, 0});
        }
        if (!handle && address)
            memory->release(address - (host ? host->head : 0), mapped);
    } catch (...) {
        // A failed cleanup must not make a possibly live mapping reusable.
    }
    if (handle) {
        auto& bo = deferred_free.front();
        bo = {handle, address - (host ? host->head : 0), mapped, imported};
        if (!memory->free_bo(bo))
            memory->defer_frees(deferred_free);
    }
}

ResidencySnapshot residency_snapshot(Device& device, bool imported)
{
    ResidencySnapshot snapshot;
    // A diagnostic never blocks on the submit queue and never nests it with the
    // memory lock: try queue (a private allocation can fail inside execute(),
    // which holds it), read the pending owners, release, then take memory.
    // pending_read=0 in the line means the queue was busy at that instant.
    (void)imported;
    std::unique_lock pending_lock(device.queue, std::try_to_lock);
    snapshot.pending_read = pending_lock.owns_lock();
    if (snapshot.pending_read && device.outstanding_locked()) {
        snapshot.pending_count = device.outstanding_locked();
        std::set<const Allocation*> allocations;
        std::vector<const PendingSubmission*> entries;
        for (const auto& entry : device.pending)
            entries.push_back(&entry);
        for (const auto& entry : device.batch)
            entries.push_back(&entry);
        for (const auto* entry_ptr : entries) {
            const auto& entry = *entry_ptr;
            if (!entry.commands)
                continue;
            const auto& commands = *entry.commands;
            for (const auto& access : commands.transfer_accesses)
                allocations.insert(access.allocation.get());
            for (const auto& chunk : commands.chunks) {
                if (chunk.overflow)
                    allocations.insert(chunk.overflow.get());
                for (const auto& access : chunk.accesses)
                    allocations.insert(access.allocation.get());
            }
        }
        for (const auto* allocation : allocations)
            snapshot.pending_bytes += allocation->mapped;
    }
    if (pending_lock.owns_lock())
        pending_lock.unlock();
    std::lock_guard memory_lock(device.memory->mutex);
    uint64_t free_bytes = 0;
    for (const auto& [address, bytes] : device.memory->free_ranges) {
        free_bytes += bytes;
        snapshot.largest_free = std::max(snapshot.largest_free, bytes);
    }
    snapshot.deferred_count = device.memory->deferred_frees.size();
    for (const auto& bo : device.memory->deferred_frees)
        snapshot.deferred_bytes += bo.bytes;
    os_unfair_lock_lock(&imports.lock);
    const uint64_t aperture = imports.aperture;
    const uint64_t imported_bytes = imports.bytes;
    os_unfair_lock_unlock(&imports.lock);
    snapshot.private_bytes = aperture >= free_bytes + imported_bytes ? aperture - free_bytes - imported_bytes : 0;
    return snapshot;
}

std::shared_ptr<Allocation> Device::allocate(uint64_t count, std::span<std::byte> pages,
                                             std::shared_ptr<const void> owner,
                                             bool read_only, uint64_t tag, IovaPlacement placement, bool linear_image)
{
    const bool imported = !pages.empty();
    const uint64_t maximum = memory->max_bo_bytes;
    if (!count || count > maximum)
        throw std::invalid_argument("invalid render buffer size");
    const bool coherent = memory->gpu.flags & NativeAdrenoDeviceCachedCoherent;
    std::shared_ptr<a830::detail::HostImport> host;
    if (imported) {
        if (!(memory->params.flags & NativeAdrenoParamsHostImport) || !owner || count != pages.size())
            throw std::invalid_argument("invalid render import or missing owner");
        host = std::make_shared<a830::detail::HostImport>(pages.data(), count, maximum, coherent, linear_image);
    }
    const uint64_t rounded = host ? host->mapped : (count + page - 1) & ~(page - 1);
    if (rounded > maximum)
        throw std::invalid_argument("render allocation exceeds the page-aligned BO limit");
    const auto anchored_size = (count + anchor_bytes + page - 1) & ~(page - 1);
    const bool anchored = !imported && anchored_size <= maximum;
    const uint64_t mapped = anchored ? anchored_size : rounded;

    auto bo = std::make_shared<Allocation>();
    bo->memory = memory;
    bo->deferred_free.emplace_back();
    bo->owner = std::move(owner);
    bo->mapped = mapped;
    bo->length = count;
    bo->imported = imported;
    bo->read_only = read_only;
    bo->tag = tag;
    uint64_t base = 0;
    bool reserved = false;
    try {
        base = memory->reserve(mapped, placement);
        reserved = true;
    } catch (...) {
        if (purge_transient_pool() > 0) {
            try {
                base = memory->reserve(mapped, placement);
                reserved = true;
            } catch (...) {
            }
        }
        if (!reserved) {
            report_aperture_refusal([&] { return residency_snapshot(*this, imported); });
            throw;
        }
    }
    bo->host = host;
    bo->address = base + (host ? host->head : 0);
    auto& io = *memory->transport;
    NativeAdrenoAbiBoAllocReply result{};
    const auto request = [&] {
        return imported ? io.request(NativeAdrenoMethodBoImport, NativeAdrenoAbiBoImport{host->base, mapped}, result) :
                          io.request(NativeAdrenoMethodBoAlloc, NativeAdrenoAbiBoAlloc{mapped, 12, 0}, result);
    };
    auto status = request();
    if (!result.handle && (status == kIOReturnNoResources || status == kIOReturnNoMemory) &&
        purge_transient_pool() != 0) {
        result = {};
        status = request();
    }
    check(status, imported ? "PianoA830 render BoImport" : "PianoA830 render BoAlloc");
    if (!result.handle)
        throw std::runtime_error("PianoA830 returned an empty render BO handle");
    bo->handle = result.handle;
    if (imported)
        count_import(mapped, memory->gpu.va_size, [&] { return residency_snapshot(*this, true); });
    NativeAdrenoAbiBoMapReply map{};
    check(io.request(NativeAdrenoMethodBoMap,
                     NativeAdrenoAbiBoMap{bo->handle, base, read_only ? 1u : 3u,
                                          coherent ? 1u : 0u, coherent ? 3u : 2u, 0},
                     map), "PianoA830 render BoMap");
    if (map.iova != base)
        throw std::runtime_error("PianoA830 changed a render BO IOVA");
    if (imported) {
        bo->cpu = pages.data();
    } else {
        NativeAdrenoAbiBoCpuMapReply cpu{};
        check(io.request(NativeAdrenoMethodBoCpuMap, NativeAdrenoAbiBoCpuMap{bo->handle}, cpu),
              "PianoA830 render BoCpuMap");
        bo->token = cpu.token;
        if (!cpu.token || cpu.bytes < mapped)
            throw std::runtime_error("invalid PianoA830 render CPU map");
        uintptr_t address = 0;
        size_t bytes = size_t(cpu.bytes);
        check(io.map_cpu(cpu.token, coherent, address, bytes), "map PianoA830 render BO");
        bo->cpu = reinterpret_cast<std::byte*>(address);
        if (!bo->cpu || bytes < mapped)
            throw std::runtime_error("short PianoA830 render CPU mapping");
        if (anchored) {
            const std::array anchor{a830::detail::anchor_header(), 0u};
            std::memcpy(bo->cpu + mapped - anchor_bytes, anchor.data(), sizeof(anchor));
        }
    }
    return bo;
}

std::shared_ptr<Allocation> Device::take_transient(uint64_t count, bool single_ib, bool blit)
{
    const uint64_t maximum = memory->max_bo_bytes;
    if (!count || count > maximum)
        throw std::invalid_argument("invalid render buffer size");
    const uint64_t rounded = (count + page - 1) & ~(page - 1);
    if (rounded > maximum)
        throw std::invalid_argument("render allocation exceeds the page-aligned BO limit");
    const auto anchored_size = (count + anchor_bytes + page - 1) & ~(page - 1);
    const bool anchored = anchored_size <= maximum;
    const uint64_t needed_mapped = anchored ? anchored_size : rounded;
    const uint64_t max_mapped = std::max<uint64_t>(needed_mapped * 2, needed_mapped + (64u << 10));

    std::shared_ptr<Allocation> bo;
    {
        std::lock_guard lock(transient_pool_mutex);
        size_t best = transient_pool.size();
        for (size_t i = 0; i < transient_pool.size(); ++i) {
            const auto& candidate = transient_pool[i];
            if (!candidate || candidate->imported || candidate->read_only || candidate->tag || !candidate->cpu)
                continue;
            if (candidate->mapped < needed_mapped || candidate->mapped > max_mapped)
                continue;
            if (single_ib && (candidate->address >> 32) != ((candidate->address + candidate->mapped - 1) >> 32))
                continue;
            if (best == transient_pool.size() || candidate->mapped < transient_pool[best]->mapped)
                best = i;
            if (candidate->mapped == needed_mapped)
                break;
        }
        if (best < transient_pool.size()) {
            bo = std::move(transient_pool[best]);
            transient_pool_bytes -= bo->mapped;
            transient_pool[best] = std::move(transient_pool.back());
            transient_pool.pop_back();
        }
    }
    if (bo) {
        if (blit)
            blit_transient_bo_reuses.fetch_add(1, std::memory_order_relaxed);
        bo->length = count;
        if (anchored) {
            const std::array anchor{a830::detail::anchor_header(), 0u};
            std::memcpy(bo->cpu + bo->mapped - anchor_bytes, anchor.data(), sizeof(anchor));
        }
    } else {
        bo = allocate(count, {}, {}, false, 0, single_ib ? IovaPlacement::SingleIb : IovaPlacement::Low);
    }
    return bo;
}

std::shared_ptr<Allocation> Device::allocate_transient(Chunk& chunk, uint64_t count, bool single_ib)
{
    const bool blit = chunk.submit_meta && chunk.submit_meta->blit_kind;
    auto bo = take_transient(count, single_ib, blit);
    chunk.transient_bytes += bo->mapped;
    if (bo->mapped <= max_transient_pool_bo_bytes)
        chunk.pooled_bos.push_back(bo);
    return bo;
}

void Device::recycle_transient(std::shared_ptr<Allocation> bo)
{
    if (!bo || bo->imported || bo->read_only || bo->tag || !bo->handle || !bo->cpu ||
        bo->mapped > max_transient_pool_bo_bytes)
        return;
    std::shared_ptr<Allocation> dropped;
    {
        std::lock_guard lock(transient_pool_mutex);
        if (!transient_pool_closed && transient_pool.size() < max_transient_pool_bos &&
            transient_pool_bytes + bo->mapped <= max_transient_pool_bytes) {
            transient_pool_bytes += bo->mapped;
            transient_pool.push_back(std::move(bo));
            return;
        }
        dropped = std::move(bo);
    }
}

size_t Device::purge_transient_pool(bool close)
{
    std::vector<std::shared_ptr<Allocation>> victims;
    {
        std::lock_guard lock(transient_pool_mutex);
        if (close)
            transient_pool_closed = true;
        victims.swap(transient_pool);
        transient_pool_bytes = 0;
    }
    return victims.size();
}

Commands::~Commands()
{
    const auto dev = device.lock();
    if (!dev)
        return;
    for (auto& chunk : chunks) {
        if (chunk.pooled_bos.empty() && !blit_writeback)
            continue;
        if (blit_writeback && !chunk.retired_ok)
            continue;
        if (chunk.submitted && !chunk.retired_ok)
            continue;
        auto pooled = std::move(chunk.pooled_bos);
        chunk.overflow.reset();
        chunk.accesses.clear();
        for (auto& bo : pooled) {
            if (bo.use_count() == 1)
                dev->recycle_transient(std::move(bo));
        }
    }
    // Refused, unretired or discarded blits retain their access references
    // until destruction. The shared writeback needs every chunk to retire.
    if (blit_writeback && blit_writeback.use_count() == 1)
        dev->recycle_transient(std::move(blit_writeback));
}

uint32_t Device::manifest_capacity() const
{
    if (!(memory->params.flags & NativeAdrenoParamsSubmitManifest))
        return NativeAdrenoAbiMaxBuffers;
    return memory->params.flags & NativeAdrenoParamsSubmitManifestSeed ?
           NativeAdrenoAbiMaxManifestAccesses : NativeAdrenoAbiMaxManifestLegacyAccesses;
}

gfx::GpuRange range(const BufferView& view)
{
    const auto bytes = view.buffer.size();
    if (view.offset > bytes || view.length > bytes - view.offset ||
        (!view.buffer && (view.offset || view.length)))
        throw std::invalid_argument("render buffer view runs past its BO");
    return {view.buffer.gpu_address() + view.offset,
            view.length ? view.length : bytes - view.offset};
}

Access Commands::access(const BufferView& view, uint32_t flags) const
{
    const auto checked = range(view);
    if (!checked.bytes)
        throw std::invalid_argument("missing render BO range");
    auto bo = view.buffer.allocation_;
    const auto owner = device.lock();
    if (!owner || bo->memory != owner->memory)
        throw std::invalid_argument("render resource belongs to a different IOVA aperture");
    if (bo->read_only && (flags & NativeAdrenoAccessFlagWrite))
        throw std::invalid_argument("render writes a read-only BO");
    if (const auto& lease = view.buffer.lease_; lease && std::ranges::find(suballocations, lease) == suballocations.end())
        suballocations.push_back(lease);
    return {std::move(bo), flags};
}

void append_packet(std::vector<uint32_t>& words, uint32_t opcode,
                   std::initializer_list<uint32_t> data)
{
    uint32_t header;
    if (AdrenoPM4Type7(opcode, uint32_t(data.size()), &header) != AdrenoPM4Success)
        throw std::logic_error("invalid direct render opcode");
    words.push_back(header);
    words.insert(words.end(), data.begin(), data.end());
}

void append_registers(std::vector<uint32_t>& words, uint32_t reg, std::span<const uint32_t> data)
{
    uint32_t header;
    if (AdrenoPM4Type4(reg, uint32_t(data.size()), &header) != AdrenoPM4Success)
        throw std::logic_error("invalid direct render register range");
    words.push_back(header);
    words.insert(words.end(), data.begin(), data.end());
}

void Device::finish_chunk(Chunk& chunk, std::span<const uint32_t> words, bool pool_primary,
                          size_t thread_select_words)
{
    namespace timing = a830::detail::timing;
    constexpr size_t sample_bytes = 2 * sizeof(uint64_t);
    const size_t ib_bytes = words.size_bytes() + timing::endpoint_words * sizeof(uint32_t);
    const auto variants = chunk.batch_sync ? BatchVariants : 1u;
    const size_t sample_offset = (variants * ib_bytes + 63) & ~size_t(63);
    // Keep samples outside the executed IB in the same BO, under the same
    // lifetime and manifest entry. This also fits a full manifest.
    auto primary = pool_primary ?
        allocate_transient(chunk, sample_offset + sample_bytes, true) :
        allocate(sample_offset + sample_bytes, {}, {}, false, 0, IovaPlacement::SingleIb);
    std::vector<uint32_t> instrumented;
    if (!timing::instrument_endpoints({primary->address + sample_offset, sample_bytes},
                                      words, {}, 0xfffff, instrumented, {}, thread_select_words))
        throw std::logic_error("render GPU endpoint stream exceeds the indirect buffer capacity");
    std::memcpy(primary->cpu, instrumented.data(), instrumented.size() * sizeof(uint32_t));
    if (auto& sync = chunk.batch_sync) {
        // Keep per-edge variants in the same BO, sharing the original
        // timestamps and manifest entry. A pending or repeat submission
        // never sees its packet memory changed by the next batch.
        const auto* start = reinterpret_cast<const uint32_t*>(primary->cpu);
        sync->attachment_registers = {start + sync->attachment_begin + timing::start_sample_words,
                                      sync->attachment_end - sync->attachment_begin};
        const auto patch_nop = [](uint32_t* ib, size_t at, size_t count) {
            uint32_t header;
            if (AdrenoPM4Type7(CP_NOP, uint32_t(count - 1), &header) != AdrenoPM4Success)
                throw std::logic_error("render sync range does not fit a NOP packet");
            ib[at + timing::start_sample_words] = header;
        };
        for (unsigned variant = 1; variant < BatchVariants; ++variant) {
            auto* dst = reinterpret_cast<uint32_t*>(primary->cpu + variant * ib_bytes);
            std::memcpy(dst, start, ib_bytes);
            if (variant & SkipHeadSync)
                patch_nop(dst, sync->head_begin, sync->head_end - sync->head_begin);
            if (variant & SkipTailSync)
                patch_nop(dst, sync->tail_begin, words.size() - sync->tail_begin);
        }
    }
    chunk.timestamps = primary->cpu + sample_offset;
    chunk.accesses.push_back({primary, NativeAdrenoAccessFlagRead | NativeAdrenoAccessFlagWrite});
    chunk.staging_imports = std::ranges::any_of(chunk.accesses, [](const Access& access) {
        const auto& bo = *access.allocation;
        return bo.host && bo.host->staging;
    });
    auto& wire = chunk.wire;
    const auto& first = *primary;
    wire.base.buffers[wire.base.buffer_count++] = {first.handle, first.address, instrumented.size() * sizeof(uint32_t)};
    const bool has_manifest = memory->params.flags & NativeAdrenoParamsSubmitManifest;
    const bool tagged = has_manifest && (memory->params.flags & NativeAdrenoParamsSubmitManifestSeed);

    for (const auto& access : chunk.accesses) {
        const auto& bo = *access.allocation;
        if (bo.handle != first.handle && has_submit_anchor(bo)) {
            if (wire.base.buffer_count == NativeAdrenoAbiMaxBuffers)
                throw std::length_error("too many BOs in one render submission");
            wire.base.buffers[wire.base.buffer_count++] = {
                bo.handle, bo.address + bo.mapped - anchor_bytes, anchor_bytes};
        }
    }
    if (!has_manifest)
        return;
    // The kext reads the access list for one thing: the write set of the per-surface fence
    // (NativeAdrenoUserClient::submitManifest validates a read entry and drops it). Complete is
    // this driver's verdict that the list names every write (NativeAdrenoSurfaceFence.h). The
    // record is fixed at 40 tagged or 60 legacy entries, so a chunk with more accesses than
    // that is submitted, not refused: every write is named first and reads take the entries
    // that remain. The flag clears only when a write itself did not fit; the kext then applies
    // its ring-wide rule to that fence. A chunk whose accesses all fit keeps its natural order.
    const uint32_t capacity = manifest_capacity();
    const bool trim = chunk.accesses.size() > capacity;
    uint32_t writes = 0, named_writes = 0;
    for (const auto& access : chunk.accesses)
        writes += (access.flags & NativeAdrenoAccessFlagWrite) != 0;
    auto name = [&](bool writers_only) {
        for (const auto& access : chunk.accesses) {
            const bool writer = (access.flags & NativeAdrenoAccessFlagWrite) != 0;
            if (wire.access_count == capacity || (trim && writers_only != writer))
                continue;
            const auto& bo = *access.allocation;
            const auto index = wire.access_count++;
            named_writes += writer;
            const auto pages_and_flags = uint32_t(bo.mapped / page) | access.flags;
            if (tagged) {
                wire.accesses[index] = {bo.handle, 0, pages_and_flags, bo.tag};
            } else {
                const NativeAdrenoAbiSubmitAccessLegacy entry{bo.handle, 0, pages_and_flags};
                std::memcpy(reinterpret_cast<std::byte*>(wire.accesses) + index * sizeof(entry),
                            &entry, sizeof(entry));
            }
        }
    };
    if (trim)
        name(true);
    name(false);
    wire.manifest_flags = NativeAdrenoManifestFlagHasManifest |
                          (named_writes == writes ? NativeAdrenoManifestFlagComplete : 0u) |
                          (tagged ? NativeAdrenoManifestFlagHasCpuTags : 0u);
}

tiler::VscLayout Device::vsc_layout() const
{
    if (const auto layout = tiler::vsc_layout(vsc_draw_pitch.load(), vsc_prim_pitch.load()))
        return *layout;
    return *tiler::vsc_layout();
}

bool Device::grow_vsc(uint32_t used_draw_pitch, uint32_t used_prim_pitch, uint32_t draw_overflow,
                      uint32_t prim_overflow)
{
    const auto used = tiler::vsc_layout(used_draw_pitch ? used_draw_pitch : tiler::initial_draw_pitch,
                                        used_prim_pitch ? used_prim_pitch : tiler::initial_prim_pitch);
    const auto grown = used ? tiler::grow_vsc(*used, draw_overflow, prim_overflow) : std::nullopt;
    if (!grown)
        return false;
    const auto raise = [](std::atomic<uint32_t>& pitch, uint32_t want, uint32_t initial) {
        want = std::min(want, max_vsc_growth * (initial - tiler::vsc_pad) + tiler::vsc_pad);
        uint32_t current = pitch.load();
        while (current < want) {
            if (pitch.compare_exchange_weak(current, want))
                return true;
        }
        return false;
    };
    const bool draw_grew = raise(vsc_draw_pitch, grown->draw_pitch, tiler::initial_draw_pitch);
    const bool prim_grew = raise(vsc_prim_pitch, grown->prim_pitch, tiler::initial_prim_pitch);
    return draw_grew || prim_grew;
}

uint64_t Device::execute(const std::shared_ptr<Commands>& commands, bool pipelined, bool trace_submit)
{
    // Destroy retired submissions after releasing queue so Commands::~Commands()
    // recycles transient BOs and runs import owner callbacks unlocked.
    std::vector<PendingSubmission> retired;
    std::lock_guard guard(queue);
    if (lost)
        throw std::runtime_error("PianoA830 render queue is lost");
    if (!commands || commands->device.lock().get() != this)
        throw std::invalid_argument("render commands belong to a different engine");
    if (commands->empty_sysmem_pass) {
        empty_sysmem_passes_elided.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (std::exchange(commands->issued_once, true)) {
        // A replay of this exact object reuses its timestamp and scratch
        // storage. Retire its prior use before any CPU reset or GPU write.
        const auto same = [&](const PendingSubmission& entry) { return entry.commands == commands; };
        if (std::ranges::any_of(batch, same))
            flush_batch_locked(retired);
        size_t count = 0;
        for (size_t i = 0; i < pending.size(); ++i)
            if (same(pending[i]))
                count = i + 1;
        retire_through_job_locked(count, retired);
    }
    const bool can_pipeline = pipelined && !trace_submit && !recovery_pending &&
        commands->before.empty() && commands->after.empty() &&
        commands->transfer_accesses.empty() &&
        std::ranges::none_of(commands->chunks, [](const Chunk& chunk) { return bool(chunk.overflow); });
    if (can_pipeline && commands->chunks.empty())
        return 0;
    // A pipelined run of self-contained sysmem passes shares kernel jobs: one
    // job per pass cost a kernel prologue (cache flush, invalidate, wait for
    // idle), a fence interrupt and a WaitFence each, ~60 per WindowServer
    // frame over a glass panel. The passes keep their own IBs, in order.
    const bool batch_ok = can_pipeline &&
        std::ranges::all_of(commands->chunks, [](const Chunk& chunk) { return chunk.batchable; });
    if (batch_ok) {
        // The newest job this call submitted, 0 while its passes are queued.
        uint64_t last = 0;
        for (size_t index = 0; index < commands->chunks.size(); ++index) {
            auto& chunk = commands->chunks[index];
            // Reserve before changing the wire so each published IB has an owner.
            if (!batch.empty()) {
                if (batch.capacity() == batch.size())
                    batch.reserve(batch.size() * 2);
                const auto primary = batch_wire.base.buffer_count;
                const auto kind = chunk.wire.manifest_flags & ~NativeAdrenoManifestFlagComplete;
                if (batch_wire.manifest_flags != kind || batch_wire.base.queue != chunk.wire.base.queue) {
                    ++batch_stats.split_other;
                } else if (batch_wire.base.wait_fence || chunk.wire.base.wait_fence) {
                    ++batch_stats.split_fence;
                } else if (chunk.transient_bytes > inflight_transient_budget -
                           std::min(batch_transient_bytes, inflight_transient_budget)) {
                    ++batch_stats.split_memory;
                } else if ((batch_has_staging || chunk.staging_imports) &&
                           std::ranges::any_of(batch, [&](const PendingSubmission& entry) {
                               return staging_conflict(entry.commands->chunks[entry.chunk], chunk, true);
                           })) {
                    ++batch_stats.split_staging;
                } else if (append_batch_buffers(batch_wire.base, chunk.wire.base)) {
                    batch_stats.anchors_reused += chunk.wire.base.buffer_count -
                        (batch_wire.base.buffer_count - primary);
                    chunk.submitted = false;
                    chunk.retired_ok = false;
                    batch.push_back({commands, RenderResidencyScope::current_, index, 0, primary});
                    batch_transient_bytes += chunk.transient_bytes;
                    batch_has_staging |= chunk.staging_imports;
                    continue;
                } else {
                    ++batch_stats.split_buffers;
                }
                last = flush_batch_locked(retired);
            }
            if (batch.capacity() == 0)
                batch.reserve(16);
            batch_wire.base = chunk.wire.base;
            batch_wire.manifest_flags = chunk.wire.manifest_flags & ~NativeAdrenoManifestFlagComplete;
            chunk.submitted = false;
            chunk.retired_ok = false;
            batch.push_back({commands, RenderResidencyScope::current_, index, 0, 0});
            batch_transient_bytes = chunk.transient_bytes;
            batch_has_staging = chunk.staging_imports;
        }
        return last;
    }
    if (!batch.empty() && !commands->chunks.empty())
        ++batch_stats.split_isolated;
    flush_batch_locked(retired);
    if (!can_pipeline && !pending.empty()) {
        bool any_discarded = false;
        const auto waited = retire_prefix(pending.size(), retired, wait_ns, any_discarded);
        check(waited, "PianoA830 render WaitFence");
        if (any_discarded)
            check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
    }
    auto& io = *memory->transport;
    uint64_t fence = 0;
    for (const auto& copy : commands->before) copy();
    for (size_t index = 0; index < commands->chunks.size(); ++index) {
        ++batch_stats.unbatched_passes;
        auto& chunk = commands->chunks[index];
        const PendingSubmission entry{commands, RenderResidencyScope::current_, index, 0};
        if (can_pipeline) {
            retire_staging_locked(std::span(&entry, 1), retired);
            admit_job_locked(chunk.transient_bytes, retired);
        }
        auto wire = chunk.wire;
        const bool manifest = wire.manifest_flags != 0;
        if (manifest) {
            if (++sequence == 0)
                ++sequence;
            wire.manifest_seq = sequence;
        }
        if (chunk.overflow) {
            std::memset(chunk.overflow->cpu, 0, tiler::vsc_overflow_status_bytes);
            std::memset(chunk.overflow->cpu + tiler::vsc_overflow_status_bytes, 0xff,
                        tiler::vsc_overflow_bytes - tiler::vsc_overflow_status_bytes);
        }
        std::memset(chunk.timestamps, 0xff, 2 * sizeof(uint64_t));
        flush_imports(chunk, false);
        if (!chunk.descriptor_trace.empty() && trace && trace->descriptors()) {
            validate_descriptors(chunk);
            trace_descriptors(*trace, chunk, index, wire.manifest_seq);
        }
        const bool emit_submit = trace_submit && trace && trace->submits();
        struct SubmitLineGuard {
            RuntimeTrace* trace = nullptr;
            const Chunk* chunk = nullptr;
            size_t chunk_index = 0;
            uint64_t submit_id = 0;
            uint64_t seq = 0;
            uint64_t fence = 0;
            int64_t start_us = 0;
            uint64_t at_start_us = 0;
            bool ok = false;

            ~SubmitLineGuard()
            {
                if (!trace || !chunk)
                    return;
                const int64_t end_us = trace->wall_us();
                const uint64_t at_end_us = trace->uptime_us();
                const int64_t dur_us = end_us >= start_us ? end_us - start_us : 0;
                const char* mode = chunk->submit_meta ? chunk->submit_meta->mode : "blit";
                const uint32_t w = chunk->submit_meta ? chunk->submit_meta->width : 0;
                const uint32_t h = chunk->submit_meta ? chunk->submit_meta->height : 0;
                const uint32_t draws = chunk->submit_meta ? chunk->submit_meta->draw_count : 0;
                const uint32_t ablate = chunk->submit_meta ? chunk->submit_meta->ablate_mask : 0;
                const std::string_view pipes =
                    (chunk->submit_meta && !chunk->submit_meta->pipelines.empty())
                        ? std::string_view(chunk->submit_meta->pipelines)
                        : std::string_view("none");
                std::string line = "submit id=" + std::to_string(submit_id) +
                                   " seq=" + std::to_string(seq) +
                                   " fence=" + std::to_string(fence) +
                                   " start=" + RuntimeTrace::format_wall_time_us(start_us) +
                                   " end=" + RuntimeTrace::format_wall_time_us(end_us) +
                                   " dur_us=" + std::to_string(dur_us) +
                                   " pass=" + std::to_string(chunk->trace_pass) +
                                   " chunk=" + std::to_string(chunk_index) +
                                   " mode=" + mode +
                                   " size=" + std::to_string(w) + "x" + std::to_string(h) +
                                   " draws=" + std::to_string(draws) +
                                   " pipelines=" + std::string(pipes);
                if (ablate)
                    line += " ablate=" + RuntimeTrace::format_ablate_mask(ablate);
                if (chunk->submit_meta && chunk->submit_meta->blit_kind) {
                    const auto& bm = *chunk->submit_meta;
                    char hexbuf[64];
                    line += " path=";
                    line += bm.blit_origin ? bm.blit_origin : "blit";
                    line += ':';
                    line += bm.blit_kind;
                    line += " ops=" + std::to_string(bm.blit_ops);
                    line += " bytes=" + std::to_string(bm.blit_bytes);
                    std::snprintf(hexbuf, sizeof(hexbuf), " src=0x%llx dst=0x%llx",
                                  (unsigned long long)bm.blit_src,
                                  (unsigned long long)bm.blit_dst);
                    line += hexbuf;
                    if (bm.blit_src_pitch || bm.blit_dst_pitch) {
                        line += " pitch=" + std::to_string(bm.blit_src_pitch) + "/" +
                                std::to_string(bm.blit_dst_pitch);
                    }
                    line += " chunks=" + std::to_string(bm.blit_chunks);
                    line += " ib_dwords=" + std::to_string(bm.blit_ib_dwords);
                }
                // The access record as the kext receives it: entries named, then the
                // accesses the chunk has. Equal while every access fits; a lone draw
                // past the record names its writes and the reads that fit.
                if (chunk->wire.manifest_flags) {
                    line += " manifest=" + std::to_string(chunk->wire.access_count) + "/" +
                            std::to_string(chunk->accesses.size());
                    if (!(chunk->wire.manifest_flags & NativeAdrenoManifestFlagComplete))
                        line += " manifest_complete=0";
                }
                line += " submit_buffers=" + std::to_string(chunk->wire.base.buffer_count) +
                        " primary_dwords=" + std::to_string(chunk->wire.base.buffers[0].bytes / sizeof(uint32_t));
                line += " at_start_us=" + std::to_string(at_start_us) +
                        " at_end_us=" + std::to_string(at_end_us);
                // The IB's own begin/end samples (always-on counter): GPU time of the pass's
                // commands, without the kernel job prologue, fence interrupt and wakeup in dur_us.
                if (ok && chunk->timestamps) {
                    std::array<uint64_t, 2> ticks{};
                    std::memcpy(ticks.data(), chunk->timestamps, sizeof(ticks));
                    if (ticks[0] != UINT64_MAX && ticks[1] != UINT64_MAX) {
                        namespace timing = a830::detail::timing;
                        line += " gpu_us=" + std::to_string(timing::counter_delta(ticks[0], ticks[1]) * 1000000 /
                                                            timing::counter_frequency);
                    }
                }
                if (!ok)
                    line += " status=err";
                trace->emit(line);
            }
        } submit_guard;
        if (emit_submit) {
            submit_guard.trace = trace;
            submit_guard.chunk = &chunk;
            submit_guard.chunk_index = index;
            submit_guard.submit_id = trace->next_submit_id();
            submit_guard.seq = wire.manifest_seq;
            submit_guard.start_us = trace->wall_us();
            submit_guard.at_start_us = trace->uptime_us();
        }
        __asm__ volatile("dmb oshst" ::: "memory");
        chunk.submitted = true;
        chunk.retired_ok = false;
        NativeAdrenoAbiSubmitReply result{};
        IOReturn status = kIOReturnSuccess;
        bool pushed_pending = false;
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(wait_ns);
            do {
                chunk.submitted = true;
                status = manifest ? io.request(NativeAdrenoMethodSubmitManifest, wire, result) :
                                    io.request(NativeAdrenoMethodSubmit, wire.base, result);
                if (status != kIOReturnBusy)
                    break;
                ++batch_stats.kernel_busy;
                const auto busy_started = std::chrono::steady_clock::now();
                chunk.submitted = false;
                result = {};
                if (!pending.empty()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline)
                        break;
                    const uint64_t remaining = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        deadline - now).count());
                    bool any_discarded = false;
                    const auto waited = retire_prefix(oldest_job_entries(pending), retired, remaining, any_discarded);
                    batch_stats.kernel_busy_wait_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - busy_started).count());
                    check(waited, "PianoA830 render WaitFence");
                    if (any_discarded)
                        check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
                    continue;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                batch_stats.kernel_busy_wait_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - busy_started).count());
            } while (std::chrono::steady_clock::now() < deadline);
            // A non-busy error or short reply may still follow an accepted submit.
            if (status != kIOReturnBusy) {
                pending.push_back(entry);
                pending_transient_bytes += chunk.transient_bytes;
                pending_staging_chunks += chunk.staging_imports;
                pushed_pending = true;
            }
            check(status, "PianoA830 render Submit");
            if (!result.fence || result.fence > UINT32_MAX)
                throw std::runtime_error("PianoA830 returned an invalid render fence");
            pending.back().fence = fence = result.fence;
            record_inflight_locked();
            submit_guard.fence = fence;
        } catch (...) {
            // A throwing transport may have already written a reply.
            if (!pushed_pending && result.fence) {
                pending.push_back({commands, RenderResidencyScope::current_, index, result.fence});
                pending_transient_bytes += chunk.transient_bytes;
                pending_staging_chunks += chunk.staging_imports;
                pushed_pending = true;
            }
            // NotResponding without a fence means the loss gate refused the job.
            // Leave the connection available for a successful revive.
            if (pushed_pending && !result.fence && status == kIOReturnNotResponding) {
                pending.pop_back();
                pending_transient_bytes -= chunk.transient_bytes;
                pending_staging_chunks -= chunk.staging_imports;
                pushed_pending = false;
                chunk.submitted = false;
            }
            if (pushed_pending)
                lose();
            throw;
        }
        if (!can_pipeline) {
            bool any_discarded = false;
            const auto waited = retire_prefix(pending.size(), retired, wait_ns, any_discarded);
            check(waited, "PianoA830 render WaitFence");
            if (any_discarded)
                check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
            submit_guard.ok = true;
            if (chunk.overflow) {
                std::array<uint32_t, 2> overflow;
                std::memcpy(overflow.data(), chunk.overflow->cpu, sizeof(overflow));
                if (overflow[0] || overflow[1]) {
                    const bool grew = grow_vsc(chunk.vsc_draw_pitch, chunk.vsc_prim_pitch,
                        overflow[0] & ~tiler::vsc_overflow_flag, overflow[1] & ~tiler::vsc_overflow_flag);
                    vsc_fallbacks.fetch_add(1, std::memory_order_relaxed);
                    if (grew)
                        vsc_pitch_growths.fetch_add(1, std::memory_order_relaxed);
                    if (emit_submit)
                        trace->emit("gmem-vsc-fallback pass=" + std::to_string(chunk.trace_pass) +
                                    " chunk=" + std::to_string(index) +
                                    " draw=" + std::to_string(bool(overflow[0])) +
                                    " prim=" + std::to_string(bool(overflow[1])) +
                                    " grew=" + std::to_string(grew));
                } else if (const auto& visibility = chunk.transfer_visibility) {
                    std::array<uint32_t, tiler::num_vsc_pipes> bits;
                    std::memcpy(bits.data(), visibility->table, sizeof(bits));
                    uint32_t empty_tiles = 0;
                    for (size_t pipe = 0; pipe < bits.size(); ++pipe)
                        empty_tiles += std::popcount(visibility->masks[pipe] & ~bits[pipe]);
                    gmem_transfer_events_skipped.fetch_add(
                        empty_tiles * visibility->transfers_per_tile, std::memory_order_relaxed);
                }
            }
        }
    }
    // Publish temporary attachments only after all fences succeed.
    for (const auto& copy : commands->after) copy();
    for (const auto& access : commands->transfer_accesses)
        if (access.allocation->imported && (access.flags & NativeAdrenoAccessFlagWrite))
            access.allocation->host->sync(false);
    return fence;
}

// Frees a job slot of a full pipelined queue. Reaps any contiguous completed
// prefix (whole jobs) with one blocking tail WaitFence plus exact
// prefix-outcome polls when the GPU is ahead of CPU encoding; otherwise waits
// only on the oldest in-flight job so newer jobs stay queued on the GPU.
void Device::retire_for_slot_locked(std::vector<PendingSubmission>& retired)
{
    __asm__ volatile("dmb osh" ::: "memory");
    size_t ready = 0;
    while (ready < pending.size()) {
        const auto& entry = pending[ready];
        const auto& done = entry.commands->chunks[entry.chunk];
        std::array<uint64_t, 2> ticks{};
        std::memcpy(ticks.data(), done.timestamps, sizeof(ticks));
        if (ticks[0] == UINT64_MAX || ticks[1] == UINT64_MAX)
            break;
        ++ready;
    }
    // A job retires whole: stop at the last job boundary inside the prefix.
    while (ready && ready < pending.size() && pending[ready].fence == pending[ready - 1].fence)
        --ready;
    bool any_discarded = false;
    const auto waited = retire_prefix(ready ? ready : oldest_job_entries(pending), retired, wait_ns, any_discarded);
    check(waited, "PianoA830 render WaitFence");
    if (any_discarded)
        check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
}

void Device::admit_job_locked(uint64_t transient_bytes, std::vector<PendingSubmission>& retired)
{
    const auto free_for_older_jobs = inflight_transient_budget -
        std::min(transient_bytes, inflight_transient_budget);
    while (!pending.empty()) {
        const bool memory_pressure = pending_transient_bytes > free_for_older_jobs;
        if (!memory_pressure && inflight_jobs(pending) < max_inflight_jobs)
            break;
        const auto started = std::chrono::steady_clock::now();
        retire_for_slot_locked(retired);
        const auto elapsed = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count());
        if (memory_pressure) {
            ++batch_stats.memory_waits;
            batch_stats.memory_wait_us += elapsed;
        } else {
            ++batch_stats.slot_waits;
            batch_stats.slot_wait_us += elapsed;
        }
    }
}

void Device::record_inflight_locked()
{
    batch_stats.peak_inflight_jobs = std::max(batch_stats.peak_inflight_jobs, uint64_t(inflight_jobs(pending)));
    batch_stats.peak_inflight_transient_bytes = std::max(batch_stats.peak_inflight_transient_bytes,
                                                        pending_transient_bytes);
}

void Device::retire_through_job_locked(size_t count, std::vector<PendingSubmission>& retired)
{
    if (!count)
        return;
    while (count < pending.size() && pending[count].fence == pending[count - 1].fence)
        ++count;
    bool any_discarded = false;
    const auto status = retire_prefix(count, retired, wait_ns, any_discarded);
    check(status, "PianoA830 render WaitFence");
    if (any_discarded)
        check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
}

void Device::retire_staging_locked(std::span<const PendingSubmission> entries,
                                   std::vector<PendingSubmission>& retired)
{
    if (pending.empty() || (!pending_staging_chunks &&
        std::ranges::none_of(entries, [](const PendingSubmission& entry) {
            return entry.commands->chunks[entry.chunk].staging_imports;
        })))
        return;
    size_t count = 0;
    for (size_t i = 0; i < pending.size(); ++i) {
        const auto& older = pending[i].commands->chunks[pending[i].chunk];
        if (std::ranges::any_of(entries, [&](const PendingSubmission& entry) {
                return staging_conflict(older, entry.commands->chunks[entry.chunk], false);
            }))
            count = i + 1;
    }
    if (count) {
        ++batch_stats.staging_waits;
        retire_through_job_locked(count, retired);
    }
}

uint64_t Device::flush_batch_locked(std::vector<PendingSubmission>& retired)
{
    if (batch.empty())
        return 0;
    // The pressure wait may retire every pending entry, then fail before
    // submission. Reserve space to drop the unsent batch outside the lock.
    retired.reserve(retired.size() + pending.size() + batch.size());
    if (lost) {
        // Never submitted: nothing on the GPU references these chunks.
        for (auto& entry : batch)
            retired.push_back(std::move(entry));
        batch.clear();
        batch_wire = {};
        batch_transient_bytes = 0;
        batch_has_staging = false;
        throw std::runtime_error("PianoA830 render queue is lost");
    }
    auto entries = std::move(batch);
    batch.clear();
    auto wire = batch_wire;
    batch_wire = {};
    // On any failure before the kernel accepted the job, the chunks were never
    // submitted: hand them to the caller for destruction outside the lock.
    struct Unsubmitted {
        std::vector<PendingSubmission>* entries;
        std::vector<PendingSubmission>& retired;
        ~Unsubmitted()
        {
            if (!entries)
                return;
            for (auto& entry : *entries) {
                entry.commands->chunks[entry.chunk].submitted = false;
                retired.push_back(std::move(entry));
            }
        }
    } unsubmitted{&entries, retired};
    const size_t blits = std::ranges::count_if(entries, [](const PendingSubmission& entry) {
        return bool(entry.commands->blit_writeback);
    });
    const size_t pass_count = entries.size() - blits;
    const uint64_t transient_bytes = std::exchange(batch_transient_bytes, 0);
    const size_t staged = batch_has_staging ? std::ranges::count_if(entries, [](const PendingSubmission& entry) {
        return entry.commands->chunks[entry.chunk].staging_imports;
    }) : 0;
    batch_has_staging = false;
    retire_staging_locked(entries, retired);
    admit_job_locked(transient_bytes, retired);
    const bool incomplete = wire.manifest_flags && !pack_batch_manifest(wire, entries);
    if (wire.manifest_flags) {
        if (++sequence == 0)
            ++sequence;
        wire.manifest_seq = sequence;
    }
    unsigned folded_pairs = 0, previous_sync = 0;
    for (size_t index = 0; index < entries.size(); ++index) {
        auto& chunk = entries[index].commands->chunks[entries[index].chunk];
        bool skip_tail = false;
        if (chunk.batch_sync && index + 1 < entries.size()) {
            const auto& next = entries[index + 1].commands->chunks[entries[index + 1].chunk];
            // Both chunks use the same SYSMEM cache carve on this device.
            // The previous end_pass still cleans CCU and UCHE and waits.
            if (next.batch_sync && std::ranges::equal(chunk.batch_sync->attachment_registers,
                                                      next.batch_sync->attachment_registers)) {
                skip_tail = true;
                ++folded_pairs;
            }
        }
        auto& primary = wire.base.buffers[entries[index].primary_buffer];
        const unsigned variant = previous_sync | (skip_tail ? SkipTailSync : 0u);
        primary.iova += variant * primary.bytes;
        previous_sync = skip_tail ? SkipHeadSync : 0u;
        std::memset(chunk.timestamps, 0xff, 2 * sizeof(uint64_t));
        flush_imports(chunk, false);
        if (!chunk.descriptor_trace.empty() && trace && trace->descriptors()) {
            validate_descriptors(chunk);
            trace_descriptors(*trace, chunk, index, wire.manifest_seq);
        }
    }
    // A job the kernel accepted but pending could not take is kept here; the
    // room is made before the submit so keeping it cannot fail.
    stranded.reserve(stranded.size() + entries.size());
    __asm__ volatile("dmb oshst" ::: "memory");
    for (auto& entry : entries)
        entry.commands->chunks[entry.chunk].submitted = true;
    auto& io = *memory->transport;
    NativeAdrenoAbiSubmitReply result{};
    IOReturn status = kIOReturnSuccess;
    bool accepted = false, issued = false;
    // The kernel holds the job from here: ownership moves to pending in one
    // step. A deque insert at its end has no effect when it throws, so a failed
    // growth moves nothing; the entries are then kept (stranded, quarantined at
    // teardown) and the queue is lost. The old per-entry push_back left moved-
    // from entries behind that the catch accepted again as null Commands
    // (Step 79 review P1).
    const auto accept = [&](uint64_t fence) {
        accepted = true;
        unsubmitted.entries = nullptr;
        for (auto& entry : entries)
            entry.fence = fence;
        try {
            pending.insert(pending.end(), std::make_move_iterator(entries.begin()),
                           std::make_move_iterator(entries.end()));
            pending_transient_bytes += transient_bytes;
            pending_staging_chunks += staged;
            entries.clear();
        } catch (...) {
            for (auto& entry : entries)
                stranded.push_back(std::move(entry));   // reserved below, before the submit
            entries.clear();
            lose();
            throw;
        }
    };
    try {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(wait_ns);
        do {
            status = wire.manifest_flags ? io.request(NativeAdrenoMethodSubmitManifest, wire, result) :
                                           io.request(NativeAdrenoMethodSubmit, wire.base, result);
            if (status != kIOReturnBusy) {
                issued = true;
                break;
            }
            ++batch_stats.kernel_busy;
            const auto busy_started = std::chrono::steady_clock::now();
            result = {};
            if (!pending.empty()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    break;
                const uint64_t remaining = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - now).count());
                bool any_discarded = false;
                const auto waited = retire_prefix(oldest_job_entries(pending), retired, remaining, any_discarded);
                batch_stats.kernel_busy_wait_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - busy_started).count());
                check(waited, "PianoA830 render WaitFence");
                if (any_discarded)
                    check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            batch_stats.kernel_busy_wait_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - busy_started).count());
        } while (std::chrono::steady_clock::now() < deadline);
        check(status, "PianoA830 render Submit");
        if (!result.fence || result.fence > UINT32_MAX)
            throw std::runtime_error("PianoA830 returned an invalid render fence");
        accept(result.fence);
        ++batch_stats.batched_jobs;
        batch_stats.batched_passes += pass_count;
        batch_stats.batched_blits += blits;
        batch_stats.incomplete_manifests += incomplete;
        record_inflight_locked();
        if (folded_pairs)
            sysmem_batch_sync_pairs_folded.fetch_add(folded_pairs, std::memory_order_relaxed);
    } catch (...) {
        // As for a single chunk: a non-busy error or a written reply may follow
        // an accepted job, so its chunks stay pending and the queue is lost;
        // NotResponding without a fence is the loss gate refusing the job.
        if (!accepted) {
            const bool kept = (issued || result.fence) &&
                !(!result.fence && status == kIOReturnNotResponding);
            if (kept) {
                accept(result.fence);
                lose();
            }
        }
        throw;
    }
    return result.fence;
}

void Device::lose()
{
    if (!lost) {
        lost = true;
        purge_transient_pool(true);
        memory->transport->abandon();
    }
}

IOReturn Device::retire_prefix(size_t count, std::vector<PendingSubmission>& retired,
                               uint64_t timeout_ns, bool& any_discarded)
{
    count = std::min(count, pending.size());
    if (!count)
        return kIOReturnSuccess;
    const auto wait_one = [&](uint64_t fence, uint64_t limit_ns) -> IOReturn {
        IOReturn status;
        try {
            status = memory->transport->send(NativeAdrenoMethodWaitFence,
                                             NativeAdrenoAbiWaitFence{fence, limit_ns});
        } catch (...) {
            lose();
            throw;
        }
        if (status == kIOReturnTimeout || status == kIOReturnNotResponding)
            recovery_pending = true;
        else if (status != kIOReturnSuccess && status != NativeAdrenoAbiFenceDiscarded)
            lose();
        return status;
    };

    const auto began = std::chrono::steady_clock::now();
    const uint64_t tail_fence = pending[count - 1].fence;
    const auto tail_status = wait_one(tail_fence, timeout_ns);
    if (tail_status == kIOReturnTimeout || tail_status == kIOReturnNotResponding)
        return tail_status;
    if (tail_status != kIOReturnSuccess && tail_status != NativeAdrenoAbiFenceDiscarded)
        return tail_status;

    __asm__ volatile("dmb osh" ::: "memory");
    const bool check_prefix = recovery_pending || tail_status == NativeAdrenoAbiFenceDiscarded;
    if (check_prefix)
        recovery_pending = true;

    uint64_t polled_fence = 0;
    IOReturn polled_status = kIOReturnSuccess;
    for (size_t i = 0; i < count; ++i) {
        auto& entry = pending.front();
        auto& chunk = entry.commands->chunks[entry.chunk];
        std::array<uint64_t, 2> ticks{};
        std::memcpy(ticks.data(), chunk.timestamps, sizeof(ticks));
        IOReturn status = tail_status;
        // A tail wait covers normal FIFO completion, not exact recovery
        // outcomes: an earlier job can be discarded after writing both
        // endpoint timestamps while the tail replays successfully. Poll every
        // prefix fence even when its timestamps look complete. The passes of
        // one batched job share its fence and its outcome: poll it once.
        if (entry.fence == polled_fence) {
            status = polled_status;
        } else if (i + 1 < count && entry.fence != tail_fence) {
            const auto elapsed = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - began).count());
            const uint64_t remaining = elapsed < timeout_ns ? timeout_ns - elapsed : 0;
            const bool blocking = check_prefix || ticks[0] == UINT64_MAX || ticks[1] == UINT64_MAX;
            status = wait_one(entry.fence, blocking ? remaining : 0);
            if (status == kIOReturnTimeout || status == kIOReturnNotResponding)
                return status;
            if (status != kIOReturnSuccess && status != NativeAdrenoAbiFenceDiscarded)
                return status;
            if (status == kIOReturnSuccess) {
                __asm__ volatile("dmb osh" ::: "memory");
                std::memcpy(ticks.data(), chunk.timestamps, sizeof(ticks));
            }
            polled_fence = entry.fence;
            polled_status = status;
        }
        if (status == NativeAdrenoAbiFenceDiscarded) {
            any_discarded = true;
        } else {
            if (!lost)
                chunk.retired_ok = true;
            flush_imports(chunk, true);
            a830::detail::timing::record({.retired = {{ticks[0], ticks[1], 0}}});
        }
        retired.push_back(std::move(entry));
        pending_transient_bytes -= chunk.transient_bytes;
        pending_staging_chunks -= chunk.staging_imports;
        pending.pop_front();
    }
    if (pending.empty())
        recovery_pending = false;
    return kIOReturnSuccess;
}

void Device::resync_pending(std::vector<PendingSubmission>& retired)
{
    std::lock_guard guard(queue);
    if (lost)
        throw std::runtime_error("PianoA830 render queue is lost");
    flush_batch_locked(retired);
    if (!pending.empty()) {
        bool any_discarded = false;
        const auto status = retire_prefix(pending.size(), retired, resync_wait_ns, any_discarded);
        check(status, "PianoA830 render WaitFence");
    }
    memory->retry_frees();
}

void Device::drain_pending(std::vector<PendingSubmission>& retired)
{
    std::lock_guard guard(queue);
    if (lost)
        throw std::runtime_error("PianoA830 render queue is lost");
    flush_batch_locked(retired);
    if (!pending.empty()) {
        bool any_discarded = false;
        const auto status = retire_prefix(pending.size(), retired, wait_ns, any_discarded);
        check(status, "PianoA830 render WaitFence");
        if (any_discarded)
            check(NativeAdrenoAbiFenceDiscarded, "PianoA830 render fence discarded by GPU recovery");
    }
}

bool Device::submit_queued(std::vector<PendingSubmission>& retired)
{
    std::lock_guard guard(queue);
    if (lost)
        throw std::runtime_error("PianoA830 render queue is lost");
    flush_batch_locked(retired);
    for (const auto& entry : pending)
        for (const auto& access : entry.commands->chunks[entry.chunk].accesses) {
            const auto* bo = access.allocation.get();
            if ((access.flags & NativeAdrenoAccessFlagWrite) && bo && bo->imported && bo->host && bo->host->staging)
                return false;
        }
    return true;
}

void Device::drain_if_written(const Allocation* target, std::vector<PendingSubmission>& retired)
{
    if (!target)
        return;
    std::lock_guard guard(queue);
    const auto writes = [&](const PendingSubmission& entry) {
        return std::ranges::any_of(entry.commands->chunks[entry.chunk].accesses, [&](const Access& access) {
            return (access.flags & NativeAdrenoAccessFlagWrite) &&
                (allocations_alias(access.allocation.get(), target) || staged_logical_overlap(*access.allocation, *target));
        });
    };
    if (std::ranges::any_of(batch, writes))
        flush_batch_locked(retired);
    if (pending.empty())
        return;
    if (lost)
        throw std::runtime_error("PianoA830 render queue is lost");
    size_t need = 0;
    for (size_t i = 0; i < pending.size(); ++i)
        if (writes(pending[i]))
            need = i + 1;
    retire_through_job_locked(need, retired);
}

uint64_t Device::surface_generation(const Allocation& allocation)
{
    if (!(memory->params.flags & NativeAdrenoParamsSubmitManifestSeed))
        return 0;
    NativeAdrenoAbiSurfaceGenReply generation{};
    if (memory->transport->request(NativeAdrenoMethodGetSurfaceGen,
                                   NativeAdrenoAbiSurfaceGenQuery{allocation.handle},
                                   generation) != kIOReturnSuccess)
        return 0;
    return generation.gen;
}

Device::~Device()
{
    purge_transient_pool(true);
    std::vector<PendingSubmission> retired;
    try {
        flush_batch_locked(retired);
    } catch (...) {
    }
    if (pending.empty() && stranded.empty())
        return;
    try {
        while (!pending.empty() && pending.front().fence) {
            bool any_discarded = false;
            const auto status = retire_prefix(1, retired, wait_ns, any_discarded);
            if (status != kIOReturnSuccess)
                break;
        }
    } catch (...) {
    }
    if (pending.empty() && stranded.empty())
        return;
    // The owner must close/reset the failed client before reclamation. Keep
    // imported owners and mapped storage alive when DMA retirement is unknown.
    static auto* quarantine_mutex = new std::mutex;
    static auto* quarantine = new std::vector<PendingSubmission>;
    std::lock_guard lock(*quarantine_mutex);
    for (auto& entry : pending)
        quarantine->push_back(std::move(entry));
    pending.clear();
    for (auto& entry : stranded)
        quarantine->push_back(std::move(entry));
    stranded.clear();
}

} // namespace piano::a830::render::detail
