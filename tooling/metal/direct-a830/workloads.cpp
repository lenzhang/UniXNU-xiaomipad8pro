/* SPDX-License-Identifier: MIT */
#include "workloads.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <string>

namespace piano::a830 {
namespace {

std::vector<float> samples(size_t count, unsigned step)
{
    std::vector<float> values(count);
    for (size_t i = 0; i < count; ++i)
        values[i] = float(int((step * i + i / 11 + 1) % 31) - 15) / 8.0f;
    return values;
}

uint32_t ordered_bits(float value)
{
    const auto bits = std::bit_cast<uint32_t>(value);
    return (bits & 0x80000000) ? ~bits : (bits ^ 0x80000000);
}

} // namespace

Workload add_workload()
{
    constexpr unsigned count = 256;
    Workload w{"vector_add", "vector_add.metallib", {64, 1, 1}, {count / 64, 1, 1},
               2, 0, 0, {samples(count, 3), samples(count, 7)}, std::vector<float>(count)};
    for (size_t i = 0; i < count; ++i)
        w.expected[i] = w.sources[0][i] + w.sources[1][i];
    return w;
}

Workload matrix_workload(bool reference)
{
    constexpr unsigned side = 512, count = side * side;
    Workload w{"matmul_tiled", "matmul_tiled.metallib", {8, 8, 1}, {side / 8, side / 8, 1},
               2, 0, 2ull * side * side * side, {samples(count, 3), samples(count, 7)},
               std::vector<float>(count)};
    if (reference) {
        for (unsigned row = 0; row < side; ++row)
            for (unsigned k = 0; k < side; ++k)
                for (unsigned col = 0; col < side; ++col) {
                    float& sum = w.expected[row * side + col];
                    sum = std::fma(w.sources[0][row * side + k], w.sources[1][k * side + col], sum);
                }
    }
    return w;
}

Workload blur_workload()
{
    constexpr uint32_t side = 32, count = side * side;
    Workload w{"gaussian_blur", "gaussian_blur.metallib", {8, 8, 1}, {side / 8, side / 8, 1},
               1, 1, 0, {samples(count, 11), {std::bit_cast<float>(side)}},
               std::vector<float>(count)};
    for (int row = 0; row < int(side); ++row)
        for (int col = 0; col < int(side); ++col) {
            float sum = 0;
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x) {
                    const auto index = std::clamp(row + y, 0, int(side) - 1) * side +
                                       std::clamp(col + x, 0, int(side) - 1);
                    const float weight = float((x == 0 ? 2 : 1) * (y == 0 ? 2 : 1));
                    sum = std::fma(weight, w.sources[0][index], sum);
                }
            w.expected[row * side + col] = sum / 16.0f;
        }
    return w;
}

Workload reduction_workload()
{
    constexpr unsigned count = 256;
    Workload w{"parallel_reduce", "parallel_reduce.metallib", {64, 1, 1}, {count / 64, 1, 1},
               1, 0, 0, {samples(count, 13)}, std::vector<float>(count / 64)};
    for (size_t i = 0; i < w.expected.size(); ++i)
        w.expected[i] = std::accumulate(w.sources[0].begin() + i * 64,
                                        w.sources[0].begin() + (i + 1) * 64, 0.0f);
    return w;
}

Workload triad_workload()
{
    constexpr unsigned count = 1u << 20;
    Workload w{"vector_triad", "vector_add.metallib", {64, 1, 1}, {count / 64, 1, 1},
               2, 0, 3ull * count * sizeof(float), {samples(count, 3), samples(count, 7)},
               std::vector<float>(count)};
    for (size_t i = 0; i < count; ++i)
        w.expected[i] = std::fma(3.0f, w.sources[1][i], w.sources[0][i]);
    return w;
}

void verify_workload(const Workload& w, std::span<const std::byte> output)
{
    if (output.size() != w.expected.size() * sizeof(float))
        throw std::runtime_error("wrong output length for " + std::string(w.entry));
    for (size_t i = 0; i < w.expected.size(); ++i) {
        float value;
        std::memcpy(&value, output.data() + i * sizeof(float), sizeof(float));
        const auto actual = ordered_bits(value);
        const auto expected = ordered_bits(w.expected[i]);
        const auto ulps = std::max(actual, expected) - std::min(actual, expected);
        if (!std::isfinite(value) || ulps > w.ulps)
            throw std::runtime_error(std::string(w.entry) + " GPU result mismatch at element " +
                                     std::to_string(i) + " (observed " + std::to_string(value) +
                                     ", expected " + std::to_string(w.expected[i]) +
                                     ", ULP distance " + std::to_string(ulps) + ")");
    }
}

} // namespace piano::a830
