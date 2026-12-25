// SPDX-License-Identifier: MIT
// The passes of Safari's 2D canvas page through the C++ engine, included by DirectRenderTests.cpp.
//
// The page draws 300 circles with radial gradients. The tablet's counters (canvas2d.html, 2026-12-25) give the shape: per circle one
// 8-byte upload into a small UBWC gradient texture, a coverage pass into a mask and a pass that loads the canvas and samples
// both; 1.5 draws per pass, about 8 circles per command buffer, a kernel submission at its end. The calls are built from those
// counts, not replayed from a capture.
struct CanvasPage {
    static constexpr uint32_t mask_edge = 128, canvas_width = 1024, canvas_height = 768;
    std::shared_ptr<RetryTransport> io = std::make_shared<RetryTransport>();
    DirectRenderEngine engine{io, render_aperture};
    RenderPipeline program;
    RenderBuffer canvas = engine.allocate(canvas_width * canvas_height * 4);
    RenderBuffer mask = engine.allocate(mask_edge * mask_edge * 4);
    RenderBuffer vertices = engine.allocate(4096), uniform = engine.allocate(4096), indices = engine.allocate(4096);
    tex::TextureLayout mask_layout = tex::TextureLayout::create({.width = mask_edge, .height = mask_edge});
    tex::TextureLayout gradient_layout =
        tex::TextureLayout::create({.mode = tex::LayoutMode::ubwc, .width = 64, .height = 1});
    std::array<RenderBuffer, 8> gradients;
    std::array<uint64_t, 4> ns{}; // upload, record, encode, submit

    explicit CanvasPage(std::span<const uint8_t> library)
        : program(engine.create_render_pipeline(pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm)))
    {
        std::memcpy(vertices.contents().data(), quad.data(), sizeof(quad));
        std::memcpy(indices.contents().data(), ::indices.data(), sizeof(::indices));
        for (auto& gradient : gradients)
            gradient = engine.allocate(gradient_layout.size_bytes());
    }
    static uint64_t now() { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
    void pass(const RenderBuffer& target, uint32_t width, uint32_t height, tiler::LoadAction load, unsigned draws,
              const RenderBuffer& image, const tex::TextureLayout& layout, uint64_t& mark)
    {
        RenderPass description{.width = width, .height = height, .mode = Mode::Sysmem};
        description.colors[0] = color(target, width * 4);
        description.colors[0]->load = load;
        std::optional<RenderCommands> commands;
        {
            RenderEncoder encoder(description);
            encoder.set_pipeline(program);
            encoder.fragment().samplers[0] = tex::SamplerSpec{};
            encoder.vertex().buffers[0] = {vertices};
            encoder.vertex().buffers[1] = {uniform, 0, 16};
            encoder.fragment().buffers[4] = {uniform, 16, 16};
            encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{image}, layout, {}});
            for (unsigned i = 0; i < draws; ++i)
                encoder.draw({.index_type = vfd::IndexType::UInt16, .vertex_count = 6, .instance_count = 1}, {indices});
            lap(1, mark);
            commands = engine.encode(encoder);
        }
        lap(2, mark);
        engine.submit_pipelined(*commands);
        commands.reset();
        lap(3, mark);
    }
    void lap(unsigned phase, uint64_t& mark)
    {
        const auto at = now();
        ns[phase] += at - mark;
        mark = at;
    }
    // One command buffer; the caller submits and retires it.
    void circles(unsigned count, bool upload = true)
    {
        const std::array<uint32_t, 2> stops{0xf2ff80a0, 0x4000e060};
        auto mark = now();
        for (unsigned i = 0; i < count; ++i) {
            const auto& gradient = gradients[i % gradients.size()];
            if (upload)
                engine.transfer_texture(tex::Transfer::region(gradient_layout, 0, 0, 0, 0, 0, 2, 1, 1, 0, 0), gradient,
                                        const_cast<uint32_t*>(stops.data()), true);
            lap(0, mark);
            pass(mask, mask_edge, mask_edge, tiler::LoadAction::Clear, 1, gradient, gradient_layout, mark);
            pass(canvas, canvas_width, canvas_height, tiler::LoadAction::Load, 2, mask, mask_layout, mark);
        }
    }
};

// The device's stream vectors: storage given back is handed out again, up to the pool's bounds.
void word_pool()
{
    using render::detail::WordPool;
    WordPool pool;
    std::vector<uint32_t> words(3000);
    const auto* storage = words.data();
    const auto capacity = words.capacity();
    pool.give(std::move(words));
    require(pool.bytes() == capacity * sizeof(uint32_t), "the pool counts what it holds");
    auto again = pool.take();
    require(again.data() == storage && again.empty() && again.capacity() == capacity && !pool.bytes(),
            "a stream vector is used again, empty");
    require(!pool.take().capacity(), "an empty pool hands out an empty vector");
    pool.give(std::vector<uint32_t>(WordPool::max_vector_bytes / sizeof(uint32_t) + 1));
    require(!pool.bytes(), "one oversized stream is not kept");
    for (size_t i = 0; i < 2 * WordPool::max_bytes / WordPool::max_vector_bytes; ++i)
        pool.give(std::vector<uint32_t>(WordPool::max_vector_bytes / sizeof(uint32_t)));
    require(pool.bytes() == WordPool::max_bytes, "the pool stops at its byte bound");
}

// A warm pass allocates no block of a page or more: those go back to the kernel when freed, and the next pass faults them in again.
void canvas_passes(std::span<const uint8_t> library)
{
    word_pool();
    CanvasPage page(library);
    const auto frame = [&] {
        for (unsigned buffer = 0; buffer < 4; ++buffer) {
            page.circles(8);
            page.engine.submit_queued();
        }
        page.engine.drain();
    };
    for (unsigned i = 0; i < 4; ++i)
        frame();
    const auto heap = count_heap_of([&] { page.circles(6, false); }); // still queued: the fake kernel is not measured
    page.engine.submit_queued();
    page.engine.drain();
    require(page.io->mock.violations().empty(), "the canvas page's passes run");
    std::fprintf(stderr, "canvas-passes: Chunk=%zu Commands=%zu bytes\n", sizeof(render::detail::Chunk),
                 sizeof(render::detail::Commands));
    if (heap) {
        std::fprintf(stderr, "canvas-passes: warm pass %.1f heap blocks, %.0f bytes, largest %llu\n", heap->blocks / 12.,
                     heap->bytes / 12., (unsigned long long)heap->largest);
        require(heap->largest < 4096, "a warm pass takes no heap block of 4 KiB or more");
    }
}

// Manual benchmark: thread CPU of the engine per circle's upload and per pass; the fake kernel's part is not counted.
void canvas_passes_measure(std::span<const uint8_t> library)
{
    CanvasPage page(library);
    constexpr unsigned buffers = 38, circles = 8, frames = 6; // 912 batched passes and uploads per frame
    const auto frame = [&] {
        for (unsigned buffer = 0; buffer < buffers; ++buffer) {
            page.circles(circles);
            page.engine.submit_queued();
            if (buffer % 4 == 3)
                page.engine.drain();
        }
        page.engine.drain();
    };
    frame();
    for (unsigned sample = 0; sample < 9; ++sample) {
        page.ns = {};
        for (unsigned i = 0; i < frames; ++i)
            frame();
        const double count = double(frames) * buffers * circles, passes = 2 * count;
        const auto us = [&](unsigned phase, double per) { return page.ns[phase] / per / 1e3; };
        std::printf("measure canvas sample=%u us upload=%.3f record=%.3f encode=%.3f submit=%.3f pass=%.3f frame_ms=%.3f\n", sample,
                    us(0, count), us(1, passes), us(2, passes), us(3, passes), us(1, passes) + us(2, passes) + us(3, passes),
                    double(page.ns[0] + page.ns[1] + page.ns[2] + page.ns[3]) / frames / 1e6);
    }
    // Gradient uploads in a row, fewer than one kernel job holds, so that the fake kernel is not timed: into one texture they
    // share streams, alternating between two they cannot.
    for (const unsigned textures : {2u, 1u}) {
        std::array<double, 9> samples;
        const std::array<uint32_t, 2> stops{0xf2ff80a0, 0x4000e060};
        for (auto& sample : samples) {
            uint64_t spent = 0;
            for (unsigned i = 0; i < 30; ++i) {
                const auto from = CanvasPage::now();
                for (unsigned upload = 0; upload < 100; ++upload)
                    page.engine.transfer_texture(tex::Transfer::region(page.gradient_layout, 0, 0, upload / textures * 2 % 64, 0, 0, 2, 1, 1,
                                                                       0, 0),
                                                 page.gradients[upload % textures], const_cast<uint32_t*>(stops.data()), true);
                spent += CanvasPage::now() - from;
                page.engine.submit_queued();
                page.engine.drain();
            }
            sample = double(spent) / 3000 / 1e3;
        }
        std::ranges::sort(samples);
        std::printf("measure upload textures=%u us=%.3f\n", textures, samples[samples.size() / 2]);
    }
    // One small quad against many draws of the same state: the fixed part of a pass and the part per draw.
    for (const unsigned draws : {1u, 2u, 16u, 256u}) {
        std::array<double, 9> samples;
        for (auto& sample : samples) {
            page.ns = {};
            for (unsigned i = 0; i < 480; ++i) {
                auto mark = CanvasPage::now();
                page.pass(page.canvas, CanvasPage::canvas_width, CanvasPage::canvas_height, tiler::LoadAction::Load, draws, page.mask,
                          page.mask_layout, mark);
                if (i % 16 == 15)
                    page.engine.submit_queued(), page.engine.drain();
            }
            sample = double(page.ns[1] + page.ns[2] + page.ns[3]) / 480 / 1e3;
        }
        std::ranges::sort(samples);
        std::printf("measure pass draws=%u us=%.3f\n", draws, samples[samples.size() / 2]);
    }
}

// Core Graphics writes a frame's gradients as hundreds of 2x1 uploads into one 2048x32 texture before the pass that samples them. Such
// a run shares streams; the texture holds what the uploads, done one after the other, leave.
void upload_join(std::span<const uint8_t>)
{
    using namespace texture_transfer_tests;
    const auto gradients = [](M mode) { return tex::TextureSpec{.format = F::rgba8_unorm, .mode = mode, .width = 2048, .height = 32}; };
    struct Run {
        Fixture f;
        Texture atlas, other;
        RenderBuffer snapshot = f.engine.allocate(256);
        unsigned seed = 3;
        explicit Run(const tex::TextureSpec& spec) : atlas(texture(f.engine, spec, 1)), other(texture(f.engine, spec, 2)) {}
        void upload(Texture& t, const Region& where)
        {
            const auto region = transfer(t.layout, where);
            auto source = pattern(region.size, seed++);
            f.engine.transfer_texture(region, t.gpu, source.data(), true);
            auto in_tiles = stored(source, region);
            cpu_view(region).copy(t.reference.contents().data(), in_tiles.data(), true);
        }
        void check(const Texture& t, const std::string& what)
        {
            const auto whole = transfer(t.layout, {});
            std::vector<std::byte> read(whole.size), expected(whole.size);
            f.engine.transfer_texture(whole, t.gpu, read.data(), false);
            cpu_view(whole).copy(t.reference.contents().data(), expected.data(), false);
            require(read == stored(std::move(expected), whole), what);
        }
    };
    for (const auto mode : {M::ubwc, M::tiled}) {
        const std::string name = mode == M::ubwc ? "ubwc" : "tiled";
        Run run(gradients(mode));
        const auto queue_use = [&](Texture& t) { queue_reader(run.f.engine, t.gpu, run.snapshot); };
        const auto counted = [&](auto&& uploads) {
            const auto before = texture_transfer_stats();
            uploads();
            return delta(before);
        };
        // 300 circles, each a row and column of its own.
        queue_use(run.atlas);
        auto d = counted([&] {
            for (uint32_t i = 0; i < 300; ++i)
                run.upload(run.atlas, {.x = (i / 32) * 4 % 2046, .y = i % 32, .width = 2, .height = 1});
        });
        require(d.uploads_staged_ubwc + d.uploads_staged_busy == 300 && d.uploads_waited == 0, name + ": 300 staged uploads");
        std::printf("upload-join %s: %llu of 300 uploads joined the one before\n", name.c_str(), (unsigned long long)d.uploads_joined);
        require(d.uploads_joined >= 300 - 300 / 12, name + ": a run of small uploads shares its streams");
        run.check(run.atlas, name + ": every row holds its gradient");

        // An upload over a queued one runs after it.
        queue_use(run.atlas);
        d = counted([&] {
            for (uint32_t i = 0; i < 40; ++i)
                run.upload(run.atlas, {.x = i % 3, .y = 5, .width = 2, .height = 1});
        });
        run.check(run.atlas, name + ": the last of overlapping uploads stands");
        require(d.uploads_joined <= 40 / 3, name + ": an upload over a queued one keeps its own stream"); // x = 2, then 0, is disjoint

        // A use of the texture between two uploads sees the first alone; an upload elsewhere ends the run.
        queue_use(run.atlas);
        queue_use(run.other);
        d = counted([&] {
            run.upload(run.atlas, {.x = 0, .y = 0, .width = 64, .height = 1});
            queue_use(run.atlas);
            run.upload(run.atlas, {.x = 0, .y = 1, .width = 2, .height = 1});
            run.upload(run.other, {.x = 0, .y = 1, .width = 2, .height = 1});
            run.upload(run.atlas, {.x = 0, .y = 2, .width = 2, .height = 1});
        });
        require(d.uploads_joined == 0, name + ": no upload joins past a use or another texture's upload");
        run.check(run.atlas, name + ": uploads around a use");
        run.check(run.other, name + ": the other texture");

        // Another command buffer's upload is its own job entry; a large one keeps its own staging memory.
        queue_use(run.atlas);
        d = counted([&] {
            run.upload(run.atlas, {.x = 8, .y = 0, .width = 2, .height = 1});
            {
                RenderResidencyScope scope(std::make_shared<int>(1));
                run.upload(run.atlas, {.x = 8, .y = 1, .width = 2, .height = 1});
            }
            run.upload(run.atlas, {.x = 0, .y = 8, .width = 2048, .height = 8});
            run.upload(run.atlas, {.x = 8, .y = 2, .width = 2, .height = 1});
        });
        require(d.uploads_joined == 0, name + ": one owner, small uploads only");
        run.check(run.atlas, name + ": uploads of two owners and a large one");
        run.f.engine.drain();
    }
}
