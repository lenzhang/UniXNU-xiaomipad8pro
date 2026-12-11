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
    std::vector<Buffer> outputs;
    std::vector<std::vector<Binding>> bindings;
};

DispatchSet prepare(Engine& engine, const fs::path& directory, const Workload& w, unsigned output_count)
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
    set.outputs.reserve(output_count);
    set.bindings.reserve(output_count);
    for (unsigned i = 0; i < output_count; ++i) {
        auto binding = inputs;
        const auto& output = set.outputs.emplace_back(engine.allocate(output_size));
        std::memset(output.contents().data(), 0xff, output_size);
        binding.push_back({w.output_slot, output, 0, output_size});
        set.bindings.push_back(std::move(binding));
    }
    return set;
}

void wait_for(Engine& engine, const Fence& fence)
{
    if (!engine.wait(fence))
        throw std::runtime_error("compute fence timed out");
}

void bench(Engine& engine, const Workload& workload, const DispatchSet& set,
           unsigned depth, unsigned iterations, std::string_view unit, unsigned batch_size = 1)
{
    std::array<Engine::Batch, queue_depth> batches;
    if (batch_size > 1) {
        for (unsigned slot = 0; slot < depth; ++slot)
            for (unsigned i = 0; i < batch_size; ++i)
                batches[slot].dispatches.push_back({.pipeline = set.pipeline,
                    .bindings = set.bindings[slot * batch_size + i], .groups = workload.groups});
    }
    auto submit = [&](unsigned slot) {
        return batch_size == 1 ? engine.dispatch(set.pipeline, set.bindings[slot], workload.groups)
                               : engine.submit(batches[slot]);
    };
    auto wait = [&](const Fence& fence) { wait_for(engine, fence); };
    auto outstanding = [&](unsigned) { return engine.queue_stats().in_flight; };
    const auto before = engine.queue_stats();
    const unsigned submits = std::max(1u, iterations / batch_size);
    auto result = measure(depth, submits, submit, wait, outstanding);
    const auto after = engine.queue_stats();
    if (after.submitted - before.submitted != submits + depth || after.in_flight)
        throw std::runtime_error("benchmark did not retire every submitted dispatch");
    const bool hardware = engine.backend() == Backend::iokit;
    if (hardware)
        for (unsigned slot = 0; slot < depth * batch_size; ++slot)
            verify_workload(workload, set.outputs[slot].contents());
    report_benchmark(hardware ? "direct" : "direct-mock", workload.entry,
                     depth, submits * batch_size, result, hardware ? workload.work : 0,
                     unit, after.backpressure - before.backpressure, batch_size);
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
                              reduction_workload(), triad_workload()};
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
    constexpr unsigned batch_size = 8;
    constexpr unsigned batch_depth = 2;
    const bool hardware = engine.backend() == Backend::iokit;
    const auto add = add_workload();
    const auto add_set = prepare(engine, fixtures, add, queue_depth);
    for (unsigned depth : {1u, 2u, 4u})
        bench(engine, add, add_set, depth, iterations, "");
    bench(engine, add, prepare(engine, fixtures, add, batch_depth * batch_size),
          batch_depth, iterations, "", batch_size);
    const auto matrix = matrix_workload(hardware);
    bench(engine, matrix, prepare(engine, fixtures, matrix, queue_depth), queue_depth, 64, "GFLOPS");
    bench(engine, matrix, prepare(engine, fixtures, matrix, batch_depth * batch_size),
          batch_depth, 64, "GFLOPS", batch_size);
    const auto triad = triad_workload();
    bench(engine, triad, prepare(engine, fixtures, triad, queue_depth), queue_depth, 128, "GB_per_sec");
    bench(engine, triad, prepare(engine, fixtures, triad, batch_depth * batch_size),
          batch_depth, 128, "GB_per_sec", batch_size);
    measure_cache(engine);
}

} // namespace piano::a830
