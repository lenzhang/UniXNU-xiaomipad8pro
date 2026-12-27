/* SPDX-License-Identifier: MIT */
// One process of an application, for reuse.py: compute kernels and render pipelines made through the real engines on
// the fake kernel, with the caches of the environment. Prints what came from the cache, how long the first dispatch
// took (engine, pipeline, submission, completion) and a digest of the programs.
#include "../../piano_a830_direct.hpp"
#include "../../render/DirectRenderEngine.hpp"
#include "../../render/DirectRenderMock.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

using namespace piano::a830;
using Clock = std::chrono::steady_clock;

static std::vector<uint8_t> read(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot read " + path);
    return {std::istreambuf_iterator<char>(file), {}};
}

static double ms(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

int main(int argc, char** argv)
try {
    if (argc != 2)
        return 2;
    const std::string fixtures(argv[1]);
    const struct {
        const char *module, *entry;
        Size local;
    } kernels[] = {
        {"vector_add", "vector_add", {64, 1, 1}},           {"vector_add", "vector_triad", {64, 1, 1}},
        {"matmul_tiled", "matmul_tiled", {8, 8, 1}},        {"gaussian_blur", "gaussian_blur", {8, 8, 1}},
        {"parallel_reduce", "parallel_reduce", {64, 1, 1}}, {"phase2_textures", "phase2_sobel", {8, 4, 1}},
    };
    std::vector<std::vector<uint8_t>> airs;
    for (const auto& kernel : kernels)
        airs.push_back(read(fixtures + "/" + kernel.module + ".air"));
    const auto library = read(fixtures + "/render/DirectRenderTests.metallib");

    const auto start = Clock::now();
    Engine compute(Backend::mock);
    double first = 0;
    for (size_t i = 0; i < std::size(kernels); ++i) {
        const auto air = std::as_bytes(std::span(airs[i]));
        compute.linked_air_info(air, kernels[i].entry, {}, {}, 0);
        const auto pipeline = compute.compile_air(air, kernels[i].entry, kernels[i].local);
        if (i)
            continue;
        const std::array bindings{Binding{0, compute.allocate(4096), 0, 4096}, Binding{1, compute.allocate(4096), 0, 4096},
                                  Binding{2, compute.allocate(4096), 0, 4096}};
        if (!compute.wait(compute.dispatch(pipeline, bindings, {1, 1, 1})))
            throw std::runtime_error("the first dispatch did not finish");
        first = ms(start);
    }
    const double all = ms(start);
    const auto stats = compute.shader_cache_stats();
    std::printf("compute hits=%llu misses=%llu first_ms=%.3f all_ms=%.3f\n", stats.hits, stats.misses, first, all);

    const auto drawn = Clock::now();
    render::DirectRenderEngine renderer(std::make_shared<render::test::GraphicsMock>(), {0x100000000, 0x40000000});
    CC_SHA256_CTX digest;
    CC_SHA256_Init(&digest);
    for (const char* fragment : {"textured_fs", "flat_fs", "ca_solid_fs", "fbf_accum_fs"}) {
        render::PipelineDescriptor descriptor{.vertex = {library, "quad_vs"}, .fragment = {library, fragment}};
        descriptor.formats.color_formats[0] = uint32_t(rop::PixelFormat::BGRA8Unorm);
        descriptor.attributes[0] = {vfd::VertexFormat::Float4, 0, 0};
        descriptor.attributes[3] = {vfd::VertexFormat::Float2, 16, 0};
        descriptor.layouts[0].stride = 24;
        const auto pipeline = renderer.create_render_pipeline(descriptor);
        for (const auto stage : {gfx::Program::RenderingVertex, gfx::Program::BinningVertex, gfx::Program::Fragment}) {
            const auto code = pipeline.program(stage).binary;
            CC_SHA256_Update(&digest, code.data(), CC_LONG(code.size_bytes()));
        }
    }
    const auto drawing = renderer.cache_stats();
    std::printf("render hits=%llu misses=%llu translations=%llu all_ms=%.3f\n", uint64_t(drawing.hits),
                uint64_t(drawing.compilations), uint64_t(drawing.translations), ms(drawn));
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(hash, &digest);
    std::printf("programs ");
    for (const auto byte : hash)
        std::printf("%02x", byte);
    std::printf("\n");
    compute.flush_shader_cache();
    renderer.flush_shader_cache();
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
