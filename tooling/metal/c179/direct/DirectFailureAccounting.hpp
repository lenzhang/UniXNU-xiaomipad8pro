/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace piano::direct {

enum class FailureReason : uint32_t {
    dispatch_no_air_source = 0,
    dispatch_engine_missing,
    dispatch_size_limit,
    dispatch_variant_failed,
    dispatch_buffer_unbindable,
    dispatch_texture_unbindable,
    dispatch_sampler_unbindable,
    dispatch_indirect_unbindable,
    dispatch_validate_failed,
    selector_fallthrough,
    creation_heap_refused,
    creation_buffer_refused,
    creation_texture_refused,
    creation_accel_struct_refused,
    command_buffer_failed,
    present_failed,
    device_open_failed,
    counter_range_invalid,
    texture_span_invalid,
    count,
};

inline constexpr size_t kFailureReasonCount = static_cast<size_t>(FailureReason::count);
inline constexpr size_t kFailureKeyLimit = 64;
inline constexpr uint64_t kFailureSummaryIntervalNs = 10'000'000'000ULL;

struct FailureLogEvent {
    bool is_fault;
    bool is_summary;
    FailureReason reason;
    uint64_t count;
    const char *message;
};

using FailureClockFn = uint64_t (*)() noexcept;
using FailureLogSinkFn = void (*)(const FailureLogEvent &event) noexcept;

const char *failure_reason_name(FailureReason reason) noexcept;
const char *storage_mode_name(uint64_t storage_mode) noexcept;
const char *texture_type_name(uint64_t texture_type) noexcept;
const char *heap_type_name(uint64_t heap_type) noexcept;

void classify_variant_failure(const char *what, char *out, size_t cap) noexcept;

// Counts all refusals and logs milestones for up to kFailureKeyLimit distinct
// (reason, site, cause) keys. Command-buffer failures log their first
// occurrence at once and then, in each 10 s summary, one counted line per
// distinct key whose count moved ("direct-failure counted ... count= new="). Texture span failures log only
// the first event per key. The first of each reason uses FAULT. The
// rate-limited process summary includes events beyond the key limit.
void record_failure(FailureReason reason, const char *detail) noexcept;
// The missing-selector logger owns diagnostics for forwarded invocations.
void count_forwarded_selector() noexcept;
void maybe_log_failure_summary() noexcept;

// Heap allocations refused only because the request does not fit the heap
// (too big for the heap or no free range large enough) are normal answers,
// not failures: count them and emit at most one INFO line per 10 s.
void record_heap_full(uint64_t request, uint64_t heap_size, uint64_t largest_free) noexcept;
uint64_t heap_full_count() noexcept;

uint64_t failure_count(FailureReason reason) noexcept;
uint64_t total_failure_count() noexcept;

// Formats "direct_failures=<total>[ <reason>=<count>...]" into buf.
size_t format_failure_stats(char *buf, size_t cap) noexcept;
size_t format_iosurface_refusal_stats(char *buf, size_t cap) noexcept;
void print_failure_stats(FILE *stream) noexcept;

// Host-test hooks (nullptr restores the default monotonic clock and os_log only).
void set_failure_test_hooks(FailureClockFn clock_fn, FailureLogSinkFn sink_fn) noexcept;
void reset_failure_accounting_for_tests() noexcept;

} // namespace piano::direct
