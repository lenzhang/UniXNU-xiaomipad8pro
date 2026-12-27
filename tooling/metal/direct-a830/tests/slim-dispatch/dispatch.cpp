/* SPDX-License-Identifier: MIT */
// One ordered span from a batch to its packets: what Engine::submit prepares, what it costs and what the GPU is given.
//
//   dispatch check FIXTURES...          every scenario with its oracle (the regression suite)
//   dispatch streams FIXTURES... FILE   the native workload of every scenario as text, to compare two engines
//   dispatch cost FIXTURES... [LOAD [TIMES]]  CPU time and heap use of the preparation, apart from submit and wait
//
// FIXTURES: vector-add.spv phase2_compute.metallib phase2_textures.metallib. Nothing here reaches a device.
#include "engine_fixture.hpp"

#include <cinttypes>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numeric>
#include <thread>

#include <unistd.h>

namespace {
using namespace slim_dispatch;
using namespace std::chrono_literals;

struct Fixtures {
    std::vector<uint32_t> add;       // sum[i] = a[i] + b[i], 64 threads in a group
    std::vector<std::byte> compute;  // phase2_edge_shuffle: groups cut at the grid's edge
    std::vector<std::byte> textures; // phase2_sobel, phase2_lod_clamp
};

std::vector<std::byte> read_file(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), {});
    require(!bytes.empty(), path);
    const auto view = std::as_bytes(std::span(bytes));
    return {view.begin(), view.end()};
}

// The fake kernel hands over what each launch reads and writes. For the vector sum it also does the arithmetic, in the order of
// the command stream, so a copy or a dispatch out of place leaves wrong numbers.
struct Oracle {
    bool adds = false;
    uint64_t sum_uses = 0;
    std::vector<MockDispatch> launches;
    std::ostream* text = nullptr;

    static void complete(void* context, const MockDispatch& d)
    {
        auto& self = *static_cast<Oracle*>(context);
        if (self.adds && !d.blit) {
            const auto a = d.arguments[0].bytes, b = d.arguments[1].bytes, sum = d.arguments[2].bytes;
            const size_t threads = size_t(d.groups[0]) * 64;
            for (size_t i = 0; i < threads && (i + 1) * 4 <= std::min({a.size(), b.size(), sum.size()}); ++i) {
                float x, y;
                std::memcpy(&x, a.data() + i * 4, 4);
                std::memcpy(&y, b.data() + i * 4, 4);
                x += y;
                std::memcpy(sum.data() + i * 4, &x, 4);
            }
            ++self.sum_uses;
        }
        if (self.text)
            self.print(d);
        self.launches.push_back(d);
    }

    void print(const MockDispatch& d) const
    {
        auto& out = *text;
        out << "  launch blit=" << d.blit << " local=" << d.local[0] << ',' << d.local[1] << ',' << d.local[2] << " groups="
            << d.groups[0] << ',' << d.groups[1] << ',' << d.groups[2] << " barrier=" << d.dependency_barrier
            << " pipelined=" << d.pipelined << '\n';
        for (size_t i = 0; i < d.arguments.size(); ++i)
            if (!d.arguments[i].bytes.empty())
                out << "    buffer " << i << " bytes=" << d.arguments[i].bytes.size() << " readonly=" << d.arguments[i].read_only
                    << '\n';
        for (const auto& image : d.images)
            out << "    image " << image.slot << ' ' << image.width << 'x' << image.height << " format=" << image.format
                << " address=" << std::hex << image.address << std::dec << " bytes=" << digest(image.bytes) << '\n';
        for (size_t i = 0; i < d.samplers.size(); ++i)
            out << "    sampler " << d.sampler_slots[i] << ' ' << std::hex << d.samplers[i] << ' ' << d.sampler_lods[i]
                << std::dec << '\n';
        for (const auto& [address, bytes] : d.ibos)
            out << "    typed " << std::hex << address << std::dec << " bytes=" << bytes << '\n';
        out << "    air=" << digest(std::as_bytes(std::span(d.air_data))) << '\n';
    }
};

struct Bench {
    Oracle oracle;
    std::shared_ptr<Recorder> io;
    std::unique_ptr<Engine> other;
    std::vector<Buffer> lent;
    std::unique_ptr<Engine> engine;

    explicit Bench(MockOptions options = {})
    {
        options.context = &oracle;
        options.complete = &Oracle::complete;
        io = std::make_shared<Recorder>(make_mock(options));
        engine = std::make_unique<Engine>(io, IovaWindow{window, UINT64_C(0x200000000) - window});
    }
    Engine* operator->() const { return engine.get(); }

    // The product's shape: the engine shares its connection, and lends its bindings from the other owner of the address space.
    static constexpr uint64_t window = UINT64_C(0x110000000);
    Buffer lend(size_t bytes, std::shared_ptr<const void> lease)
    {
        if (!other)
            other = std::make_unique<Engine>(io, IovaWindow{UINT64_C(0x100000000), window - UINT64_C(0x100000000)});
        lent.push_back(other->allocate(bytes));
        return engine->borrow_buffer(lent.back().gpu_address(), bytes, std::move(lease));
    }

    Fence submit(const Engine::Batch& batch) { return io->measure([&] { return engine->submit(batch); }); }
    void finish(const Fence& fence) { require(engine->wait(fence), "the fence retires"); }
};

std::span<float> floats(const Buffer& buffer)
{
    return {reinterpret_cast<float*>(buffer.contents().data()), buffer.contents().size() / 4};
}

Engine::Batch::Dispatch add(const Pipeline& pipeline, const Buffer& a, size_t at_a, const Buffer& b, size_t at_b,
                            const Buffer& sum, size_t at_sum, size_t bytes = 256)
{
    return {.pipeline = pipeline, .bindings = {{0, a, at_a, bytes}, {1, b, at_b, bytes}, {2, sum, at_sum, bytes}},
            .groups = {uint32_t(bytes / 256), 1, 1}};
}

Engine::Batch::Blit copy(size_t before, const Buffer& from, size_t at, const Buffer& to, size_t to_at, uint32_t bytes)
{
    return {before, {0, from, at, bytes}, {0, to, to_at, bytes}, bytes, 1, 0, 0, 0};
}

// ---- scenarios

// Copies and sums that each need the one before: any copy moved by one place changes the numbers.
void interleaved(Bench& bench, const Fixtures& fixtures)
{
    bench.oracle.adds = true;
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), b = bench->allocate(4096), c = bench->allocate(4096);
    std::ranges::fill(floats(a), 1.f);
    std::ranges::fill(floats(b), 2.f);
    Engine::Batch batch;
    float x = 1, y = 2, z = 0;
    batch.blits.push_back(copy(0, b, 0, a, 0, 256)); // a = b, before anything else
    x = y;
    for (size_t i = 0; i < 12; ++i) {
        batch.dispatches.push_back(add(pipeline, a, 0, b, 0, c, 0)); // c = a + b
        z = x + y;
        batch.blits.push_back(copy(i + 1, c, 0, a, 0, 256)); // a = c
        x = z;
        if (i % 3 == 0) { // two copies at one place keep their order
            batch.blits.push_back(copy(i + 1, a, 0, b, 0, 256)); // b = a
            y = x;
        }
    }
    bench.finish(bench.submit(batch));
    require(bench.oracle.sum_uses == 12, "every dispatch ran");
    for (size_t i = 0; i < 64; ++i)
        require(floats(a)[i] == x && floats(b)[i] == y && floats(c)[i] == z, "copies and dispatches kept their order");
}

// A zero grid puts nothing in the stream and hands its barrier on. An empty batch is the last fence.
void empty(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), c = bench->allocate(4096);
    Engine::Batch batch;
    require(!bench.submit(batch), "nothing to run has no fence");
    batch.dispatches.push_back(add(pipeline, a, 0, a, 0, c, 0));
    batch.dispatches[0].groups = {0, 1, 1};
    bench.finish(bench.submit(batch));
    batch.dispatches.push_back(batch.dispatches[0]);
    bench.finish(bench.submit(batch));
    require(bench->queue_stats().submitted == 0, "zero grids submit nothing");
    batch.dispatches[1].barrier_before = true;
    batch.dispatches.insert(batch.dispatches.begin(), add(pipeline, a, 0, a, 0, c, 0));
    batch.dispatches.push_back(add(pipeline, a, 0, a, 0, c, 1024));
    bench.finish(bench.submit(batch));
    require(bench.oracle.launches.size() == 2 && bench.oracle.launches[1].dependency_barrier,
            "the barrier of a zero grid holds the next dispatch");
}

// One dispatch gives the same packets through every way in.
void single(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), b = bench->allocate(4096), c = bench->allocate(4096), counts = bench->allocate(16);
    const Size groups{4, 1, 1};
    std::memcpy(counts.contents().data(), groups.data(), sizeof(groups));
    auto work = add(pipeline, a, 0, b, 0, c, 0, 1024);
    const auto same = [&](const char* what, auto direct, Engine::Batch::Dispatch dispatch) {
        bench.finish(bench.io->measure(direct));
        const auto expected = bench.io->last().without_tag();
        // The same ring slot, hence the same parameter memory: only the tag may differ.
        for (unsigned i = 1; i < queue_depth; ++i)
            bench.finish(bench->dispatch(pipeline, work.bindings, {1, 1, 1}));
        Engine::Batch batch;
        batch.dispatches.push_back(std::move(dispatch));
        bench.finish(bench.submit(batch));
        require(bench.io->last().without_tag() == expected, what);
        for (unsigned i = 1; i < queue_depth; ++i)
            bench.finish(bench->dispatch(pipeline, work.bindings, {1, 1, 1}));
    };
    same("dispatch and a batch of one", [&] { return bench->dispatch(pipeline, work.bindings, groups); }, work);
    auto indirect = work;
    indirect.indirect = counts;
    indirect.groups = {}; // the GPU reads them
    same("indirect dispatch and a batch of one", [&] { return bench->dispatch_indirect(pipeline, work.bindings, counts, 0); },
         indirect);

    const auto edge = bench->compile_air(fixtures.compute, "phase2_edge_shuffle", {8, 4, 2});
    const std::vector<Binding> memory{{0, a, 0, 4096}};
    Engine::Batch::Dispatch threads{.pipeline = edge, .bindings = memory, .groups = {19, 5, 3}, .threads = true};
    same("cut grid and a batch of one", [&] { return bench->dispatch_threads(edge, memory, {19, 5, 3}); }, threads);
}

// Grids beyond 65,535 groups on an axis and grids whose edges cut the groups, next to whole ones and copies.
void grids(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto edge = bench->compile_air(fixtures.compute, "phase2_edge_shuffle", {8, 4, 2});
    const auto a = bench->allocate(4096), b = bench->allocate(4096), c = bench->allocate(4096), d = bench->allocate(4096);
    Engine::Batch batch;
    batch.dispatches.push_back(add(pipeline, a, 0, b, 0, c, 0));
    batch.dispatches[0].groups = {70001, 1, 1};
    batch.dispatches.push_back({.pipeline = edge, .bindings = {{0, d, 0, 4096}}, .groups = {19, 5, 3}, .threads = true});
    batch.dispatches.push_back({.pipeline = edge, .bindings = {{0, d, 0, 4096}}, .groups = {16, 4, 2}, .threads = true,
                                .barrier_before = true});
    batch.dispatches.push_back(add(pipeline, c, 0, b, 0, a, 0));
    batch.blits.push_back(copy(2, d, 0, b, 0, 64));
    batch.blits.push_back(copy(4, a, 0, d, 0, 64));
    bench.finish(bench.submit(batch));
    std::vector<unsigned> order;
    unsigned threads = 0;
    for (const auto& launch : bench.oracle.launches) {
        order.push_back(launch.blit ? 0 : launch.groups[0] > 65535 ? 1 : 2);
        if (!launch.blit && launch.local[0] <= 8)
            threads += launch.local[0] * launch.local[1] * launch.local[2] * launch.groups[0] * launch.groups[1] *
                       launch.groups[2];
    }
    require(threads == 19 * 5 * 3 + 16 * 4 * 2, "the regions cover both grids once");
    require(bench.oracle.launches[0].groups[0] == 70001, "a grid of more than 65,535 groups is one launch");
    const auto copies = std::ranges::count(order, 0u);
    require(!copies || copies == 2, "both copies ran");
}

// Group counts that an earlier dispatch of the same batch writes.
void indirect(Bench& bench, const Fixtures& fixtures)
{
    bench.oracle.adds = true;
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), b = bench->allocate(4096), counts = bench->allocate(4096), c = bench->allocate(4096);
    const uint32_t ones[3] = {3, 1, 1};
    std::memcpy(a.contents().data(), ones, sizeof(ones)); // denormals: 3 + 0, 1 + 0, 1 + 0 keep their bits
    Engine::Batch batch;
    batch.dispatches.push_back(add(pipeline, a, 0, b, 0, counts, 0));
    auto next = add(pipeline, b, 0, b, 0, c, 0, 768);
    next.indirect = counts;
    batch.dispatches.push_back(next);
    batch.dispatches.push_back(add(pipeline, a, 0, b, 0, c, 1024));
    bench.finish(bench.submit(batch));
    const auto& launch = bench.oracle.launches.at(1);
    require(launch.groups == Size{3, 1, 1} && launch.dependency_barrier, "the counts are read after they are written");
}

// Two views of one allocation, and the same slot rebound: the order comes from the bytes, not from the slot or the handle.
void aliases(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto heap = bench->allocate_heap(16384);
    const auto a = heap.new_buffer(0, 4096), b = heap.new_buffer(2048, 4096), c = heap.new_buffer(8192, 4096);
    Engine::Batch batch;
    batch.dispatches.push_back(add(pipeline, c, 0, c, 256, a, 2048)); // writes b[0]
    batch.dispatches.push_back(add(pipeline, c, 0, c, 256, a, 0));    // writes nothing that is read next
    batch.dispatches.push_back(add(pipeline, b, 0, c, 256, c, 1024)); // reads b[0]
    batch.dispatches.push_back(add(pipeline, c, 512, c, 256, c, 2048));
    bench.finish(bench.submit(batch));
    const auto& launches = bench.oracle.launches;
    require(launches.size() == 4 && !launches[1].dependency_barrier && launches[2].dependency_barrier &&
                !launches[3].dependency_barrier,
            "only the view that overlaps the write waits");
}

// Texture and sampler views that stay, change and go between dispatches of one batch.
void textures(Bench& bench, const Fixtures& fixtures)
{
    const auto sobel = bench->compile_air(fixtures.textures, "phase2_sobel", {8, 4, 1});
    const auto blur = bench->compile_air(fixtures.textures, "phase2_gaussian_sample", {8, 4, 1});
    const auto from = bench->allocate_texture_2d(PixelFormat::r32_float, 19, 15);
    const auto other = bench->allocate_texture_2d(PixelFormat::rgba8_unorm, 19, 15);
    const auto to = bench->allocate_texture_2d(PixelFormat::rgba16_float, 19, 15);
    Sampler linear;
    linear.min_filter = linear.mag_filter = SamplerFilter::linear;
    Engine::Batch batch;
    Engine::Batch::Dispatch work{.pipeline = sobel, .groups = {3, 4, 1}, .textures = {{2, from}, {7, to}}};
    batch.dispatches.assign(3, work);
    work.textures[0].texture = other;
    batch.dispatches.push_back(work);
    work.pipeline = blur;
    work.samplers = {{3, linear}};
    batch.dispatches.push_back(work);
    batch.dispatches.push_back(work);
    work.samplers.clear();
    batch.dispatches.push_back(work); // the default sampler, not the one before
    work.textures.pop_back();
    batch.dispatches.push_back(work); // an unbound target
    bench.finish(bench.submit(batch));
    const auto& launches = bench.oracle.launches;
    require(launches.size() == 8, "every dispatch ran");
    const auto same_images = [&](size_t i, size_t j) {
        return std::ranges::equal(launches[i].images, launches[j].images, {}, &MockDispatch::Image::address,
                                  &MockDispatch::Image::address);
    };
    require(launches[0].images.size() == 2 && same_images(0, 1) && same_images(0, 2) && !same_images(2, 3) && same_images(4, 5) &&
                same_images(4, 6),
            "a view stays until it changes");
    require(launches[4].samplers == launches[5].samplers && launches[6].samplers != launches[5].samplers,
            "a sampler does not outlive its dispatch");
}

Texture2D xr_texture(Engine& engine)
{
    auto texture = engine.allocate_texture_2d(PixelFormat::bgr10_xr_srgb, 4, 1);
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t code = 384 * 0x100401;
        std::memcpy(texture.contents().data() + i * 4, &code, 4);
    }
    return texture;
}

// A linear-light XR read takes its texels on the CPU: the dispatch before it has to be over by then, the one after it not.
void xr_producer(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto sample = bench->compile_air(fixtures.textures, "phase2_lod_clamp", {1, 1, 1});
    const auto a = bench->allocate(4096), c = bench->allocate(4096);
    Engine::Batch batch;
    batch.dispatches.push_back(add(pipeline, a, 0, a, 256, c, 0));
    batch.dispatches.push_back({.pipeline = sample, .groups = {1, 1, 1},
                                .textures = {{0, xr_texture(*bench.engine)},
                                             {2, bench->allocate_texture_2d(PixelFormat::rgba16_float, 1, 1)}}});
    batch.dispatches.push_back(add(pipeline, a, 0, a, 256, c, 1024));
    batch.blits.push_back(copy(1, a, 0, c, 512, 64));
    batch.blits.push_back(copy(3, a, 0, c, 768, 64));
    const auto fence = bench.submit(batch);
    require(bench->queue_stats().submitted == 2, "the producers are a submission of their own");
    const auto launched = std::ranges::count_if(bench.oracle.launches, [](const auto& d) { return !d.blit; });
    require(launched == 1, "and over before the texels are read");
    bench.finish(fence);
    require(std::ranges::count_if(bench.oracle.launches, [](const auto& d) { return !d.blit; }) == 3, "the rest follows once");
}

// Joined command buffers and an XR read: the frontend issues them one by one when the engine refuses the join, so a refusal
// has to come before the first of them runs.
void xr_joined(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto sample = bench->compile_air(fixtures.textures, "phase2_lod_clamp", {1, 1, 1});
    const auto a = bench->allocate(4096), c = bench->allocate(4096);
    std::vector<Engine::Batch::Dispatch> joined{add(pipeline, a, 0, a, 256, c, 0),
                                                add(pipeline, a, 0, a, 256, c, 1024),
                                                {.pipeline = sample, .groups = {1, 1, 1},
                                                 .textures = {{0, xr_texture(*bench.engine)},
                                                              {2, bench->allocate_texture_2d(PixelFormat::rgba16_float, 1, 1)}}}};
    const std::array<size_t, 1> starts{1};
    bool refused = false;
    try {
        bench->submit(joined, {}, 0, starts);
    } catch (const std::logic_error&) {
        refused = true;
    }
    require(refused && bench->queue_stats().submitted == 0 && bench.oracle.launches.empty(),
            "a join that cannot be one submission runs nothing");
}

// The places where each joined command buffer ends stay on their dispatch when copies and regions stand between them.
void logical_ends(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto edge = bench->compile_air(fixtures.compute, "phase2_edge_shuffle", {8, 4, 2});
    const auto a = bench->allocate(4096), c = bench->allocate(4096);
    std::vector<Engine::Batch::Dispatch> joined{
        add(pipeline, a, 0, a, 256, c, 0),
        {.pipeline = edge, .bindings = {{0, a, 0, 4096}}, .groups = {19, 5, 3}, .threads = true},
        add(pipeline, a, 0, a, 256, c, 1024), add(pipeline, a, 0, a, 256, c, 2048)};
    joined[2].barrier_before = joined[3].barrier_before = true;
    const std::vector<Engine::Batch::Blit> blits{copy(1, a, 0, c, 3072, 64), copy(3, a, 0, c, 3072, 64)};
    const std::array<size_t, 2> starts{2, 3};
    const auto timed = bench.io->measure([&] { return timing::submit(*bench.engine, joined, blits, 0, starts); });
    bench.finish(timed.fence);
    require(timed.timing && timed.timing->active == 7, "three command buffers, three intervals");
    for (unsigned logical = 0; logical < 3; ++logical)
        require(timing::timestamps({timed.fence, timed.timing, logical}).has_value(), "each with its own times");
    const std::array<size_t, 1> outside{4};
    bool refused = false;
    try {
        bench->submit(joined, blits, 0, outside);
    } catch (const std::logic_error&) {
        refused = true;
    }
    require(refused, "an end outside the batch is an error");

    // With the clock packets in the stream: a copy at the seam belongs to the command buffer that begins there.
    Bench native(MockOptions{.execute_endpoints = true});
    const auto sum = native->compile(fixtures.add);
    const auto x = native->allocate(4096), y = native->allocate(4096);
    const std::vector<Engine::Batch::Dispatch> pair{add(sum, x, 0, x, 256, y, 0), add(sum, x, 0, x, 256, y, 1024)};
    const std::vector<Engine::Batch::Blit> seam{copy(1, x, 0, y, 2048, 64)};
    const std::array<size_t, 1> second{1};
    native.finish(native.io->measure([&] { return timing::submit(*native.engine, pair, seam, 0, second); }).fence);
    std::istringstream lines(native.io->last().stream);
    std::string order;
    for (std::string line; std::getline(lines, line);)
        if (const auto op = line.substr(0, 6); op == "  op 3")
            order += line[6] == '3' ? "launch " : line[6] == 'e' ? "clock " : line[6] == 'f' ? "call " : "";
    require(order == "clock call launch clock clock call launch clock ", "the seam comes before its copy: " + order);
}

// A client's own pages: only a batch that can write them has to fetch them back, wherever in the batch the write is.
void imports(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const size_t page = size_t(getpagesize());
    const std::unique_ptr<void, decltype(&std::free)> pages(std::aligned_alloc(page, page), &std::free);
    std::memset(pages.get(), 0, page);
    const auto mine = bench->import_host_buffer(pages.get(), page);
    const auto c = bench->allocate(4096);
    const auto fetched = [&](const Engine::Batch& batch) {
        const auto before = bench->try_compute_stats()->acquired_bytes;
        bench.finish(bench.submit(batch));
        return bench->try_compute_stats()->acquired_bytes - before;
    };
    Engine::Batch batch;
    batch.dispatches = {add(pipeline, mine, 0, mine, 256, c, 0), add(pipeline, mine, 0, mine, 256, c, 1024)};
    require(fetched(batch) == 0, "reads fetch nothing back");
    batch.dispatches.push_back(add(pipeline, c, 0, c, 256, mine, 1024));
    require(fetched(batch) == page, "a write after two reads does, once");
}

// What a batch leaves behind does not hold up the next: the same shape takes the same packets.
void fresh_epoch(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(65536), c = bench->allocate(65536);
    const auto length = [&](size_t read, size_t write) {
        Engine::Batch batch;
        batch.dispatches = {add(pipeline, a, 0, a, 256, c, write), add(pipeline, c, read, a, 256, c, write + 256)};
        bench.finish(bench.submit(batch));
        return std::ranges::count(bench.io->last().stream, '\n');
    };
    const auto first = length(32768, 0);
    require(length(256, 1024) == first, "a read of the last batch's result needs no barrier inside this one");
}

// A ring slot's copy packets grow when a longer copy comes to a place that held a short one.
void growing(Bench& bench, const Fixtures&)
{
    const auto from = bench->allocate(65536), to = bench->allocate(65536);
    for (size_t i = 0; i < floats(from).size(); ++i)
        floats(from)[i] = float(i);
    for (const uint32_t rows : {1u, 64u, 2u}) {
        for (unsigned turn = 0; turn < queue_depth; ++turn) {
            std::ranges::fill(floats(to), -1.f);
            Engine::Batch batch;
            for (size_t i = 0; i < 4; ++i)
                batch.blits.push_back({0, {0, from, i * 16384, 16384}, {0, to, i * 16384, 16384}, 64, rows, 128, 256, 0});
            bench.finish(bench.submit(batch));
            for (size_t i = 0; i < 4; ++i)
                for (size_t row = 0; row < rows; ++row)
                    require(floats(to)[(i * 16384 + row * 256) / 4] == float((i * 16384 + row * 128) / 4), "every row arrives");
        }
    }
}

// The client drops every buffer once the batch is accepted, before the GPU has run it. Nothing may be handed out again until
// then, and everything after.
void released(Bench& bench, const Fixtures& fixtures)
{
    bench.oracle.adds = true;
    const auto pipeline = bench->compile(fixtures.add);
    auto keep = bench->allocate(256);
    std::vector<uint64_t> freed;
    const auto held = std::make_shared<int>(0);
    Fence fence;
    {
        const auto a = bench->allocate(256), b = bench->allocate(256), c = bench->allocate(256);
        const auto leased = bench.lend(256, held);
        std::ranges::fill(floats(a), 5.f);
        freed = {a.gpu_address(), b.gpu_address(), c.gpu_address()};
        Engine::Batch batch;
        batch.dispatches.push_back(add(pipeline, a, 0, b, 0, c, 0));
        batch.dispatches.push_back(add(pipeline, a, 0, b, 0, leased, 0));
        batch.blits.push_back(copy(1, a, 0, b, 0, 256));
        batch.blits.push_back(copy(2, c, 0, keep, 0, 256));
        fence = bench.submit(batch);
    }
    require(held.use_count() > 1, "a pending submission holds the lease");
    const auto taken = [&] {
        std::vector<Buffer> fresh;
        for (unsigned i = 0; i < 64; ++i)
            fresh.push_back(bench->allocate(256));
        return std::ranges::any_of(fresh, [&](const Buffer& buffer) {
            return std::ranges::find(freed, buffer.gpu_address()) != freed.end();
        });
    };
    require(!taken(), "pending work keeps its memory");
    bench.finish(fence);
    require(floats(keep)[0] == 5.f, "the late copy read what the dispatch wrote");
    require(held.use_count() == 1 && taken(), "and retirement gives it back");
}

// A batch that breaks in the middle leaves nothing behind: no submission, no owner, and the next one starts clean.
void failed_prefix(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), c = bench->allocate(4096);
    const auto held = std::make_shared<int>(0);
    for (const bool blit : {false, true}) {
        Engine::Batch batch;
        batch.dispatches.push_back(add(pipeline, a, 0, a, 256, bench.lend(4096, held), 0));
        batch.blits.push_back(copy(1, a, 0, c, 512, 64));
        batch.dispatches.push_back(add(pipeline, a, 0, a, 256, c, 1024));
        if (blit)
            batch.blits.push_back(copy(2, a, 4000, c, 0, 512));
        else
            batch.dispatches.back().bindings[1].length = 8192;
        bool refused = false;
        try {
            bench.submit(batch);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        require(refused && !bench->has_unretired_work() && bench->queue_stats().submitted == uint64_t(blit),
                "a broken batch submits nothing");
        batch = {};
        require(held.use_count() == 1, "and holds nothing");
        batch.dispatches.push_back(add(pipeline, a, 0, a, 256, c, 0));
        bench.finish(bench.submit(batch));
    }
    require(bench.oracle.launches.size() == 2, "the batch after it runs alone");
    Engine::Batch outside;
    outside.dispatches.push_back(add(pipeline, a, 0, a, 256, c, 0));
    outside.blits.push_back(copy(2, a, 0, c, 512, 64));
    bool refused = false;
    try {
        bench.submit(outside);
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    require(refused, "a copy past the last dispatch is an error");
}

// More submissions than slots, retired late and in one wait.
void delayed(Bench& bench, const Fixtures& fixtures)
{
    bench.oracle.adds = true;
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(4096), b = bench->allocate(4096);
    std::ranges::fill(floats(b), 1.f);
    std::vector<Fence> fences;
    for (unsigned i = 0; i < 11; ++i) {
        Engine::Batch batch;
        batch.dispatches.push_back(add(pipeline, a, 0, b, 0, a, 0));
        if (i % 2)
            batch.blits.push_back(copy(1, a, 0, a, 1024, 256));
        fences.push_back(bench.submit(batch));
        require(bench->queue_stats().in_flight <= queue_depth, "the ring is bounded");
    }
    bench.finish(fences.back());
    for (const auto& fence : fences)
        require(bench->fence_status(fence) == FenceStatus::completed, "one wait retires the prefix");
    require(floats(a)[0] == 11.f && floats(a)[256] == 10.f, "in order");
}

// What a warm engine takes from the heap and from GPU memory for a batch: nothing that grows with it.
void storage(Bench& bench, const Fixtures& fixtures)
{
    const auto pipeline = bench->compile(fixtures.add);
    const auto a = bench->allocate(65536), c = bench->allocate(65536);
    const auto batch_of = [&](size_t count, bool copies) {
        Engine::Batch batch;
        for (size_t i = 0; i < count; ++i) {
            batch.dispatches.push_back(add(pipeline, a, i * 256, a, i * 256, c, i * 256));
            if (copies)
                batch.blits.push_back(copy(i, a, i * 256, c, i * 256, 64));
        }
        return batch;
    };
    for (const bool copies : {false, true}) {
        const auto small = batch_of(4, copies), large = batch_of(64, copies);
        for (unsigned i = 0; i < 4 * queue_depth; ++i)
            bench.finish(bench.submit(large));
        const auto heap = [&](const Engine::Batch& batch) {
            bench.finish(bench.submit(batch));
            return bench.io->last().heap;
        };
        const auto few = heap(small), many = heap(large);
        if (!copies)
            require(many.calls <= few.calls, "a dispatch takes nothing from the heap");
        const auto before = bench->cache_stats().allocations;
        bench.finish(bench.submit(large));
        require(bench->cache_stats().allocations == before, "a warm batch takes no GPU memory, for copies neither");
    }
    const auto fence = bench.io->measure([&] { return bench->dispatch(pipeline, batch_of(1, false).dispatches[0].bindings, {1, 1, 1}); });
    bench.finish(fence);
}

// Threads that prepare at the same time do not share a batch. Each has its own buffers and checks its own sums.
void threads(Bench&, const Fixtures& fixtures)
{
    Oracle oracle{.adds = true};
    Engine engine(make_mock(MockOptions{.context = &oracle, .complete = &Oracle::complete}),
                  IovaWindow{Bench::window, UINT64_C(0x200000000) - Bench::window});
    const auto pipeline = engine.compile(fixtures.add);
    constexpr unsigned workers = 4, turns = 100, sums = 16;
    std::array<std::string, workers> wrong;
    {
        std::vector<std::jthread> pool;
        for (unsigned id = 0; id < workers; ++id)
            pool.emplace_back([&, id] {
                try {
                    const auto a = engine.allocate(4096), c = engine.allocate(sums * 256);
                    std::ranges::fill(floats(a), float(id + 1));
                    for (unsigned turn = 0; turn < turns; ++turn) {
                        std::ranges::fill(floats(c), 0.f);
                        Engine::Batch batch;
                        for (size_t i = 0; i < sums; ++i)
                            batch.dispatches.push_back(add(pipeline, a, 0, a, 256, c, i * 256));
                        require(engine.wait(engine.submit(batch)), "the fence retires");
                        for (const float value : floats(c))
                            require(value == 2 * float(id + 1), "a thread gets its own sums");
                    }
                } catch (const std::exception& error) {
                    wrong[id] = error.what();
                }
            });
    }
    for (const auto& what : wrong)
        require(what.empty(), what);
    require(oracle.sum_uses == workers * turns * sums, "every dispatch ran once");
}

struct Scenario {
    const char* name;
    void (*run)(Bench&, const Fixtures&);
};
constexpr Scenario scenarios[] = {
    {"single", single},           {"empty", empty},       {"interleaved", interleaved},     {"grids", grids},
    {"indirect", indirect},       {"aliases", aliases},   {"textures", textures},           {"xr-producer", xr_producer},
    {"xr-joined", xr_joined},     {"logical-ends", logical_ends}, {"released", released},   {"failed-prefix", failed_prefix},
    {"delayed", delayed},         {"storage", storage},   {"imports", imports},         {"fresh-epoch", fresh_epoch},
    {"growing", growing},         {"threads", threads},
};

// ---- cost

double percentile(std::vector<double> values, double at)
{
    std::ranges::sort(values);
    return values[size_t(at * double(values.size() - 1) + .5)];
}

void cost(const Fixtures& fixtures, std::string_view only, unsigned times)
{
    struct Load {
        const char* name;
        size_t dispatches;
        size_t copies; // one after every COPIES dispatches
        int kind;      // 0: independent sums, 1: each reads the last one's sum, 2: textures, 3: cut grids
    };
    constexpr Load loads[] = {
        {"one dispatch", 1, 0, 0},     {"64 independent", 64, 0, 0},  {"320 independent", 320, 0, 0},
        {"64 dependent", 64, 0, 1},    {"64 with 32 copies", 64, 2, 0}, {"64 with textures", 64, 0, 2},
        {"40 cut grids", 40, 0, 3},
    };
    std::printf("%-20s %6s %26s %18s %18s %10s %12s %8s\n", "load", "items", "prepare ns/item p5/p50/p95", "submit us p50",
                "wait us p50", "heap calls", "heap bytes", "GPU alloc");
    for (const auto& load : loads) {
        if (!only.empty() && only != load.name)
            continue;
        Bench bench;
        bench.io->keep = false;
        const auto pipeline = bench->compile(fixtures.add);
        const auto edge = bench->compile_air(fixtures.compute, "phase2_edge_shuffle", {8, 4, 2});
        const auto sobel = bench->compile_air(fixtures.textures, "phase2_sobel", {8, 4, 1});
        const auto a = bench->allocate(65536), c = bench->allocate(65536);
        const auto from = bench->allocate_texture_2d(PixelFormat::r32_float, 19, 15);
        const auto to = bench->allocate_texture_2d(PixelFormat::rgba16_float, 19, 15);
        Engine::Batch batch;
        for (size_t i = 0; i < load.dispatches; ++i) {
            const size_t at = i % 128 * 256;
            switch (load.kind) {
            case 0: batch.dispatches.push_back(add(pipeline, a, at, a, at + 32768, c, at)); break;
            case 1: batch.dispatches.push_back(add(pipeline, i % 2 ? c : a, 0, a, 32768, i % 2 ? a : c, 0)); break;
            case 2:
                batch.dispatches.push_back({.pipeline = sobel, .groups = {3, 4, 1}, .textures = {{2, from}, {7, to}}});
                break;
            case 3:
                batch.dispatches.push_back({.pipeline = edge, .bindings = {{0, a, 0, 4096}}, .groups = {19, 5, 3},
                                            .threads = true});
                break;
            }
            if (load.copies && i % load.copies == 0)
                batch.blits.push_back(copy(i, a, at, c, at, 64));
        }
        const size_t items = load.kind == 3 ? load.dispatches * 8 : load.dispatches + batch.blits.size();
        std::vector<double> prepare, submit, wait;
        HeapUse heap{};
        uint64_t gpu = 0;
        const unsigned rounds = times * (load.dispatches == 1 ? 20000 : 1500);
        for (unsigned i = 0; i < rounds; ++i) {
            const auto before = bench->cache_stats().allocations;
            const auto fence = bench.submit(batch);
            const auto began = std::chrono::steady_clock::now();
            bench.finish(fence);
            const std::chrono::duration<double, std::nano> waited = std::chrono::steady_clock::now() - began;
            bench.oracle.launches.clear();
            if (i < rounds / 10)
                continue;
            const auto& last = bench.io->last();
            prepare.push_back(last.prepare_ns / double(items));
            submit.push_back(last.submit_ns);
            wait.push_back(waited.count());
            heap = last.heap;
            gpu = bench->cache_stats().allocations - before;
        }
        std::printf("%-20s %6zu %8.0f /%7.0f /%7.0f %18.1f %18.1f %10" PRIu64 " %12" PRIu64 " %8" PRIu64 "\n", load.name, items,
                    percentile(prepare, .05), percentile(prepare, .5), percentile(prepare, .95), percentile(submit, .5) / 1e3,
                    percentile(wait, .5) / 1e3, heap.calls, heap.bytes, gpu);
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 5)
        return 2;
    const std::string_view mode(argv[1]);
    Fixtures fixtures{read_spirv(argv[2]), read_file(argv[3]), read_file(argv[4])};
    if (mode == "cost") {
        cost(fixtures, argc > 5 ? argv[5] : "", argc > 6 ? std::atoi(argv[6]) : 1);
        return 0;
    }
    std::ofstream file;
    if (mode == "streams")
        file.open(argv[5]);
    unsigned failed = 0, passed = 0;
    for (const auto& scenario : scenarios) {
        if (mode == "check" && argc > 5 && std::string_view(argv[5]) != scenario.name)
            continue;
        try {
            Bench bench;
            if (file.is_open()) {
                file << "== " << scenario.name << '\n';
                bench.io->text = bench.oracle.text = &file;
            }
            scenario.run(bench, fixtures);
            ++passed;
            std::printf("ok   %s\n", scenario.name);
        } catch (const std::exception& error) {
            ++failed;
            std::printf("FAIL %s: %s\n", scenario.name, error.what());
        }
    }
    std::printf("%u passed, %u failed\n", passed, failed);
    return failed ? 1 : 0;
}
