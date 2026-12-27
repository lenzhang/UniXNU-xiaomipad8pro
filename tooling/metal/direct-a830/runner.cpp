/* SPDX-License-Identifier: MIT */
#include "piano_a830_direct.hpp"
#include "spirv_file.hpp"
#include "suite.hpp"

#include <charconv>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <numeric>
#include <vector>

namespace {
using namespace piano::a830;

struct Kernel {
    std::string_view name;
    Size groups;
    std::vector<std::vector<float>> input;
    std::vector<float> expected;
};

std::vector<float> samples(size_t count, unsigned step)
{
    std::vector<float> data(count);
    for (size_t i = 0; i < count; ++i)
        data[i] = float(int((step * i + 1) % 17) - 8);
    return data;
}

Kernel vector_add()
{
    Kernel k{"vector-add", {4, 1, 1}, {samples(256, 3), samples(256, 5)}, std::vector<float>(256)};
    for (size_t i = 0; i < k.expected.size(); ++i)
        k.expected[i] = k.input[0][i] + k.input[1][i];
    return k;
}

Kernel matrix_multiply()
{
    constexpr unsigned side = 16;
    Kernel k{"matrix-multiply", {2, 2, 1}, {samples(side * side, 7), samples(side * side, 3)},
             std::vector<float>(side * side)};
    for (unsigned row = 0; row < side; ++row)
        for (unsigned col = 0; col < side; ++col)
            for (unsigned i = 0; i < side; ++i)
                k.expected[row * side + col] += k.input[0][row * side + i] * k.input[1][i * side + col];
    return k;
}

Kernel blur()
{
    constexpr int side = 32;
    Kernel k{"blur", {4, 4, 1}, {samples(side * side, 3)}, std::vector<float>(side * side)};
    for (int row = 0; row < side; ++row) {
        for (int col = 0; col < side; ++col) {
            float value = 0;
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x)
                    value += k.input[0][std::clamp(row + y, 0, side - 1) * side +
                                         std::clamp(col + x, 0, side - 1)];
            k.expected[row * side + col] = value / 9.0f;
        }
    }
    return k;
}

Kernel reduction()
{
    Kernel k{"reduction", {4, 1, 1}, {samples(256, 11)}, std::vector<float>(4)};
    for (size_t i = 0; i < k.expected.size(); ++i)
        k.expected[i] = std::accumulate(k.input[0].begin() + 64 * i,
                                        k.input[0].begin() + 64 * (i + 1), 0.0f);
    return k;
}

struct Run {
    Pipeline pipeline;
    Buffer output;
    Fence fence;
};

Run enqueue(Engine& engine, const Kernel& kernel, const std::filesystem::path& directory)
{
    Pipeline pipeline = engine.compile(read_spirv(directory / (std::string(kernel.name) + ".spv")));
    std::vector<Binding> args;
    for (const auto& source : kernel.input) {
        const auto bytes = source.size() * sizeof(float);
        auto bo = engine.allocate(bytes);
        std::memcpy(bo.contents().data(), source.data(), bytes);
        args.push_back({unsigned(args.size()), std::move(bo), 0, bytes});
    }

    const auto bytes = kernel.expected.size() * sizeof(float);
    Buffer output = engine.allocate(bytes);
    args.push_back({unsigned(args.size()), output, 0, bytes});
    auto fence = engine.dispatch(pipeline, args, kernel.groups);
    return {std::move(pipeline), std::move(output), std::move(fence)};
}

void verify_output(const Kernel& kernel, const Buffer& output)
{
    for (size_t i = 0; i < kernel.expected.size(); ++i) {
        float value = 0;
        std::memcpy(&value, output.contents().data() + i * sizeof(float), sizeof(float));
        if (!std::isfinite(value) || std::abs(value - kernel.expected[i]) > 0.00001f)
            throw std::runtime_error(std::string(kernel.name) + " GPU result mismatch at element " +
                                     std::to_string(i));
    }
}
void run_logical(Engine& engine, const std::filesystem::path& fixtures)
{
    const bool hardware = engine.backend() == Backend::iokit;
    const std::array kernels{vector_add(), matrix_multiply(), blur(), reduction()};
    std::array<Run, kernels.size()> runs;
    for (size_t i = 0; i < kernels.size(); ++i)
        runs[i] = enqueue(engine, kernels[i], fixtures);

    for (size_t i = 0; i < kernels.size(); ++i) {
        if (!engine.wait(runs[i].fence))
            throw std::runtime_error("compute fence timed out");
        if (hardware)
            verify_output(kernels[i], runs[i].output);
        std::cout << kernels[i].name << "  " << runs[i].pipeline.binary_bytes() << " bytes  "
                  << runs[i].pipeline.thread_execution_width() << " threads/wave  "
                  << (hardware ? "reference match\n" : "PM4 and fence verified\n");
    }
}

unsigned positive_number(std::string_view arg)
{
    unsigned value = 0;
    const auto end = arg.data() + arg.size();
    const auto result = std::from_chars(arg.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || !value)
        throw std::invalid_argument("expected a positive integer, got " + std::string(arg));
    return value;
}

int compile_command(std::span<char*> args)
{
    /* What MLX's and MPS's dispatches get: DirectCommands.inc asks for it where every threadgroup is whole. */
    const bool full = !args.empty() && std::string_view(args.back()) == "--full-threadgroups";
    if (full)
        args = args.first(args.size() - 1);
    if (args.size() != 5 &&
        (args.size() != 7 || std::string_view(args[5]) != "--emit-spirv"))
        throw std::invalid_argument("--compile requires INPUT ENTRY LOCAL_X LOCAL_Y LOCAL_Z "
                                    "[--emit-spirv OUTPUT] [--full-threadgroups]");
    Engine engine(Backend::mock);
    std::vector<uint32_t> words;
    const auto pipeline = compile_file(engine, args[0], args[1],
                                       {positive_number(args[2]), positive_number(args[3]),
                                        positive_number(args[4])},
                                       args.size() == 7 ? &words : nullptr, full);
    if (args.size() == 7) {
        std::ofstream out(args[6], std::ios::binary);
        out.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(uint32_t));
        out.close();
        if (!out)
            throw std::runtime_error("cannot write translated SPIR-V");
    }
    const auto threads = pipeline.threads_per_threadgroup();
    std::cout << "compile entry=" << args[1]
              << " addressing=" << (pipeline.uses_physical_addresses() ? "physical64" : "logical")
              << " local=" << threads[0] << 'x' << threads[1] << 'x' << threads[2]
              << " binary_bytes=" << pipeline.binary_bytes()
              << " shared_bytes=" << pipeline.shared_memory_bytes()
              << " wave=" << pipeline.thread_execution_width() << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv)
try {
    if (argc > 1 && std::string_view(argv[1]) == "--compile")
        return compile_command({argv + 2, size_t(argc - 2)});

    auto backend = Backend::automatic;
    bool verify = false, bench = false, explicit_backend = false;
    unsigned iterations = 4096;
    std::filesystem::path fixtures;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option(argv[i]);
        if (option == "--mock" || option == "--native") {
            if (explicit_backend)
                throw std::invalid_argument("select one backend");
            backend = option == "--mock" ? Backend::mock : Backend::iokit;
            explicit_backend = true;
        } else if (option == "--silicon-verify") {
            verify = true;
        } else if (option == "--bench") {
            bench = true;
        } else if (option == "--iterations" && i + 1 < argc) {
            iterations = positive_number(argv[++i]);
        } else if (!option.starts_with('-') && fixtures.empty()) {
            fixtures = argv[i];
        } else {
            throw std::invalid_argument("unexpected argument " + std::string(option));
        }
    }
    if (!verify && !bench && (!explicit_backend || fixtures.empty())) {
        std::cerr << "usage: piano-direct-metal-compute --mock|--native SPIRV_FIXTURES\n"
                     "       piano-direct-metal-compute [--mock|--native] [--silicon-verify] [--bench]"
                     " [--iterations N] [FIXTURES]\n"
                     "       piano-direct-metal-compute --compile INPUT ENTRY X Y Z [--emit-spirv OUTPUT] [--full-threadgroups]\n";
        return 2;
    }
    if (fixtures.empty())
        fixtures = executable_directory();
    Engine engine(backend);
    const bool hardware = engine.backend() == Backend::iokit;
    std::cout << "A830 " << std::hex << engine.chip_id() << std::dec
              << (hardware ? " via PianoA830 IOKit\n" : " via ABI v6 mock (fence simulation)\n");
    if (verify || bench) {
        const auto before = engine.device_status();
        if (verify)
            verify_air(engine, fixtures);
        if (bench)
            benchmark_direct(engine, fixtures, iterations);
        const auto after = engine.device_status();
        if (after.faults != before.faults || after.suspends != before.suspends ||
            after.recoveries != before.recoveries)
            throw std::runtime_error("a GPU fault, suspend or recovery occurred during the run");
        std::cout << "status scope=" << (hardware ? "native" : "mock")
                  << " client_fault_delta=0 client_suspend_delta=0 recovery_delta=0\n";
    } else {
        run_logical(engine, fixtures);
    }
    const auto stats = engine.queue_stats();
    std::cout << stats.submitted << " submissions, peak " << stats.peak_in_flight
              << " in flight, " << stats.backpressure << " busy replies\n";
    return 0;
} catch (const std::invalid_argument& error) {
    std::cerr << error.what() << '\n';
    return 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
