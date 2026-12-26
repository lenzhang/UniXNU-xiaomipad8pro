/* SPDX-License-Identifier: MIT */
#include "GpuTiming.hpp"
#include "PianoGpuInputs.h"
#include "mock.hpp"
#include "spirv_file.hpp"
#include "RegisterPack.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::detail;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

static void packets()
{
    const auto preamble = build_preamble();
    // A minimal primary with a pipeline pair and a Turnip dependency.
    // The end-to-end test below also uses the full dispatch encoder.
    const std::vector<uint32_t> primary{
        pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), 0, 1, uint32_t(preamble.size()),
        pm4_pkt7_hdr(CP_EXEC_CS, 4), 0, 1, 1, 1,
        pm4_pkt7_hdr(CP_EXEC_CS, 4), 0, 2, 1, 1,
        pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_CCHE_INVALIDATE, 0),
        pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0),
        pm4_pkt7_hdr(CP_EXEC_CS_INDIRECT, 4), 0, 64, 2, 0,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 1), CACHE_FLUSH7,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 4), CACHE_CLEAN | CP_EVENT_WRITE7_0_WRITE_ENABLED, 0, 3, 1};
    constexpr GpuRange memory{0x12fffffff8ull, 4096};
    timing::Batch batch;
    batch.shaders.resize(3);
    auto result = primary;
    CHECK(!timing::instrument(0, memory, primary, preamble, 4096, result, batch));
    CHECK(result == primary && batch.points.empty());
    for (unsigned mode : {1, 2}) {
        CHECK(timing::instrument(mode, memory, primary, preamble, 4096, result, batch));
        std::span<const uint32_t> stream(result);
        std::vector<Packet> decoded;
        while (!stream.empty())
            CHECK(read_packet(stream, decoded.emplace_back()));
        CHECK(decoded.front().id == CP_THREAD_CONTROL && decoded[1].id == CP_REG_TO_MEM);
        CHECK(decoded.back().id == CP_WAIT_MEM_WRITES);
        size_t reads = 0, waits = 0, launches = 0, cche = 0;
        for (size_t i = 0; i < decoded.size(); ++i) {
            const auto& p = decoded[i];
            if (p.register_write)
                continue;
            if (p.id == CP_REG_TO_MEM) {
                CHECK(p.payload.size() == 3 && p.payload[0] == (0x08e7u | (2u << 18) | (1u << 30)));
                CHECK((p.payload[1] | (uint64_t(p.payload[2]) << 32)) == memory.address + 8 * reads);
                ++reads;
            } else if (p.id == CP_WAIT_FOR_IDLE) {
                CHECK(decoded.at(i - 1).id == CP_REG_TO_MEM);
                CHECK(decoded.at(i + 1).id == CP_BARRIER && decoded.at(i + 1).payload.size() == 1);
                CHECK(decoded.at(i + 1).payload[0] == 1 && decoded.at(i + 2).id == CP_REG_TO_MEM);
                ++waits;
            } else if (p.id == CP_EXEC_CS || p.id == CP_EXEC_CS_INDIRECT) {
                CHECK(decoded.at(i - 1).id == CP_REG_TO_MEM && decoded.at(i + 1).id == CP_REG_TO_MEM);
                if (mode == 2 || launches == 0)
                    CHECK((decoded.at(i + 2).id == CP_WAIT_FOR_IDLE) == (mode == 2));
                ++launches;
            } else if (p.id == CP_CCHE_INVALIDATE) {
                CHECK(decoded.at(i - 1).id == CP_REG_TO_MEM && decoded.at(i + 1).id == CP_REG_TO_MEM);
                ++cche;
            }
        }
        CHECK(reads == batch.points.size() && cche == 1 && launches == 3);
        CHECK(waits == (mode == 1 ? 6 : 8));
        const auto total = result.size();
        CHECK(timing::instrument(mode, {memory.address, reads * 8}, primary, preamble, total, result, batch));
        CHECK(!timing::instrument(mode, {memory.address, reads * 8 - 1}, primary, preamble, total, result, batch));
        CHECK(!timing::instrument(mode, {memory.address + 4, 4096}, primary, preamble, total, result, batch));
        CHECK(!timing::instrument(mode, memory, primary, preamble, total - 1, result, batch));
    }
}

static void endpoints()
{
    const auto preamble = build_preamble();
    const std::vector<uint32_t> primary{
        pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), 0, 1, uint32_t(preamble.size()),
        pm4_pkt7_hdr(CP_EXEC_CS, 4), 0, 1, 1, 1,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 1), CACHE_FLUSH7,
        pm4_pkt7_hdr(CP_EVENT_WRITE7, 4), CACHE_CLEAN | CP_EVENT_WRITE7_0_WRITE_ENABLED, 0, 3, 1};
    constexpr GpuRange memory{0x120000000, 4096};
    std::vector<uint32_t> encoded;
    CHECK(timing::instrument_endpoints(memory, primary, preamble, 4096, encoded));
    std::span<const uint32_t> stream(encoded);
    std::vector<Packet> decoded;
    while (!stream.empty())
        CHECK(read_packet(stream, decoded.emplace_back()));
    CHECK(decoded.size() >= 6 && decoded.front().id == CP_THREAD_CONTROL);
    CHECK(decoded[1].id == CP_REG_TO_MEM && decoded[decoded.size() - 2].id == CP_REG_TO_MEM);
    CHECK(decoded.back().id == CP_WAIT_MEM_WRITES);
    CHECK(decoded.at(decoded.size() - 4).id == CP_WAIT_FOR_IDLE);
    const auto& barrier = decoded.at(decoded.size() - 3);
    CHECK(barrier.id == CP_BARRIER && barrier.payload.size() == 1 && barrier.payload[0] == 1);
    CHECK(decoded.at(decoded.size() - 5).id == CP_EVENT_WRITE7);
    for (unsigned i = 0; i < 2; ++i) {
        const auto& sample = decoded[i ? decoded.size() - 2 : 1];
        CHECK(sample.payload.size() == 3 && sample.payload[0] == 0x400808e7u);
        CHECK((sample.payload[1] | (uint64_t(sample.payload[2]) << 32)) == memory.address + 8 * i);
    }
    const auto total = encoded.size();
    CHECK(!timing::instrument_endpoints(memory, primary, preamble, total - 1, encoded));
    CHECK(encoded.empty());
    CHECK(!timing::instrument_endpoints({memory.address, 15}, primary, preamble, 4096, encoded));
    CHECK(!timing::instrument_endpoints({memory.address + 4, 16}, primary, preamble, 4096, encoded));

    // A render primary is written in place with the same stamps, the begin sample after its thread selection.
    // A stage split (render stage-boundary sampling) stamps the third sample after a completion barrier; begin
    // and end keep their samples and sequence. The addresses are bound when the stream is finished.
    const auto in_place = [&](std::optional<size_t> split) {
        HeapWords words;
        words.append(std::span(encoded).first(2));
        const auto start = words.size();
        timing::append_start_sample(words);
        const auto body = std::span(encoded).subspan(2 + timing::start_sample_words,
                                                     encoded.size() - timing::endpoint_words - 2);
        const auto before = split.value_or(body.size());
        words.append(body.first(before));
        std::optional<size_t> at;
        if (split) {
            at = words.size();
            timing::append_stage_split(words);
            words.append(body.subspan(before));
        }
        timing::append_end_sample(words);
        timing::bind_samples(words, start, at, memory.address);
        return words.take();
    };
    CHECK(timing::instrument_endpoints(memory, primary, preamble, 4096, encoded));
    CHECK(in_place({}) == encoded);
    const size_t split_at = 9; // after the launch
    const auto split_words = in_place(split_at);
    CHECK(split_words.size() == total + timing::stage_split_words);
    stream = split_words;
    decoded.clear();
    while (!stream.empty())
        CHECK(read_packet(stream, decoded.emplace_back()));
    size_t exec = 0;
    while (exec < decoded.size() && decoded[exec].id != CP_EXEC_CS)
        ++exec;
    CHECK(exec + 4 < decoded.size());
    CHECK(decoded[exec + 1].id == CP_WAIT_FOR_IDLE && decoded[exec + 2].id == CP_BARRIER &&
          decoded[exec + 2].payload.size() == 1 && decoded[exec + 2].payload[0] == 1);
    const auto& split = decoded[exec + 3];
    CHECK(split.id == CP_REG_TO_MEM && split.payload.size() == 3 && split.payload[0] == 0x400808e7u &&
          (split.payload[1] | (uint64_t(split.payload[2]) << 32)) == memory.address + 16);
    CHECK(decoded[exec + 4].id == CP_EVENT_WRITE7);
    const auto& last = decoded[decoded.size() - 2];
    CHECK((last.payload[1] | (uint64_t(last.payload[2]) << 32)) == memory.address + 8);

    // Endpoint wrapping preserves every profiler packet and sample, adding
    // its two independent destinations and their ordering packets.
    timing::Batch profile;
    profile.shaders.resize(1);
    std::vector<uint32_t> profiled;
    constexpr GpuRange profileMemory{memory.address + 4096, 4096};
    CHECK(timing::instrument(1, profileMemory, primary, preamble, 4096, profiled, profile));
    CHECK(timing::instrument_endpoints(memory, profiled, preamble, 4096, encoded));
    stream = encoded;
    decoded.clear();
    while (!stream.empty())
        CHECK(read_packet(stream, decoded.emplace_back()));
    size_t reads = 0, storeWaits = 0;
    for (const auto& packet : decoded) {
        reads += !packet.register_write && packet.id == CP_REG_TO_MEM;
        storeWaits += !packet.register_write && packet.id == CP_WAIT_MEM_WRITES;
    }
    CHECK(reads == profile.points.size() + 2 && storeWaits == 2);
    CHECK(decoded.front().id == CP_THREAD_CONTROL && decoded[1].id == CP_REG_TO_MEM);
    CHECK(decoded[decoded.size() - 2].id == CP_REG_TO_MEM && decoded.back().id == CP_WAIT_MEM_WRITES);
}

static void timed_submissions(std::span<const uint32_t> spirv)
{
    Engine engine(make_mock(), {UINT64_C(0x101000000), 128 << 20});
    auto pipeline = engine.compile(spirv);
    Engine::Batch batch;
    batch.dispatches.push_back({.pipeline = pipeline, .groups = {1, 1, 1}});
    for (unsigned i = 0; i < 3; ++i)
        batch.dispatches.front().bindings.push_back({i, engine.allocate(16), 0, 16});
    timing::EndpointRecords endpoints;
    static_assert(noexcept(endpoints.append(timing::TimedSubmission{})));
    std::array<timing::TimedSubmission, 3> submissions;
    for (auto& submission : submissions) {
        submission = timing::submit(engine, batch.dispatches, batch.blits, 0);
        CHECK(submission.fence && submission.timing && !timing::timestamps(submission));
        endpoints.append(submission);
    }
    CHECK(engine.wait(submissions.back().fence));
    uint64_t previous = 0;
    for (const auto& submission : submissions) {
        const auto times = timing::timestamps(submission);
        CHECK(times && times->begin && times->end && times->host_end);
        CHECK(times->begin <= times->end && times->begin >= previous);
        CHECK(timing::counter_delta(times->begin, times->end) < timing::counter_period / 2);
        previous = times->end;
    }
    const auto first = timing::timestamps(submissions.front());
    const auto last = timing::timestamps(submissions.back());
    CHECK(first && last && first->begin <= last->end && last->host_end >= first->host_end);
    CHECK(endpoints.first.timing == submissions.front().timing && endpoints.last.timing == submissions.back().timing);
    endpoints.append({});
    CHECK(endpoints.last.timing == submissions.back().timing);
    CHECK(timing::counter_frequency == 19'200'000);
    const auto tick = timing::mock_counter_now();
    CHECK(tick && timing::mock_counter_now() >= tick && timing::mach_seconds(last->host_end) > 0);
    timing::EndpointRecords ordinary;
    {
        timing::Scope capture(ordinary);
        const auto fence = engine.submit(batch);
        CHECK(ordinary.first && !timing::timestamps(ordinary.first));
        CHECK(engine.wait(fence) && timing::timestamps(ordinary.first));
    }
}

static void composed_primary(std::span<const uint32_t> spirv, unsigned mode)
{
    MockPm4Stats stats;
    std::vector<uint32_t> primary;
    stats.capture = &primary;
    const auto transport = make_counting_mock({.execute_endpoints = true,
        .timestamp_error = kIOReturnUnsupported, .timestamp_failures = 1}, stats);
    Engine engine(transport, {UINT64_C(0x101000000), 128 << 20});
    timing::ClockSample sample{1, 2};
    CHECK(timing::sample_clock(*transport, sample) == kIOReturnUnsupported);
    CHECK(!sample.mach && !sample.gpu);
    auto pipeline = engine.compile(spirv);
    Engine::Batch batch;
    batch.dispatches.push_back({.pipeline = pipeline, .groups = {1, 1, 1}});
    for (unsigned i = 0; i < 3; ++i)
        batch.dispatches.front().bindings.push_back({i, engine.allocate(16), 0, 16});
    for (size_t count : {1, 7, 24}) {
        batch.dispatches.resize(count, batch.dispatches.front());
        const auto before = stats.counter_reads;
        const auto idle_before = stats.idle;
        const auto submission = timing::submit(engine, batch.dispatches, {}, 0);
        CHECK(engine.wait(submission.fence));
        CHECK((stats.counter_reads - before > 2) == bool(mode));
        // The actual IB still waits for the end timestamp. The workload
        // barrier count excludes that one wait and includes profiler waits.
        size_t idle = 0;
        for (auto stream = std::span<const uint32_t>(primary); !stream.empty();) {
            Packet packet{};
            CHECK(read_packet(stream, packet));
            idle += !packet.register_write && packet.id == CP_WAIT_FOR_IDLE;
        }
        CHECK(idle == stats.idle - idle_before + 1);
        const auto times = timing::timestamps(submission);
        CHECK(times && times->end > times->begin);
    }
    CHECK(stats.walked == 3 && stats.ibs == 3); // StreamWalk.hpp followed every submission
}

static void logical_endpoints(std::span<const uint32_t> spirv)
{
    constexpr std::array<uint64_t, 10> ticks{10, 20, 23, 39, 50, 60, 70, 80, 90, 100};
    MockPm4Stats stats;
    auto io = make_counting_mock({.max_jobs = 1, .execute_endpoints = true, .endpoint_ticks = ticks}, stats);
    Engine engine(io, {UINT64_C(0x101000000), 128 << 20});
    const auto pipeline = engine.compile(spirv);
    Engine::Batch::Dispatch a{.pipeline = pipeline, .groups = {1, 1, 1}};
    for (unsigned i = 0; i < 3; ++i)
        a.bindings.push_back({i, engine.allocate(16), 0, 16});
    auto b = a;
    b.barrier_before = true;
    auto empty = b;
    empty.groups = {};
    const std::array work{a, empty, b};
    const auto joined = timing::submit(engine, work, {}, 0, std::array<size_t, 2>{1, 2});
    const timing::TimedSubmission hole{joined.fence, joined.timing, 1};
    const timing::TimedSubmission last{joined.fence, joined.timing, 2};
    CHECK(!timing::timestamps(joined) && !timing::timestamps(last) && stats.ibs == 1);
    // One busy suffix transparently retires the joined prefix.
    const auto suffix = timing::submit(engine, std::span(work).last(1), {}, 2);
    CHECK(engine.queue_stats().backpressure == 1 && !timing::timestamps(suffix));
    const auto firstTimes = timing::timestamps(joined);
    const auto lastTimes = timing::timestamps(last);
    CHECK(firstTimes && firstTimes->begin == 10 && firstTimes->end == 20);
    CHECK(lastTimes && lastTimes->begin == 23 && lastTimes->end == 39);
    CHECK(!timing::timestamps(hole));

    auto invalid = a;
    invalid.bindings.clear();
    bool rejected = false;
    try {
        timing::submit(engine, std::span(&invalid, 1), {}, 0);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    CHECK(rejected && stats.ibs == 2 && engine.wait(suffix.fence));
    const auto suffixTimes = timing::timestamps(suffix);
    CHECK(suffixTimes && suffixTimes->begin == 50 && suffixTimes->end == 60);
    auto prefix = timing::submit(engine, std::span(&a, 1), {}, 0);
    auto marked = timing::submit(engine, std::span(&b, 1), {}, 1);
    CHECK(stats.ibs == 4 && engine.wait(marked.fence));
    CHECK(timing::timestamps(prefix)->end == 80 && timing::timestamps(marked)->begin == 90);
}

static void clock_correlation()
{
    const auto transient = make_mock({.execute_endpoints = true, .timestamp_error = kIOReturnIOError,
                                      .timestamp_failures = 2});
    timing::ClockSample sampled;
    CHECK(timing::sample_clock(*transient, sampled) == kIOReturnSuccess && sampled.mach && sampled.gpu);
    const auto failed = make_mock({.execute_endpoints = true, .timestamp_error = kIOReturnIOError,
                                  .timestamp_failures = 3});
    CHECK(timing::sample_clock(*failed, sampled) == kIOReturnIOError && !sampled.mach && !sampled.gpu);
    CHECK(timing::sample_clock(*make_mock(), sampled) == kIOReturnSuccess && sampled.mach && sampled.gpu);

    // The transport reports real query calls, independent of the cache's
    // accounting. Exercise a warm burst, expiration, and refresh failures.
    MockPm4Stats counts;
    const auto io = make_counting_mock({.execute_endpoints = true, .timestamp_error = kIOReturnIOError,
                                      .timestamp_failures = 3}, counts);
    timing::ClockCorrelation cache;
    constexpr uint64_t continuous_start = 1000;
    CHECK(cache.get(*io, continuous_start, sampled) == kIOReturnIOError && !sampled.mach);
    CHECK(cache.get(*io, continuous_start, sampled) == kIOReturnSuccess && sampled.mach);
    const auto original = sampled;
    for (uint64_t offset = 0; offset < 60; ++offset) {
        CHECK(cache.get(*io, continuous_start + offset, sampled) == kIOReturnSuccess);
        CHECK(sampled.mach == original.mach && sampled.gpu == original.gpu);
    }
    CHECK(counts.timestamp_queries == 4 && cache.stats().hits == 60);
    CHECK(cache.get(*io, UINT64_MAX, sampled) == kIOReturnSuccess);
    CHECK(counts.timestamp_queries == 5 && cache.stats().queries == 5 && cache.stats().refreshes == 3);

    const timing::ClockSample pair{timing::counter_frequency, 3};
    const auto origin = timing::mach_seconds(pair.mach);
    const auto before_wrap = timing::correlated_seconds(pair, timing::counter_period - 7);
    const auto after_wrap = timing::correlated_seconds(pair, 13);
    CHECK(std::abs((origin - before_wrap) * timing::counter_frequency - 10) < 0.01);
    CHECK(std::abs((after_wrap - origin) * timing::counter_frequency - 10) < 0.01);
    const auto early = timing::correlated_seconds(pair, 20);
    const auto late = timing::correlated_seconds(pair, 23);
    CHECK(early < late);
}

static void aggregation()
{
    using P = timing::Point;
    const timing::Shader a{5, 16, 8, 1024}, b{7, 12, 4, 0};
    const timing::Batch group{{P::start, P::launch, P::issued, P::launch, P::issued, P::idle,
                               P::cche, P::idle, P::launch, P::issued, P::idle, P::cache, P::end}, {a, b, a}};
    constexpr uint64_t period = UINT64_C(1) << 48;
    const std::array<uint64_t, 13> ticks{period - 384, period - 192, 0, 192, 384, 1728,
                                         1920, 2112, 2304, 2496, 2688, 2880, 3072};
    timing::Summary s;
    s.add(group, ticks);
    CHECK(s.span == 3456 && s.gap == 0 && s.ibs == 1 && s.invalid == 0);
    CHECK(s.cache == 768 && s.cche == 192 && s.cache_wait == 384);
    CHECK(s.shader == 2304 && s.drain == 1536);
    CHECK(s.rows[a].launches == 2 && s.rows[a].pipelined == 1 && s.rows[a].ticks == 384);
    CHECK(s.rows[a].issue == 384 && s.rows[b].issue == 192);
    CHECK(s.rows[b].launches == 1 && s.rows[b].pipelined == 1 && s.rows[b].ticks == 1920);
    auto later = ticks;
    for (auto& t : later)
        t = (t + 5376) % period;
    s.add(group, later);
    CHECK(s.span == 8832 && s.gap == 1920 && s.ibs == 2);
    later[5] = later[4] - 1;
    s.add(group, later);
    later.fill(0);
    s.add(group, later);
    CHECK(s.invalid == 2 && s.ibs == 2 && s.rows[a].launches == 4);

    // Consecutive BR submissions share one counter timeline. A reset
    // between two internally monotonic IBs must not look like a zero gap.
    const timing::Batch single{{P::start, P::launch, P::issued, P::end}, {a}};
    timing::Summary fifo;
    fifo.add(single, std::array<uint64_t, 4>{period - 40, period - 30, period - 20, period - 10});
    fifo.add(single, std::array<uint64_t, 4>{5, 10, 15, 20}); // valid wrap across IBs
    fifo.add(single, std::array<uint64_t, 4>{20, 25, 30, 35}); // same tick
    CHECK(fifo.ibs == 3 && fifo.invalid == 0 && fifo.span == 75 && fifo.gap == 15);
    fifo.add(single, std::array<uint64_t, 4>{34, 39, 44, 49});
    CHECK(fifo.ibs == 3 && fifo.invalid == 1 && fifo.span == 75 && fifo.gap == 15);
    CHECK(fifo.rows[a].launches == 3 && fifo.shader == 40);
    fifo.add(single, std::array<uint64_t, 4>{60, 65, 70, 75}); // no gap over rejected IB
    CHECK(fifo.ibs == 4 && fifo.invalid == 1 && fifo.span == 90 && fifo.gap == 15);
    const uint64_t ambiguous = 75 + period / 2;
    fifo.add(single, std::array<uint64_t, 4>{ambiguous, ambiguous + 1, ambiguous + 2, ambiguous + 3});
    CHECK(fifo.ibs == 4 && fifo.invalid == 2 && fifo.rows[a].launches == 4);
}

// The mock only publishes the ticks when the fence retires. Exercise a
// Busy retry and a shared tail wait, leaving the last IB for destruction.
static void queue(std::span<const uint32_t> spirv, unsigned mode)
{
    MockPm4Stats stats;
    std::vector<uint32_t> primary;
    stats.capture = &primary;
    {
        Engine engine(make_counting_mock({.max_jobs = 2, .cached_coherent = true}, stats),
                      {UINT64_C(0x101000000), 128 << 20});
        auto pipeline = engine.compile(spirv);
        Engine::Batch batch;
        // A timed primary outgrows the 2 KiB command slot. Bind data
        // from that same slab and check it gets its own retention IB.
        for (unsigned i = 0; i < 7; ++i) {
            Engine::Batch::Dispatch d{.pipeline = pipeline, .groups = {1, 1, 1}, .barrier_before = i == 2};
            for (unsigned j = 0; j < 3; ++j)
                d.bindings.push_back({j, engine.allocate(2048), 0, 2048});
            batch.dispatches.push_back(std::move(d));
        }
        engine.submit(batch);
        engine.submit(batch);
        auto last = engine.submit(batch);
        CHECK(engine.queue_stats().backpressure == 1 && engine.wait(last));
        engine.submit(batch);
        CHECK(stats.ibs == 4 && stats.cche == 4 && stats.timestamps == 4);
        CHECK(stats.unretained_slabs == 0);
        CHECK((primary.size() > 512) == bool(mode));
        CHECK(stats.idle == (mode == 1 ? 24u : mode == 2 ? 48u : 8u));
        CHECK(bool(stats.counter_reads) == bool(mode));
        std::cout << engine.cache_stats().allocations << ' ' << stats.dwords << '\n';
        for (auto word : primary)
            std::cout << std::hex << word << ' ';
        std::cout << '\n';
    }
}

int main(int argc, char** argv)
{
    try {
        CHECK(argc == 4 || argc == 5);
        const auto mode = unsigned(std::atoi(argv[2]));
        CHECK(timing::mode() == mode);
        CHECK(piano_direct_fold_tile_exports_enabled() == (std::atoi(argv[3]) == 1));
        if (argc == 5) {
            CHECK(std::string_view(argv[4]) == "composition");
            composed_primary(read_spirv(argv[1]), mode);
            logical_endpoints(read_spirv(argv[1]));
            return 0;
        }
        packets();
        endpoints();
        aggregation();
        clock_correlation();
        timed_submissions(read_spirv(argv[1]));
        queue(read_spirv(argv[1]), mode);

    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
