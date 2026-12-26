/* SPDX-License-Identifier: MIT */

// Direct statistics on demand (W-103, W-104, W-107, W-108, W-109): the per-queue stage ring,
// the schedule-order and pipeline-creation counters, and the dump that a Darwin notification
// asks every process with the driver loaded for. Format and names: docs/drivers/gpu-userspace.md,
// "Direct statistics on demand". Counting is relaxed atomics; the registry mutex is taken only
// when a queue is made and by the dump.
#include "DirectStageRing.hpp"
#include "DriverStats.hpp"
#include <climits>
#include <mutex>
#include <notify.h>

namespace {
namespace dstats = piano::direct::stats;
namespace estats = piano::a830::driver_stats;

constexpr const char* directStatsNotification = "com.unixnu.piano.direct.stats";
constexpr unsigned directStatsVersion = 1;

// A command buffer's stamps and counts on their way into its queue's ring. Each stamp has one
// writer; the ring record is written once, when its completed handlers start.
struct DirectStageState {
    std::array<std::atomic<uint64_t>, dstats::stage_count> at{};
    std::atomic<uint32_t> workerJobs{0}; // jobs the device worker submitted inside this buffer's runs
    std::atomic<uint32_t> flags{0};
    uint32_t passes = 0, draws = 0; // the encoding thread, under the command buffer's lock
};

void directStageStamp(DirectStageState& stage, dstats::Stage at, uint64_t ticks) noexcept
{
    stage.at[at].store(ticks, std::memory_order_relaxed);
}

// W-247: what a shader finds behind a texture handle of an argument buffer, and what else answers with zeros without an
// error. Table and units: docs/drivers/gpu-userspace.md, group `reach`.
struct DirectReachStats {
    std::atomic<uint64_t> impliedTwin{0}, impliedMemory{0}, impliedSet{0}, impliedQueueSet{0}, impliedSurface{0};
    std::atomic<uint64_t> unreachableKernel{0}, unreachableDraw{0}, unreachableSurface{0}, unreachableSibling{0}, empty{0}, unread{0};
    std::atomic<uint64_t> argumentsDropped{0}, mipmapsSkipped{0};
};
DirectReachStats gDirectReach;
void directCount(std::atomic<uint64_t>& counter) noexcept { counter.fetch_add(1, std::memory_order_relaxed); }

struct DirectStatsQueue {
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

uint64_t directStatsRegisterQueue(const std::shared_ptr<dstats::StageRing>& ring)
{
    auto& registry = gDirectStatsRegistry;
    std::lock_guard lock(registry.mutex);
    if (registry.queues.size() >= registry.pruneAt) {
        std::erase_if(registry.queues, [](const DirectStatsQueue& entry) { return entry.ring.expired(); });
        registry.pruneAt = std::max<size_t>(16, registry.queues.size() * 2);
    }
    registry.queues.push_back({ring, registry.nextId + 1});
    ++registry.nextId;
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
    record.jobs = stage.workerJobs.load(std::memory_order_relaxed);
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

// Receives each finished line of a block (no newline), from the formatter's own stack buffer.
using DirectStatsSink = void (*)(void* context, const char* line, size_t length);

// The block, one line per group, through the end line. It never throws: a dump runs on the
// notification's queue inside WindowServer and every Metal client, and a failed allocation or
// lock there must cost the diagnostic, not the process. Lines are formatted into one fixed
// buffer; a group whose collection fails is left out and the end line says truncated=1.
// Queues are named by their per-process number only: a queue's label is the client's text
// (it can carry a user or document name) and its nonatomic setter races any reader.
static unsigned directStatsLines(DirectStatsSink sink, void* context) noexcept
{
    using U = unsigned long long;
    char proc[64];
    dstats::stats_token(proc, sizeof(proc), getprogname(), "unknown");
    const int pid = getpid();
    unsigned lines = 0;
    bool truncated = false;
    char buffer[4096];
    const auto emit = [&](const char* group, auto body) noexcept {
        dstats::StatsLine line(buffer, sizeof(buffer));
        line.append("direct_stats v=%u pid=%d proc=%s group=%s", directStatsVersion, pid, proc, group);
        try {
            body(line);
        } catch (...) {
            truncated = true;
            return;
        }
        if (line.length() < 0 || size_t(line.length()) >= sizeof(buffer)) {
            truncated = true;
            return;
        }
        sink(context, buffer, size_t(line.length()));
        ++lines;
    };

    std::vector<std::pair<uint64_t, std::shared_ptr<dstats::StageRing>>> live;
    try {
        std::lock_guard lock(gDirectStatsRegistry.mutex);
        live.reserve(gDirectStatsRegistry.queues.size());
        for (const auto& entry : gDirectStatsRegistry.queues)
            if (auto ring = entry.ring.lock())
                live.emplace_back(entry.id, std::move(ring));
    } catch (...) {
        truncated = true;
    }

    const uint64_t now = mach_absolute_time();
    const uint64_t opened = gDirectStatsOpenedAt.load(std::memory_order_relaxed);
    const double ticksToMicros = directTicksToMicros();
    emit("header", [&](dstats::StatsLine& line) {
        line.append(" dump=%llu uptime_s=%.3f queues=%llu", U(gDirectStatsDumps.load(std::memory_order_relaxed)),
                    opened && now > opened ? double(now - opened) * ticksToMicros / 1e6 : 0.0, U(live.size()));
    });
    std::vector<dstats::StageRecord> records;
    for (const auto& [id, ring] : live) {
        emit("queue", [&](dstats::StatsLine& line) {
            records.clear();
            const uint64_t recorded = ring->snapshot(records);
            line.append(" queue=%llu", U(id));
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
    emit("texture_transfer", [&](dstats::StatsLine& line) {
        const auto t = render::texture_transfer_stats();
        line.append(" uploads_direct=%llu uploads_staged_busy=%llu uploads_staged_ubwc=%llu uploads_waited=%llu"
                    " upload_bytes_direct=%llu upload_bytes_staged=%llu readbacks_cpu=%llu readbacks_waited=%llu"
                    " readbacks_gpu=%llu readback_bytes=%llu gpu_copies=%llu gpu_copy_blits=%llu gpu_copy_bytes=%llu"
                    " cpu_copies_wide_samples=%llu cpu_copies_unaligned=%llu cpu_copy_bytes=%llu cpu_upload_us=%llu"
                    " cpu_staging_us=%llu cpu_readback_us=%llu cpu_copy_us=%llu uploads_staging_refused=%llu uploads_joined=%llu",
                    U(t.uploads_direct), U(t.uploads_staged_busy), U(t.uploads_staged_ubwc), U(t.uploads_waited),
                    U(t.upload_bytes_direct), U(t.upload_bytes_staged), U(t.readbacks_cpu), U(t.readbacks_waited),
                    U(t.readbacks_gpu), U(t.readback_bytes), U(t.gpu_copies), U(t.gpu_copy_blits),
                    U(t.gpu_copy_bytes), U(t.cpu_copies_wide_samples), U(t.cpu_copies_unaligned),
                    U(t.cpu_copy_bytes), U(t.cpu_upload_us), U(t.cpu_staging_us), U(t.cpu_readback_us),
                    U(t.cpu_copy_us), U(t.uploads_staging_refused), U(t.uploads_joined));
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
        line.append(" render_cache_hits=%llu render_compiled=%llu render_translated=%llu compute_cache_hits=%llu"
                    " compute_cache_misses=%llu",
                    U(graphics.hits), U(graphics.compilations), U(graphics.translations), U(compute.hits),
                    U(compute.misses));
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
    emit("reach", [&](dstats::StatsLine& line) {
        const auto& r = gDirectReach;
        const auto get = [](const std::atomic<uint64_t>& value) { return U(value.load(std::memory_order_relaxed)); };
        line.append(" implied_twin=%llu implied_memory=%llu implied_set=%llu implied_queue_set=%llu implied_surface=%llu"
                    " unreachable_kernel=%llu unreachable_draw=%llu unreachable_surface=%llu unreachable_sibling=%llu empty=%llu unread=%llu"
                    " unbound_kernel_texture=%llu unbound_draw_texture=%llu unbound_draw_buffer=%llu"
                    " arguments_dropped=%llu mipmaps_skipped=%llu",
                    get(r.impliedTwin), get(r.impliedMemory), get(r.impliedSet), get(r.impliedQueueSet), get(r.impliedSurface),
                    get(r.unreachableKernel), get(r.unreachableDraw), get(r.unreachableSurface), get(r.unreachableSibling), get(r.empty), get(r.unread),
                    U(estats::zero_reads(estats::ZeroRead::kernel_texture)), U(estats::zero_reads(estats::ZeroRead::draw_texture)),
                    U(estats::zero_reads(estats::ZeroRead::draw_buffer)), get(r.argumentsDropped), get(r.mipmapsSkipped));
    });
    const unsigned groupLines = lines;
    emit("end", [&](dstats::StatsLine& line) { line.append(" lines=%u truncated=%u", groupLines, unsigned(truncated)); });
    return lines;
}

namespace {
struct DirectStatsText {
    char* out;
    size_t size;
    size_t total;
};

void directStatsCopyLine(void* context, const char* line, size_t length)
{
    auto& text = *static_cast<DirectStatsText*>(context);
    if (text.out && text.total < text.size)
        std::snprintf(text.out + text.total, text.size - text.total, "%s\n", line);
    text.total += length + 1;
}

struct DirectStatsLog {
    os_log_t log;
    bool echo;
};

void directStatsLogLine(void* context, const char* line, size_t)
{
    const auto& sink = *static_cast<const DirectStatsLog*>(context);
    os_log(sink.log, "%{public}s", line);
    if (sink.echo)
        std::fprintf(stderr, "%s\n", line);
}
} // namespace

// The block as text, '\n' after each line; snprintf's return convention.
extern "C" int piano_direct_stats_format(char* out, size_t size)
{
    DirectStatsText text{out, size, 0};
    directStatsLines(directStatsCopyLine, &text);
    return int(std::min<size_t>(text.total, INT_MAX));
}

extern "C" uint64_t piano_direct_stats_dumps(void)
{
    return gDirectStatsDumps.load(std::memory_order_relaxed);
}

// One dump: the block, logged line by line as it is formatted (nothing to allocate for the
// block), then the 10 s cadence's lines as they stand now. Nothing escapes into libdispatch.
static void directStatsDump() noexcept
{
    gDirectStatsDumps.fetch_add(1, std::memory_order_relaxed);
    static os_log_t log = os_log_create("com.unixnu.piano.direct", "stats");
    DirectStatsLog sink{log, gDirectDeviceState && gDirectDeviceState->statsEnabled};
    directStatsLines(directStatsLogLine, &sink);
    try {
        if (gDirectDeviceState && gDirectDeviceState->backend && gDirectDeviceState->backend->render)
            directLogBatchStatsLines(render::unwrap(gDirectDeviceState->backend->render), log);
    } catch (...) {
    }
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
