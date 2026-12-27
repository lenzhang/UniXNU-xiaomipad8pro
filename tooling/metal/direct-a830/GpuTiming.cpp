/* SPDX-License-Identifier: MIT */
#include "GpuTiming.hpp"
#include "transport.hpp"
#include "RegisterPack.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <mach/mach_time.h>
#include <stdexcept>
#include <utility>

namespace piano::a830::detail::timing {

unsigned mode()
{
    static const unsigned value = [] {
        const char* option = std::getenv("PIANO_DIRECT_GPU_TIMING");
        return option && !strcmp(option, "1") ? 1u : option && !strcmp(option, "2") ? 2u : 0u;
    }();
    return value;
}

uint64_t counter_delta(uint64_t begin, uint64_t end)
{
    return (end - begin) & (counter_period - 1);
}

static long double mach_to_counter()
{
    static const long double ratio = [] {
        mach_timebase_info_data_t timebase{};
        if (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.numer || !timebase.denom)
            throw std::runtime_error("mach timebase is unavailable");
        return static_cast<long double>(counter_frequency) * timebase.numer /
               (static_cast<long double>(1'000'000'000) * timebase.denom);
    }();
    return ratio;
}

static uint64_t mock_counter(uint64_t mach)
{
    return uint64_t(static_cast<long double>(mach) * mach_to_counter()) & (counter_period - 1);
}

uint64_t mock_counter_now()
{
    return mock_counter(mach_absolute_time());
}

double mach_seconds(uint64_t ticks)
{
    static const long double scale = [] {
        mach_timebase_info_data_t timebase{};
        if (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.denom)
            throw std::runtime_error("mach timebase is unavailable");
        return static_cast<long double>(timebase.numer) / timebase.denom / 1'000'000'000;
    }();
    return double(ticks * scale);
}

static IOReturn query_clock(Transport& transport, ClockSample& pair, uint64_t& queries)
{
    pair = {};
    if (transport.synthetic_clock()) {
        const auto mach = mach_absolute_time();
        pair = {mach, mock_counter(mach)};
        return kIOReturnSuccess;
    }
    IOReturn status = kIOReturnError;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto before = mach_absolute_time();
        NativeAdrenoAbiTimestamp gpu{};
        ++queries;
        status = transport.query(NativeAdrenoMethodGetTimestamp, gpu);
        const auto after = mach_absolute_time();
        if (status == kIOReturnSuccess) {
            pair = {before + (after - before) / 2, gpu.ticks};
            break;
        }
        if (status != kIOReturnIOError && status != kIOReturnNotReady && status != kIOReturnBusy)
            break;
    }
    return status;
}

IOReturn sample_clock(Transport& transport, ClockSample& pair)
{
    uint64_t queries = 0;
    return query_clock(transport, pair, queries);
}

IOReturn ClockCorrelation::get(Transport& transport, uint64_t continuous_now, ClockSample& pair)
{
    if (pair_.mach && continuous_now >= sampled_at_ &&
        mach_seconds(continuous_now - sampled_at_) < max_age_seconds) {
        ++stats_.hits;
        pair = pair_;
        return kIOReturnSuccess;
    }

    ++stats_.refreshes;
    sampled_at_ = continuous_now;
    const auto status = query_clock(transport, pair_, stats_.queries);
    pair = pair_;
    return status;
}

double correlated_seconds(ClockSample pair, uint64_t gpu_tick)
{
    const auto forward = counter_delta(pair.gpu, gpu_tick);
    const auto offset = forward < counter_period / 2 ? int64_t(forward)
                                                     : int64_t(forward) - int64_t(counter_period);
    return mach_seconds(pair.mach) + double(offset) / counter_frequency;
}

static thread_local EndpointRecords* active_endpoints;

Scope::Scope(EndpointRecords& endpoints) noexcept
    : previous(std::exchange(active_endpoints, &endpoints)) {}

Scope::~Scope()
{
    active_endpoints = previous;
}

void record(const TimedSubmission& submission) noexcept
{
    if (active_endpoints)
        active_endpoints->append(submission);
}

namespace {
constexpr uint32_t counter_control = CP_REG_TO_MEM_0_REG(__CP_ALWAYS_ON_COUNTER<A8XX>({}).reg) |
                                     CP_REG_TO_MEM_0_CNT(2) | CP_REG_TO_MEM_0_64B;
std::array<uint32_t, 3> completion_barrier()
{
    return {pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_BARRIER, 1), 1u};
}
std::array<uint32_t, start_sample_words> counter(uint64_t destination)
{
    return {pm4_pkt7_hdr(CP_REG_TO_MEM, 3), counter_control, uint32_t(destination), uint32_t(destination >> 32)};
}
void append_completion_barrier(std::vector<uint32_t>& output)
{
    const auto words = completion_barrier();
    output.insert(output.end(), words.begin(), words.end());
}
void append_counter(std::vector<uint32_t>& output, uint64_t destination)
{
    const auto words = counter(destination);
    output.insert(output.end(), words.begin(), words.end());
}
}

void append_start_sample(WordStream& words)
{
    words.append(counter(0));
}

void append_stage_split(WordStream& words)
{
    words.append(completion_barrier());
    words.append(counter(0));
}

void append_end_sample(WordStream& words)
{
    // REG_TO_MEM orders the microengine. Drain SP and cache work first.
    words.append(completion_barrier());
    words.append(counter(0));
    words.push(pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0));
}

void bind_samples(WordStream& words, size_t start, std::optional<size_t> stage_split, uint64_t samples)
{
    // The address is the last two words of a counter's packet.
    const auto bind = [&](size_t end, uint64_t address) {
        words.set(end - 2, uint32_t(address));
        words.set(end - 1, uint32_t(address >> 32));
    };
    bind(start + start_sample_words, samples);
    bind(words.size() - 1, samples + sizeof(uint64_t));
    if (stage_split)
        bind(*stage_split + stage_split_words, samples + 2 * sizeof(uint64_t));
}

bool instrument_endpoints(GpuRange samples, std::span<const uint32_t> primary,
                          std::span<const uint32_t> preamble, size_t max_words,
                          std::vector<uint32_t>& output, std::span<const size_t> boundaries)
{
    const size_t sample_bytes = 2 * sizeof(uint64_t) * (boundaries.size() + 1);
    if (!samples.contains(samples.address, sample_bytes, 8) || primary.empty())
        return false;
    output.clear();
    auto rest = primary;
    Packet packet{};
    const bool inlined = read_packet(rest, packet) && !packet.register_write && packet.id == CP_THREAD_CONTROL;
    if (inlined) {
        output.insert(output.end(), primary.begin(), rest.begin());
    } else {
        auto thread = preamble;
        if (!read_packet(thread, packet) || packet.register_write || packet.id != CP_THREAD_CONTROL)
            throw std::logic_error("missing compute thread selection");
        output.insert(output.end(), preamble.begin(), thread.begin());
        rest = primary;
    }
    // Select BR before either destination is written. A profiled primary has
    // already inlined its preamble; an ordinary primary keeps its nested call.
    uint64_t destination = samples.address;
    append_counter(output, destination);
    for (const auto offset : boundaries) {
        const auto* boundary = primary.data() + offset;
        output.insert(output.end(), rest.data(), boundary);
        rest = primary.subspan(offset);
        append_completion_barrier(output);
        append_counter(output, destination += sizeof(uint64_t));
        append_counter(output, destination += sizeof(uint64_t));
        // The next dispatch may follow without a barrier of its own (pm4.cpp, begin_batch_work).
        output.push_back(pm4_pkt7_hdr(CP_WAIT_FOR_ME, 0));
    }
    output.insert(output.end(), rest.begin(), rest.end());
    // REG_TO_MEM orders the microengine. Drain SP and cache work first.
    append_completion_barrier(output);
    append_counter(output, destination + sizeof(uint64_t));
    output.push_back(pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0));
    if (output.size() > max_words) {
        output.clear();
        return false;
    }
    return true;
}

bool instrument(unsigned mode, GpuRange samples, std::span<const uint32_t> primary,
                std::span<const uint32_t> preamble, size_t max_words,
                std::vector<uint32_t>& output, Batch& batch, std::span<size_t> boundaries)
{
    if (!mode)
        return false;
    // Mesa cecc0e96d, tu_query_pool.cc (CmdWriteTimestamp2 and
    // emit_counter_barrier). REG_TO_MEM waits for ME, not for the SPs.
    // The A830 register is a dword index, 0x8e7 rather than A6/7's 0x980.
    output.clear();
    batch.points.clear();
    size_t last_stamp = 0;
    auto stamp = [&](Point point) {
        const auto dst = samples.address + batch.points.size() * sizeof(uint64_t);
        batch.points.push_back(point);
        append_counter(output, dst);
        last_stamp = output.size();
    };
    auto boundary = [&] {
        // Adjacent packets can share the same end/start reading.
        if (last_stamp != output.size())
            stamp(Point::boundary);
    };
    auto idle = [&](Point point = Point::idle) {
        boundary();
        append_completion_barrier(output);
        stamp(point);
    };

    // The preamble is normally a shared nested IB. Inline its validated
    // contents here so that each of its waits gets private destinations.
    Packet packet{};
    const auto* original = primary.data();
    if (!read_packet(primary, packet) || packet.register_write || packet.id != CP_INDIRECT_BUFFER ||
        packet.payload.size() != 3 || packet.payload[2] != preamble.size())
        throw std::logic_error("missing compute preamble");
    // NativeAdrenoRing::emitPrologue enables BOTH threads. Select BR
    // before any timestamp writes so BV cannot race the same location.
    const auto* control_start = preamble.data();
    if (!read_packet(preamble, packet) || packet.register_write || packet.id != CP_THREAD_CONTROL)
        throw std::logic_error("missing compute thread selection");
    output.insert(output.end(), control_start, preamble.data());
    stamp(Point::start);
    bool running = false;
    size_t launches = 0;
    for (const auto* part : {&preamble, &primary}) {
        auto stream = *part;
        while (!stream.empty()) {
            const auto* begin = stream.data();
            if (part == &primary && !boundaries.empty() && begin == original + boundaries.front()) {
                boundaries.front() = output.size();
                boundaries = boundaries.subspan(1);
            }
            if (!read_packet(stream, packet))
                throw std::logic_error("invalid packet in timing stream");
            const auto op = packet.register_write ? UINT32_MAX : packet.id;
            const bool event = op == CP_EVENT_WRITE7 && packet.payload.size() == 1;
            const bool flush = event && packet.payload[0] == CACHE_FLUSH7;
            const bool writeback = op == CP_EVENT_WRITE7 && packet.payload.size() == 4;
            const bool cache = op == CP_CCHE_INVALIDATE || flush || writeback ||
                (event && (packet.payload[0] == CACHE_CLEAN || packet.payload[0] == CACHE_INVALIDATE7));
            const bool launch = op == CP_EXEC_CS || op == CP_EXEC_CS_INDIRECT;
            if (op == CP_WAIT_FOR_IDLE) {
                idle();
                running = false;
            } else {
                // The production tail is FLUSH + CLEAN(writeback), without a
                // WFI. Drain the last group separately from cache work.
                if (flush && running) {
                    idle();
                    running = false;
                }
                if (cache)
                    boundary();
                if (launch)
                    stamp(Point::launch);
                output.insert(output.end(), begin, stream.data());
                if (launch) {
                    ++launches;
                    stamp(Point::issued);
                    running = true;
                    if (mode == 2) {
                        idle();
                        running = false;
                    }
                }
                if (cache)
                    stamp(op == CP_CCHE_INVALIDATE ? Point::cche : Point::cache);
                if (writeback) {
                    // The kernel emits its own fence after all submitted
                    // IBs. Drain the cache events, then order the final
                    // counter store before returning to that fence.
                    idle(Point::end);
                    output.push_back(pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0));
                }
            }
            if (output.size() > max_words || batch.points.size() > samples.bytes / sizeof(uint64_t))
                return false;
        }
    }
    if (batch.points.back() != Point::end || launches != batch.shaders.size())
        throw std::logic_error("incomplete compute timing stream");
    return samples.contains(samples.address, batch.points.size() * sizeof(uint64_t), 8);
}

namespace {
constexpr double ticks_per_us = 19.2;
double ms(uint64_t ticks) { return ticks / (1000 * ticks_per_us); }

// Turnip exposes 48 significant bits. Accept wrap but never turn a
// reset/backwards sample into a multi-month shader or idle interval.
constexpr uint64_t period = UINT64_C(1) << 48;
uint64_t delta(uint64_t a, uint64_t b) { return (b - a) & (period - 1); }
}

void Summary::add(const Batch& batch, std::span<const uint64_t> ticks)
{
    if (ticks.size() != batch.points.size() || ticks.empty() ||
        batch.points.front() != Point::start || batch.points.back() != Point::end)
        throw std::logic_error("invalid timing sample range");
    for (size_t i = 1; i < ticks.size(); ++i) {
        if (delta(ticks[i - 1], ticks[i]) >= period / 2) {
            contiguous = false;
            ++invalid;
            return;
        }
    }
    // The BR queue is ordered across IBs as well. A counter reset
    // between submissions invalidates this IB and breaks the gap chain.
    const auto gap_ticks = contiguous ? delta(previous_end, ticks.front()) : 0;
    const auto duration = delta(ticks.front(), ticks.back());
    if (!duration || gap_ticks >= period / 2) {
        contiguous = false;
        ++invalid;
        return;
    }
    contiguous = true;
    ++ibs;
    previous_end = ticks.back();
    gap += gap_ticks;
    span += gap_ticks + duration;

    size_t next = 0, first = 0;
    uint64_t group_ticks = 0;
    for (size_t i = 1; i < ticks.size(); ++i) {
        const auto elapsed = delta(ticks[i - 1], ticks[i]);
        const auto point = batch.points[i];
        if (point == Point::cache || point == Point::cche) {
            cache += elapsed;
            if (point == Point::cche)
                cche += elapsed;
        } else if (next != first)
            group_ticks += elapsed;
        if (point == Point::launch) {
            ++rows[batch.shaders.at(next++)].launches;
        } else if (point == Point::issued) {
            rows[batch.shaders.at(next - 1)].issue += elapsed;
        } else if (point == Point::idle || point == Point::end) {
            if (next == first) {
                const auto prev = batch.points[i - 1];
                if (prev == Point::cche || prev == Point::cache) {
                    cache_wait += elapsed;
                    cache += elapsed;
                } else {
                    idle += elapsed;
                }
                continue;
            }
            // A group has one observed completion. Charge its duration
            // once to the final shader and flag every participant.
            if (next - first > 1)
                for (size_t j = first; j < next; ++j)
                    ++rows[batch.shaders[j]].pipelined;
            auto& row = rows[batch.shaders[next - 1]];
            row.spans.push_back(group_ticks);
            row.ticks += group_ticks;
            row.drain += elapsed;
            shader += group_ticks;
            drain += elapsed;
            first = next;
            group_ticks = 0;
        }
    }
}

void Summary::print(FILE* out, unsigned mode, uint64_t completed, size_t limit)
{
    fprintf(out, "direct-gpu-timing\tmode=%u\tib_count=%" PRIu64 "\tcompleted=%" PRIu64
            "\tinvalid=%" PRIu64 "\tskipped=%" PRIu64 "\tspan_ticks=%" PRIu64 "\tspan_ms=%.6f"
            "\tinter_ib_gap_ms=%.6f\tshader_ms=%.6f\tshader_drain_ms=%.6f\tcache_ms=%.6f"
            "\tcche_issue_ms=%.6f\tcache_wait_ms=%.6f\tother_wfi_ms=%.6f\tattribution=%s\n",
            mode, ibs, completed, invalid, completed - ibs - invalid, span, ms(span), ms(gap),
            ms(shader), ms(drain), ms(cache), ms(cche), ms(cache_wait), ms(idle),
            mode == 2 ? "dispatch" : "group_last");
    fprintf(out, "shader_hash\tunits\tregs\tshared_bytes\tlaunches\ttotal_gpu_ms\tmean_us\tp50_us"
                 "\tmax_us\tpipelined_group_launches\tmeasured_groups\tdrain_ms\tissue_ms\n");
    std::vector<decltype(rows)::value_type*> sorted;
    for (auto& entry : rows)
        sorted.push_back(&entry);
    std::stable_sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->second.ticks > b->second.ticks; });
    for (size_t i = 0; i < std::min(limit, sorted.size()); ++i) {
        auto& [key, row] = *sorted[i];
        auto& spans = row.spans;
        std::sort(spans.begin(), spans.end());
        const size_t n = spans.size();
        fprintf(out, "%016" PRIx64 "\t%u\t%u\t%u\t%" PRIu64 "\t%.6f\t%.3f\t%.3f\t%.3f\t%" PRIu64
                     "\t%zu\t%.6f\t%.6f\n", key.hash, key.units, key.regs, key.shared, row.launches, ms(row.ticks),
                n ? row.ticks / ticks_per_us / n : 0, n ? spans[(n - 1) / 2] / ticks_per_us : 0,
                n ? spans.back() / ticks_per_us : 0, row.pipelined, n, ms(row.drain), ms(row.issue));
    }
}

} // namespace piano::a830::detail::timing
