/* SPDX-License-Identifier: MIT */
#include "bvh.hpp"
#include "benchmark.hpp"
#include "input.hpp"

#include <charconv>
#include <cmath>
#include <cstring>

namespace {
using namespace piano::a830;
using namespace piano::a830::rt;

constexpr unsigned width = 64;
constexpr unsigned paths_per_dispatch = 4096;
constexpr Size threads{width, 1, 1};

struct Ray {
    Point origin;
    float tmin = 0.001f;
    Point direction{0, 0, -1};
    float tmax = 10;
    uint32_t mask = 0xff;
};

struct Hit {
    float t, u, v;
    uint32_t type, primitive, instance, user;
    Point object_origin;
};

struct Path {
    uint32_t rays, hits;
    float radiance;
};

static_assert(sizeof(Ray) == 36 && sizeof(Hit) == 40 && sizeof(Path) == 12);

constexpr Triangle triangle{{Point{0, 0, 0}, Point{1, 0, 0}, Point{0, 1, 0}}, 37};
constexpr uint32_t transformed_user_id = 0xf1230023u;
constexpr Transform transformed_instance{{{0, -2, 0, 3}, {1, 0, 0, 1}, {0, 0, 0.5f, 2}}};

template<class T>
T read(const Buffer& buffer, size_t i)
{
    T value;
    std::memcpy(&value, buffer.contents().data() + i * sizeof(value), sizeof(value));
    return value;
}

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

bool close(float actual, float expected)
{
    return std::fabs(actual - expected) <= 0.0001f;
}

bool match(const Hit& hit, float t, float u, float v, uint32_t primitive)
{
    return hit.type == 1 && hit.primitive == primitive &&
           close(hit.t, t) && close(hit.u, u) && close(hit.v, v);
}

void complete(Engine& engine, const Fence& fence)
{
    require(engine.wait(fence), "PianoA830 RT fence timed out");
}

Pipeline compile_rt(Engine& engine, const std::filesystem::path& library, std::string_view entry)
{
    auto pipeline = compile_file(engine, library, entry, threads);
    require(pipeline.uses_ray_intersection() && pipeline.thread_execution_width() == width,
            "Metal entry " + std::string(entry) + " did not produce a Wave64 ir3 ray-intersection variant");
    return pipeline;
}

void verify(Engine& engine, const std::filesystem::path& library, bool native)
{
    const std::array geometry{Geometry{std::span(&triangle, 1)}};
    const std::array instances{Instance{0, identity, 17, 0x1},
                               Instance{0, transformed_instance, transformed_user_id, 0x2}};
    const auto scene = build_scene(engine, geometry, instances);

    auto input = engine.allocate(width * sizeof(Ray));
    auto output = engine.allocate(width * sizeof(Hit));
    const auto trace = [&](std::string_view entry, const AccelerationStructure& as,
                           const std::array<Ray, 4>& samples) {
        std::array<Ray, width> rays;
        rays.fill(Ray{{-5, -5, 1}});
        std::ranges::copy(samples, rays.begin());
        std::memcpy(input.contents().data(), rays.data(), sizeof(rays));
        std::ranges::fill(output.contents(), std::byte{0xff});
        const std::array bindings{Binding{0, input, 0, input.contents().size()},
                                  Binding{1, output, 0, output.contents().size()}, as.bind(7)};
        const auto pipeline = compile_rt(engine, library, entry);
        complete(engine, engine.dispatch(pipeline, bindings, {1, 1, 1}));
    };

    trace("trace_primitive", *scene.blas.front(),
          {Ray{{0.25f, 0.5f, 1}}, Ray{{0.75f, 0.75f, 1}}, Ray{{-1, 0, 1}},
           Ray{{0.25f, 0.5f, 1}, 0.001f, {0, 0, -1}, 0.5f}});
    if (native) {
        require(match(read<Hit>(output, 0), 1, 0.25f, 0.5f, triangle.primitive_id),
                "unit triangle distance, barycentrics or primitive ID mismatch");
        for (unsigned i = 1; i < 4; ++i)
            require(read<Hit>(output, i).type == 0, "unit triangle miss returned a hit");
    }

    trace("trace_instanced", *scene.tlas,
          {Ray{{0.25f, 0.5f, 1}}, Ray{{2.25f, 1.25f, 3}},
           Ray{{2.25f, 1.25f, 3}, 0.001f, {0, 0, -1}, 10, 0x1}, Ray{{4, 4, 3}}});
    if (native) {
        const auto first = read<Hit>(output, 0);
        const auto second = read<Hit>(output, 1);
        require(match(first, 1, 0.25f, 0.5f, triangle.primitive_id) &&
                first.instance == 0 && first.user == 17, "identity TLAS instance mismatch");
        require(match(second, 1, 0.25f, 0.375f, triangle.primitive_id) &&
                second.instance == 1 && second.user == transformed_user_id &&
                close(second.object_origin[0], 0.25f) && close(second.object_origin[1], 0.375f) &&
                close(second.object_origin[2], 2), "transformed TLAS instance mismatch");
        require(read<Hit>(output, 2).type == 0 && read<Hit>(output, 3).type == 0,
                "TLAS geometry or instance-mask miss returned a hit");
    }
}

struct Throughput {
    BenchmarkResult timing{};
    uint64_t rays = 0;
    uint64_t hits = 0;
};

Throughput benchmark(Engine& engine, const std::filesystem::path& library,
                     bool native, unsigned iterations)
{
    // Two parallel triangle meshes leave room for diffuse secondary rays.
    constexpr std::array mesh{
        Triangle{{Point{-2, -2, 0}, Point{2, -2, 0}, Point{-2, 2, 0}}, 0},
        Triangle{{Point{-2, 2, 0}, Point{2, -2, 0}, Point{2, 2, 0}}, 1},
    };
    Transform overhead = identity;
    overhead[2][3] = 2;
    const std::array geometry{Geometry{mesh}};
    const std::array instances{Instance{0}, Instance{0, overhead}};
    auto scene = build_scene(engine, geometry, instances);
    auto pipeline = compile_rt(engine, library, "trace_paths");
    auto output = engine.allocate(paths_per_dispatch * sizeof(Path));
    const std::array bindings{Binding{1, output, 0, output.contents().size()}, scene.tlas->bind(7)};
    const auto submit = [&](unsigned) {
        return engine.dispatch(pipeline, bindings, {paths_per_dispatch / width, 1, 1});
    };
    const auto wait = [&](const Fence& fence) { complete(engine, fence); };
    const auto outstanding = [&](unsigned) { return engine.queue_stats().in_flight; };
    Throughput result{measure(1, iterations, submit, wait, outstanding)};

    if (native) {
        for (unsigned i = 0; i < paths_per_dispatch; ++i) {
            const auto path = read<Path>(output, i);
            require(path.rays >= 2 && path.rays <= 4 && path.hits && path.hits <= path.rays &&
                    std::isfinite(path.radiance) && path.radiance > 0,
                    "path tracer output failed its ray-count or radiance check");
            result.rays += path.rays;
            result.hits += path.hits;
        }
    }
    return result;
}

struct Options {
    Backend backend = Backend::automatic;
    bool verify = false;
    bool bench = false;
    unsigned iterations = 64;
};

Options options(std::span<char*> args)
{
    Options opts;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--mock" || arg == "--native") {
            require(opts.backend == Backend::automatic, "select one RT backend");
            opts.backend = arg == "--mock" ? Backend::mock : Backend::iokit;
        } else if (arg == "--silicon-verify") {
            opts.verify = true;
        } else if (arg == "--bench") {
            opts.bench = true;
        } else if (arg == "--iterations" && i + 1 < args.size()) {
            const std::string_view number = args[++i];
            const auto end = number.data() + number.size();
            const auto parsed = std::from_chars(number.data(), end, opts.iterations);
            require(parsed.ec == std::errc{} && parsed.ptr == end && opts.iterations,
                    "--iterations requires a positive integer");
        } else {
            throw std::invalid_argument("unknown or incomplete option " + std::string(arg));
        }
    }
    require(opts.backend != Backend::automatic, "an explicit --mock or --native backend is required");
    require(opts.backend != Backend::iokit || opts.verify || opts.bench,
            "--native requires --silicon-verify or --bench");
    return opts;
}

} // namespace

int main(int argc, char** argv)
try {
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--help")) {
        std::cout << "usage: piano-direct-metal-rt --mock|--native [--silicon-verify] "
                     "[--bench] [--iterations N]\n";
        return argc == 1 ? 2 : 0;
    }
    const auto opts = options({argv + 1, size_t(argc - 1)});
    const bool native = opts.backend == Backend::iokit;
    const auto label = native ? "native" : "mock";
    Engine engine(opts.backend);
    require(engine.supports_raytracing(), "PianoA830 raytracing fuse is clear");
    const auto library = executable_directory() / "intersector.metallib";
    const auto before = engine.device_status();
    verify(engine, library, native);
    Throughput stats;
    if (opts.bench)
        stats = benchmark(engine, library, native, opts.iterations);
    const auto after = engine.device_status();
    require(after.faults == before.faults && after.suspends == before.suspends &&
            after.recoveries == before.recoveries, "PianoA830 fault, suspend or recovery counter changed");

    std::cout << "verify backend=" << label << " wave=64 opcode=OPC_RAY_INTERSECTION"
              << " new_faults=0 new_suspends=0 new_recoveries=0 ";
    if (native)
        std::cout << "triangle=hit+miss+barycentrics tlas=instances+world_to_object+mask\n";
    else
        std::cout << "triangle=layout+PM4+fence tlas=layout+PM4+64-bit-residency+fence gpu_execution=none\n";

    if (opts.bench) {
        const auto& t = stats.timing;
        std::cout << std::fixed << std::setprecision(2) << "bench backend=" << label
                  << " kernel=trace_paths dispatches=" << opts.iterations
                  << " p50_us=" << t.latency_p50_us << " p95_us=" << t.latency_p95_us
                  << " p99_us=" << t.latency_p99_us;
        if (native) {
            const double rays_per_sec = double(stats.rays) * opts.iterations / t.seconds;
            std::cout << " rays/sec=" << rays_per_sec << " MRays/s=" << rays_per_sec / 1.0e6
                      << " hits/dispatch=" << stats.hits;
        } else {
            std::cout << " PM4_fences/sec=" << opts.iterations / t.seconds << " gpu_execution=none";
        }
        std::cout << '\n';
    }
    return 0;
} catch (const std::exception& err) {
    std::cerr << "piano-direct-metal-rt: " << err.what() << '\n';
    return 1;
}
