/* SPDX-License-Identifier: MIT */
#include "DirectFailureAccounting.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <os/lock.h>
#include <os/log.h>
#include <time.h>

namespace piano::direct {
namespace {

constexpr const char *kReasonNames[kFailureReasonCount] = {
    "dispatch_no_air_source",
    "dispatch_engine_missing",
    "dispatch_size_limit",
    "dispatch_variant_failed",
    "dispatch_buffer_unbindable",
    "dispatch_texture_unbindable",
    "dispatch_sampler_unbindable",
    "dispatch_indirect_unbindable",
    "dispatch_validate_failed",
    "selector_fallthrough",
    "creation_heap_refused",
    "creation_buffer_refused",
    "creation_texture_refused",
    "creation_accel_struct_refused",
    "command_buffer_failed",
    "present_failed",
    "device_open_failed",
    "counter_range_invalid",
    "texture_span_invalid",
};

static_assert(sizeof(kReasonNames) / sizeof(kReasonNames[0]) == kFailureReasonCount);

struct FailureKey {
    FailureReason reason = FailureReason::count;
    char site[128]{};
    char cause[512]{};
    uint64_t count = 0;
    uint64_t reported = 0;  // count at this key's last counted line (command-buffer failures)
    char first[256]{};      // the first occurrence's detail, verbatim
};

struct IOSurfaceRefusals {
    char fourcc[5]{};
    uint64_t count = 0;
};

struct AccountingState {
    std::array<std::atomic<uint64_t>, kFailureReasonCount> counts{};
    std::atomic<uint64_t> total_events{0};
    std::atomic<uint64_t> last_summary_total{0};
    std::atomic<uint64_t> last_summary_ns{0};
    std::atomic<FailureClockFn> clock_hook{nullptr};
    std::atomic<FailureLogSinkFn> sink_hook{nullptr};
    os_unfair_lock key_lock = OS_UNFAIR_LOCK_INIT;
    std::array<FailureKey, kFailureKeyLimit> keys{};
    std::array<IOSurfaceRefusals, kFailureKeyLimit> surfaces{};
    uint64_t surface_overflow = 0;
    bool report_surfaces_at_exit = false;
};

// Process-lifetime singleton with trivial atomics; explicitly marked no_destroy
// so exit-time teardown can never race worker threads logging Direct failures.
[[clang::no_destroy]] AccountingState gAccounting;

constexpr uint64_t kHeapFullLogIntervalNs = 10'000'000'000ULL;

struct HeapFullState {
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    uint64_t count = 0;
    uint64_t last_log_ns = 0;
    uint64_t largest_req = 0;
    uint64_t heap_size = 0;
    uint64_t largest_free = 0;
};

[[clang::no_destroy]] HeapFullState gHeapFull;
[[clang::no_destroy]] os_log_t const gHeapFullLog = os_log_create("com.unixnu.piano.direct", "heap");

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<FailureClockFn>::is_always_lock_free);
static_assert(std::atomic<FailureLogSinkFn>::is_always_lock_free);

// Create the process-lifetime handle at load time, outside the counting path.
[[clang::no_destroy]] os_log_t const gFailureLog = os_log_create("com.unixnu.piano.direct", "failure");

uint64_t monotonic_now_ns() noexcept
{
    if (auto *hook = gAccounting.clock_hook.load(std::memory_order_acquire))
        return hook();
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void copy_sanitized(char *dst, size_t cap, const char *src) noexcept
{
    if (!dst || cap == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t out = 0;
    for (; src[out] != '\0' && out + 1 < cap; ++out) {
        const unsigned char c = static_cast<unsigned char>(src[out]);
        dst[out] = (c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c);
    }
    dst[out] = '\0';
}

const char* field(const char* line, const char* name) noexcept
{
    const size_t length = std::strlen(name);
    for (const char* p = line; (p = std::strstr(p, name)); p += length) {
        if ((p == line || p[-1] == ' ') && p[length] == '=')
            return p + length + 1;
    }
    return nullptr;
}

void copy_token(char* out, size_t cap, const char* token) noexcept
{
    if (!token)
        token = "";
    const size_t length = std::min(cap - 1, std::strcspn(token, " "));
    std::memcpy(out, token, length);
    out[length] = '\0';
}

bool decimal(char c) noexcept { return c >= '0' && c <= '9'; }
bool hex(char c) noexcept { return decimal(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

void normalize_cause(char* out, size_t cap, const char* cause) noexcept
{
    size_t n = 0;
    while (*cause && n + 1 < cap) {
        if (decimal(*cause)) {
            out[n++] = '#';
            if (cause[0] == '0' && (cause[1] == 'x' || cause[1] == 'X') && hex(cause[2])) {
                cause += 2;
                while (hex(*cause)) ++cause;
            } else {
                while (decimal(*cause)) ++cause;
            }
        } else {
            out[n++] = *cause++;
        }
    }
    out[n] = '\0';
}

void emit_iosurface_census() noexcept
{
    char line[2048];
    if (format_iosurface_refusal_stats(line, sizeof(line))) {
        os_log_error(gFailureLog, "%{public}s", line);
        std::fprintf(stderr, "%s\n", line);
    }
}

uint64_t count_key(FailureReason reason, const char* detail, bool& first_reason) noexcept
{
    FailureKey key{.reason = reason};
    const char* site = field(detail, "op");
    if (!site) site = field(detail, "site");
    if (!site) site = field(detail, "selector");
    copy_token(key.site, sizeof(key.site), site);
    if (const char* cause = field(detail, "cause")) {
        char token[512];
        copy_token(token, sizeof(token), cause);
        normalize_cause(key.cause, sizeof(key.cause), token);
    } else {
        const char* message = field(detail, "detail");
        if (message) {
            normalize_cause(key.cause, sizeof(key.cause), message);
        } else if (const char* category = field(detail, "class")) {
            copy_token(key.cause, sizeof(key.cause), category);
        } else if (!site) {
            normalize_cause(key.cause, sizeof(key.cause), detail);
        }
    }

    os_unfair_lock_lock(&gAccounting.key_lock);
    first_reason = gAccounting.counts[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed) == 0;
    if (reason == FailureReason::creation_texture_refused && !std::strcmp(key.site, "newTextureIOSurface")) {
        char fourcc[5];
        copy_token(fourcc, sizeof(fourcc), field(detail, "fourcc"));
        if (std::strlen(fourcc) == 4 && std::strcmp(fourcc, "____")) {
            auto* end = gAccounting.surfaces.end();
            auto* row = gAccounting.surfaces.begin();
            while (row != end && row->count && std::strcmp(row->fourcc, fourcc))
                ++row;
            if (row != end) {
                std::memcpy(row->fourcc, fourcc, sizeof(fourcc));
                ++row->count;
            } else {
                ++gAccounting.surface_overflow;
            }
            if (!gAccounting.report_surfaces_at_exit) {
                const char* stats = std::getenv("PIANO_METAL_DIRECT_STATS");
                if (stats && !std::strcmp(stats, "1"))
                    std::atexit(emit_iosurface_census);
                gAccounting.report_surfaces_at_exit = true;
            }
        }
    }
    uint64_t count = 0;
    for (auto& entry : gAccounting.keys) {
        if (!entry.count) {
            entry = key;
            copy_sanitized(entry.first, sizeof(entry.first), detail);
        } else if (entry.reason != key.reason || std::strcmp(entry.site, key.site) ||
                   std::strcmp(entry.cause, key.cause)) {
            continue;
        }
        count = ++entry.count;
        break;
    }
    os_unfair_lock_unlock(&gAccounting.key_lock);
    return count;
}

bool contains_ci(const char *haystack, const char *needle) noexcept
{
    if (!haystack || !needle || !*needle)
        return false;
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0;
        while (needle[i] && p[i]) {
            unsigned char a = static_cast<unsigned char>(p[i]);
            unsigned char b = static_cast<unsigned char>(needle[i]);
            if (a >= 'A' && a <= 'Z')
                a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b)
                break;
            ++i;
        }
        if (!needle[i])
            return true;
    }
    return false;
}

// needle as a whole word: no letter right before or after it ("ray" in "ray_intersection" and "ray query",
// not in "arrayed", which every ImageHandleClass refusal prints; conformance D04 / D05).
static bool contains_word_ci(const char *haystack, const char *needle) noexcept
{
    if (!haystack || !needle || !*needle)
        return false;
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
    for (const char *p = haystack; *p; ++p) {
        if (p != haystack && letter(p[-1]))
            continue;
        size_t i = 0;
        while (needle[i] && p[i] && lower(p[i]) == lower(needle[i]))
            ++i;
        if (!needle[i] && !letter(p[i]))
            return true;
    }
    return false;
}

void emit_summary_if_due(uint64_t now_ns) noexcept
{
    const uint64_t total = gAccounting.total_events.load(std::memory_order_acquire);
    if (total == 0)
        return;
    const uint64_t last_total = gAccounting.last_summary_total.load(std::memory_order_acquire);
    if (total == last_total)
        return;

    uint64_t prev_ns = gAccounting.last_summary_ns.load(std::memory_order_acquire);
    const uint64_t stamped = now_ns ? now_ns : 1;
    if (prev_ns == 0) {
        // Arm the 10-second rate-limit window on the first observed failure
        // (which already emitted a FAULT first-occurrence line).
        gAccounting.last_summary_ns.compare_exchange_strong(
            prev_ns, stamped, std::memory_order_acq_rel, std::memory_order_acquire);
        return;
    }
    if (stamped < prev_ns || (stamped - prev_ns) < kFailureSummaryIntervalNs)
        return;
    if (!gAccounting.last_summary_ns.compare_exchange_strong(
            prev_ns, stamped, std::memory_order_acq_rel, std::memory_order_acquire))
        return;

    uint64_t snap[kFailureReasonCount]{};
    uint64_t snap_total = 0;
    for (size_t i = 0; i < kFailureReasonCount; ++i) {
        snap[i] = gAccounting.counts[i].load(std::memory_order_acquire);
        snap_total += snap[i];
    }
    if (snap_total == 0)
        return;

    uint64_t observed_total = gAccounting.last_summary_total.load(std::memory_order_acquire);
    while (snap_total > observed_total &&
           !gAccounting.last_summary_total.compare_exchange_weak(
               observed_total, snap_total, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (snap_total <= observed_total)
        return;

    char line[1024];
    int written = std::snprintf(line, sizeof(line), "direct-failure summary total=%llu",
                                static_cast<unsigned long long>(snap_total));
    size_t pos = (written > 0 && static_cast<size_t>(written) < sizeof(line))
        ? static_cast<size_t>(written)
        : sizeof(line) - 1;
    for (size_t i = 0; i < kFailureReasonCount && pos + 1 < sizeof(line); ++i) {
        if (!snap[i])
            continue;
        const int n = std::snprintf(line + pos, sizeof(line) - pos, " %s=%llu",
                                    kReasonNames[i], static_cast<unsigned long long>(snap[i]));
        if (n <= 0)
            break;
        pos = (static_cast<size_t>(n) < sizeof(line) - pos) ? (pos + static_cast<size_t>(n)) : (sizeof(line) - 1);
    }

    os_log_error(gFailureLog, "%{public}s", line);
    std::fprintf(stderr, "%s\n", line);
    if (auto *sink = gAccounting.sink_hook.load(std::memory_order_acquire))
        sink(FailureLogEvent{false, true, FailureReason::count, snap_total, line});

    // A compositor can fail thousands of command buffers a minute with a few distinct details: each distinct one whose
    // count moved gets one counted line per summary (its first occurrence was logged at once by record_failure).
    struct Counted {
        uint64_t count, added;
        char text[256];
    };
    std::array<Counted, kFailureKeyLimit> counted;
    size_t lines = 0;
    os_unfair_lock_lock(&gAccounting.key_lock);
    for (auto& entry : gAccounting.keys) {
        if (!entry.count)
            break;
        if (entry.reason != FailureReason::command_buffer_failed || entry.count == entry.reported)
            continue;
        auto& out = counted[lines++];
        out = {entry.count, entry.count - entry.reported, {}};
        std::snprintf(out.text, sizeof(out.text), "%s", entry.first);
        entry.reported = entry.count;
    }
    os_unfair_lock_unlock(&gAccounting.key_lock);
    for (size_t i = 0; i < lines; ++i) {
        char counted_line[768];
        std::snprintf(counted_line, sizeof(counted_line), "direct-failure counted reason=%s count=%llu new=%llu %s",
                      kReasonNames[static_cast<size_t>(FailureReason::command_buffer_failed)],
                      static_cast<unsigned long long>(counted[i].count),
                      static_cast<unsigned long long>(counted[i].added), counted[i].text);
        os_log_error(gFailureLog, "%{public}s", counted_line);
        std::fprintf(stderr, "%s\n", counted_line);
        if (auto *sink = gAccounting.sink_hook.load(std::memory_order_acquire))
            sink(FailureLogEvent{false, false, FailureReason::command_buffer_failed, counted[i].count, counted_line});
    }
}

} // namespace

const char *failure_reason_name(FailureReason reason) noexcept
{
    const auto idx = static_cast<size_t>(reason);
    return idx < kFailureReasonCount ? kReasonNames[idx] : "unknown";
}

const char *storage_mode_name(uint64_t storage_mode) noexcept
{
    switch (storage_mode) {
    case 0: return "shared";
    case 1: return "managed";
    case 2: return "private";
    case 3: return "memoryless";
    default: return "unknown";
    }
}

const char *texture_type_name(uint64_t texture_type) noexcept
{
    switch (texture_type) {
    case 0: return "1d";
    case 1: return "1d_array";
    case 2: return "2d";
    case 3: return "2d_array";
    case 4: return "2d_msaa";
    case 5: return "cube";
    case 6: return "cube_array";
    case 7: return "3d";
    case 8: return "2d_msaa_array";
    case 9: return "texture_buffer";
    default: return "unknown";
    }
}

const char *heap_type_name(uint64_t heap_type) noexcept
{
    switch (heap_type) {
    case 0: return "automatic";
    case 1: return "placement";
    case 2: return "sparse";
    default: return "unknown";
    }
}

void classify_variant_failure(const char *what, char *out, size_t cap) noexcept
{
    if (!out || cap == 0)
        return;
    char clean[200];
    copy_sanitized(clean, sizeof(clean), (what && *what) ? what : "unknown");

    const char *cls = "compiler_error";
    const char *feat = "unknown";
    char feat_buf[64]{};

    if (const char *addr = std::strstr(clean, "AddressSpace(")) {
        cls = "air_address_space";
        size_t len = 0;
        while (addr[len] && addr[len] != ')' && len + 2 < sizeof(feat_buf))
            ++len;
        if (addr[len] == ')')
            ++len;
        std::memcpy(feat_buf, addr, len);
        feat_buf[len] = '\0';
        feat = feat_buf;
    } else if (contains_ci(clean, "panicked")) {
        cls = "air_translator_panic";
        feat = "translator_panic";
    } else if (contains_ci(clean, "outside the direct") || contains_ci(clean, "outside the compute")) {
        cls = "direct_abi_unsupported";
        if (contains_ci(clean, "descriptor array"))
            feat = "descriptor_array";
        else if (contains_ci(clean, "non-2d") || contains_ci(clean, "depth view"))
            feat = "non_2d_or_depth_texture";
        else if (contains_ci(clean, "depth comparison"))
            feat = "depth_compare";
        else if (contains_ci(clean, "sampler"))
            feat = "compute_sampler";
        else if (contains_ci(clean, "descriptor"))
            feat = "descriptor_source";
        else
            feat = "direct_resources";
    } else if (contains_ci(clean, "sampler")) {
        cls = "direct_abi_unsupported";
        feat = "compute_sampler";
    } else if (contains_ci(clean, "slot") && contains_ci(clean, "out of range")) {
        cls = "slot_out_of_range";
        feat = "binding_slot";
    } else if (contains_ci(clean, "function constant")) {
        cls = "function_constant";
        feat = "function_constants";
    } else if (contains_ci(clean, "imageblock")) {
        cls = "air_feature_unsupported";
        feat = "imageblock";
    } else if (contains_ci(clean, "simdgroup") || contains_ci(clean, "matrix")) {
        cls = "air_feature_unsupported";
        feat = "simdgroup_matrix";
    } else if (contains_ci(clean, "mesh") || contains_ci(clean, "tile")) {
        cls = "air_feature_unsupported";
        feat = "mesh_or_tile";
    } else if (contains_word_ci(clean, "ray") || contains_ci(clean, "raytrac") || contains_ci(clean, "intersection")) {
        cls = "air_feature_unsupported";
        feat = "ray_intersection";
    } else if (contains_ci(clean, "archive")) {
        cls = "archive_only";
        feat = "binary_archive";
    } else if (contains_ci(clean, "threadgroup")) {
        cls = "threadgroup_limit";
        feat = "threadgroup";
    } else if (contains_ci(clean, "ir3") || contains_ci(clean, "nir") ||
               contains_ci(clean, "spir-v") || contains_ci(clean, "spirv")) {
        cls = "ir3_compiler";
        feat = "ir3_backend";
    } else if (contains_ci(clean, "not found") || contains_ci(clean, "entry point")) {
        cls = "air_entry_missing";
        feat = "entry_point";
    }

    std::snprintf(out, cap, "class=%s feature=%s detail=%s", cls, feat, clean);
}

void record_failure(FailureReason reason, const char *detail) noexcept
{
    const auto idx = static_cast<size_t>(reason);
    if (idx >= kFailureReasonCount)
        return;

    char clean[1024];
    copy_sanitized(clean, sizeof(clean), detail);
    bool fault;
    const auto key_count = count_key(reason, clean, fault);
    gAccounting.total_events.fetch_add(1, std::memory_order_acq_rel);
    // A failed command can be retired thousands of times a minute by a
    // compositor. Keep its first diagnostic, then use only the 10-second
    // counted summary; other refusal classes retain their sparse milestones.
    const bool milestone = reason != FailureReason::command_buffer_failed &&
                           (key_count == 10 || key_count == 100 || key_count == 1000 || key_count == 10000);
    if (key_count == 1 || (milestone && reason != FailureReason::texture_span_invalid)) {
        char line[1280];
        std::snprintf(line, sizeof(line), "direct-failure %s reason=%s count=%llu%s%s",
                      key_count == 1 ? "first" : "milestone", kReasonNames[idx],
                      static_cast<unsigned long long>(key_count), clean[0] ? " " : "", clean);
        if (fault)
            os_log_fault(gFailureLog, "%{public}s", line);
        else
            os_log_error(gFailureLog, "%{public}s", line);
        std::fprintf(stderr, "%s\n", line);
        if (auto *sink = gAccounting.sink_hook.load(std::memory_order_acquire))
            sink(FailureLogEvent{fault, false, reason, key_count, line});
    }

    emit_summary_if_due(monotonic_now_ns());
}

void count_forwarded_selector() noexcept
{
    constexpr auto idx = static_cast<size_t>(FailureReason::selector_fallthrough);
    gAccounting.counts[idx].fetch_add(1, std::memory_order_relaxed);
    gAccounting.total_events.fetch_add(1, std::memory_order_acq_rel);
    emit_summary_if_due(monotonic_now_ns());
}

void maybe_log_failure_summary() noexcept
{
    emit_summary_if_due(monotonic_now_ns());
}

void record_heap_full(uint64_t request, uint64_t heap_size, uint64_t largest_free) noexcept
{
    uint64_t count = 0;
    uint64_t largestReq = 0;
    uint64_t heapSize = 0;
    uint64_t largestFree = 0;
    bool emit = false;
    {
        os_unfair_lock_lock(&gHeapFull.lock);
        count = ++gHeapFull.count;
        if (!gHeapFull.largest_req || request >= gHeapFull.largest_req) {
            gHeapFull.largest_req = request;
            gHeapFull.heap_size = heap_size;
            gHeapFull.largest_free = largest_free;
        }
        const uint64_t now = monotonic_now_ns();
        const uint64_t stamped = now ? now : 1;
        if (!gHeapFull.last_log_ns ||
            (stamped >= gHeapFull.last_log_ns &&
             stamped - gHeapFull.last_log_ns >= kHeapFullLogIntervalNs) ||
            stamped < gHeapFull.last_log_ns) {
            emit = true;
            largestReq = gHeapFull.largest_req;
            heapSize = gHeapFull.heap_size;
            largestFree = gHeapFull.largest_free;
            gHeapFull.last_log_ns = stamped;
        }
        os_unfair_lock_unlock(&gHeapFull.lock);
    }
    if (emit)
        os_log_info(gHeapFullLog,
                    "direct-heap-full count=%{public}llu largest_req=%{public}llu "
                    "heap_size=%{public}llu largest_free=%{public}llu",
                    static_cast<unsigned long long>(count),
                    static_cast<unsigned long long>(largestReq),
                    static_cast<unsigned long long>(heapSize),
                    static_cast<unsigned long long>(largestFree));
}

uint64_t heap_full_count() noexcept
{
    os_unfair_lock_lock(&gHeapFull.lock);
    const uint64_t count = gHeapFull.count;
    os_unfair_lock_unlock(&gHeapFull.lock);
    return count;
}

uint64_t failure_count(FailureReason reason) noexcept
{
    const auto idx = static_cast<size_t>(reason);
    if (idx >= kFailureReasonCount)
        return 0;
    return gAccounting.counts[idx].load(std::memory_order_acquire);
}

uint64_t total_failure_count() noexcept
{
    return gAccounting.total_events.load(std::memory_order_acquire);
}

size_t format_failure_stats(char *buf, size_t cap) noexcept
{
    if (!buf || cap == 0)
        return 0;

    uint64_t snap[kFailureReasonCount]{};
    uint64_t total = 0;
    for (size_t i = 0; i < kFailureReasonCount; ++i) {
        snap[i] = gAccounting.counts[i].load(std::memory_order_acquire);
        total += snap[i];
    }

    int written = std::snprintf(buf, cap, "direct_failures=%llu",
                                static_cast<unsigned long long>(total));
    size_t pos = (written > 0 && static_cast<size_t>(written) < cap)
        ? static_cast<size_t>(written)
        : (cap - 1);
    for (size_t i = 0; i < kFailureReasonCount && pos + 1 < cap; ++i) {
        if (!snap[i])
            continue;
        const int n = std::snprintf(buf + pos, cap - pos, " %s=%llu",
                                    kReasonNames[i], static_cast<unsigned long long>(snap[i]));
        if (n <= 0)
            break;
        pos = (static_cast<size_t>(n) < cap - pos) ? (pos + static_cast<size_t>(n)) : (cap - 1);
    }
    return pos;
}

void print_failure_stats(FILE *stream) noexcept
{
    if (!stream)
        return;
    char buf[1024];
    format_failure_stats(buf, sizeof(buf));
    std::fprintf(stream, "native-metal direct-failures: %s\n", buf);
}

size_t format_iosurface_refusal_stats(char *buf, size_t cap) noexcept
{
    if (!buf || !cap)
        return 0;
    os_unfair_lock_lock(&gAccounting.key_lock);
    size_t used = 0;
    if (gAccounting.surfaces.front().count) {
        const auto append = [&](const char* format, auto... args) {
            const auto n = std::snprintf(buf + used, cap - used, format, args...);
            if (n > 0)
                used += std::min(size_t(n), cap - used - 1);
        };
        append("%s", "iosurface-formats-refused:");
        for (const auto& row : gAccounting.surfaces) {
            if (!row.count) break;
            append(" %s=%llu", row.fourcc, static_cast<unsigned long long>(row.count));
        }
        if (gAccounting.surface_overflow)
            append(" overflow=%llu", static_cast<unsigned long long>(gAccounting.surface_overflow));
    } else {
        buf[0] = '\0';
    }
    os_unfair_lock_unlock(&gAccounting.key_lock);
    return used;
}

void set_failure_test_hooks(FailureClockFn clock_fn, FailureLogSinkFn sink_fn) noexcept
{
    gAccounting.clock_hook.store(clock_fn, std::memory_order_release);
    gAccounting.sink_hook.store(sink_fn, std::memory_order_release);
}

void reset_failure_accounting_for_tests() noexcept
{
    for (size_t i = 0; i < kFailureReasonCount; ++i) {
        gAccounting.counts[i].store(0, std::memory_order_release);
    }
    gAccounting.total_events.store(0, std::memory_order_release);
    gAccounting.last_summary_total.store(0, std::memory_order_release);
    gAccounting.last_summary_ns.store(0, std::memory_order_release);
    os_unfair_lock_lock(&gAccounting.key_lock);
    gAccounting.keys = {};
    gAccounting.surfaces = {};
    gAccounting.surface_overflow = 0;
    os_unfair_lock_unlock(&gAccounting.key_lock);
    os_unfair_lock_lock(&gHeapFull.lock);
    gHeapFull.count = 0;
    gHeapFull.last_log_ns = 0;
    gHeapFull.largest_req = 0;
    gHeapFull.heap_size = 0;
    gHeapFull.largest_free = 0;
    os_unfair_lock_unlock(&gHeapFull.lock);
}

} // namespace piano::direct
