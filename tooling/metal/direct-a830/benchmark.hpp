/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace piano::a830 {

struct BenchmarkResult {
    double seconds;
    double latency_p50_us;
    double latency_p95_us;
    double latency_p99_us;
    unsigned peak;
};

// A rolling window waits for the oldest job before reusing its output buffer.
// The measured latency ends at the host's wait return and includes queue time.
template<class Submit, class Wait, class Outstanding>
BenchmarkResult measure(unsigned depth, unsigned iterations, Submit submit, Wait wait,
                        Outstanding outstanding)
{
    using Clock = std::chrono::steady_clock;
    using Token = decltype(submit(0));
    std::array<Token, queue_depth> tokens;
    std::array<Clock::time_point, queue_depth> submitted;
    std::vector<double> latencies;
    latencies.reserve(iterations);
    unsigned peak = 0;
    auto run = [&](unsigned count, bool timed) {
        for (unsigned i = 0; i < count; ++i) {
            const unsigned slot = i % depth;
            if (i >= depth) {
                wait(tokens[slot]);
                if (timed)
                    latencies.push_back(std::chrono::duration<double, std::micro>(
                        Clock::now() - submitted[slot]).count());
            }
            submitted[slot] = Clock::now();
            tokens[slot] = submit(slot);
            if (timed)
                peak = std::max(peak, outstanding(std::min(i + 1, depth)));
        }
        for (unsigned i = count - std::min(count, depth); i < count; ++i) {
            const unsigned slot = i % depth;
            wait(tokens[slot]);
            if (timed)
                latencies.push_back(std::chrono::duration<double, std::micro>(
                    Clock::now() - submitted[slot]).count());
        }
    };
    run(depth, false);
    const auto start = Clock::now();
    run(iterations, true);
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    std::ranges::sort(latencies);
    const auto percentile = [&](size_t pct) { return latencies[(latencies.size() - 1) * pct / 100]; };
    return {seconds, percentile(50), percentile(95), percentile(99), peak};
}

inline void report_benchmark(std::string_view backend, std::string_view name, unsigned depth,
                             unsigned iterations, BenchmarkResult result, uint64_t work,
                             std::string_view unit, uint64_t busy = 0, unsigned batch_size = 1)
{
    std::cout << std::fixed << std::setprecision(2) << "bench backend=" << backend
              << " kernel=" << name << " depth=" << depth << " peak=" << result.peak
              << " dispatches=" << iterations;
    if (batch_size > 1)
        std::cout << " batch_size=" << batch_size << " submits=" << iterations / batch_size;
    std::cout << " busy=" << busy
              << " dispatch_per_sec=" << iterations / result.seconds
              << " p50_us=" << result.latency_p50_us
              << " p95_us=" << result.latency_p95_us
              << " p99_us=" << result.latency_p99_us;
    if (work)
        std::cout << ' ' << unit << '=' << (double(work) * iterations / result.seconds / 1.0e9);
    std::cout << '\n';
}

} // namespace piano::a830
