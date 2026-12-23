/* SPDX-License-Identifier: MIT */

// These are cumulative process counters. Formatting is on the existing
// submit statistics cadence, or on an explicit reader, never per command.
namespace {

enum DirectScheduleMetric {
    scheduleWait, readyToScheduled, groupTailLag, scheduleApiWait,
    eventToRetire, executorAge, retireToPresent, scheduleMetricCount
};
constexpr const char* directScheduleNames[] = {
    "surface_schedule_wait_us", "surface_ready_to_scheduled_us",
    "retire_group_tail_lag_us", "wait_until_scheduled_us",
    "retire_event_to_retire_us", "retire_executor_queue_age_us", "retire_to_present_us"
};
enum class DirectScheduleReason : unsigned {
    unknown, existingIssue, sideCompute, staging, count
};
constexpr const char* directScheduleReasonNames[] = {
    "unknown", "existing_issue", "side_compute", "staging"
};
static_assert(std::size(directScheduleReasonNames) == unsigned(DirectScheduleReason::count));
constexpr std::array<uint64_t, 9> directScheduleLimits = {
    250, 500, 1000, 2000, 4000, 8000, 16000, 33000, 100000
};
constexpr unsigned directScheduleClasses = 4;
constexpr uint64_t directScheduleWaitClosed = UINT64_MAX;

void directNoteScheduleWait(std::atomic<uint64_t>& first)
{
    uint64_t unset = 0;
    if (!first.load(std::memory_order_relaxed))
        first.compare_exchange_strong(unset, mach_absolute_time(), std::memory_order_relaxed);
}

struct DirectScheduleHistogram {
    std::atomic<uint64_t> sum{0}, max{0};
    std::array<std::atomic<uint64_t>, directScheduleLimits.size() + 1> buckets{};

    void record(uint64_t us) noexcept
    {
        const auto bucket = std::upper_bound(directScheduleLimits.begin(), directScheduleLimits.end(), us);
        buckets[bucket - directScheduleLimits.begin()].fetch_add(1, std::memory_order_relaxed);
        sum.fetch_add(us, std::memory_order_relaxed);
        auto current = max.load(std::memory_order_relaxed);
        while (us > current && !max.compare_exchange_weak(current, us, std::memory_order_relaxed)) {}
    }
};

struct DirectScheduleStats {
    DirectScheduleHistogram hist[scheduleMetricCount];
    std::atomic<uint64_t> atEntry{0}, atIssue{0}, failed{0}, atRetire{0}, missingEndpoint{0};
    std::atomic<uint64_t> retirementStalls{0};
    std::atomic<uint64_t> reasons[unsigned(DirectScheduleReason::count)]{};
};

DirectScheduleStats directScheduleStats[directScheduleClasses];

uint64_t directElapsedUs(uint64_t begin, uint64_t end)
{
    return end > begin ? uint64_t(gpu_timing::mach_seconds(end - begin) * 1e6) : 0;
}

struct DirectHoldIncident {
    uint64_t ticket, command, take, submitted, end, age;
    const char* verdict;
};

struct DirectHoldStats {
    std::atomic<uint64_t> taken{0}, ended{0}, refused{0}, failed{0}, strays{0}, errors{0}, slow{0};
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    unsigned next = 0;
    DirectHoldIncident recent[8]{};

    void recordEnd(DirectHoldIncident incident, IOReturn status, bool failedFrame)
    {
        if (status == kIOReturnSuccess)
            (failedFrame ? failed : ended).fetch_add(1, std::memory_order_relaxed);
        else
            (status == kIOReturnNotFound ? strays : errors).fetch_add(1, std::memory_order_relaxed);
        const bool overGuard = incident.age >= 1'000'000;
        if (overGuard)
            slow.fetch_add(1, std::memory_order_relaxed);
        if (!overGuard && status == kIOReturnSuccess)
            return;

        incident.verdict = status == kIOReturnNotFound ? "stray" :
                           status != kIOReturnSuccess ? "error" :
                           failedFrame ? "slow_failure" : "slow_end";
        os_unfair_lock_lock(&lock);
        recent[next] = incident;
        next = (next + 1) % std::size(recent);
        os_unfair_lock_unlock(&lock);
    }
};

DirectHoldStats directHoldStats;

} // namespace

// Column order in each histogram is count,sum,max, then the ten buckets.
// The return value follows snprintf, including reporting truncation to readers.
extern "C" int piano_direct_schedule_stats(unsigned cohort, char* out, size_t size)
{
    if (cohort >= directScheduleClasses)
        return -1;
    const auto& stats = directScheduleStats[cohort];
    using U = unsigned long long;
    int length = 0;
    auto append = [&](const char* format, auto... args) {
        if (length >= 0) {
            const bool fits = size_t(length) < size;
            const int n = std::snprintf(fits ? out + length : nullptr, fits ? size - length : 0, format, args...);
            length = n < 0 ? n : length + n;
        }
    };
    append("surface_schedule_boundary surface=%u waiter=%u at_entry=%llu at_issue=%llu failed=%llu"
           " at_retire=%llu missing_endpoint=%llu", cohort >> 1, cohort & 1,
           U(stats.atEntry.load(std::memory_order_relaxed)), U(stats.atIssue.load(std::memory_order_relaxed)),
           U(stats.failed.load(std::memory_order_relaxed)), U(stats.atRetire.load(std::memory_order_relaxed)),
           U(stats.missingEndpoint.load(std::memory_order_relaxed)));
    for (unsigned i = 0; i < std::size(directScheduleReasonNames); ++i)
        append(" %s=%llu", directScheduleReasonNames[i], U(stats.reasons[i].load(std::memory_order_relaxed)));
    append(" retirement_stalls=%llu", U(stats.retirementStalls.load(std::memory_order_relaxed)));
    for (unsigned metric = 0; metric < scheduleMetricCount; ++metric) {
        const auto& h = stats.hist[metric];
        std::array<uint64_t, directScheduleLimits.size() + 1> buckets;
        uint64_t count = 0;
        for (unsigned i = 0; i < buckets.size(); ++i) {
            buckets[i] = h.buckets[i].load(std::memory_order_relaxed);
            count += buckets[i];
        }
        append(" %s=%llu,%llu,%llu", directScheduleNames[metric], U(count),
               U(h.sum.load(std::memory_order_relaxed)), U(h.max.load(std::memory_order_relaxed)));
        for (const auto bucket : buckets)
            append(",%llu", U(bucket));
    }
    return length;
}

static void directLogScheduleStats(os_log_t log)
{
    char line[2048];
    for (unsigned cohort = 0; cohort < directScheduleClasses; ++cohort) {
        piano_direct_schedule_stats(cohort, line, sizeof(line));
        if (log)
            os_log(log, "native-metal direct: %{public}s", line);
        else
            std::fprintf(stderr, "native-metal direct: %s\n", line);
    }

    using U = unsigned long long;
    const auto& stats = directHoldStats;
    int length = std::snprintf(line, sizeof(line),
        "display_hold_lifecycle taken=%llu ended=%llu refused=%llu failed=%llu strays=%llu errors=%llu slow=%llu",
        U(stats.taken.load(std::memory_order_relaxed)), U(stats.ended.load(std::memory_order_relaxed)),
        U(stats.refused.load(std::memory_order_relaxed)), U(stats.failed.load(std::memory_order_relaxed)),
        U(stats.strays.load(std::memory_order_relaxed)), U(stats.errors.load(std::memory_order_relaxed)),
        U(stats.slow.load(std::memory_order_relaxed)));
    DirectHoldIncident recent[std::size(directHoldStats.recent)];
    os_unfair_lock_lock(&directHoldStats.lock);
    for (unsigned i = 0; i < std::size(recent); ++i)
        recent[i] = stats.recent[(stats.next + i) % std::size(recent)];
    os_unfair_lock_unlock(&directHoldStats.lock);
    for (const auto& hold : recent) {
        if (hold.ticket && length >= 0 && size_t(length) < sizeof(line))
            length += std::snprintf(line + length, sizeof(line) - length,
                " hold=%llu,%llu,%llu,%llu,%llu,%llu,%s", U(hold.ticket), U(hold.command), U(hold.take),
                U(hold.submitted), U(hold.end), U(hold.age), hold.verdict);
    }
    if (log)
        os_log(log, "native-metal direct: %{public}s", line);
    else
        std::fprintf(stderr, "native-metal direct: %s\n", line);
}
