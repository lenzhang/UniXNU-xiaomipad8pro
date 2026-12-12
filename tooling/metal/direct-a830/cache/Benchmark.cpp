/* SPDX-License-Identifier: MIT */
#include "../piano_a830_direct.hpp"
#include "../spirv_file.hpp"

#include <chrono>
#include <iostream>
#include <iterator>

using namespace piano::a830;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv)
{
    if (argc != 4)
        return 2;
    const std::filesystem::path fixtures(argv[1]), generated(argv[2]);
    struct Air {
        const char* module;
        const char* entry;
        Size local;
        std::vector<char> data{};
    };
    Air air[] = {
        {"vector_add", "vector_add", {64, 1, 1}},
        {"vector_add", "vector_triad", {64, 1, 1}},
        {"matmul_tiled", "matmul_tiled", {8, 8, 1}},
        {"gaussian_blur", "gaussian_blur", {8, 8, 1}},
        {"parallel_reduce", "parallel_reduce", {64, 1, 1}},
        {"phase2_compute", "phase2_histogram", {64, 1, 1}},
        {"phase2_compute", "phase2_edge_shuffle", {64, 1, 1}},
        {"phase2_textures", "phase2_sobel", {8, 4, 1}},
        {"phase2_textures", "phase2_gaussian_sample", {8, 4, 1}},
        {"phase2_textures", "phase2_feature_match", {8, 4, 1}},
        {"phase2_textures", "phase2_texture_uint", {8, 4, 1}},
        {"phase2_textures", "phase2_texture_int", {8, 4, 1}},
    };
    for (auto& input : air) {
        std::ifstream file(fixtures / (std::string(input.module) + ".air"), std::ios::binary);
        input.data.assign(std::istreambuf_iterator<char>(file), {});
    }
    std::vector<std::vector<uint32_t>> spirv;
    for (const auto* file : {"vector-add", "matrix-multiply", "blur", "reduction", "phase2-atomics"})
        spirv.push_back(read_spirv(fixtures / (std::string(file) + ".spv")));
    for (const auto* file : {"large-256.spv", "large-512.spv"})
        spirv.push_back(read_spirv(generated / file));

    Engine engine(Backend::mock);
    auto run = [&](const char* label) {
        size_t bytes = 0;
        const auto before = engine.shader_cache_stats();
        const auto start = Clock::now();
        for (const auto& input : air) {
            const auto source = std::as_bytes(std::span(input.data));
            engine.linked_air_info(source, input.entry, {}, {}, 0);
            bytes += engine.compile_air(source, input.entry, input.local).binary_bytes();
        }
        const auto middle = Clock::now();
        for (const auto& words : spirv)
            bytes += engine.compile(words).binary_bytes();
        const auto end = Clock::now();
        auto ns = [](auto time) { return std::chrono::duration_cast<std::chrono::nanoseconds>(time).count(); };
        const auto after = engine.shader_cache_stats();
        std::cout << label << ' ' << ns(middle - start) << ' ' << ns(end - middle) << ' ' << ns(end - start)
                  << ' ' << after.hits - before.hits << ' ' << after.misses - before.misses << ' ' << bytes << '\n';
    };
    run(argv[3]);
    if (std::string_view(argv[3]) == "disk")
        run("memory");
}
