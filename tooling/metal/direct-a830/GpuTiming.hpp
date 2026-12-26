/* SPDX-License-Identifier: MIT */
#pragma once

#include "WordStream.hpp"
#include "pm4.hpp"
#include <IOKit/IOReturn.h>
#include <atomic>
#include <cstdio>
#include <map>
#include <optional>

namespace piano::a830::detail::timing {

unsigned mode();
constexpr uint64_t counter_frequency = 19'200'000;
constexpr uint64_t counter_period = UINT64_C(1) << 48;
uint64_t counter_delta(uint64_t begin, uint64_t end);
// The host mock models the same always-on clock without changing its IB decoder.
uint64_t mock_counter_now();
double mach_seconds(uint64_t ticks);
struct ClockSample {
    uint64_t mach = 0, gpu = 0;
};
IOReturn sample_clock(Transport&, ClockSample&);
// The frontend serializes its per-device cache. Explicit Metal timestamp
// sampling continues to use sample_clock() for a fresh pair.
class ClockCorrelation {
public:
    static constexpr double max_age_seconds = 0.050;
    struct Stats {
        uint64_t hits = 0, refreshes = 0, queries = 0;
    };

    // Age uses continuous Mach ticks, so sleep expires the pair too.
    IOReturn get(Transport& transport, uint64_t continuous_now, ClockSample& pair);
    Stats stats() const noexcept { return stats_; }

private:
    ClockSample pair_{};
    uint64_t sampled_at_ = 0;
    Stats stats_{};
};

double correlated_seconds(ClockSample, uint64_t gpu_tick);

// Always-on Metal endpoints are independent of the opt-in profiler below.
// The profiler's packets and sample layout stay unchanged; endpoint
// instrumentation adds its own begin/end samples and completion ordering.
constexpr size_t start_sample_words = 4, endpoint_words = 12, boundary_words = 11, stage_split_words = 7;
bool instrument_endpoints(GpuRange samples, std::span<const uint32_t> primary,
                          std::span<const uint32_t> preamble, size_t max_words,
                          std::vector<uint32_t>& output, std::span<const size_t> boundaries = {});
// The same stamps for a render primary, which is written in place: the begin sample (samples + 0) after its
// thread selection and the end sample (samples + 8) as its last words. A stage split (render pass
// stage-boundary sampling, W-157) is a third sample (samples + 16) after a completion barrier.
void append_start_sample(WordStream& words);
void append_stage_split(WordStream& words);
void append_end_sample(WordStream& words);
// Gives the finished stream its sample addresses; `start` and `stage_split` are where those were appended.
void bind_samples(WordStream& words, size_t start, std::optional<size_t> stage_split, uint64_t samples);

struct SubmitTiming {
    struct Ticks { uint64_t begin, end; };
    std::array<Ticks, max_compute_depth> ticks{};
    unsigned active = 0;
    uint64_t host_end = 0;
    std::atomic<bool> completed{false};
};
struct SubmissionTimes {
    uint64_t begin, end, host_end;
    // A chunk of a render pass sampled at its vertex/fragment boundaries (W-157): where its vertex
    // work ended and its fragment work began. A binned chunk: both are the stamp after its binning
    // pass drained. A chunk with draws and no binning: they interleave over the chunk (its end and
    // begin). A drawless chunk: fragment work only.
    std::optional<uint64_t> vertex_end{}, fragment_begin{};
};
struct TimedSubmission {
    Fence fence;
    std::shared_ptr<SubmitTiming> timing;
    unsigned logical = 0;
    std::optional<SubmissionTimes> retired;

    explicit operator bool() const noexcept { return bool(timing) || retired.has_value(); }
};

// A timed fence keeps its endpoint record alive after the engine ring slot is
// recycled. The engine publishes values only after verified fence retirement.
TimedSubmission submit(Engine&, std::span<const Engine::Batch::Dispatch>,
                       std::span<const Engine::Batch::Blit>, size_t first_dispatch,
                       std::span<const size_t> logical_starts = {});
std::optional<SubmissionTimes> timestamps(const TimedSubmission&);

struct EndpointRecords {
    TimedSubmission first, last;
    // Stage-sampled render chunks: the latest vertex end and the earliest fragment begin.
    bool staged = false;
    std::optional<uint64_t> vertex_end, fragment_begin;

    void append(const TimedSubmission& submission) noexcept
    {
        if (!submission || (submission.timing && !(submission.timing->active & (1u << submission.logical))))
            return;
        if (!first)
            first = submission;
        last = submission;
        if (const auto& times = submission.retired; times && (times->vertex_end || times->fragment_begin)) {
            staged = true;
            if (times->vertex_end)
                vertex_end = times->vertex_end;
            if (times->fragment_begin && !fragment_begin)
                fragment_begin = times->fragment_begin;
        }
    }
};

// A worker binds the active Metal buffer while executing synchronous tasks.
class Scope {
public:
    explicit Scope(EndpointRecords&) noexcept;
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    EndpointRecords* previous;
};
void record(const TimedSubmission&) noexcept;


struct Shader {
    uint64_t hash;
    uint32_t units, regs, shared;
    auto operator<=>(const Shader&) const = default;
};

enum class Point : uint8_t {
    start, launch, issued, boundary, idle, cche, cache, end
};

struct Batch {
    std::vector<Point> points;
    std::vector<Shader> shaders; // Physical launches, including grid slabs.
};

// Re-encode only a validated primary. On capacity exhaustion leave it untouched.
bool instrument(unsigned mode, GpuRange samples, std::span<const uint32_t> primary,
                std::span<const uint32_t> preamble, size_t max_words,
                std::vector<uint32_t>& output, Batch& batch, std::span<size_t> boundaries = {});

struct Row {
    uint64_t launches = 0, pipelined = 0, ticks = 0, drain = 0, issue = 0;
    std::vector<uint64_t> spans;
};

struct Summary {
    uint64_t ibs = 0, invalid = 0, span = 0, gap = 0, shader = 0, drain = 0;
    uint64_t cache = 0, cche = 0, cache_wait = 0, idle = 0, previous_end = 0;
    bool contiguous = false;
    std::map<Shader, Row> rows;

    void add(const Batch&, std::span<const uint64_t> ticks);
    void print(FILE*, unsigned mode, uint64_t completed, size_t limit);
};

} // namespace piano::a830::detail::timing
