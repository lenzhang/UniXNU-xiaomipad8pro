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

// A warm pass allocates no block of a page or more: those go back to the kernel when freed, and the next pass faults them in again.
void canvas_passes(std::span<const uint8_t> library)
{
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
        uint64_t retire = 0;
        for (unsigned buffer = 0; buffer < buffers; ++buffer) {
            page.circles(circles);
            page.engine.submit_queued();
            if (buffer % 4 == 3)
                page.engine.drain();
        }
        page.engine.drain();
        return retire;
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
}
