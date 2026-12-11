/* SPDX-License-Identifier: MIT */
#include "piano_a830_direct.hpp"
#include "spirv_file.hpp"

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
} // namespace

int main(int argc, char** argv)
{
    if (argc != 3 || (std::string_view(argv[1]) != "--mock" && std::string_view(argv[1]) != "--native")) {
        std::cerr << "usage: piano-direct-metal-compute --mock|--native <SPIR-V fixture directory>\n";
        return 2;
    }
    const bool hardware = std::string_view(argv[1]) == "--native";
    try {
        Engine engine(hardware ? Backend::iokit : Backend::mock);
        std::cout << "A830 " << std::hex << engine.chip_id() << std::dec
                  << (hardware ? " via PianoA830 IOKit\n" : " via ABI v3 mock (fence simulation)\n");
        const std::array kernels{vector_add(), matrix_multiply(), blur(), reduction()};
        std::array<Run, kernels.size()> runs;
        for (size_t i = 0; i < kernels.size(); ++i)
            runs[i] = enqueue(engine, kernels[i], argv[2]);

        for (size_t i = 0; i < kernels.size(); ++i) {
            if (!engine.wait(runs[i].fence))
                throw std::runtime_error("compute fence timed out");
            if (hardware)
                verify_output(kernels[i], runs[i].output);
            std::cout << kernels[i].name << "  " << runs[i].pipeline.binary_bytes() << " bytes  "
                      << runs[i].pipeline.thread_execution_width() << " threads/wave  "
                      << (hardware ? "reference match\n" : "PM4 and fence verified\n");
        }
        const auto stats = engine.queue_stats();
        std::cout << stats.submitted << " submissions, peak " << stats.peak_in_flight
                  << " in flight, " << stats.backpressure << " busy replies\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
