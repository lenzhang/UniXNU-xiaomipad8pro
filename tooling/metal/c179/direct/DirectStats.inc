/* SPDX-License-Identifier: MIT */

// Direct statistics on demand (W-103, W-104, W-107, W-108, W-109): the per-queue stage ring,
// the schedule-order and pipeline-creation counters, and the dump that a Darwin notification
// asks every process with the driver loaded for. Format and names: docs/drivers/gpu-userspace.md,
// "Direct statistics on demand". Counting is relaxed atomics; the registry mutex is taken only
// when a queue is made and by the dump.
#include "DirectStageRing.hpp"
#include "DriverStats.hpp"
#include <mutex>
#include <notify.h>

namespace {
namespace dstats = piano::direct::stats;
namespace estats = piano::a830::stats;

constexpr const char* directStatsNotification = "com.unixnu.piano.direct.stats";
constexpr unsigned directStatsVersion = 1;

// A command buffer's stamps and counts on their way into its queue's ring. Each stamp has one
// writer; the ring record is written once, when its completed handlers start.
struct DirectStageState {
    std::array<std::atomic<uint64_t>, dstats::stage_count> at{};
    std::atomic<uint64_t> jobsAtStart{0}, jobsAtSubmitted{0};
    std::atomic<uint32_t> flags{0};
    std::atomic<bool> started{false};
    uint32_t passes = 0, draws = 0; // the encoding thread, under the command buffer's lock
};

void directStageStamp(DirectStageState& stage, dstats::Stage at, uint64_t ticks) noexcept
{
    stage.at[at].store(ticks, std::memory_order_relaxed);
}

// The worker's first look at a buffer: kernel jobs from here to its submitted point are its own.
void directStageStarted(DirectStageState& stage) noexcept
{
    if (!stage.started.exchange(true, std::memory_order_relaxed))
        stage.jobsAtStart.store(estats::submit_jobs(), std::memory_order_relaxed);
}

struct DirectStatsQueue {
    __weak id<MTLCommandQueue> queue;
    std::weak_ptr<dstats::StageRing> ring;
    uint64_t id;
};

struct DirectStatsRegistry {
    std::mutex mutex;
    std::vector<DirectStatsQueue> queues;
    size_t pruneAt = 16;
    uint64_t nextId = 0;
};
[[clang::no_destroy]] DirectStatsRegistry gDirectStatsRegistry;

uint64_t directStatsRegisterQueue(id<MTLCommandQueue> queue, const std::shared_ptr<dstats::StageRing>& ring)
{
    auto& registry = gDirectStatsRegistry;
    std::lock_guard lock(registry.mutex);
    if (registry.queues.size() >= registry.pruneAt) {
        std::erase_if(registry.queues, [](const DirectStatsQueue& entry) { return entry.ring.expired(); });
        registry.pruneAt = std::max<size_t>(16, registry.queues.size() * 2);
    }
    registry.queues.push_back({queue, ring, ++registry.nextId});
    return registry.nextId;
}

// W-104: buffers whose scheduled point came before / after the GPU finished their render,
// [0] other buffers, [1] buffers that write an IOSurface (W-006's surface join).
struct DirectScheduleOrderStats {
    std::array<std::atomic<uint64_t>, 2> before{}, after{}, unknown{};
};
DirectScheduleOrderStats gDirectScheduleOrder;

void directStageRecord(DirectStageState& stage, dstats::StageRing* ring, size_t capacityHint) noexcept
{
    dstats::StageRecord record;
    for (unsigned i = 0; i < dstats::stage_count; ++i)
        record.at[i] = stage.at[i].load(std::memory_order_relaxed);
    record.passes = stage.passes;
    record.draws = stage.draws;
    const auto start = stage.jobsAtStart.load(std::memory_order_relaxed);
    const auto submitted = stage.jobsAtSubmitted.load(std::memory_order_relaxed);
    record.jobs = submitted > start ? uint32_t(std::min<uint64_t>(submitted - start, UINT32_MAX)) : 0;
    record.flags = stage.flags.load(std::memory_order_relaxed);
    const unsigned surface = (record.flags & dstats::record_writes_surface) != 0;
    switch (dstats::schedule_order(record)) {
    case dstats::ScheduleOrder::before: gDirectScheduleOrder.before[surface].fetch_add(1, std::memory_order_relaxed); break;
    case dstats::ScheduleOrder::after: gDirectScheduleOrder.after[surface].fetch_add(1, std::memory_order_relaxed); break;
    case dstats::ScheduleOrder::unknown: gDirectScheduleOrder.unknown[surface].fetch_add(1, std::memory_order_relaxed); break;
    }
    if (ring)
        ring->push(record, capacityHint);
}

// W-109: pipeline state objects made through the device, by kind (0 render, 1 compute).
struct DirectPipelineCreateStats {
    std::atomic<uint64_t> calls{0}, failures{0}, ticks{0}, maxTicks{0};
};
std::array<DirectPipelineCreateStats, 2> gDirectPipelineCreates;
std::atomic<uint64_t> gDirectPipelinesCreating{0}, gDirectPipelinesCreatingPeak{0};

void directRaiseMax(std::atomic<uint64_t>& max, uint64_t value) noexcept
{
    auto current = max.load(std::memory_order_relaxed);
    while (value > current && !max.compare_exchange_weak(current, value, std::memory_order_relaxed)) {}
}

class DirectPipelineCreateScope {
public:
    explicit DirectPipelineCreateScope(unsigned kind) noexcept : kind_(kind), begin_(mach_absolute_time())
    {
        directRaiseMax(gDirectPipelinesCreatingPeak, gDirectPipelinesCreating.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ~DirectPipelineCreateScope()
    {
        const auto ticks = mach_absolute_time() - begin_;
        auto& stats = gDirectPipelineCreates[kind_];
        stats.calls.fetch_add(1, std::memory_order_relaxed);
        stats.failures.fetch_add(failed_, std::memory_order_relaxed);
        stats.ticks.fetch_add(ticks, std::memory_order_relaxed);
        directRaiseMax(stats.maxTicks, ticks);
        gDirectPipelinesCreating.fetch_sub(1, std::memory_order_relaxed);
    }
    DirectPipelineCreateScope(const DirectPipelineCreateScope&) = delete;
    DirectPipelineCreateScope& operator=(const DirectPipelineCreateScope&) = delete;
    void failed(bool value) noexcept { failed_ = value; }

private:
    unsigned kind_;
    uint64_t begin_;
    bool failed_ = false;
};

std::atomic<uint64_t> gDirectStatsDumps{0};
std::atomic<uint64_t> gDirectStatsOpenedAt{0};

double directTicksToMicros()
{
    static const double scale = [] {
        mach_timebase_info_data_t timebase{};
        return mach_timebase_info(&timebase) == KERN_SUCCESS && timebase.denom
            ? double(timebase.numer) / timebase.denom / 1000.0 : 1.0 / 1000.0;
    }();
    return scale;
}

// A host-clock time in seconds (gpu_timing::mach_seconds' domain) as mach ticks.
uint64_t directSecondsToTicks(double seconds)
{
    const double tick = directTicksToMicros() / 1e6;
    return seconds > 0 && tick > 0 ? uint64_t(seconds / tick) : 0;
}

} // namespace

static void directLogBatchStatsLines(render::DirectRenderEngine& engine, os_log_t log);

// The whole block, one line per group, '\n' after each; snprintf's return convention.
extern "C" int piano_direct_stats_format(char* out, size_t size)
{
    using U = unsigned long long;
    char proc[64];
    dstats::stats_token(proc, sizeof(proc), getprogname(), "unknown");
    const int pid = getpid();
    int total = 0;
    std::vector<char> scratch(2048);
    const auto emit = [&](const char* group, auto body) {
        for (;;) {
            dstats::StatsLine line(scratch.data(), scratch.size());
            line.append("direct_stats v=%u pid=%d proc=%s group=%s", directStatsVersion, pid, proc, group);
            body(line);
            if (line.length() < 0)
                return;
            if (size_t(line.length()) >= scratch.size()) {
                scratch.resize(size_t(line.length()) + 1);
                continue;
            }
            if (out && size_t(total) < size)
                std::snprintf(out + total, size - size_t(total), "%s\n", scratch.data());
            total += line.length() + 1;
            return;
        }
    };

    std::vector<DirectStatsQueue> queues;
    {
        std::lock_guard lock(gDirectStatsRegistry.mutex);
        queues = gDirectStatsRegistry.queues;
    }
    std::vector<std::pair<DirectStatsQueue, std::shared_ptr<dstats::StageRing>>> live;
    for (auto& entry : queues)
        if (auto ring = entry.ring.lock())
            live.emplace_back(entry, std::move(ring));

    const uint64_t now = mach_absolute_time();
    const uint64_t opened = gDirectStatsOpenedAt.load(std::memory_order_relaxed);
    emit("header", [&](dstats::StatsLine& line) {
        line.append(" dump=%llu uptime_s=%.3f queues=%llu", U(gDirectStatsDumps.load(std::memory_order_relaxed)),
                    opened && now > opened ? double(now - opened) * directTicksToMicros() / 1e6 : 0.0, U(live.size()));
    });
    const double ticksToMicros = directTicksToMicros();
    std::vector<dstats::StageRecord> records;
    for (const auto& [entry, ring] : live) {
        records.clear();
        const uint64_t recorded = ring->snapshot(records);
        char label[48];
        id<MTLCommandQueue> queue = entry.queue;
        dstats::stats_token(label, sizeof(label), queue ? queue.label.UTF8String : nullptr, "none");
        emit("queue", [&](dstats::StatsLine& line) {
            line.append(" queue=%llu label=%s", U(entry.id), label);
            dstats::append_queue_summary(line, records, recorded, ring->dropped(), ring->capacity(), ticksToMicros);
        });
    }
    emit("schedule", [&](dstats::StatsLine& line) {
        const auto& order = gDirectScheduleOrder;
        const auto get = [](const std::atomic<uint64_t>& value) { return U(value.load(std::memory_order_relaxed)); };
        line.append(" before_gpu_done=%llu after_gpu_done=%llu unknown=%llu surface_before_gpu_done=%llu"
                    " surface_after_gpu_done=%llu surface_unknown=%llu",
                    get(order.before[0]) + get(order.before[1]), get(order.after[0]) + get(order.after[1]),
                    get(order.unknown[0]) + get(order.unknown[1]), get(order.before[1]), get(order.after[1]),
                    get(order.unknown[1]));
    });
    emit("cpu_copy", [&](dstats::StatsLine& line) {
        for (unsigned cause = 0; cause < unsigned(estats::CpuCopy::count); ++cause) {
            const auto c = estats::cpu_copy(estats::CpuCopy(cause));
            line.append(" %s=%llu,%llu,%llu,%llu", estats::cpu_copy_name(estats::CpuCopy(cause)), U(c.calls), U(c.bytes),
                        U(double(c.ticks) * ticksToMicros), U(double(c.max_ticks) * ticksToMicros));
        }
    });
    emit("pipeline", [&](dstats::StatsLine& line) {
        static constexpr const char* kinds[] = {"render", "compute"};
        for (unsigned kind = 0; kind < 2; ++kind) {
            const auto& p = gDirectPipelineCreates[kind];
            line.append(" %s_created=%llu %s_failed=%llu %s_create_us=%llu,%llu", kinds[kind],
                        U(p.calls.load(std::memory_order_relaxed)), kinds[kind],
                        U(p.failures.load(std::memory_order_relaxed)), kinds[kind],
                        U(double(p.ticks.load(std::memory_order_relaxed)) * ticksToMicros),
                        U(double(p.maxTicks.load(std::memory_order_relaxed)) * ticksToMicros));
        }
        line.append(" creating_peak=%llu", U(gDirectPipelinesCreatingPeak.load(std::memory_order_relaxed)));
        render::PipelineCacheStats graphics{};
        native::ShaderCacheStats compute{};
        if (gDirectDeviceState && gDirectDeviceState->backend) {
            if (gDirectDeviceState->backend->render)
                graphics = render::unwrap(gDirectDeviceState->backend->render).cache_stats();
            if (gDirectDeviceState->backend->compute)
                compute = gDirectDeviceState->backend->compute->shader_cache_stats();
        }
        line.append(" render_cache_hits=%llu render_built=%llu render_compiled=%llu render_translated=%llu"
                    " render_compile_us=%llu render_duplicates_avoided=%llu render_evictions=%llu"
                    " render_resident_bytes=%llu render_peak_resident_bytes=%llu compute_cache_hits=%llu"
                    " compute_cache_misses=%llu",
                    U(graphics.hits), U(graphics.compile_attempts), U(graphics.compilations), U(graphics.translations),
                    U(graphics.compile_wall_ns / 1000), U(graphics.duplicate_compiles_avoided), U(graphics.evictions),
                    U(graphics.resident_bytes), U(graphics.peak_resident_bytes), U(compute.hits), U(compute.misses));
        uint64_t containers = 0, containerBytes = 0;
        piano_nam_air_hash_stats(&containers, &containerBytes);
        const auto keys = piano::a830::direct_shader_key_stats();
        line.append(" key_calls=%llu key_bytes_hashed=%llu key_material_bytes=%llu key_material_peak_bytes=%llu"
                    " nam_containers_hashed=%llu nam_container_bytes_hashed=%llu",
                    U(keys.calls), U(keys.bytes_hashed), U(estats::key_material_bytes()),
                    U(estats::key_material_peak_bytes()), U(containers), U(containerBytes));
    });
    emit("submit", [&](dstats::StatsLine& line) {
        line.append(" kernel_jobs=%llu command_buffers=%llu", U(estats::submit_jobs()),
                    U(gDirectDeviceState ? gDirectDeviceState->commandBuffers.load(std::memory_order_relaxed) : 0));
    });
    return total;
}

extern "C" uint64_t piano_direct_stats_dumps(void)
{
    return gDirectStatsDumps.load(std::memory_order_relaxed);
}

// One dump: the groups above, then the 10 s cadence's lines as they stand now, then the end line.
static void directStatsDump()
{
    gDirectStatsDumps.fetch_add(1, std::memory_order_relaxed);
    static os_log_t log = os_log_create("com.unixnu.piano.direct", "stats");
    const int length = piano_direct_stats_format(nullptr, 0);
    if (length <= 0)
        return;
    std::vector<char> block(size_t(length) + 1);
    piano_direct_stats_format(block.data(), block.size());
    const bool echo = gDirectDeviceState && gDirectDeviceState->statsEnabled;
    unsigned lines = 0;
    for (char* line = block.data(); *line;) {
        char* end = std::strchr(line, '\n');
        if (end)
            *end = '\0';
        os_log(log, "%{public}s", line);
        if (echo)
            std::fprintf(stderr, "%s\n", line);
        ++lines;
        if (!end)
            break;
        line = end + 1;
    }
    if (gDirectDeviceState && gDirectDeviceState->backend && gDirectDeviceState->backend->render)
        directLogBatchStatsLines(render::unwrap(gDirectDeviceState->backend->render), log);
    char proc[64];
    dstats::stats_token(proc, sizeof(proc), getprogname(), "unknown");
    os_log(log, "direct_stats v=%u pid=%d proc=%{public}s group=end lines=%u", directStatsVersion, getpid(), proc, lines);
    if (echo)
        std::fprintf(stderr, "direct_stats v=%u pid=%d proc=%s group=end lines=%u\n", directStatsVersion, getpid(), proc,
                     lines);
}

// Once per process, when the device opens: `notifyutil -p com.unixnu.piano.direct.stats` (or
// notify_post) makes every process with the driver loaded print its block once.
static void directStatsStart()
{
    gDirectStatsOpenedAt.store(mach_absolute_time(), std::memory_order_relaxed);
    static dispatch_queue_t queue = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.stats",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    int token = 0;
    const uint32_t status = notify_register_dispatch(directStatsNotification, &token, queue, ^(int) { directStatsDump(); });
    if (status != NOTIFY_STATUS_OK)
        std::fprintf(stderr, "native-metal direct: statistics notification unavailable (%u)\n", status);
}
