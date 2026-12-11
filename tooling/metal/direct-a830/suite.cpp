/* SPDX-License-Identifier: MIT */
#include "suite.hpp"
#include "benchmark.hpp"
#include "workloads.hpp"

#include <cstring>

namespace piano::a830 {
namespace {
namespace fs = std::filesystem;

struct DispatchSet {
    Pipeline pipeline;
    std::array<Buffer, queue_depth> outputs;
    std::array<std::vector<Binding>, queue_depth> bindings;
};

DispatchSet prepare(Engine& engine, const fs::path& directory, const Workload& w, unsigned depth)
{
    DispatchSet set{};
    set.pipeline = compile_file(engine, directory / w.library, w.entry, w.threads);
    if (!set.pipeline.uses_physical_addresses())
        throw std::runtime_error("fixture did not compile to physical SPIR-V for " + std::string(w.entry));

    std::vector<Binding> inputs;
    for (unsigned i = 0; i < w.sources.size(); ++i) {
        const auto& values = w.sources[i];
        const auto bytes = values.size() * sizeof(float);
        auto buffer = engine.allocate(bytes);
        std::memcpy(buffer.contents().data(), values.data(), bytes);
        inputs.push_back({i + (i >= w.output_slot), std::move(buffer), 0, bytes});
    }
    const auto output_size = w.expected.size() * sizeof(float);
    for (unsigned i = 0; i < depth; ++i) {
        auto binding = inputs;
        set.outputs[i] = engine.allocate(output_size);
        std::memset(set.outputs[i].contents().data(), 0xff, output_size);
        binding.push_back({w.output_slot, set.outputs[i], 0, output_size});
        set.bindings[i] = std::move(binding);
    }
    return set;
}

void wait_for(Engine& engine, const Fence& fence)
{
    if (!engine.wait(fence))
        throw std::runtime_error("compute fence timed out");
}

void bench(Engine& engine, const Workload& workload, const DispatchSet& set,
           unsigned depth, unsigned iterations, std::string_view unit)
{
    auto submit = [&](unsigned slot) {
        return engine.dispatch(set.pipeline, set.bindings[slot], workload.groups);
    };
    auto wait = [&](const Fence& fence) { wait_for(engine, fence); };
    auto outstanding = [&](unsigned) { return engine.queue_stats().in_flight; };
    const auto before = engine.queue_stats();
    auto result = measure(depth, iterations, submit, wait, outstanding);
    const auto after = engine.queue_stats();
    if (after.submitted - before.submitted != iterations + depth || after.in_flight)
        throw std::runtime_error("benchmark did not retire every submitted dispatch");
    const bool hardware = engine.backend() == Backend::iokit;
    if (hardware)
        for (unsigned slot = 0; slot < depth; ++slot)
            verify_workload(workload, set.outputs[slot].contents());
    report_benchmark(hardware ? "direct" : "direct-mock", workload.entry,
                     depth, iterations, result, hardware ? workload.work : 0,
                     unit, after.backpressure - before.backpressure);
}

void measure_cache(Engine& engine)
{
    constexpr unsigned cycles = 8192;
    constexpr std::array<size_t, 7> sizes{64, 256, 768, 2048, 8192, 16384, 32768};
    const auto before = engine.cache_stats();
    for (unsigned i = 0; i < cycles; ++i) {
        auto buffer = engine.allocate(sizes[i % sizes.size()]);
        buffer.contents().front() = std::byte(i & 0xff);
    }
    const auto after = engine.cache_stats();
    const auto allocations = after.allocations - before.allocations;
    const auto hits = after.reuses - before.reuses;
    if (allocations != cycles)
        throw std::runtime_error("unexpected BO cache allocation count");
    std::cout << std::fixed << std::setprecision(4) << "cache cycles=" << cycles << " hits=" << hits
              << " hit_percent=" << 100.0 * hits / allocations
              << " new_backings=" << after.backing_objects - before.backing_objects << '\n';
}

} // namespace

void verify_air(Engine& engine, const fs::path& fixtures)
{
    const bool hardware = engine.backend() == Backend::iokit;
    const std::array workloads{add_workload(), matrix_workload(hardware), blur_workload(),
                              reduction_workload()};
    std::array<DispatchSet, workloads.size()> sets;
    std::array<Fence, workloads.size()> fences;
    for (size_t i = 0; i < workloads.size(); ++i) {
        sets[i] = prepare(engine, fixtures, workloads[i], 1);
        fences[i] = engine.dispatch(sets[i].pipeline, sets[i].bindings[0], workloads[i].groups);
    }
    for (size_t i = 0; i < workloads.size(); ++i) {
        wait_for(engine, fences[i]);
        const auto& w = workloads[i];
        const auto& set = sets[i];
        if (hardware)
            verify_workload(w, set.outputs[0].contents());
        std::cout << "verify kernel=" << w.entry << " physical=64"
                  << " binary_bytes=" << set.pipeline.binary_bytes()
                  << " shared_bytes=" << set.pipeline.shared_memory_bytes()
                  << " wave=" << set.pipeline.thread_execution_width()
                  << " result=" << (hardware ? "cpu-reference-match" : "mock-pm4-and-fence")
                  << '\n';
    }
}

void benchmark_direct(Engine& engine, const fs::path& fixtures, unsigned iterations)
{
    const bool hardware = engine.backend() == Backend::iokit;
    const auto add = add_workload();
    const auto add_set = prepare(engine, fixtures, add, queue_depth);
    for (unsigned depth : {1u, 2u, 4u})
        bench(engine, add, add_set, depth, iterations, "");
    const auto matrix = matrix_workload(hardware);
    bench(engine, matrix, prepare(engine, fixtures, matrix, queue_depth), queue_depth, 64, "GFLOPS");
    const auto triad = triad_workload();
    bench(engine, triad, prepare(engine, fixtures, triad, queue_depth), queue_depth, 128, "GB_per_sec");
    measure_cache(engine);
}

} // namespace piano::a830
