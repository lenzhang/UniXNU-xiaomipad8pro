/* SPDX-License-Identifier: MIT */
#include "DirectFailureAccounting.hpp"

#include <array>
#include <atomic>
#include <cstring>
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
};

static_assert(sizeof(kReasonNames) / sizeof(kReasonNames[0]) == kFailureReasonCount);

struct AccountingState {
    std::array<std::atomic<uint64_t>, kFailureReasonCount> counts{};
    std::atomic<uint64_t> total_events{0};
    std::atomic<uint64_t> last_summary_total{0};
    std::atomic<uint64_t> last_summary_ns{0};
    std::atomic<FailureClockFn> clock_hook{nullptr};
    std::atomic<FailureLogSinkFn> sink_hook{nullptr};
};

// Process-lifetime singleton with trivial atomics; explicitly marked no_destroy
// so exit-time teardown can never race worker threads logging Direct failures.
[[clang::no_destroy]] AccountingState gAccounting;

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
    if (auto *sink = gAccounting.sink_hook.load(std::memory_order_acquire))
        sink(FailureLogEvent{false, true, FailureReason::count, snap_total, line});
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
    } else if (contains_ci(clean, "ray") || contains_ci(clean, "intersection")) {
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

    const uint64_t count = gAccounting.counts[idx].fetch_add(1, std::memory_order_relaxed) + 1;
    gAccounting.total_events.fetch_add(1, std::memory_order_acq_rel);

    // The increment elects the first caller. A separate flag could let a
    // later caller publish its own detail and count in the first FAULT.
    if (count == 1) {
        char clean[256];
        copy_sanitized(clean, sizeof(clean), detail);
        char line[384];
        if (clean[0] != '\0') {
            std::snprintf(line, sizeof(line), "direct-failure first reason=%s count=%llu %s",
                          kReasonNames[idx], static_cast<unsigned long long>(count), clean);
        } else {
            std::snprintf(line, sizeof(line), "direct-failure first reason=%s count=%llu",
                          kReasonNames[idx], static_cast<unsigned long long>(count));
        }
        os_log_fault(gFailureLog, "%{public}s", line);
        if (auto *sink = gAccounting.sink_hook.load(std::memory_order_acquire))
            sink(FailureLogEvent{true, false, reason, count, line});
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
}

} // namespace piano::direct
