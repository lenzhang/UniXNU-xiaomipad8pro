/* SPDX-License-Identifier: MIT */
// The stage ring and the line format of the Direct statistics dump (DirectStageRing.hpp): order and
// wrap, torn records under concurrent writers and a reader, nearest-rank percentiles, the
// schedule order of W-104, the queue line's keys, bounded lines and name tokens. No device.
#include "DirectStageRing.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace stats = piano::direct::stats;

static int failures = 0;
#define CHECK(condition)                                                                       \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);           \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

static stats::StageRecord record_of(uint64_t base)
{
    stats::StageRecord record;
    for (unsigned i = 0; i < stats::stage_count; ++i)
        record.at[i] = base * 100 + i + 1;
    record.passes = uint32_t(base);
    record.draws = uint32_t(base * 3);
    record.jobs = uint32_t(base % 7);
    record.flags = stats::record_gpu_clock;
    return record;
}

static bool consistent(const stats::StageRecord& record)
{
    const uint64_t base = record.passes;
    for (unsigned i = 0; i < stats::stage_count; ++i)
        if (record.at[i] != base * 100 + i + 1)
            return false;
    return record.draws == base * 3 && record.jobs == base % 7 && record.flags == stats::record_gpu_clock;
}

// key=value tokens after the leading marker; values keep their text.
static std::map<std::string, std::string> parse_line(const std::string& line)
{
    std::map<std::string, std::string> fields;
    std::istringstream in(line);
    std::string token;
    while (in >> token) {
        const auto eq = token.find('=');
        if (eq != std::string::npos)
            fields[token.substr(0, eq)] = token.substr(eq + 1);
    }
    return fields;
}

static size_t commas(const std::string& value) { return size_t(std::count(value.begin(), value.end(), ',')); }

static void order_and_wrap()
{
    stats::StageRing ring;
    std::vector<stats::StageRecord> out;
    CHECK(ring.snapshot(out) == 0 && out.empty() && ring.capacity() == 0);
    for (uint64_t i = 1; i <= 10; ++i)
        ring.push(record_of(i), 5); // hint 5 -> the 16-slot minimum
    CHECK(ring.capacity() == 16);
    CHECK(ring.snapshot(out) == 10 && out.size() == 10);
    for (size_t i = 0; i < out.size(); ++i)
        CHECK(out[i].passes == i + 1 && consistent(out[i]));
    for (uint64_t i = 11; i <= 40; ++i)
        ring.push(record_of(i), 1000); // the first size stays
    out.clear();
    CHECK(ring.snapshot(out) == 40 && out.size() == 16 && ring.capacity() == 16);
    for (size_t i = 0; i < out.size(); ++i)
        CHECK(out[i].passes == 25 + i && consistent(out[i]));
    stats::StageRing big;
    big.push(record_of(1), 64 * 8);
    CHECK(big.capacity() == 512);
}

static void concurrent_writers_and_reader()
{
    stats::StageRing ring;
    constexpr unsigned writers = 4, each = 20000;
    std::atomic<bool> done{false};
    std::atomic<uint64_t> torn{0}, seen{0};
    std::thread reader([&] {
        std::vector<stats::StageRecord> out;
        while (!done.load(std::memory_order_acquire)) {
            out.clear();
            ring.snapshot(out);
            seen.fetch_add(out.size(), std::memory_order_relaxed);
            for (const auto& record : out)
                if (!consistent(record))
                    torn.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::vector<std::thread> threads;
    for (unsigned w = 0; w < writers; ++w)
        threads.emplace_back([&, w] {
            for (unsigned i = 1; i <= each; ++i)
                ring.push(record_of(uint64_t(w) * each + i), 64);
        });
    for (auto& thread : threads)
        thread.join();
    done.store(true, std::memory_order_release);
    reader.join();
    std::vector<stats::StageRecord> out;
    CHECK(ring.snapshot(out) == uint64_t(writers) * each);
    CHECK(out.size() <= ring.capacity() && out.size() + ring.dropped() >= ring.capacity() / 2);
    for (const auto& record : out)
        CHECK(consistent(record));
    CHECK(torn.load() == 0);
    std::printf("driver-stats: concurrent records read %llu, torn kept %llu, dropped at a busy slot %llu\n",
                (unsigned long long)seen.load(), (unsigned long long)torn.load(), (unsigned long long)ring.dropped());
}

static void nearest_rank()
{
    std::vector<uint64_t> values;
    for (uint64_t v = 100; v >= 1; --v)
        values.push_back(v);
    auto p = stats::percentiles(values);
    CHECK(p.count == 100 && p.p50 == 50 && p.p90 == 90 && p.p99 == 99 && p.max == 100);
    values = {7};
    p = stats::percentiles(values);
    CHECK(p.p50 == 7 && p.p90 == 7 && p.p99 == 7 && p.max == 7);
    values.clear();
    p = stats::percentiles(values);
    CHECK(p.count == 0 && p.max == 0);
    values = {1, 2, 3};
    p = stats::percentiles(values);
    CHECK(p.p50 == 2 && p.p90 == 3 && p.max == 3);
}

static void schedule_order()
{
    auto record = record_of(1);
    record.at[stats::stage_scheduled] = 10;
    record.at[stats::stage_gpu_done] = 20;
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::before);
    record.at[stats::stage_scheduled] = 20;
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::before); // the same tick is not after
    record.at[stats::stage_scheduled] = 21;
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::after);
    record.flags = 0; // no GPU end stamp: the retirement time cannot decide
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::unknown);
    record.flags = stats::record_gpu_clock | stats::record_error;
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::unknown);
    record.flags = stats::record_gpu_clock;
    record.at[stats::stage_scheduled] = 0;
    CHECK(stats::schedule_order(record) == stats::ScheduleOrder::unknown);
}

static void queue_line()
{
    std::vector<stats::StageRecord> records;
    for (uint64_t i = 0; i < 100; ++i) {
        stats::StageRecord record;
        const uint64_t base = 1'000'000 + i * 1000;
        // 1 tick = 1 us below: encode 10+i, submit 5, scheduled 7, GPU 100, retire 3, callback 2.
        record.at[stats::stage_encode] = base;
        record.at[stats::stage_commit] = base + 10 + i;
        record.at[stats::stage_submitted] = record.at[stats::stage_commit] + 5;
        record.at[stats::stage_scheduled] = record.at[stats::stage_commit] + 7;
        record.at[stats::stage_gpu_done] = record.at[stats::stage_submitted] + 100;
        record.at[stats::stage_retired] = record.at[stats::stage_gpu_done] + 3;
        record.at[stats::stage_completed] = record.at[stats::stage_retired] + 2;
        record.passes = uint32_t(i % 4);
        record.draws = uint32_t(i);
        record.jobs = 1;
        record.flags = stats::record_gpu_clock;
        records.push_back(record);
    }
    // One scheduled after its GPU end, one without a GPU stamp, one error (left out of the intervals).
    records[0].at[stats::stage_scheduled] = records[0].at[stats::stage_gpu_done] + 1;
    records[1].flags = 0;
    records[2].flags |= stats::record_error;
    char text[2048];
    stats::StatsLine line(text, sizeof(text));
    line.append("direct_stats v=1 pid=1 proc=test group=queue queue=1 label=none");
    stats::append_queue_summary(line, records, 1234, 2, 512, 1.0);
    CHECK(line.length() > 0 && size_t(line.length()) < sizeof(text));
    const auto fields = parse_line(text);
    static constexpr const char* scalars[] = {"v", "pid", "proc", "group", "queue", "label", "capacity", "recorded",
        "dropped", "records", "window_s", "gpu_clock", "errors", "scheduled_before_gpu_done", "scheduled_after_gpu_done"};
    static constexpr const char* quads[] = {"encode_us", "submit_us", "schedule_us", "gpu_us", "retire_us",
        "callback_us", "total_us"};
    static constexpr const char* pairs[] = {"passes", "draws", "jobs"};
    CHECK(fields.size() == std::size(scalars) + std::size(quads) + std::size(pairs));
    for (const char* key : scalars)
        CHECK(fields.count(key) && commas(fields.at(key)) == 0);
    for (const char* key : quads)
        CHECK(fields.count(key) && commas(fields.at(key)) == 3);
    for (const char* key : pairs)
        CHECK(fields.count(key) && commas(fields.at(key)) == 1);
    CHECK(fields.at("records") == "100" && fields.at("recorded") == "1234" && fields.at("capacity") == "512");
    CHECK(fields.at("dropped") == "2");
    CHECK(fields.at("gpu_clock") == "99" && fields.at("errors") == "1");
    CHECK(fields.at("scheduled_before_gpu_done") == "97" && fields.at("scheduled_after_gpu_done") == "1");
    CHECK(fields.at("submit_us") == "5,5,5,5" && fields.at("gpu_us") == "100,100,100,100");
    CHECK(fields.at("retire_us") == "3,3,3,3" && fields.at("callback_us") == "2,2,2,2");
    // encode: 10+i over the 99 non-error records (i = 0, 1, 3..99); rank k >= 3 holds 10+k.
    CHECK(fields.at("encode_us") == "60,100,109,109");
    // Counts cover every record: passes 0..3 (25 each), draws 0..99.
    CHECK(fields.at("passes") == "1,3" && fields.at("draws") == "49,99" && fields.at("jobs") == "1,1");
    std::printf("driver-stats: %s\n", text);
}

static void bounded_lines_and_tokens()
{
    char small[16];
    stats::StatsLine line(small, sizeof(small));
    line.append("direct_stats v=%u", 1u);
    line.append(" key=%s", "a-long-value-past-the-end");
    CHECK(line.length() == int(std::strlen("direct_stats v=1 key=a-long-value-past-the-end")));
    CHECK(std::strlen(small) == sizeof(small) - 1);
    char token[32];
    stats::stats_token(token, sizeof(token), "Google Chrome Helper (GPU)", "unknown");
    CHECK(std::string(token) == "Google_Chrome_Helper__GPU_");
    stats::stats_token(token, sizeof(token), "", "none");
    CHECK(std::string(token) == "none");
    stats::stats_token(token, sizeof(token), "a=b c", "none");
    CHECK(std::string(token) == "a_b_c");
    stats::stats_token(token, 4, "WindowServer", "none");
    CHECK(std::string(token) == "Win");
}

int main()
{
    order_and_wrap();
    concurrent_writers_and_reader();
    nearest_rank();
    schedule_order();
    queue_line();
    bounded_lines_and_tokens();
    if (failures) {
        std::fprintf(stderr, "driver-stats-tests: %d failures\n", failures);
        return 1;
    }
    std::printf("driver-stats-tests: OK\n");
    return 0;
}
