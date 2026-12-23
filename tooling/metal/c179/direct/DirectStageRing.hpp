/* SPDX-License-Identifier: MIT */
#pragma once

// The per-queue command-buffer stage ring of the on-demand statistics dump (W-107, W-104;
// docs/drivers/gpu-userspace.md "Direct statistics on demand"). A finished command buffer
// writes one record: a slot index from one relaxed fetch_add, a sequence word around a
// dozen relaxed stores. Readers (the dump) copy the slots and keep only records whose
// sequence word was even and unchanged around the copy. No lock on either side.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace piano::direct::stats {

// The stamps, in a command buffer's order. 0 = the stage was not reached.
enum Stage : unsigned {
    stage_encode,    // its first encoder began (its commit when it had none)
    stage_commit,    // commit
    stage_submitted, // every job of it is in PianoA830's ring (Metal's "submitted")
    stage_scheduled, // its scheduled point: status, waiters and scheduled handlers released
    stage_gpu_done,  // the GPU end of its last job (host clock); its retirement time when the GPU clock is absent
    stage_retired,   // the CPU saw it retired
    stage_completed, // its completed handlers started
    stage_count
};

enum RecordFlags : uint32_t {
    record_gpu_clock = 1u << 0,      // stage_gpu_done comes from the GPU's own end timestamp
    record_writes_surface = 1u << 1, // it writes an IOSurface (the surface join of W-006)
    record_error = 1u << 2,          // it ended with an error
};

struct StageRecord {
    std::array<uint64_t, stage_count> at{}; // mach_absolute_time ticks
    uint32_t passes = 0, draws = 0, flags = 0;
    uint32_t jobs = 0; // kernel jobs the device worker submitted inside this buffer's runs (worker_jobs)
};

// One sequence word per slot; the record's words beside it. All are atomics, so a reader
// racing a writer reads a torn record (and drops it), never undefined behaviour.
class StageRing {
public:
    StageRing() = default;
    ~StageRing() { delete storage_.load(std::memory_order_acquire); }
    StageRing(const StageRing&) = delete;
    StageRing& operator=(const StageRing&) = delete;

    // capacity_hint: the slot count wanted at the first push (rounded up to a power of two);
    // later pushes keep the first size.
    void push(const StageRecord& record, size_t capacity_hint) noexcept
    {
        Storage* storage = storage_.load(std::memory_order_acquire);
        if (!storage && !(storage = allocate(capacity_hint)))
            return;
        const uint64_t index = head_.fetch_add(1, std::memory_order_relaxed);
        Slot& slot = storage->slots[index & (storage->capacity - 1)];
        // Claim the slot (even -> odd). A writer a whole ring ahead still in it keeps it: this
        // record is dropped and counted rather than interleaved with that one.
        uint32_t sequence = slot.sequence.load(std::memory_order_relaxed);
        if ((sequence & 1) ||
            !slot.sequence.compare_exchange_strong(sequence, sequence + 1, std::memory_order_relaxed)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        ++sequence;
        std::atomic_thread_fence(std::memory_order_release);
        for (unsigned i = 0; i < stage_count; ++i)
            slot.at[i].store(record.at[i], std::memory_order_relaxed);
        slot.counts[0].store(record.passes, std::memory_order_relaxed);
        slot.counts[1].store(record.draws, std::memory_order_relaxed);
        slot.counts[2].store(record.jobs, std::memory_order_relaxed);
        slot.counts[3].store(record.flags, std::memory_order_relaxed);
        slot.sequence.store(sequence + 1, std::memory_order_release);
    }

    // Appends the consistent records, oldest first. Returns the records ever pushed.
    uint64_t snapshot(std::vector<StageRecord>& out) const
    {
        const Storage* storage = storage_.load(std::memory_order_acquire);
        if (!storage)
            return 0;
        const uint64_t capacity = storage->capacity;
        const uint64_t head = head_.load(std::memory_order_acquire);
        const uint64_t first = head > capacity ? head - capacity : 0;
        out.reserve(out.size() + size_t(head - first));
        for (uint64_t index = first; index < head; ++index) {
            const Slot& slot = storage->slots[index & (capacity - 1)];
            const uint32_t before = slot.sequence.load(std::memory_order_acquire);
            if ((before & 1) || !before)
                continue; // being written, or not written yet
            StageRecord record;
            for (unsigned i = 0; i < stage_count; ++i)
                record.at[i] = slot.at[i].load(std::memory_order_relaxed);
            record.passes = slot.counts[0].load(std::memory_order_relaxed);
            record.draws = slot.counts[1].load(std::memory_order_relaxed);
            record.jobs = slot.counts[2].load(std::memory_order_relaxed);
            record.flags = slot.counts[3].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.sequence.load(std::memory_order_relaxed) == before)
                out.push_back(record);
        }
        return head;
    }

    // Records not kept because their slot was still being written (a writer a ring ahead).
    uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }

    size_t capacity() const noexcept
    {
        const Storage* storage = storage_.load(std::memory_order_acquire);
        return storage ? size_t(storage->capacity) : 0;
    }

private:
    struct Slot {
        std::atomic<uint32_t> sequence{0};
        std::array<std::atomic<uint32_t>, 4> counts{};
        std::array<std::atomic<uint64_t>, stage_count> at{};
    };
    struct Storage {
        explicit Storage(uint64_t size) : capacity(size), slots(new Slot[size]) {}
        const uint64_t capacity;
        const std::unique_ptr<Slot[]> slots;
    };

    Storage* allocate(size_t hint) noexcept
    {
        const size_t capacity = std::bit_ceil(std::clamp<size_t>(hint, 16, size_t(1) << 16));
        Storage* fresh = nullptr;
        try {
            fresh = new Storage(capacity);
        } catch (...) {
            return nullptr; // no storage: this record is not kept, the next push tries again
        }
        Storage* expected = nullptr;
        if (!storage_.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
            delete fresh;
            return expected;
        }
        return fresh;
    }

    std::atomic<Storage*> storage_{nullptr};
    std::atomic<uint64_t> head_{0};
    std::atomic<uint64_t> dropped_{0};
};

// Percentiles of one interval over a window, in microseconds (nearest-rank).
struct Percentiles {
    uint64_t count = 0, p50 = 0, p90 = 0, p99 = 0, max = 0;
};

inline Percentiles percentiles(std::vector<uint64_t>& values)
{
    Percentiles result;
    result.count = values.size();
    if (values.empty())
        return result;
    std::sort(values.begin(), values.end());
    const auto rank = [&](unsigned percent) {
        const size_t n = values.size();
        const size_t index = (n * percent + 99) / 100; // ceil(n * p / 100), 1-based
        return values[std::clamp<size_t>(index, 1, n) - 1];
    };
    result.p50 = rank(50);
    result.p90 = rank(90);
    result.p99 = rank(99);
    result.max = values.back();
    return result;
}

// The intervals the dump reports, in this order: name, from stage, to stage.
struct Interval {
    const char* name;
    Stage from, to;
};
inline constexpr Interval stage_intervals[] = {
    {"encode_us", stage_encode, stage_commit},
    {"submit_us", stage_commit, stage_submitted},
    {"schedule_us", stage_commit, stage_scheduled},
    {"gpu_us", stage_submitted, stage_gpu_done},
    {"retire_us", stage_gpu_done, stage_retired},
    {"callback_us", stage_retired, stage_completed},
    {"total_us", stage_encode, stage_completed},
};

// Whether a record's scheduled point came before the GPU finished its render (W-104).
// Only records with the GPU's own end timestamp and both stamps decide.
enum class ScheduleOrder { unknown, before, after };
inline ScheduleOrder schedule_order(const StageRecord& record)
{
    if (!(record.flags & record_gpu_clock) || record.flags & record_error || !record.at[stage_scheduled] ||
        !record.at[stage_gpu_done])
        return ScheduleOrder::unknown;
    return record.at[stage_scheduled] <= record.at[stage_gpu_done] ? ScheduleOrder::before : ScheduleOrder::after;
}

// A bounded key=value line: append never writes past the buffer; length() follows snprintf
// (the length the whole line would have), so a caller can tell truncation.
class StatsLine {
public:
    StatsLine(char* out, size_t size) : out_(out), size_(size)
    {
        if (size_)
            out_[0] = '\0';
    }
    __attribute__((format(printf, 2, 3))) void append(const char* format, ...)
    {
        if (length_ < 0)
            return;
        const bool fits = size_t(length_) < size_;
        va_list args;
        va_start(args, format);
        const int n = std::vsnprintf(fits ? out_ + length_ : nullptr, fits ? size_ - size_t(length_) : 0, format, args);
        va_end(args);
        length_ = n < 0 ? n : length_ + n;
    }
    void percentiles(const char* name, const Percentiles& p)
    {
        using U = unsigned long long;
        append(" %s=%llu,%llu,%llu,%llu", name, U(p.p50), U(p.p90), U(p.p99), U(p.max));
    }
    int length() const noexcept { return length_; }

private:
    char* out_;
    size_t size_;
    int length_ = 0;
};

// A process or queue name as one token: [A-Za-z0-9._-], anything else becomes '_'.
inline void stats_token(char* out, size_t size, const char* text, const char* fallback)
{
    if (!size)
        return;
    if (!text || !*text)
        text = fallback;
    size_t at = 0;
    for (; text[at] && at + 1 < size; ++at) {
        const char c = text[at];
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           c == '.' || c == '_' || c == '-';
        out[at] = plain ? c : '_';
    }
    out[at] = '\0';
}

// The queue line's body (after the line prefix): window, intervals, counts, schedule order.
// ticks_to_us converts mach ticks; records come from StageRing::snapshot.
inline void append_queue_summary(StatsLine& line, std::span<const StageRecord> records, uint64_t recorded,
                                 uint64_t dropped, size_t capacity, double ticks_to_us)
{
    using U = unsigned long long;
    uint64_t gpu_clock = 0, errors = 0, before = 0, after = 0, first = UINT64_MAX, last = 0;
    std::vector<uint64_t> values;
    values.reserve(records.size());
    for (const auto& record : records) {
        gpu_clock += (record.flags & record_gpu_clock) != 0;
        errors += (record.flags & record_error) != 0;
        const auto order = schedule_order(record);
        before += order == ScheduleOrder::before;
        after += order == ScheduleOrder::after;
        if (record.at[stage_encode])
            first = std::min(first, record.at[stage_encode]);
        last = std::max(last, record.at[stage_completed]);
    }
    const double window = first < last ? double(last - first) * ticks_to_us / 1e6 : 0.0;
    line.append(" capacity=%llu recorded=%llu dropped=%llu records=%llu window_s=%.3f gpu_clock=%llu errors=%llu",
                U(capacity), U(recorded), U(dropped), U(records.size()), window, U(gpu_clock), U(errors));
    for (const auto& interval : stage_intervals) {
        values.clear();
        for (const auto& record : records) {
            const auto from = record.at[interval.from], to = record.at[interval.to];
            if (!from || !to || record.flags & record_error)
                continue;
            values.push_back(to > from ? uint64_t(double(to - from) * ticks_to_us) : 0);
        }
        line.percentiles(interval.name, percentiles(values));
    }
    // A plain loop, not a lambda: UBSan names a lambda's type by its unmapped source path, which the
    // bundle path check refuses.
    static constexpr struct {
        const char* name;
        uint32_t StageRecord::*field;
    } counts[] = {{"passes", &StageRecord::passes}, {"draws", &StageRecord::draws}, {"worker_jobs", &StageRecord::jobs}};
    for (const auto& count : counts) {
        values.clear();
        for (const auto& record : records)
            values.push_back(record.*count.field);
        const auto p = percentiles(values);
        line.append(" %s=%llu,%llu", count.name, U(p.p50), U(p.max));
    }
    line.append(" scheduled_before_gpu_done=%llu scheduled_after_gpu_done=%llu", U(before), U(after));
}

} // namespace piano::direct::stats
