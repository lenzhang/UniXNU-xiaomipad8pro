/* SPDX-License-Identifier: MIT */
#include "DriverStats.hpp"

#include <mach/mach_time.h>

#include <array>
#include <atomic>

namespace piano::a830::driver_stats {
namespace {

struct CpuCopyCell {
    std::atomic<uint64_t> calls{0}, bytes{0}, ticks{0}, max_ticks{0};
};

std::atomic<uint64_t> g_submit_jobs{0};
thread_local std::atomic<uint32_t>* t_job_attribution = nullptr;
std::array<CpuCopyCell, size_t(CpuCopy::count)> g_cpu_copies{};
std::array<std::atomic<uint64_t>, size_t(ZeroRead::count)> g_zero_reads{};
std::atomic<int64_t> g_key_material{0};
std::atomic<uint64_t> g_key_material_peak{0};

void raise_max(std::atomic<uint64_t>& max, uint64_t value) noexcept
{
    auto current = max.load(std::memory_order_relaxed);
    while (value > current && !max.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
}

constexpr const char* cpu_copy_names[] = {
    "replace", "get_bytes", "blit_upload", "blit_readback", "texture_copy", "mipmap", "staging"};
static_assert(std::size(cpu_copy_names) == size_t(CpuCopy::count));

} // namespace

void note_submit_job() noexcept
{
    g_submit_jobs.fetch_add(1, std::memory_order_relaxed);
    if (auto* counter = t_job_attribution)
        counter->fetch_add(1, std::memory_order_relaxed);
}

JobAttribution::JobAttribution(std::atomic<uint32_t>& counter) noexcept : previous_(t_job_attribution)
{
    t_job_attribution = &counter;
}

JobAttribution::~JobAttribution() { t_job_attribution = previous_; }
uint64_t submit_jobs() noexcept { return g_submit_jobs.load(std::memory_order_relaxed); }

const char* cpu_copy_name(CpuCopy cause) noexcept
{
    return unsigned(cause) < unsigned(CpuCopy::count) ? cpu_copy_names[unsigned(cause)] : "unknown";
}

void note_zero_read(ZeroRead what) noexcept { g_zero_reads[size_t(what)].fetch_add(1, std::memory_order_relaxed); }
uint64_t zero_reads(ZeroRead what) noexcept { return g_zero_reads[size_t(what)].load(std::memory_order_relaxed); }

void note_cpu_copy(CpuCopy cause, uint64_t bytes, uint64_t ticks) noexcept
{
    if (unsigned(cause) >= unsigned(CpuCopy::count))
        return;
    auto& cell = g_cpu_copies[unsigned(cause)];
    cell.calls.fetch_add(1, std::memory_order_relaxed);
    cell.bytes.fetch_add(bytes, std::memory_order_relaxed);
    cell.ticks.fetch_add(ticks, std::memory_order_relaxed);
    raise_max(cell.max_ticks, ticks);
}

CpuCopyCounters cpu_copy(CpuCopy cause) noexcept
{
    if (unsigned(cause) >= unsigned(CpuCopy::count))
        return {};
    const auto& cell = g_cpu_copies[unsigned(cause)];
    return {cell.calls.load(std::memory_order_relaxed), cell.bytes.load(std::memory_order_relaxed),
            cell.ticks.load(std::memory_order_relaxed), cell.max_ticks.load(std::memory_order_relaxed)};
}

void note_key_material(int64_t delta) noexcept
{
    const auto now = g_key_material.fetch_add(delta, std::memory_order_relaxed) + delta;
    if (delta > 0 && now > 0)
        raise_max(g_key_material_peak, uint64_t(now));
}

uint64_t key_material_bytes() noexcept
{
    const auto now = g_key_material.load(std::memory_order_relaxed);
    return now > 0 ? uint64_t(now) : 0;
}

uint64_t key_material_peak_bytes() noexcept { return g_key_material_peak.load(std::memory_order_relaxed); }

CpuCopyScope::CpuCopyScope(CpuCopy cause, uint64_t bytes) noexcept
    : cause_(cause), bytes_(bytes), begin_(mach_absolute_time())
{
}

CpuCopyScope::~CpuCopyScope() { note_cpu_copy(cause_, bytes_, mach_absolute_time() - begin_); }

} // namespace piano::a830::driver_stats
